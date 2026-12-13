/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* CoreAudio AudioServerPlugIn for Lenovo TB710FU built-in speakers.
 * Bridges coreaudiod (48 kHz stereo float32) to the kernel's Tb710fuAudioDevice
 * IOUserClient (package/Tb710fuAudio/Tb710fuAudioAbi.h). */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#include "Tb710fuAudioAbi.h"

enum {
    kObjPlugIn = kAudioObjectPlugInObject,
    kObjDevice = 2,
    kObjOutStream = 3,
    kObjVolume = 4,
    kObjMute = 5,
};

#define kPlugInBundleID "org.unixnu.tb710fu.audio"
#define kDeviceUID      "Tb710fuSpeakersUID"
#define kModelUID       "Tb710fuSpeakersModel"
#define kSampleRate     48000.0
#define kChannels       2u
#define kChunkFrames    (TB710FU_AUDIO_CHUNK_BYTES / (kChannels * sizeof(int16_t))) /* 480 frames = 10 ms */
#define kRingFrames     (kChunkFrames * TB710FU_AUDIO_CHUNKS)                      /* 1920 frames */
#define kSafetyFrames   (kChunkFrames * 2u)                                        /* 960 frames */

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint gRefs = 1;
static io_connect_t gConnect = 0;
static Tb710fuAudioSharedHeader *gShared = NULL;
static uint8_t *gChunksBase = NULL;
static UInt32 gIoUsers = 0;
static Float32 gVolumeScalar = 0.85f;
static UInt32 gMuted = 0;
static Float64 gHostTicksPerFrame = 0.0;
static uint64_t gAnchorHost = 0;
static uint64_t gZeroSeed = 1;
static uint32_t gStagingChunk = 0;
static uint32_t gStagingFrames = 0;
static UInt32 gCapChunk = 0;
static UInt32 gCapFrames = 0;
static int gCapActive = 0;

/* What CoreAudio asked this bundle, written where the kernel can read it back. Tb710fuAudioSharedHeader
 * has seven reserved words the service never touches, so a property query the plugin cannot answer
 * reaches tb710fu_audio_report() instead of ending as a silent "no sound". Nothing here changes the
 * header size or the ABI version. */
enum {
    kTraceHasProperty = 0,
    kTraceGetSize = 1,
    kTraceGetData = 2,
    kTraceStartIO = 3,
    kTraceStopIO = 4,
    kTraceRefused = 5,
    kTraceLastRefusedSelector = 6,
};
#define kTraceWords 7u
_Static_assert(kTraceLastRefusedSelector < 7u, "the shared header has seven reserved words");

static void traceCall(uint32_t slot)
{
    if (!gShared) return;
    __atomic_fetch_add(&gShared->reserved[slot], 1, __ATOMIC_RELAXED);
}

/* A refused property is the one fact user space cannot see; record which selector it was. */
static void traceRefused(uint32_t selector)
{
    if (!gShared) return;
    __atomic_fetch_add(&gShared->reserved[kTraceRefused], 1, __ATOMIC_RELAXED);
    gShared->reserved[kTraceLastRefusedSelector] = selector;
}

static void initTimebase(void)
{
    if (gHostTicksPerFrame > 0.0) return;
    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);
    /* ticks_per_sec = 1e9 * denom / numer; ticks_per_frame = ticks_per_sec / kSampleRate */
    gHostTicksPerFrame = (1000000000.0 * (Float64)tb.denom) / ((Float64)tb.numer * kSampleRate);
}

