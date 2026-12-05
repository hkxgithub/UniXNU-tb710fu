// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS Wi-Fi interface (IO80211Controller override + IOEthernetInterface adoption +
// Apple80211 UserClient/IOCTL bridge) for TB710FU WCN7850, zero IONetworkingFamily link symbols.
// Architecture provenance: UniXNU-sheng ShengEthernet.cpp + WifiNet.cpp (BSD-2-Clause-Patent);
// arm64e PAC/vtable adoption against 26C5035r net-ether-26C5035r.json via Tb710fuWifiSlots.h.

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <pexpert/pexpert.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>

#include "Tb710fuWifiSlots.h"
#include "nw_abi.h"

extern kmod_info_t g_kernel_kmod_info;
extern "C" volatile int32_t native_tb710fu_wifi_stats[16];
extern "C" void tb710fu_wifi_net_static_init(void) __asm__("__GLOBAL__sub_I_Tb710fuWifiNet.cpp");
extern "C" errno_t ifnet_set_link_quality(ifnet_t interface, int quality);
extern "C" void dlil_post_sifflags_msg(ifnet_t interface);

#define TB_SIOCSA80211 0x802869c8UL
#define TB_SIOCGA80211 0xc02869c9UL

static int (*volatile gWifiOutput)(mbuf_t);
static int (*volatile gWifiRequest)(unsigned long, void *);
static int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t);

/* Apple80211 IOUserClient (methods 0/1/5/7, matching UniXNU-sheng ShengEthernet.cpp:87-170). */
class Tb710fuWifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Tb710fuWifiUserClient)
    enum { kInputSize = 0x3c30, kRequestAt = 0x3c08, kDataAt = 8, kDataMax = 0x3c00 };
    bool administrator = false;
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
        administrator = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        return true;
    }
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value) {
        if (!args->structureOutput || args->structureOutputSize < 1) return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }
    IOReturn request(IOExternalMethodArguments *args) {
        int (*handler)(unsigned long, void *, void *, uint32_t) = gWifiKernelRequest;
        if (!handler) return ENXIO;
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(kInputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            if (in->getLength() == kInputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, kInputSize) == kInputSize;
                in->complete();
            }
        } else if (args->structureInput && args->structureInputSize == kInputSize) {
            memcpy(input, args->structureInput, kInputSize);
            have = true;
        }
        if (have) {
            uint32_t code, sent, length;
            memcpy(&code, input, 4);
            memcpy(&sent, input + 4, 4);
            memcpy(&length, input + kRequestAt + 24, 4);
            const bool set = code == TB_SIOCSA80211;
            const uint32_t room = args->structureOutputDescriptor
                                      ? args->structureOutputDescriptorSize
                                      : args->structureOutputSize;
            if (!length) {
                if (set) length = sent;
                else if (room > 4) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);
                memcpy(input + kRequestAt + 24, &length, 4);
            }
            if ((set || code == TB_SIOCGA80211) && length <= kDataMax && sent <= kDataMax) {
                if (set && !administrator) {
                    result = kIOReturnNotPrivileged;
                } else {
                    if (sent < length) memset(input + kDataAt + sent, 0, length - sent);
                    result = static_cast<IOReturn>(handler(code, input + kRequestAt, input + kDataAt, length));
                    if (!result && !set) {
                        uint32_t value;
                        memcpy(&value, input + kRequestAt + 20, 4);
                        memcpy(&length, input + kRequestAt + 24, 4);
                        if (length > kDataMax) length = kDataMax;
                        const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                        const uint32_t bytes = length ? length : 4;
                        if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                            const uint32_t n = bytes < args->structureOutputDescriptorSize
                                                   ? bytes
                                                   : args->structureOutputDescriptorSize;
                            if (out->prepare() != kIOReturnSuccess) {
                                result = kIOReturnVMError;
                            } else {
                                if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                                else args->structureOutputDescriptorSize = n;
                                out->complete();
                            }
                        } else if (args->structureOutput) {
                            const uint32_t n = bytes < args->structureOutputSize
                                                   ? bytes
                                                   : args->structureOutputSize;
                            memcpy(args->structureOutput, from, n);
                            args->structureOutputSize = n;
                        }
                    }
                }
            }
        }
        IOFreeData(input, kInputSize);
        return result;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case 0: return request(args);
        case 1: return answerByte(args, 1);
        case 5: case 7: return answerByte(args, 0);
        default: return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(Tb710fuWifiUserClient, IOUserClient)

