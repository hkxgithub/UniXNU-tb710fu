/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* QRTR over ADSP GLINK ("IPCRTR") + Service Locator + Qualcomm SSC Ambient Light Sensor (ALS)
 * + Smooth Auto-Brightness controller for Lenovo TB710FU (SM8650).
 *
 * Pure integer C (-mgeneral-regs-only safe): no floating-point instructions.
 * Sysctls:
 *   hw.tb710fu_als_lux          (RO int)    current ambient light in lux (-1 if no sample yet)
 *   hw.tb710fu_als_status       (RO string) QRTR + SSC + auto-brightness diagnostics
 *   kern.tb710fu_auto_brightness (RW int)   1 = auto-brightness enabled (default), 0 = disabled
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>

#include "QcomQrtr.h"
#include "Tb710fuPowerLink.h"

extern int tb710fu_backlight_panel_get(int *percent) __attribute__((weak_import));
extern int tb710fu_backlight_panel_set(int percent) __attribute__((weak_import));

enum {
    kLocalNode = 1,
    kLocatorPort = 1,
    kSscPort = 2,
    kSscService = 0x190u,       /* Qualcomm SNS_CLIENT_SVC (400) */
    kQmiSscReq = 0x0020u,
    kQmiSscIndSmall = 0x0021u,
    kQmiSscIndLarge = 0x0022u,
    kMsgReqSuid = 512u,
    kMsgReqEnableOnChange = 514u,
    kMsgRespSuid = 768u,
    kMsgSensorEvent = 1025u,
};

static const char *const kAudioSvc[] = {"avs/audio", NULL};
static const char *const kGpsSvc[] = {"gps/gps_service", NULL};
static const QcomPdDomain kDomains[] = {
    {"msm/adsp/audio_pd", 74, kAudioSvc},
    {"msm/adsp/root_pd", 74, NULL},
    {"msm/adsp/charger_pd", 74, NULL},
    {"msm/adsp/sensor_pd", 74, NULL},
    {"msm/cdsp/root_pd", 76, NULL},
    {"msm/modem/root_pd", 180, kGpsSvc},
};

static QcomQrtr gQrtr;
static Tb710fuPowerLink *gLink;

static volatile int32_t gQrtrStage;     /* 1=registered, 2=link up, 3=hello, -1=failed */
static volatile int32_t gLocReq;
static volatile int32_t gLocAns;
static volatile int32_t gSscFound;
static volatile uint32_t gSscNode;
static volatile uint32_t gSscPortRemote;
static volatile uint16_t gQmiTxn = 1;

static volatile int32_t gSuidQueried;
static volatile int32_t gSuidReady;
static volatile uint64_t gAlsUidLow;
static volatile uint64_t gAlsUidHigh;
static volatile int32_t gAlsSubscribed;
static volatile uint32_t gSscIndCount;
static volatile uint32_t gLastIndMsg;
static volatile uint32_t gLastTlvLen;
static volatile uint32_t gLastPbMsgId;
static volatile uint32_t gLastPbPayLen;
static uint8_t gLastTlvHex[16];
static volatile uint32_t gAlsEventCount;
static volatile int32_t gAlsLux = -1;
static volatile int32_t gAlsCentilux = -1;
static volatile int32_t gAlsAccuracy = -1;

static volatile int32_t gAutoBrightness = 1;
static int32_t gLastSetPct = -1;
static int32_t gUserOffset = 0;
static int32_t gUserOverrideLux = -1;
static int32_t gTargetPct = -1;
static uint32_t gRetryTicks = 0;

/* ---- little-endian & protobuf helpers ---- */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16); }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t pb_put_varint(uint8_t *dst, uint32_t cap, uint32_t off, uint64_t v)
{
    do {
        if (off >= cap) return cap;
        uint8_t b = (uint8_t)(v & 0x7fu);
        v >>= 7;
        if (v) b |= 0x80u;
        dst[off++] = b;
    } while (v);
    return off;
}

