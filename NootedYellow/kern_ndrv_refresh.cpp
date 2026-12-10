#include "kern_ndrv_refresh.hpp"
#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/sched_prim.h>
#include <sys/sysctl.h>

void nyIopFramebuffer(IOService *fb);
void nyIopVblank(IOService *fb);
void nyIopNdrvKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size);
bool nyIopPlatformFunction(IOService *fb, const OSSymbol *fn, void *p1, void *p2, void *p3, void *p4, IOReturn *ret);
void nyIopAgdcKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size);
void nyIopSurfaceKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size);

// V399: the hardware cursor WindowServer drives (V353) is handed to the
// Looking Glass host, as Windows hands it to an indirect display driver
// (IddCxMonitorSetupHardwareCursor): position and image land in memory the
// host maps from the NYCursor service, and a waiting host thread wakes on each
// change instead of polling.
struct NYCursorShared {
    volatile uint32_t seq; // odd while an update is being written
    int32_t x, y;          // top-left of the image, framebuffer pixels
    uint32_t visible;
    uint32_t shapeSerial;  // changes with the image
    uint32_t width, height, hotX, hotY;
    uint32_t pixels[256 * 256]; // premultiplied ARGB, width x height
};

class NYCursor : public IOService {
    OSDeclareDefaultStructors(NYCursor);

public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
        IOUserClient **handler) override;
};

class NYCursorUserClient : public IOUserClient {
    OSDeclareDefaultStructors(NYCursorUserClient);

public:
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
        OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn clientClose() override;
};

OSDefineMetaClassAndStructors(NYCursor, IOService);
OSDefineMetaClassAndStructors(NYCursorUserClient, IOUserClient);

namespace {
IOBufferMemoryDescriptor *cursorMemory;
NYCursorShared *cursorShared;
IOSimpleLock *cursorLock;
int cursorEvent; // wait channel
// The surface WindowServer last presented (IOPresentment transactions):
// (seq << 32) | IOSurface ID, for a capture that copies it itself.
_Atomic(uint64_t) presented;
int presentEvent;
} // namespace

void nyNdrvPublishPresented(uint32_t surfaceID) {
    uint64_t old = presented;
    presented = ((old >> 32) + 1) << 32 | surfaceID;
    thread_wakeup(&presentEvent);
}

IOReturn NYCursor::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
    IOUserClient **handler) {
    auto *client = OSTypeAlloc(NYCursorUserClient);
    if (!client || !client->initWithTask(owningTask, securityID, type, properties) || !client->attach(this) ||
        !client->start(this)) {
        if (client) {
            client->detach(this);
            client->release();
        }
        return kIOReturnNoResources;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// selector 0: wait(last seq, timeout ms) -> seq. Returns at once when seq is
// already past last, else when it changes or the timeout passes.
// selector 1: waitPresented(last seq, timeout ms) -> seq, IOSurface ID of
// the surface WindowServer last presented; as selector 0.
IOReturn NYCursorUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *, OSObject *, void *) {
    if (selector == 1 && args->scalarInputCount == 2 && args->scalarOutputCount == 2) {
        uint64_t deadline;
        clock_interval_to_deadline(static_cast<uint32_t>(min(args->scalarInput[1], 1000ULL)), kMillisecondScale,
            &deadline);
        assert_wait_deadline(&presentEvent, THREAD_ABORTSAFE, deadline);
        if ((presented >> 32) != args->scalarInput[0]) thread_wakeup(&presentEvent);
        thread_block(THREAD_CONTINUE_NULL);
        uint64_t p = presented;
        args->scalarOutput[0] = p >> 32;
        args->scalarOutput[1] = static_cast<uint32_t>(p);
        return kIOReturnSuccess;
    }
    if (selector != 0 || !cursorShared || args->scalarInputCount != 2 || args->scalarOutputCount != 1)
        return kIOReturnBadArgument;
    uint64_t deadline;
    clock_interval_to_deadline(static_cast<uint32_t>(min(args->scalarInput[1], 1000ULL)), kMillisecondScale, &deadline);
    assert_wait_deadline(&cursorEvent, THREAD_ABORTSAFE, deadline);
    // a change between the caller's read and assert_wait must not be lost
    if (cursorShared->seq != static_cast<uint32_t>(args->scalarInput[0]))
        thread_wakeup(&cursorEvent);
    thread_block(THREAD_CONTINUE_NULL);
    args->scalarOutput[0] = cursorShared->seq;
    return kIOReturnSuccess;
}

IOReturn NYCursorUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (type != 0 || !cursorMemory)
        return kIOReturnBadArgument;
    cursorMemory->retain();
    *memory = cursorMemory;
    *options = kIOMapReadOnly;
    return kIOReturnSuccess;
}

