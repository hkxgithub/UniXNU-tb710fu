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
#include <sys/errno.h>
#include <string.h>
#include "OriginalUsbUvcABI.h"
#include "Tb710fuCamera.h"
#include "Tb710fuUvcStream.h"

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint32_t kUsbSpeedHigh = 2u;
constexpr uint32_t kUvcMaxPayload = tb710fu_uvc::kMaxPayload;
constexpr uint32_t kUvcFrameBytes = kTbCamOutYuy2Bytes; // 1280 * 720 * 2 = 1,843,200
constexpr uint32_t kUvcFrameInterval = 333333u;          // 30 fps (100 ns units)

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
    p.dwClockFrequency = tb710fu_uvc::kClockHz;
    p.bmFramingInfo = 0x03u;
    p.bPreferedVersion = 1u;
    p.bMinVersion = 1u;
    p.bMaxVersion = 1u;
    return p;
}

static uint64_t uvcNowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static uint64_t nowMicroframes() { return uvcNowNs() / 125000ULL; }

using tb710fu_uvc::QueuedReq;
using tb710fu_uvc::kMaxQueue;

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
    uint32_t framesByCam[kTbCamCount]{};
    uint32_t resumesByCam[kTbCamCount]{};
    uint32_t bulkAborts = 0;
    uint32_t streamOpens = 0;
    uint32_t streamCloses = 0;
    uint32_t streamErrors = 0;
    uint32_t closeErrors = 0;
    uint32_t grabErrors = 0;
    uint32_t shortTransfers = 0;
    uint32_t workerErrors = 0;
    IOReturn hcPwrRc = 0;
    IOReturn p0PwrRc = 0;
    IOReturn p0ResetRc = 0;
    IOReturn p1ResetRc = 0;
    IOReturn d0PwrRc = 0;
    IOReturn d1PwrRc = 0;
};