static int connectService(void)
{
    if (gShared) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(TB710FU_AUDIO_PROVIDER_CLASS));
    if (!service) return -1;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &gConnect);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) return -1;
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    kr = IOConnectMapMemory64(gConnect, 0, mach_task_self(), &addr, &size, kIOMapAnywhere);
    const uint64_t need = TB710FU_AUDIO_SHARED_HEADER + 2u * TB710FU_AUDIO_SHARED_BYTES;
    if (kr != kIOReturnSuccess || size < need) {
        if (kr == kIOReturnSuccess) IOConnectUnmapMemory64(gConnect, 0, mach_task_self(), addr);
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    Tb710fuAudioSharedHeader *hdr = (Tb710fuAudioSharedHeader *)(uintptr_t)addr;
    if (hdr->magic != TB710FU_AUDIO_ABI_MAGIC || hdr->version != TB710FU_AUDIO_ABI_VERSION ||
        hdr->bytes < need || hdr->bytes > size || hdr->chunk_bytes != TB710FU_AUDIO_CHUNK_BYTES ||
        hdr->chunks != TB710FU_AUDIO_CHUNKS) {
        IOConnectUnmapMemory64(gConnect, 0, mach_task_self(), addr);
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    gShared = hdr;
    gChunksBase = (uint8_t *)hdr + TB710FU_AUDIO_SHARED_HEADER;
    return 0;
}

static int callScalar1(uint32_t selector, uint64_t arg)
{
    if (!gConnect) return 0;
    uint64_t in[1] = {arg};
    return IOConnectCallScalarMethod(gConnect, selector, in, 1, NULL, NULL) == kIOReturnSuccess;
}

static Float32 scalarToDb(Float32 s)
{
    if (s <= 0.0001f) return -96.0f;
    if (s >= 1.0f) return 0.0f;
    Float32 db = 40.0f * log10f(s);
    return db < -96.0f ? -96.0f : db;
}

static Float32 dbToScalar(Float32 db)
{
    if (db <= -96.0f) return 0.0f;
    if (db >= 0.0f) return 1.0f;
    return powf(10.0f, db / 40.0f);
}

/* ---- COM / AudioServerPlugInDriverInterface ---- */

static HRESULT STDMETHODCALLTYPE QueryInterface(void *driver, REFIID uuid, LPVOID *out)
{
    if (!out) return E_POINTER;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    Boolean match = CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(req);
    if (!match) { *out = NULL; return E_NOINTERFACE; }
    atomic_fetch_add(&gRefs, 1);
    *out = driver;
    return S_OK;
}

static ULONG STDMETHODCALLTYPE AddRef(void *driver) { (void)driver; return atomic_fetch_add(&gRefs, 1) + 1; }
static ULONG STDMETHODCALLTYPE Release(void *driver) { (void)driver; return atomic_fetch_sub(&gRefs, 1) - 1; }

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host)
{
    (void)driver;
    pthread_mutex_lock(&gLock);
    gHost = host;
    initTimebase();
    (void)connectService();
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *c, AudioObjectID *out)
{ (void)d; (void)desc; (void)c; (void)out; return kAudioHardwareUnsupportedOperationError; }
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{ (void)d; (void)id; return kAudioHardwareUnsupportedOperationError; }
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c)
{ (void)d; (void)id; (void)c; return kAudioHardwareNoError; }
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *c)
{ (void)d; (void)id; (void)c; return kAudioHardwareNoError; }
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info)
{ (void)d; (void)id; (void)a; (void)info; return kAudioHardwareNoError; }
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *info)
{ (void)d; (void)id; (void)a; (void)info; return kAudioHardwareNoError; }

static AudioStreamBasicDescription makeStreamFormat(void)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof f);
    f.mSampleRate = kSampleRate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket = kChannels * sizeof(Float32);
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = kChannels * sizeof(Float32);
    f.mChannelsPerFrame = kChannels;
    f.mBitsPerChannel = 32;
    return f;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr)
{
    (void)d; (void)pid;
    if (!addr) return false;
    traceCall(kTraceHasProperty);
    switch (obj) {
    case kObjPlugIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default: traceRefused(addr->mSelector); return false;
        }
    case kObjDevice:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return true;
        default: traceRefused(addr->mSelector); return false;
        }
    case kObjOutStream:
    case 6u: /* kObjInStream */
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyName:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default: traceRefused(addr->mSelector); return false;
        }
    case kObjVolume:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyName:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default: traceRefused(addr->mSelector); return false;
        }
    case kObjMute:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyName:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default: traceRefused(addr->mSelector); return false;
        }
    default:
        return false;
    }
}