namespace {

constexpr uint16_t kMetaClassBaseDiversity = 0xcda1;

/* IOEthernetController slots (26C5035r net-ether-26C5035r.json). */
constexpr unsigned kSlotGetMetaClass      = 7;
constexpr unsigned kSlotStart             = 190;
constexpr unsigned kSlotStop              = 191;
constexpr unsigned kSlotOutputPacket      = 273;
constexpr unsigned kSlotGetFeatures       = 274;
constexpr unsigned kSlotFreePacket        = 303;
constexpr unsigned kSlotSetLinkStatus     = 310;
constexpr unsigned kSlotEnable            = 316;
constexpr unsigned kSlotDisable           = 317;
constexpr unsigned kSlotAttachInterface   = 318;
constexpr unsigned kSlotDetachInterface   = 319;
constexpr unsigned kSlotCreateInterface   = 320;
constexpr unsigned kSlotGetHwAddress      = 362;
constexpr unsigned kSlotSetMulticastMode  = 364;
constexpr unsigned kSlotSetMulticastList  = 365;
constexpr unsigned kSlotSetPromiscMode    = 366;

/* IOEthernetInterface slots (26C5035r net-ether-26C5035r.json). */
constexpr unsigned kIfaceSlotGetMetaClass  = 7;
constexpr unsigned kIfaceSlotNewUserClient = 245;
constexpr unsigned kIfaceSlotInit          = 273;
constexpr unsigned kIfaceSlotGetNamePrefix = 282;
constexpr unsigned kIfaceSlotGetUnitNumber = 289;
constexpr unsigned kIfaceSlotPerformCmd    = 306;
constexpr unsigned kIfaceSlotGetIfnet      = 307;
constexpr unsigned kIfaceSlotAttachDLL     = 314;

constexpr uint32_t kIONetworkFeatureNoBSDWait = 0x00000001u;
constexpr uint32_t kIONetworkLinkValid        = 0x00000001u;
constexpr uint32_t kIONetworkLinkActive       = 0x00000002u;
constexpr uint32_t kIOReturnOutputSuccess     = 0x00000000u;
constexpr uint32_t kIOReturnOutputDropped     = 0x00000002u;
constexpr uint32_t kIOMediumIEEE80211Auto     = 0x00000080u; /* IFM_IEEE80211 | IFM_AUTO */

struct Tb710fuWifiNetObj {
    uint8_t familyStorage[TB710FU_WIFI_INSTANCE_SIZE];
    IOService *iface;
    const void *medium;
    uint8_t mac[6];
    uint8_t enabled;
    uint8_t pad;
};
static_assert(offsetof(Tb710fuWifiNetObj, iface) == TB710FU_WIFI_INSTANCE_SIZE,
              "Family storage must match 26C5035r IOEthernetController instance size");

struct Tb710fuWifiIfaceObj {
    uint8_t familyStorage[TB710FU_WIFI_IFACE_INSTANCE_SIZE];
};
static_assert(sizeof(Tb710fuWifiIfaceObj) == TB710FU_WIFI_IFACE_INSTANCE_SIZE,
              "Interface storage must match 26C5035r IOEthernetInterface instance size");

class AdoptedMetaClass final : public OSMetaClass {
public:
    static void *operator new(size_t, void *p) noexcept { return p; }
    AdoptedMetaClass(const char *name, const OSMetaClass *superClass, unsigned int size)
        : OSMetaClass(name, superClass, size) {}
    OSObject *alloc() const override { return nullptr; }
};

alignas(AdoptedMetaClass) unsigned char gWifiNetMetaStorage[sizeof(AdoptedMetaClass)];
alignas(AdoptedMetaClass) unsigned char gWifiIfaceMetaStorage[sizeof(AdoptedMetaClass)];
const OSMetaClass *gWifiNetMeta;
const OSMetaClass *gWifiIfaceMeta;
uintptr_t gFamilySlide;
const volatile uint64_t *gLiveFamilyVtable;
const volatile uint64_t *gLiveIfaceVtable;
uint64_t gAdoptedVtable[TB710FU_WIFI_SLOT_COUNT];
uint64_t gAdoptedIfaceVtable[TB710FU_WIFI_IFACE_SLOT_COUNT];
Tb710fuWifiNetObj *volatile gActiveController;
uint8_t gRadioMac[6];
bool gHasRadioMac;
volatile bool gWifiLinkUp;
volatile uint64_t gWifiLinkBaud;

bool canonicalKernelVa(uintptr_t addr)
{
    return (addr >> 48) == 0xffffull && (addr & 1u) == 0;
}

template <typename Fn>
Fn familySlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveFamilyVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = tb710fu_wifi_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn ifaceSlot(unsigned slot)
{
    const volatile uint64_t *entryPtr = &gLiveIfaceVtable[slot];
    uintptr_t signedEntry = (uintptr_t)entryPtr[0];
    uint16_t div = tb710fu_wifi_iface_slot_diversity[slot];
    void *resigned = ptrauth_auth_and_resign(
        (void *)signedEntry,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)(uintptr_t)entryPtr, div),
        ptrauth_key_function_pointer,
        0);
    return reinterpret_cast<Fn>(resigned);
}

