// IOPresentment display pipe for the IONDRV display (build/claude/iop/PLAN.md).
//
// CoreDisplay drives a display through IOPresentment when it finds a display
// pipe for it. IOPresentment.framework groups, per GPU PCI device, the
// IOAccelerator and an AppleGraphicsDeviceControl (AGDC) service; the AGDC
// lists the framebuffers (kAGDCGPUCapability) and describes each pipe, and the
// framebuffer's position in that list is the accelerator's pipe index
// (IOAccelDisplayPipeCreate -> IOAccelDisplayPipeUserClient2::setPipeIndex).
// Native Intel gets both from AppleIntelFramebufferController; the VF has
// neither, and the display is an IONDRV framebuffer on another PCI device.
//
// Here: the accelerator's display machine gets a pipe for the display
// framebuffer (IOAccelDisplayMachine::found_framebuffer, as it does at start
// for framebuffers under its own PCI device), and an AGDC nub under the VF
// answers what IOPresentment asks. Both come up once the accelerator, the
// display framebuffer and the AGDC symbols are there (before WindowServer
// starts: CoreDisplay reads the map once); boot-arg -nynoiop leaves them off.
// sysctl debug.nyiop reads 1 (pipe) | 2 (AGDC); writing those bits brings the
// parts up by hand.

#include <Headers/kern_api.hpp>
#include <Headers/kern_util.hpp>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <sys/sysctl.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <kern/thread_call.h>
#include "kern_vf_internal.hpp"

