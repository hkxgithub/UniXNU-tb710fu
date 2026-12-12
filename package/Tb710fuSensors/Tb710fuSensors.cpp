// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo TB710FU (SM8650Q-AB) ADSP Sensor PD & STK6B9X Ambient Light Driver
//
// Brings up Qualcomm ADSP Sensor PD over existing Tb710fuAdsp GLINK transport:
//   1. FastRPC reverse file server on "fastrpcglink-apps-dsp" serving TB710FU's
//      SSCPACK1 sensor registry/config pack (pre-inflated from NGPUADD2 before
//      native_gpu_addon_release()) with SM8650 apps_std method 36 (fopen_with_env2).
//   2. Apps SMMU (0x15000000) Stage-1 bypass for TB710FU compute-cb@3 streams
//      {0x1003, 0x1083, 0x1043, 0x1063} + 8 MiB arena in unused CDSP carveout 0x9ca00000.
//   3. QRTR v1 router on "IPCRTR" serving QCOM_SERVLOC_SERVICE (0x40, inst 0x101)
//      and connecting to QMI service 400 (0x190, SNS_CLIENT_SVC).
//   4. Discovers STK6B9X "ambient_light" SUID, subscribes on-change (msg 514),
//      converts IEEE-754 float lux -> milli-lux using integer-only math, and feeds
//      Tb710fuBacklightPm smooth logarithmic auto-brightness with user-slider trim.
//
// Gated by boot-arg tb710fu-als=1 (default off). Never starts/stops/restarts ADSP.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
#include "QcomQrtr.h"
#include "SensorsPack.h"
#include "SensorsPb.h"
#include "SensorsRpc.h"
#include "SensorsSsc.h"
#include "Tb710fuPowerLink.h"
#include "Tb710fuInput.h"
#include "Tb710fuSensors.h"
int  tb710fu_fw_open(const char *path, void **handle, uint64_t *size) __attribute__((weak_import));
int  tb710fu_fw_open_addon(const char *name, void **handle, uint64_t *size) __attribute__((weak_import));
int  tb710fu_fw_read(void *handle, uint64_t offset, void *to, size_t length) __attribute__((weak_import));
void tb710fu_fw_close(void *handle) __attribute__((weak_import));
int  tb710fu_adsp_is_ready(void) __attribute__((weak_import));
int  tb710fu_adsp_has_fatal(void) __attribute__((weak_import));
IOLock *tb710fu_apps_smmu_lock(void) __attribute__((weak_import));
}
#include "SmmuStream.h"

namespace {

constexpr uint64_t kSmmuBase      = 0x15000000ULL;
constexpr uint64_t kSmmuSize      = 0x00100000ULL;
constexpr uint64_t kArenaPa       = 0x9ca00000ULL; // Unused cdsp_region@9ca00000 (20 MiB no-map carveout, <4 GiB)
constexpr uint32_t kContextBank   = 3u;            // TB710FU ubuntu-boot-a.dts compute-cb@3 reg = <3>
constexpr uint16_t kSensorSids[4] = {0x1003u, 0x1083u, 0x1043u, 0x1063u};

constexpr uint32_t kQrtrLocalNode   = 1u;
constexpr uint32_t kQrtrLocatorPort = 1u;
constexpr uint32_t kQrtrSscPort     = 10u;

constexpr uint32_t kEvRpcLink = 1u << 0;
constexpr uint32_t kEvRpcRx   = 1u << 1;
constexpr uint32_t kEvQrtrRx  = 1u << 0;
constexpr uint32_t kEvQrtrUp  = 1u << 1;

constexpr char kPackFallbackPath[] = "/private/var/firmware/qcom/sm8650/xiaoxin/gt/sensors.pack";

// SM8650 protection domain map (matches Linux pd-mapper & UniXNU-sheng/piano)
static const char *const kAudioSvc[] = {"avs/audio", nullptr};
static const char *const kGpsSvc[]   = {"gps/gps_service", nullptr};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd",   74u, kAudioSvc},
    {"msm/adsp/root_pd",    74u, nullptr},
    {"msm/adsp/charger_pd", 74u, nullptr},
    {"msm/adsp/sensor_pd",  74u, nullptr},
    {"msm/cdsp/root_pd",    76u, nullptr},
    {"msm/modem/root_pd",  180u, kGpsSvc},
};