template <typename Fn>
Fn familyFunc(uintptr_t unslidVa)
{
    return reinterpret_cast<Fn>(
        ptrauth_sign_unauthenticated((void *)(unslidVa + gFamilySlide), ptrauth_key_function_pointer, 0));
}

void installOverride(unsigned slot, void *fn)
{
    uint16_t div = tb710fu_wifi_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedVtable[slot], div));
    gAdoptedVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

void installIfaceOverride(unsigned slot, void *fn)
{
    uint16_t div = tb710fu_wifi_iface_slot_diversity[slot];
    void *raw = ptrauth_strip(fn, ptrauth_key_function_pointer);
    void *signedPtr = ptrauth_sign_unauthenticated(
        raw,
        ptrauth_key_function_pointer,
        ptrauth_blend_discriminator((void *)&gAdoptedIfaceVtable[slot], div));
    gAdoptedIfaceVtable[slot] = (uint64_t)(uintptr_t)signedPtr;
}

void deriveBoardMac(uint8_t out[6])
{
    uint64_t seed = 0x5442373130465700ull;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            uint64_t chip = 0;
            memcpy(&chip, id->getBytesNoCopy(), sizeof(chip));
            if (chip != 0) seed = chip ^ 0x5749464930313130ull;
        }
        chosen->release();
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8; ++i) h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ull;
    for (unsigned i = 0; i < 6; ++i) out[i] = (uint8_t)(h >> (8 * i));
    out[0] = (uint8_t)((out[0] & 0xfeu) | 0x02u);
}

/* ---- IOEthernetInterface (Wi-Fi) overrides ---- */

const OSMetaClass *iface_getMetaClass(const void *)
{
    return gWifiIfaceMeta;
}

SInt32 iface_performCommand(void *self, void *controller, unsigned long cmd, void *arg0, void *arg1)
{
    if (cmd == TB_SIOCSA80211 || cmd == TB_SIOCGA80211) {
        int (*request)(unsigned long, void *) = gWifiRequest;
        return request && arg1 ? request(cmd, arg1) : ENXIO;
    }
    typedef SInt32 (*PerformFn)(void *, void *, unsigned long, void *, void *);
    return ifaceSlot<PerformFn>(kIfaceSlotPerformCmd)(self, controller, cmd, arg0, arg1);
}

