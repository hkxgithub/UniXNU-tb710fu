// SPDX-License-Identifier: BSD-2-Clause-Patent
// The TB710FU audio service's user-facing half: the IOService whose IORegistry properties name the
// ABI (Tb710fuAudioAbi.h) and the IOUserClient a CoreAudio HAL plugin opens to drive it.
//
// Why not IOAudioFamily: on macOS 27 the family still exists as a kext, but it is closed to new
// drivers and every symbol of it (IOAudioDevice, IOAudioEngine, IOAudioStream, ...) would become an
// undefined link symbol for libTb710fuAudio.a. Nothing here references the family; the only
// interaction is a name lookup at start (OSMetaClass::getMetaClassWithName on "IOAudioDevice")
// whose result is reported as a status flag, so a plugin can tell what the kernel has without
// guessing. The same pattern package/Tb710fuEthernet.cpp uses for IONetworkingFamily.
//
// Audio data crosses as a shared, physically contiguous region: clientMemoryForType(0) hands the
// client the staging region Tb710fuAudio.cpp mapped; the client fills one chunk, commits it with
// kTb710fuAudioCommitPlayback, and the service copies it into the DSP's shared-memory endpoint
// with the current gain applied. Capture is the mirror: the service asks the DSP for a chunk, the
// client takes it with kTb710fuAudioFetchCapture.
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/libkern.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Tb710fuAudioService.h"

OSDefineMetaClassAndStructors(Tb710fuAudioDevice, IOService)
OSDefineMetaClassAndStructors(Tb710fuAudioUserClient, IOUserClient)

/* Maps the ABI's selector order (Tb710fuAudioAbi.h) onto native_tb710fu_audio_client slots.
 * Selector 6 counts capture fetches in the legacy slot 12. */
static const uint8_t kClientSlot[kTb710fuAudioCount] = {4u, 9u, 10u, 5u, 6u, 7u, 12u, 11u};

/* "open=2" cannot say who opened it. Record the last opener's pid so a probe that merely looked
 * the device up and left is distinguishable from coreaudiod (pid 255 on this board). The pid is
 * taken from the task rather than from <sys/proc.h>, whose bsd/sys/ucred.h the pinned local
 * clang rejects; the name is read back from the CDC shell's ps. */
static void noteOwner(task_t owningTask)
{
    const int pid = owningTask ? task_pid(owningTask) : 0;
    /* Kernel builds have no <stdio.h>; render the pid by hand. */
    char digits[12];
    unsigned value = pid < 0 ? 0u : (unsigned)pid;
    unsigned count = 0;
    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value && count < sizeof digits);
    char *out = native_tb710fu_audio_owner;
    const char prefix[] = "pid ";
    for (unsigned i = 0; i < sizeof prefix - 1; ++i) *out++ = prefix[i];
    while (count) *out++ = digits[--count];
    *out = 0;
    printf("TB710FU audio: user client opened by pid %d\n", pid);
}

/* --------------------------------- the user client -------------------------------- */

bool Tb710fuAudioUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                          OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    owner = owningTask;
    noteOwner(owningTask);
    __atomic_fetch_add(&native_tb710fu_audio_client[0], 1, __ATOMIC_RELAXED);
    return true;
}

bool Tb710fuAudioUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider)) return false;
    device = OSDynamicCast(Tb710fuAudioDevice, provider);
    if (device) __atomic_fetch_add(&native_tb710fu_audio_client[17], 1, __ATOMIC_RELAXED);
    return device != nullptr;
}

void Tb710fuAudioUserClient::stop(IOService *provider)
{
    if (device && startedStreams) device->startStop(startedStreams, 0);
    startedStreams = 0;
    device = nullptr;
    IOUserClient::stop(provider);
}