/* The settable set matches Apple's NullAudio: CoreAudio probes whether it may write the nominal
 * rate and the stream formats before it trusts the device. Reporting them as read-only here made
 * every one of those probes a refusal. */
static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                   const AudioObjectPropertyAddress *addr, Boolean *out)
{
    (void)d; (void)pid;
    if (!addr || !out) return kAudioHardwareIllegalOperationError;
    *out = false;
    if (obj == kObjVolume &&
        (addr->mSelector == kAudioLevelControlPropertyScalarValue ||
         addr->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *out = true;
    } else if (obj == kObjMute && addr->mSelector == kAudioBooleanControlPropertyValue) {
        *out = true;
    } else if (obj == kObjDevice && addr->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *out = true;
    } else if ((obj == kObjOutStream || obj == 6u) &&
               (addr->mSelector == kAudioStreamPropertyVirtualFormat ||
                addr->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *out = true;
    }
    return kAudioHardwareNoError;
}

/* The size table is shared by the size query and the data query: the data path uses it to refuse a
 * caller buffer that is too small instead of writing past the end. */
static OSStatus propertySizeFor(AudioObjectID obj, const AudioObjectPropertyAddress *addr, UInt32 *outSize)
{
    if (!addr || !outSize) return kAudioHardwareIllegalOperationError;
    switch (obj) {
    case kObjPlugIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToDevice: *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle: *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList: *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        default: traceRefused(addr->mSelector); return kAudioHardwareUnknownPropertyError;
        }
    case kObjDevice:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod: *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID: *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices: *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? sizeof(AudioObjectID)
                     : (addr->mScope == kAudioObjectPropertyScopeOutput ? 3 * sizeof(AudioObjectID) : 4 * sizeof(AudioObjectID));
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0 : 2 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            *outSize = (addr->mScope == kAudioObjectPropertyScopeGlobal) ? 2 * sizeof(AudioObjectID) : sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate: *outSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo: *outSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outSize = offsetof(AudioChannelLayout, mChannelDescriptions) + kChannels * sizeof(AudioChannelDescription);
            return kAudioHardwareNoError;
        default: traceRefused(addr->mSelector); return kAudioHardwareUnknownPropertyError;
        }
    case kObjOutStream:
    case 6u:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency: *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: *outSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: *outSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
        default: traceRefused(addr->mSelector); return kAudioHardwareUnknownPropertyError;
        }
    case kObjVolume:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement: *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar: *outSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        default: traceRefused(addr->mSelector); return kAudioHardwareUnknownPropertyError;
        }
    case kObjMute:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue: *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        default: traceRefused(addr->mSelector); return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                    const AudioObjectPropertyAddress *addr, UInt32 qSize, const void *qData, UInt32 *outSize)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    traceCall(kTraceGetSize);
    return propertySizeFor(obj, addr, outSize);
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                const AudioObjectPropertyAddress *addr, UInt32 qSize, const void *qData,
                                UInt32 inSize, UInt32 *outSize, void *outData)
{
    (void)d; (void)pid;
    if (!addr || !outSize || !outData) return kAudioHardwareIllegalOperationError;
    traceCall(kTraceGetData);
    {
        UInt32 need = 0;
        OSStatus sized = propertySizeFor(obj, addr, &need); /* also records a refused selector */
        if (sized != kAudioHardwareNoError) return sized;
        if (inSize < need) return kAudioHardwareBadPropertySizeError;
    }
    switch (obj) {
    case kObjPlugIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioPlugInClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kAudioObjectUnknown; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer: *(CFStringRef *)outData = CFSTR("Lenovo / UniXNU"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioPlugInPropertyResourceBundle: *(CFStringRef *)outData = CFSTR(""); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *(AudioObjectID *)outData = kObjDevice; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            if (qSize == sizeof(CFStringRef) && qData && CFEqual(*(const CFStringRef *)qData, CFSTR(kDeviceUID)))
                *(AudioObjectID *)outData = kObjDevice;
            else
                *(AudioObjectID *)outData = kAudioObjectUnknown;
            *outSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kObjDevice:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioDeviceClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjPlugIn; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *(CFStringRef *)outData = CFSTR("TB710FU Speakers"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer: *(CFStringRef *)outData = CFSTR("Lenovo / UniXNU"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID: *(CFStringRef *)outData = CFSTR(kDeviceUID); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID: *(CFStringRef *)outData = CFSTR(kModelUID); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType: *(UInt32 *)outData = kAudioDeviceTransportTypeBuiltIn; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices: *(AudioObjectID *)outData = kObjDevice; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain: *(UInt32 *)outData = 0; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive: *(UInt32 *)outData = 1; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&gLock);
            *(UInt32 *)outData = gIoUsers ? 1 : 0;
            pthread_mutex_unlock(&gLock);
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            *(UInt32 *)outData = 1;
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0 : 1;
            *outSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency: *(UInt32 *)outData = kChunkFrames; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset: *(UInt32 *)outData = kSafetyFrames; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden: *(UInt32 *)outData = 0; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod: *(UInt32 *)outData = kRingFrames; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (addr->mScope == kAudioObjectPropertyScopeInput) {
                *(AudioObjectID *)outData = 6u;
                *outSize = sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            if (addr->mScope == kAudioObjectPropertyScopeGlobal) {
                if (inSize < 4 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                ((AudioObjectID *)outData)[0] = kObjOutStream;
                ((AudioObjectID *)outData)[1] = 6u;
                ((AudioObjectID *)outData)[2] = kObjVolume;
                ((AudioObjectID *)outData)[3] = kObjMute;
                *outSize = 4 * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            if (inSize < 3 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            ((AudioObjectID *)outData)[0] = kObjOutStream;
            ((AudioObjectID *)outData)[1] = kObjVolume;
            ((AudioObjectID *)outData)[2] = kObjMute;
            *outSize = 3 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            if (addr->mScope == kAudioObjectPropertyScopeInput) { *outSize = 0; return kAudioHardwareNoError; }
            if (inSize < 2 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            ((AudioObjectID *)outData)[0] = kObjVolume;
            ((AudioObjectID *)outData)[1] = kObjMute;
            *outSize = 2 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (addr->mScope == kAudioObjectPropertyScopeInput) {
                *(AudioObjectID *)outData = 6u; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
            }
            if (addr->mScope == kAudioObjectPropertyScopeGlobal) {
                if (inSize < 2 * sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
                ((AudioObjectID *)outData)[0] = kObjOutStream;
                ((AudioObjectID *)outData)[1] = 6u;
                *outSize = 2 * sizeof(AudioObjectID);
                return kAudioHardwareNoError;
            }
            *(AudioObjectID *)outData = kObjOutStream; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate: *(Float64 *)outData = kSampleRate; *outSize = sizeof(Float64); return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {kSampleRate, kSampleRate};
            *(AudioValueRange *)outData = r; *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo:
            ((UInt32 *)outData)[0] = 1; ((UInt32 *)outData)[1] = 2; *outSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout: {
            UInt32 need = offsetof(AudioChannelLayout, mChannelDescriptions) + kChannels * sizeof(AudioChannelDescription);
            if (inSize < need) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, need);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = kChannels;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outSize = need;
            return kAudioHardwareNoError;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kObjOutStream:
    case 6u:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioObjectClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioStreamClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjDevice; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *(CFStringRef *)outData = (obj == 6u) ? CFSTR("TB710FU Microphone Input") : CFSTR("TB710FU Speakers Output"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive: *(UInt32 *)outData = 1; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection: *(UInt32 *)outData = (obj == 6u) ? 1 : 0; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType: *(UInt32 *)outData = (obj == 6u) ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel: *(UInt32 *)outData = 1; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency: *(UInt32 *)outData = 0; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *(AudioStreamBasicDescription *)outData = makeStreamFormat();
            *outSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription rd;
            rd.mFormat = makeStreamFormat();
            rd.mSampleRateRange.mMinimum = kSampleRate;
            rd.mSampleRateRange.mMaximum = kSampleRate;
            *(AudioStreamRangedDescription *)outData = rd;
            *outSize = sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kObjVolume:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioLevelControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioVolumeControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjDevice; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *(CFStringRef *)outData = CFSTR("TB710FU Speakers Volume"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        case kAudioControlPropertyScope: *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement: *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            pthread_mutex_lock(&gLock); *(Float32 *)outData = gVolumeScalar; pthread_mutex_unlock(&gLock);
            *outSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            pthread_mutex_lock(&gLock); *(Float32 *)outData = scalarToDb(gVolumeScalar); pthread_mutex_unlock(&gLock);
            *outSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = {-96.0, 0.0};
            *(AudioValueRange *)outData = r; *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            *(Float32 *)outData = scalarToDb(*(Float32 *)outData); *outSize = sizeof(Float32); return kAudioHardwareNoError;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *(Float32 *)outData = dbToScalar(*(Float32 *)outData); *outSize = sizeof(Float32); return kAudioHardwareNoError;
        default: return kAudioHardwareUnknownPropertyError;
        }
    case kObjMute:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID *)outData = kAudioBooleanControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyClass: *(AudioClassID *)outData = kAudioMuteControlClassID; *outSize = sizeof(AudioClassID); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner: *(AudioObjectID *)outData = kObjDevice; *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError;
        case kAudioObjectPropertyName: *(CFStringRef *)outData = CFSTR("TB710FU Speakers Mute"); *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects: *outSize = 0; return kAudioHardwareNoError;
        case kAudioControlPropertyScope: *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioControlPropertyElement: *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            pthread_mutex_lock(&gLock); *(UInt32 *)outData = gMuted; pthread_mutex_unlock(&gLock);
            *outSize = sizeof(UInt32); return kAudioHardwareNoError;
        default: return kAudioHardwareUnknownPropertyError;
        }
    default:
        return kAudioHardwareBadObjectError;
    }
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid,
                                const AudioObjectPropertyAddress *addr, UInt32 qSize, const void *qData,
                                UInt32 inSize, const void *inData)
{
    (void)d; (void)pid; (void)qSize; (void)qData;
    if (!addr || !inData) return kAudioHardwareIllegalOperationError;
    /* IsPropertySettable advertises the nominal rate and the stream formats as writable, so the
     * setter has to honour them. Only the one format this graph is built for is accepted; anything
     * else is refused rather than silently ignored. */
    if (obj == kObjDevice && addr->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        const Float64 rate = *(const Float64 *)inData;
        if (rate != kSampleRate) { traceRefused(addr->mSelector); return kAudioHardwareIllegalOperationError; }
        return kAudioHardwareNoError;
    }
    if ((obj == kObjOutStream || obj == 6u) &&
        (addr->mSelector == kAudioStreamPropertyVirtualFormat ||
         addr->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription want = makeStreamFormat();
        if (memcmp(inData, &want, sizeof want) != 0) { traceRefused(addr->mSelector); return kAudioHardwareIllegalOperationError; }
        return kAudioHardwareNoError;
    }
    if (obj == kObjVolume && inSize == sizeof(Float32)) {
        Float32 val = *(const Float32 *)inData;
        pthread_mutex_lock(&gLock);
        if (addr->mSelector == kAudioLevelControlPropertyScalarValue) {
            gVolumeScalar = val < 0.0f ? 0.0f : (val > 1.0f ? 1.0f : val);
        } else if (addr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            gVolumeScalar = dbToScalar(val);
        } else {
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareUnknownPropertyError;
        }
        int32_t db = (int32_t)lrintf(scalarToDb(gVolumeScalar));
        callScalar1(kTb710fuAudioSetVolume, (uint64_t)(int64_t)db);
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNoError;
    }
    if (obj == kObjMute && addr->mSelector == kAudioBooleanControlPropertyValue && inSize == sizeof(UInt32)) {
        pthread_mutex_lock(&gLock);
        gMuted = (*(const UInt32 *)inData) ? 1u : 0u;
        callScalar1(kTb710fuAudioSetMute, gMuted);
        pthread_mutex_unlock(&gLock);
        return kAudioHardwareNoError;
    }
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientId)
{
    (void)d; (void)clientId;
    if (obj != kObjDevice) return kAudioHardwareBadObjectError;
    traceCall(kTraceStartIO);
    pthread_mutex_lock(&gLock);
    initTimebase();
    (void)connectService();
    if (gIoUsers == 0) {
        gAnchorHost = mach_absolute_time();
        gZeroSeed++;
        gStagingChunk = gShared ? (gShared->produced % TB710FU_AUDIO_CHUNKS) : 0;
        gStagingFrames = 0;
        gCapActive = 0;
        gCapFrames = 0;
        callScalar1(kTb710fuAudioStart, 1);
    }
    gIoUsers++;
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientId)
{
    (void)d; (void)clientId;
    if (obj != kObjDevice) return kAudioHardwareBadObjectError;
    traceCall(kTraceStopIO);
    pthread_mutex_lock(&gLock);
    if (gIoUsers > 0) {
        gIoUsers--;
        if (gIoUsers == 0) {
            callScalar1(kTb710fuAudioStop, 3);
            gCapActive = 0;
            gCapFrames = 0;
        }
    }
    pthread_mutex_unlock(&gLock);
    return kAudioHardwareNoError;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientId,
                                 Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
    (void)d; (void)clientId;
    if (obj != kObjDevice) return kAudioHardwareBadObjectError;
    uint64_t now = mach_absolute_time();
    Float64 elapsedFrames = (now > gAnchorHost) ? ((Float64)(now - gAnchorHost) / gHostTicksPerFrame) : 0.0;
    uint64_t periods = (uint64_t)(elapsedFrames / (Float64)kRingFrames);
    *outSampleTime = (Float64)(periods * kRingFrames);
    *outHostTime = gAnchorHost + (uint64_t)((Float64)(periods * kRingFrames) * gHostTicksPerFrame);
    *outSeed = gZeroSeed;
    return kAudioHardwareNoError;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 clientId,
                                  UInt32 opId, Boolean *outWillDo, Boolean *outInPlace)
{
    (void)d; (void)obj; (void)clientId;
    *outWillDo = (opId == kAudioServerPlugInIOOperationWriteMix ||
                  opId == kAudioServerPlugInIOOperationReadInput);
    *outInPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *i)
{ (void)d; (void)obj; (void)c; (void)op; (void)n; (void)i; return kAudioHardwareNoError; }


static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, AudioObjectID stream, UInt32 clientId,
                              UInt32 opId, UInt32 frameCount, const AudioServerPlugInIOCycleInfo *info,
                              void *mainBuf, void *secBuf)
{
    (void)d; (void)obj; (void)stream; (void)clientId; (void)info; (void)secBuf;
    if (!mainBuf) return kAudioHardwareNoError;
    if (!gShared || !gChunksBase) {
        if (opId == kAudioServerPlugInIOOperationReadInput)
            memset(mainBuf, 0, frameCount * kChannels * sizeof(Float32));
        return kAudioHardwareNoError;
    }

    if (opId == kAudioServerPlugInIOOperationReadInput) {
        if (!gCapActive) {
            gCapActive = callScalar1(kTb710fuAudioStart, 2);
            if (!gCapActive) {
                memset(mainBuf, 0, frameCount * kChannels * sizeof(Float32));
                return kAudioHardwareNoError;
            }
        }
        Float32 *dst = (Float32 *)mainBuf;
        UInt32 done = 0;
        const uint8_t *capBase = gChunksBase + TB710FU_AUDIO_SHARED_BYTES;
        while (done < frameCount) {
            if (gCapFrames == 0) {
                const uint32_t tail = __atomic_load_n(&gShared->fetched, __ATOMIC_ACQUIRE);
                const uint32_t head = __atomic_load_n(&gShared->captured, __ATOMIC_ACQUIRE);
                if (head == tail || head - tail > TB710FU_AUDIO_CHUNKS) {
                    memset(dst + done * kChannels, 0, (frameCount - done) * kChannels * sizeof(Float32));
                    break;
                }
                gCapChunk = tail % TB710FU_AUDIO_CHUNKS;
            }
            UInt32 avail = kChunkFrames - gCapFrames;
            UInt32 take = (frameCount - done < avail) ? (frameCount - done) : avail;
            const volatile int16_t *src = (const volatile int16_t *)(capBase + gCapChunk * TB710FU_AUDIO_CHUNK_BYTES)
                + gCapFrames * kChannels;
            for (UInt32 i = 0; i < take * kChannels; ++i)
                dst[done * kChannels + i] = (Float32)src[i] / 32768.0f;
            gCapFrames += take;
            done += take;
            if (gCapFrames == kChunkFrames) {
                // Keep the full cursor on refusal so that the next callback
                // retries the acknowledgement without replaying the period.
                if (!callScalar1(kTb710fuAudioFetchCapture, gCapChunk)) {
                    if (done < frameCount)
                        memset(dst + done * kChannels, 0, (frameCount - done) * kChannels * sizeof(Float32));
                    break;
                }
                gCapFrames = 0;
            }
        }
        return kAudioHardwareNoError;
    }

    if (opId != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareNoError;

    const Float32 *src = (const Float32 *)mainBuf;
    UInt32 done = 0;
    while (done < frameCount) {
        UInt32 space = kChunkFrames - gStagingFrames;
        UInt32 take = (frameCount - done < space) ? (frameCount - done) : space;
        volatile int16_t *dst = (volatile int16_t *)(gChunksBase + gStagingChunk * TB710FU_AUDIO_CHUNK_BYTES)
            + gStagingFrames * kChannels;
        for (UInt32 i = 0; i < take * kChannels; ++i) {
            Float32 s = src[done * kChannels + i];
            if (s > 1.0f) s = 1.0f;
            else if (s < -1.0f) s = -1.0f;
            dst[i] = (int16_t)lrintf(s * 32767.0f);
        }
        gStagingFrames += take;
        done += take;
        if (gStagingFrames == kChunkFrames) {
            callScalar1(kTb710fuAudioCommitPlayback, gStagingChunk);
            gStagingChunk = (gStagingChunk + 1u) % TB710FU_AUDIO_CHUNKS;
            gStagingFrames = 0;
        }
    }
    return kAudioHardwareNoError;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID obj, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *i)
{ (void)d; (void)obj; (void)c; (void)op; (void)n; (void)i; return kAudioHardwareNoError; }

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation,
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;

__attribute__((visibility("default")))
void *Tb710fuAudio_Create(CFAllocatorRef allocator, CFUUIDRef requestedTypeUUID)
{
    (void)allocator;
    if (!requestedTypeUUID || !CFEqual(requestedTypeUUID, kAudioServerPlugInTypeUUID)) return NULL;
    return &gDriverInterfacePtr;
}