IOReturn iface_newUserClient(void *self, task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
    if (type != 0) {
        typedef IOReturn (*NewUcFn)(void *, task_t, void *, UInt32, IOUserClient **);
        return ifaceSlot<NewUcFn>(kIfaceSlotNewUserClient)(self, owningTask, securityID, type, handler);
    }
    if (!gWifiKernelRequest) return kIOReturnNotReady;
    IOService *svc = reinterpret_cast<IOService *>(self);
    Tb710fuWifiUserClient *client = OSTypeAlloc(Tb710fuWifiUserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoMemory;
    }
    if (!client->attach(svc)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(svc)) {
        client->detach(svc);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn iface_attachToDataLinkLayer(void *self, IOOptionBits options, void *parameter)
{
    typedef bool (*SetSubTypeFn)(void *, uint32_t);
    familyFunc<SetSubTypeFn>(TB710FU_WIFI_SET_SUBTYPE_VA)(self, IFNET_SUBFAMILY_WIFI);
    typedef IOReturn (*AttachDllFn)(void *, IOOptionBits, void *);
    const IOReturn result = ifaceSlot<AttachDllFn>(kIfaceSlotAttachDLL)(self, options, parameter);
    if (result == kIOReturnSuccess) {
        typedef const char *(*PrefixFn)(const void *);
        typedef uint16_t (*UnitFn)(const void *);
        const char *prefix = ifaceSlot<PrefixFn>(kIfaceSlotGetNamePrefix)(self);
        const uint16_t unit = ifaceSlot<UnitFn>(kIfaceSlotGetUnitNumber)(self);
        char name[16];
        snprintf(name, sizeof(name), "%s%u", prefix ? prefix : "en", (unsigned)unit);
        reinterpret_cast<IOService *>(self)->setProperty("IOInterfaceName", name);
        /* 26C5035r airportd applies the saved radio preference when the BSD
         * interface is administratively up. A down attach requests radio-off.
         * Publish the initial flag transition through XNU's SIOCSIFFLAGS event. */
        typedef ifnet_t (*GetIfnetFn)(const void *);
        ifnet_t ifp = ifaceSlot<GetIfnetFn>(kIfaceSlotGetIfnet)(self);
        if (ifp && (ifnet_flags(ifp) & IFF_UP) == 0 &&
            ifnet_set_flags(ifp, IFF_UP, IFF_UP) == 0) {
            dlil_post_sifflags_msg(ifp);
        }
        printf("TB710FU WifiNet: attachToDataLinkLayer %s (IFNET_SUBFAMILY_WIFI, flags 0x%x)\n",
               name, ifp ? (unsigned)ifnet_flags(ifp) : 0u);
    }
    return result;
}

void *wifi_createInterface(void *self)
{
    Tb710fuWifiIfaceObj *iface = (Tb710fuWifiIfaceObj *)OSObject::operator new(sizeof(Tb710fuWifiIfaceObj));
    if (!iface) return nullptr;
    memset(iface, 0, sizeof(Tb710fuWifiIfaceObj));
    typedef void (*IfaceC2Fn)(void *, const OSMetaClass *);
    familyFunc<IfaceC2Fn>(TB710FU_WIFI_IFACE_C2_VA)(iface, gWifiIfaceMeta);
    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedIfaceVtable, ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)iface, kMetaClassBaseDiversity));
    memcpy(iface, &signedVptr, sizeof(signedVptr));
    typedef bool (*IfaceInitFn)(void *, void *);
    if (!ifaceSlot<IfaceInitFn>(kIfaceSlotInit)(iface, self)) {
        reinterpret_cast<OSObject *>(iface)->release();
        return nullptr;
    }
    return iface;
}