static uint32_t pb_put_tag(uint8_t *dst, uint32_t cap, uint32_t off, uint32_t field, uint32_t wire)
{
    return pb_put_varint(dst, cap, off, ((uint64_t)field << 3) | (wire & 7u));
}

static uint32_t pb_put_bytes(uint8_t *dst, uint32_t cap, uint32_t off, uint32_t field, const uint8_t *src, uint32_t len)
{
    off = pb_put_tag(dst, cap, off, field, 2u);
    off = pb_put_varint(dst, cap, off, len);
    if (off + len > cap) return cap;
    if (len) memcpy(dst + off, src, len);
    return off + len;
}

static int pb_read_varint(const uint8_t *src, uint32_t len, uint32_t *off, uint64_t *out)
{
    uint64_t val = 0;
    unsigned shift = 0;
    while (*off < len && shift < 64u) {
        const uint8_t b = src[(*off)++];
        val |= (uint64_t)(b & 0x7fu) << shift;
        if (!(b & 0x80u)) { *out = val; return 0; }
        shift += 7;
    }
    return -1;
}

static int pb_skip(const uint8_t *src, uint32_t len, uint32_t *off, uint32_t wire)
{
    uint64_t v = 0;
    switch (wire) {
    case 0: return pb_read_varint(src, len, off, &v);
    case 1: if (*off + 8u > len) return -1; *off += 8u; return 0;
    case 2:
        if (pb_read_varint(src, len, off, &v)) return -1;
        if (v > len - *off) return -1;
        *off += (uint32_t)v;
        return 0;
    case 5: if (*off + 4u > len) return -1; *off += 4u; return 0;
    default: return -1;
    }
}

/* Pure integer IEEE-754 binary32 -> centilux (lux * 100), clamped to [0, 10000000]. */
static int32_t ieee754_f32_to_centilux(uint32_t bits)
{
    if (bits & 0x80000000u) return 0; /* negative or -0.0 */
    const int32_t exp_raw = (int32_t)((bits >> 23) & 0xffu);
    if (exp_raw == 0) return 0;        /* zero or subnormal (< 1e-38) */
    if (exp_raw == 0xff) return 0;     /* Inf / NaN */
    const int32_t exp = exp_raw - 127;
    const uint64_t mant = (uint64_t)((bits & 0x7fffffu) | 0x800000u);
    /* value = mant * 2^(exp - 23); centilux = mant * 100 * 2^(exp - 23) */
    const int32_t shift = exp - 23;
    uint64_t clux = 0;
    if (shift >= 0) {
        if (shift >= 24) return 10000000;
        clux = (mant * 100ULL) << shift;
    } else {
        const unsigned rshift = (unsigned)(-shift);
        if (rshift >= 40u) return 0;
        clux = ((mant * 100ULL) + (1ULL << (rshift - 1u))) >> rshift;
    }
    if (clux > 10000000ULL) clux = 10000000ULL;
    return (int32_t)clux;
}

/* ---- SSC request builder (libssc ARRAY TLV framing) ---- */