struct QrtrPkt {
    uint32_t len;
    uint8_t  data[1200];
};
constexpr unsigned kQrtrRingSlots = 32u;

struct SensorsState {
    uint32_t started = 0;
    // Pack image pre-inflated from NGPUADD2 in bsd_init()
    uint8_t *packBuf = nullptr;
    uint64_t packSize = 0;
    volatile int32_t packState = -1; // -1 not ready, 0 ok, 1 absent, 2 error
    bool     packFromAddon = false;
    // FastRPC side
    Tb710fuPowerLink *rpcLink = nullptr;
    SsrCore *rpcCore = nullptr;
    IOMemoryMap *arenaMap = nullptr;
    uint8_t *arena = nullptr;
    uint8_t *bounce = nullptr;
    uint8_t *shadow = nullptr;
    volatile uint32_t rpcEvents = 0;
    volatile uint32_t rpcLinkUp = 0;
    uint32_t smmuOkMask = 0;
    char     smmuErr[64]{};
    // QRTR + SSC side
    Tb710fuPowerLink *qrtrLink = nullptr;
    QcomQrtr qrtr{};
    volatile uint32_t qrtrEvents = 0;
    volatile uint32_t qrtrLinkUp = 0;
    volatile uint32_t qrtrRingHead = 0;
    volatile uint32_t qrtrRingTail = 0;
    uint32_t qrtrDropped = 0;
    QrtrPkt *qrtrRing = nullptr;
    uint32_t servlocReqs = 0;
    uint32_t servlocAns = 0;
    // SNS service 400 & ALS state
    bool     snsUp = false;
    uint32_t snsNode = 0;
    uint32_t snsPort = 0;
    uint16_t qmiTxn = 1;
    bool     suidSent = false;
    bool     suidFound = false;
    SscSuid  alsSuid{};
    bool     subSent = false;
    bool     subAcked = false;
    uint64_t lastReqMs = 0;
    uint32_t qmiTx = 0;
    uint32_t qmiRxResp = 0;
    uint32_t qmiRxInd = 0;
    uint32_t alsEvents = 0;
    uint32_t alsLastRawBits = 0;
    volatile int32_t alsLastMlux = -1;
    uint32_t alsLastStatus = 0;
    char     lastNote[128]{};
};

static SensorsState gSens;

static inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

static uint64_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

static void wakeVar(volatile uint32_t *var, uint32_t bits)
{
    __atomic_fetch_or(var, bits, __ATOMIC_RELEASE);
    thread_wakeup((event_t)var);
}