/* ---- IOEthernetController overrides ---- */

const OSMetaClass *wifi_getMetaClass(const void *) { return gWifiNetMeta; }
uint32_t wifi_getFeatures(const void *) { return kIONetworkFeatureNoBSDWait; }

IOReturn wifi_getHardwareAddress(void *self, void *out)
{
    if (!self || !out) return kIOReturnBadArgument;
    Tb710fuWifiNetObj *obj = reinterpret_cast<Tb710fuWifiNetObj *>(self);
    memcpy(out, obj->mac, sizeof(obj->mac));
    return kIOReturnSuccess;
}

void applyLink(Tb710fuWifiNetObj *obj, bool up)
{
    if (!obj || !gLiveFamilyVtable) return;
    typedef bool (*SetLinkFn)(void *, uint32_t, const void *, uint64_t, void *);
    SetLinkFn setLink = familySlot<SetLinkFn>(kSlotSetLinkStatus);
    if (up) {
        setLink(obj, kIONetworkLinkValid | kIONetworkLinkActive, obj->medium, 1000000000ULL, nullptr);
    } else {
        setLink(obj, kIONetworkLinkValid, nullptr, 0ULL, nullptr);
    }
    if (obj->iface && gLiveIfaceVtable) {
        typedef ifnet_t (*GetIfnetFn)(const void *);
        ifnet_t ifp = ifaceSlot<GetIfnetFn>(kIfaceSlotGetIfnet)(obj->iface);
        if (ifp) (void)ifnet_set_link_quality(ifp, up ? 100 : -2);
    }
}

IOReturn wifi_enable(void *self, void *)
{
    Tb710fuWifiNetObj *obj = reinterpret_cast<Tb710fuWifiNetObj *>(self);
    obj->enabled = 1;
    applyLink(obj, gWifiLinkUp);
    return kIOReturnSuccess;
}

IOReturn wifi_disable(void *self, void *)
{
    Tb710fuWifiNetObj *obj = reinterpret_cast<Tb710fuWifiNetObj *>(self);
    obj->enabled = 0;
    applyLink(obj, false);
    return kIOReturnSuccess;
}

uint32_t wifi_outputPacket(void *self, void *mbuf, void *)
{
    if (mbuf) {
        if (int (*output)(mbuf_t) = gWifiOutput) {
            output(reinterpret_cast<mbuf_t>(mbuf));
            return kIOReturnOutputSuccess;
        }
        typedef void (*FreePktFn)(void *, void *, uint32_t);
        familySlot<FreePktFn>(kSlotFreePacket)(self, mbuf, 0);
        return kIOReturnOutputDropped;
    }
    return kIOReturnOutputSuccess;
}

IOReturn wifi_setMulticastMode(void *, bool) { return kIOReturnSuccess; }
IOReturn wifi_setMulticastList(void *, void *, uint32_t) { return kIOReturnSuccess; }
IOReturn wifi_setPromiscuousMode(void *, bool) { return kIOReturnSuccess; }

