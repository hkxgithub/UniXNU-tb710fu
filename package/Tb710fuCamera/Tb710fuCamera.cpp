// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo TB710FU (SM8650Q-AB) Camera Subsystem Driver:
//   - Rear  camera (qcom,cam-sensor0): OmniVision OV13B10 (13MP, CCI0 M1, 7-bit 0x36, ID 0x560d42,
//     CSIPHY4 0x0acec000, MCLK4 GPIO104 @ 19.2 MHz, RST GPIO82, 2080x1170 RAW10 GRBG)
//     + Giantec GT9772B VCM actuator (CCI0 M1, 7-bit 0x0c, VAF ldob9 2.8V)
//   - Front camera (qcom,cam-sensor1): GalaxyCore GC13A2 (13MP, CCI0 M0, 7-bit 0x39, ID 0x13a2,
//     CSIPHY1 0x0ace6000, MCLK1 GPIO101 @ 19.2 MHz, RST GPIO7 [EGPIO], 2104x1560 RAW10 GRBG)
//   - Capture path: CSIPHY4/1 (v2.2.0 4-lane D-PHY) -> CSID-lite0 (0xaccb000) -> VFE-lite0 RDI0 WM0 (0xaccc400)
//   - Apps SMMU (0x15000000): Stage-1 bypass for msm_cam_smmu_ife (SID 0x800, 0x820)
//   - On-demand power management: camera-exclusive LDOs & MCLKs stay OFF whenever idle.
//   - Shared PMIC LDOs NEVER disabled: ldob11 (DSI display), ldob15 (Wi-Fi/audio), ldoi3 (USB PHYs).
//   - Gated by boot-arg tb710fu-cam=1 (default off).
//
// Provenance: SM8650 CamSS bring-up adapted from breezeczz/UniXNU-caihong PadCamera.cpp
// (BSD-2-Clause-Patent); TB710FU hardware mapping from stock dtbo_18.dts (SM8650Q-AB MTP);
// OV13B10/GC13A2/GT9772B register sequences from Lenovo-Yoga-Tab-Plus/linux-lapis.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <string.h>
#include "QcomRpmh.h"
#include "Tb710fuCamera.h"
#include "Tb710fuCameraTables.h"

extern "C" IOLock *tb710fu_rpmh_tcs2_lock(void) __attribute__((weak_import));
extern "C" uint32_t tb710fu_rpmh_irq_update(uintptr_t, uint32_t, uint32_t) __attribute__((weak_import));
extern "C" IOLock *tb710fu_apps_smmu_lock(void) __attribute__((weak_import));

namespace {

constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint64_t kTlmmBase     = 0x0f100000ULL;
constexpr uint64_t kSmmuBase     = 0x15000000ULL;
constexpr uint32_t kSmmuSize     = 0x00100000u;
constexpr uint64_t kRscBase      = 0x17a20000ULL;
constexpr uint64_t kRscTcs       = 0x00000d00ULL;
constexpr uint64_t kCmdDbBase    = 0x81c60000ULL;
constexpr uint32_t kCmdDbSize    = 0x00020000u;
constexpr unsigned kOwnedTcs     = 2;
constexpr uint16_t kLevelNominal = 256;

constexpr uint64_t kCamCcBase    = 0x0ade0000ULL;
constexpr uint32_t kCamCcSize    = 0x00020000u;
constexpr uint64_t kCamCpasBase  = 0x0ac13000ULL;
constexpr uint64_t kCamCci0Base  = 0x0ac15000ULL;
constexpr uint64_t kCsiphy1Base  = 0x0ace6000ULL;
constexpr uint64_t kCsiphy4Base  = 0x0acec000ULL;
constexpr uint64_t kIfeLite0Base = 0x0accb000ULL; // CSID-lite0 +0x0000, VFE-lite0 +0x1000

// GCC camera CBCRs (gcc-pineapple.c)
constexpr uint32_t kGccCamAhb    = 0x26004u;
constexpr uint32_t kGccCamQmipN  = 0x26008u;
constexpr uint32_t kGccCamQmipR  = 0x2600cu;
constexpr uint32_t kGccCamHfAxi  = 0x26010u;
constexpr uint32_t kGccCamSfAxi  = 0x2601cu;
constexpr uint32_t kGccCamXo     = 0x26028u;

// CAM_CC offsets (camcc-pineapple.c)
constexpr uint32_t kCamPll0           = 0x0000u; // Lucid OLE (1200 main / 600 even / 400 odd)
constexpr uint32_t kCamFastAhbRcg     = 0x10018u;
constexpr uint32_t kCamSlowAhbRcg     = 0x10034u;
constexpr uint32_t kCamCphyRxRcg      = 0x1104cu;
constexpr uint32_t kCamIfeLiteRcg     = 0x13000u;
constexpr uint32_t kCamIfeLiteCbcr    = 0x13018u;
constexpr uint32_t kCamCpasIfeLiteCb  = 0x13024u;
constexpr uint32_t kCamIfeLiteCsidRcg = 0x13028u;
constexpr uint32_t kCamIfeLiteCsidCb  = 0x13040u;
constexpr uint32_t kCamIfeLiteCphyCb  = 0x1304cu;
constexpr uint32_t kCamIfeLiteAhbCb   = 0x13050u;
constexpr uint32_t kCamIcpRcg         = 0x131a4u;
constexpr uint32_t kCamIcpCbcr        = 0x131bcu;
constexpr uint32_t kCamIcpAhbCbcr     = 0x131c8u;
constexpr uint32_t kCamCci0Rcg        = 0x131ccu;
constexpr uint32_t kCamCci0Cbcr       = 0x131e4u;
constexpr uint32_t kCamCpasAhbCbcr    = 0x13220u;
constexpr uint32_t kCamCpasFastAhbCb  = 0x1322cu;
constexpr uint32_t kCamCsidRcg        = 0x13238u;
constexpr uint32_t kCamCsidCbcr       = 0x13250u;
constexpr uint32_t kCamNocAxiRtRcg    = 0x1325cu;
constexpr uint32_t kCamNocAxiRtCbcr   = 0x13274u;
constexpr uint32_t kCamNocAxiNrtCbcr  = 0x13284u;
constexpr uint32_t kCamNocDcdXoCbcr   = 0x13290u;
constexpr uint32_t kCamNocXoCbcr      = 0x13294u;
constexpr uint32_t kCamQdssDebugXoCb  = 0x132b8u;
constexpr uint32_t kCamTitanTopGdscr  = 0x132bcu;
constexpr uint32_t kCamCoreAhbCbcr    = 0x132d0u;
constexpr uint32_t kCamXoRcg          = 0x132d4u;
constexpr uint32_t kCamGdscClkCbcr    = 0x132ecu;
constexpr uint32_t kCamTitanShiftCb   = 0x1330cu;
constexpr uint32_t kCamDrvXoCb        = 0x13314u;
constexpr uint32_t kCamDrvAhbCb       = 0x13318u;
constexpr uint32_t kCamMclk1Rcg       = 0x1501cu;
constexpr uint32_t kCamMclk1Cbcr      = 0x15034u;
constexpr uint32_t kCamMclk4Rcg       = 0x15070u;
constexpr uint32_t kCamMclk4Cbcr      = 0x15088u;
constexpr uint32_t kCamCsi1TimerRcg   = 0x15104u;
constexpr uint32_t kCamCsi1TimerCbcr  = 0x1511cu;
constexpr uint32_t kCamCsiphy1Cbcr    = 0x15120u;
constexpr uint32_t kCamCsi4TimerRcg   = 0x15164u;
constexpr uint32_t kCamCsi4TimerCbcr  = 0x1517cu;
constexpr uint32_t kCamCsiphy4Cbcr    = 0x15180u;

// CCI0 register offsets (cam_cci_hwreg.h)
constexpr uint32_t kCciHwVersion      = 0x0000u;
constexpr uint32_t kCciResetCmd       = 0x0004u;
constexpr uint32_t kCciQueueStart     = 0x0008u;
constexpr uint32_t kCciHaltReq        = 0x0034u;
constexpr uint32_t kCciM0SclCtl       = 0x0100u;
constexpr uint32_t kCciM0SdaCtl0      = 0x0104u;
constexpr uint32_t kCciM0SdaCtl1      = 0x0108u;
constexpr uint32_t kCciM0SdaCtl2      = 0x010cu;
constexpr uint32_t kCciM0MiscCtl      = 0x0110u;
constexpr uint32_t kCciM0ReadData     = 0x0118u;
constexpr uint32_t kCciM0ReadBufLvl   = 0x011cu;
constexpr uint32_t kCciQ0LoadData     = 0x0310u;
constexpr uint32_t kCciQ0ExecCnt      = 0x0300u;
constexpr uint32_t kCciQ0CurCnt       = 0x0304u;
constexpr uint32_t kCciIrqGlobalClr   = 0x0c00u;
constexpr uint32_t kCciIrqMask0       = 0x0c04u;
constexpr uint32_t kCciIrqClear0      = 0x0c08u;
constexpr uint32_t kCciIrqStatus0     = 0x0c0cu;
constexpr uint32_t kCciIrqMask1       = 0x0c10u;
constexpr uint32_t kCciIrqClear1      = 0x0c14u;

constexpr uint32_t kCciCmdSetParam      = 1u;
constexpr uint32_t kCciCmdLock          = 6u;
constexpr uint32_t kCciCmdUnlock        = 7u;
constexpr uint32_t kCciCmdReport        = 8u;
constexpr uint32_t kCciCmdWrite         = 9u;
constexpr uint32_t kCciCmdRead          = 10u;
constexpr uint32_t kCciCmdWriteDisableP = 11u;

// Sensor I2C 7-bit addresses on TB710FU
constexpr uint8_t kRearOv13b10Sid  = 0x36u;
constexpr uint8_t kRearGt9772Sid   = 0x0cu;
constexpr uint8_t kFrontGc13a2Sid  = 0x39u;

// LDO indices in gCam.ldoAddr[]
enum LdoIdx : unsigned {
    kLdoB4  = 0, // 1800mV shared VIO (cam-exclusive)
    kLdoB16 = 1, // 2800mV Rear VANA  (cam-exclusive)
    kLdoB14 = 2, // 2800mV Front VANA (cam-exclusive)
    kLdoG2  = 3, // 1100mV Front VDIG (cam-exclusive)
    kLdoB9  = 4, // 2800mV Rear VAF   (cam-exclusive)
    kLdoI2  = 5, //  900mV CSIPHY 0.9 (cam-exclusive)
    kLdoI3  = 6, // 1200mV CSIPHY 1.2 (SHARED WITH USB: NEVER DISABLE)
    kLdoB11 = 7, // 1200mV Rear VDIG  (SHARED WITH DSI: NEVER DISABLE)
    kLdoB15 = 8, // 1800mV custom1    (SHARED WITH WIFI/AUDIO: NEVER DISABLE)
    kLdoCount = 9,
};

// CSIPHY v2.2.0 4-lane D-PHY table (cam_csiphy_2_2_0_hwreg.h)
enum CsiphyParamType : uint8_t {
    kCsiphyDefault = 0,
    kCsiphySettleLo = 1,
    kCsiphySkewCal = 2,
};
struct CsiphyReg { uint16_t addr; uint8_t data; uint8_t delayUs; uint8_t type; };

static const CsiphyReg kCsiphy2phV220[] = {
    {0x0E94, 0x00, 0, kCsiphyDefault}, {0x0EA0, 0x00, 0, kCsiphyDefault},
    {0x0E90, 0x0f, 0, kCsiphyDefault}, {0x0E98, 0x08, 0, kCsiphyDefault},
    {0x0E94, 0x07, 0xD1, kCsiphyDefault},
    {0x0094, 0x00, 0, kCsiphyDefault}, {0x00A0, 0x00, 0, kCsiphyDefault},
    {0x0090, 0x0f, 0, kCsiphyDefault}, {0x0098, 0x08, 0, kCsiphyDefault},
    {0x0094, 0x07, 0xD1, kCsiphyDefault},
    {0x0494, 0x00, 0, kCsiphyDefault}, {0x04A0, 0x00, 0, kCsiphyDefault},
    {0x0490, 0x0f, 0, kCsiphyDefault}, {0x0498, 0x08, 0, kCsiphyDefault},
    {0x0494, 0x07, 0xD1, kCsiphyDefault},
    {0x0894, 0x00, 0, kCsiphyDefault}, {0x08A0, 0x00, 0, kCsiphyDefault},
    {0x0890, 0x0f, 0, kCsiphyDefault}, {0x0898, 0x08, 0, kCsiphyDefault},
    {0x0894, 0x07, 0xD1, kCsiphyDefault},
    {0x0C94, 0x00, 0, kCsiphyDefault}, {0x0CA0, 0x00, 0, kCsiphyDefault},
    {0x0C90, 0x0f, 0, kCsiphyDefault}, {0x0C98, 0x08, 0, kCsiphyDefault},
    {0x0C94, 0x07, 0xD1, kCsiphyDefault},
    // Clock lane (0x0E00)
    {0x0E30, 0x00, 0, kCsiphyDefault}, {0x0E28, 0x04, 0, kCsiphyDefault},
    {0x0E00, 0x80, 0, kCsiphyDefault}, {0x0E0C, 0xFF, 0, kCsiphyDefault},
    {0x0E38, 0x1F, 0, kCsiphyDefault}, {0x0E2C, 0x01, 0, kCsiphyDefault},
    {0x0E34, 0x0F, 0, kCsiphyDefault}, {0x0E1C, 0x0A, 0, kCsiphyDefault},
    {0x0E14, 0x60, 0, kCsiphyDefault}, {0x0E3C, 0xB8, 0, kCsiphyDefault},
    {0x0E04, 0x0C, 0, kCsiphyDefault}, {0x0E20, 0x00, 0, kCsiphyDefault},
    {0x0E08, 0x19, 0, kCsiphySettleLo}, {0x0E10, 0x52, 0, kCsiphyDefault},
    // Data lane 0 (0x0000)
    {0x0030, 0x00, 0, kCsiphyDefault}, {0x0000, 0x8E, 0, kCsiphyDefault},
    {0x0038, 0xFE, 0, kCsiphyDefault}, {0x002C, 0x01, 0, kCsiphyDefault},
    {0x0034, 0x0F, 0, kCsiphyDefault}, {0x001C, 0x0A, 0, kCsiphyDefault},
    {0x0014, 0x60, 0, kCsiphyDefault}, {0x003C, 0xB8, 0, kCsiphyDefault},
    {0x0004, 0x0C, 0, kCsiphyDefault}, {0x0020, 0x00, 0, kCsiphyDefault},
    {0x0008, 0x19, 0, kCsiphySettleLo}, {0x0010, 0x52, 0, kCsiphyDefault},
    // Data lane 1 (0x0400)
    {0x0430, 0x00, 0, kCsiphyDefault}, {0x0400, 0x8E, 0, kCsiphyDefault},
    {0x0438, 0xFE, 0, kCsiphyDefault}, {0x042C, 0x01, 0, kCsiphyDefault},
    {0x0434, 0x0F, 0, kCsiphyDefault}, {0x041C, 0x0A, 0, kCsiphyDefault},
    {0x0414, 0x60, 0, kCsiphyDefault}, {0x043C, 0xB8, 0, kCsiphyDefault},
    {0x0404, 0x0C, 0, kCsiphyDefault}, {0x0420, 0x00, 0, kCsiphyDefault},
    {0x0408, 0x19, 0, kCsiphySettleLo}, {0x0410, 0x52, 0, kCsiphyDefault},
    // Data lane 2 (0x0800)
    {0x0830, 0x00, 0, kCsiphyDefault}, {0x0800, 0x8E, 0, kCsiphyDefault},
    {0x0838, 0xFE, 0, kCsiphyDefault}, {0x082C, 0x01, 0, kCsiphyDefault},
    {0x0834, 0x0F, 0, kCsiphyDefault}, {0x081C, 0x0A, 0, kCsiphyDefault},
    {0x0814, 0x60, 0, kCsiphyDefault}, {0x083C, 0xB8, 0, kCsiphyDefault},
    {0x0804, 0x0C, 0, kCsiphyDefault}, {0x0820, 0x00, 0, kCsiphyDefault},
    {0x0808, 0x19, 0, kCsiphySettleLo}, {0x0810, 0x52, 0, kCsiphyDefault},
    // Data lane 3 (0x0C00)
    {0x0C30, 0x00, 0, kCsiphyDefault}, {0x0C00, 0x8E, 0, kCsiphyDefault},
    {0x0C38, 0xFE, 0, kCsiphyDefault}, {0x0C2C, 0x01, 0, kCsiphyDefault},
    {0x0C34, 0x0F, 0, kCsiphyDefault}, {0x0C1C, 0x0A, 0, kCsiphyDefault},
    {0x0C14, 0x60, 0, kCsiphyDefault}, {0x0C3C, 0xB8, 0, kCsiphyDefault},
    {0x0C04, 0x0C, 0, kCsiphyDefault}, {0x0C20, 0x00, 0, kCsiphyDefault},
    {0x0C08, 0x19, 0, kCsiphySettleLo}, {0x0C10, 0x52, 0, kCsiphyDefault},
    // Skew cal disable (written as 0x00)
    {0x0094, 0xD7, 0, kCsiphySkewCal}, {0x005C, 0x04, 0, kCsiphySkewCal},
    {0x0060, 0xBD, 0, kCsiphySkewCal}, {0x0064, 0x7F, 0, kCsiphySkewCal},
    {0x0494, 0xD7, 0, kCsiphySkewCal}, {0x045C, 0x04, 0, kCsiphySkewCal},
    {0x0460, 0xBD, 0, kCsiphySkewCal}, {0x0464, 0x7F, 0, kCsiphySkewCal},
    {0x0894, 0xD7, 0, kCsiphySkewCal}, {0x085C, 0x04, 0, kCsiphySkewCal},
    {0x0860, 0xBD, 0, kCsiphySkewCal}, {0x0864, 0x7F, 0, kCsiphySkewCal},
    {0x0C94, 0xD7, 0, kCsiphySkewCal}, {0x0C5C, 0x04, 0, kCsiphySkewCal},
    {0x0C60, 0xBD, 0, kCsiphySkewCal}, {0x0C64, 0x7F, 0, kCsiphySkewCal},
};

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
    uint32_t size = 0;
};

