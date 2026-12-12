/* Exact VF-only framebuffer wait anchor in the UUID-pinned Tahoe accelerator. */
#ifndef NYREEN_VF_STANDALONE_PATCH_HPP
#define NYREEN_VF_STANDALONE_PATCH_HPP

#include <stdint.h>

namespace NYVfStandalonePatch {

// registerWithFramebufferController() passes 30 seconds in nanoseconds to
// IOService::waitForMatchingService. A VF deliberately has no physical
// framebuffer, so pass zero and retain the native nonblocking lookup and exact
// standalone fallback path.
constexpr uint8_t waitFind[] = {
	0x48, 0xbe, 0x00, 0xac, 0x23, 0xfc, 0x06, 0x00, 0x00, 0x00,
};
constexpr uint8_t waitReplace[] = {
	0x48, 0xbe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// V413: the same standalone fallback stores 384 MB (0x18000000) as the shared
// memory size (IntelSharedMemInfo +4, accel+0x13c4) that a physical
// framebuffer's registerAccelerator would provide. It becomes VRAM,totalMB and
// the OpenCL global memory size (max single allocation = 1/4 of it), so large
// buffers failed (Geekbench 7 Feature Matching clCreateBuffer, Path Tracer
// CL_MEM_OBJECT_ALLOCATION_FAILURE). Use 1536 MB, the ICL framebuffer value.
constexpr uint8_t sharedMemFind[] = {
	0xc7, 0x83, 0xc4, 0x13, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18,
};
constexpr uint8_t sharedMemReplace[] = {
	0xc7, 0x83, 0xc4, 0x13, 0x00, 0x00, 0x00, 0x00, 0x00, 0x60,
};

} // namespace NYVfStandalonePatch

#endif