static int ssc_send_envelope(uint64_t uid_lo, uint64_t uid_hi, uint32_t msg_id,
                             const uint8_t *inner_pb, uint32_t inner_len)
{
    if (!gSscFound || !gQrtr.hello_received) return -1;

    /* Uid: field 1 fixed64 low, field 2 fixed64 high (18 bytes) */
    uint8_t uid_buf[20];
    uint32_t uid_len = 0;
    uid_buf[uid_len++] = (1u << 3) | 1u; wr64(uid_buf + uid_len, uid_lo); uid_len += 8;
    uid_buf[uid_len++] = (2u << 3) | 1u; wr64(uid_buf + uid_len, uid_hi); uid_len += 8;

    /* ClientConfig: field 1 int32 processor=1 (APSS), field 2 int32 suspend_mode=0 (wakeup) */
    const uint8_t cfg_buf[4] = { (1u << 3) | 0u, 1u, (2u << 3) | 0u, 0u };

    /* EnvelopeBody: optional field 2 bytes payload */
    uint8_t body_buf[128];
    uint32_t body_len = 0;
    if (inner_pb && inner_len) {
        body_len = pb_put_bytes(body_buf, sizeof body_buf, 0, 2u, inner_pb, inner_len);
        if (body_len >= sizeof body_buf) return -1;
    }

    /* Envelope: 1=uid, 2=fixed32 msg_id, 3=config, 4=body */
    uint8_t env_buf[256];
    uint32_t env_len = 0;
    env_len = pb_put_bytes(env_buf, sizeof env_buf, env_len, 1u, uid_buf, uid_len);
    env_len = pb_put_tag(env_buf, sizeof env_buf, env_len, 2u, 5u);
    if (env_len + 4u > sizeof env_buf) return -1;
    wr32(env_buf + env_len, msg_id); env_len += 4u;
    env_len = pb_put_bytes(env_buf, sizeof env_buf, env_len, 3u, cfg_buf, sizeof cfg_buf);
    env_len = pb_put_bytes(env_buf, sizeof env_buf, env_len, 4u, body_buf, body_len);
    if (env_len >= sizeof env_buf) return -1;

    /* QMI 0x0020 request:
     *   TLV 0x01 (ARRAY): type(1) + outer_len(2, env_len + 2) + inner_len(2, env_len) + env_buf
     *   TLV 0x10 (INT8):  type(1) + len(2, 1) + 0x00 (small report)
     */
    uint8_t qmi[320];
    const uint32_t tlv1_bytes = 3u + 2u + env_len;
    const uint32_t tlv10_bytes = 4u;
    const uint32_t payload_len = tlv1_bytes + tlv10_bytes;
    if (QCOM_QMI_HEADER + payload_len > sizeof qmi) return -1;

    const uint16_t txn = gQmiTxn++;
    qmi[0] = QCOM_QMI_REQUEST;
    wr16(qmi + 1, txn);
    wr16(qmi + 3, kQmiSscReq);
    wr16(qmi + 5, payload_len);

    uint8_t *p = qmi + QCOM_QMI_HEADER;
    p[0] = 0x01u;
    wr16(p + 1, env_len + 2u);
    wr16(p + 3, env_len);
    memcpy(p + 5, env_buf, env_len);
    p += tlv1_bytes;

    p[0] = 0x10u;
    wr16(p + 1, 1u);
    p[3] = 0x00u;

    return qcom_qrtr_send_data(&gQrtr, kSscPort, gSscNode, gSscPortRemote, qmi, QCOM_QMI_HEADER + payload_len);
}

static int ssc_query_suid(const char *data_type)
{
    uint8_t q[48];
    uint32_t len = 0;
    const uint32_t slen = data_type ? (uint32_t)strlen(data_type) : 0u;
    len = pb_put_bytes(q, sizeof q, len, 1u, (const uint8_t *)(data_type ? data_type : ""), slen);
    return ssc_send_envelope(0xABABABABABABABABULL, 0xABABABABABABABABULL, kMsgReqSuid, q, len);
}

static int ssc_query_ambient_light_suid(void)
{
    return ssc_query_suid("ambient_light");
}

static int ssc_enable_als_on_change(void)
{
    if (!gSuidReady) return -1;
    return ssc_send_envelope(gAlsUidLow, gAlsUidHigh, kMsgReqEnableOnChange, NULL, 0);
}

/* ---- SSC indication parsers ---- */

static int parse_uid(const uint8_t *buf, uint32_t len, uint64_t *lo, uint64_t *hi)
{
    uint32_t off = 0;
    int has_lo = 0, has_hi = 0;
    while (off < len) {
        uint64_t tag = 0;
        if (pb_read_varint(buf, len, &off, &tag)) return -1;
        const uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
        if (field == 1u && wire == 1u && off + 8u <= len) {
            *lo = rd64(buf + off); off += 8u; has_lo = 1;
        } else if (field == 2u && wire == 1u && off + 8u <= len) {
            *hi = rd64(buf + off); off += 8u; has_hi = 1;
        } else if (pb_skip(buf, len, &off, wire)) {
            return -1;
        }
    }
    return (has_lo && has_hi) ? 0 : -1;
}

