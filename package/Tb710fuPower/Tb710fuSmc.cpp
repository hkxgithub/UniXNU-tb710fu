// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS 26C5035r libSMC read interface backed by the TB710FU PMIC GLINK gauge.
//
// Origin-Commit: breezeczz/UniXNU-caihong@53670d21 (package/PadSmc.cpp)
// Exposes the finite real hardware key table (#KEY, B0AV, CHCE) so macOS
// PerfPowerServices (PLSMCMetricsAgent::getAllKeys) completes key enumeration
// cleanly instead of spinning 100% CPU when AppleSMC is absent.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <stddef.h>
#include <string.h>

namespace {
constexpr uint32_t code(const char (&s)[5]) {
    return (uint32_t(s[0]) << 24) | (uint32_t(s[1]) << 16) | (uint32_t(s[2]) << 8) | uint32_t(s[3]);
}
struct Key { uint32_t name, type; uint8_t size, attributes; };
constexpr Key keys[] = {
    {code("#KEY"), code("ui32"), 4, 0x80},
    {code("B0AV"), code("ui16"), 2, 0x84},
    {code("CHCE"), code("flag"), 1, 0x80},
};
constexpr unsigned keyCount = sizeof(keys) / sizeof(keys[0]);
// Millivolts in low 16 bits, external charger present in bit 16, valid snapshot in bit 17.
uint32_t gauge = 0;

struct Message {
    uint32_t key;
    uint8_t reserved[24];
    uint32_t size, type;
    uint8_t attributes, padding[3], result, status, command, pad;
    uint32_t index;
    uint8_t bytes[120];
};
static_assert(sizeof(Message) == 168 && offsetof(Message, bytes) == 48 &&
              offsetof(Message, result) == 40 && offsetof(Message, command) == 42,
              "AppleSMC Message ABI mismatch");
}  // namespace

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
};
OSDefineMetaClassAndStructors(AppleSMC, IOService)

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)
    static IOReturn session(OSObject *, void *, IOExternalMethodArguments *) { return kIOReturnSuccess; }
    static IOReturn readGauge(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args->structureInput || !args->structureOutput) return kIOReturnBadArgument;
        const auto *in = static_cast<const Message *>(args->structureInput);
        const uint32_t name = in->key, index = in->index, size = in->size;
        const uint8_t cmd = in->command;
        auto *out = static_cast<Message *>(args->structureOutput);
        memset(out, 0, sizeof(*out));
        if (cmd == 8) {
            if (index < keyCount) out->key = keys[index].name;
            else out->result = 0xb8;  // Key not found / end of enumeration.
            return kIOReturnSuccess;
        }
        if (cmd != 5 && cmd != 9) return kIOReturnUnsupported;
        for (const Key &key : keys) {
            if (key.name != name) continue;
            out->key = name;
            out->size = key.size;
            out->type = key.type;
            out->attributes = key.attributes;
            if (cmd == 9) return kIOReturnSuccess;
            if (size != key.size) return kIOReturnBadArgument;
            const uint32_t value = __atomic_load_n(&gauge, __ATOMIC_ACQUIRE);
            if (name == code("#KEY")) out->bytes[3] = uint8_t(keyCount);
            else if (!(value & (1u << 17))) return kIOReturnNotReady;
            else if (name == code("CHCE")) out->bytes[0] = uint8_t((value >> 16) & 1u);
            else if (value & 0xffffu) {
                out->bytes[0] = uint8_t(value);
                out->bytes[1] = uint8_t(value >> 8);
            } else {
                out->result = 0xb8;
            }
            return kIOReturnSuccess;
        }
        out->result = 0xb8;
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override {
        if (type != 0) return false;
        const OSObject *access = copyClientEntitlement(task, "com.apple.private.applesmc.user-access");
        const bool allowed = access == kOSBooleanTrue;
        OSSafeReleaseNULL(access);
        return (allowed || clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess)
            && IOUserClient::initWithTask(task, security, type);
    }
    bool start(IOService *provider) override {
        if (!OSDynamicCast(AppleSMC, provider) || !IOUserClient::start(provider)) return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        return true;
    }
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch methods[] = {
            {session, 0, 0, 0, 0},
            {session, 0, 0, 0, 0},
            {readGauge, 0, sizeof(Message), 0, sizeof(Message)},
        };
        if (selector >= sizeof(methods) / sizeof(methods[0])) return kIOReturnUnsupported;
        return IOUserClient::externalMethod(selector, args,
            const_cast<IOExternalMethodDispatch *>(&methods[selector]), this, nullptr);
    }
};
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

extern kmod_info_t g_kernel_kmod_info;
extern "C" void tb710fu_smc_class_init(void) __asm__("__GLOBAL__sub_I_Tb710fuSmc.cpp");

extern "C" void tb710fu_smc_publish(void) {
    static bool registered = false, skip = false;
    static AppleSMC *service = nullptr;
    if (service || skip) return;
    if (!registered) {
        const OSSymbol *key = OSSymbol::withCString("AppleSMC");
        const OSSymbol *clientKey = OSSymbol::withCString("AppleSMCClient");
        if (!key || !clientKey) {
            OSSafeReleaseNULL(key);
            OSSafeReleaseNULL(clientKey);
            return;
        }
        skip = OSMetaClass::getMetaClassWithName(key) != nullptr ||
               OSMetaClass::getMetaClassWithName(clientKey) != nullptr;
        key->release();
        clientKey->release();
        if (skip) return;
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) return;
        tb710fu_smc_class_init();
        if (OSMetaClass::postModLoad(handle)) { skip = true; return; }
        registered = true;
    }
    auto *source = new AppleSMC;
    if (!source) return;
    if (!source->init() || !source->setProperty("IOUserClientClass", "AppleSMCClient") ||
        !source->attach(IOService::getPlatform())) {
        source->release();
        return;
    }
    service = source;
    source->registerService();
    printf("TB710FU SMC: published AppleSMC (%u keys)\n", keyCount);
}

extern "C" void tb710fu_smc_update(bool present, bool external, int32_t voltage_mv) {
    uint32_t mv = (present && voltage_mv > 0 && voltage_mv <= 65535) ? uint32_t(voltage_mv) : 0u;
    const uint32_t snapshot = (1u << 17) | ((external ? 1u : 0u) << 16) | mv;
    __atomic_store_n(&gauge, snapshot, __ATOMIC_RELEASE);
    tb710fu_smc_publish();
}