static inline void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

static bool mapWindow(Window &w, uint64_t phys, uint32_t size)
{
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return false;
    IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!m) return false;
    w.map = m;
    w.va = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
    w.size = size;
    return w.va != nullptr;
}

static void unmapWindow(Window &w)
{
    if (w.map) { w.map->release(); w.map = nullptr; }
    w.va = nullptr;
    w.size = 0;
}

static inline uint32_t rd(const Window &w, uint32_t off) { return w.va[off / 4]; }
static inline void wr(const Window &w, uint32_t off, uint32_t v) { w.va[off / 4] = v; barrier(); }
static inline uint32_t smmuRd(const Window &w, uint32_t off)
{
    const volatile uint32_t *p = w.va + (off / 4u);
    uint32_t v = 0;
    __asm__ volatile("ldr %w0, [%1]\ndsb sy" : "=r"(v) : "r"(p) : "memory");
    return v;
}
static inline void smmuWr(const Window &w, uint32_t off, uint32_t v)
{
    volatile uint32_t *p = w.va + (off / 4u);
    uint32_t reg = v;
    __asm__ volatile("str %w0, [%1]\ndsb sy" :: "r"(reg), "r"(p) : "memory");
}
static inline void upd(const Window &w, uint32_t off, uint32_t mask, uint32_t val)
{
    wr(w, off, (rd(w, off) & ~mask) | (val & mask));
}

static void cacheInvalidate(void *p, size_t len)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const size_t line = 4u << ((ctr >> 16) & 15u);
    for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1), end = reinterpret_cast<uintptr_t>(p) + len;
         a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

struct CaptureStats {
    int32_t  rc = -1;
    uint32_t sensor = 0; // 1=front GC13A2, 2=rear OV13B10
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t writeFails = 0;
    uint32_t sofCnt = 0;
    uint32_t eofCnt = 0;
    uint32_t bufDoneCnt = 0;
    uint32_t pktsRcvd = 0;
    uint32_t rxIrqSeen = 0;
    uint32_t rdiIrqSeen = 0;
    uint32_t busIrqSeen = 0;
    uint32_t meas0 = 0;
    uint32_t meas1 = 0;
    uint32_t vfeAddrStatus = 0;
    uint32_t vfeOverflow = 0;
    uint32_t vfeViolation = 0;
    uint32_t phySt0 = 0;
    uint32_t phySt1 = 0;
    uint32_t phySt2 = 0;
    uint32_t changedBytes = 0;
    uint32_t pixMin = 0;
    uint32_t pixMax = 0;
    uint32_t pixAvg = 0;
    uint32_t checksum = 0;
    uint64_t dmaPa = 0;
    uint32_t smmuGfsr = 0;
    uint32_t smmuCbFsr = 0;
    uint32_t phyClkRb = 0;
};

struct CameraState {
    IOLock  *lock = nullptr;
    uint32_t stage = 0;
    int32_t  err = 0;
    uint32_t rpmhMask = 0;
    uint32_t smmuStatus = 0;
    uint32_t smmuBank = 0;
    uint32_t smmuPages = 0;
    uint32_t gdscVal = 0;
    uint32_t pll0Mode = 0;
    uint32_t qchBefore = 0;
    uint32_t qchAfter = 0;
    uint32_t cciVer = 0;
    uint32_t cpasVer = 0;
    uint32_t csidLite0Ver = 0;
    uint32_t vfeLite0Ver = 0;
    uint32_t frontId = 0;     // GC13A2 expected 0x13A2
    int32_t  frontRc = -1;
    uint32_t frontIrq = 0;
    uint8_t  frontSid = kFrontGc13a2Sid;
    uint32_t rearId = 0;      // OV13B10 expected 0x560D42
    int32_t  rearRc = -1;
    uint32_t rearIrq = 0;
    uint8_t  rearSid = kRearOv13b10Sid;
    bool     vcmPresent = false;
    bool     railsLoaded = false;
    bool     subsysMapped = false;
    bool     clocksInit = false;
    bool     smmuReady = false;
    bool     frontPresent = false;
    bool     rearPresent = false;
    // Active streaming state (single hardware IFE-lite0 shared on-demand between Rear/Front)
    bool     streamActive = false;
    bool     streamStopReq = false;
    bool     streamThreadExited = true;
    uint32_t streamCamIdx = 0;       // 0=Rear, 1=Front
    uint32_t streamW = 0;
    uint32_t streamH = 0;
    uint32_t streamStride = 0;
    uint32_t streamFrameBytes = 0;
    uint32_t streamReadySlot = 0;
    uint32_t streamSeq = 0;
    uint32_t streamFramesOk = 0;
    uint32_t streamExpLines = 2400;
    uint32_t streamGainCode = 256;   // 64 = 1x
    uint32_t ispGain = 256;          // 8.8 fixed-point post-debayer boost
    uint32_t awbRGain = 320;
    uint32_t awbBGain = 360;
    uint32_t streamMeanR = 0;
    uint32_t streamMeanG = 0;
    uint32_t streamMeanB = 0;
    uint32_t streamYMin = 0;
    uint32_t streamYMax = 0;
    volatile int32_t focusPos = 280; // GT9772B DAC 160..560 (220=inf, 480=macro)
    volatile int32_t orientMask = 7; // bit0=rearH(1) bit1=rearV(1) bit2=frontH(1) bit3=frontV(0) bits4-5=rearBayer bits6-7=frontBayer
    uint32_t arcAddr[4]{};           // mxc, mmcx, mx, MM1
    uint32_t arcNom[4]{};
    uint32_t mm0Addr = 0;
    uint32_t ldoAddr[kLdoCount]{};
    Window   gcc, camcc, cpas, cci0, csiphy1, csiphy4, ifeLite0, rsc, smmu;
    Window   gpio[8];                // 113,114,115,116,104,7,101,82
    IOBufferMemoryDescriptor *dmaDesc[2]{};
    uint8_t *dmaVa[2]{};
    uint64_t dmaPa[2]{};
    uint32_t dmaSlotSize = 0;
    uint8_t *snapYuy2 = nullptr;
    size_t   snapBytes = 0;
    CaptureStats lastCap{};
};

static CameraState gCam;
static uint32_t gStarted;