static void parse_suid_reply(const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    char dtype[32];
    dtype[0] = '\0';
    uint32_t suid_cnt = 0;
    uint64_t first_lo = 0, first_hi = 0;
    while (off < len) {
        uint64_t tag = 0;
        if (pb_read_varint(buf, len, &off, &tag)) break;
        const uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
        if (field == 1u && wire == 2u) {
            uint64_t sublen = 0;
            if (pb_read_varint(buf, len, &off, &sublen) || sublen > len - off) break;
            const uint32_t cp = sublen < sizeof(dtype) - 1u ? (uint32_t)sublen : (uint32_t)(sizeof(dtype) - 1u);
            if (cp) memcpy(dtype, buf + off, cp);
            dtype[cp] = '\0';
            off += (uint32_t)sublen;
        } else if (field == 2u && wire == 2u) {
            uint64_t sublen = 0;
            if (pb_read_varint(buf, len, &off, &sublen) || sublen > len - off) break;
            uint64_t lo = 0, hi = 0;
            if (!parse_uid(buf + off, (uint32_t)sublen, &lo, &hi) && (lo || hi)) {
                if (suid_cnt == 0u) { first_lo = lo; first_hi = hi; }
                suid_cnt++;
            }
            off += (uint32_t)sublen;
        } else if (pb_skip(buf, len, &off, wire)) {
            break;
        }
    }
    if (gSscIndCount <= 8u) {
        printf("TB710FU als: suid reply dtype=\"%s\" count=%u first=%016llx:%016llx\n",
               dtype, suid_cnt, (unsigned long long)first_hi, (unsigned long long)first_lo);
    }
    if (suid_cnt > 0u && strcmp(dtype, "ambient_light") == 0) {
        gAlsUidLow = first_lo;
        gAlsUidHigh = first_hi;
        gSuidReady = 1;
        if (!gAlsSubscribed && !ssc_enable_als_on_change()) {
            gAlsSubscribed = 1;
        }
    }
}

static void parse_light_sample(const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    int got_lux = 0;
    uint32_t lux_bits = 0;
    int32_t acc = -1;
    while (off < len) {
        uint64_t tag = 0;
        if (pb_read_varint(buf, len, &off, &tag)) break;
        const uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
        if (field == 1u && wire == 5u && off + 4u <= len) {
            if (!got_lux) { lux_bits = rd32(buf + off); got_lux = 1; }
            off += 4u;
        } else if (field == 1u && wire == 2u) {
            uint64_t sublen = 0;
            if (pb_read_varint(buf, len, &off, &sublen) || sublen > len - off) break;
            if (!got_lux && sublen >= 4u) { lux_bits = rd32(buf + off); got_lux = 1; }
            off += (uint32_t)sublen;
        } else if (field == 2u && wire == 0u) {
            uint64_t v = 0;
            if (pb_read_varint(buf, len, &off, &v)) break;
            acc = (int32_t)v;
        } else if (pb_skip(buf, len, &off, wire)) {
            break;
        }
    }
    if (got_lux) {
        const int32_t clux = ieee754_f32_to_centilux(lux_bits);
        gAlsCentilux = clux;
        gAlsLux = (clux + 50) / 100;
        if (acc >= 0) gAlsAccuracy = acc;
        gAlsEventCount++;
    }
}