namespace {
// IOGraphicsAccelerator2 / IOAccelDisplayMachine (IOAcceleratorFamily2, 25G332).
constexpr size_t kAccelDisplayMachine = 0x378;  // IOAccelDisplayMachine *
constexpr size_t kAccelMaxPipes = 0xcb0;        // found_framebuffer's bound
constexpr size_t kMachinePipes = 0x88;          // IOAccelDisplayPipe *[]
constexpr size_t kMachinePipeCount = 0x108;
constexpr size_t kMachineFoundFramebuffer = 0x8d8; // vtable: bool (IOFramebuffer *)
constexpr size_t kPipeFramebuffer = 0x98;       // IOAccelDisplayPipe::getFramebuffer()

// AppleGraphicsDeviceControl (com.apple.AppleGraphicsDeviceControl 8.1.12).
// Abstract: vendors override vendor_doDeviceAttribute (the
// IOExternalMethodArguments variant, vtable 0x850, pure in the base); the base
// validates sizes, forwards user-client and kernel requests there and turns
// returned kernel pointers into registry IDs for user space.
constexpr size_t kAgdcSize = 0x110;
constexpr size_t kAgdcVtableSize = 0x8b8;    // __ZTV26AppleGraphicsDeviceControl incl. 0x10 header
constexpr size_t kAgdcVendorAttribute = 0x850;

void *iopAccel;
IOService *iopDisplayFb, *iopVfFb; // the IONDRV display, and the VF's own (pipe 0)
bool iopPipeAdded;
IOService *iopAgdc;

using AgdcNew = void *(*)(size_t);
using AgdcCtor = void (*)(void *, const OSMetaClass *);
AgdcNew agdcNew;
AgdcCtor agdcCtor;
const OSMetaClass *agdcMeta;
const uint8_t *agdcVtable;
uint8_t agdcClone[kAgdcVtableSize];

using NdrvCurrentMode = IOReturn (*)(IOService *, IODisplayModeID *, IOIndex *);
using NdrvPixelInfo = IOReturn (*)(IOService *, IODisplayModeID, IOIndex, IOPixelAperture, IOPixelInformation *);
NdrvCurrentMode ndrvCurrentMode;
NdrvPixelInfo ndrvPixelInfo;
using SignalVbl = void (*)(void *pipe, void *);
using SignalEvents = void (*)(void *machine);
SignalEvents signalEvents;
SignalVbl signalVbl;

template <typename T>
T &at(void *p, size_t offset) {
    return *reinterpret_cast<T *>(static_cast<uint8_t *>(p) + offset);
}

// Framebuffers in pipe order: the display machine's pipes, as AGDC must list them.
uint32_t pipeFramebuffers(IOService **out, uint32_t max) {
    auto *dm = iopAccel ? at<void *>(iopAccel, kAccelDisplayMachine) : nullptr;
    if (!dm) return 0;
    uint32_t n = min(at<uint32_t>(dm, kMachinePipeCount), max);
    for (uint32_t i = 0; i < n; i++) {
        auto *pipe = at<uint8_t *>(dm, kMachinePipes + i * 8);
        out[i] = pipe ? at<IOService *>(pipe, kPipeFramebuffer) : nullptr;
    }
    return n;
}

void addPipe() {
    if (iopPipeAdded || !iopAccel || !iopDisplayFb) {
        SYSLOG("nyellow", "IOP: no pipe: added %d accel %p fb %p", iopPipeAdded, iopAccel, iopDisplayFb);
        return;
    }
    auto *dm = at<OSObject *>(iopAccel, kAccelDisplayMachine);
    if (!dm) return;
    uint32_t before = at<uint32_t>(dm, kMachinePipeCount);
    uint32_t max = at<uint32_t>(iopAccel, kAccelMaxPipes);
    auto found = reinterpret_cast<bool (*)(OSObject *, IOService *)>(
        (*reinterpret_cast<void ***>(dm))[kMachineFoundFramebuffer / 8]);
    bool ok = found(dm, iopDisplayFb);
    iopPipeAdded = ok;
    SYSLOG("nyellow", "IOP: %s found_framebuffer(%s) = %d, pipes %u -> %u (max %u)",
        dm->getMetaClass()->getClassName(), iopDisplayFb->getName(), ok, before, at<uint32_t>(dm, kMachinePipeCount), max);
}

// --- AGDC ----------------------------------------------------------------

// WindowServer presents through the display pipe (IOPresentment transactions)
// when the AGDC answers carry the timing and the colour stages below; the
// presented surfaces go to the Looking Glass host. QEMU's own display then
// stays as it was (nothing writes the firmware framebuffer). debug.nyiopep or
// boot-arg nyiopep=0 turns it off; WindowServer reads it at its start.
int iopEndPoint = 1;
SYSCTL_INT(_debug, OID_AUTO, nyiopep, CTLFLAG_RW | CTLFLAG_LOCKED, &iopEndPoint, 0, "");

struct VendorInfo { // kAGDCVendorInfo (1), 0x2c
    uint32_t version;
    char name[0x20];
    uint16_t vendor;
    uint16_t pad;
    uint32_t type; // IOPresentment: 1 (vendor checked) or 2
};
static_assert(sizeof(VendorInfo) == 0x2c);

IOReturn agdcVendorAttribute(IOService *that, uint32_t attr, uint64_t *in, uint64_t inSize, uint64_t *out,
    uint64_t *outSize, void *) {
    if (that != iopAgdc) return kIOReturnUnsupported;
    if (attr == 0x2001) return kIOReturnUnsupported; // the base's own notification, nothing to do
    auto *o = reinterpret_cast<uint8_t *>(out);
    size_t have = outSize ? *outSize : 0;
    switch (attr) {
        case 1: { // kAGDCVendorInfo, as AppleIntelFramebufferController answers it
            if (!o || have < sizeof(VendorInfo)) return kIOReturnBadArgument;
            auto *v = reinterpret_cast<VendorInfo *>(o);
            bzero(v, sizeof(*v));
            v->version = 0x10000;
            strlcpy(v->name, "AppleIntelFramebufferController", sizeof(v->name));
            v->vendor = 0x106b;
            v->type = 1;
            *outSize = sizeof(VendorInfo);
            return kIOReturnSuccess;
        }
        case 0x980: { // kAGDCGPUCapability (AGDCGPUCapability_t, 0xdc)
            if (!o || have < 0xdc) return kIOReturnBadArgument;
            bzero(o, 0xdc);
            IOService *fbs[20];
            uint32_t n = pipeFramebuffers(fbs, 20);
            uint64_t ports = 0;
            for (uint32_t i = 0; i < n; i++) ports |= 2ULL << i;
            at<uint64_t>(o, 0x00) = ports;
            at<uint64_t>(o, 0x28) = 0x300000002ULL;
            at<uint32_t>(o, 0x30) = n;
            at<void *>(o, 0x34) = iopAgdc->getProvider(); // the GPU PCI device
            for (uint32_t i = 0; i < n; i++) at<void *>(o, 0x3c + i * 8) = fbs[i];
            *outSize = 0xdc;
            return kIOReturnSuccess;
        }
        case 0x921: { // GetLinkConfig (AGDCLinkConfig_t, 0xb0): online, external, no link to train
            if (!o || have < 0xb0 || !in || inSize < 4) return kIOReturnBadArgument;
            uint32_t fb = *reinterpret_cast<uint32_t *>(in);
            bzero(o, 0xb0);
            at<uint32_t>(o, 0x00) = fb;
            at<uint32_t>(o, 0x04) = 0xffffffff;
            at<uint64_t>(o, 0x08) = 1 | 8;
            at<uint32_t>(o, 0xac) = 1;
            // The current timing: IOPresentment's end point is its active
            // size, and CoreDisplay commits no transaction to a 0x0 end point
            // ("Invalid end point size"). Blanking as CVT reduced blanking;
            // the rate is the vblank timer's.
            IOService *fbs[20];
            uint32_t n = pipeFramebuffers(fbs, 20);
            IOService *svc = !iopEndPoint ? nullptr : fb < n && fbs[fb] ? fbs[fb] : iopDisplayFb;
            IODisplayModeID mode = 0;
            IOIndex depth = 0;
            IOPixelInformation info {};
            if (svc && ndrvCurrentMode && ndrvPixelInfo && ndrvCurrentMode(svc, &mode, &depth) == kIOReturnSuccess &&
                ndrvPixelInfo(svc, mode, depth, kIOFBSystemAperture, &info) == kIOReturnSuccess && info.activeWidth &&
                info.activeHeight) {
                const uint32_t hBlank = 160, vBlank = max(info.activeHeight / 40, 8U);
                const uint64_t clock = static_cast<uint64_t>(info.activeWidth + hBlank) * (info.activeHeight + vBlank) *
                                       (1000000000ULL / max(nyNdrvPeriodNs(), 1ULL));
                at<uint64_t>(o, 0x2c) = clock; // pixel clock, min, max (Hz)
                at<uint64_t>(o, 0x34) = clock;
                at<uint64_t>(o, 0x3c) = clock;
                at<uint32_t>(o, 0x44) = info.activeWidth;
                at<uint32_t>(o, 0x48) = hBlank;
                at<uint32_t>(o, 0x4c) = 48;
                at<uint32_t>(o, 0x50) = 32;
                at<uint32_t>(o, 0x54) = info.activeHeight;
                at<uint32_t>(o, 0x58) = vBlank;
                at<uint32_t>(o, 0x5c) = 3;
                at<uint32_t>(o, 0x60) = 5;
            }
                    *outSize = 0xb0;
            return kIOReturnSuccess;
        }
        case 0x711: { // getDisplayPipeCapabilityExtended (AGDCFBGetExtendedCapability_t, 0x196c)
            if (!o || have < 0x196c || !in || inSize < 0xc) return kIOReturnBadArgument;
            uint32_t fb = at<uint32_t>(in, 0), feature = at<uint32_t>(in, 4);
            // CSC (1), gamma (2) and linearization (4) as AppleIntelFramebufferController
            // answers them for an external display: without them CoreDisplay runs
            // each frame through its GPU fallback pass before the flip.
            if (iopEndPoint && (feature == 1 || feature == 2 || feature == 4)) {
                bzero(o, 0x196c);
                at<uint32_t>(o, 0) = fb;
                at<uint32_t>(o, 4) = feature;
                at<uint32_t>(o, 8) = 1;
                auto *e = o + 0xc;
                const float frameMs = 1000.0f * static_cast<float>(nyNdrvPeriodNs()) / 1e9f;
                if (feature == 1) {
                    at<uint32_t>(e, 0x00) = 5;
                    at<uint32_t>(e, 0x10) = 8;
                    at<uint32_t>(e, 0x20) = 0x30700;
                    at<float>(e, 0x24) = -1.0f;
                    at<float>(e, 0x28) = 1.0f;
                } else {
                    // Two entries, the second table based (type 1, Intel's
                    // configuration ID), as for a display with both stages.
                    at<uint32_t>(o, 8) = 2;
                    for (uint32_t k = 0; k < 2; k++, e += 0x32c) {
                        at<uint32_t>(e, 0x00) = (feature == 2 ? 0x101001 : 0x100001) | 4; // 4: atomic application
                        at<uint64_t>(e, 0x04) = 1;                          // plane 0
                        at<float>(e, 0x0c) = feature == 2 ? frameMs * 3 : frameMs; // non-atomic application period
                        at<uint32_t>(e, 0x10) = k ? 1 : feature == 2 ? 0x10 : 8;
                        if (k) at<uint64_t>(e, 0x18) = feature == 2 ? 0x80868a5000020010ULL : 0x80868a5000020001ULL;
                        at<float>(e, 0x20) = 0.0f;
                        at<float>(e, 0x24) = 1.0f;
                        at<uint32_t>(e, 0x28) = 0x400;                        // entries
                    }
                }
                *outSize = 0x196c;
                return kIOReturnSuccess;
            }
            if (feature != 0x10) return kIOReturnUnsupported; // only the (required) plane scaler
            bzero(o, 0x196c);
            at<uint32_t>(o, 0) = fb;
            at<uint32_t>(o, 4) = feature;
            at<uint32_t>(o, 8) = 1; // one plane
            // AGDCFBScalerEntry_t at +0xc (as AppleIntelFramebuffer's primary
            // plane): 8x8 to 8192x8192, 8-bit RGB, no scaling filter choice.
            auto *e = o + 0xc;
            at<uint32_t>(e, 0x00) = 0xa01c4;
            at<uint64_t>(e, 0x04) = 1;
            static constexpr size_t lists[] {0x1c, 0x1a4};
            for (size_t list : lists) {
                at<uint64_t>(e, list) = 1;
                auto *r = e + list + 8;
                at<uint32_t>(r, 0x00) = 8;
                at<uint32_t>(r, 0x04) = 8;
                at<uint32_t>(r, 0x08) = 8192;
                at<uint32_t>(r, 0x0c) = 8192;
                at<uint32_t>(r, 0x10) = 0x10000;
                at<uint32_t>(r, 0x14) = 2;
            }
            *outSize = 0x196c;
            return kIOReturnSuccess;
        }
        default:
            break;
    }
    SYSLOG("nyellow", "IOP: AGDC attr %#x in %llu out %zu (in0 %#llx) unsupported", attr, inSize, have,
        in && inSize >= 8 ? in[0] : 0);
    return kIOReturnUnsupported;
}

void createAgdc() {
    if (iopAgdc || !iopAccel) return;
    if (!agdcNew || !agdcCtor || !agdcMeta || !agdcVtable) {
        SYSLOG("nyellow", "IOP: no AGDC symbols (%d %d %d %d)", agdcNew != nullptr, agdcCtor != nullptr,
            agdcMeta != nullptr, agdcVtable != nullptr);
        return;
    }
    auto *pci = static_cast<IOService *>(iopAccel)->getProvider();
    if (!pci) return;
    // An AppleGraphicsDeviceControl proper (IOServiceMatching finds it by
    // class), its vendor method ours: constructed like its subclasses do, then
    // pointed at a copy of the class vtable.
    memcpy(agdcClone, agdcVtable, sizeof(agdcClone));
    at<void *>(agdcClone, 0x10 + kAgdcVendorAttribute) = reinterpret_cast<void *>(agdcVendorAttribute);
    void *mem = agdcNew(kAgdcSize);
    if (!mem) return;
    agdcCtor(mem, agdcMeta);
    agdcMeta->instanceConstructed();
    *reinterpret_cast<void **>(mem) = agdcClone + 0x10;
    auto *nub = static_cast<IOService *>(mem);
    iopAgdc = nub;
    bool ok = nub->init() && nub->attach(pci);
    if (ok && !nub->start(pci)) {
        nub->detach(pci);
        ok = false;
    }
    SYSLOG("nyellow", "IOP: AGDC nub %p on %s: %d", nub, pci->getName(), ok);
    if (!ok) iopAgdc = nullptr; // left allocated: the base start may have published it
}

int iopSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int value = (iopPipeAdded ? 1 : 0) | (iopAgdc ? 2 : 0);
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value & 1) addPipe();
    if (value & 2) createAgdc();
    return 0;
}
SYSCTL_PROC(_debug, OID_AUTO, nyiop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, iopSysctl, "I", "");