static bool rpmhSend(uint32_t count, const uint32_t *addrs, const uint32_t *vals)
{
    if (!count || count > 4) return false;
    if (!mapWindow(gCam.rsc, kRscBase, 0x10000u)) return false;
    const auto layout = qcom_rsc_layout(rd(gCam.rsc, 0));
    const uint32_t bit = 1u << kOwnedTcs;
    const uint64_t tcs = kRscTcs;
    const uint64_t own = tcs + kOwnedTcs * layout.tcs_stride;

    IOLock *rpmhLock = tb710fu_rpmh_tcs2_lock ? tb710fu_rpmh_tcs2_lock() : nullptr;
    if (tb710fu_rpmh_tcs2_lock && !rpmhLock) return false;
    if (rpmhLock) IOLockLock(rpmhLock);

    const uint32_t waitMask = rd(gCam.rsc, own + layout.wait_for_cmpl);
    if (waitMask == UINT32_MAX || (rd(gCam.rsc, tcs + layout.irq_status) & bit) ||
        rd(gCam.rsc, own + layout.status) != 1 || rd(gCam.rsc, own + layout.control) ||
        rd(gCam.rsc, own + layout.cmd_enable)) {
        if (rpmhLock) IOLockUnlock(rpmhLock);
        return false;
    }

    QcomRpmhWrite ops[32];
    unsigned n = qcom_rpmh_active_request(&layout, kOwnedTcs, addrs, vals, count, ops, 32);
    if (!n) {
        if (rpmhLock) IOLockUnlock(rpmhLock);
        return false;
    }
    uint32_t irqBefore = 0;
    if (tb710fu_rpmh_irq_update) {
        irqBefore = tb710fu_rpmh_irq_update(reinterpret_cast<uintptr_t>(gCam.rsc.va + tcs), bit, bit);
        if (irqBefore == UINT32_MAX) {
            if (rpmhLock) IOLockUnlock(rpmhLock);
            return false;
        }
    } else {
        irqBefore = rd(gCam.rsc, tcs);
        wr(gCam.rsc, tcs, irqBefore | bit);
    }
    for (unsigned i = 0; i < n; ++i) wr(gCam.rsc, tcs + ops[i].offset, ops[i].value);
    bool done = false;
    for (unsigned i = 0; i < 3000; ++i) {
        if ((rd(gCam.rsc, tcs + layout.irq_status) & bit) && rd(gCam.rsc, own + layout.status) == 1) {
            done = true;
            break;
        }
        IODelay(10);
    }
    wr(gCam.rsc, own + layout.control, 1u << 16);
    n = qcom_rpmh_finish(&layout, kOwnedTcs, ops, 32);
    for (unsigned i = 0; i < n; ++i) wr(gCam.rsc, tcs + ops[i].offset, ops[i].value);
    wr(gCam.rsc, own + layout.wait_for_cmpl, waitMask);
    if (tb710fu_rpmh_irq_update) {
        (void)tb710fu_rpmh_irq_update(reinterpret_cast<uintptr_t>(gCam.rsc.va + tcs), bit, irqBefore);
    } else {
        wr(gCam.rsc, tcs, (rd(gCam.rsc, tcs) & ~bit) | (irqBefore & bit));
    }
    if (rpmhLock) IOLockUnlock(rpmhLock);
    return done;
}

static bool loadCmdDb()
{
    if (gCam.railsLoaded) return true;
    Window dbw;
    uint8_t *db = static_cast<uint8_t *>(IOMallocData(kCmdDbSize));
    bool ok = db && mapWindow(dbw, kCmdDbBase, kCmdDbSize);
    if (ok) {
        for (uint32_t i = 0; i < kCmdDbSize; i += 4) {
            const uint32_t w = rd(dbw, i);
            memcpy(db + i, &w, 4);
        }
        static const char *const kArcNames[4] = {"mxc.lvl", "mmcx.lvl", "mx.lvl", "MM1"};
        for (unsigned i = 0; i < 4; ++i) {
            QcomRpmhResource res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, kArcNames[i], &res)) { ok = false; break; }
            gCam.arcAddr[i] = res.address;
            if (i < 3) {
                if (qcom_rpmh_level_index(&res, kLevelNominal, &gCam.arcNom[i])) { ok = false; break; }
            } else {
                gCam.arcNom[i] = (1u << 30) | (1u << 29) | (0x20u << 14) | 0x20u;
            }
            gCam.rpmhMask |= (1u << i);
        }
        static const char *const kLdoNames[kLdoCount] = {
            "ldob4", "ldob16", "ldob14", "ldog2", "ldob9", "ldoi2", "ldoi3", "ldob11", "ldob15"
        };
        for (unsigned i = 0; i < kLdoCount && ok; ++i) {
            QcomRpmhResource res = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, kLdoNames[i], &res) == 0) {
                gCam.ldoAddr[i] = res.address;
                gCam.rpmhMask |= (1u << (4u + i));
            } else if (i < kLdoB11) {
                ok = false;
                break;
            }
        }
        if (ok) {
            QcomRpmhResource mm0 = {};
            if (qcom_cmd_db_find(db, kCmdDbSize, "MM0", &mm0) == 0) {
                gCam.mm0Addr = mm0.address;
                gCam.rpmhMask |= (1u << 15);
            }
        }
    }
    unmapWindow(dbw);
    if (db) IOFreeData(db, kCmdDbSize);
    gCam.railsLoaded = ok;
    return ok;
}

static bool setVrmLdo(uint32_t baseAddr, uint32_t mv, bool enable)
{
    if (!baseAddr) return false;
    if (enable) {
        const uint32_t a[3] = {baseAddr + 8u, baseAddr, baseAddr + 4u};
        const uint32_t v[3] = {7u, mv, 1u};
        return rpmhSend(3, a, v);
    }
    const uint32_t a[1] = {baseAddr + 4u};
    const uint32_t v[1] = {0u};
    return rpmhSend(1, a, v);
}

static bool setupCamSmmu()
{
    if (gCam.smmuReady) return true;
    if (!mapWindow(gCam.smmu, kSmmuBase, kSmmuSize)) return false;

    IOLock *smmuLock = tb710fu_apps_smmu_lock ? tb710fu_apps_smmu_lock() : nullptr;
    if (smmuLock) IOLockLock(smmuLock);

    const uint32_t idr0 = smmuRd(gCam.smmu, 0x20u);
    const uint32_t idr1 = smmuRd(gCam.smmu, 0x24u);
    const uint32_t idr2 = smmuRd(gCam.smmu, 0x28u);
    const unsigned count = (idr0 & 255u) > 128u ? 128u : (idr0 & 255u);
    const unsigned banks = idr1 & 255u;
    const unsigned pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || (idr1 >> 31) ||
        !count || banks < 2 || banks > 128 || (pages + banks) * 4096u > kSmmuSize) {
        gCam.smmuStatus = 0x10000u;
        if (smmuLock) IOLockUnlock(smmuLock);
        return false;
    }

    bool usedBank[128]{};
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t smr = smmuRd(gCam.smmu, 0x800u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        const uint32_t s2cr = smmuRd(gCam.smmu, 0xc00u + 4u * i);
        if (((s2cr >> 16) & 3u) == 0u && (s2cr & 255u) < banks)
            usedBank[s2cr & 255u] = true;
    }

    // Scan top-down from banks - 9 (skipping top 8 UFS banks and low TZ/HV XPU-protected banks),
    // matching Sm8550AppsSmmu.c and CdcHardware.h. Check CBAR/CBA2R before touching the CB page.
    unsigned bank = banks;
    const unsigned startBank = banks > 9u ? banks - 9u : banks - 2u;
    for (unsigned step = 0; step < startBank; ++step) {
        const unsigned ub = startBank - step;
        if (usedBank[ub]) continue;
        const uint32_t cbar = smmuRd(gCam.smmu, 0x1000u + 4u * ub);
        const uint32_t cba2r = smmuRd(gCam.smmu, 0x1800u + 4u * ub);
        if (cbar != 0u || cba2r != 0u) continue;
        const uint32_t cb = (pages + ub) * 4096u;
        const uint32_t sctlr = smmuRd(gCam.smmu, cb);
        if (!(sctlr & 1u)) {
            bank = ub;
            break;
        }
    }
    if (bank >= banks) {
        gCam.smmuStatus = 0x20000u;
        if (smmuLock) IOLockUnlock(smmuLock);
        return false;
    }

    const uint32_t cb = (pages + bank) * 4096u;
    smmuWr(gCam.smmu, cb, 0u);
    smmuWr(gCam.smmu, 0x1800u + 4u * bank, 1u);       // CBA2R.VA64 = 1
    smmuWr(gCam.smmu, 0x1000u + 4u * bank, 0x10000u); // CBAR.TYPE = S1_TRANS_S2_BYPASS
    if (smmuRd(gCam.smmu, cb) != 0u || smmuRd(gCam.smmu, 0x1800u + 4u * bank) != 1u ||
        smmuRd(gCam.smmu, 0x1000u + 4u * bank) != 0x10000u) {
        gCam.smmuStatus = 0x30000u | (bank << 8);
        if (smmuLock) IOLockUnlock(smmuLock);
        return false;
    }

    // msm_cam_smmu_ife: SIDs 0x800 and 0x820 -> exact Stage-1 bypass SMRs
    // Prefer SMR slots >= 32 (CDC uses 0..15, Iris uses 16..31) to avoid slot races.
    static const uint16_t kCamSids[2] = {0x800u, 0x820u};
    uint32_t mask = 0;
    for (unsigned s = 0; s < 2; ++s) {
        const uint16_t sid = kCamSids[s];
        unsigned freeSlot = count, fallbackSlot = count;
        bool reused = false, conflict = false;
        for (unsigned i = 0; i < count; ++i) {
            const uint32_t smr = smmuRd(gCam.smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (i >= 32u && freeSlot == count) freeSlot = i;
                else if (fallbackSlot == count) fallbackSlot = i;
                continue;
            }
            const uint16_t existingId = smr & 0x7fffu;
            const uint16_t existingMask = (smr >> 16) & 0x7fffu;
            if ((existingId & ~existingMask) == (sid & ~existingMask)) {
                const uint32_t s2cr = smmuRd(gCam.smmu, 0xc00u + 4u * i);
                if ((((s2cr >> 16) & 3u) == 1u) || (s2cr == bank)) {
                    reused = true;
                } else {
                    conflict = true;
                }
                break;
            }
        }
        if (freeSlot == count) freeSlot = fallbackSlot;
        if (conflict || (!reused && freeSlot >= count)) continue;
        if (!reused) {
            smmuWr(gCam.smmu, 0xc00u + 4u * freeSlot, bank);
            if (smmuRd(gCam.smmu, 0xc00u + 4u * freeSlot) != bank) continue;
            smmuWr(gCam.smmu, 0x800u + 4u * freeSlot, 0x80000000u | sid);
            if (smmuRd(gCam.smmu, 0x800u + 4u * freeSlot) != (0x80000000u | sid)) continue;
        }
        mask |= (1u << s);
    }
    if (smmuLock) IOLockUnlock(smmuLock);
    gCam.smmuStatus = (bank << 8) | mask;
    gCam.smmuBank = bank;
    gCam.smmuPages = pages;
    gCam.smmuReady = (mask == 3u);
    return gCam.smmuReady;
}

static bool allocDmaBuffer()
{
    if (gCam.dmaVa[0] && gCam.dmaVa[1]) return true;
    constexpr uint32_t kSlotSize = 6u * 1024u * 1024u; // 6 MiB/slot (fits 2104x1560 RAW10 = 4.12 MiB & 2080x1170 = 3.05 MiB)
    for (unsigned s = 0; s < 2; ++s) {
        if (gCam.dmaVa[s]) continue;
        IOBufferMemoryDescriptor *desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous),
            kSlotSize,
            0x0000000FFFFFC000ULL);
        if (!desc) return false;
        if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            desc->release();
            return false;
        }
        IOByteCount segLen = 0;
        const addr64_t pa = desc->getPhysicalSegment(0, &segLen, 0);
        if (!pa || segLen < kSlotSize) {
            desc->complete();
            desc->release();
            return false;
        }
        gCam.dmaDesc[s] = desc;
        gCam.dmaVa[s] = static_cast<uint8_t *>(desc->getBytesNoCopy());
        gCam.dmaPa[s] = static_cast<uint64_t>(pa);
    }
    gCam.dmaSlotSize = kSlotSize;
    return gCam.dmaVa[0] != nullptr && gCam.dmaVa[1] != nullptr;
}

static bool cbcrEnable(const Window &w, uint32_t off, bool on)
{
    upd(w, off, 1u, on ? 1u : 0u);
    if (!on) return true;
    for (unsigned i = 0; i < 1000; ++i) {
        if (!(rd(w, off) & 0x80000000u)) return true;
        IODelay(10);
    }
    return !(rd(w, off) & 0x80000000u);
}

static bool rcgSet(uint32_t rcg, uint32_t srcSel, uint32_t hidDiv, uint32_t m = 0, uint32_t n = 0)
{
    upd(gCam.camcc, rcg, 2u, 2u);
    for (unsigned i = 0; i < 500; ++i) {
        if (!(rd(gCam.camcc, rcg) & 0x80000000u)) break;
        IODelay(2);
    }
    uint32_t cfg = ((srcSel & 7u) << 8) | (hidDiv & 0x1fu);
    if (n) {
        cfg |= (2u << 12);
        wr(gCam.camcc, rcg + 0x08u, m & 0xffu);
        wr(gCam.camcc, rcg + 0x0cu, (~(n - m)) & 0xffu);
        wr(gCam.camcc, rcg + 0x10u, (~n) & 0xffu);
    }
    upd(gCam.camcc, rcg + 0x04u, 0x10371fu, cfg);
    upd(gCam.camcc, rcg, 1u, 1u);
    bool ok = false;
    for (unsigned i = 0; i < 500; ++i) {
        if (!(rd(gCam.camcc, rcg) & 1u)) { ok = true; break; }
        IODelay(2);
    }
    upd(gCam.camcc, rcg, 2u, 0u);
    return ok;
}