static uint32_t waitVar(volatile uint32_t *var, uint32_t ms)
{
    uint32_t bits = __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout((event_t)var, THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(var, 0u, __ATOMIC_ACQ_REL);
}

// Convert IEEE-754 binary32 (lux) -> milli-lux using integer-only math (no FP in kernel).
// Returns false if NaN/Inf/negative.
static bool floatBitsToMilliLux(uint32_t bits, uint32_t *outMlux)
{
    const uint32_t sign = bits >> 31;
    const uint32_t exp  = (bits >> 23) & 0xffu;
    const uint32_t frac = bits & 0x7fffffu;
    if (exp == 0xffu) return false; // NaN or Inf
    if (sign) {
        if (exp == 0u && frac == 0u) { *outMlux = 0u; return true; } // -0.0
        return false;
    }
    if (exp == 0u) { *outMlux = 0u; return true; } // 0 or subnormal (< 1e-37 lux)
    const int e = (int)exp - 127;
    if (e < -12) { *outMlux = 0u; return true; }    // < 0.00024 lux
    if (e >= 17) { *outMlux = 100000000u; return true; } // >= 131072 lux -> clamp 100k lux
    const uint64_t sig = (UINT64_C(1) << 23) | frac;
    const uint64_t scaled = sig * 1000ULL; // exact integer * 1000
    const int shift = 23 - e;
    uint64_t mlux = (shift >= 0) ? ((scaled + (UINT64_C(1) << (shift - 1))) >> shift)
                                 : (scaled << (-shift));
    if (mlux > 100000000ULL) mlux = 100000000ULL;
    *outMlux = (uint32_t)mlux;
    return true;
}

// ---------------------------------------------------------------------------
// Apps SMMU Stage-1 bypass for TB710FU compute-cb@3 streams
// ---------------------------------------------------------------------------
static int applySensorSmmu()
{
    IODeviceMemory *mem = IODeviceMemory::withRange(kSmmuBase, kSmmuSize);
    IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!map) {
        strlcpy(gSens.smmuErr, "map failed", sizeof(gSens.smmuErr));
        return -12;
    }
    volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    auto rd32 = [base](uint32_t off) -> uint32_t {
        uint32_t v = *reinterpret_cast<const volatile uint32_t *>(base + off);
        dsb();
        return v;
    };
    auto wr32 = [base](uint32_t off, uint32_t v) {
        // Explicit non-wzr store for Qualcomm trapped SMMU MMIO
        volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(const_cast<uint8_t *>(base + off));
        uint32_t reg = v;
        __asm__ volatile("str %w0, [%1]\ndsb sy" :: "r"(reg), "r"(p) : "memory");
    };

    IOLock *smmuLock = tb710fu_apps_smmu_lock ? tb710fu_apps_smmu_lock() : nullptr;
    if (smmuLock) IOLockLock(smmuLock);

    int rc = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        const uint16_t sid = kSensorSids[i];
        const auto plan = pianosensors::planSmmuStream(sid, kSmmuSize, rd32);
        const uint64_t deadline = nowMs() + 50u;
        const char *err = pianosensors::applySmmuStream(plan, sid, rd32, wr32,
                                                        [deadline]() { return nowMs() >= deadline; });
        if (err) {
            snprintf(gSens.smmuErr, sizeof(gSens.smmuErr), "sid 0x%x: %s", sid, err);
            rc = -5;
            break;
        }
        gSens.smmuOkMask |= (1u << i);
    }

    if (smmuLock) IOLockUnlock(smmuLock);
    map->release();
    return rc;
}

// ---------------------------------------------------------------------------
// FastRPC GLINK callbacks & SsrOps
// ---------------------------------------------------------------------------
static void rpcLinkState(void *, int up)
{
    __atomic_store_n(&gSens.rpcLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    if (gSens.rpcCore) ssr_core_channel(gSens.rpcCore, up);
    wakeVar(&gSens.rpcEvents, kEvRpcLink);
}

static void rpcLinkReceive(void *, const uint8_t *data, uint32_t length)
{
    if (gSens.rpcCore) ssr_core_receive(gSens.rpcCore, data, length);
    wakeVar(&gSens.rpcEvents, kEvRpcRx);
}

static uint64_t rpcOpNow(void *) { return nowMs(); }
static int rpcOpSend(void *, const uint8_t *msg, uint32_t len)
{
    return (gSens.rpcLink && tb710fu_power_link_send(gSens.rpcLink, msg, len) == 0) ? 0 : -1;
}
static void rpcOpWait(void *, uint32_t ms) { (void)waitVar(&gSens.rpcEvents, ms ? ms : 1u); }
static void rpcOpTrace(void *, const char *line)
{
    if (line && line[0]) {
        strlcpy(gSens.lastNote, line, sizeof(gSens.lastNote));
        printf("TB710FU ALS: %s\n", line);
    }
}
static void rpcOpPublish(void *) { dsb(); }
static int rpcOpPrepare(void *) { return applySensorSmmu(); }
static int rpcOpPackSize(void *, uint64_t *size)
{
    const int32_t st = __atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE);
    if (st < 0) return SsrPackNotYet;
    if (st == 0) { *size = gSens.packSize; return SsrPackOk; }
    *size = 0;
    return st == 1 ? SsrPackAbsent : SsrPackError;
}
static int rpcOpPackRead(void *, uint64_t offset, void *to, uint32_t length)
{
    if (!gSens.packBuf || offset > gSens.packSize || length > gSens.packSize - offset) return -1;
    memcpy(to, gSens.packBuf + offset, length);
    return 0;
}
static void *rpcOpAlloc(void *, uint32_t bytes) { return IOMallocData(bytes); }
static int rpcOpAdmit(void *)
{
    if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) return 0;
    return 1;
}
static int rpcOpTellable(void *)
{
    if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) return 0;
    if (tb710fu_adsp_is_ready && !tb710fu_adsp_is_ready()) return 0;
    return 1;
}