// Called as each part shows up, from start paths that hold IOService locks:
// the bring-up itself runs on a thread call.
void bringUp(thread_call_param_t, thread_call_param_t) {
    addPipe();
    createAgdc();
}

bool iopDisabled() {
    static int disabled = -1;
    if (disabled < 0) disabled = checkKernelArgument("-nynoiop");
    return disabled;
}

void tryBringUp() {
    static volatile UInt32 started;
    if (iopDisabled() || !iopAccel || !iopDisplayFb || !agdcVtable || started) return;
    if (!OSCompareAndSwap(0, 1, &started)) return;
    auto *call = thread_call_allocate(bringUp, nullptr);
    if (call) thread_call_enter(call); // runs once; not freed
}
} // namespace

namespace {
extern struct sysctl_oid sysctl__debug_nyiopstat;
extern struct sysctl_oid sysctl__debug_nyiopep;
extern struct sysctl_oid sysctl__debug_nyiopsurf;
}

void nyIopAcceleratorReady(void *accel) {
    iopAccel = accel;
    static bool registered;
    if (!registered) {
        registered = true;
        sysctl_register_oid(&sysctl__debug_nyiop);
        sysctl_register_oid(&sysctl__debug_nyiopstat);
        sysctl_register_oid(&sysctl__debug_nyiopep);
        sysctl_register_oid(&sysctl__debug_nyiopsurf);
        PE_parse_boot_argn("nyiopep", &iopEndPoint, sizeof(iopEndPoint));
    }
    tryBringUp();
}