static bool enableCamPll0()
{
    const uint32_t p = kCamPll0;
    if ((rd(gCam.camcc, p + 0x04u) & 1u) && (rd(gCam.camcc, p + 0x00u) & 0x80000001u) == 0x80000001u) {
        gCam.pll0Mode = rd(gCam.camcc, p);
        return true;
    }
    upd(gCam.camcc, p + 0x00u, 5u, 0u);
    wr(gCam.camcc, p + 0x04u, 0u);
    wr(gCam.camcc, p + 0x10u, 0x3eu | (0x44u << 16) | (0x44u << 24));
    wr(gCam.camcc, p + 0x14u, 0x8000u);
    wr(gCam.camcc, p + 0x20u, 0x20485699u);
    wr(gCam.camcc, p + 0x24u, 0x00182261u);
    wr(gCam.camcc, p + 0x28u, 0x82aa299cu);
    wr(gCam.camcc, p + 0x2cu, 0x00000000u);
    wr(gCam.camcc, p + 0x30u, 0x00000003u);
    wr(gCam.camcc, p + 0x34u, 0x00009000u);
    wr(gCam.camcc, p + 0x38u, 0x00000034u);
    wr(gCam.camcc, p + 0x18u, 0x00008400u);
    wr(gCam.camcc, p + 0x1cu, 0x00000005u);
    upd(gCam.camcc, p + 0x00u, 4u, 4u);
    wr(gCam.camcc, p + 0x04u, 1u);
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(gCam.camcc, p + 0x00u) & 0x80000000u) break;
        IODelay(2);
    }
    upd(gCam.camcc, p + 0x18u, 7u, 7u);
    upd(gCam.camcc, p + 0x00u, 1u, 1u);
    gCam.pll0Mode = rd(gCam.camcc, p);
    return (gCam.pll0Mode & 0x80000001u) == 0x80000001u;
}

static bool mapCameraGpios()
{
    static const uint32_t kPins[8] = {113, 114, 115, 116, 104, 7, 101, 82};
    for (unsigned i = 0; i < 8; ++i) {
        if (!mapWindow(gCam.gpio[i], kTlmmBase + uint64_t(kPins[i]) * 0x1000ULL, 0x1000u))
            return false;
    }
    return true;
}

static void setPinMux(unsigned idx, uint32_t func, uint32_t pull, uint32_t drv, bool oe)
{
    uint32_t v = (pull & 3u) | ((func & 0xfu) << 2) | ((drv & 7u) << 6) | (oe ? (1u << 9) : 0u);
    // GPIO7 (idx 5) is an SM8650 EGPIO pin: BIT(12)=1 routes to APPS TLMM instead of LPASS/AON
    if (idx == 5u) v |= (1u << 12);
    wr(gCam.gpio[idx], 0, v);
}

static void setGpioOut(unsigned idx, bool high)
{
    wr(gCam.gpio[idx], 4, high ? 2u : 0u);
    setPinMux(idx, 0, 0, 0, true);
}

static bool cciReset()
{
    wr(gCam.cci0, kCciIrqMask0, 0x7fff7ff7u);
    wr(gCam.cci0, kCciIrqMask1, 0x00dd0000u);
    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);
    wr(gCam.cci0, kCciResetCmd, 0x0f73f3f7u);
    for (unsigned i = 0; i < 2000; ++i) {
        const uint32_t st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & 0x01000000u) {
            wr(gCam.cci0, kCciIrqClear0, st);
            wr(gCam.cci0, kCciIrqGlobalClr, 1u);
            return true;
        }
        IODelay(10);
    }
    return false;
}

static void cciConfigureTiming(unsigned master)
{
    const uint32_t off = master * 0x100u;
    wr(gCam.cci0, kCciM0SclCtl  + off, (0x26u << 16) | 0x38u);
    wr(gCam.cci0, kCciM0SdaCtl0 + off, (0x28u << 16) | 0x28u);
    wr(gCam.cci0, kCciM0SdaCtl1 + off, (0x16u << 16) | 0x23u);
    wr(gCam.cci0, kCciM0SdaCtl2 + off, 0x3eu);
    wr(gCam.cci0, kCciM0MiscCtl + off, (1u << 8) | (6u << 4) | 3u);
}

static int32_t cciRead16(unsigned master, uint8_t sid7, uint16_t regAddr, uint8_t *outBuf, uint32_t nbytes, uint32_t *outIrq)
{
    if (master > 1 || nbytes == 0 || nbytes > 3) return -EINVAL;
    const uint32_t q = 1u;
    const uint32_t qoff = master * 0x200u + q * 0x100u;
    const uint32_t rdDoneBit = (master == 0) ? 0x00000001u : 0x00001000u;
    const uint32_t errMask   = (master == 0) ? 0x18000ee6u : 0x60ee6000u;

    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdLock);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdSetParam | (uint32_t(sid7) << 4) | (3u << 16));
    const uint32_t addrCmd = (kCciCmdWriteDisableP | (2u << 4)) |
                             (uint32_t((regAddr >> 8) & 0xffu) << 8) |
                             (uint32_t(regAddr & 0xffu) << 16);
    wr(gCam.cci0, kCciQ0LoadData + qoff, addrCmd);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdRead | (nbytes << 4));
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdUnlock);

    const uint32_t cnt = rd(gCam.cci0, kCciQ0CurCnt + qoff);
    wr(gCam.cci0, kCciQ0ExecCnt + qoff, cnt);
    wr(gCam.cci0, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    for (unsigned i = 0; i < 5000; ++i) {
        st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & (rdDoneBit | errMask)) break;
        IODelay(10);
    }
    if (outIrq) *outIrq = st;
    wr(gCam.cci0, kCciIrqClear0, st);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    if (st & errMask) {
        wr(gCam.cci0, kCciHaltReq, 1u << master);
        IODelay(500);
        wr(gCam.cci0, kCciResetCmd, (master == 0) ? 0x3f1u : 0x3f001u);
        IODelay(500);
        wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
        wr(gCam.cci0, kCciIrqGlobalClr, 1u);
        return -EIO;
    }
    if (!(st & rdDoneBit)) return -ETIMEDOUT;

    const uint32_t lvl = rd(gCam.cci0, kCciM0ReadBufLvl + master * 0x100u);
    if (lvl == 0) return -ENODATA;
    const uint32_t word = rd(gCam.cci0, kCciM0ReadData + master * 0x100u);
    for (uint32_t i = 0; i < nbytes; ++i)
        outBuf[i] = uint8_t((word >> ((i + 1u) * 8u)) & 0xffu);
    return 0;
}

static int32_t cciWriteRaw(unsigned master, uint8_t sid7, uint32_t wrCmd)
{
    if (master > 1) return -EINVAL;
    const uint32_t q = 0u;
    const uint32_t qoff = master * 0x200u + q * 0x100u;
    const uint32_t rptBit  = (master == 0) ? 0x00000010u : 0x00010000u;
    const uint32_t errMask = (master == 0) ? 0x18000ee6u : 0x60ee6000u;

    wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
    wr(gCam.cci0, kCciIrqClear1, 0xffffffffu);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdLock);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdSetParam | (uint32_t(sid7) << 4) | (3u << 16));
    wr(gCam.cci0, kCciQ0LoadData + qoff, wrCmd);
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdReport | (1u << 8) | (1u << 9));
    wr(gCam.cci0, kCciQ0LoadData + qoff, kCciCmdUnlock);

    const uint32_t cnt = rd(gCam.cci0, kCciQ0CurCnt + qoff);
    wr(gCam.cci0, kCciQ0ExecCnt + qoff, cnt);
    wr(gCam.cci0, kCciQueueStart, 1u << (master * 2u + q));

    uint32_t st = 0;
    for (unsigned i = 0; i < 5000; ++i) {
        st = rd(gCam.cci0, kCciIrqStatus0);
        if (st & (rptBit | errMask)) break;
        IODelay(10);
    }
    wr(gCam.cci0, kCciIrqClear0, st);
    wr(gCam.cci0, kCciIrqGlobalClr, 1u);

    if (st & errMask) {
        wr(gCam.cci0, kCciHaltReq, 1u << master);
        IODelay(500);
        wr(gCam.cci0, kCciResetCmd, (master == 0) ? 0x3f1u : 0x3f001u);
        IODelay(500);
        wr(gCam.cci0, kCciIrqClear0, 0xffffffffu);
        wr(gCam.cci0, kCciIrqGlobalClr, 1u);
        return -EIO;
    }
    return (st & rptBit) ? 0 : -ETIMEDOUT;
}

static int32_t cciWrite16(unsigned master, uint8_t sid7, uint16_t regAddr, uint8_t val)
{
    const uint32_t wrCmd = (kCciCmdWrite | (3u << 4)) |
                           (uint32_t((regAddr >> 8) & 0xffu) << 8) |
                           (uint32_t(regAddr & 0xffu) << 16) |
                           (uint32_t(val) << 24);
    return cciWriteRaw(master, sid7, wrCmd);
}

static int32_t cciWrite8(unsigned master, uint8_t sid7, uint8_t regAddr, uint8_t val)
{
    const uint32_t wrCmd = (kCciCmdWrite | (2u << 4)) |
                           (uint32_t(regAddr) << 8) |
                           (uint32_t(val) << 16);
    return cciWriteRaw(master, sid7, wrCmd);
}

static int32_t cciWrite8_16(unsigned master, uint8_t sid7, uint8_t regAddr, uint16_t val)
{
    const uint32_t wrCmd = (kCciCmdWrite | (3u << 4)) |
                           (uint32_t(regAddr) << 8) |
                           (uint32_t((val >> 8) & 0xffu) << 16) |
                           (uint32_t(val & 0xffu) << 24);
    return cciWriteRaw(master, sid7, wrCmd);
}

static uint32_t cciWriteTable(unsigned master, uint8_t sid7, const CamRegWrite *tbl, size_t count)
{
    uint32_t fails = 0;
    for (size_t i = 0; i < count; ++i) {
        if (cciWrite16(master, sid7, tbl[i].addr, tbl[i].val) != 0)
            ++fails;
        if (tbl[i].addr == 0x0103u && tbl[i].val == 0x01u)
            IOSleep(6);
        else if (tbl[i].delayMs)
            IOSleep(tbl[i].delayMs);
    }
    return fails;
}

static void initGt9772bFocus(int32_t pos)
{
    if (pos < 0) pos = 0;
    if (pos > 1023) pos = 1023;
    // GT9772B init table from Lenovo-Yoga-Tab-Plus/linux-lapis gt9772.c
    if (cciWrite8(1u, kRearGt9772Sid, 0x0bu, 0x53u) == 0) {
        gCam.vcmPresent = true;
        IOSleep(1);
        (void)cciWrite8(1u, kRearGt9772Sid, 0x02u, 0x02u);
        IODelay(200);
        (void)cciWrite8(1u, kRearGt9772Sid, 0x06u, 0x00u);
        IODelay(200);
        (void)cciWrite8(1u, kRearGt9772Sid, 0x07u, 0x7cu);
        IODelay(200);
        (void)cciWrite8_16(1u, kRearGt9772Sid, 0x03u, uint16_t(pos));
    }
}

