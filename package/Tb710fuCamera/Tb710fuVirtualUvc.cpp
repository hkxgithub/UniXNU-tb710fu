// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo TB710FU Pure-Kernel Virtual UVC 1.1 Camera Host Controller
//
// Subclasses stock AppleUSBHostController & AppleUSBHostPort (macOS 27.3 IOUSBHostFamily)
// to present TB710FU's physical SM8650 OV13B10 (Rear) and GC13A2 (Front) cameras as
// standard USB 2.0 High-Speed UVC 1.1 Bulk-IN cameras (1280x720 YUY2 @ 30fps).
// Matched automatically by stock Apple UVCAssistant.systemextension with zero userspace hacks.
// Parent metaclasses are resolved dynamically via OSMetaClass::getMetaClassWithName() for
// full KASLR safety; base-class methods bind via PAC-verified XnuPrelink .original stubs.
//
// Provenance: adapted from breezeczz/UniXNU-caihong PadVirtualUvc.cpp (BSD-2-Clause-Patent).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <mach/kmod.h>
#include <string.h>
#include "OriginalUsbUvcABI.h"
#include "Tb710fuCamera.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint32_t kUsbSpeedHigh = 2u;
constexpr uint32_t kUvcMaxPayload = 65536u;
constexpr uint32_t kUvcFrameBytes = kTbCamOutYuy2Bytes; // 1280 * 720 * 2 = 1,843,200
constexpr uint32_t kUvcFrameInterval = 333333u;          // 30 fps (100 ns units)
constexpr uint32_t kUvcClockHz = 48000000u;

const OSMetaClass *gUvcHcParent = nullptr;
const OSMetaClass *gUvcPortParent = nullptr;

struct __attribute__((packed)) UsbSetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
};

struct CreatePipeArgs {
    const void *endpointDescriptor;
    const void *configurationDescriptor;
    IOService  *device;
    IOService  *interface;
};

struct __attribute__((packed)) UvcProbeCommit {
    uint16_t bmHint;
    uint8_t  bFormatIndex;
    uint8_t  bFrameIndex;
    uint32_t dwFrameInterval;
    uint16_t wKeyFrameRate;
    uint16_t wPFrameRate;
    uint16_t wCompQuality;
    uint16_t wCompWindowSize;
    uint16_t wDelay;
    uint32_t dwMaxVideoFrameSize;
    uint32_t dwMaxPayloadTransferSize;
    uint32_t dwClockFrequency;
    uint8_t  bmFramingInfo;
    uint8_t  bPreferedVersion;
    uint8_t  bMinVersion;
    uint8_t  bMaxVersion;
};
static_assert(sizeof(UvcProbeCommit) == 34, "UVC 1.1 Probe/Commit struct size");

// Standard USB 2.0 Device Descriptor template (idProduct patched per camera: 0x7100 Front, 0x7101 Rear)
static const uint8_t kDeviceDescTemplate[18] = {
    18,         // bLength
    0x01,       // bDescriptorType = DEVICE
    0x00, 0x02, // bcdUSB = 2.00
    0xEF,       // bDeviceClass = Misc (IAD)
    0x02,       // bDeviceSubClass = Common
    0x01,       // bDeviceProtocol = IAD
    64,         // bMaxPacketSize0
    0xEF, 0x17, // idVendor = 0x17EF (Lenovo)
    0x00, 0x71, // idProduct = 0x7100 (Front) / 0x7101 (Rear)
    0x00, 0x01, // bcdDevice = 1.00
    1,          // iManufacturer
    2,          // iProduct
    3,          // iSerialNumber
    1,          // bNumConfigurations
};

static const uint8_t kDeviceQualDesc[10] = {
    10, 0x06, 0x00, 0x02, 0xEF, 0x02, 0x01, 64, 1, 0
};

static const uint8_t kConfigDesc[182] = {
    // Configuration Descriptor (9)
    9, 0x02, 182, 0,
    2, 1, 0, 0x80, 250,

    // Interface Association Descriptor (8)
    8, 0x0B, 0, 2, 0x0E, 0x03, 0x00, 2,

    // Interface 0: VideoControl (VC)
    9, 0x04, 0, 0, 1, 0x0E, 0x01, 0x00, 2,
    // CS_INTERFACE: VC_HEADER (13), wTotalLength = 51
    13, 0x24, 0x01, 0x10, 0x01, 51, 0x00, 0x00, 0x6C, 0xDC, 0x02, 1, 1,
    // CS_INTERFACE: VC_INPUT_TERMINAL (Camera Terminal, 18)
    18, 0x24, 0x02, 1, 0x01, 0x02, 0, 0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 3, 0x00, 0x00, 0x00,
    // CS_INTERFACE: VC_PROCESSING_UNIT (11)
    11, 0x24, 0x05, 2, 1, 0x00, 0x00, 2, 0x00, 0x00, 0,
    // CS_INTERFACE: VC_OUTPUT_TERMINAL (9)
    9, 0x24, 0x03, 3, 0x01, 0x01, 0, 2, 0,
    // Interrupt-IN EP 0x82 (7) + CS_ENDPOINT (5)
    7, 0x05, 0x82, 0x03, 16, 0x00, 8,
    5, 0x25, 0x03, 16, 0x00,

    // Interface 1: VideoStreaming (VS) Bulk-IN
    9, 0x04, 1, 0, 1, 0x0E, 0x02, 0x00, 0,
    // CS_INTERFACE: VS_INPUT_HEADER (14), wTotalLength = 77
    14, 0x24, 0x01, 1, 77, 0x00, 0x81, 0x00, 3, 0x00, 0x00, 0x00, 1, 0x00,
    // CS_INTERFACE: VS_FORMAT_UNCOMPRESSED YUY2 (27)
    27, 0x24, 0x04, 1, 1,
    0x59, 0x55, 0x59, 0x32, 0x00, 0x00, 0x10, 0x00,
    0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71,
    16, 1, 16, 9, 0x00, 0x00,
    // CS_INTERFACE: VS_FRAME_UNCOMPRESSED 1280x720 @ 30fps (30)
    30, 0x24, 0x05, 1, 0x00,
    0x00, 0x05, 0xD0, 0x02,
    0x00, 0x00, 0x5E, 0x1A, 0x00, 0x00, 0x5E, 0x1A,
    0x00, 0x20, 0x1C, 0x00, 0x15, 0x16, 0x05, 0x00,
    1, 0x15, 0x16, 0x05, 0x00,
    // CS_INTERFACE: VS_COLORFORMAT (6)
    6, 0x24, 0x0D, 1, 1, 4,
    // Bulk-IN EP 0x81 (7)
    7, 0x05, 0x81, 0x02, 0x00, 0x02, 0x00,
};