void nyIopFramebuffer(IOService *fb) {
    // The VF's own IONDRV framebuffer is its display machine's pipe 0; the
    // display is the one under the other (virtio) PCI device.
    auto *pci = OSDynamicCast(IOPCIDevice, fb->getProvider());
    if (pci && (pci->configRead32(kIOPCIConfigVendorID) & 0xffff) == 0x8086)
        iopVfFb = fb;
    else
        iopDisplayFb = fb;
    // CoreDisplay turns IOPresentment on only if every framebuffer's class
    // names a GPU vendor (GetGPUVendorForFramebufferService: IOObjectCopyClass,
    // which reports IOClassNameOverride, matched against
    // "AppleIntelFramebuffer", ...); otherwise WindowServer composites the
    // displays in software. User space only: kernel matching keeps the class.
    if (!iopDisabled()) fb->setProperty("IOClassNameOverride", "NYAppleIntelFramebuffer");
    tryBringUp();
}

// IGAccelDisplayPipe drives its framebuffer through callPlatformFunction
// (AppleIntelFramebuffer's "flip", "itcm", "stdp", ...; waitForFunction set).
// IONDRVFramebuffer has none of them, and IOService then waits for a
// platform function provider forever: answer them here for our pipes' framebuffers.
namespace {
const char *const iopFnNames[] {"ra", "ura", "rvh", "gsri", "r32", "w32", "vald", "flip", "itcm", "pftn", "gama", "pq",
        "psrx", "csc", "pgam", "fRC6HandlingFuncs", "gdwv", "TranscodeActive", "stdp", "thang"};
uint32_t iopFnSeen[arrsize(iopFnNames)];
uint8_t iopLastFlip[0xb8];

// debug.nyiopstat: platform function call counts, then the last flip's
// FlipTransactionParams as hex.
int iopStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[1024];
    size_t n = 0;
    for (size_t i = 0; i < arrsize(iopFnNames); i++)
        if (iopFnSeen[i]) n += snprintf(buf + n, sizeof(buf) - n, "%s=%u ", iopFnNames[i], iopFnSeen[i]);
    for (size_t i = 0; i < sizeof(iopLastFlip) && n + 3 < sizeof(buf); i += 4)
        n += snprintf(buf + n, sizeof(buf) - n, "%s%08x", i % 32 ? " " : "\n", *reinterpret_cast<uint32_t *>(iopLastFlip + i));
    return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, nyiopstat, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, iopStatSysctl, "A", "");
} // namespace