static bool ensureSubsysReady()
{
    if (!loadCmdDb()) { gCam.err = -1; return false; }

    if (!rpmhSend(4, gCam.arcAddr, gCam.arcNom)) { gCam.err = -2; return false; }
    if (gCam.mm0Addr) {
        const uint32_t mm0Val = (1u << 30) | (1u << 29) | (0x20u << 14) | 0x20u;
        (void)rpmhSend(1, &gCam.mm0Addr, &mm0Val);
    }

    if (!gCam.subsysMapped) {
        printf("TB710FU Camera: step map-subsys\n");
        if (!mapWindow(gCam.gcc, kGccBase, 0x30000u) ||
            !mapWindow(gCam.camcc, kCamCcBase, kCamCcSize) ||
            !mapWindow(gCam.cpas, kCamCpasBase, 0x1000u) ||
            !mapWindow(gCam.cci0, kCamCci0Base, 0x1000u) ||
            !mapWindow(gCam.csiphy1, kCsiphy1Base, 0x2000u) ||
            !mapWindow(gCam.csiphy4, kCsiphy4Base, 0x2000u) ||
            !mapWindow(gCam.ifeLite0, kIfeLite0Base, 0x3000u) ||
            !mapCameraGpios()) {
            gCam.err = -3;
            return false;
        }
        gCam.subsysMapped = true;
    }

    if (!gCam.clocksInit) {
        printf("TB710FU Camera: step clocks+gdsc (camcc=%p cpas=%p cci0=%p ife=%p)\n",
               gCam.camcc.va, gCam.cpas.va, gCam.cci0.va, gCam.ifeLite0.va);
        upd(gCam.gcc, kGccCamAhb, 1u, 1u);
        upd(gCam.gcc, kGccCamXo, 1u, 1u);
        upd(gCam.gcc, kGccCamQmipN, 3u, 1u);
        upd(gCam.gcc, kGccCamQmipR, 3u, 1u);
        upd(gCam.gcc, kGccCamHfAxi, 3u, 1u);
        upd(gCam.gcc, kGccCamSfAxi, 3u, 1u);
        IODelay(100);

        upd(gCam.camcc, kCamGdscClkCbcr, 1u, 1u);
        (void)rcgSet(kCamXoRcg, 0, 1);
        upd(gCam.camcc, kCamTitanShiftCb, 1u, 1u);
        upd(gCam.camcc, kCamDrvXoCb, 1u, 1u);
        upd(gCam.camcc, kCamDrvAhbCb, 1u, 1u);
        (void)cbcrEnable(gCam.camcc, kCamQdssDebugXoCb, true);
        upd(gCam.camcc, kCamTitanTopGdscr, 1u | (1u << 11), (1u << 11));
        bool gdscOk = false;
        for (unsigned i = 0; i < 2000; ++i) {
            gCam.gdscVal = rd(gCam.camcc, kCamTitanTopGdscr);
            if (gCam.gdscVal & 0x80000000u) { gdscOk = true; break; }
            IODelay(10);
        }
        if (!gdscOk) { gCam.err = -5; return false; }

        if (!enableCamPll0()) { gCam.err = -6; return false; }

        (void)rcgSet(kCamSlowAhbRcg, 2, 14);
        (void)rcgSet(kCamFastAhbRcg, 2, 3);
        (void)rcgSet(kCamNocAxiRtRcg, 2, 3);
        (void)rcgSet(kCamCsidRcg, 1, 5);
        (void)rcgSet(kCamIcpRcg, 3, 1);
        (void)rcgSet(kCamCci0Rcg, 2, 31);
        (void)rcgSet(kCamCphyRxRcg, 1, 5);
        (void)rcgSet(kCamCsi1TimerRcg, 1, 5);
        (void)rcgSet(kCamCsi4TimerRcg, 1, 5);
        (void)rcgSet(kCamIfeLiteRcg, 1, 5);
        (void)rcgSet(kCamIfeLiteCsidRcg, 1, 5);
        // Both OV13B10 (MCLK4) and GC13A2 (MCLK1) run on exact 19.2 MHz BI_TCXO
        (void)rcgSet(kCamMclk4Rcg, 0, 1);
        (void)rcgSet(kCamMclk1Rcg, 0, 1);

        (void)cbcrEnable(gCam.camcc, kCamCpasAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCoreAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCpasFastAhbCb, true);
        (void)cbcrEnable(gCam.camcc, kCamNocXoCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocDcdXoCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocAxiRtCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamNocAxiNrtCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsidCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIcpAhbCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIcpCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCci0Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsi1TimerCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsiphy1Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsi4TimerCbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamCsiphy4Cbcr, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteAhbCb, true);
        (void)cbcrEnable(gCam.camcc, kCamCpasIfeLiteCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCsidCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCphyCb, true);
        (void)cbcrEnable(gCam.camcc, kCamIfeLiteCbcr, true);

        printf("TB710FU Camera: step cpas-qch+cci-reset\n");
        // CPAS / CAMNOC Q-channel handshake
        gCam.qchBefore = rd(gCam.cpas, 0x0060u);
        wr(gCam.cpas, 0x005cu, 0x1u);
        for (unsigned i = 0; i < 5000; ++i) {
            gCam.qchAfter = rd(gCam.cpas, 0x0060u);
            if (gCam.qchAfter & 0x1u) break;
            IODelay(10);
        }

        // Route CSIPHY4 / MCLK4 to MainCamera rather than AON
        upd(gCam.cpas, 0x01e0u, (1u << 0) | (1u << 8), 0u);
        upd(gCam.cpas, 0x01e4u, (1u << 0) | (1u << 8), 0u);
        gCam.cpasVer      = rd(gCam.cpas, 0x0000u);
        gCam.cciVer       = rd(gCam.cci0, kCciHwVersion);
        gCam.csidLite0Ver = rd(gCam.ifeLite0, 0x0000u);
        gCam.vfeLite0Ver  = rd(gCam.ifeLite0, 0x1000u);

        setPinMux(0, 1, 3, 0, false); // gpio113 cci_i2c_sda0
        setPinMux(1, 1, 3, 0, false); // gpio114 cci_i2c_scl0
        setPinMux(2, 1, 3, 0, false); // gpio115 cci_i2c_sda1
        setPinMux(3, 1, 3, 0, false); // gpio116 cci_i2c_scl1
        if (!cciReset()) { gCam.err = -9; return false; }
        cciConfigureTiming(0);
        cciConfigureTiming(1);
        gCam.clocksInit = true;
    }
    return true;
}

static bool powerSensors(bool on, bool withCsiphyLdos, bool wantRear, bool wantFront)
{
    if (on) {
        if (wantFront) setGpioOut(5, false); // gpio7  Front GC13A2 RST low
        if (wantRear)  setGpioOut(7, false); // gpio82 Rear  OV13B10 RST low
        if (withCsiphyLdos) {
            if (!setVrmLdo(gCam.ldoAddr[kLdoI2], 900u, true)) return false;
            if (!setVrmLdo(gCam.ldoAddr[kLdoI3], 1200u, true)) return false;
            IOSleep(1);
        }
        if (!setVrmLdo(gCam.ldoAddr[kLdoB4], 1800u, true)) return false;
        if (gCam.ldoAddr[kLdoB15]) (void)setVrmLdo(gCam.ldoAddr[kLdoB15], 1800u, true);
        IOSleep(2);
        if (wantRear) {
            if (!setVrmLdo(gCam.ldoAddr[kLdoB16], 2800u, true)) return false;
            if (gCam.ldoAddr[kLdoB11]) (void)setVrmLdo(gCam.ldoAddr[kLdoB11], 1200u, true);
            if (!setVrmLdo(gCam.ldoAddr[kLdoB9], 2800u, true)) return false;
            IOSleep(2);
        }
        if (wantFront) {
            if (!setVrmLdo(gCam.ldoAddr[kLdoB14], 2800u, true)) return false;
            if (!setVrmLdo(gCam.ldoAddr[kLdoG2], 1100u, true)) return false;
            IOSleep(2);
        }
        if (wantRear) {
            setPinMux(4, 1, 0, 1, false); // gpio104 MCLK4 (Rear)
            (void)cbcrEnable(gCam.camcc, kCamMclk4Cbcr, true);
        }
        if (wantFront) {
            setPinMux(6, 1, 0, 1, false); // gpio101 MCLK1 (Front)
            (void)cbcrEnable(gCam.camcc, kCamMclk1Cbcr, true);
        }
        IOSleep(2);
        if (wantRear)  setGpioOut(7, true);
        if (wantFront) setGpioOut(5, true);
        IOSleep(10);
        return true;
    }

    // Power-down: disable ONLY camera-exclusive clocks/GPIOs/LDOs.
    // NEVER disable shared ldob11 (DSI display), ldob15 (Wi-Fi/audio), or ldoi3 (USB PHYs)!
    (void)cbcrEnable(gCam.camcc, kCamMclk4Cbcr, false);
    (void)cbcrEnable(gCam.camcc, kCamMclk1Cbcr, false);
    setPinMux(4, 1, 1, 1, false);
    setPinMux(6, 1, 1, 1, false);
    setGpioOut(5, false);
    setGpioOut(7, false);
    IOSleep(2);
    (void)setVrmLdo(gCam.ldoAddr[kLdoG2], 0, false);
    (void)setVrmLdo(gCam.ldoAddr[kLdoB9], 0, false);
    (void)setVrmLdo(gCam.ldoAddr[kLdoB14], 0, false);
    (void)setVrmLdo(gCam.ldoAddr[kLdoB16], 0, false);
    (void)setVrmLdo(gCam.ldoAddr[kLdoB4], 0, false);
    if (withCsiphyLdos) {
        (void)setVrmLdo(gCam.ldoAddr[kLdoI2], 0, false);
    }
    return true;
}

static void csiphyStart4LaneDphy(const Window &phy, uint8_t settleCnt)
{
    wr(phy, 0x1000u, 0x01u);
    IODelay(5);
    wr(phy, 0x1014u, 0xd5u);
    wr(phy, 0x1084u, 0x00u);
    wr(phy, 0x108cu, 0x00u);
    IODelay(2);
    wr(phy, 0x101cu, 0x7au);
    wr(phy, 0x1018u, 0x01u);
    for (size_t i = 0; i < sizeof(kCsiphy2phV220) / sizeof(kCsiphy2phV220[0]); ++i) {
        const auto &r = kCsiphy2phV220[i];
        uint32_t v = r.data;
        if (r.type == kCsiphySettleLo) v = settleCnt;
        else if (r.type == kCsiphySkewCal) v = 0x00u;
        wr(phy, r.addr, v);
        if (r.delayUs) IODelay(r.delayUs);
    }
    wr(phy, 0x1000u, 0x02u);
    IODelay(5);
}

static void csiphyStop(const Window &phy)
{
    wr(phy, 0x1014u, 0x00u);
    wr(phy, 0x1000u, 0x01u);
    IODelay(2);
    wr(phy, 0x1018u, 0x00u);
}

static void applySensorAe(bool rear, unsigned master, uint8_t sid7, uint32_t expLines, uint32_t gainX64)
{
    if (rear) {
        // OV13B10: exposure 24-bit @ 0x3500..0x3502, gain 16-bit @ 0x3508..0x3509 (0x0100 = 1x, max 0x0f80 = 15.5x)
        if (expLines < 8u) expLines = 8u;
        if (expLines > 3180u) expLines = 3180u;
        (void)cciWrite16(master, sid7, 0x3500u, uint8_t((expLines >> 16) & 0xffu));
        (void)cciWrite16(master, sid7, 0x3501u, uint8_t((expLines >> 8) & 0xffu));
        (void)cciWrite16(master, sid7, 0x3502u, uint8_t(expLines & 0xffu));

        uint32_t ovReg = gainX64 * 4u; // 64 -> 0x0100 (1x)
        if (ovReg < 0x0100u) ovReg = 0x0100u;
        if (ovReg > 0x0f80u) ovReg = 0x0f80u;
        (void)cciWrite16(master, sid7, 0x3508u, uint8_t((ovReg >> 8) & 0xffu));
        (void)cciWrite16(master, sid7, 0x3509u, uint8_t(ovReg & 0xffu));
    } else {
        // GC13A2: exposure 16-bit @ 0x0202..0x0203, gain 24-bit @ 0x0204..0x0206 (8192 = 1x, max 32*8192)
        if (expLines < 8u) expLines = 8u;
        if (expLines > 3220u) expLines = 3220u;
        uint32_t gcGain = gainX64 * 128u; // 64 -> 8192 (1x)
        if (gcGain < 8192u) gcGain = 8192u;
        if (gcGain > 32u * 8192u) gcGain = 32u * 8192u;
        (void)cciWrite16(master, sid7, 0x0104u, 0x01u); // group hold
        (void)cciWrite16(master, sid7, 0x0202u, uint8_t((expLines >> 8) & 0xffu));
        (void)cciWrite16(master, sid7, 0x0203u, uint8_t(expLines & 0xffu));
        (void)cciWrite16(master, sid7, 0x0204u, uint8_t((gcGain >> 16) & 0xffu));
        (void)cciWrite16(master, sid7, 0x0205u, uint8_t((gcGain >> 8) & 0xffu));
        (void)cciWrite16(master, sid7, 0x0206u, uint8_t(gcGain & 0xffu));
        (void)cciWrite16(master, sid7, 0x0104u, 0x00u); // release group hold
    }
}

static uint32_t programSensorStreamOn(bool rear, uint32_t expLines, uint32_t gainX64)
{
    uint32_t fails = 0;
    if (rear) {
        const unsigned m = 1u;
        const uint8_t s = gCam.rearSid;
        fails += cciWriteTable(m, s, kOv13b10Init1120Mbps, sizeof(kOv13b10Init1120Mbps) / sizeof(kOv13b10Init1120Mbps[0]));
        fails += cciWriteTable(m, s, kOv13b10Mode2080x1170, sizeof(kOv13b10Mode2080x1170) / sizeof(kOv13b10Mode2080x1170[0]));
        // Run 2080x1170 at 30fps (VTS=0x0c7c) so max exposure reaches 3188 lines indoors
        (void)cciWrite16(m, s, 0x380eu, 0x0cu);
        (void)cciWrite16(m, s, 0x380fu, 0x7cu);
        applySensorAe(true, m, s, expLines, gainX64);
        initGt9772bFocus(__atomic_load_n(&gCam.focusPos, __ATOMIC_RELAXED));
        fails += cciWriteTable(m, s, kOv13b10StreamOn, sizeof(kOv13b10StreamOn) / sizeof(kOv13b10StreamOn[0]));
    } else {
        const unsigned m = 0u;
        const uint8_t s = gCam.frontSid;
        (void)cciWriteTable(m, s, kGc13a2StreamOff, sizeof(kGc13a2StreamOff) / sizeof(kGc13a2StreamOff[0]));
        fails += cciWriteTable(m, s, kGc13a2Common, sizeof(kGc13a2Common) / sizeof(kGc13a2Common[0]));
        fails += cciWriteTable(m, s, kGc13a2Mode2104x1560, sizeof(kGc13a2Mode2104x1560) / sizeof(kGc13a2Mode2104x1560[0]));
        applySensorAe(false, m, s, expLines, gainX64);
        fails += cciWriteTable(m, s, kGc13a2StreamOn, sizeof(kGc13a2StreamOn) / sizeof(kGc13a2StreamOn[0]));
    }
    return fails;
}