static void parse_reply_body(const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    uint32_t msg_id = 0;
    const uint8_t *payload = NULL;
    uint32_t payload_len = 0;
    while (off < len) {
        uint64_t tag = 0;
        if (pb_read_varint(buf, len, &off, &tag)) return;
        const uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
        if (field == 1u && wire == 5u && off + 4u <= len) {
            msg_id = rd32(buf + off); off += 4u;
        } else if (field == 3u && wire == 2u) {
            uint64_t sublen = 0;
            if (pb_read_varint(buf, len, &off, &sublen) || sublen > len - off) return;
            payload = buf + off;
            payload_len = (uint32_t)sublen;
            off += (uint32_t)sublen;
        } else if (pb_skip(buf, len, &off, wire)) {
            return;
        }
    }
    gLastPbMsgId = msg_id;
    gLastPbPayLen = payload_len;
    if (!payload) return;
    if (msg_id == kMsgRespSuid) parse_suid_reply(payload, payload_len);
    else if (msg_id == kMsgSensorEvent) parse_light_sample(payload, payload_len);
}

static void parse_ssc_reply(const uint8_t *buf, uint32_t len)
{
    uint32_t off = 0;
    while (off < len) {
        uint64_t tag = 0;
        if (pb_read_varint(buf, len, &off, &tag)) return;
        const uint32_t field = (uint32_t)(tag >> 3), wire = (uint32_t)(tag & 7u);
        if (field == 2u && wire == 2u) {
            uint64_t sublen = 0;
            if (pb_read_varint(buf, len, &off, &sublen) || sublen > len - off) return;
            parse_reply_body(buf + off, (uint32_t)sublen);
            off += (uint32_t)sublen;
        } else if (pb_skip(buf, len, &off, wire)) {
            return;
        }
    }
}

/* ---- QRTR callbacks ---- */

static int qrtr_send_cb(void *ctx, const uint8_t *packet, uint32_t length)
{
    (void)ctx;
    return (gLink && !tb710fu_power_link_send(gLink, packet, length)) ? 0 : -1;
}

static void servloc_recv(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                         const uint8_t *data, uint32_t length)
{
    (void)ctx;
    uint8_t answer[512];
    gLocReq++;
    const uint32_t n = qcom_servloc_answer(kDomains, (unsigned)(sizeof kDomains / sizeof kDomains[0]),
                                           data, length, answer, sizeof answer);
    if (n && !qcom_qrtr_send_data(q, port, node, from, answer, n)) gLocAns++;
}

static void ssc_recv(void *ctx, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
                     const uint8_t *data, uint32_t length)
{
    (void)ctx; (void)q; (void)port; (void)node; (void)from;
    QcomQmiMessage m;
    if (qcom_qmi_parse(data, length, &m)) return;
    if (m.type == QCOM_QMI_INDICATION && (m.message == kQmiSscIndSmall || m.message == kQmiSscIndLarge)) {
        gSscIndCount++;
        gLastIndMsg = m.message;
        uint32_t tlv_len = 0;
        const uint8_t *tlv = qcom_qmi_tlv(&m, 0x02u, &tlv_len);
        gLastTlvLen = tlv_len;
        if (tlv && tlv_len > 0u) {
            const uint32_t cp = tlv_len < sizeof gLastTlvHex ? tlv_len : (uint32_t)sizeof gLastTlvHex;
            memcpy(gLastTlvHex, tlv, cp);
        }
        /* ARRAY TLV: first 2 bytes are inner_len (LE), followed by protobuf Reply */
        if (tlv && tlv_len > 2u) {
            uint32_t inner_len = rd16(tlv);
            if (inner_len <= tlv_len - 2u) {
                parse_ssc_reply(tlv + 2u, inner_len);
            }
        }
    }
}

static void check_ssc_service(void)
{
    if (gQrtr.hello_received && gQrtrStage == 2) gQrtrStage = 3;
    const int idx = qcom_qrtr_find_remote(&gQrtr, kSscService);
    if (idx >= 0) {
        gSscNode = gQrtr.remote[idx].node;
        gSscPortRemote = gQrtr.remote[idx].port;
        gSscFound = 1;
        if (!gSuidQueried) {
            for (uint32_t ri = 0; ri < gQrtr.remote_count; ++ri) {
                printf("TB710FU als: qrtr remote[%u] svc=0x%x inst=0x%x @ %u:%u\n",
                       ri, gQrtr.remote[ri].service, gQrtr.remote[ri].instance,
                       gQrtr.remote[ri].node, gQrtr.remote[ri].port);
            }
            if (!ssc_query_ambient_light_suid()) gSuidQueried = 1;
            (void)ssc_query_suid("");
            (void)ssc_query_suid("accel");
            (void)ssc_query_suid("registry");
        }
    }
}