bool nyIopPlatformFunction(IOService *fb, const OSSymbol *fn, void *p1, void *p2, void *p3, void *p4, IOReturn *ret) {
    if (!fn || (fb != iopDisplayFb && fb != iopVfFb)) return false;
    auto &names = iopFnNames;
    auto &seen = iopFnSeen;
    size_t i = 0;
    while (i < arrsize(names) && !fn->isEqualTo(names[i])) i++;
    if (i == arrsize(names)) return false;
    if (seen[i]++ < 4)
        SYSLOG("nyellow", "IOP: %s %s(%p, %p, %p, %p) #%u", fb->getName(), names[i], p1, p2, p3, p4, seen[i]);
    // As AppleIntelFramebuffer answers them, for a display with nothing to
    // program: transactions validate, flip and complete (IGAccelDisplayPipe::
    // isTransactionComplete wants -1 in the first argument), registers read 0.
    if (fn->isEqualTo("flip") && p3) memcpy(iopLastFlip, p3, sizeof(iopLastFlip));
    *ret = kIOReturnUnsupported;
    if (fn->isEqualTo("stdp") || fn->isEqualTo("vald") || fn->isEqualTo("flip") || fn->isEqualTo("pftn") ||
        fn->isEqualTo("gama") || fn->isEqualTo("pq") || fn->isEqualTo("csc") || fn->isEqualTo("pgam") ||
        fn->isEqualTo("w32") || fn->isEqualTo("TranscodeActive")) {
        *ret = kIOReturnSuccess;
    } else if (fn->isEqualTo("itcm") && p1) {
        *static_cast<uint32_t *>(p1) = 0xffffffff;
        *ret = kIOReturnSuccess;
    } else if (fn->isEqualTo("r32") && p1) {
        *static_cast<uint32_t *>(p1) = 0;
        *ret = kIOReturnSuccess;
    } else if (fn->isEqualTo("gsri") && p2) {
        // getScanRegionInfo(uint64_t *, IOPixelInformation *, uint32_t *underscanX, uint32_t *underscanY):
        // the current mode's pixel layout, flagged valid, no underscan.
        // (IOGraphicsFamily is in the system KC: no IOFramebuffer symbols to link here.)
        IODisplayModeID mode = 0;
        IOIndex depth = 0;
        auto *info = static_cast<IOPixelInformation *>(p2);
        if (ndrvCurrentMode && ndrvPixelInfo && ndrvCurrentMode(fb, &mode, &depth) == kIOReturnSuccess &&
            ndrvPixelInfo(fb, mode, depth, kIOFBSystemAperture, info) == kIOReturnSuccess) {
            info->flags |= 0x80000000;
            if (p1) *static_cast<uint64_t *>(p1) = 0;
            if (p3) *static_cast<uint32_t *>(p3) = 0;
            if (p4) *static_cast<uint32_t *>(p4) = 0;
            *ret = kIOReturnSuccess;
            if (seen[i] <= 2)
                SYSLOG("nyellow", "IOP: gsri %ux%u stride %u", info->activeWidth, info->activeHeight, info->bytesPerRow);
        }
    }
    return true;
}