static void programSensorStreamOff(bool rear)
{
    if (rear)
        (void)cciWriteTable(1u, gCam.rearSid, kOv13b10StreamOff, sizeof(kOv13b10StreamOff) / sizeof(kOv13b10StreamOff[0]));
    else
        (void)cciWriteTable(0u, gCam.frontSid, kGc13a2StreamOff, sizeof(kGc13a2StreamOff) / sizeof(kGc13a2StreamOff[0]));
}

static int32_t runCaptureTest(uint32_t sensorSel)
{
    // sensorSel: 1 = Front GC13A2 (2104x1560), 2 = Rear OV13B10 (2080x1170)
    const bool rear = (sensorSel == 2u);
    CaptureStats st{};
    st.sensor = sensorSel;
    st.width  = rear ? 2080u : 2104u;
    st.height = rear ? 1170u : 1560u;
    st.stride = rear ? 2608u : 2640u; // ALIGNUP(width * 5 / 4, 16)

    IOLockLock(gCam.lock);

    if (!setupCamSmmu()) { st.rc = -20; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!allocDmaBuffer()) { st.rc = -21; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!ensureSubsysReady()) { st.rc = -22; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }
    if (!powerSensors(true, true, rear, !rear)) { st.rc = -23; gCam.lastCap = st; IOLockUnlock(gCam.lock); return st.rc; }

    const uint32_t cbOff = (gCam.smmuPages + gCam.smmuBank) * 4096u;
    wr(gCam.smmu, 0x48u, 0xffffffffu);
    wr(gCam.smmu, cbOff + 0x58u, 0xffffffffu);

    st.dmaPa = gCam.dmaPa[0];
    const uint32_t frameBytes = st.stride * st.height;
    const uint32_t clearBytes = gCam.dmaSlotSize;
    memset(gCam.dmaVa[0], 0x5Au, clearBytes);
    cacheInvalidate(gCam.dmaVa[0], clearBytes);

    // TB710FU dtbo_18.dts: Rear OV13B10 -> CSIPHY4 (idx 4), Front GC13A2 -> CSIPHY1 (idx 1)
    const Window &phy = rear ? gCam.csiphy4 : gCam.csiphy1;
    const uint32_t phyIdx = rear ? 4u : 1u;
    const uint8_t settle = rear ? 0x14u : 0x24u;
    csiphyStart4LaneDphy(phy, settle);

    const Window &ife = gCam.ifeLite0;
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0204u, 0u);
    wr(ife, 0x000cu, (1u << 4) | 1u);
    wr(ife, 0x0010u, 2u);
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(ife, 0x007cu) & 1u) break;
        IODelay(5);
    }
    wr(ife, 0x0084u, 0xffffffffu);
    wr(ife, 0x0094u, 0xffffffffu);
    wr(ife, 0x00a4u, 0xffffffffu);
    wr(ife, 0x00f4u, 0xffffffffu);
    wr(ife, 0x0014u, 1u);

    wr(ife, 0x1014u, 0xffffffffu);
    wr(ife, 0x1018u, 0xffffffffu);
    wr(ife, 0x1208u, 0xffffffffu);
    wr(ife, 0x102cu, 0xffffffffu);
    wr(ife, 0x1030u, 0xffffffffu);
    wr(ife, 0x1038u, 1u);
    wr(ife, 0x1024u, 0xffffffffu);

    const uint32_t rdi0Cfg0 = (0u << 22) | (0x2bu << 16) | (0xfu << 12) |
                              (1u << 6) | (2u << 8) | (1u << 31);
    wr(ife, 0x0500u, rdi0Cfg0);
    wr(ife, 0x0510u, (1u << 3));
    wr(ife, 0x0514u, 0x9u);
    wr(ife, 0x0580u, 0x3u);
    wr(ife, 0x0504u, 1u);

    wr(ife, 0x1220u, 0xffffffffu);
    wr(ife, 0x1230u, 1u);
    wr(ife, 0x1218u, 0xffffffffu);
    wr(ife, 0x1260u, 0xffffffffu);
    wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));
    wr(ife, 0x1470u, uint32_t(gCam.dmaPa[0] & 0xffu));
    wr(ife, 0x1408u, uint32_t(frameBytes >> 8));
    wr(ife, 0x140cu, (st.height << 16) | (st.stride / 16u));
    wr(ife, 0x1410u, 0u);
    wr(ife, 0x1414u, st.stride);
    wr(ife, 0x1418u, 0u);
    wr(ife, 0x1460u, 0u);
    wr(ife, 0x1400u, 1u);

    wr(ife, 0x0080u, 0xffffffffu);
    wr(ife, 0x0090u, 0xffffffffu);
    wr(ife, 0x00a0u, 0xffffffffu);
    wr(ife, 0x00f0u, 0xffffffffu);
    wr(ife, 0x0018u, 0x00100010u);

    const uint32_t rxCfg0 = (3u << 0) | (0x3210u << 4) | ((phyIdx + 1u) << 20);
    wr(ife, 0x0200u, rxCfg0);
    wr(ife, 0x0204u, (1u << 6) | (1u << 0));
    wr(ife, 0x0018u, 0x00100010u);

    st.writeFails = programSensorStreamOn(rear, 2400u, 256u);

    for (unsigned ms = 0; ms < 500 && st.bufDoneCnt < 6; ++ms) {
        const uint32_t rxIrq  = rd(ife, 0x009cu);
        const uint32_t rdiIrq = rd(ife, 0x00ecu);
        const uint32_t bdIrq  = rd(ife, 0x008cu);
        const uint32_t busIrq = rd(ife, 0x1228u);
        if (rxIrq)  { st.rxIrqSeen  |= rxIrq;  wr(ife, 0x00a4u, rxIrq); }
        if (rdiIrq) {
            st.rdiIrqSeen |= rdiIrq;
            if (rdiIrq & 0x10u) st.sofCnt++;
            if (rdiIrq & 0x08u) st.eofCnt++;
            wr(ife, 0x00f4u, rdiIrq);
        }
        if (bdIrq)  { st.bufDoneCnt++; wr(ife, 0x0094u, bdIrq); }
        if (busIrq) {
            st.busIrqSeen |= busIrq;
            if ((busIrq & 0x2u) && !bdIrq) st.bufDoneCnt++;
            wr(ife, 0x1220u, busIrq);
            wr(ife, 0x1230u, 1u);
        }
        if (rxIrq || rdiIrq || bdIrq) {
            wr(ife, 0x0014u, 1u);
            if (rdiIrq & 0x10u) {
                wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));
                wr(ife, 0x0018u, 0x00100010u);
            }
        }
        IOSleep(1);
    }

    st.pktsRcvd      = rd(ife, 0x0240u);
    st.meas0         = rd(ife, 0x0588u);
    st.meas1         = rd(ife, 0x058cu);
    st.vfeAddrStatus = rd(ife, 0x1478u);
    st.vfeOverflow   = rd(ife, 0x1268u);
    st.vfeViolation  = rd(ife, 0x1264u);
    st.smmuGfsr      = smmuRd(gCam.smmu, 0x48u);
    st.smmuCbFsr     = smmuRd(gCam.smmu, cbOff + 0x58u);
    st.phySt0        = rd(phy, 0x00c0u);
    st.phySt1        = rd(phy, 0x00c4u);
    st.phySt2        = rd(phy, 0x1014u);
    st.phyClkRb      = (rd(gCam.camcc, rear ? kCamCsiphy4Cbcr : kCamCsiphy1Cbcr) & 0xffffu) |
                       ((rd(gCam.camcc, rear ? kCamCsi4TimerCbcr : kCamCsi1TimerCbcr) & 0xffffu) << 16);

    programSensorStreamOff(rear);
    IOSleep(2);
    wr(ife, 0x1400u, 0u);
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0500u, 0u);
    csiphyStop(phy);
    (void)powerSensors(false, true, rear, !rear);

    cacheInvalidate(gCam.dmaVa[0], clearBytes);
    uint32_t changed = 0, pmin = 255, pmax = 0, csum = 0;
    uint64_t psum = 0;
    uint32_t samples = 0;
    for (uint32_t y = 0; y < st.height; y += 4) {
        const uint8_t *row = gCam.dmaVa[0] + size_t(y) * st.stride;
        for (uint32_t x = 0; x < (st.width * 5u) / 4u; x += 5) {
            const uint8_t b = row[x];
            if (b != 0x5Au) ++changed;
            if (b < pmin) pmin = b;
            if (b > pmax) pmax = b;
            psum += b;
            csum = csum * 33u + b;
            ++samples;
        }
    }
    st.changedBytes = changed;
    st.pixMin = samples ? pmin : 0;
    st.pixMax = samples ? pmax : 0;
    st.pixAvg = samples ? uint32_t(psum / samples) : 0;
    st.checksum = csum;
    st.rc = (st.changedBytes > 1000 && (st.eofCnt > 0 || st.bufDoneCnt > 0)) ? 0 : -EIO;

    gCam.lastCap = st;
    IOLockUnlock(gCam.lock);
    return st.rc;
}

static const uint8_t kGammaLut[256] = {
      0,  21,  28,  34,  39,  43,  46,  50,  53,  56,  59,  61,  64,  66,  68,  70,
     72,  74,  76,  78,  80,  82,  84,  85,  87,  89,  90,  92,  93,  95,  96,  98,
     99, 100, 102, 103, 104, 106, 107, 108, 109, 111, 112, 113, 114, 115, 116, 118,
    119, 120, 121, 122, 123, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134,
    135, 136, 137, 138, 139, 140, 141, 142, 143, 144, 145, 145, 146, 147, 148, 149,
    150, 151, 151, 152, 153, 154, 155, 156, 156, 157, 158, 159, 160, 160, 161, 162,
    163, 164, 164, 165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 172, 173, 174,
    175, 175, 176, 177, 177, 178, 179, 179, 180, 181, 181, 182, 183, 183, 184, 185,
    185, 186, 187, 187, 188, 189, 189, 190, 191, 191, 192, 192, 193, 194, 194, 195,
    196, 196, 197, 197, 198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205,
    205, 206, 206, 207, 207, 208, 209, 209, 210, 210, 211, 211, 212, 212, 213, 214,
    214, 215, 215, 216, 216, 217, 217, 218, 218, 219, 219, 220, 221, 221, 222, 222,
    223, 223, 224, 224, 225, 225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230,
    231, 231, 232, 232, 233, 233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238,
    239, 239, 240, 240, 241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 245, 246,
    246, 247, 247, 248, 248, 249, 249, 250, 250, 251, 251, 252, 252, 253, 253, 255
};

static inline uint8_t clampU8(int32_t v)
{
    return v < 0 ? 0u : (v > 255 ? 255u : uint8_t(v));
}

static inline uint8_t raw10Msb(const uint8_t *row, uint32_t x)
{
    return row[(x >> 2) * 5u + (x & 3u)];
}