bool wifi_start(void *self, IOService *provider)
{
    Tb710fuWifiNetObj *obj = reinterpret_cast<Tb710fuWifiNetObj *>(self);
    IOService *svc = reinterpret_cast<IOService *>(self);
    if (gHasRadioMac) memcpy(obj->mac, gRadioMac, sizeof(obj->mac));
    else deriveBoardMac(obj->mac);
    printf("TB710FU WifiNet: start MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
           obj->mac[0], obj->mac[1], obj->mac[2], obj->mac[3], obj->mac[4], obj->mac[5]);

    typedef bool (*BaseStartFn)(void *, IOService *);
    if (!familySlot<BaseStartFn>(kSlotStart)(self, provider)) {
        printf("TB710FU WifiNet: base IONetworkController::start failed\n");
        return false;
    }

    /* Publish IEEE 802.11 medium so SIOCGIFMEDIA reports 802.11. */
    OSDictionary *media = OSDictionary::withCapacity(1);
    typedef OSObject *(*MedCreateFn)(uint32_t, uint64_t, uint32_t, uint32_t, const char *);
    typedef bool (*MedAddFn)(OSDictionary *, const OSObject *);
    typedef bool (*PubMedFn)(void *, const OSDictionary *);
    OSObject *auto1g = familyFunc<MedCreateFn>(TB710FU_WIFI_MED_CREATE_VA)(
        kIOMediumIEEE80211Auto, 1000000000ULL, 0, 0, nullptr);
    if (media && auto1g && familyFunc<MedAddFn>(TB710FU_WIFI_MED_ADD_VA)(media, auto1g) &&
        familyFunc<PubMedFn>(TB710FU_WIFI_PUB_MED_VA)(self, media)) {
        auto1g->retain();
        obj->medium = auto1g;
    }
    OSSafeReleaseNULL(auto1g);
    OSSafeReleaseNULL(media);

    svc->setProperty("IOBuiltin", true);
    svc->setProperty("IOClassNameOverride", "IO80211Controller");

    typedef bool (*AttachIfFn)(void *, IOService **, bool);
    IOService *iface = nullptr;
    if (!familySlot<AttachIfFn>(kSlotAttachInterface)(self, &iface, false) || !iface) {
        printf("TB710FU WifiNet: attachInterface failed\n");
        return false;
    }
    obj->iface = iface;
    iface->setProperty("IO80211InterfaceRole", "Infrastructure");
    iface->setProperty("NativeSandboxGrantProcess", "airportd,sharingd,wifivelocityd");
    iface->registerService();
    printf("TB710FU WifiNet: IO80211Controller + WiFi interface registered (%p)\n", (void *)iface);
    return true;
}

void wifi_stop(void *self, IOService *provider)
{
    Tb710fuWifiNetObj *obj = reinterpret_cast<Tb710fuWifiNetObj *>(self);
    if (obj->iface) {
        typedef void (*DetachIfFn)(void *, IOService *, bool);
        familySlot<DetachIfFn>(kSlotDetachInterface)(self, obj->iface, true);
        obj->iface->release();
        obj->iface = nullptr;
    }
    typedef void (*BaseStopFn)(void *, IOService *);
    familySlot<BaseStopFn>(kSlotStop)(self, provider);
}

const OSMetaClass *findMetaClass(const char *name)
{
    const OSSymbol *sym = OSSymbol::withCString(name);
    if (!sym) return nullptr;
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(sym);
    sym->release();
    return meta;
}