// The firmware framebuffer has no vblank interrupt; kern_ndrv_refresh's vblank
// timer stands in for it (what the framebuffer interrupt does natively).
void nyIopVblank(IOService *fb) {
    if (!iopPipeAdded || fb != iopDisplayFb || !signalVbl) return;
    auto *dm = at<void *>(iopAccel, kAccelDisplayMachine);
    // A transaction waits for its barrier event (the GPU work drawing its
    // surfaces) by a display machine event interrupt, which the native
    // accelerator raises from its stamp interrupt and the VF's never does:
    // poll the events each vblank (flips latch at vblank anyway). Without it
    // the first unfinished barrier stalls the pipe and WindowServer with it.
    if (signalEvents) signalEvents(dm);
    uint32_t n = at<uint32_t>(dm, kMachinePipeCount);
    for (uint32_t i = 0; i < n; i++) {
        auto *pipe = at<uint8_t *>(dm, kMachinePipes + i * 8);
        if (pipe && at<IOService *>(pipe, kPipeFramebuffer) == fb) signalVbl(pipe, nullptr);
    }
}

// The surface each transaction presents, for the Looking Glass host to copy
// itself (one GPU copy, no ScreenCaptureKit), handed over as the transaction
// is performed (its barrier passed: the frame is drawn). WindowServer's
// surfaces are private to it: root and the Looking Glass host may look up the
// recently presented ones. (CoreDisplay sets no dirty rects on these.)
namespace {
using GetPlaneSurface = void *(*)(void *, uint32_t, uint32_t);
using GetSurfaceID = uint32_t (*)(void *);
GetPlaneSurface getPlaneSurface;
GetSurfaceID getSurfaceID;
mach_vm_address_t orgPerformTransaction, orgTxQueue, orgFindSurface;
constexpr size_t kPresentedIDs = 8;
_Atomic(uint32_t) presentedIDs[kPresentedIDs];
uint32_t presentedNext;
// debug.nyiopsurf: queued -> performed (barrier wait) time, us
uint64_t lastQueued, queueSum, queueMax;
uint32_t queueN, surfFrames;

uint64_t wrapTxQueue(void *pipe, void *txn) {
    lastQueued = mach_absolute_time();
    return FunctionCast(wrapTxQueue, orgTxQueue)(pipe, txn);
}

uint64_t wrapPerformTransaction(void *pipe, void *txn) {
    if (lastQueued) {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time() - lastQueued, &ns);
        queueSum += ns / 1000, queueMax = max(queueMax, ns / 1000), queueN++;
        lastQueued = 0;
    }
    if (iopEndPoint && getPlaneSurface && getSurfaceID) {
        if (auto *surface = getPlaneSurface(txn, 0, 0)) {
            uint32_t id = getSurfaceID(surface);
            bool known = false;
            for (auto &k : presentedIDs) known |= k == id;
            if (!known) presentedIDs[presentedNext++ % kPresentedIDs] = id;
            surfFrames++;
            nyNdrvPublishPresented(id);
        }
    }
    return FunctionCast(wrapPerformTransaction, orgPerformTransaction)(pipe, txn);
}

int surfStatSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "frames=%u queue->perform avg=%lluus max=%lluus (n=%u)", surfFrames,
        queueN ? queueSum / queueN : 0, queueMax, queueN);
    if (req->oldptr) queueSum = queueMax = 0, queueN = 0; // per read (not the size query)
    return SYSCTL_OUT(req, buf, n + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, nyiopsurf, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, surfStatSysctl, "A", "");

// IOSurfaceRoot::find_surface (lock held by the callers): IOSurfaceRoot keeps
// surfaces by ID at +0xd0, the count at +0xd8 (25G342).
void *wrapFindSurface(uint8_t *root, uint32_t id, void *task, void *client) {
    void *surface = FunctionCast(wrapFindSurface, orgFindSurface)(root, id, task, client);
    if (surface || !id || !getSurfaceID) return surface;
    if (!kauth_cred_issuser(kauth_cred_get())) {
        char name[64] {};
        proc_selfname(name, sizeof(name));
        if (strcmp(name, "looking-glass-host")) return nullptr;
    }
    bool presentedID = false;
    for (auto &k : presentedIDs) presentedID |= k == id;
    if (!presentedID || id >= *reinterpret_cast<uint32_t *>(root + 0xd8)) return nullptr;
    surface = (*reinterpret_cast<void ***>(root + 0xd0))[id];
    return surface && getSurfaceID(surface) == id ? surface : nullptr;
}
} // namespace

void nyIopIclKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    KernelPatcher::RouteRequest perform {"__ZN18IGAccelDisplayPipe18performTransactionEP30IOAccelDisplayPipeTransaction2",
        wrapPerformTransaction, orgPerformTransaction};
    SYSLOG("nyellow", "IOP: presented surface capture %d", p.routeMultiple(index, &perform, 1, address, size));
    p.clearError();
}

void nyIopSurfaceKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    getSurfaceID = p.solveSymbol<GetSurfaceID>(index, "__ZNK9IOSurface12getSurfaceIDEv", address, size);
    p.clearError();
    KernelPatcher::RouteRequest r {"__ZN13IOSurfaceRoot12find_surfaceEjP4taskP23IOSurfaceRootUserClient", wrapFindSurface,
        orgFindSurface};
    bool ok = getSurfaceID && p.routeMultiple(index, &r, 1, address, size);
    p.clearError();
    SYSLOG("nyellow", "IOP: presented surface lookup %d", ok);
}

void nyIopFamilyKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    getPlaneSurface =
        p.solveSymbol<GetPlaneSurface>(index, "__ZNK30IOAccelDisplayPipeTransaction217getPlaneIOSurfaceEjj", address, size);
    p.clearError();
    KernelPatcher::RouteRequest queue {"__ZN18IOAccelDisplayPipe17transaction_queueEP30IOAccelDisplayPipeTransaction2",
        wrapTxQueue, orgTxQueue};
    p.routeMultiple(index, &queue, 1, address, size);
    p.clearError();
    signalVbl = p.solveSymbol<SignalVbl>(index, "__ZN18IOAccelDisplayPipe18signalVBLInterruptEPv", address, size);
    p.clearError();
    signalEvents =
        p.solveSymbol<SignalEvents>(index, "__ZN21IOAccelDisplayMachine20signalEventInterruptEv", address, size);
    p.clearError();
}

void nyIopNdrvKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    ndrvCurrentMode = p.solveSymbol<NdrvCurrentMode>(index, "__ZN17IONDRVFramebuffer21getCurrentDisplayModeEPiS0_", address, size);
    p.clearError();
    ndrvPixelInfo = p.solveSymbol<NdrvPixelInfo>(index, "__ZN17IONDRVFramebuffer19getPixelInformationEiiiP18IOPixelInformation",
        address, size);
    p.clearError();
}

void nyIopAgdcKext(KernelPatcher &p, size_t index, mach_vm_address_t address, size_t size) {
    agdcNew = p.solveSymbol<AgdcNew>(index, "__ZN26AppleGraphicsDeviceControlnwEm", address, size);
    p.clearError();
    agdcCtor = p.solveSymbol<AgdcCtor>(index, "__ZN26AppleGraphicsDeviceControlC2EPK11OSMetaClass", address, size);
    p.clearError();
    agdcMeta = p.solveSymbol<const OSMetaClass *>(index, "__ZN26AppleGraphicsDeviceControl10gMetaClassE", address, size);
    p.clearError();
    agdcVtable = p.solveSymbol<const uint8_t *>(index, "__ZTV26AppleGraphicsDeviceControl", address, size);
    p.clearError();
    SYSLOG("nyellow", "IOP: AGDC symbols %d %d %d %d", agdcNew != nullptr, agdcCtor != nullptr, agdcMeta != nullptr,
        agdcVtable != nullptr);
    tryBringUp();
}