static uint32_t buildStringDesc(uint8_t idx, uint32_t camIdx, uint8_t *out, uint32_t cap)
{
    if (idx == 0) {
        if (cap < 4) return 0;
        out[0] = 4; out[1] = 0x03; out[2] = 0x09; out[3] = 0x04;
        return 4;
    }
    const char *s = nullptr;
    if (idx == 1)      s = "Lenovo";
    else if (idx == 2) s = (camIdx == kTbCamRear) ? "TB710FU Rear Camera" : "TB710FU Front Camera";
    else if (idx == 3) s = (camIdx == kTbCamRear) ? "TB710FU-OV13B10-REAR" : "TB710FU-GC13A2-FRONT";
    else return 0;

    size_t len = strlen(s);
    uint32_t total = uint32_t(2 + len * 2);
    if (total > 254) total = 254;
    if (total > cap) total = cap;
    out[0] = uint8_t(2 + len * 2);
    out[1] = 0x03;
    for (size_t i = 0; i < len && (2 + i * 2 + 1) < total; ++i) {
        out[2 + i * 2]     = uint8_t(s[i]);
        out[2 + i * 2 + 1] = 0;
    }
    return total;
}

static UvcProbeCommit defaultProbeCommit()
{
    UvcProbeCommit p{};
    p.bmHint = 1u;
    p.bFormatIndex = 1u;
    p.bFrameIndex = 1u;
    p.dwFrameInterval = kUvcFrameInterval;
    p.wDelay = 33u;
    p.dwMaxVideoFrameSize = kUvcFrameBytes;
    p.dwMaxPayloadTransferSize = kUvcMaxPayload;
    p.dwClockFrequency = kUvcClockHz;
    p.bmFramingInfo = 0x03u;
    p.bPreferedVersion = 1u;
    p.bMinVersion = 1u;
    p.bMaxVersion = 1u;
    return p;
}

static uint64_t nowMicroframes()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 125000ULL;
}

struct QueuedReq {
    void     *req = nullptr;
    void     *pipe = nullptr;
    uint32_t  camIdx = 0;
    bool      isBulk = false;
};

constexpr size_t kMaxQueue = 64;

struct UvcStats {
    uint32_t stage = 0;
    uint32_t portsCreated = 0;
    uint32_t devicesCreated = 0;
    uint32_t pipesCreated = 0;
    uint32_t ctrlReqs = 0;
    uint32_t ctrlDone = 0;
    uint32_t uvcProbeReqs = 0;
    uint32_t uvcCommitReqs = 0;
    uint32_t bulkReqs = 0;
    uint32_t bulkFramesSent = 0;
    uint32_t bulkAborts = 0;
    uint32_t streamOpens = 0;
    uint32_t streamCloses = 0;
    IOReturn hcPwrRc = 0;
    IOReturn p0PwrRc = 0;
    IOReturn p0ResetRc = 0;
    IOReturn p1ResetRc = 0;
    IOReturn d0PwrRc = 0;
    IOReturn d1PwrRc = 0;
};

static UvcStats gUvcStats;
static uint32_t gUvcStarted;

} // namespace

extern "C" const OSMetaClass *tb710fu_uvc_hc_parent(void)
{
    if (!gUvcHcParent) panic("TB710FU UVC: AppleUSBHostController parent not resolved");
    return gUvcHcParent;
}

extern "C" const OSMetaClass *tb710fu_uvc_port_parent(void)
{
    if (!gUvcPortParent) panic("TB710FU UVC: AppleUSBHostPort parent not resolved");
    return gUvcPortParent;
}

// ============================================================================
// Tb710fuVirtualUvcPort : AppleUSBHostPort
// ============================================================================
class Tb710fuVirtualUvcPort : public AppleUSBHostPort {
    OSDeclareDefaultStructors(Tb710fuVirtualUvcPort)
public:
    uint32_t   camIdx = 0;
    bool       powered = true;
    IOService *createdDev = nullptr;