IOReturn Tb710fuAudioUserClient::clientClose()
{
    if (device && startedStreams) device->startStop(startedStreams, 0);
    startedStreams = 0;
    device = nullptr;
    __atomic_fetch_add(&native_tb710fu_audio_client[1], 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

/* A client that dies without closing is not the same event as an orderly close; counting them
 * together made "open=2 close=4" look like two extra closes. */
IOReturn Tb710fuAudioUserClient::clientDied()
{
    if (device && startedStreams) device->startStop(startedStreams, 0);
    startedStreams = 0;
    device = nullptr;
    __atomic_fetch_add(&native_tb710fu_audio_client[16], 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

IOReturn Tb710fuAudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
    if (type != 0 || !device || !device->shared || !memory) {
        __atomic_fetch_add(&native_tb710fu_audio_client[3], 1, __ATOMIC_RELAXED);
        return kIOReturnNoResources;
    }
    device->shared->retain();
    *memory = device->shared;
    *options = kIOMapWriteCombineCache;
    __atomic_fetch_add(&native_tb710fu_audio_client[2], 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

IOReturn Tb710fuAudioUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                                                IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    (void)dispatch;
    (void)target;
    (void)reference;
    if (!device || !arguments) return kIOReturnNotReady;
    const uint32_t first = (arguments->scalarInputCount > 0) ? (uint32_t)arguments->scalarInput[0] : 0;
    /* The HAL reports nothing about its own failures, so count what it asks for here: this is
     * what tells a refused map, a missing StartIO and a silent client apart. */
    const unsigned slot = selector < kTb710fuAudioCount ? kClientSlot[selector] : 12u;
    __atomic_fetch_add(&native_tb710fu_audio_client[slot], 1, __ATOMIC_RELAXED);

    switch (selector) {
    case kTb710fuAudioGetStatus: {
        if (!arguments->structureOutput || arguments->structureOutputSize < sizeof(Tb710fuAudioStatus))
            return kIOReturnBadArgument;
        Tb710fuAudioStatus status = {};
        if (device->status(&status)) return kIOReturnNotReady;
        memcpy(arguments->structureOutput, &status, sizeof status);
        arguments->structureOutputSize = sizeof status;
        return kIOReturnSuccess;
    }
    case kTb710fuAudioSetVolume:
        return device->setVolume((int32_t)first) ? kIOReturnNotReady : kIOReturnSuccess;
    case kTb710fuAudioSetMute:
        return device->setMute(first ? 1u : 0u) ? kIOReturnNotReady : kIOReturnSuccess;
    case kTb710fuAudioStart:
        startedStreams |= first ? first : 3u;
        return device->startStop(first ? first : 3u, 1) ? kIOReturnNotReady : kIOReturnSuccess;
    case kTb710fuAudioStop:
        startedStreams &= ~(first ? first : 3u);
        return device->startStop(first ? first : 3u, 0) ? kIOReturnNotReady : kIOReturnSuccess;
    case kTb710fuAudioCommitPlayback: {
        const int rc = device->commitPlayback(first);
        if (rc) __atomic_fetch_add(&native_tb710fu_audio_client[8], 1, __ATOMIC_RELAXED);
        return rc ? kIOReturnNotReady : kIOReturnSuccess;
    }
    case kTb710fuAudioFetchCapture:
        return device->fetchCapture(first) ? kIOReturnNotReady : kIOReturnSuccess;
    case kTb710fuAudioGetText: {
        if (!arguments->structureOutput || arguments->structureOutputSize < TB710FU_AUDIO_TEXT_BYTES)
            return kIOReturnBadArgument;
        if (gTextLock) IOLockLock(gTextLock);
        memcpy(arguments->structureOutput, native_tb710fu_audio_text, TB710FU_AUDIO_TEXT_BYTES);
        if (gTextLock) IOLockUnlock(gTextLock);
        arguments->structureOutputSize = TB710FU_AUDIO_TEXT_BYTES;
        return kIOReturnSuccess;
    }
    default:
        return kIOReturnUnsupported;
    }
}

/* --------------------------------- the service API -------------------------------- */

IOReturn Tb710fuAudioDevice::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                           OSDictionary *properties, IOUserClient **handler)
{
    if (type != 0 || !handler) return kIOReturnUnsupported;
    Tb710fuAudioUserClient *client = new Tb710fuAudioUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties) || !client->attach(this) ||
        !client->start(this)) {
        client->release();
        return kIOReturnNoResources;
    }
    *handler = client;
    return kIOReturnSuccess;
}

int Tb710fuAudioDevice::status(Tb710fuAudioStatus *out)
{
    if (!out) return -1;
    IOLockLock(stateLock);
    memset(out, 0, sizeof *out);
    out->magic = TB710FU_AUDIO_ABI_MAGIC;
    out->version = TB710FU_AUDIO_ABI_VERSION;
    out->size = sizeof *out;
    out->state = stage;
    out->requested_stage = options.stage;
    out->last_error = lastError;
    uint32_t flags = 0;
    if (stage >= Tb710fuAudioI2cProbe) flags |= Tb710fuAudioFlagI2c;
    if (stage >= Tb710fuAudioAmpInit) flags |= Tb710fuAudioFlagAmpControl;
    if (graph.step == Tb710fuGraphRunning && linkReady()) {
        flags |= Tb710fuAudioFlagSpeakerGraph | Tb710fuAudioFlagRunning;
        if (graph.config.open_capture) flags |= Tb710fuAudioFlagCaptureGraph;
        if (graph.handle) flags |= Tb710fuAudioFlagMapped;
    }
    if (muted) flags |= Tb710fuAudioFlagMuted;
    if (options.ampVolume) flags |= Tb710fuAudioFlagAmpVolume;
    if (ioAudioFamily) flags |= Tb710fuAudioFlagIOAudioFamily;
    out->flags = flags;
    uint32_t present = 0, loaded = 0, writes = 0, errors = 0, readback = 0, bad = 0;
    for (uint32_t i = 0; i < kAmpCount; ++i) {
        if (amp[i].present) present++;
        if (amp[i].pairs && !amp[i].pair_errors) loaded++;
        writes += amp[i].writes;
        errors += amp[i].write_errors;
        readback += amp[i].readback;
        bad += amp[i].readback_bad;
        out->amp_identity[i] = amp[i].identity;
    }
    out->amps_present = present;
    out->amps_loaded = loaded;
    out->amps_muted = muted;
    out->amp_writes = writes;
    out->amp_write_errors = errors;
    out->amp_readback = readback;
    out->amp_readback_bad = bad;
    out->gpr_sent = graph.gpr.sent;
    out->gpr_answers = graph.answers;
    out->gpr_timeouts = graph.timeouts;
    out->gpr_foreign = graph.foreign;
    out->speaker_rate = options.rate;
    out->speaker_bits = options.speakerBits;
    out->speaker_channels = options.speakerChannels;
    out->capture_rate = options.rate;
    out->capture_bits = options.captureBits;
    out->capture_channels = options.captureChannels;
    out->volume_db = (uint32_t)(volumeDb < 0 ? -volumeDb : 0);
    out->write_done = graph.write_done;
    out->write_busy = graph.write_started > graph.write_done ? graph.write_started - graph.write_done : 0;
    out->read_done = graph.read_done;
    out->read_busy = graph.read_started > graph.read_done ? graph.read_started - graph.read_done : 0;
    out->i2c_ok = i2c.ok;
    out->i2c_fail = i2c.fail;
    out->i2c_timeouts = i2c.timeouts;
    out->buffer_bytes = sharedBytes;
    out->buffer_physical_low = (uint32_t)sharedPhysical;
    out->buffer_physical_high = (uint32_t)(sharedPhysical >> 32);
    out->counter++;
    IOLockUnlock(stateLock);
    return 0;
}

int Tb710fuAudioDevice::setVolume(int32_t db)
{
    if (db > 0) db = 0;
    if (db < -96) db = -96;
    IOLockLock(stateLock);
    volumeDb = db;
    if (options.ampVolume) {
        for (uint32_t i = 0; i < kAmpCount; ++i) {
            if (!amp[i].present) continue;
            i2c.geni.address = amp[i].address;
            tb710fu_amp_volume(&amp[i], db);
        }
    }
    IOLockUnlock(stateLock);
    return 0;
}

int Tb710fuAudioDevice::setMute(uint32_t mute)
{
    IOLockLock(stateLock);
    muted = mute ? 1u : 0u;
    if (options.ampMute) {
        for (uint32_t i = 0; i < kAmpCount; ++i) {
            if (!amp[i].present) continue;
            i2c.geni.address = amp[i].address;
            tb710fu_amp_mute(&amp[i], (int)muted);
        }
    }
    IOLockUnlock(stateLock);
    return 0;
}

int Tb710fuAudioDevice::startStop(uint32_t mask, uint32_t on)
{
    IOLockLock(stateLock);
    if (on && (mask & 1u) && !(streamMask & 1u)) {
        ampEnableAttempts = 0;
        ampEnableAfterUs = 0;
    }
    if ((mask & 2u) && ((streamMask & 2u) != (on ? 2u : 0u))) {
        tb710fu_graph_retire_reads(&graph);
        if (sharedHeader) {
            const uint32_t head = __atomic_load_n(&sharedHeader->captured, __ATOMIC_ACQUIRE);
            __atomic_store_n(&sharedHeader->fetched, head, __ATOMIC_RELEASE);
        }
        // A failed initialisation may be retried once on the next new recording.
        if (on && !micHwOk) micHwInitDone = 0;
    }
    streamMask = on ? (streamMask | mask) : (streamMask & ~mask);
    const int running = graph.step == Tb710fuGraphRunning && linkReady() ? 0 : -1;
    IOLockUnlock(stateLock);
    return running;
}

int Tb710fuAudioDevice::commitPlayback(uint32_t chunk)
{
    if (chunk >= TB710FU_AUDIO_CHUNKS || !sharedHeader || !playbackMap) return -1;
    IOLockLock(stateLock);
    if (graph.step != Tb710fuGraphRunning || !graph.handle || !linkReady()) {
        IOLockUnlock(stateLock);
        return -1;
    }
    // Reserve the physical period before touching DMA. stateLock covers copy and submit.
    uint32_t playbackOffset = 0;
    if (tb710fu_graph_period(&graph, 0, &playbackOffset)) {
        IOLockUnlock(stateLock);
        return -1;
    }
    const uint32_t stagingOffset = TB710FU_AUDIO_SHARED_HEADER + chunk * TB710FU_AUDIO_CHUNK_BYTES;
    const auto *source = reinterpret_cast<const volatile int16_t *>(
        reinterpret_cast<const char *>(sharedHeader) + stagingOffset);
    const uintptr_t playbackVa = playbackMap->getVirtualAddress() + playbackOffset;
    auto *destination = reinterpret_cast<volatile int16_t *>(playbackVa);
    constexpr uint32_t samples = TB710FU_AUDIO_CHUNK_BYTES / sizeof(int16_t);
    if (muted) {
        tb710fu_audio_clear_dma(reinterpret_cast<volatile uint32_t *>(playbackVa),
                                TB710FU_AUDIO_CHUNK_BYTES / sizeof(uint32_t));
    } else {
        for (uint32_t i = 0; i < samples; ++i) destination[i] = source[i];
        tb710fu_audio_apply_gain(destination, samples, volumeDb);
    }

    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = 4u << ((ctr >> 16) & 15u);
    for (uintptr_t at = playbackVa & ~(line - 1u); at < playbackVa + TB710FU_AUDIO_CHUNK_BYTES; at += line)
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
    const int rc = tb710fu_graph_write(&graph, playbackOffset, TB710FU_AUDIO_CHUNK_BYTES, nowUs());
    if (!rc) {
        sharedHeader->produced = sharedHeader->produced + 1u;
        sharedHeader->consumed = sharedHeader->consumed + 1u;
    }
    IOLockUnlock(stateLock);
    return rc;
}

int Tb710fuAudioDevice::fetchCapture(uint32_t chunk)
{
    if (chunk >= TB710FU_AUDIO_CHUNKS || !sharedHeader) return -1;
    IOLockLock(stateLock);
    if (graph.step != Tb710fuGraphRunning || !options.enableCapture || !linkReady()) {
        IOLockUnlock(stateLock);
        return -1;
    }
    const int rc = tb710fu_capture_consume(sharedHeader, chunk);
    IOLockUnlock(stateLock);
    return rc;
}

/* ------------------------------------ the entry point ---------------------------- */

// Keeps the metaclass registration constructor in this translation unit linked, the way the
// other TB710FU subsystems do (package/Tb710fuPower/Tb710fuBattery.cpp).
extern "C" void tb710fu_audio_meta_init(void) __asm__("__GLOBAL__sub_I_Tb710fuAudioService.cpp");
extern "C" int tb710fu_cdc_smmu_settled(void) __attribute__((weak_import));

static void startStreamingAudio(void *context, wait_result_t)
{
    auto *device = static_cast<Tb710fuAudioDevice *>(context);
    // CDC can defer its shared APPS SMMU takeover while storage starts.
    constexpr unsigned kPollMs = 100;
    constexpr unsigned kWaitMs = 10000;
    for (unsigned elapsed = 0; elapsed < kWaitMs && tb710fu_cdc_smmu_settled &&
         !tb710fu_cdc_smmu_settled(); elapsed += kPollMs) {
        IOSleep(kPollMs);
    }
    const bool ready = !tb710fu_cdc_smmu_settled || tb710fu_cdc_smmu_settled();
    if (!device->startGraph(ready))
        printf("TB710FU audio: ADSP graph setup failed\n");
    device->registerService();
    device->release();
}

/* Called by Macos27Services.cpp, like the other subsystems' entry points. */
extern "C" void tb710fu_audio_start(void)
{
    uint32_t stage = 0;
    if (!PE_parse_boot_argn("audio", &stage, sizeof stage) || !stage) {
        printf("TB710FU audio: not requested (add audio=1..4)\n");
        return;
    }
    gTextLock = IOLockAlloc();
    Tb710fuAudioDevice *device = OSTypeAlloc(Tb710fuAudioDevice);
    if (!device || !device->init()) {
        if (device) device->release();
        printf("TB710FU audio: service did not initialise\n");
        return;
    }
    IOService *platform = IOService::getPlatform();
    const bool attached = platform && device->attach(platform);
    if (!attached || !device->setup()) {
        if (attached) device->detach(platform);
        device->release();
        printf("TB710FU audio: stage %u did not come up; see native_tb710fu_audio_stats and the text buffer\n", stage);
        return;
    }
    if (device->options.stage == Tb710fuAudioStreaming) {
        // The ACF can come from the boot addon. Do amplifier setup above,
        // before launchd releases it, and leave the DSP DMA work to this thread.
        thread_t worker = THREAD_NULL;
        if (kernel_thread_start(startStreamingAudio, device, &worker) == KERN_SUCCESS) {
            thread_deallocate(worker);
            return; // The worker owns the allocation reference.
        }
        printf("TB710FU audio: could not start streaming worker\n");
        device->startGraph(false);
    }
    device->registerService();
    device->release();   // the platform's attachment keeps it
}