static void debayerRaw10ToYuy2(const uint8_t *raw, uint32_t srcW, uint32_t srcH, uint32_t stride,
                               bool rear, uint8_t *dstYuy2)
{
    const uint32_t om = uint32_t(__atomic_load_n(&gCam.orientMask, __ATOMIC_RELAXED));
    const bool mirrorX = rear ? ((om & 1u) != 0) : ((om & 4u) != 0);
    const bool flipY   = rear ? ((om & 2u) != 0) : ((om & 8u) != 0);
    // Bayer code: 0=GRBG (OV13B10 & GC13A2 default), 1=RGGB, 2=BGGR, 3=GBRG
    const uint32_t bayer = rear ? ((om >> 4) & 3u) : ((om >> 6) & 3u);

    uint32_t cropH = (srcW * 9u) / 16u;
    if (cropH > srcH) cropH = srcH;
    cropH &= ~1u;
    const uint32_t yOff = ((srcH - cropH) / 2u) & ~1u;
    const uint32_t rGain = (gCam.awbRGain * gCam.ispGain) >> 8;
    const uint32_t gGain = gCam.ispGain;
    const uint32_t bGain = (gCam.awbBGain * gCam.ispGain) >> 8;

    uint64_t sumR = 0, sumG = 0, sumB = 0;
    uint32_t statN = 0;
    uint32_t yMin = 255u, yMax = 0u;

    for (uint32_t oy = 0; oy < kTbCamOutHeight; ++oy) {
        const uint32_t dy = flipY ? (kTbCamOutHeight - 1u - oy) : oy;
        const uint32_t sy = (yOff + (dy * cropH) / kTbCamOutHeight) & ~1u;
        const uint8_t *row0 = raw + size_t(sy) * stride;
        const uint8_t *row1 = row0 + stride;
        uint8_t *out = dstYuy2 + size_t(oy) * kTbCamOutWidth * 2u;
        const bool sampleRow = ((oy & 15u) == 0u);

        for (uint32_t ox = 0; ox < kTbCamOutWidth; ox += 2u) {
            int32_t r2[2], g2[2], b2[2];
            for (uint32_t k = 0; k < 2u; ++k) {
                const uint32_t dx = mirrorX ? (kTbCamOutWidth - 1u - (ox + k)) : (ox + k);
                const uint32_t sx = ((dx * srcW) / kTbCamOutWidth) & ~1u;
                const int32_t p00 = int32_t(raw10Msb(row0, sx));
                const int32_t p10 = int32_t(raw10Msb(row0, sx + 1u));
                const int32_t p01 = int32_t(raw10Msb(row1, sx));
                const int32_t p11 = int32_t(raw10Msb(row1, sx + 1u));
                int32_t rVal, gVal, bVal;
                switch (bayer) {
                case 0: // GRBG: (0,0)=G (1,0)=R (0,1)=B (1,1)=G
                    rVal = p10 - 16;
                    gVal = ((p00 + p11) >> 1) - 16;
                    bVal = p01 - 16;
                    break;
                case 1: // RGGB
                    rVal = p00 - 16;
                    gVal = ((p10 + p01) >> 1) - 16;
                    bVal = p11 - 16;
                    break;
                case 2: // BGGR
                    rVal = p11 - 16;
                    gVal = ((p10 + p01) >> 1) - 16;
                    bVal = p00 - 16;
                    break;
                default: // GBRG
                    rVal = p01 - 16;
                    gVal = ((p00 + p11) >> 1) - 16;
                    bVal = p10 - 16;
                    break;
                }
                if (bVal < 0) bVal = 0;
                if (gVal < 0) gVal = 0;
                if (rVal < 0) rVal = 0;

                if (sampleRow && k == 0 && ((ox & 31u) == 0u)) {
                    sumR += uint32_t(rVal);
                    sumG += uint32_t(gVal);
                    sumB += uint32_t(bVal);
                    ++statN;
                }

                r2[k] = kGammaLut[clampU8((rVal * int32_t(rGain)) >> 8)];
                g2[k] = kGammaLut[clampU8((gVal * int32_t(gGain)) >> 8)];
                b2[k] = kGammaLut[clampU8((bVal * int32_t(bGain)) >> 8)];
            }

            const int32_t y0 = (77 * r2[0] + 150 * g2[0] + 29 * b2[0]) >> 8;
            const int32_t y1 = (77 * r2[1] + 150 * g2[1] + 29 * b2[1]) >> 8;
            const int32_t rm = (r2[0] + r2[1]) >> 1;
            const int32_t gm = (g2[0] + g2[1]) >> 1;
            const int32_t bm = (b2[0] + b2[1]) >> 1;
            const int32_t u  = ((-43 * rm - 85 * gm + 128 * bm) >> 8) + 128;
            const int32_t v  = ((128 * rm - 107 * gm - 21 * bm) >> 8) + 128;

            out[ox * 2u + 0u] = clampU8(y0);
            out[ox * 2u + 1u] = clampU8(u);
            out[ox * 2u + 2u] = clampU8(y1);
            out[ox * 2u + 3u] = clampU8(v);
            if (sampleRow && ((ox & 31u) == 0u)) {
                const uint32_t cy = clampU8(y0);
                if (cy < yMin) yMin = cy;
                if (cy > yMax) yMax = cy;
            }
        }
    }

    if (statN > 32u) {
        const uint32_t mR = uint32_t(sumR / statN);
        const uint32_t mG = uint32_t(sumG / statN);
        const uint32_t mB = uint32_t(sumB / statN);
        gCam.streamMeanR = mR;
        gCam.streamMeanG = mG;
        gCam.streamMeanB = mB;
        gCam.streamYMin = yMin;
        gCam.streamYMax = yMax;
        if (mR > 2u && mG > 2u && mB > 2u) {
            uint32_t tgtR = (mG * 256u) / mR;
            uint32_t tgtB = (mG * 256u) / mB;
            if (tgtR < 192u) tgtR = 192u; else if (tgtR > 580u) tgtR = 580u;
            if (tgtB < 192u) tgtB = 192u; else if (tgtB > 620u) tgtB = 620u;
            gCam.awbRGain = (gCam.awbRGain * 3u + tgtR) >> 2;
            gCam.awbBGain = (gCam.awbBGain * 3u + tgtB) >> 2;
        }
        const uint32_t effG = (mG * gCam.ispGain) >> 8;
        const uint32_t maxExp = rear ? 3180u : 3220u;
        const uint32_t maxGain = rear ? 992u : 2048u;
        if (effG < 34u) {
            if (gCam.streamExpLines < maxExp)
                gCam.streamExpLines = (gCam.streamExpLines * 5u) / 4u + 32u;
            else if (gCam.streamGainCode < maxGain)
                gCam.streamGainCode = (gCam.streamGainCode * 5u) / 4u + 16u;
            else if (gCam.ispGain < 768u)
                gCam.ispGain = (gCam.ispGain * 9u) / 8u + 8u;
        } else if (effG > 72u) {
            if (gCam.ispGain > 256u)
                gCam.ispGain = (gCam.ispGain * 7u) / 8u;
            else if (gCam.streamGainCode > 64u)
                gCam.streamGainCode = (gCam.streamGainCode * 4u) / 5u;
            else if (gCam.streamExpLines > 32u)
                gCam.streamExpLines = (gCam.streamExpLines * 4u) / 5u;
            if (gCam.ispGain < 256u) gCam.ispGain = 256u;
            if (gCam.streamGainCode < 64u) gCam.streamGainCode = 64u;
            if (gCam.streamExpLines < 24u) gCam.streamExpLines = 24u;
        }
        if (gCam.streamExpLines > maxExp) gCam.streamExpLines = maxExp;
        if (gCam.streamGainCode > maxGain) gCam.streamGainCode = maxGain;
        if (gCam.ispGain > 768u) gCam.ispGain = 768u;
    }
}

static void streamCaptureLoop(void *, wait_result_t)
{
    uint32_t writeSlot = 0;
    uint32_t lastAppliedExp = gCam.streamExpLines;
    uint32_t lastAppliedGain = gCam.streamGainCode;
    int32_t  lastAppliedFocus = __atomic_load_n(&gCam.focusPos, __ATOMIC_RELAXED);
    uint32_t frameTick = 0;
    const bool rear = (gCam.streamCamIdx == kTbCamRear);
    const unsigned master = rear ? 1u : 0u;
    const uint8_t sid7 = rear ? gCam.rearSid : gCam.frontSid;
    const Window &ife = gCam.ifeLite0;

    while (!__atomic_load_n(&gCam.streamStopReq, __ATOMIC_ACQUIRE)) {
        const uint32_t rxIrq  = rd(ife, 0x009cu);
        const uint32_t rdiIrq = rd(ife, 0x00ecu);
        const uint32_t bdIrq  = rd(ife, 0x008cu);
        const uint32_t busIrq = rd(ife, 0x1228u);

        if (rxIrq)  wr(ife, 0x00a4u, rxIrq);
        if (rdiIrq) wr(ife, 0x00f4u, rdiIrq);
        if (bdIrq)  wr(ife, 0x0094u, bdIrq);
        if (busIrq) {
            wr(ife, 0x1220u, busIrq);
            wr(ife, 0x1230u, 1u);
        }
        if (rxIrq || rdiIrq || bdIrq)
            wr(ife, 0x0014u, 1u);

        if ((rdiIrq & 0x08u) || bdIrq || (busIrq & 0x2u)) {
            __atomic_store_n(&gCam.streamReadySlot, writeSlot, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gCam.streamSeq, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gCam.streamFramesOk, 1u, __ATOMIC_RELAXED);
            writeSlot ^= 1u;
            const uint64_t nextPa = gCam.dmaPa[writeSlot];
            wr(ife, 0x1404u, uint32_t(nextPa >> 8));
            wr(ife, 0x1470u, uint32_t(nextPa & 0xffu));
            wr(ife, 0x0018u, 0x00100010u);

            if ((++frameTick & 1u) == 0u) {
                const uint32_t wantExp = gCam.streamExpLines;
                const uint32_t wantGain = gCam.streamGainCode;
                if (wantExp != lastAppliedExp || wantGain != lastAppliedGain) {
                    applySensorAe(rear, master, sid7, wantExp, wantGain);
                    lastAppliedExp = wantExp;
                    lastAppliedGain = wantGain;
                }
                if (rear && gCam.vcmPresent) {
                    const int32_t wantFocus = __atomic_load_n(&gCam.focusPos, __ATOMIC_RELAXED);
                    if (wantFocus != lastAppliedFocus) {
                        (void)cciWrite8_16(1u, kRearGt9772Sid, 0x03u, uint16_t(wantFocus));
                        lastAppliedFocus = wantFocus;
                    }
                }
            }
        } else if (rdiIrq & 0x10u) {
            const uint64_t curPa = gCam.dmaPa[writeSlot];
            wr(ife, 0x1404u, uint32_t(curPa >> 8));
            wr(ife, 0x1470u, uint32_t(curPa & 0xffu));
            wr(ife, 0x0018u, 0x00100010u);
        }
        IOSleep(2);
    }

    __atomic_store_n(&gCam.streamThreadExited, true, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

static bool bringUpSubsysForProbe()
{
    IOLockLock(gCam.lock);
    gCam.stage = 1;
    if (!ensureSubsysReady()) { IOLockUnlock(gCam.lock); return false; }

    gCam.stage = 10;
    if (!powerSensors(true, false, true, true)) { gCam.err = -10; IOLockUnlock(gCam.lock); return false; }

    // Probe Front GC13A2 on CCI0 Master 0 (7-bit 0x39, reg 0x03f0 -> 0x13a2)
    gCam.stage = 11;
    uint8_t idBuf[3] = {};
    gCam.frontSid = kFrontGc13a2Sid;
    gCam.frontRc = cciRead16(0u, kFrontGc13a2Sid, 0x03f0u, idBuf, 2u, &gCam.frontIrq);
    if (gCam.frontRc == 0) gCam.frontId = (uint32_t(idBuf[0]) << 8) | idBuf[1];
    gCam.frontPresent = (gCam.frontRc == 0 && (gCam.frontId == 0x13a2u || gCam.frontId == 0x13a0u));

    // Probe Rear OV13B10 on CCI0 Master 1 (7-bit 0x36, reg 0x300a -> 0x560d42)
    gCam.stage = 12;
    idBuf[0] = idBuf[1] = idBuf[2] = 0;
    gCam.rearSid = kRearOv13b10Sid;
    gCam.rearRc = cciRead16(1u, kRearOv13b10Sid, 0x300au, idBuf, 3u, &gCam.rearIrq);
    if (gCam.rearRc != 0) {
        gCam.rearSid = 0x10u;
        gCam.rearRc = cciRead16(1u, 0x10u, 0x300au, idBuf, 3u, &gCam.rearIrq);
        if (gCam.rearRc != 0) gCam.rearSid = kRearOv13b10Sid;
    }
    if (gCam.rearRc == 0) gCam.rearId = (uint32_t(idBuf[0]) << 16) | (uint32_t(idBuf[1]) << 8) | idBuf[2];
    gCam.rearPresent = (gCam.rearRc == 0 && gCam.rearId == 0x560d42u);

    // Pre-configure Apps SMMU bypass + 2x6 MiB ping-pong DMA buffers at boot while RAM is unfragmented
    printf("TB710FU Camera: step smmu+dma (front=%u/0x%x rear=%u/0x%x)\n",
           unsigned(gCam.frontPresent), gCam.frontId, unsigned(gCam.rearPresent), gCam.rearId);
    (void)setupCamSmmu();
    (void)allocDmaBuffer();

    // Keep camera-exclusive LDOs & MCLKs OFF when idle
    (void)powerSensors(false, false, true, true);
    gCam.stage = 13;
    printf("TB710FU Camera: probe done front_gc13a2=(rc=%d id=0x%04x ok=%u) rear_ov13b10=(rc=%d id=0x%06x ok=%u) smmu=0x%x\n",
           gCam.frontRc, gCam.frontId, unsigned(gCam.frontPresent),
           gCam.rearRc, gCam.rearId, unsigned(gCam.rearPresent), gCam.smmuStatus);
    IOLockUnlock(gCam.lock);
    return true;
}

static void cameraWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "tb710fu-camera");
    IOSleep(10000);
    (void)bringUpSubsysForProbe();
    tb710fu_uvc_start();
    thread_terminate(current_thread());
}

} // namespace

extern "C" void tb710fu_camera_start(void)
{
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("tb710fu-cam", &enabled, sizeof(enabled)) || !enabled)
        return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gCam.lock = IOLockAlloc();
    if (!gCam.lock) return;
    thread_t thr = nullptr;
    if (kernel_thread_start(cameraWorker, nullptr, &thr) == KERN_SUCCESS)
        thread_deallocate(thr);
}

extern "C" bool tb710fu_camera_is_present(uint32_t camIdx)
{
    if (camIdx == kTbCamRear)  return gCam.rearPresent;
    if (camIdx == kTbCamFront) return gCam.frontPresent;
    return false;
}