IOReturn NYCursorUserClient::clientClose() {
    terminate();
    return kIOReturnSuccess;
}

namespace {
const char *ndrvPaths[] {"/System/Library/Extensions/IONDRVSupport.kext/IONDRVSupport"};
const char *iofbPaths[] {"/System/Library/Extensions/IOGraphicsFamily.kext/IOGraphicsFamily"};
const char *agdcPaths[] {"/System/Library/Extensions/AppleGraphicsControl.kext/Contents/PlugIns/"
                         "AppleGraphicsDeviceControl.kext/Contents/MacOS/AppleGraphicsDeviceControl"};
const char *surfacePaths[] {"/System/Library/Extensions/IOSurface.kext/Contents/MacOS/IOSurface"};
KernelPatcher::KextInfo kexts[] {
    {"com.apple.iokit.IOGraphicsFamily", iofbPaths, arrsize(iofbPaths), {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {"com.apple.iokit.IONDRVSupport", ndrvPaths, arrsize(ndrvPaths), {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {"com.apple.AppleGraphicsDeviceControl", agdcPaths, arrsize(agdcPaths), {true}, {}, KernelPatcher::KextInfo::Unloaded},
    {"com.apple.iokit.IOSurface", surfacePaths, arrsize(surfacePaths), {true}, {}, KernelPatcher::KextInfo::Unloaded},
};

// Display refresh; boot-arg nyrefresh=<Hz> (24-240), default 120: at 144 Hz a
// ~6 ms WindowServer update misses the 6.94 ms budget and settles at 72 fps.
uint32_t kRefreshHz = 120;
volatile uint64_t kPeriodNs = 1000000000ULL / 120; // the current mode's period
constexpr size_t kRefreshRateOffset = 8; // IODisplayModeInformation::refreshRate (16.16)
constexpr size_t kShmemOffset = 0x90;    // IOFramebuffer's StdFBShmem_t (see handleVBL)
constexpr size_t kVblTimeOffset = 0x40;  // StdFBShmem_t::vblTime
constexpr size_t kVblDeltaOffset = 0x48; // StdFBShmem_t::vblDelta

using GetInfo = int (*)(void *, int32_t, void *);
GetInfo orgGetInfo;
using CallPlatformFunction = IOReturn (*)(IOService *, const OSSymbol *, bool, void *, void *, void *, void *);
CallPlatformFunction orgCallPlatformFunction;
IOReturn wrapCallPlatformFunction(IOService *that, const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) {
    IOReturn ret;
    if (nyIopPlatformFunction(that, fn, p1, p2, p3, p4, &ret)) return ret;
    return orgCallPlatformFunction(that, fn, wait, p1, p2, p3, p4);
}
using HandleVBL = void (*)(IOService *, void *);
HandleVBL handleVBL;

int wrapGetInfo(void *that, int32_t mode, void *info) {
    const int result = orgGetInfo(that, mode, info);
    if (!result && info) {
        auto &rate = *reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(info) + kRefreshRateOffset);
        if (!rate) rate = kRefreshHz << 16;
    }
    return result;
}

// V353: the firmware framebuffer has no cursor plane, so WindowServer draws the
// cursor into every frame and recomposites the whole display on each mouse
// move. Claim a hardware cursor that draws nothing: the Looking Glass client
// renders the cursor itself from the shape and position the guest host sends.
constexpr uint32_t kHardwareCursorAttribute = 'crsr';
constexpr size_t kHaveHardwareCursorOffset = 0x19e; // IOFramebuffer: crsr attribute cached by open()
bool hardwareCursor;
using GetAttribute = IOReturn (*)(void *, uint32_t, uintptr_t *);
GetAttribute orgGetAttribute;
IOReturn (*orgSetCursorImage)(void *, void *);
IOReturn (*orgSetCursorState)(void *, int32_t, int32_t, bool);

IOReturn wrapGetAttribute(void *that, uint32_t attribute, uintptr_t *value) {
    if (attribute == kHardwareCursorAttribute && value) {
        *value = 1;
        return kIOReturnSuccess;
    }
    return orgGetAttribute(that, attribute, value);
}

using ConvertCursorImage = bool (*)(void *, void *, IOHardwareCursorDescriptor *, IOHardwareCursorInfo *);
ConvertCursorImage convertCursorImage;

// Writers (cursor state and image) publish under one seqlock.
template <typename F> void publishCursor(F update) {
    if (!cursorShared) return;
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(cursorLock);
    cursorShared->seq++;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    update(*cursorShared);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    cursorShared->seq++;
    IOSimpleLockUnlockEnableInterrupt(cursorLock, state);
    thread_wakeup(&cursorEvent);
}

IOReturn wrapSetCursorImage(void *that, void *image) {
    static uint32_t staging[256 * 256];
    if (!cursorShared || !convertCursorImage) return kIOReturnSuccess;
    IOHardwareCursorDescriptor desc {};
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.height = desc.width = 256;
    desc.bitDepth = 32;
    IOHardwareCursorInfo info {};
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = reinterpret_cast<UInt8 *>(staging);
    if (!convertCursorImage(that, image, &desc, &info) || !info.cursorWidth || !info.cursorHeight ||
        info.cursorWidth > 256 || info.cursorHeight > 256)
        return kIOReturnSuccess;
    publishCursor([&](NYCursorShared &c) {
        c.width = info.cursorWidth;
        c.height = info.cursorHeight;
        c.hotX = info.cursorHotSpotX;
        c.hotY = info.cursorHotSpotY;
        memcpy(c.pixels, staging, info.cursorWidth * info.cursorHeight * 4);
        c.shapeSerial++;
    });
    return kIOReturnSuccess;
}

IOReturn wrapSetCursorState(void *, int32_t x, int32_t y, bool visible) {
    publishCursor([&](NYCursorShared &c) {
        c.x = x;
        c.y = y;
        c.visible = visible;
    });
    return kIOReturnSuccess;
}

void publishCursorService() {
    if (cursorMemory) return;
    cursorLock = IOSimpleLockAlloc();
    cursorMemory = IOBufferMemoryDescriptor::withOptions(kIOMemoryKernelUserShared | kIODirectionInOut,
        round_page(sizeof(NYCursorShared)), PAGE_SIZE);
    auto *service = OSTypeAlloc(NYCursor);
    if (!cursorLock || !cursorMemory || !service || !service->init() ||
        !service->attach(IOService::getResourceService())) {
        SYSLOG("nyellow", "V399: cursor service failed");
        OSSafeReleaseNULL(service);
        OSSafeReleaseNULL(cursorMemory);
        return;
    }
    bzero(cursorMemory->getBytesNoCopy(), cursorMemory->getLength());
    cursorShared = static_cast<NYCursorShared *>(cursorMemory->getBytesNoCopy());
    service->registerService();
    SYSLOG("nyellow", "V399: published the NYCursor service");
}

// The firmware framebuffer has no vblank interrupt, so drive IOFramebuffer's
// vblank handler from a timer: it stamps vblTime/vblDelta in the shared
// cursor memory that CoreDisplay paces WindowServer and the display link by.
struct Vblank {
    IOService *fb;
    IOTimerEventSource *timer;
    uint64_t next;
};

void vblankFire(Vblank *v) {
    handleVBL(v->fb, nullptr);
    nyIopVblank(v->fb);
    uint64_t now = mach_absolute_time(), period;
    nanoseconds_to_absolutetime(kPeriodNs, &period);
    // handleVBL stamps the wakeup time and its distance to the previous one,
    // timer jitter included; a display's vblank is an exact grid.
    if (auto *shmem = getMember<uint8_t *>(v->fb, kShmemOffset)) {
        getMember<uint64_t>(shmem, kVblTimeOffset) = v->next;
        getMember<uint64_t>(shmem, kVblDeltaOffset) = period;
    }
    v->next += period;
    if (v->next <= now) v->next = now + period - (now - v->next) % period;
    // Default timer leeway lets it fire up to ~1 ms late, which shows as
    // vblank jitter and a stretched period (vblDelta is measured).
    uint64_t leeway;
    nanoseconds_to_absolutetime(20000, &leeway);
    v->timer->wakeAtTime(kIOTimeOptionsWithLeeway, v->next, leeway);
}

bool startVblank(void *, void *, IOService *fb, IONotifier *) {
    nyIopFramebuffer(fb);
    // Built by the first WindowServer, before the 144 Hz mode info above was in
    // place; the next WindowServer reuses it unless it is gone.
    fb->removeProperty("IOFBConfig");
    // open() ran at boot, before the cursor hooks; the next WindowServer's
    // cursor setup reads what it cached.
    if (hardwareCursor) {
        getMember<uint8_t>(fb, kHaveHardwareCursorOffset) = 1;
        publishCursorService();
    }
    // OpenCore injects us early (ICL boots): the framebuffer has no work loop
    // yet when it is first published. handleVBL is interrupt-safe; run the
    // timer on our own loop then.
    static IOWorkLoop *ownLoop;
    auto *wl = fb->getWorkLoop();
    if (!wl) {
        if (!ownLoop) ownLoop = IOWorkLoop::workLoop();
        wl = ownLoop;
    }
    if (!handleVBL || !wl) {
        SYSLOG("nyellow", "V351: no vblank for %s (handler %d, loop %d)", fb->getName(), handleVBL != nullptr, wl != nullptr);
        return true;
    }
    auto *v = new Vblank {fb, nullptr, mach_absolute_time()};
    v->timer = IOTimerEventSource::timerEventSource(fb, [](OSObject *, IOTimerEventSource *t) {
        // owner is the framebuffer; the state rides in the timer's refCon.
        vblankFire(static_cast<Vblank *>(t->getRefcon()));
    });
    if (!v->timer || wl->addEventSource(v->timer) != kIOReturnSuccess) {
        SYSLOG("nyellow", "V351: vblank timer for %s failed", fb->getName());
        return true;
    }
    v->timer->setRefcon(v);
    v->timer->setTimeoutUS(1);
    SYSLOG("nyellow", "V351: %u Hz vblank for %s", kRefreshHz, fb->getName());
    return true;
}

// V406: display modes. The firmware framebuffer driver (IOBootNDRV) offers
// one mode, the one the firmware set. The display is QEMU's virtio-vga or std VGA, whose
// Bochs VBE ("DISPI") registers set any resolution that fits its VRAM, and
// the refresh rate is our vblank timer's: offer a mode list (resolutions x
// 60/120/144 Hz, plus nyrefresh) and switch on cscSwitchMode. Mode 100 stays
// the boot resolution at the default rate (WindowServer's saved config).
// IOBootNDRV fields (IOGraphics IONDRVFramebuffer.cpp; offsets per Tahoe's doStatus).
constexpr size_t kNdrvVramDesc = 0x10, kNdrvRowBytes = 0x18, kNdrvWidth = 0x1c, kNdrvHeight = 0x20, kNdrvBpp = 0x24;
constexpr uint32_t kBootMode = 100;
constexpr int32_t kModeFirst = -2, kModeNoMore = -3, kModeInvalid = -1; // kDisplayModeID*
constexpr uint32_t kCscSwitchMode = 10, kCscGetCurMode = 10, kCscGetModeTiming = 13, kCscGetNextResolution = 17,
    kCscGetVideoParameters = 18;
constexpr uint16_t kDepth32 = 0x80; // kDepthMode1

struct SwitchInfo { uint16_t mode; uint32_t data; uint16_t page; uintptr_t baseAddr, reserved; };
struct TimingInfo { uint32_t mode; uintptr_t reserved; uint32_t format, data, flags; };
struct ResolutionInfo { int32_t previous, id; uint32_t width, height, refresh; uint16_t maxDepth; uint32_t flags; uintptr_t reserved; };
struct VideoParams { uint32_t id; uint16_t depth; uint8_t *block; uint32_t pages, deviceType, depthFlags; };
static_assert(offsetof(SwitchInfo, baseAddr) == 0x10 && offsetof(TimingInfo, format) == 0x10 &&
    offsetof(TimingInfo, flags) == 0x18 && offsetof(ResolutionInfo, refresh) == 0x10 &&
    offsetof(ResolutionInfo, maxDepth) == 0x14 && offsetof(VideoParams, block) == 8, "NDRV record layout");

struct DisplayMode { uint32_t id, width, height, hz; };
DisplayMode modes[48];
uint32_t modeCount, currentMode; // index into modes
volatile uint16_t *dispi;          // DISPI registers (BAR2 + 0x500)
IOMemoryMap *dispiMap;
uint64_t vramBytes;                // BAR0 (the boot framebuffer starts at its base)

enum : uint16_t { kDispiId, kDispiXres, kDispiYres, kDispiBpp, kDispiEnable, kDispiBank, kDispiVirtWidth,
    kDispiVirtHeight, kDispiXOffset, kDispiYOffset, kDispiVram64k };

using DoStatus = IOReturn (*)(void *, uint32_t, void *);
DoStatus orgDoStatus;
// IOBootNDRV::doControl is inlined into doDriverIO (Tahoe): hook that one.
using DoDriverIO = IOReturn (*)(void *, uint32_t, void *, uint32_t, uint32_t);
DoDriverIO orgDoDriverIO;
constexpr uint32_t kNdrvControlCommand = 128 + 4; // kIONDRVControlCommand
constexpr size_t kPbCsCode = 0x1a, kPbCsParam = 0x20; // CntrlParam

IOReturn switchMode(void *that, void *params);
IOReturn wrapDoDriverIO(void *that, uint32_t id, void *contents, uint32_t command, uint32_t kind) {
    if (command == kNdrvControlCommand && contents && getMember<uint16_t>(contents, kPbCsCode) == kCscSwitchMode)
        return switchMode(that, getMember<void *>(contents, kPbCsParam));
    return orgDoDriverIO(that, id, contents, command, kind);
}

// Map the DISPI registers (BAR2 + 0x500, both devices); BAR0 is the VRAM.
void setupDispi() {
    IOPCIDevice *pci = nullptr;
    if (auto *it = IOService::getMatchingServices(IOService::serviceMatching("IOPCIDevice"))) {
        while (auto *d = OSDynamicCast(IOPCIDevice, it->getNextObject()))
            // virtio-vga (VRAM fixed at 8 MiB) or QEMU's std VGA (vgamem_mb)
            if (d->configRead32(kIOPCIConfigVendorID) == 0x10501AF4 || d->configRead32(kIOPCIConfigVendorID) == 0x11111234) {
                pci = d;
                break;
            }
        if (pci) pci->retain();
        it->release();
    }
    if (!pci) {
        SYSLOG("nyellow", "V406: no virtio-vga or std VGA, refresh modes only");
        return;
    }
    IODeviceMemory *regs = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    IODeviceMemory *vram = pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (regs && vram && regs->getLength() >= 0x600) dispiMap = regs->map(kIOMapInhibitCache);
    pci->release(); // the display device stays registered
    if (!dispiMap) return;
    auto *r = reinterpret_cast<volatile uint16_t *>(dispiMap->getVirtualAddress() + 0x500);
    const uint16_t id = r[kDispiId];
    if ((id & 0xFFF0) != 0xB0C0) {
        SYSLOG("nyellow", "V406: no DISPI (id %04x)", id);
        OSSafeReleaseNULL(dispiMap);
        return;
    }
    vramBytes = vram->getLength();
    dispi = r;
    SYSLOG("nyellow", "V406: DISPI %04x, VRAM %llu KiB (%u x 64K)", id, vramBytes >> 10, r[kDispiVram64k]);
}

void buildModes(void *ndrv) {
    if (modeCount) return;
    setupDispi();
    const uint32_t bootW = getMember<uint32_t>(ndrv, kNdrvWidth), bootH = getMember<uint32_t>(ndrv, kNdrvHeight);
    modes[modeCount++] = {kBootMode, bootW, bootH, kRefreshHz};
    // Without DISPI (or with a non-32-bit boot mode) only the rate changes.
    const bool resize = dispi && getMember<uint32_t>(ndrv, kNdrvBpp) == 32;
    static const uint16_t sizes[][2] {{1280, 720}, {1280, 800}, {1440, 900}, {1600, 900}, {1680, 1050}, {1920, 1080},
        {1920, 1200}, {2048, 1152}, {2560, 1440}, {2560, 1600}, {3008, 1692}, {3200, 1800}, {3840, 2160}};
    static const uint32_t rates[] {60, 120, 144};
    for (size_t r = 0; r < arrsize(sizes); r++) {
        const uint32_t w = sizes[r][0], h = sizes[r][1];
        const bool boot = w == bootW && h == bootH;
        if (!boot && (!resize || static_cast<uint64_t>(w) * 4 * h > vramBytes)) continue;
        for (size_t k = 0; k < arrsize(rates) && modeCount < arrsize(modes); k++)
            if (!boot || rates[k] != kRefreshHz)
                modes[modeCount++] = {static_cast<uint32_t>(0x1000 + r * 16 + k), w, h, rates[k]};
    }
    if (!resize) // the boot resolution may be outside the table
        for (uint32_t k = 0; k < arrsize(rates); k++)
            if (rates[k] != kRefreshHz && modeCount < arrsize(modes))
                modes[modeCount++] = {0x1F00 + k, bootW, bootH, rates[k]};
    SYSLOG("nyellow", "V406: %u display modes (boot %ux%u, resize %d, VRAM %llu KiB)", modeCount, bootW, bootH, resize,
        vramBytes >> 10);
}

const DisplayMode *findMode(uint32_t id) {
    for (uint32_t i = 0; i < modeCount; i++)
        if (modes[i].id == id) return &modes[i];
    return nullptr;
}

uintptr_t vramBase(void *ndrv) {
    auto *desc = getMember<IOMemoryDescriptor *>(ndrv, kNdrvVramDesc);
    return desc ? static_cast<uintptr_t>(desc->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone)) | 1 : 0;
}

IOReturn wrapDoStatus(void *that, uint32_t code, void *params) {
    buildModes(that);
    const DisplayMode &cur = modes[currentMode];
    switch (code) {
    case kCscGetCurMode: {
        auto *s = static_cast<SwitchInfo *>(params);
        s->data = cur.id;
        s->mode = kDepth32;
        s->page = 1;
        s->baseAddr = vramBase(that);
        return kIOReturnSuccess;
    }
    case kCscGetNextResolution: {
        auto *r = static_cast<ResolutionInfo *>(params);
        uint32_t next = ~0U;
        if (r->previous == kModeFirst || r->previous == 0)
            next = 0;
        else
            for (uint32_t i = 0; i < modeCount; i++)
                if (modes[i].id == static_cast<uint32_t>(r->previous)) next = i + 1;
        if (next == ~0U) {
            r->id = kModeInvalid;
            return kIOReturnBadArgument;
        }
        if (next >= modeCount) {
            r->id = kModeNoMore;
            return kIOReturnSuccess;
        }
        r->id = static_cast<int32_t>(modes[next].id);
        r->maxDepth = kDepth32;
        r->width = modes[next].width;
        r->height = modes[next].height;
        r->refresh = modes[next].hz << 16;
        return kIOReturnSuccess;
    }
    case kCscGetVideoParameters: {
        auto *v = static_cast<VideoParams *>(params);
        const DisplayMode *m = findMode(v->id);
        if (!m || v->depth != kDepth32) return kIOReturnBadArgument;
        // IOBootNDRV fills the VPBlock from its fields; answer for this mode.
        const uint32_t w = getMember<uint32_t>(that, kNdrvWidth), h = getMember<uint32_t>(that, kNdrvHeight),
                       rb = getMember<uint32_t>(that, kNdrvRowBytes);
        const bool same = m->width == w && m->height == h;
        getMember<uint32_t>(that, kNdrvWidth) = m->width;
        getMember<uint32_t>(that, kNdrvHeight) = m->height;
        if (!same) getMember<uint32_t>(that, kNdrvRowBytes) = m->width * 4;
        const uint32_t id = v->id;
        v->id = kBootMode;
        const IOReturn ret = orgDoStatus(that, code, params);
        v->id = id;
        getMember<uint32_t>(that, kNdrvWidth) = w;
        getMember<uint32_t>(that, kNdrvHeight) = h;
        getMember<uint32_t>(that, kNdrvRowBytes) = rb;
        return ret;
    }
    case kCscGetModeTiming: {
        auto *t = static_cast<TimingInfo *>(params);
        const DisplayMode *m = findMode(t->mode);
        if (!m) return kIOReturnBadArgument;
        t->format = 'decl'; // kDeclROMtables
        t->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | (m->id == kBootMode ? kDisplayModeDefaultFlag : 0);
        return kIOReturnSuccess;
    }
    default:
        return orgDoStatus(that, code, params);
    }
}

void dispiWrite(uint16_t index, uint16_t value) { dispi[index] = value; }

IOReturn (*orgSetDisplayMode)(void *, int32_t, int32_t);
IOReturn wrapSetDisplayMode(void *that, int32_t mode, int32_t depth) {
    const IOReturn ret = orgSetDisplayMode(that, mode, depth);
    SYSLOG("nyellow", "V406: setDisplayMode(%x, %d) = %x", mode, depth, ret);
    return ret;
}

IOReturn switchMode(void *that, void *params) {
    buildModes(that);
    auto *s = static_cast<SwitchInfo *>(params);
    const DisplayMode *m = findMode(s->data);
    if (!m || s->mode != kDepth32) {
        SYSLOG("nyellow", "V406: cscSwitchMode %x depth %x refused", s->data, s->mode);
        return kIOReturnBadArgument;
    }
    const uint32_t w = getMember<uint32_t>(that, kNdrvWidth), h = getMember<uint32_t>(that, kNdrvHeight);
    if (m->width != w || m->height != h) {
        if (!dispi) return kIOReturnUnsupportedMode;
        dispiWrite(kDispiEnable, 0);
        dispiWrite(kDispiBpp, 32);
        dispiWrite(kDispiXres, static_cast<uint16_t>(m->width));
        dispiWrite(kDispiYres, static_cast<uint16_t>(m->height));
        dispiWrite(kDispiBank, 0);
        dispiWrite(kDispiVirtWidth, static_cast<uint16_t>(m->width));
        dispiWrite(kDispiVirtHeight, static_cast<uint16_t>(m->height));
        dispiWrite(kDispiXOffset, 0);
        dispiWrite(kDispiYOffset, 0);
        dispiWrite(kDispiEnable, 0x41); // enabled, linear framebuffer
        if (dispi[kDispiXres] != m->width || dispi[kDispiYres] != m->height) {
            SYSLOG("nyellow", "V406: DISPI refused %ux%u", m->width, m->height);
            return kIOReturnUnsupportedMode;
        }
        getMember<uint32_t>(that, kNdrvWidth) = m->width;
        getMember<uint32_t>(that, kNdrvHeight) = m->height;
        getMember<uint32_t>(that, kNdrvRowBytes) = m->width * 4;
    }
    kPeriodNs = 1000000000ULL / m->hz;
    currentMode = static_cast<uint32_t>(m - modes);
    s->baseAddr = vramBase(that);
    SYSLOG("nyellow", "V406: mode %x %ux%u %u Hz", m->id, m->width, m->height, m->hz);
    return kIOReturnSuccess;
}

bool ndrvRouted, graphicsSeen;

// IOGraphicsFamily (vblank handler) and IONDRVSupport (mode info) come in
// either order; start the vblank once both are in.
void maybeStart() {
    if (graphicsSeen && ndrvRouted)
        IOService::addMatchingNotification(gIOFirstPublishNotification, IOService::serviceMatching("IONDRVFramebuffer"),
            startVblank, nullptr);
}
} // namespace

uint64_t nyNdrvPeriodNs() { return kPeriodNs; }

void NDRVRefresh::init() {
    uint32_t hz = 0;
    if (PE_parse_boot_argn("nyrefresh", &hz, sizeof(hz)) && hz >= 24 && hz <= 240) {
        kRefreshHz = hz;
        kPeriodNs = 1000000000ULL / hz;
    }
    lilu.onKextLoadForce(kexts, arrsize(kexts));
}

bool NDRVRefresh::processKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    if (index == kexts[0].loadIndex) {
        handleVBL = p.solveSymbol<HandleVBL>(index, "__ZN13IOFramebuffer9handleVBLEPS_Pv", address, size);
        p.clearError();
        convertCursorImage = p.solveSymbol<ConvertCursorImage>(index,
            "__ZN13IOFramebuffer18convertCursorImageEPvP26IOHardwareCursorDescriptorP20IOHardwareCursorInfo", address, size);
        p.clearError();
        SYSLOG("nyellow", "V399: cursor image converter %d", convertCursorImage != nullptr);
        SYSLOG("nyellow", "V351: vblank handler %d", handleVBL != nullptr);
        KernelPatcher::RouteRequest cpf {"__ZN13IOFramebuffer20callPlatformFunctionEPK8OSSymbolbPvS3_S3_S3_",
            wrapCallPlatformFunction, orgCallPlatformFunction};
        SYSLOG("nyellow", "IOP: framebuffer platform functions %d", p.routeMultiple(index, &cpf, 1, address, size));
        p.clearError();
        graphicsSeen = true;
        maybeStart();
        return true;
    }
    if (index == kexts[2].loadIndex) {
        nyIopAgdcKext(p, index, address, size);
        return true;
    }
    if (index == kexts[3].loadIndex) {
        nyIopSurfaceKext(p, index, address, size);
        return true;
    }
    if (index != kexts[1].loadIndex) return false;
    nyIopNdrvKext(p, index, address, size);
    KernelPatcher::RouteRequest route {"__ZN17IONDRVFramebuffer28getInformationForDisplayModeEiP24IODisplayModeInformation",
        wrapGetInfo, orgGetInfo};
    const bool ok = p.routeMultiple(index, &route, 1, address, size);
    p.clearError();
    SYSLOG("nyellow", "V351: NDRV modes report %u Hz: %d", kRefreshHz, ok);
    KernelPatcher::RouteRequest cursor[] {
        {"__ZN17IONDRVFramebuffer12getAttributeEjPm", wrapGetAttribute, orgGetAttribute},
        {"__ZN17IONDRVFramebuffer14setCursorImageEPv", wrapSetCursorImage, orgSetCursorImage},
        {"__ZN17IONDRVFramebuffer14setCursorStateEiib", wrapSetCursorState, orgSetCursorState},
    };
    hardwareCursor = p.routeMultiple(index, cursor, arrsize(cursor), address, size);
    SYSLOG("nyellow", "V353: NDRV hardware cursor: %d", hardwareCursor);
    p.clearError();
    KernelPatcher::RouteRequest ndrv[] {
        {"__ZN10IOBootNDRV8doStatusEjPv", wrapDoStatus, orgDoStatus},
        {"__ZN10IOBootNDRV10doDriverIOEjPvjj", wrapDoDriverIO, orgDoDriverIO},
        {"__ZN17IONDRVFramebuffer14setDisplayModeEii", wrapSetDisplayMode, orgSetDisplayMode},
    };
    SYSLOG("nyellow", "V406: NDRV display modes: %d", p.routeMultiple(index, ndrv, arrsize(ndrv), address, size));
    p.clearError();
    ndrvRouted = ok;
    maybeStart();
    return true;
}