static const SsrOps kRpcOps = {
    nullptr, rpcOpNow, rpcOpSend, rpcOpWait, rpcOpTrace, rpcOpPublish,
    rpcOpPrepare, rpcOpPackSize, rpcOpPackRead, rpcOpAlloc, rpcOpAdmit, rpcOpTellable,
};

static bool loadPackFallbackVfs()
{
    if (!tb710fu_fw_open || !tb710fu_fw_read || !tb710fu_fw_close) return false;
    void *fh = nullptr;
    uint64_t fsz = 0;
    if (tb710fu_fw_open(kPackFallbackPath, &fh, &fsz) != 0 || !fh || !fsz || fsz > 16u * 1024u * 1024u) {
        if (fh) tb710fu_fw_close(fh);
        return false;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData((vm_size_t)fsz));
    if (!buf) {
        tb710fu_fw_close(fh);
        return false;
    }
    const int rc = tb710fu_fw_read(fh, 0, buf, (size_t)fsz);
    tb710fu_fw_close(fh);
    if (rc != 0) {
        IOFreeData(buf, (vm_size_t)fsz);
        return false;
    }
    gSens.packBuf = buf;
    gSens.packSize = fsz;
    return true;
}

static void rpcWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb710fu-als-rpc");

    // Wait for ADSP GLINK to come up (up to 30 s)
    for (unsigned i = 0; i < 300; ++i) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            thread_terminate(current_thread());
            return;
        }
        if (tb710fu_adsp_is_ready && tb710fu_adsp_is_ready()) break;
        IOSleep(100);
    }

    // If sensors.pack wasn't in NGPUADD2, try VFS fallback once root settles
    if (__atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE) < 0) {
        bool ok = false;
        for (unsigned tries = 0; tries < 20 && !ok; ++tries) {
            ok = loadPackFallbackVfs();
            if (!ok) IOSleep(500);
        }
        __atomic_store_n(&gSens.packState, ok ? 0 : 1, __ATOMIC_RELEASE);
    }

    // Map 8 MiB FastRPC arena in unused CDSP carveout (0x9ca00000, <4 GiB)
    IODeviceMemory *m = IODeviceMemory::withRange(kArenaPa, SSR_ARENA_BYTES);
    gSens.arenaMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    if (m) m->release();
    gSens.bounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
    gSens.shadow = static_cast<uint8_t *>(IOMallocData(SSR_SHADOW_BYTES));
    if (!gSens.arenaMap || !gSens.bounce || !gSens.shadow || !gSens.rpcCore) {
        strlcpy(gSens.lastNote, "arena/shadow alloc failed", sizeof(gSens.lastNote));
        thread_terminate(current_thread());
        return;
    }
    gSens.arena = reinterpret_cast<uint8_t *>(gSens.arenaMap->getVirtualAddress());
    volatile uint64_t *z = reinterpret_cast<volatile uint64_t *>(gSens.arena);
    for (uint64_t i = 0; i < SSR_ARENA_BYTES / 8u; ++i) z[i] = 0;
    dsb();

    const SsrConfig cfg = {
        gSens.arena, kArenaPa, SSR_ARENA_BYTES, gSens.bounce,
        1u /* process id */, kContextBank, 1u /* rationed log */,
        SSR_FRAME_META, 0u /* ladder enabled */, SSR_DEADLINE_MS, gSens.shadow,
    };
    ssr_core_init(gSens.rpcCore, &kRpcOps, &cfg);
    if (__atomic_load_n(&gSens.rpcLinkUp, __ATOMIC_ACQUIRE)) {
        ssr_core_channel(gSens.rpcCore, 1);
    }

    while (ssr_core_step(gSens.rpcCore)) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            ssr_core_abort(gSens.rpcCore, "ADSP fatal");
            break;
        }
    }
    thread_terminate(current_thread());
}