static void link_state_cb(void *ctx, int up)
{
    (void)ctx;
    if (up) {
        gQrtr.hello_sent = gQrtr.hello_received = 0;
        gQrtr.remote_count = 0;
        gQrtr.remote_node = QCOM_QRTR_NODE_BROADCAST;
        gSscFound = 0;
        gSuidQueried = 0;
        gSuidReady = 0;
        gAlsSubscribed = 0;
        gQrtrStage = 2;
        qcom_qrtr_start(&gQrtr);
    } else {
        gQrtrStage = 1;
        gSscFound = 0;
    }
}

static void link_recv_cb(void *ctx, const uint8_t *data, uint32_t length)
{
    (void)ctx;
    qcom_qrtr_receive(&gQrtr, data, length);
    check_ssc_service();
}

/* ---- Piecewise log-like lux -> panel brightness (%) curve ---- */

static int32_t lux_to_percent(int32_t lux)
{
    static const struct { int32_t lux; int32_t pct; } kCurve[] = {
        {    0,  10 },
        {    5,  14 },
        {   25,  28 },
        {  100,  50 },
        {  400,  72 },
        { 1500,  90 },
        { 5000, 100 },
    };
    if (lux <= kCurve[0].lux) return kCurve[0].pct;
    const unsigned n = (unsigned)(sizeof kCurve / sizeof kCurve[0]);
    if (lux >= kCurve[n - 1u].lux) return kCurve[n - 1u].pct;
    for (unsigned i = 1; i < n; ++i) {
        if (lux <= kCurve[i].lux) {
            const int32_t x0 = kCurve[i - 1u].lux, x1 = kCurve[i].lux;
            const int32_t y0 = kCurve[i - 1u].pct, y1 = kCurve[i].pct;
            return y0 + ((lux - x0) * (y1 - y0)) / (x1 - x0);
        }
    }
    return 100;
}

/* Called every ~80 ms from the tb710fu-als worker thread in Tb710fuAdsp.cpp. */
void tb710fu_qrtr_als_tick(void)
{
    /* Retry SUID query or ALS subscribe every ~3 seconds if SSC is up but not streaming yet. */
    if (gSscFound && !gAlsEventCount) {
        if (++gRetryTicks >= 38u) {
            gRetryTicks = 0;
            if (!gSuidReady) {
                (void)ssc_query_ambient_light_suid();
            } else {
                (void)ssc_enable_als_on_change();
                gAlsSubscribed = 1;
            }
        }
    }

    if (!gAutoBrightness || gAlsLux < 0 || !tb710fu_backlight_panel_get || !tb710fu_backlight_panel_set)
        return;

    int cur = 0;
    if (tb710fu_backlight_panel_get(&cur) != 0) return;

    const int32_t lux = gAlsLux;
    const int32_t basePct = lux_to_percent(lux);

    /* Detect manual user brightness override and preserve offset until lux shifts >40%. */
    if (gLastSetPct >= 0) {
        const int32_t diff = cur - gLastSetPct;
        if (diff >= 3 || diff <= -3) {
            gUserOffset = cur - basePct;
            gUserOverrideLux = lux;
            gLastSetPct = cur;
            gTargetPct = cur;
            return;
        }
    }
    if (gUserOverrideLux >= 0) {
        const int32_t ref = gUserOverrideLux > 10 ? gUserOverrideLux : 10;
        const int32_t delta = lux > gUserOverrideLux ? (lux - gUserOverrideLux) : (gUserOverrideLux - lux);
        if (delta * 10 > ref * 4) {
            /* Ambient lighting changed significantly (>40%): gently decay user offset. */
            gUserOffset /= 2;
            gUserOverrideLux = lux;
        }
    }

    int32_t target = basePct + gUserOffset;
    if (target < 5) target = 5;
    if (target > 100) target = 100;
    gTargetPct = target;

    const int32_t err = target - cur;
    if (err >= -2 && err <= 2) return;

    int32_t step = err > 2 ? 2 : (err < -2 ? -2 : err);
    int32_t next = cur + step;
    if (next < 5) next = 5;
    if (next > 100) next = 100;
    if (tb710fu_backlight_panel_set(next) == 0) {
        gLastSetPct = next;
    }
}