void wifiNetWorker(void *, wait_result_t)
{
    const OSMetaClass *ioEthMeta = findMetaClass("IOEthernetController");
    if (!ioEthMeta) {
        OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
        printf("TB710FU WifiNet: IONetworkingFamily load=%x\n", loaded);
        ioEthMeta = findMetaClass("IOEthernetController");
    }
    const OSMetaClass *ioIfaceMeta = findMetaClass("IOEthernetInterface");
    if (!ioEthMeta || !ioIfaceMeta) {
        printf("TB710FU WifiNet: IOEthernetController/Interface metaclass missing\n");
        thread_terminate(current_thread());
        return;
    }
    if (ioEthMeta->getClassSize() != TB710FU_WIFI_INSTANCE_SIZE ||
        ioIfaceMeta->getClassSize() != TB710FU_WIFI_IFACE_INSTANCE_SIZE) {
        printf("TB710FU WifiNet: size mismatch ctrl=0x%x iface=0x%x\n",
               ioEthMeta->getClassSize(), ioIfaceMeta->getClassSize());
        thread_terminate(current_thread());
        return;
    }
    const uintptr_t slide = (uintptr_t)ioEthMeta - TB710FU_WIFI_METACLASS_VA;
    if ((slide & 0x3fffull) != 0 ||
        (uintptr_t)ioIfaceMeta - TB710FU_WIFI_IFACE_METACLASS_VA != slide) {
        printf("TB710FU WifiNet: slide mismatch %llx\n", (unsigned long long)slide);
        thread_terminate(current_thread());
        return;
    }
    gFamilySlide = slide;

    const volatile uint64_t *liveVtable = (const volatile uint64_t *)(TB710FU_WIFI_VTABLE_VA + slide);
    const volatile uint64_t *liveIfaceVtable = (const volatile uint64_t *)(TB710FU_WIFI_IFACE_VTABLE_VA + slide);
    gLiveFamilyVtable = liveVtable;
    gLiveIfaceVtable = liveIfaceVtable;

    void *modHandle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    tb710fu_wifi_net_static_init();
    gWifiNetMeta = new (gWifiNetMetaStorage) AdoptedMetaClass(
        "Tb710fuWifiNet", ioEthMeta, (unsigned int)sizeof(Tb710fuWifiNetObj));
    gWifiIfaceMeta = new (gWifiIfaceMetaStorage) AdoptedMetaClass(
        "Tb710fuWifiInterface", ioIfaceMeta, (unsigned int)sizeof(Tb710fuWifiIfaceObj));
    OSReturn postStatus = OSMetaClass::postModLoad(modHandle);
    printf("TB710FU WifiNet: metaclasses ready postModLoad=%x slide=%llx\n",
           postStatus, (unsigned long long)slide);

    for (unsigned s = 0; s < TB710FU_WIFI_SLOT_COUNT; ++s) {
        uint16_t div = tb710fu_wifi_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveVtable[s], ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedVtable[s], div));
        gAdoptedVtable[s] = (uint64_t)(uintptr_t)resigned;
    }
    installOverride(kSlotGetMetaClass,     (void *)&wifi_getMetaClass);
    installOverride(kSlotStart,            (void *)&wifi_start);
    installOverride(kSlotStop,             (void *)&wifi_stop);
    installOverride(kSlotOutputPacket,     (void *)&wifi_outputPacket);
    installOverride(kSlotGetFeatures,      (void *)&wifi_getFeatures);
    installOverride(kSlotEnable,           (void *)&wifi_enable);
    installOverride(kSlotDisable,          (void *)&wifi_disable);
    installOverride(kSlotCreateInterface,  (void *)&wifi_createInterface);
    installOverride(kSlotGetHwAddress,     (void *)&wifi_getHardwareAddress);
    installOverride(kSlotSetMulticastMode, (void *)&wifi_setMulticastMode);
    installOverride(kSlotSetMulticastList, (void *)&wifi_setMulticastList);
    installOverride(kSlotSetPromiscMode,   (void *)&wifi_setPromiscuousMode);

    for (unsigned s = 0; s < TB710FU_WIFI_IFACE_SLOT_COUNT; ++s) {
        uint16_t div = tb710fu_wifi_iface_slot_diversity[s];
        void *resigned = ptrauth_auth_and_resign(
            (void *)(uintptr_t)liveIfaceVtable[s], ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)(uintptr_t)&liveIfaceVtable[s], div),
            ptrauth_key_function_pointer,
            ptrauth_blend_discriminator((void *)&gAdoptedIfaceVtable[s], div));
        gAdoptedIfaceVtable[s] = (uint64_t)(uintptr_t)resigned;
    }
    installIfaceOverride(kIfaceSlotGetMetaClass,  (void *)&iface_getMetaClass);
    installIfaceOverride(kIfaceSlotNewUserClient, (void *)&iface_newUserClient);
    installIfaceOverride(kIfaceSlotPerformCmd,    (void *)&iface_performCommand);
    installIfaceOverride(kIfaceSlotAttachDLL,     (void *)&iface_attachToDataLinkLayer);

    Tb710fuWifiNetObj *obj = (Tb710fuWifiNetObj *)OSObject::operator new(sizeof(Tb710fuWifiNetObj));
    if (!obj) { thread_terminate(current_thread()); return; }
    memset(obj, 0, sizeof(Tb710fuWifiNetObj));
    typedef void (*C2Fn)(void *, const OSMetaClass *);
    familyFunc<C2Fn>(TB710FU_WIFI_C2_VA)(obj, gWifiNetMeta);
    void *signedVptr = ptrauth_sign_unauthenticated(
        (void *)gAdoptedVtable, ptrauth_key_cxx_vtable_pointer,
        ptrauth_blend_discriminator((void *)obj, kMetaClassBaseDiversity));
    memcpy(obj, &signedVptr, sizeof(signedVptr));

    IOService *resources = IOService::getResourceService();
    for (unsigned tries = 0; !resources && tries < 50; ++tries) {
        IOSleep(100);
        resources = IOService::getResourceService();
    }
    if (!resources) { thread_terminate(current_thread()); return; }
    IOService *svc = reinterpret_cast<IOService *>(obj);
    if (!svc->init() || !svc->attach(resources) || !svc->start(resources)) {
        printf("TB710FU WifiNet: attach/start failed\n");
        thread_terminate(current_thread());
        return;
    }
    svc->registerService();
    gActiveController = obj;
    native_tb710fu_wifi_stats[15] = 1;
    printf("TB710FU WifiNet: controller ready (%p)\n", (void *)obj);
    thread_terminate(current_thread());
}

} /* namespace */