static UvcStats gUvcStats;
static uint32_t gUvcStarting;
static uint32_t gUvcExpectedMask;
static uint32_t gUvcReadyMask;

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
    void pauseCamera(uint8_t reason, bool on);

    IOReturn PORT_POWER_OFF() override {
        powered = false;
        pauseCamera(tb710fu_uvc::kPortPowerOff, true);
        return kIOReturnSuccess;
    }
    IOReturn PORT_POWER_ON() override {
        powered = true;
        pauseCamera(tb710fu_uvc::kPortPowerOff, false);
        return kIOReturnSuccess;
    }
    IOReturn PORT_SUSPEND() override {
        pauseCamera(tb710fu_uvc::kPortSuspended, true);
        return kIOReturnSuccess;
    }
    IOReturn PORT_RESUME() override {
        pauseCamera(tb710fu_uvc::kPortSuspended, false);
        return kIOReturnSuccess;
    }
    IOService *PORT_RESET_AND_CREATE_DEVICE(uint32_t options) override;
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
    tb710fu_uvc::RequestQueue queue{};
    void            *ctrlDoneQ[kMaxQueue]{};
    size_t           ctrlDoneCnt = 0;
    bool             ctrlThreadRunning = false;
    UvcProbeCommit   probeState[kTbCamCount]{};
    UvcProbeCommit   commitState[kTbCamCount]{};
    uint8_t          cfgVal[kTbCamCount]{};
    tb710fu_uvc::Devices<IOService> devices{};
    Tb710fuVirtualUvcPort *ports[kTbCamCount]{};
    uint32_t         portCamMap[kTbCamCount + 1]{};
    uint32_t         numPorts = 0;
    uint16_t         nextUsbAddr = 0;
    bool             portsCreatedFlag = false;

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
        if (!portsCreatedFlag) {
            if (this->HC_CREATE_PORTS() != kIOReturnSuccess) return false;
        }
        return true;
    }

    void free() override {
        // Workers retain the controller until all of their requests retire.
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
        if (wl && !wl->inGate() && wl->runAction(completeReqAction, this, req) == kIOReturnSuccess)
            return;
        uvc_req_complete(req);
    }

    static void ctrlCompleterEntry(void *arg, wait_result_t) {
        auto *hc = static_cast<Tb710fuVirtualUvcController *>(arg);
        hc->ctrlCompleterLoop(true);
        hc->release();
        thread_terminate(current_thread());
    }

    void deferCompletion(void *req) {
        IOLockLock(qLock);
        if (ctrlDoneCnt == kMaxQueue) {
            IOLockUnlock(qLock);
            completeReqOnWorkLoop(req);
            gUvcStats.ctrlDone++;
            return;
        }
        ctrlDoneQ[ctrlDoneCnt++] = req;
        if (ctrlThreadRunning) {
            IOLockWakeup(qLock, &ctrlDoneCnt, true);
            IOLockUnlock(qLock);
            return;
        }
        ctrlThreadRunning = true;
        IOLockUnlock(qLock);
        retain();
        thread_t thr = nullptr;
        if (kernel_thread_start(ctrlCompleterEntry, this, &thr) == KERN_SUCCESS) {
            thread_deallocate(thr);
        } else {
            ++gUvcStats.workerErrors;
            // The control operation already ran. Deliver its result even if
            // the asynchronous completer could not be created.
            ctrlCompleterLoop(false);
            release();
        }
    }

    void ctrlCompleterLoop(bool canWait) {
        for (;;) {
            IOLockLock(qLock);
            if (!ctrlDoneCnt && canWait) {
                uint64_t deadline;
                clock_interval_to_deadline(250, kMillisecondScale, &deadline);
                IOLockSleepDeadline(qLock, &ctrlDoneCnt, deadline, THREAD_UNINT);
            }
            if (!ctrlDoneCnt) {
                ctrlThreadRunning = false;
                IOLockUnlock(qLock);
                return;
            }
            void *req = ctrlDoneQ[0];
            for (size_t i = 1; i < ctrlDoneCnt; ++i) ctrlDoneQ[i - 1] = ctrlDoneQ[i];
            --ctrlDoneCnt;
            IOLockUnlock(qLock);
            completeReqOnWorkLoop(req);
            gUvcStats.ctrlDone++;
        }
    }

    IOReturn HC_CREATE_PORTS() override {
        if (portsCreatedFlag) return kIOReturnSuccess;
        // Keep the re-entry guard across the original host-controller call.
        portsCreatedFlag = true;
        IOReturn rc = super::HC_CREATE_PORTS();
        if (rc != kIOReturnSuccess) {
            portsCreatedFlag = false;
            return rc;
        }
        createMissingPorts();
        return kIOReturnSuccess;
    }

    void createMissingPorts() {
        // Rear first (Port 1, PID 0x7101), Front second (Port 2, PID 0x7100) so Front wins LIFO default camera
        uint32_t camsToExpose[kTbCamCount];
        uint32_t nCams = 0;
        if (tb710fu_camera_is_present(kTbCamRear))  camsToExpose[nCams++] = kTbCamRear;
        if (tb710fu_camera_is_present(kTbCamFront)) camsToExpose[nCams++] = kTbCamFront;
        if (nCams == 0) return;
        if (nCams > numPorts) nCams = numPorts;

        for (uint32_t i = 0; i < nCams; ++i) {
            if (ports[i]) continue;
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
    }

    // Device pointers are borrowed from IOUSBHost. A caller crossing a sleep
    // or power transition must take its own reference and recheck the token.
    void rememberDevice(uint32_t cam, IOService *dev) {
        IOLockLock(qLock);
        (void)devices.attach(cam, dev);
        IOLockUnlock(qLock);
    }

    IOService *copyDevice(uint32_t cam, uint32_t &token) {
        IOLockLock(qLock);
        IOService *dev = devices.byCam[cam];
        token = devices.generation[cam];
        if (dev) dev->retain();
        IOLockUnlock(qLock);
        return dev;
    }

    void publishDevice(uint32_t cam, IOService *dev, uint32_t token) {
        IOLockLock(qLock);
        if (devices.publish(cam, dev, token))
            __atomic_store_n(&gUvcReadyMask, devices.readyMask, __ATOMIC_RELEASE);
        IOLockUnlock(qLock);
    }

    IOService *HC_CREATE_DEVICE(uint32_t speed, uint32_t routeOrPort, uint32_t options) override {
        uint16_t addr = ++nextUsbAddr;
        if (addr == 0 || addr > 127u) addr = nextUsbAddr = 1u;
        IOService *dev = this->HC_CREATE_IOUSB_DEVICE(speed ? speed : kUsbSpeedHigh, addr, options);
        if (dev) {
            uint32_t portNum = routeOrPort;
            if (portNum > kTbCamCount) portNum = (routeOrPort >> 20) & 0xfu;
            // A USB address can be recycled and is not a port number. An
            // unknown route is associated by PORT_RESET_AND_CREATE_DEVICE.
            if (portNum >= 1u && portNum <= numPorts && ports[portNum - 1u])
                rememberDevice(portCamMap[portNum], dev);
            gUvcStats.devicesCreated++;
        }
        return dev;
    }

    IOReturn HC_DESTROY_DEVICE(IOService *dev) override {
        if (!dev) return kIOReturnBadArgument;
        void *aborted[kMaxQueue];
        size_t count = 0;
        IOLockLock(qLock);
        const uint32_t cam = devices.detach(dev);
        if (cam < kTbCamCount) {
            __atomic_store_n(&gUvcReadyMask, devices.readyMask, __ATOMIC_RELEASE);
            queue.pause(cam, tb710fu_uvc::kDeviceSuspended | tb710fu_uvc::kDeconfigured, false);
            cfgVal[cam] = 0;
            probeState[cam] = defaultProbeCommit();
            commitState[cam] = defaultProbeCommit();
            count = queue.abort(nullptr, cam, kIOReturnAborted, aborted);
            if (queue.running) IOLockWakeup(qLock, &queue, true);
        }
        IOLockUnlock(qLock);
        finishAborts(aborted, count, kIOReturnAborted);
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
        IOLockLock(qLock);
        const uint32_t cam = devices.find(dev);
        IOLockUnlock(qLock);
        return cam;
    }

    IOReturn handleControl(void *req, uint32_t camIdx, const UsbSetupPacket *s) {
        gUvcStats.ctrlReqs++;
        IOMemoryDescriptor *buf = uvc_req_get_buffer(req);
        const uint32_t requested = uvc_req_get_io_length(req);
        const uint32_t ioLen = requested < s->wLength ? requested : s->wLength;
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
            case 0x09:
                if (s->wValue > 1u) { status = kIOReturnUnsupported; break; }
                cfgVal[camIdx] = uint8_t(s->wValue);
                if (cfgVal[camIdx] != 0) {
                    pauseCamera(camIdx,
                                tb710fu_uvc::kDeconfigured |
                                tb710fu_uvc::kPortSuspended |
                                tb710fu_uvc::kDeviceSuspended,
                                false);
                } else {
                    pauseCamera(camIdx, tb710fu_uvc::kDeconfigured, true);
                }
                break;
            case 0x08: resp[0] = cfgVal[camIdx]; respLen = 1; break;
            case 0x0B:
                if (s->wValue != 0u || s->wIndex > 1u) status = kIOReturnUnsupported;
                break;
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
                    if (!buf || (ioLen != 26u && ioLen != sizeof(UvcProbeCommit)) ||
                        ioLen != s->wLength || buf->readBytes(0, &incoming, ioLen) != ioLen) {
                        status = kIOReturnUnderrun;
                        ++gUvcStats.shortTransfers;
                    } else {
                        st = defaultProbeCommit();
                        st.bmHint = incoming.bmHint;
                        if (cs == 0x02) {
                            probeState[camIdx] = st;
                            pauseCamera(camIdx,
                                        tb710fu_uvc::kPortSuspended | tb710fu_uvc::kDeviceSuspended,
                                        false);
                        }
                    }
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
                if (xfer && (!buf || buf->writeBytes(0, resp, xfer) != xfer)) {
                    status = kIOReturnUnderrun;
                    xfer = 0;
                    ++gUvcStats.shortTransfers;
                }
            } else {
                xfer = ioLen;
            }
        }
        uvc_req_set_status(req, status);
        uvc_req_set_bytes_transferred(req, xfer);
        uvc_req_set_timestamp(req, mach_absolute_time());

        deferCompletion(req);
        return kIOReturnSuccess;
    }

    IOReturn HC_IO_GATED(void *req) override {
        if (!req) return kIOReturnBadArgument;
        IOService *dev = uvc_req_get_device(req);
        uint32_t camIdx = camForDevice(dev);
        // A real request may arrive before PORT_CREATE_DEVICE returns.
        // Its provider is authoritative even if the host used an opaque route.
        if (dev && camIdx == kTbCamCount) {
            IOService *provider = dev->getProvider();
            for (uint32_t i = 0; i < kTbCamCount; ++i) {
                if (ports[i] && provider == ports[i]) {
                    camIdx = ports[i]->camIdx;
                    break;
                }
            }
        }
        if (camIdx >= kTbCamCount) return kIOReturnNoDevice;
        void *pipe = uvc_req_get_pipe(req);
        const auto *ep = pipe ? static_cast<const uint8_t *>(uvc_pipe_get_ep_desc(pipe, 0)) : nullptr;
        const uint8_t epAddr = ep ? ep[2] : 0u;
        const uint8_t epAttr = ep ? (ep[3] & 0x03u) : 0u;

        if (!ep || (epAddr & 0x0fu) == 0u || epAttr == 0u) {
            const auto *setup = static_cast<const UsbSetupPacket *>(uvc_req_get_setup(req));
            return setup ? handleControl(req, camIdx, setup) : kIOReturnBadArgument;
        }

        const bool isBulk = (epAddr == 0x81u);
        if (!isBulk && epAddr != 0x82u) return kIOReturnUnsupported;

        bool needStartThread = false;
        IOLockLock(qLock);
        constexpr uint8_t kHardPause = tb710fu_uvc::kPortPowerOff | tb710fu_uvc::kDeconfigured;
        constexpr uint8_t kSoftSuspend = tb710fu_uvc::kPortSuspended | tb710fu_uvc::kDeviceSuspended;
        if (devices.byCam[camIdx] != dev || (queue.paused[camIdx] & kHardPause) != 0) {
            IOLockUnlock(qLock);
            return kIOReturnNotReady;
        }
        if ((queue.paused[camIdx] & kSoftSuspend) != 0) {
            // IOUSBHostFamily is actively submitting I/O on a powered, configured
            // virtual device; clear stale suspend flags left by a pipe-scoped resume.
            queue.pause(camIdx, kSoftSuspend, false);
        }
        if (!queue.push({req, pipe, camIdx, isBulk}, needStartThread,
                        isBulk ? mach_absolute_time() : 0)) {
            IOLockUnlock(qLock);
            uvc_req_set_status(req, kIOReturnNoResources);
            uvc_req_set_bytes_transferred(req, 0);
            uvc_req_set_timestamp(req, mach_absolute_time());
            uvc_req_complete(req);
            return kIOReturnSuccess;
        }
        if (isBulk) {
            ++gUvcStats.bulkReqs;
            if (!needStartThread) IOLockWakeup(qLock, &queue, true);
        }
        IOLockUnlock(qLock);

        if (needStartThread) {
            retain();
            thread_t thr = nullptr;
            if (kernel_thread_start(bulkStreamerEntry, this, &thr) == KERN_SUCCESS) {
                thread_deallocate(thr);
            } else {
                failWorkerStart(kIOReturnNoResources);
                release();
            }
        }
        return kIOReturnSuccess;
    }

    void failWorkerStart(IOReturn status) {
        void *toAbort[kMaxQueue];
        IOLockLock(qLock);
        ++gUvcStats.workerErrors;
        const size_t nAbort = queue.failStart(toAbort);
        IOLockUnlock(qLock);
        finishAborts(toAbort, nAbort, status);
    }

    void abortPipeReqs(void *pipe, IOReturn status, uint32_t cam = kTbCamCount) {
        void *toAbort[kMaxQueue];
        IOLockLock(qLock);
        const size_t nAbort = queue.abort(pipe, cam, status, toAbort);
        if (queue.running) IOLockWakeup(qLock, &queue, true);
        IOLockUnlock(qLock);
        finishAborts(toAbort, nAbort, status);
    }

    void finishAborts(void **toAbort, size_t nAbort, IOReturn status) {
        for (size_t i = 0; i < nAbort; ++i) {
            gUvcStats.bulkAborts++;
            uvc_req_set_status(toAbort[i], status);
            uvc_req_set_bytes_transferred(toAbort[i], 0);
            uvc_req_set_timestamp(toAbort[i], mach_absolute_time());
            IOService *dev = uvc_req_get_device(toAbort[i]);
            IOWorkLoop *wl = dev ? dev->getWorkLoop() : nullptr;
            if (wl && !wl->inGate()) {
                deferCompletion(toAbort[i]);
                continue;
            }
            uvc_req_complete(toAbort[i]);
        }
    }

    IOReturn HC_ABORT_PIPE_GATED(void *pipe, IOReturn status, IOService *) override {
        abortPipeReqs(pipe, status ? status : kIOReturnAborted);
        return kIOReturnSuccess;
    }
    IOReturn HC_CLEAR_PIPE_STALL_GATED(void *) override { return kIOReturnSuccess; }
    void pauseCamera(uint32_t cam, uint8_t reason, bool on, void *owner = nullptr) {
        void *aborted[kMaxQueue];
        IOLockLock(qLock);
        // The pipe-suspend ABI exposes an opaque owner. Resolve a device
        // under the same lock as detach. Otherwise match a pipe by identity
        // only, without dereferencing or retaining an unknown pointer.
        if (owner) cam = devices.find(static_cast<IOService *>(owner));
        if (owner && cam == kTbCamCount) {
            for (uint32_t i = 0; i < kTbCamCount; ++i) {
                if (queue.pipeByCam[i] == owner) {
                    cam = i;
                    break;
                }
            }
        }
        void *pipe = (owner && cam == kTbCamCount) ? owner : nullptr;
        if (!pipe || !on) {
            for (uint32_t i = 0; i < kTbCamCount; ++i)
                if (cam == kTbCamCount || i == cam) queue.pause(i, reason, on);
        }
        const size_t n = on ? queue.abort(pipe, cam, kIOReturnAborted, aborted) : 0u;
        if (on && queue.running) IOLockWakeup(qLock, &queue, true);
        IOLockUnlock(qLock);
        finishAborts(aborted, n, kIOReturnAborted);
    }
    IOReturn setPipesSuspended(void *owner, bool paused) {
        pauseCamera(kTbCamCount, tb710fu_uvc::kDeviceSuspended, paused, owner);
        return kIOReturnSuccess;
    }
    IOReturn HC_SUSPEND_PIPES_GATED(void *owner) override { return setPipesSuspended(owner, true); }
    IOReturn HC_RESUME_PIPES_GATED(void *owner) override { return setPipesSuspended(owner, false); }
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

    static void bulkStreamerEntry(void *arg, wait_result_t) {
        auto *hc = static_cast<Tb710fuVirtualUvcController *>(arg);
        hc->bulkStreamerLoop();
        hc->release();
        thread_terminate(current_thread());
    }

    using Result = tb710fu_uvc::Result;

    static bool cancelled(void *context) {
        auto *hc = static_cast<Tb710fuVirtualUvcController *>(context);
        IOLockLock(hc->qLock);
        const bool stop = hc->queue.cancelled != 0;
        IOLockUnlock(hc->qLock);
        return stop;
    }

    // The controller never holds qLock while opening, waiting on or closing
    // the IFE. The capture loop can therefore check an abort while stalled.
    struct Capture {
        Tb710fuVirtualUvcController *hc;
        uint8_t *allocFrame() {
            auto *p = static_cast<uint8_t *>(IOMallocData(kUvcFrameBytes));
            if (!p) ++gUvcStats.workerErrors;
            return p;
        }
        void freeFrame(uint8_t *p) { IOFreeData(p, kUvcFrameBytes); }
        Result open(uint32_t cam, const tb710fu_camera::StreamSettings *resume) {
            if (cancelled(hc)) return Result::Aborted;
            if (tb710fu_camera::openStream(cam, resume) != 0) {
                ++gUvcStats.streamErrors;
                return Result::Open;
            }
            ++gUvcStats.streamOpens;
            if (resume) __atomic_add_fetch(&gUvcStats.resumesByCam[cam], 1u, __ATOMIC_RELAXED);
            return Result::Ready;
        }
        Result close(uint32_t cam, tb710fu_camera::StreamSettings *save) {
            const int rc = tb710fu_camera::closeStream(cam, save);
            if (rc) {
                ++gUvcStats.closeErrors;
                return rc == ETIMEDOUT ? Result::Timeout : Result::Close;
            }
            ++gUvcStats.streamCloses;
            return Result::Ready;
        }
        Result grab(uint32_t cam, uint8_t *pixels, uint32_t *seq) {
            const int rc = tb710fu_camera_stream_grab_until_cancel(cam, pixels, seq, cancelled, hc);
            if (rc == ECANCELED) return Result::Aborted;
            if (rc) {
                ++gUvcStats.grabErrors;
                return rc == ETIMEDOUT ? Result::Timeout : Result::Grab;
            }
            return Result::Ready;
        }
        uint32_t timestamp() {
            return tb710fu_uvc::clockTicks(uvcNowNs());
        }
    };

    static IOReturn streamStatus(Result result) {
        switch (result) {
        case Result::Ready:    return kIOReturnSuccess;
        case Result::NoMemory: return kIOReturnNoMemory;
        case Result::Open:     return kIOReturnNotResponding;
        case Result::Timeout:  return kIOReturnTimeout;
        case Result::Aborted:  return kIOReturnAborted;
        default:               return kIOReturnIOError;
        }
    }

    void bulkStreamerLoop() {
        Capture hw{this};
        tb710fu_uvc::Streams streams{};
        uint64_t idleTicks = 0;
        nanoseconds_to_absolutetime(500000000ull, &idleTicks);
        for (;;) {
            QueuedReq qr{};
            const uint32_t preferred = streams.openCam < kTbCamCount &&
                !streams.lanes[streams.openCam].frame.complete() ? streams.openCam : kTbCamCount;
            IOLockLock(qLock);
            bool have;
            tb710fu_uvc::Sessions live{};
            for (;;) {
                // Use the nearest per-pipe deadline even with the sibling
                // still streaming. Only the worker releases frame memory.
                const uint64_t deadline = queue.expireIdle(mach_absolute_time());
                have = queue.pop(qr, preferred);
                live = queue.snapshot();
                if (have || !deadline || streams.stale(live)) break;
                IOLockSleepDeadline(qLock, &queue, deadline, THREAD_UNINT);
            }
            IOLockUnlock(qLock);

            if (!have) {
                // Aborting one pipe must not throw away the sibling's frame.
                if (live.any() && streams.stale(live)) {
                    (void)streams.retire(hw, live);
                    continue;
                }
                (void)streams.retire(hw, {});
                IOLockLock(qLock);
                const bool retire = queue.retireIfIdle();
                IOLockUnlock(qLock);
                if (retire) break;
                continue;
            }

            IOMemoryDescriptor *buf = uvc_req_get_buffer(qr.req);
            const uint32_t length = uvc_req_get_io_length(qr.req);
            const auto retired = streams.retire(hw, live);
            uint32_t xfer = 0;
            auto &lane = streams.lanes[qr.camIdx];
            // A delayed sibling shutdown blocks a new open, not delivery
            // from a private, already converted YUY2 frame.
            IOReturn status = lane.frame.complete() ? streamStatus(retired) : kIOReturnSuccess;
            if (!buf || length <= tb710fu_uvc::kHeaderBytes) {
                status = kIOReturnBadArgument;
            } else if (status == kIOReturnSuccess) {
                status = streamStatus(streams.prepare(hw, qr.camIdx, live.id[qr.camIdx]));
            }
            if (status == kIOReturnSuccess) {
                xfer = lane.frame.write(buf, length, qr.camIdx, lane.pixels, uvcNowNs());
                if (!xfer) {
                    ++gUvcStats.shortTransfers;
                    status = kIOReturnUnderrun;
                }
            }

            IOLockLock(qLock);
            const uint64_t completed = mach_absolute_time();
            const IOReturn abortStatus = queue.finish(completed + idleTicks);
            IOLockUnlock(qLock);
            if (abortStatus) {
                ++gUvcStats.bulkAborts;
                status = abortStatus;
                xfer = 0;
            }
            if (status != kIOReturnSuccess) lane.frame.discard();
            else if (lane.frame.complete()) {
                ++gUvcStats.bulkFramesSent;
                ++gUvcStats.framesByCam[qr.camIdx];
            }

            uvc_req_set_status(qr.req, status);
            uvc_req_set_bytes_transferred(qr.req, xfer);
            uvc_req_set_timestamp(qr.req, completed);
            completeReqOnWorkLoop(qr.req);
        }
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

void Tb710fuVirtualUvcPort::pauseCamera(uint8_t reason, bool on)
{
    auto *hc = static_cast<Tb710fuVirtualUvcController *>(getProvider());
    if (hc) hc->pauseCamera(camIdx, reason, on);
}

IOService *Tb710fuVirtualUvcPort::PORT_RESET_AND_CREATE_DEVICE(uint32_t options)
{
    IOService *dev = this->PORT_CREATE_DEVICE(options);
    auto *hc = static_cast<Tb710fuVirtualUvcController *>(getProvider());
    if (dev && hc) {
        hc->rememberDevice(camIdx, dev);
        hc->pauseCamera(camIdx,
                        tb710fu_uvc::kPortPowerOff | tb710fu_uvc::kPortSuspended |
                        tb710fu_uvc::kDeviceSuspended | tb710fu_uvc::kDeconfigured,
                        false);
    }
    return dev;
}

static Tb710fuVirtualUvcController *gUvcController;
static IOService *gUvcNub;
enum class MetaState { Unregistered, Registered, Failed };
static MetaState gMetaState = MetaState::Unregistered;

extern "C" bool tb710fu_uvc_ready(void)
{
    const uint32_t expected = __atomic_load_n(&gUvcExpectedMask, __ATOMIC_ACQUIRE);
    return tb710fu_uvc::allReady(expected, __atomic_load_n(&gUvcReadyMask, __ATOMIC_ACQUIRE));
}

static bool registerUvcClasses()
{
    if (gMetaState == MetaState::Registered) return true;
    // postModLoad failure occurs after the C++ constructors ran. Do not
    // reinitialize live metaclasses. Earlier failures can be retried safely.
    if (gMetaState == MetaState::Failed) { gUvcStats.stage = 92; return false; }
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
        return false;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) { gUvcStats.stage = 91; return false; }
    gMetaState = MetaState::Failed;
    tb710fu_uvc_static_init();
    if (OSMetaClass::postModLoad(handle)) { gUvcStats.stage = 92; return false; }
    gMetaState = MetaState::Registered;
    return true;
}