// ---------------------------------------------------------------------------
// QRTR ("IPCRTR") + QCOM_SERVLOC_SERVICE (0x40) + SNS_CLIENT_SVC (400 / 0x190)
// ---------------------------------------------------------------------------
static void qrtrLinkState(void *, int up)
{
    __atomic_store_n(&gSens.qrtrLinkUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    wakeVar(&gSens.qrtrEvents, kEvQrtrUp);
}

static void qrtrLinkReceive(void *, const uint8_t *data, uint32_t length)
{
    if (!gSens.qrtrRing || !length || length > sizeof(gSens.qrtrRing[0].data)) return;
    const uint32_t head = __atomic_load_n(&gSens.qrtrRingHead, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&gSens.qrtrRingTail, __ATOMIC_ACQUIRE);
    if (head - tail >= kQrtrRingSlots) {
        gSens.qrtrDropped++;
        return;
    }
    QrtrPkt &slot = gSens.qrtrRing[head % kQrtrRingSlots];
    memcpy(slot.data, data, length);
    slot.len = length;
    __atomic_store_n(&gSens.qrtrRingHead, head + 1u, __ATOMIC_RELEASE);
    wakeVar(&gSens.qrtrEvents, kEvQrtrRx);
}

static int qrtrSendPacket(void *, const uint8_t *packet, uint32_t length)
{
    return (gSens.qrtrLink && tb710fu_power_link_send(gSens.qrtrLink, packet, length) == 0) ? 0 : -1;
}

static void onServlocReceive(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                             const uint8_t *data, uint32_t length)
{
    gSens.servlocReqs++;
    uint8_t reply[512];
    const uint32_t n = qcom_servloc_answer(kDomains, (unsigned)(sizeof(kDomains) / sizeof(kDomains[0])),
                                           data, length, reply, sizeof(reply));
    if (n) {
        if (qcom_qrtr_send_data(q, port, node, from, reply, n) == 0) {
            gSens.servlocAns++;
        }
    }
}

static void sendSscRequest(const SscSuid *suid, uint32_t msgId, const uint8_t *payload, uint32_t payloadLen)
{
    if (!gSens.snsUp) return;
    uint8_t reqPb[256];
    const uint32_t pbLen = ssc_build_request(reqPb, sizeof(reqPb), suid, msgId,
                                             SSC_DELIVERY_NO_WAKEUP, payload, payloadLen, -1);
    if (!pbLen) return;
    uint8_t qmiBuf[320];
    const uint32_t qmiLen = ssc_build_qmi_request(qmiBuf, sizeof(qmiBuf), gSens.qmiTxn++, reqPb, pbLen, -1);
    if (!qmiLen) return;
    if (qcom_qrtr_send_data(&gSens.qrtr, kQrtrSscPort, gSens.snsNode, gSens.snsPort, qmiBuf, qmiLen) == 0) {
        gSens.qmiTx++;
        gSens.lastReqMs = nowMs();
    }
}

static void onSscReceive(void *, QcomQrtr *, uint32_t, uint32_t, uint32_t,
                         const uint8_t *data, uint32_t length)
{
    SscQmi m{};
    if (ssc_qmi_parse(data, length, &m) != 0) return;
    if (m.type == SSC_QMI_RESPONSE && m.message == SSC_QMI_REQ) {
        SscResponse r{};
        if (ssc_qmi_response(&m, &r) == 0) {
            gSens.qmiRxResp++;
            if (gSens.subSent && ssc_response_ok(&r)) gSens.subAcked = true;
        }
        return;
    }
    if (m.type == SSC_QMI_INDICATION && (m.message == SSC_QMI_REPORT || m.message == SSC_QMI_JUMBO_REPORT)) {
        int hasClient = 0;
        uint64_t clientId = 0;
        const uint8_t *evMsg = nullptr;
        uint32_t evLen = 0;
        if (ssc_qmi_report(&m, &hasClient, &clientId, &evMsg, &evLen) != 0) return;
        gSens.qmiRxInd++;
        SscEvents evs{};
        if (ssc_events_open(&evs, evMsg, evLen) != 0) return;
        SscEvent ev{};
        while (ssc_events_next(&evs, &ev) == 1) {
            if (ssc_suid_equal(&evs.suid, &ssc_suid_lookup) && ev.msg_id == SSC_MSG_SUID_EVENT) {
                SscSuidEvent se{};
                if (ssc_parse_suid_event(ev.payload, ev.length, &se) == 0 &&
                    strcmp(se.data_type, "ambient_light") == 0 && se.count > 0) {
                    gSens.alsSuid = se.suid[0];
                    gSens.suidFound = true;
                    printf("TB710FU ALS: found ambient_light SUID %016llx:%016llx (count=%u)\n",
                           (unsigned long long)gSens.alsSuid.high,
                           (unsigned long long)gSens.alsSuid.low, se.count);
                }
            } else if (gSens.suidFound && ssc_suid_equal(&evs.suid, &gSens.alsSuid) &&
                       ev.msg_id == SSC_MSG_SENSOR_EVENT) {
                SscSensorEvent se{};
                if (ssc_parse_sensor_event(ev.payload, ev.length, &se) == 0 && se.count >= 1) {
                    gSens.alsLastRawBits = se.data[0];
                    gSens.alsLastStatus = (uint32_t)se.status;
                    uint32_t mlux = 0;
                    if (floatBitsToMilliLux(se.data[0], &mlux)) {
                        gSens.alsEvents++;
                        __atomic_store_n(&gSens.alsLastMlux, (int32_t)mlux, __ATOMIC_RELEASE);
                        tb710fu_backlight_auto_lux(mlux);
                    }
                }
            }
        }
    }
}

static void sscWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb710fu-als-ssc");
    qcom_qrtr_init(&gSens.qrtr, kQrtrLocalNode, qrtrSendPacket, nullptr);
    (void)qcom_qrtr_add_service(&gSens.qrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE,
                                kQrtrLocatorPort, onServlocReceive, nullptr);
    (void)qcom_qrtr_add_client(&gSens.qrtr, kQrtrSscPort, onSscReceive, nullptr);

    bool qrtrStarted = false;
    bool ramping = false;

    for (;;) {
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) {
            IOSleep(1000);
            continue;
        }
        (void)waitVar(&gSens.qrtrEvents, ramping ? 100u : 250u);

        const bool linkUp = __atomic_load_n(&gSens.qrtrLinkUp, __ATOMIC_ACQUIRE) != 0;
        if (linkUp && !qrtrStarted) {
            qcom_qrtr_start(&gSens.qrtr);
            qrtrStarted = true;
        } else if (!linkUp && qrtrStarted) {
            qrtrStarted = false;
            gSens.snsUp = false;
            gSens.suidSent = false;
            gSens.suidFound = false;
            gSens.subSent = false;
            gSens.subAcked = false;
        }

        // Drain incoming QRTR packets
        while (gSens.qrtrRing) {
            const uint32_t tail = __atomic_load_n(&gSens.qrtrRingTail, __ATOMIC_RELAXED);
            const uint32_t head = __atomic_load_n(&gSens.qrtrRingHead, __ATOMIC_ACQUIRE);
            if (tail == head) break;
            const QrtrPkt &slot = gSens.qrtrRing[tail % kQrtrRingSlots];
            (void)qcom_qrtr_receive(&gSens.qrtr, slot.data, slot.len);
            __atomic_store_n(&gSens.qrtrRingTail, tail + 1u, __ATOMIC_RELEASE);
        }
        (void)qcom_qrtr_poll(&gSens.qrtr);

        // Track QMI service 400 (SNS_CLIENT_SVC)
        const int idx = qcom_qrtr_find_remote(&gSens.qrtr, SSC_QMI_SERVICE);
        if (idx >= 0) {
            const uint32_t node = gSens.qrtr.remote[idx].node;
            const uint32_t port = gSens.qrtr.remote[idx].port;
            if (!gSens.snsUp || gSens.snsNode != node || gSens.snsPort != port) {
                gSens.snsUp = true;
                gSens.snsNode = node;
                gSens.snsPort = port;
                gSens.suidSent = false;
                gSens.suidFound = false;
                gSens.subSent = false;
                gSens.subAcked = false;
                printf("TB710FU ALS: SNS_CLIENT_SVC (0x190) announced at %u:%u\n", node, port);
            }
        }

        const uint64_t now = nowMs();
        if (gSens.snsUp) {
            if (!gSens.suidFound && (!gSens.suidSent || now - gSens.lastReqMs >= 3000u)) {
                uint8_t suidReq[64];
                const uint32_t n = ssc_build_suid_req(suidReq, sizeof(suidReq), "ambient_light", 1, 1);
                if (n) {
                    sendSscRequest(&ssc_suid_lookup, SSC_MSG_SUID_REQ, suidReq, n);
                    gSens.suidSent = true;
                }
            } else if (gSens.suidFound && !gSens.subAcked && (!gSens.subSent || now - gSens.lastReqMs >= 3000u)) {
                // On-change ambient_light subscription (msg 514, empty payload)
                sendSscRequest(&gSens.alsSuid, SSC_MSG_ON_CHANGE_CONFIG, nullptr, 0);
                gSens.subSent = true;
            }
        }

        ramping = tb710fu_backlight_auto_tick();
    }
}

} // namespace