void tb710fu_qrtr_als_start(void)
{
    static const Tb710fuPowerLinkClient client = { link_state_cb, link_recv_cb };
    if (gLink) return;
    qcom_qrtr_init(&gQrtr, kLocalNode, qrtr_send_cb, NULL);
    qcom_qrtr_add_service(&gQrtr, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, kLocatorPort, servloc_recv, NULL);
    qcom_qrtr_add_service(&gQrtr, 0, 0, kSscPort, ssc_recv, NULL);
    gLink = tb710fu_power_link_acquire("IPCRTR", 1024, 8, &client, NULL);
    gQrtrStage = gLink ? 1 : -1;
}

/* ---- sysctls ---- */

static int als_lux_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int32_t val = gAlsLux;
    return SYSCTL_OUT(req, &val, sizeof val);
}

static int auto_brightness_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int32_t val = gAutoBrightness;
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr) {
        gAutoBrightness = val ? 1 : 0;
        gLastSetPct = -1;
        gUserOffset = 0;
        gUserOverrideLux = -1;
    }
    return err;
}

extern volatile int32_t native_tb710fu_adsp_stats[16];
extern char native_tb710fu_adsp_text[96];

static int als_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    char buf[384];
    snprintf(buf, sizeof buf,
             "qrtr=%d rx=%u tx=%u loc=%d/%d rem=%u ssc=%d(%u:%u) suid=%d sub=%d ind=%u(m=%#x,tl=%u,pb=%u/%u,%02x%02x%02x%02x%02x%02x%02x%02x) ev=%u lux=%d.%02d acc=%d auto=%d tgt=%d set=%d",
             (int)gQrtrStage, gQrtr.rx_packets, gQrtr.tx_packets,
             (int)gLocReq, (int)gLocAns, gQrtr.remote_count,
             (int)gSscFound, gSscNode, gSscPortRemote,
             (int)gSuidReady, (int)gAlsSubscribed,
             gSscIndCount, gLastIndMsg, gLastTlvLen, gLastPbMsgId, gLastPbPayLen,
             gLastTlvHex[0], gLastTlvHex[1], gLastTlvHex[2], gLastTlvHex[3],
             gLastTlvHex[4], gLastTlvHex[5], gLastTlvHex[6], gLastTlvHex[7],
             gAlsEventCount,
             gAlsCentilux >= 0 ? (int)(gAlsCentilux / 100) : -1,
             gAlsCentilux >= 0 ? (int)(gAlsCentilux % 100) : 0,
             (int)gAlsAccuracy, (int)gAutoBrightness, (int)gTargetPct, (int)gLastSetPct);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, tb710fu_als_lux,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, als_lux_sysctl, "I", "TB710FU ambient light sensor reading in lux");

SYSCTL_PROC(_hw, OID_AUTO, tb710fu_als_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, als_status_sysctl, "A", "TB710FU QRTR SSC ambient light & auto-brightness status");

extern int tb710fu_adsp_trigger_als(int start);

static int als_start_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp; (void)arg1; (void)arg2;
    int val = tb710fu_adsp_trigger_als(0);
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (!err && req->newptr && val) {
        (void)tb710fu_adsp_trigger_als(1);
    }
    return err;
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_qrtr_auto_brightness,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, auto_brightness_sysctl, "I", "TB710FU legacy QRTR ALS auto-brightness (0=off, 1=on)");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_als_start,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, als_start_sysctl, "I", "Trigger TB710FU QRTR ALS auto-brightness on demand");