static IOService *getUvcNub()
{
    if (gUvcNub) return gUvcNub;
    IOService *platform = IOService::getPlatform();
    if (!platform) { gUvcStats.stage = 2; return nullptr; }

    IOService *nub = new IOService;
    if (!nub || !nub->init()) { OSSafeReleaseNULL(nub); gUvcStats.stage = 3; return nullptr; }
    nub->setName("tb710fu-virtual-uvc");
    const bool attached = nub->attach(platform);
    if (!attached || !nub->start(platform)) {
        if (attached) nub->detach(platform);
        nub->release();
        gUvcStats.stage = 4;
        return nullptr;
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
    gUvcNub = nub;
    return nub;
}

static Tb710fuVirtualUvcController *getUvcController(uint32_t portCount)
{
    auto *current = __atomic_load_n(&gUvcController, __ATOMIC_ACQUIRE);
    if (current) {
        current->createMissingPorts();
        return current;
    }
    IOService *nub = getUvcNub();
    if (!nub) return nullptr;
    auto *hc = new Tb710fuVirtualUvcController;
    if (!hc) { gUvcStats.stage = 5; return nullptr; }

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
        return nullptr;
    }
    OSSafeReleaseNULL(props);
    hc->numPorts = portCount;
    hc->setName("Tb710fuVirtualUvcController");

    if (!hc->attach(nub)) {
        hc->release();
        gUvcStats.stage = 7;
        return nullptr;
    }
    if (!hc->start(nub)) {
        hc->detach(nub);
        hc->release();
        gUvcStats.stage = 8;
        return nullptr;
    }
    hc->registerService();
    __atomic_store_n(&gUvcController, hc, __ATOMIC_RELEASE);
    return hc;
}