extern "C" void tb710fu_sensors_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("tb710fu-als", &enabled, sizeof(enabled)) || !enabled)
        return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gSens.started, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    // 1. Synchronously pre-inflate sensors.pack from NGPUADD2 BEFORE native_gpu_addon_release()
    if (tb710fu_fw_open_addon && tb710fu_fw_read && tb710fu_fw_close) {
        void *fh = nullptr;
        uint64_t fsz = 0;
        if (tb710fu_fw_open_addon("sensors.pack", &fh, &fsz) == 0 && fh && fsz && fsz <= 16u * 1024u * 1024u) {
            uint8_t *buf = static_cast<uint8_t *>(IOMallocData((vm_size_t)fsz));
            if (buf && tb710fu_fw_read(fh, 0, buf, (size_t)fsz) == 0) {
                gSens.packBuf = buf;
                gSens.packSize = fsz;
                gSens.packFromAddon = true;
                __atomic_store_n(&gSens.packState, 0, __ATOMIC_RELEASE);
                printf("TB710FU ALS: pre-inflated sensors.pack from addon (%llu bytes)\n",
                       (unsigned long long)fsz);
            } else if (buf) {
                IOFreeData(buf, (vm_size_t)fsz);
            }
            tb710fu_fw_close(fh);
        }
    }

    // 2. Allocate core structures and register GLINK channels immediately so ADSP OPENs are answered
    gSens.rpcCore  = static_cast<SsrCore *>(IOMallocZeroData(sizeof(SsrCore)));
    gSens.qrtrRing = static_cast<QrtrPkt *>(IOMallocZeroData(sizeof(QrtrPkt) * kQrtrRingSlots));
    if (!gSens.rpcCore || !gSens.qrtrRing) return;

    static const Tb710fuPowerLinkClient kRpcClient  = {rpcLinkState, rpcLinkReceive};
    static const Tb710fuPowerLinkClient kQrtrClient = {qrtrLinkState, qrtrLinkReceive};
    gSens.rpcLink  = tb710fu_power_link_acquire(SSR_CHANNEL, 512u, 16u, &kRpcClient, nullptr);
    gSens.qrtrLink = tb710fu_power_link_acquire("IPCRTR", 1200u, 16u, &kQrtrClient, nullptr);

    tb710fu_backlight_auto_enable(1);

    thread_t t1 = nullptr, t2 = nullptr;
    if (kernel_thread_start(rpcWorker, nullptr, &t1) == KERN_SUCCESS) thread_deallocate(t1);
    if (kernel_thread_start(sscWorker, nullptr, &t2) == KERN_SUCCESS) thread_deallocate(t2);
}