extern "C" int tb710fu_camera_stream_open(uint32_t camIdx)
{
    if (!gCam.lock || camIdx >= kTbCamCount) return EINVAL;
    IOLockLock(gCam.lock);
    if (gCam.streamActive) {
        if (gCam.streamCamIdx == camIdx) {
            IOLockUnlock(gCam.lock);
            return 0;
        }
        IOLockUnlock(gCam.lock);
        tb710fu_camera_stream_close(gCam.streamCamIdx);
        IOLockLock(gCam.lock);
    }

    const bool rear = (camIdx == kTbCamRear);
    if (!setupCamSmmu() || !allocDmaBuffer() || !ensureSubsysReady() || !powerSensors(true, true, rear, !rear)) {
        IOLockUnlock(gCam.lock);
        return EIO;
    }

    gCam.streamCamIdx = camIdx;
    gCam.streamW      = rear ? 2080u : 2104u;
    gCam.streamH      = rear ? 1170u : 1560u;
    gCam.streamStride = rear ? 2608u : 2640u;
    gCam.streamFrameBytes = gCam.streamStride * gCam.streamH;
    gCam.streamReadySlot = 0;
    gCam.streamSeq = 0;
    gCam.streamExpLines = rear ? 2400u : 2600u;
    gCam.streamGainCode = rear ? 256u : 512u; // Start at 4x (Rear) / 8x (Front) for instant indoor preview
    gCam.ispGain = 256u;
    gCam.awbRGain = 320u;
    gCam.awbBGain = 360u;

    for (unsigned s = 0; s < 2; ++s) {
        memset(gCam.dmaVa[s], 0x10, gCam.streamFrameBytes);
        cacheInvalidate(gCam.dmaVa[s], gCam.streamFrameBytes);
    }

    const Window &phy = rear ? gCam.csiphy4 : gCam.csiphy1;
    const uint32_t phyIdx = rear ? 4u : 1u;
    const uint8_t settle = rear ? 0x14u : 0x24u;
    csiphyStart4LaneDphy(phy, settle);

    const Window &ife = gCam.ifeLite0;
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0204u, 0u);
    wr(ife, 0x000cu, (1u << 4) | 1u);
    wr(ife, 0x0010u, 2u);
    for (unsigned i = 0; i < 2000; ++i) {
        if (rd(ife, 0x007cu) & 1u) break;
        IODelay(5);
    }
    wr(ife, 0x0084u, 0xffffffffu);
    wr(ife, 0x0094u, 0xffffffffu);
    wr(ife, 0x00a4u, 0xffffffffu);
    wr(ife, 0x00f4u, 0xffffffffu);
    wr(ife, 0x0014u, 1u);

    const uint32_t rdi0Cfg0 = (0u << 22) | (0x2bu << 16) | (0xfu << 12) |
                              (1u << 6) | (2u << 8) | (1u << 31);
    wr(ife, 0x0500u, rdi0Cfg0);
    wr(ife, 0x0510u, (1u << 3));
    wr(ife, 0x0514u, 0x9u);
    wr(ife, 0x0580u, 0x3u);
    wr(ife, 0x0504u, 1u);

    wr(ife, 0x1014u, 0xffffffffu);
    wr(ife, 0x1018u, 0xffffffffu);
    wr(ife, 0x1208u, 0xffffffffu);
    wr(ife, 0x1220u, 0xffffffffu);
    wr(ife, 0x1230u, 1u);
    wr(ife, 0x1218u, 0xffffffffu);
    wr(ife, 0x1260u, 0xffffffffu);
    wr(ife, 0x1404u, uint32_t(gCam.dmaPa[0] >> 8));
    wr(ife, 0x1470u, uint32_t(gCam.dmaPa[0] & 0xffu));
    wr(ife, 0x1408u, uint32_t(gCam.streamFrameBytes >> 8));
    wr(ife, 0x140cu, (gCam.streamH << 16) | (gCam.streamStride / 16u));
    wr(ife, 0x1410u, 0u);
    wr(ife, 0x1414u, gCam.streamStride);
    wr(ife, 0x1418u, 0u);
    wr(ife, 0x1460u, 0u);
    wr(ife, 0x1400u, 1u);

    wr(ife, 0x0080u, 0xffffffffu);
    wr(ife, 0x0090u, 0xffffffffu);
    wr(ife, 0x00a0u, 0xffffffffu);
    wr(ife, 0x00f0u, 0xffffffffu);
    wr(ife, 0x0018u, 0x00100010u);

    const uint32_t rxCfg0 = (3u << 0) | (0x3210u << 4) | ((phyIdx + 1u) << 20);
    wr(ife, 0x0200u, rxCfg0);
    wr(ife, 0x0204u, (1u << 6) | (1u << 0));
    wr(ife, 0x0018u, 0x00100010u);

    (void)programSensorStreamOn(rear, gCam.streamExpLines, gCam.streamGainCode);

    __atomic_store_n(&gCam.streamStopReq, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gCam.streamThreadExited, false, __ATOMIC_RELEASE);
    gCam.streamActive = true;
    thread_t thr = nullptr;
    if (kernel_thread_start(streamCaptureLoop, nullptr, &thr) == KERN_SUCCESS) {
        thread_deallocate(thr);
    } else {
        __atomic_store_n(&gCam.streamThreadExited, true, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gCam.lock);
    return 0;
}

extern "C" int tb710fu_camera_stream_grab_yuy2(uint32_t camIdx, uint8_t *dstYuy2, uint32_t *outSeq)
{
    if (!dstYuy2 || camIdx >= kTbCamCount) return EINVAL;
    if (!gCam.streamActive || gCam.streamCamIdx != camIdx) return ENODEV;

    const uint32_t wantPrev = outSeq ? *outSeq : 0u;
    uint32_t seq = __atomic_load_n(&gCam.streamSeq, __ATOMIC_ACQUIRE);
    for (unsigned wait = 0; wait < 40 && seq == wantPrev && gCam.streamActive; ++wait) {
        IOSleep(2);
        seq = __atomic_load_n(&gCam.streamSeq, __ATOMIC_ACQUIRE);
    }
    if (outSeq) *outSeq = seq;

    if (seq == 0u || !gCam.dmaVa[0] || !gCam.dmaVa[1]) {
        for (size_t i = 0; i < kTbCamOutYuy2Bytes; i += 2) {
            dstYuy2[i] = 0x18u;
            dstYuy2[i + 1] = 0x80u;
        }
        return 0;
    }

    const uint32_t slot = __atomic_load_n(&gCam.streamReadySlot, __ATOMIC_ACQUIRE) & 1u;
    uint8_t *raw = gCam.dmaVa[slot];
    cacheInvalidate(raw, gCam.streamFrameBytes);
    debayerRaw10ToYuy2(raw, gCam.streamW, gCam.streamH, gCam.streamStride, camIdx == kTbCamRear, dstYuy2);
    return 0;
}

extern "C" void tb710fu_camera_stream_close(uint32_t camIdx)
{
    if (!gCam.lock) return;
    IOLockLock(gCam.lock);
    if (!gCam.streamActive || (camIdx < kTbCamCount && gCam.streamCamIdx != camIdx)) {
        IOLockUnlock(gCam.lock);
        return;
    }
    __atomic_store_n(&gCam.streamStopReq, true, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < 200; ++i) {
        if (__atomic_load_n(&gCam.streamThreadExited, __ATOMIC_ACQUIRE)) break;
        IOSleep(2);
    }
    const bool rear = (gCam.streamCamIdx == kTbCamRear);
    const Window &phy = rear ? gCam.csiphy4 : gCam.csiphy1;
    const Window &ife = gCam.ifeLite0;

    programSensorStreamOff(rear);
    IOSleep(2);
    wr(ife, 0x1400u, 0u);
    wr(ife, 0x0200u, 0u);
    wr(ife, 0x0500u, 0u);
    csiphyStop(phy);
    (void)powerSensors(false, true, rear, !rear);
    gCam.streamActive = false;
    IOLockUnlock(gCam.lock);
}

extern "C" int tb710fu_camera_capture_test(int sensorSel)
{
    if (!gCam.lock) return EINVAL;
    if (sensorSel == 10 || sensorSel == 11) {
        const uint32_t camIdx = (sensorSel == 10) ? kTbCamRear : kTbCamFront;
        if (!gCam.snapYuy2) {
            gCam.snapYuy2 = static_cast<uint8_t *>(IOMallocData(kTbCamOutYuy2Bytes));
            if (!gCam.snapYuy2) return ENOMEM;
        }
        gCam.snapBytes = 0;
        int rc = tb710fu_camera_stream_open(camIdx);
        if (rc != 0) return rc;
        uint32_t seq = 0;
        for (int f = 0; f < 20; ++f) {
            rc = tb710fu_camera_stream_grab_yuy2(camIdx, gCam.snapYuy2, &seq);
            if (rc != 0) break;
        }
        if (rc == 0) gCam.snapBytes = kTbCamOutYuy2Bytes;
        tb710fu_camera_stream_close(camIdx);
        return rc;
    }
    if (sensorSel < 1 || sensorSel > 2) return EINVAL;
    if (gCam.streamActive) tb710fu_camera_stream_close(gCam.streamCamIdx);
    (void)runCaptureTest(uint32_t(sensorSel));
    return 0;
}

extern "C" int tb710fu_camera_get_focus(void)
{
    return __atomic_load_n(&gCam.focusPos, __ATOMIC_RELAXED);
}

extern "C" int tb710fu_camera_set_focus(int pos)
{
    if (pos < 0 || pos > 1023) return EINVAL;
    __atomic_store_n(&gCam.focusPos, pos, __ATOMIC_RELAXED);
    return 0;
}

extern "C" int tb710fu_camera_get_orient(void)
{
    return __atomic_load_n(&gCam.orientMask, __ATOMIC_RELAXED);
}

extern "C" int tb710fu_camera_set_orient(int mask)
{
    __atomic_store_n(&gCam.orientMask, mask & 0xff, __ATOMIC_RELAXED);
    return 0;
}

extern "C" size_t tb710fu_camera_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const auto &c = gCam.lastCap;
    int n = snprintf(dst, cap,
        "TB710FU camera: stage=%u err=%d rpmh=0x%x smmu=0x%x gdsc=0x%x pll0=0x%x qch=0x%x->0x%x "
        "cpas=0x%x cci0=0x%x csid=0x%x vfe=0x%x "
        "front_gc13a2=(rc=%d sid=0x%02x id=0x%04x irq=0x%x present=%u) "
        "rear_ov13b10=(rc=%d sid=0x%02x id=0x%06x irq=0x%x present=%u vcm=%u focus=%d)\n"
        "stream: active=%u cam=%u seq=%u ok=%u exp=%u gain=0x%x awb=(%u,%u) rgb=(%u,%u,%u) y=(%u..%u) orient=0x%x\n"
        "capture: rc=%d sens=%u %ux%u/%u pa=0x%llx wr_fail=%u sof=%u eof=%u bd=%u pkts=%u "
        "irq=(rx=0x%x rdi=0x%x bus=0x%x) meas=(0x%x,0x%x) vfe=(addr=0x%x ovf=0x%x vio=0x%x) "
        "smmu=(gfsr=0x%x cbfsr=0x%x) phy=(0x%x,0x%x,0x%x clk=0x%x) pix=(chg=%u min=%u max=%u avg=%u csum=0x%08x)\n",
        gCam.stage, gCam.err, gCam.rpmhMask, gCam.smmuStatus, gCam.gdscVal, gCam.pll0Mode, gCam.qchBefore, gCam.qchAfter,
        gCam.cpasVer, gCam.cciVer, gCam.csidLite0Ver, gCam.vfeLite0Ver,
        gCam.frontRc, unsigned(gCam.frontSid), gCam.frontId, gCam.frontIrq, unsigned(gCam.frontPresent),
        gCam.rearRc, unsigned(gCam.rearSid), gCam.rearId, gCam.rearIrq, unsigned(gCam.rearPresent),
        unsigned(gCam.vcmPresent), int(__atomic_load_n(&gCam.focusPos, __ATOMIC_RELAXED)),
        unsigned(gCam.streamActive), gCam.streamCamIdx, gCam.streamSeq, gCam.streamFramesOk,
        gCam.streamExpLines, gCam.streamGainCode, gCam.awbRGain, gCam.awbBGain,
        gCam.streamMeanR, gCam.streamMeanG, gCam.streamMeanB, gCam.streamYMin, gCam.streamYMax,
        unsigned(__atomic_load_n(&gCam.orientMask, __ATOMIC_RELAXED)),
        c.rc, c.sensor, c.width, c.height, c.stride, (unsigned long long)c.dmaPa,
        c.writeFails, c.sofCnt, c.eofCnt, c.bufDoneCnt, c.pktsRcvd,
        c.rxIrqSeen, c.rdiIrqSeen, c.busIrqSeen, c.meas0, c.meas1,
        c.vfeAddrStatus, c.vfeOverflow, c.vfeViolation,
        c.smmuGfsr, c.smmuCbFsr, c.phySt0, c.phySt1, c.phySt2, c.phyClkRb,
        c.changedBytes, c.pixMin, c.pixMax, c.pixAvg, c.checksum);
    size_t used = n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
    if (used + 1 < cap)
        used += tb710fu_uvc_report(dst + used, cap - used);
    return used;
}