    IOReturn PORT_POWER_OFF() override {
        powered = false;
        return kIOReturnSuccess;
    }
    IOReturn PORT_POWER_ON() override {
        powered = true;
        return kIOReturnSuccess;
    }
    IOReturn PORT_SUSPEND() override {
        return kIOReturnSuccess;
    }
    IOReturn PORT_RESUME() override {
        return kIOReturnSuccess;
    }
    IOService *PORT_RESET_AND_CREATE_DEVICE(uint32_t options) override {
        IOService *dev = this->PORT_CREATE_DEVICE(options);
        if (dev) createdDev = dev;
        return dev;
    }
    IOReturn PORT_GET_STATUS_GATED(uint32_t &status) override {
        status |= this->PORT_GET_PORT_TYPE();
        if (powered) {
            status |= 0x0300u | 0x1000u; // Connected High-Speed + Enabled
        }
        return kIOReturnSuccess;
    }
    uint32_t PORT_GET_SPEED() override {
        return powered ? kUsbSpeedHigh : 8u;
    }
};

Tb710fuVirtualUvcPort::MetaClass Tb710fuVirtualUvcPort::gMetaClass;
const OSMetaClass * const Tb710fuVirtualUvcPort::metaClass = &Tb710fuVirtualUvcPort::gMetaClass;
const OSMetaClass * const Tb710fuVirtualUvcPort::superClass = &IOService::gMetaClass;
Tb710fuVirtualUvcPort::Tb710fuVirtualUvcPort(const OSMetaClass *meta) : AppleUSBHostPort(meta) {}
Tb710fuVirtualUvcPort::~Tb710fuVirtualUvcPort() {}
const OSMetaClass *Tb710fuVirtualUvcPort::getMetaClass() const { return &gMetaClass; }
Tb710fuVirtualUvcPort::MetaClass::MetaClass()
    : OSMetaClass("Tb710fuVirtualUvcPort", tb710fu_uvc_port_parent(), sizeof(Tb710fuVirtualUvcPort)) {}
OSDefineBasicStructors(Tb710fuVirtualUvcPort, AppleUSBHostPort)
OSDefineOperatorMethods(Tb710fuVirtualUvcPort)

// ============================================================================
// Tb710fuVirtualUvcController : AppleUSBHostController
// ============================================================================
class Tb710fuVirtualUvcController : public AppleUSBHostController {
    OSDeclareDefaultStructors(Tb710fuVirtualUvcController)
    using super = AppleUSBHostController;
public:
    IOLock          *qLock = nullptr;
    QueuedReq        queue[kMaxQueue]{};
    size_t           qCount = 0;
    void            *ctrlDoneQ[kMaxQueue]{};
    size_t           ctrlDoneCnt = 0;
    bool             ctrlThreadRunning = false;
    bool             ctrlThreadStop = false;
    UvcProbeCommit   probeState[kTbCamCount]{};
    UvcProbeCommit   commitState[kTbCamCount]{};
    uint8_t          cfgVal[kTbCamCount]{};
    IOService       *devByCam[kTbCamCount]{};
    Tb710fuVirtualUvcPort *ports[kTbCamCount]{};
    uint32_t         portCamMap[kTbCamCount + 1]{};
    uint32_t         numPorts = 0;
    uint16_t         nextUsbAddr = 0;
    bool             portsCreatedFlag = false;
    bool             streamerRunning = false;
    bool             streamerStop = false;
    uint8_t         *yuy2Buf = nullptr;

    bool init(OSDictionary *dict = nullptr) override {
        if (!super::init(dict)) return false;
        qLock = IOLockAlloc();
        for (uint32_t i = 0; i < kTbCamCount; ++i) {
            probeState[i] = defaultProbeCommit();
            commitState[i] = defaultProbeCommit();
        }
        return qLock != nullptr;
    }