static void enumerateUvcPorts()
{
    uint32_t mask = 0, portCount = 0;
    for (uint32_t cam = 0; cam < kTbCamCount; ++cam) {
        if (!tb710fu_camera_is_present(cam)) continue;
        mask |= 1u << cam;
        ++portCount;
    }
    __atomic_store_n(&gUvcExpectedMask, mask, __ATOMIC_RELEASE);
    if (!portCount) { gUvcStats.stage = 99; return; }
    if (tb710fu_uvc_ready() || !registerUvcClasses()) return;
    auto *hc = getUvcController(portCount);
    if (!hc) return;
    gUvcStats.stage = 9;

    for (unsigned w = 0; w < 20 && hc->getPowerState() < 3; ++w) IOSleep(10);
    if (hc->getPowerState() < 3) {
        (void)hc->powerStateWillChangeTo(kIOPMPowerOn, 3, hc);
        gUvcStats.hcPwrRc = hc->setPowerState(3, hc);
        if (gUvcStats.hcPwrRc != kIOReturnSuccess && !gUvcNub->isOpen(hc)) {
            gUvcNub->open(hc);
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
        const uint32_t cam = p->camIdx;
        if (__atomic_load_n(&gUvcReadyMask, __ATOMIC_ACQUIRE) & (1u << cam)) continue;
        IOReturn prc = kIOReturnSuccess;
        if (p->getPowerState() < 3) {
            (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
            prc = p->setPowerState(3, p);
            (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
        }
        if (i == 0) gUvcStats.p0PwrRc = prc;
        uint32_t token = 0;
        IOService *dev = hc->copyDevice(cam, token);
        IOReturn rrc = kIOReturnSuccess;
        // Never reset a port with a live device. In particular a failed
        // device-power transition retries on the same retained object.
        if (!dev) {
            rrc = uvc_port_reset(p, 0, 0);
            for (int wait = 0; wait <= 25; ++wait) {
                dev = hc->copyDevice(cam, token);
                if (dev) break;
                if (wait == 10) {
                    if (p->getPowerState() < 3) {
                        (void)p->powerStateWillChangeTo(kIOPMPowerOn, 3, p);
                        prc = p->setPowerState(3, p);
                        (void)p->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
                    }
                    rrc = uvc_port_reset(p, 0, 0);
                }
                if (wait < 25) IOSleep(20);
            }
            if (i == 0) gUvcStats.p0ResetRc = rrc;
            else if (i == 1) gUvcStats.p1ResetRc = rrc;
        }
        if (!dev) continue;
        IOReturn drc = kIOReturnSuccess;
        if (dev->getPowerState() < 2) {
            (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3, p);
            drc = dev->setPowerState(2, dev);
        }
        if (i == 0) gUvcStats.d0PwrRc = drc;
        else if (i == 1) gUvcStats.d1PwrRc = drc;
        IOSleep(80);
        if ((gUvcStats.hcPwrRc == kIOReturnSuccess || hc->getPowerState() >= 3) &&
            (prc == kIOReturnSuccess || p->getPowerState() >= 3) &&
            (drc == kIOReturnSuccess || dev->getPowerState() >= 2))
            hc->publishDevice(cam, dev, token);
        dev->release();
    }
    const uint32_t ready = __atomic_load_n(&gUvcReadyMask, __ATOMIC_ACQUIRE);
    gUvcStats.stage = tb710fu_uvc::allReady(mask, ready) ? 10u : (ready ? 11u : 12u);
    printf("TB710FU UVC: ready=0x%x/0x%x ports=%u devs=%u pipes=%u\n", ready, mask,
           gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated);
}

extern "C" void tb710fu_uvc_start(void)
{
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gUvcStarting, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    enumerateUvcPorts();
    __atomic_store_n(&gUvcStarting, 0u, __ATOMIC_RELEASE);
}

extern "C" size_t tb710fu_uvc_report(char *dst, size_t cap)
{
    if (!dst || !cap) return 0;
    auto *hc = __atomic_load_n(&gUvcController, __ATOMIC_ACQUIRE);
    const unsigned long hcPwr = hc ? hc->getPowerState() : 99ul;
    const unsigned long p0Pwr = (hc && hc->ports[0]) ? hc->ports[0]->getPowerState() : 99ul;
    const uint32_t ready = __atomic_load_n(&gUvcReadyMask, __ATOMIC_ACQUIRE);
    const uint32_t expected = __atomic_load_n(&gUvcExpectedMask, __ATOMIC_ACQUIRE);
    const uint32_t stage = (gUvcStats.stage == 10u && !tb710fu_uvc::allReady(expected, ready))
                             ? (ready ? 11u : 12u) : gUvcStats.stage;
    uint8_t rearPaused = 0, frontPaused = 0;
    if (hc && hc->qLock) {
        IOLockLock(hc->qLock);
        rearPaused = hc->queue.paused[kTbCamRear];
        frontPaused = hc->queue.paused[kTbCamFront];
        IOLockUnlock(hc->qLock);
    }
    int n = snprintf(dst, cap,
        "uvc: stage=%u pwr=%lu/%lu prc=0x%x/0x%x rrc=0x%x/0x%x drc=0x%x/0x%x ports=%u devs=%u pipes=%u "
        "ctrl=%u/%u probe=%u commit=%u bulk=%u frames=%u aborts=%u open=%u close=%u "
        "err=(open=%u grab=%u short=%u worker=%u close=%u) ready=0x%x/0x%x paused=0x%x/0x%x rear_frames=%u front_frames=%u "
        "rear_resumes=%u front_resumes=%u\n",
        stage, hcPwr, p0Pwr,
        unsigned(gUvcStats.hcPwrRc), unsigned(gUvcStats.p0PwrRc),
        unsigned(gUvcStats.p0ResetRc), unsigned(gUvcStats.p1ResetRc),
        unsigned(gUvcStats.d0PwrRc), unsigned(gUvcStats.d1PwrRc),
        gUvcStats.portsCreated, gUvcStats.devicesCreated, gUvcStats.pipesCreated,
        gUvcStats.ctrlReqs, gUvcStats.ctrlDone, gUvcStats.uvcProbeReqs, gUvcStats.uvcCommitReqs,
        gUvcStats.bulkReqs, gUvcStats.bulkFramesSent, gUvcStats.bulkAborts,
        gUvcStats.streamOpens, gUvcStats.streamCloses,
        gUvcStats.streamErrors, gUvcStats.grabErrors, gUvcStats.shortTransfers, gUvcStats.workerErrors,
        gUvcStats.closeErrors, ready, expected, unsigned(rearPaused), unsigned(frontPaused),
        gUvcStats.framesByCam[kTbCamRear], gUvcStats.framesByCam[kTbCamFront],
        __atomic_load_n(&gUvcStats.resumesByCam[kTbCamRear], __ATOMIC_RELAXED),
        __atomic_load_n(&gUvcStats.resumesByCam[kTbCamFront], __ATOMIC_RELAXED));
    return n > 0 ? (size_t(n) < cap ? size_t(n) : cap - 1) : 0;
}