extern "C" void tb710fu_wifi_net_start(void)
{
    if (gActiveController) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(wifiNetWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
        printf("TB710FU WifiNet: worker started\n");
    }
}

extern "C" void tb710fu_wifi_net_start_mac(const uint8_t mac[6])
{
    if (mac) {
        memcpy(gRadioMac, mac, 6);
        gHasRadioMac = true;
    }
    tb710fu_wifi_net_start();
}

extern "C" void tb710fu_wifi_net_set_link(int up, uint64_t baud)
{
    gWifiLinkUp = (up != 0);
    gWifiLinkBaud = baud ? baud : (up ? 300000000ULL : 0ULL);
    Tb710fuWifiNetObj *obj = gActiveController;
    if (obj && obj->enabled) applyLink(obj, gWifiLinkUp);
}

extern "C" void tb710fu_wifi_net_rx(const uint8_t *eth, size_t len)
{
    (void)eth;
    (void)len;
}

/* Bridge hooks consumed by Tb710fuWifiApple80211.cpp (WifiNet.cpp, SHENG_WIFI_ETHERNET=1). */
extern "C" bool sheng_ethernet_wifi_attach(int (*output)(mbuf_t), int (*request)(unsigned long, void *),
                                           int (*kernelRequest)(unsigned long, void *, void *, uint32_t))
{
    Tb710fuWifiNetObj *obj = gActiveController;
    if (!obj || !output) return false;
    gWifiLinkUp = false;
    gWifiRequest = request;
    gWifiKernelRequest = kernelRequest;
    gWifiOutput = output;
    if (obj->enabled) applyLink(obj, false);
    if (obj->iface) {
        static_cast<IOService *>(obj->iface)->registerService();
    }
    printf("TB710FU WifiNet: Apple80211 attached to %p (re-registered en0)\n", (void *)obj);
    return true;
}

extern "C" void sheng_ethernet_wifi_link(bool up)
{
    gWifiLinkUp = up;
    Tb710fuWifiNetObj *obj = gActiveController;
    if (obj && obj->enabled) applyLink(obj, up);
}

extern "C" ifnet_t sheng_ethernet_ifnet(void)
{
    Tb710fuWifiNetObj *obj = gActiveController;
    if (!obj || !obj->iface || !gLiveIfaceVtable) return nullptr;
    typedef ifnet_t (*GetIfnetFn)(const void *);
    return ifaceSlot<GetIfnetFn>(kIfaceSlotGetIfnet)(obj->iface);
}