    bool start(IOService *provider) override {
        if (!super::start(provider)) return false;
        if (!ctrlThreadRunning) {
            ctrlThreadRunning = true;
            ctrlThreadStop = false;
            thread_t thr = nullptr;
            if (kernel_thread_start(ctrlCompleterEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                ctrlThreadRunning = false;
            }
        }
        if (!portsCreatedFlag) {
            if (this->HC_CREATE_PORTS() != kIOReturnSuccess) return false;
        }
        return true;
    }

    void free() override {
        streamerStop = true;
        ctrlThreadStop = true;
        if (yuy2Buf) { IOFreeData(yuy2Buf, kUvcFrameBytes); yuy2Buf = nullptr; }
        if (qLock) { IOLockFree(qLock); qLock = nullptr; }
        super::free();
    }

    static IOReturn completeReqAction(OSObject *, void *arg0, void *, void *, void *) {
        if (arg0) uvc_req_complete(arg0);
        return kIOReturnSuccess;
    }

    void completeReqOnWorkLoop(void *req) {
        if (!req) return;
        IOService *dev = uvc_req_get_device(req);
        IOWorkLoop *wl = dev ? dev->getWorkLoop() : this->getWorkLoop();
        if (wl) {
            (void)wl->runAction(completeReqAction, this, req);
        } else {
            uvc_req_complete(req);
        }
    }

    static void ctrlCompleterEntry(void *arg, wait_result_t) {
        static_cast<Tb710fuVirtualUvcController *>(arg)->ctrlCompleterLoop();
        thread_terminate(current_thread());
    }

    void ctrlCompleterLoop() {
        while (!ctrlThreadStop) {
            void *req = nullptr;
            IOLockLock(qLock);
            if (ctrlDoneCnt > 0) {
                req = ctrlDoneQ[0];
                for (size_t i = 1; i < ctrlDoneCnt; ++i) ctrlDoneQ[i - 1] = ctrlDoneQ[i];
                --ctrlDoneCnt;
            }
            IOLockUnlock(qLock);
            if (req) {
                completeReqOnWorkLoop(req);
                gUvcStats.ctrlDone++;
            } else {
                IOSleep(1);
            }
        }
    }

    IOReturn HC_CREATE_PORTS() override {
        if (portsCreatedFlag) return kIOReturnSuccess;
        portsCreatedFlag = true;
        IOReturn rc = super::HC_CREATE_PORTS();
        if (rc != kIOReturnSuccess) return rc;

        // Rear first (Port 1, PID 0x7101), Front second (Port 2, PID 0x7100) so Front wins LIFO default camera
        uint32_t camsToExpose[kTbCamCount];
        uint32_t nCams = 0;
        if (tb710fu_camera_is_present(kTbCamRear))  camsToExpose[nCams++] = kTbCamRear;
        if (tb710fu_camera_is_present(kTbCamFront)) camsToExpose[nCams++] = kTbCamFront;
        if (nCams == 0) return kIOReturnSuccess;
        if (nCams > numPorts) nCams = numPorts;

        for (uint32_t i = 0; i < nCams; ++i) {
            const uint32_t portNum = i + 1u;
            const uint32_t camIdx = camsToExpose[i];
            portCamMap[portNum] = camIdx;

            OSDictionary *pdict = OSDictionary::withCapacity(6);
            if (!pdict) continue;
            OSData *pnData = OSData::withBytes(&portNum, sizeof(portNum));
            OSData *pData  = OSData::withBytes(&portNum, sizeof(portNum));
            OSNumber *conn = OSNumber::withNumber(255ULL, 32);
            uint32_t locId = 0x05100000u + (portNum << 16);
            OSNumber *loc  = OSNumber::withNumber(locId, 32);
            if (pnData) { pdict->setObject("usb-port-number", pnData); pnData->release(); }
            if (pData)  { pdict->setObject("port", pData); pData->release(); }
            if (conn)   { pdict->setObject("UsbConnector", conn); conn->release(); }
            if (loc)    { pdict->setObject("locationID", loc); loc->release(); }

            auto *port = new Tb710fuVirtualUvcPort;
            if (port && port->init(pdict)) {
                port->camIdx = camIdx;
                port->powered = true;
                if (port->attach(this)) {
                    if (port->start(this)) {
                        ports[i] = port;
                        port->registerService();
                        gUvcStats.portsCreated++;
                    } else {
                        port->detach(this);
                        port->release();
                    }
                } else {
                    port->release();
                }
            } else if (port) {
                port->release();
            }
            pdict->release();
        }
        return kIOReturnSuccess;
    }

    IOService *HC_CREATE_DEVICE(uint32_t speed, uint32_t routeOrPort, uint32_t options) override {
        uint16_t addr = ++nextUsbAddr;
        if (addr == 0 || addr > 127u) addr = nextUsbAddr = 1u;
        IOService *dev = this->HC_CREATE_IOUSB_DEVICE(speed ? speed : kUsbSpeedHigh, addr, options);
        if (dev) {
            uint32_t portNum = routeOrPort;
            if (portNum > kTbCamCount) portNum = (routeOrPort >> 20) & 0xfu;
            const uint32_t camIdx = (portNum >= 1u && portNum <= kTbCamCount) ? portCamMap[portNum] : portCamMap[1];
            if (camIdx < kTbCamCount) devByCam[camIdx] = dev;
            gUvcStats.devicesCreated++;
        }
        return dev;
    }

    IOReturn HC_DESTROY_DEVICE(IOService *dev) override {
        for (uint32_t i = 0; i < kTbCamCount; ++i) {
            if (devByCam[i] == dev) {
                devByCam[i] = nullptr;
                tb710fu_camera_stream_close(i);
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_CREATE_PIPE_GATED(void *argsRaw, void **outPipe) override {
        if (!argsRaw || !outPipe) return kIOReturnBadArgument;
        const auto *a = static_cast<const CreatePipeArgs *>(argsRaw);
        const uint16_t addr = a->device ? uvc_dev_get_address(a->device) : 0u;
        void *pipe = uvc_pipe_create(a->endpointDescriptor, a->configurationDescriptor,
                                     this, a->device, a->interface, uint8_t(kUsbSpeedHigh), addr);
        *outPipe = pipe;
        if (!pipe) return kIOReturnNoMemory;
        gUvcStats.pipesCreated++;
        return kIOReturnSuccess;
    }

    uint32_t camForDevice(IOService *dev) const {
        if (dev) {
            for (uint32_t i = 0; i < kTbCamCount; ++i) {
                if (ports[i] && (ports[i]->createdDev == dev || dev->getProvider() == ports[i]))
                    return ports[i]->camIdx;
            }
            for (uint32_t i = 0; i < kTbCamCount; ++i)
                if (devByCam[i] == dev) return i;
            const uint16_t addr = uvc_dev_get_address(dev);
            if (addr >= 1 && addr <= kTbCamCount) return portCamMap[addr];
        }
        return portCamMap[1];
    }

    IOReturn handleControl(void *req, uint32_t camIdx, const UsbSetupPacket *s) {
        gUvcStats.ctrlReqs++;
        IOMemoryDescriptor *buf = uvc_req_get_buffer(req);
        const uint32_t ioLen = uvc_req_get_io_length(req);
        const bool isIn = (s->bmRequestType & 0x80u) != 0;
        const uint8_t reqType = (s->bmRequestType >> 5) & 0x03u;
        const uint8_t recip   = s->bmRequestType & 0x1fu;

        uint8_t resp[256]{};
        uint32_t respLen = 0;
        IOReturn status = kIOReturnSuccess;

        if (reqType == 0) {
            switch (s->bRequest) {
            case 0x06: {
                const uint8_t dType = uint8_t(s->wValue >> 8);
                const uint8_t dIdx  = uint8_t(s->wValue & 0xffu);
                if (dType == 0x01) {
                    memcpy(resp, kDeviceDescTemplate, sizeof(kDeviceDescTemplate));
                    resp[10] = (camIdx == kTbCamFront) ? 0x00u : 0x01u;
                    respLen = sizeof(kDeviceDescTemplate);
                } else if (dType == 0x02) {
                    memcpy(resp, kConfigDesc, sizeof(kConfigDesc));
                    respLen = sizeof(kConfigDesc);
                } else if (dType == 0x06) {
                    memcpy(resp, kDeviceQualDesc, sizeof(kDeviceQualDesc));
                    respLen = sizeof(kDeviceQualDesc);
                } else if (dType == 0x03) {
                    respLen = buildStringDesc(dIdx, camIdx, resp, sizeof(resp));
                    if (!respLen) status = kIOReturnNotResponding;
                } else {
                    status = kIOReturnUnsupported;
                }
                break;
            }
            case 0x05: break;
            case 0x09: cfgVal[camIdx] = uint8_t(s->wValue & 0xffu); break;
            case 0x08: resp[0] = cfgVal[camIdx]; respLen = 1; break;
            case 0x0B: break;
            case 0x0A: resp[0] = 0; respLen = 1; break;
            case 0x00: resp[0] = 0; resp[1] = 0; respLen = 2; break;
            case 0x01:
            case 0x03: break;
            default: status = kIOReturnUnsupported; break;
            }
        } else if (reqType == 1 && recip == 1) {
            const uint8_t iface = uint8_t(s->wIndex & 0xffu);
            const uint8_t cs    = uint8_t(s->wValue >> 8);
            const uint8_t bReq  = s->bRequest;

            if (iface == 1 && (cs == 0x01 || cs == 0x02)) {
                UvcProbeCommit &st = (cs == 0x01) ? probeState[camIdx] : commitState[camIdx];
                if (cs == 0x01) gUvcStats.uvcProbeReqs++;
                else            gUvcStats.uvcCommitReqs++;

                if (bReq == 0x01 && !isIn) {
                    UvcProbeCommit incoming = defaultProbeCommit();
                    if (buf && ioLen >= 26) {
                        const uint32_t n = ioLen < sizeof(UvcProbeCommit) ? ioLen : uint32_t(sizeof(UvcProbeCommit));
                        buf->readBytes(0, &incoming, n);
                    }
                    st = defaultProbeCommit();
                    st.bmHint = incoming.bmHint;
                    if (cs == 0x02) probeState[camIdx] = st;
                    respLen = ioLen;
                } else if (isIn && (bReq == 0x81 || bReq == 0x82 || bReq == 0x83 || bReq == 0x87)) {
                    UvcProbeCommit out = (bReq == 0x81) ? st : defaultProbeCommit();
                    const uint32_t n = (ioLen >= 34) ? 34u : ((ioLen >= 26) ? 26u : ioLen);
                    memcpy(resp, &out, n);
                    respLen = n;
                } else if (isIn && bReq == 0x85) {
                    resp[0] = 34; resp[1] = 0; respLen = 2;
                } else if (isIn && bReq == 0x86) {
                    resp[0] = 0x03; respLen = 1;
                } else {
                    status = kIOReturnUnsupported;
                }
            } else if (iface == 0) {
                if (isIn && bReq == 0x81) {
                    resp[0] = 0; respLen = (ioLen > 0 && ioLen <= 4) ? ioLen : 1u;
                } else if (isIn && bReq == 0x86) {
                    resp[0] = 0x01; respLen = 1;
                } else if (!isIn && bReq == 0x01) {
                    respLen = ioLen;
                } else {
                    status = kIOReturnUnsupported;
                }
            } else {
                status = kIOReturnUnsupported;
            }
        } else {
            status = kIOReturnUnsupported;
        }

        uint32_t xfer = 0;
        if (status == kIOReturnSuccess) {
            if (isIn) {
                xfer = respLen < ioLen ? respLen : ioLen;
                if (buf && xfer > 0) buf->writeBytes(0, resp, xfer);
            } else {
                xfer = ioLen;
            }
        }
        uvc_req_set_status(req, status);
        uvc_req_set_bytes_transferred(req, xfer);
        uvc_req_set_timestamp(req, mach_absolute_time());

        IOLockLock(qLock);
        if (ctrlDoneCnt < kMaxQueue) {
            ctrlDoneQ[ctrlDoneCnt++] = req;
            IOLockUnlock(qLock);
        } else {
            IOLockUnlock(qLock);
            uvc_req_complete(req);
            gUvcStats.ctrlDone++;
        }
        return kIOReturnSuccess;
    }

    IOReturn HC_IO_GATED(void *req) override {
        if (!req) return kIOReturnBadArgument;
        IOService *dev = uvc_req_get_device(req);
        const uint32_t camIdx = camForDevice(dev);
        void *pipe = uvc_req_get_pipe(req);
        const auto *ep = pipe ? static_cast<const uint8_t *>(uvc_pipe_get_ep_desc(pipe, 0)) : nullptr;
        const uint8_t epAddr = ep ? ep[2] : 0u;
        const uint8_t epAttr = ep ? (ep[3] & 0x03u) : 0u;

        if (!ep || (epAddr & 0x0fu) == 0u || epAttr == 0u) {
            const auto *setup = static_cast<const UsbSetupPacket *>(uvc_req_get_setup(req));
            if (setup) return handleControl(req, camIdx, setup);
        }

        const bool isBulk = (epAddr == 0x81u);

        IOLockLock(qLock);
        if (qCount >= kMaxQueue) {
            IOLockUnlock(qLock);
            uvc_req_set_status(req, kIOReturnNoResources);
            uvc_req_set_bytes_transferred(req, 0);
            uvc_req_complete(req);
            return kIOReturnSuccess;
        }
        queue[qCount++] = QueuedReq{req, pipe, camIdx, isBulk};
        if (isBulk) gUvcStats.bulkReqs++;
        bool needStartThread = isBulk && !streamerRunning;
        if (needStartThread) {
            streamerRunning = true;
            streamerStop = false;
        }
        IOLockUnlock(qLock);

        if (needStartThread) {
            thread_t thr = nullptr;
            if (kernel_thread_start(bulkStreamerEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                IOLockLock(qLock);
                streamerRunning = false;
                IOLockUnlock(qLock);
            }
        }
        return kIOReturnSuccess;
    }

    void abortPipeReqs(void *pipe, IOReturn status) {
        void *toAbort[kMaxQueue];
        size_t nAbort = 0;

        IOLockLock(qLock);
        size_t dst = 0;
        for (size_t i = 0; i < qCount; ++i) {
            if (!pipe || queue[i].pipe == pipe) {
                toAbort[nAbort++] = queue[i].req;
            } else {
                queue[dst++] = queue[i];
            }
        }
        qCount = dst;
        IOLockUnlock(qLock);

        for (size_t i = 0; i < nAbort; ++i) {
            gUvcStats.bulkAborts++;
            uvc_req_set_status(toAbort[i], status);
            uvc_req_set_bytes_transferred(toAbort[i], 0);
            IOService *dev = uvc_req_get_device(toAbort[i]);
            IOWorkLoop *wl = dev ? dev->getWorkLoop() : nullptr;
            if (wl && !wl->inGate()) {
                IOLockLock(qLock);
                if (ctrlDoneCnt < kMaxQueue) {
                    ctrlDoneQ[ctrlDoneCnt++] = toAbort[i];
                    IOLockUnlock(qLock);
                    continue;
                }
                IOLockUnlock(qLock);
            }
            uvc_req_complete(toAbort[i]);
        }
    }

    IOReturn HC_ABORT_PIPE_GATED(void *pipe, IOReturn status, IOService *) override {
        abortPipeReqs(pipe, status ? status : kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_CLEAR_PIPE_STALL_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_SUSPEND_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_RESUME_PIPES_GATED(void *) override { return kIOReturnSuccess; }
    IOReturn HC_ADJUST_PIPE_GATED(void *, void *) override { return kIOReturnSuccess; }
    IOReturn HC_CLOSE_PIPE_GATED(void *pipe) override {
        abortPipeReqs(pipe, kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_ENABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_DISABLE_STREAMS_GATED(void *) override { return kIOReturnUnsupported; }
    IOReturn HC_CREATE_STREAM_GATED(void *, void *, uint32_t, void **) override { return kIOReturnUnsupported; }
    IOReturn HC_ABORT_STREAM_GATED(void *, IOReturn) override { return kIOReturnUnsupported; }
    IOReturn HC_CLOSE_STREAM_GATED(void *) override { return kIOReturnUnsupported; }
    void *HC_GET_DMA_COMMAND(uint32_t, uint32_t) override { return nullptr; }
    bool HC_FILTER_OCCURRED(void *) override { return false; }
    void HC_INTERRUPT_OCCURRED(void *, int) override {}
    uint64_t HC_GET_RAW_MICROFRAME() override { return nowMicroframes(); }
    uint64_t HC_MAKE_MICROFRAME(uint64_t frame, uint64_t) const override { return frame; }
    IOReturn HC_GEN_REF_MICROFRAME(uint64_t &out) override {
        out = nowMicroframes();
        return kIOReturnSuccess;
    }

    bool popBulkReq(QueuedReq &out) {
        IOLockLock(qLock);
        for (size_t i = 0; i < qCount; ++i) {
            if (queue[i].isBulk) {
                out = queue[i];
                for (size_t j = i + 1; j < qCount; ++j) queue[j - 1] = queue[j];
                --qCount;
                IOLockUnlock(qLock);
                return true;
            }
        }
        IOLockUnlock(qLock);
        return false;
    }

    static void bulkStreamerEntry(void *arg, wait_result_t) {
        static_cast<Tb710fuVirtualUvcController *>(arg)->bulkStreamerLoop();
        thread_terminate(current_thread());
    }

    void bulkStreamerLoop() {
        if (!yuy2Buf) yuy2Buf = static_cast<uint8_t *>(IOMallocData(kUvcFrameBytes));
        if (!yuy2Buf) {
            IOLockLock(qLock);
            streamerRunning = false;
            IOLockUnlock(qLock);
            return;
        }

        uint32_t openCam = UINT32_MAX;
        uint32_t frameOff = kUvcFrameBytes;
        uint32_t lastSeq = 0;
        uint8_t  fid = 0;
        uint32_t framePts = 0;
        uint32_t idleTicks = 0;

        while (!streamerStop) {
            QueuedReq qr{};
            if (!popBulkReq(qr)) {
                if (++idleTicks > 250) break;
                IOSleep(2);
                continue;
            }
            idleTicks = 0;

            if (openCam != qr.camIdx) {
                if (openCam < kTbCamCount) {
                    tb710fu_camera_stream_close(openCam);
                    gUvcStats.streamCloses++;
                }
                if (tb710fu_camera_stream_open(qr.camIdx) == 0) {
                    openCam = qr.camIdx;
                    gUvcStats.streamOpens++;
                } else {
                    openCam = UINT32_MAX;
                }
                frameOff = kUvcFrameBytes;
                lastSeq = 0;
            }

            if (frameOff >= kUvcFrameBytes) {
                if (openCam < kTbCamCount) {
                    (void)tb710fu_camera_stream_grab_yuy2(openCam, yuy2Buf, &lastSeq);
                } else {
                    for (size_t i = 0; i < kUvcFrameBytes; i += 2) {
                        yuy2Buf[i] = 0x20u; yuy2Buf[i + 1] = 0x80u;
                    }
                }
                frameOff = 0;
                fid ^= 1u;
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
                framePts = uint32_t((ns / 1000ULL) * 48ULL);
            }

            IOMemoryDescriptor *buf = uvc_req_get_buffer(qr.req);
            const uint32_t reqLen = uvc_req_get_io_length(qr.req);
            const uint32_t maxChunk = (reqLen > 12u) ? (reqLen - 12u) : 0u;
            const uint32_t rem = kUvcFrameBytes - frameOff;
            const uint32_t payload = rem < maxChunk ? rem : maxChunk;
            const bool isEof = (frameOff + payload >= kUvcFrameBytes);

            uint8_t hdr[12]{};
            hdr[0] = 12u;
            hdr[1] = uint8_t((fid & 1u) | 0x80u | 0x04u | 0x08u | (isEof ? 0x02u : 0x00u));
            memcpy(hdr + 2, &framePts, 4);
            memcpy(hdr + 6, &framePts, 4);
            const uint16_t sof = uint16_t((nowMicroframes() >> 3) & 0x7ffu);
            memcpy(hdr + 10, &sof, 2);

            uint32_t xfer = 0;
            if (buf && reqLen >= 12u) {
                buf->writeBytes(0, hdr, 12u);
                if (payload > 0) buf->writeBytes(12u, yuy2Buf + frameOff, payload);
                xfer = 12u + payload;
            }
            frameOff += payload;
            if (isEof) gUvcStats.bulkFramesSent++;

            uvc_req_set_status(qr.req, kIOReturnSuccess);
            uvc_req_set_bytes_transferred(qr.req, xfer);
            uvc_req_set_timestamp(qr.req, mach_absolute_time());
            completeReqOnWorkLoop(qr.req);
        }

        if (openCam < kTbCamCount) {
            tb710fu_camera_stream_close(openCam);
            gUvcStats.streamCloses++;
        }

        IOLockLock(qLock);
        streamerRunning = false;
        IOLockUnlock(qLock);
    }
};

Tb710fuVirtualUvcController::MetaClass Tb710fuVirtualUvcController::gMetaClass;
const OSMetaClass * const Tb710fuVirtualUvcController::metaClass = &Tb710fuVirtualUvcController::gMetaClass;
const OSMetaClass * const Tb710fuVirtualUvcController::superClass = &IOService::gMetaClass;
Tb710fuVirtualUvcController::Tb710fuVirtualUvcController(const OSMetaClass *meta) : AppleUSBHostController(meta) {}
Tb710fuVirtualUvcController::~Tb710fuVirtualUvcController() {}
const OSMetaClass *Tb710fuVirtualUvcController::getMetaClass() const { return &gMetaClass; }
Tb710fuVirtualUvcController::MetaClass::MetaClass()
    : OSMetaClass("Tb710fuVirtualUvcController", tb710fu_uvc_hc_parent(), sizeof(Tb710fuVirtualUvcController)) {}
OSDefineBasicStructors(Tb710fuVirtualUvcController, AppleUSBHostController)
OSDefineOperatorMethods(Tb710fuVirtualUvcController)

extern "C" void tb710fu_uvc_static_init(void) __asm__("__GLOBAL__sub_I_Tb710fuVirtualUvc.cpp");

static Tb710fuVirtualUvcController *gUvcController;

extern "C" void tb710fu_uvc_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gUvcStarted, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

    uint32_t portCount = 0;
    if (tb710fu_camera_is_present(kTbCamRear))  portCount++;
    if (tb710fu_camera_is_present(kTbCamFront)) portCount++;
    if (portCount == 0) {
        gUvcStats.stage = 99;
        printf("TB710FU UVC: skipped (no physical cameras detected)\n");
        return;
    }

    gUvcStats.stage = 1;
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBCommon");
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");

    const OSSymbol *hcSym = OSSymbol::withCString("AppleUSBHostController");
    const OSSymbol *portSym = OSSymbol::withCString("AppleUSBHostPort");
    gUvcHcParent = hcSym ? OSMetaClass::getMetaClassWithName(hcSym) : nullptr;
    gUvcPortParent = portSym ? OSMetaClass::getMetaClassWithName(portSym) : nullptr;
    if (hcSym) hcSym->release();
    if (portSym) portSym->release();
    if (!gUvcHcParent || !gUvcPortParent) {
        gUvcStats.stage = 90;
        printf("TB710FU UVC: parent metaclass missing hc=%p port=%p\n", gUvcHcParent, gUvcPortParent);
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { gUvcStats.stage = 91; return; }
    tb710fu_uvc_static_init();
    if (OSMetaClass::postModLoad(handle)) { gUvcStats.stage = 92; return; }

    IOService *platform = IOService::getPlatform();
    if (!platform) { gUvcStats.stage = 2; return; }

    IOService *nub = new IOService;
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); gUvcStats.stage = 3; return; }
    nub->setName("tb710fu-virtual-uvc");
    if (!nub->attach(platform) || !nub->start(platform)) {
        nub->detach(platform);
        nub->release();
        gUvcStats.stage = 4;
        return;
    }
    static IOPMPowerState kNubStates[2] = {
        {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {1, kIOPMDeviceUsable, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    nub->PMinit();
    platform->joinPMtree(nub);
    if (nub->registerPowerDriver(nub, kNubStates, 2) == kIOReturnSuccess) {
        nub->makeUsable();
        nub->changePowerStateTo(1);
        nub->changePowerStateToPriv(1);
    }

    auto *hc = new Tb710fuVirtualUvcController;
    if (!hc) { gUvcStats.stage = 5; return; }

    OSDictionary *props = OSDictionary::withCapacity(6);
    if (props) {
        OSData *pc = OSData::withBytes(&portCount, sizeof(portCount));
        OSNumber *loc = OSNumber::withNumber(0x05000000ULL, 32);
        if (pc)  { props->setObject("port-count", pc); pc->release(); }
        if (loc) { props->setObject("locationID", loc); loc->release(); }
    }

    if (!hc->init(props)) {
        OSSafeReleaseNULL(props);
        hc->release();
        gUvcStats.stage = 6;
        return;
    }
    OSSafeReleaseNULL(props);
    hc->numPorts = portCount;
    hc->setName("Tb710fuVirtualUvcController");

    if (!hc->attach(nub)) {
        hc->release();
        gUvcStats.stage = 7;
        return;
    }
    if (!hc->start(nub)) {
        hc->detach(nub);
        hc->release();
        gUvcStats.stage = 8;
        return;
    }
    hc->registerService();
    gUvcController = hc;
    gUvcStats.stage = 9;

    for (unsigned w = 0; w < 20 && hc->getPowerState() < 3; ++w) IOSleep(10);
    if (hc->getPowerState() < 3) {
        (void)hc->powerStateWillChangeTo(kIOPMPowerOn, 3, hc);
        gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        if (gUvcStats.hcPwrRc != kIOReturnSuccess && !nub->isOpen(hc)) {
            nub->open(hc);
            gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        }
        (void)hc->powerStateDidChangeTo(kIOPMPowerOn, 3, hc);
    } else {
        gUvcStats.hcPwrRc = kIOReturnSuccess;
    }
    IOSleep(40);
    for (uint32_t i = 0; i < kTbCamCount; ++i) {
        Tb710fuVirtualUvcPort *p = hc->ports[i];
        if (!p) continue;
        IOReturn prc = kIOReturnSuccess;
        if (p->getPowerState() < 3) {
            (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
            prc = p->setPowerState(3, p);
            (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
        }
        if (i == 0) gUvcStats.p0PwrRc = prc;
        IOReturn rrc = uvc_port_reset(p, 0, 0);
        for (int wait = 0; wait < 25 && !p->createdDev && !hc->devByCam[p->camIdx]; ++wait) {
            if (wait == 10) {
                if (p->getPowerState() < 3) {
                    (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
                    (void)p->setPowerState(3, p);
                    (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
                }
                rrc = uvc_port_reset(p, 0, 0);
            }
            IOSleep(20);
        }
        if (i == 0) gUvcStats.p0ResetRc = rrc;
        else if (i == 1) gUvcStats.p1ResetRc = rrc;

        IOService *dev = p->createdDev ? p->createdDev : hc->devByCam[p->camIdx];
        if (!dev) continue;
        hc->devByCam[p->camIdx] = dev;
        IOReturn drc = kIOReturnSuccess;
        if (dev->getPowerState() < 2) {
            (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
            drc = dev->setPowerState(2, dev);
        }
        if (i == 0) gUvcStats.d0PwrRc = drc;
        else if (i == 1) gUvcStats.d1PwrRc = drc;
        IOSleep(80);
    }
    gUvcStats.stage = 10;
    printf("TB710FU UVC: started ports=%u devs=%u pipes=%u\n",
           gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated);
}

extern "C" size_t tb710fu_uvc_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    const unsigned long hcPwr = gUvcController ? gUvcController->getPowerState() : 99ul;
    const unsigned long p0Pwr = (gUvcController && gUvcController->ports[0]) ? gUvcController->ports[0]->getPowerState() : 99ul;
    int n = snprintf(dst, cap,
        "uvc: stage=%u pwr=%lu/%lu prc=0x%x/0x%x rrc=0x%x/0x%x drc=0x%x/0x%x ports=%u devs=%u pipes=%u "
        "ctrl=%u/%u probe=%u commit=%u bulk=%u frames=%u aborts=%u open=%u close=%u\n",
        gUvcStats.stage, hcPwr, p0Pwr,
        unsigned(gUvcStats.hcPwrRc), unsigned(gUvcStats.p0PwrRc),
        unsigned(gUvcStats.p0ResetRc), unsigned(gUvcStats.p1ResetRc),
        unsigned(gUvcStats.d0PwrRc), unsigned(gUvcStats.d1PwrRc),
        gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated,
        gUvcStats.ctrlReqs, gUvcStats.ctrlDone, gUvcStats.uvcProbeReqs, gUvcStats.uvcCommitReqs,
        gUvcStats.bulkReqs, gUvcStats.bulkFramesSent, gUvcStats.bulkAborts,
        gUvcStats.streamOpens, gUvcStats.streamCloses);
    return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
}