extern "C" int32_t tb710fu_als_get_mlux(void)
{
    return __atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE);
}

extern "C" size_t tb710fu_sensors_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const SsrStatus st = gSens.rpcCore ? gSens.rpcCore->status : SsrStatus{};
    uint32_t blMlux = 0, blGoal = 0, blCur = 0;
    int32_t blTrim = 0;
    tb710fu_backlight_auto_get_info(&blMlux, &blTrim, &blGoal, &blCur);
    int n = snprintf(dst, cap,
        "TB710FU ALS: started=%u pack=(st=%d addon=%u bytes=%llu) smmu=0x%x%s%s\n"
        "rpc: ch=%u stage=%d err=%d frame=%s att=%u init=%u rel=%d calls=%u opens=%u miss=%u reads=%u ref=%u%s%s\n"
        "qrtr: ch=%u hello=%u/%u rem=%u servloc=%u/%u sns=%u(%u:%u) tx=%u resp=%u ind=%u\n"
        "als: suid=%u sub=%u/%u ev=%u mlux=%d raw=0x%08x st=%u auto=%d goal=%u cur=%u trim=%d\n",
        gSens.started, int(__atomic_load_n(&gSens.packState, __ATOMIC_ACQUIRE)),
        unsigned(gSens.packFromAddon), (unsigned long long)gSens.packSize,
        gSens.smmuOkMask, gSens.smmuErr[0] ? " err=" : "", gSens.smmuErr,
        unsigned(__atomic_load_n(&gSens.rpcLinkUp, __ATOMIC_ACQUIRE)),
        st.stage, st.error, ssr_frame_name(st.frame), st.attaches, st.inits, st.release,
        st.calls, st.opens, st.missing, st.reads, st.refused,
        st.note[0] ? " first_miss=" : "", st.note,
        unsigned(__atomic_load_n(&gSens.qrtrLinkUp, __ATOMIC_ACQUIRE)),
        unsigned(gSens.qrtr.hello_sent), unsigned(gSens.qrtr.hello_received), gSens.qrtr.remote_count,
        gSens.servlocReqs, gSens.servlocAns,
        unsigned(gSens.snsUp), gSens.snsNode, gSens.snsPort,
        gSens.qmiTx, gSens.qmiRxResp, gSens.qmiRxInd,
        unsigned(gSens.suidFound), unsigned(gSens.subSent), unsigned(gSens.subAcked),
        gSens.alsEvents, int(__atomic_load_n(&gSens.alsLastMlux, __ATOMIC_ACQUIRE)),
        gSens.alsLastRawBits, gSens.alsLastStatus, tb710fu_backlight_auto_get_enabled(),
        blGoal, blCur, blTrim);
    return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
}
