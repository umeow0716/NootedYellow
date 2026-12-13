// NootedYellow ICL OpenGL front bundle.
//
// OpenGL loads the bundle named by the accelerator's IOGLBundleName and calls
// its gld* entry points. This bundle loads Apple's ICL GL driver, forwards
// every gld* export to it, and post-hooks the driver's built-in IGC
// FillProgram (VS/HS/GS/PS) so each compiled Gen11 program is replaced by its
// Gen12 translation before the driver uploads it.
#include "ny_g11to12.hpp"
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/log.h>
#include <pthread.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <algorithm>

// Every gld* name libGFXShared may look up (dlsym on this bundle also
// searches Apple driver dependencies such as libGPUSupportMercury, which
// provide most of the 129 it requires).
#define NY_GLD_EXPORTS(X) \
	X(gldAddRasterOpsToPPStream) X(gldAllocateAuxColorBuffer) X(gldAllocateBackColorBuffer) X(gldAllocateDepthBuffer) \
	X(gldAllocateFrontColorBuffer) X(gldAllocateStencilBuffer) X(gldAttachColorBuffer) X(gldAttachDrawable) \
	X(gldAttachmentOffset) X(gldBeginPrimitiveBuffer) X(gldBlitFramebufferData) X(gldBufferSubData) \
	X(gldBuildComputeProgram) X(gldBuildFPTransformFunc) X(gldCheckForFramebufferIOSurfaceChanges) \
	X(gldChoosePixelFormat) X(gldCleanTextureGeometry) X(gldClearDepthBuffer) X(gldClearDepthStencilBuffer) \
	X(gldClearDrawBuffer) X(gldClearFence) X(gldClearFramebufferData) X(gldClearStencilBuffer) X(gldClipDrawableRect) \
	X(gldClipReadableRect) X(gldClipSwapRect) X(gldClipUpdateRect) X(gldCompileComputeModule) X(gldComponents) \
	X(gldConditionalAllocateDepthBuffer) X(gldConditionalAllocateStencilBuffer) X(gldConfigColorToPPStreamEnum) \
	X(gldConvertAlphaRef) X(gldConvertBlendColor) X(gldConvertDepthBounds) X(gldConvertDepthClamp) \
	X(gldCopyBufferDataToTextureWithQueue) X(gldCopyBufferDataWithQueue) X(gldCopyBufferSubData) X(gldCopyTexSubImage) \
	X(gldCopyTextureData) X(gldCopyTextureDataToBufferWithQueue) X(gldCopyTextureDataWithQueue) X(gldCreateBuffer) \
	X(gldCreateComputeContext) X(gldCreateComputeModule) X(gldCreateComputeProgram) X(gldCreateContext) \
	X(gldCreateDevice) X(gldCreateDevicePartition) X(gldCreateDevicePartitionGroup) X(gldCreateFence) \
	X(gldCreateFramebuffer) X(gldCreateKernel) X(gldCreateMemoryPlugin) X(gldCreatePipelineProgram) X(gldCreateProgram) \
	X(gldCreateQuery) X(gldCreateQueue) X(gldCreateSampler) X(gldCreateShareGroup) X(gldCreateTexture) \
	X(gldCreateVertexArray) X(gldDestroyBuffer) X(gldDestroyComputeContext) X(gldDestroyComputeModule) \
	X(gldDestroyComputeProgram) X(gldDestroyContext) X(gldDestroyDevice) X(gldDestroyDevicePartition) \
	X(gldDestroyDevicePartitionGroup) X(gldDestroyFence) X(gldDestroyFramebuffer) X(gldDestroyKernel) \
	X(gldDestroyMemoryPlugin) X(gldDestroyPipelineProgram) X(gldDestroyPixelFormat) X(gldDestroyProgram) \
	X(gldDestroyQuery) X(gldDestroyQueue) X(gldDestroySampler) X(gldDestroyShareGroup) X(gldDestroyTexture) \
	X(gldDestroyVertexArray) X(gldDiscardFramebuffer) X(gldDoDownSampleBlit) X(gldDoScalingBlit) X(gldDoSinglePassBlit) \
	X(gldEndPrimitiveBuffer) X(gldExecuteKernel) X(gldExecuteNativeKernel) X(gldFinishBufferCPUAccess) \
	X(gldFinishContext) X(gldFinishFenceOnQueue) X(gldFinishObject) X(gldFinishQueue) X(gldFlushContext) \
	X(gldFlushFenceOnQueue) X(gldFlushMemoryPlugin) X(gldFlushObject) X(gldFlushQueue) X(gldFlushVertexArray) \
	X(gldFPInitialise) X(gldFPShutdown) X(gldGenerateTexMipmaps) X(gldGetBufferAllocationIdentifiers) \
	X(gldGetDevicePartitionInfo) X(gldGetDeviceString) X(gldGetError) X(gldGetFenceProfilingInfo) X(gldGetFenceStatus) \
	X(gldGetInteger) X(gldGetMemoryPlugin) X(gldGetPipelineProgramInfo) X(gldGetQueryInfo) \
	X(gldGetTextureAllocationIdentifiers) X(gldGetTextureLevelInfo) X(gldGetVersion) X(gldInvalidateBuffers) \
	X(gldInvalidateDrawBuffers) X(gldInvalidateReadBuffers) X(gldIsTextureResident) X(gldLinkComputeModules) \
	X(gldLinkComputeProgram) X(gldLLVMFPTransform) X(gldLLVMFPTransform2x2) X(gldLLVMFPTransformFallback) \
	X(gldLLVMFPTransformFallback2x2) X(gldLLVMFPTransformNOOP) X(gldLLVMVecLineRender) X(gldLLVMVecPointRender) \
	X(gldLLVMVecPolyRender) X(gldLoadBuffer) X(gldLoadCurrentTexture) X(gldLoadFramebuffer) X(gldLoadPipelineProgram) \
	X(gldLoadSampler) X(gldLoadTexture) X(gldLoadTextureLevelBuffer) X(gldLTIDtapp) X(gldMergeScanlines2x2) \
	X(gldModifyPipelineProgram) X(gldModifyQuery) X(gldModifyTexSubImage) X(gldModifyTexture) X(gldModifyVertexArray) \
	X(gldMultisamplePositions) X(gldNoop) X(gldObjectPurgeable) X(gldObjectUnpurgeable) X(gldPickSwapFunction) \
	X(gldPixelBytes) X(gldPixelSettings) X(gldPluginBody) X(gldPluginMain) X(gldPopulateContextDispatch) \
	X(gldPopulateRendererInfo) X(gldPresentFramebufferData) X(gldReadFramebufferData) X(gldReadTextureData) \
	X(gldReclaimBuffer) X(gldReclaimContext) X(gldReclaimFramebuffer) X(gldReclaimTexture) X(gldReclaimVertexArray) \
	X(gldReleaseGLVMProgramList) X(gldRenderFillLineLoop) X(gldRenderFillLines) X(gldRenderFillLinesPtr) \
	X(gldRenderFillLineStrip) X(gldRenderFillPoints) X(gldRenderFillPointsPtr) X(gldRenderFillPolygon) \
	X(gldRenderFillPolygonPtr) X(gldRenderFillQuads) X(gldRenderFillQuadStrip) X(gldRenderFillTriangleFan) \
	X(gldRenderFillTriangles) X(gldRenderFillTriangleStrip) X(gldRenderLineLoop) X(gldRenderLines) X(gldRenderLinesPtr) \
	X(gldRenderLineStrip) X(gldRenderPoints) X(gldRenderPointsPtr) X(gldRenderPolygon) X(gldRenderPolygonPtr) \
	X(gldRenderQuads) X(gldRenderQuadStrip) X(gldRenderTriangleFan) X(gldRenderTriangles) X(gldRenderTriangleStrip) \
	X(gldRenderVertexArray) X(gldResetUniformBufferCachePointers) X(gldRestoreBufferData) X(gldRestoreTextureData) \
	X(gldRowBytes) X(gldSample2x2) X(gldSample3x3) X(gldSample4x4) X(gldSampleSingle) X(gldSetBlitOptBits) \
	X(gldSetDouble) X(gldSetDrawBufferPtrs) X(gldSetError) X(gldSetFenceOnContext) X(gldSetFenceOnQueue) \
	X(gldSetFPTransformFunc) X(gldSetInteger) X(gldSetLineRenderFunc) X(gldSetMemoryPlugin) X(gldSetPointRenderFunc) \
	X(gldSetPolyRenderFunc) X(gldSetReadBufferPtrs) X(gldSetUByte) X(gldSetUInt) X(gldSetUShort) X(gldSetVec4) \
	X(gldSetZero) X(gldTerminateLibrary) X(gldTestMemoryPlugin) X(gldTestObject) X(gldTrueNoop) X(gldUnbindBuffer) \
	X(gldUnbindFramebuffer) X(gldUnbindPipelineProgram) X(gldUnbindTexture) X(gldUnbindVertexArray) X(gldUpdateDispatch) \
	X(gldUpdateDrawFramebuffer) X(gldUpdatePolygonStippleData) X(gldUpdateReadFramebuffer) \
	X(gldUpdateTransformFeedbackState) X(gldValidatePixelFormat) X(gldWaitForContext) X(gldWaitForFenceOnContext) \
	X(gldWaitForFenceOnQueue) X(gldWaitForObject) X(gldWriteComputeModuleBinary) X(gldWriteComputeProgramBinary)

// Forwarders: jump through a pointer filled from Apple's driver.
#define NY_GLD_PTR(name) extern "C" void *nyp_##name;
NY_GLD_EXPORTS(NY_GLD_PTR)
#define NY_GLD_DEF(name) void *nyp_##name;
NY_GLD_EXPORTS(NY_GLD_DEF)
extern "C" void *nyp_gldInitializeLibrary;
void *nyp_gldInitializeLibrary;
#define NY_GLD_ASM(name) ".globl _" #name "\n_" #name ":\n  jmpq *_nyp_" #name "(%rip)\n"
__asm__(".text\n" NY_GLD_EXPORTS(NY_GLD_ASM));
// gldInitializeLibrary first translates the built-in kernels (IGA's tables
// are C++ statics, not ready in the constructor).
extern "C" void nyGlEnsureBuiltins();
__asm__(".text\n"
        ".globl _gldInitializeLibrary\n_gldInitializeLibrary:\n"
        "  pushq %rdi\n  pushq %rsi\n  pushq %rdx\n  pushq %rcx\n  pushq %r8\n  pushq %r9\n  subq $8, %rsp\n"
        "  callq _nyGlEnsureBuiltins\n"
        "  addq $8, %rsp\n  popq %r9\n  popq %r8\n  popq %rcx\n  popq %rdx\n  popq %rsi\n  popq %rdi\n"
        "  jmpq *_nyp_gldInitializeLibrary(%rip)\n");

namespace {

const char *const kAppleDriver =
	"/System/Library/Extensions/AppleIntelICLGraphicsGLDriver.bundle/Contents/MacOS/AppleIntelICLGraphicsGLDriver";
// Unslid addresses in the 25G332 driver (UUID EF7D9282-A9F8-3EAB-834D-28A1E749187F).
constexpr uint64_t kGldGetVersion = 0x7ffb0bee0302;

os_log_t gLog;
pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
std::unordered_map<uint64_t, std::vector<uint8_t> *> gPrograms;

uint64_t fnv1a(const uint8_t *p, size_t n) {
	uint64_t h = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 0x100000001b3ULL;
	return h;
}

// IGC::SProgramOutput (0x98 bytes): m_programBin at +0, m_programSize at +8.
void translateOutput(uint8_t *output, const char *kind) {
	auto **bin = reinterpret_cast<uint8_t **>(output);
	auto *size = reinterpret_cast<uint32_t *>(output + 8);
	if (!*bin || *size < 16 || nyIsMarker(*bin))
		return;
	const uint64_t key = fnv1a(*bin, *size);
	pthread_mutex_lock(&gLock);
	std::vector<uint8_t> *g12;
	auto it = gPrograms.find(key);
	if (it != gPrograms.end()) {
		g12 = it->second;
	} else {
		g12 = new std::vector<uint8_t>;
		std::string err;
		if (!nyTranslateGen11(*bin, *size, *g12, err, nullptr, false, nullptr, !strcmp(kind, "pixel"))) {
			os_log_error(gLog, "nygl: %{public}s shader (%u bytes) translation failed: %{public}s", kind, *size, err.c_str());
			char path[256];
			snprintf(path, sizeof(path), "/var/tmp/nymtl/glfail-%s-%016llx.g11.krn", kind, static_cast<unsigned long long>(key));
			if (FILE *f = fopen(path, "wbx")) {
				fwrite(*bin, 1, *size, f);
				fclose(f);
			}
			delete g12;
			g12 = nullptr;
		} else {
			os_log(gLog, "nygl: %{public}s shader gen11 %u -> gen12 %zu bytes", kind, *size, g12->size());
		}
		gPrograms[key] = g12;
	}
	pthread_mutex_unlock(&gLock);
	if (!g12)
		return;
	// The program buffer belongs to the compiler (freed with it): rewrite in
	// place when the translation fits, else hand over a malloc'd copy with
	// slack (the driver may copy more than the size field).
	if (g12->size() <= *size) {
		memcpy(*bin, g12->data(), g12->size());
		memset(*bin + g12->size(), 0, *size - g12->size());
	} else {
		auto *copy = static_cast<uint8_t *>(calloc(1, g12->size() * 2 + 4096));
		if (!copy)
			return;
		memcpy(copy, g12->data(), g12->size());
		*bin = copy;
	}
	*size = static_cast<uint32_t>(g12->size());
}

// Post-hooks on IGC::C*Shader::FillProgram(S*KernelProgram *).
struct Hook {
	const char *kind;
	uint64_t address;
	uint8_t prologue[16];
	uint32_t length; // whole instructions covering the 12-byte jump
	uint32_t outputs[3];
	void *trampoline;
};
Hook gHooks[] = {
	// push rbp; mov rbp,rsp; push r15; push r14; push rbx; and rsp,-16
	{"vertex", 0x7ffb0be3d6b0, {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x83, 0xE4, 0xF0}, 13, {0, ~0U, ~0U}},
	// push rbp; mov rbp,rsp; push r15..r12; push rbx
	{"pixel", 0x7ffb0be16600, {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53}, 13, {0, 0x98, 0x130}},
	// push rbp; mov rbp,rsp; push r14; push rbx; and rsp,-16; mov rbx,rsi
	{"geometry", 0x7ffb0bedbba0, {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x89, 0xF3}, 14, {0, ~0U, ~0U}},
	{"hull", 0x7ffb0c02bd20, {0x55, 0x48, 0x89, 0xE5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xE4, 0xF0, 0x48, 0x89, 0xF3}, 14, {0, ~0U, ~0U}},
};

using FillProgram = void (*)(void *, uint8_t *);
template <int I>
void fillProgram(void *shader, uint8_t *program) {
	reinterpret_cast<FillProgram>(gHooks[I].trampoline)(shader, program);
	for (uint32_t off : gHooks[I].outputs)
		if (off != ~0U)
			translateOutput(program + off, gHooks[I].kind);
}
const FillProgram kFill[] = {fillProgram<0>, fillProgram<1>, fillProgram<2>, fillProgram<3>};

bool install(Hook &h, uint64_t slide, FillProgram replacement) {
	auto *target = reinterpret_cast<uint8_t *>(h.address + slide);
	if (memcmp(target, h.prologue, h.length)) {
		os_log_error(gLog, "nygl: %{public}s FillProgram changed; its shaders stay Gen11", h.kind);
		return false;
	}
	mach_vm_address_t tramp = 0;
	if (mach_vm_allocate(mach_task_self(), &tramp, 0x1000, VM_FLAGS_ANYWHERE))
		return false;
	auto *t = reinterpret_cast<uint8_t *>(tramp);
	memcpy(t, target, h.length);
	const uint8_t jmp[6] = {0xFF, 0x25, 0, 0, 0, 0}; // jmp *0(%rip)
	memcpy(t + h.length, jmp, 6);
	const uint64_t back = reinterpret_cast<uint64_t>(target + h.length);
	memcpy(t + h.length + 6, &back, 8);
	mach_vm_protect(mach_task_self(), tramp, 0x1000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	h.trampoline = t;
	uint8_t patch[16];
	memset(patch, 0x90, sizeof(patch));
	patch[0] = 0x48; // movabs rax, replacement; jmp rax
	patch[1] = 0xB8;
	const uint64_t r = reinterpret_cast<uint64_t>(replacement);
	memcpy(patch + 2, &r, 8);
	patch[10] = 0xFF;
	patch[11] = 0xE0;
	const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(target) & ~0xFFFULL;
	if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
		return false;
	memcpy(target, patch, h.length);
	mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	return true;
}

// OpenCL: decodeKernelBinary(CHAL_INTEL::tagKernelInfo *, ...) gets every CL
// kernel (built-ins and user programs). tagKernelInfo: +0 data (kernel heap,
// then the other heaps, then the patch list), +8 data size, +0xc kernel heap
// size, +0x20 patch list size. Replace the data with the Gen12 kernel heap
// followed by the original remaining bytes.
Hook gClDecode = {"opencl", 0x7ffb0be7e14a, {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53}, 13, {~0U, ~0U, ~0U}};
std::unordered_map<uint64_t, std::vector<uint8_t> *> gClKernels;
using ClDecode = uint64_t (*)(uint8_t *, void *, void **, void *);
uint64_t clDecode(uint8_t *info, void *shared, void **out, void *scope) {
	auto *data = *reinterpret_cast<uint8_t **>(info);
	const uint32_t total = *reinterpret_cast<uint32_t *>(info + 8), heap = *reinterpret_cast<uint32_t *>(info + 0xc),
	               patch = *reinterpret_cast<uint32_t *>(info + 0x20);
	// The patch list follows the kernel heap and the general/dynamic/surface
	// state heaps (+0x10/+0x14/+0x18); user programs carry 4 more bytes after it.
	const uint32_t listAt = heap + *reinterpret_cast<uint32_t *>(info + 0x10) + *reinterpret_cast<uint32_t *>(info + 0x14) +
	                        *reinterpret_cast<uint32_t *>(info + 0x18);
	if (data && heap >= 16 && listAt <= total && patch <= total - listAt && !nyIsMarker(data)) {
		const uint64_t key = fnv1a(data, total);
		pthread_mutex_lock(&gLock);
		std::vector<uint8_t> *use;
		auto it = gClKernels.find(key);
		if (it != gClKernels.end()) {
			use = it->second;
		} else {
			use = nullptr;
			std::vector<uint8_t> g12;
			std::string err;
			const char *name = reinterpret_cast<const char *>(info + 0x48);
			// THREAD_PAYLOAD (token 22) skip offsets point into the kernel
			// (past its per-thread payload load): map them to the Gen12 code.
			uint8_t *list = data + listAt;
			std::vector<uint32_t> offs;
			std::vector<uint32_t> where;
			bool listOk = true;
			for (uint32_t q = 0; q + 8 <= patch;) {
				uint32_t token, tokenSize;
				memcpy(&token, list + q, 4);
				memcpy(&tokenSize, list + q + 4, 4);
				if (tokenSize < 8 || q + tokenSize > patch) {
					listOk = false;
					break;
				}
				if (token == 22 && tokenSize >= 8 + 14 * 4)
					for (uint32_t f = 0; f < 2; f++) {
						uint32_t v;
						memcpy(&v, list + q + 8 + (12 + f) * 4, 4);
						if (v) {
							offs.push_back(v);
							where.push_back(listAt + q + 8 + (12 + f) * 4);
						}
					}
				q += tokenSize;
			}
			if (!listOk)
				os_log_error(gLog, "nygl: CL kernel %{public}.40s: bad patch list; left untranslated", name);
			else if (![&] {
				         gNyFuseSafeLoops = true; // under gLock
				         const bool ok = nyTranslateGen11(data, heap, g12, err, nullptr, false, &offs);
				         gNyFuseSafeLoops = false;
				         return ok;
			         }())
				os_log_error(gLog, "nygl: CL kernel %{public}.40s: translation failed: %{public}s", name, err.c_str());
			else {
				const uint32_t newHeap = std::max<uint32_t>(heap, (static_cast<uint32_t>(g12.size()) + 63) & ~63U);
				use = new std::vector<uint8_t>(newHeap + (total - heap));
				memcpy(use->data(), g12.data(), g12.size());
				memcpy(use->data() + newHeap, data + heap, total - heap);
				for (size_t m = 0; m < offs.size(); m++)
					memcpy(use->data() + newHeap - heap + where[m], &offs[m], 4);
				os_log(gLog, "nygl: CL kernel %{public}.40s: gen11 %u -> gen12 %zu bytes", name, heap, g12.size());
				// Translation dumps for offline work: /var/tmp/nymtl/dump/<kernel>-<key>.g11/.g12
				if (access("/var/tmp/nymtl/dump", W_OK) == 0) {
					char path[512];
					for (int g = 0; g < 2; g++) {
						snprintf(path, sizeof(path), "/var/tmp/nymtl/dump/cl-%.80s-%016llx.g1%d.krn", name,
						         static_cast<unsigned long long>(key), g ? 2 : 1);
						if (FILE *f = fopen(path, "wb")) {
							fwrite(g ? g12.data() : data, 1, g ? g12.size() : heap, f);
							fclose(f);
						}
					}
				}
			}
			gClKernels[key] = use;
		}
		pthread_mutex_unlock(&gLock);
		if (use) {
			const uint32_t newHeap = static_cast<uint32_t>(use->size()) - (total - heap);
			*reinterpret_cast<uint8_t **>(info) = use->data();
			*reinterpret_cast<uint32_t *>(info + 8) = static_cast<uint32_t>(use->size());
			*reinterpret_cast<uint32_t *>(info + 0xc) = newHeap;
		}
	}
	return reinterpret_cast<ClDecode>(gClDecode.trampoline)(info, shared, out, scope);
}

// Built-in raw Gen11 kernels the driver copies with fixed sizes (IGClear3D
// and IGBlit3D sets, byte-identical to the Metal driver's): rewritten in place.
uint64_t gSlide;
const struct {
	uint64_t address;
	uint32_t size;
} kBuiltinKernels[] = {
	{0x7ffb0c7fd2e0, 320}, {0x7ffb0c7fc5e0, 256}, {0x7ffb0c7fd420, 256}, {0x7ffb0c7fc6e0, 512}, {0x7ffb0c7fd520, 512},
	{0x7ffb0c7fc8e0, 704}, {0x7ffb0c7fd720, 704}, {0x7ffb0c7fcba0, 128}, {0x7ffb0c7fd9e0, 128}, {0x7ffb0c7fcc20, 256},
	{0x7ffb0c7fcd20, 384}, {0x7ffb0c7fda60, 384}, {0x7ffb0c7fcea0, 448}, {0x7ffb0c7fdbe0, 448}, {0x7ffb0c7fd060, 640},
	{0x7ffb0c7fdda0, 640}, {0x7ffb0c804e20, 448}, {0x7ffb0c804fe0, 192}, {0x7ffb0c8050a0, 448}, {0x7ffb0c805260, 448},
	{0x7ffb0c805420, 448}, {0x7ffb0c8055e0, 320}, {0x7ffb0c805720, 640}, {0x7ffb0c8059a0, 1024}, {0x7ffb0c805da0, 256},
	{0x7ffb0c805ea0, 256}, {0x7ffb0c805fa0, 256}, {0x7ffb0c8060a0, 256}, {0x7ffb0c8061a0, 256}, {0x7ffb0c8062a0, 320},
	{0x7ffb0c8063e0, 320}, {0x7ffb0c806520, 384}, {0x7ffb0c806820, 256}, {0x7ffb0c806920, 448}, {0x7ffb0c806ae0, 384},
	{0x7ffb0c806c60, 384}, {0x7ffb0c806de0, 256}, {0x7ffb0c806ee0, 256}, {0x7ffb0c806fe0, 256}, {0x7ffb0c8070e0, 320},
	{0x7ffb0c807220, 640}, {0x7ffb0c8074a0, 256}, {0x7ffb0c8075a0, 448}, {0x7ffb0c807760, 1856}, {0x7ffb0c807ea0, 320},
	{0x7ffb0c807fe0, 384}, {0x7ffb0c808160, 448}, {0x7ffb0c808320, 512}, {0x7ffb0c808520, 320}, {0x7ffb0c808660, 320},
	{0x7ffb0c8087a0, 320}, {0x7ffb0c8088e0, 320}
};

} // namespace

extern "C" void nyGlEnsureBuiltins() {
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (!gSlide)
			return;
		unsigned done = 0;
		for (const auto &k : kBuiltinKernels) {
			auto *p = reinterpret_cast<uint8_t *>(k.address + gSlide);
			if (nyIsMarker(p)) {
				done++;
				continue;
			}
			std::vector<uint8_t> g12;
			std::string err;
			bool ok = nyTranslateGen11(p, k.size, g12, err);
			if (ok && g12.size() > k.size)
				ok = nyTranslateGen11(p, k.size, g12, err, nullptr, true);
			if (!ok || g12.size() > k.size) {
				os_log_error(gLog, "nygl: built-in kernel %#llx: %{public}s", k.address, err.empty() ? "too big" : err.c_str());
				continue;
			}
			const mach_vm_address_t first = reinterpret_cast<mach_vm_address_t>(p) & ~0xFFFULL;
			const mach_vm_size_t span = ((reinterpret_cast<mach_vm_address_t>(p) + k.size + 0xFFF) & ~0xFFFULL) - first;
			if (mach_vm_protect(mach_task_self(), first, span, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
				continue;
			memcpy(p, g12.data(), g12.size());
			memset(p + g12.size(), 0, k.size - g12.size());
			mach_vm_protect(mach_task_self(), first, span, 0, VM_PROT_READ);
			done++;
		}
		os_log(gLog, "nygl: %u/%zu built-in kernels translated", done, sizeof(kBuiltinKernels) / sizeof(kBuiltinKernels[0]));
	});
}

static uint64_t nyGldMissing() {
	os_log_error(gLog, "nygl: unresolved gld entry called");
	return 0;
}

__attribute__((constructor)) static void nyglInit() {
	gLog = os_log_create("dev.umeow0716.NootedYellow.iclmtl", "nygl");
	void *apple = dlopen(kAppleDriver, RTLD_NOW | RTLD_LOCAL);
	if (!apple) {
		os_log_error(gLog, "nygl: cannot load Apple's GL driver: %{public}s", dlerror());
		return;
	}
#define NY_GLD_FILL(name) nyp_##name = dlsym(apple, #name) ?: reinterpret_cast<void *>(nyGldMissing);
	NY_GLD_EXPORTS(NY_GLD_FILL)
	nyp_gldInitializeLibrary = dlsym(apple, "gldInitializeLibrary");
	gSlide = 0;
	if (!nyp_gldGetVersion) {
		os_log_error(gLog, "nygl: gldGetVersion missing");
		return;
	}
	const uint64_t slide = reinterpret_cast<uint64_t>(nyp_gldGetVersion) - kGldGetVersion;
	gSlide = slide;
	// Gen12 compression and fast clear need the AUX translation table, which
	// this driver never programs: make IsRenderCompressionAllowed and
	// IsFastClearAllowed return false (xor eax,eax; ret).
	for (uint64_t at : {0x7ffb0bc9e260ULL, 0x7ffb0bc9e30dULL}) {
		auto *p = reinterpret_cast<uint8_t *>(at + slide);
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(p) & ~0xFFFULL;
		if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
			continue;
		const uint8_t ret0[3] = {0x31, 0xC0, 0xC3};
		memcpy(p, ret0, sizeof(ret0));
		mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	}
	// The driver's own switches (read in glrInitializeShareGroup): no HiZ
	// (Gen11/Gen12 formats differ; the kernel gate refuses HiZ buffers), no
	// MCS, no CCS or fast clears (need the AUX table this driver never
	// programs on Gen12).
	setenv("_DISABLE_HI_Z", "1", 1);
	setenv("_DISABLE_MCS", "1", 1);
	setenv("_ENABLE_CCS", "0", 1);
	setenv("_ENABLE_FASTCLEAR_SS", "0", 1);
	setenv("_ENABLE_FASTCLEAR_MS", "0", 1);
	unsigned n = 0;
	for (int i = 0; i < 4; i++)
		n += install(gHooks[i], slide, kFill[i]);
	const bool cl = install(gClDecode, slide, reinterpret_cast<FillProgram>(&clDecode));
	os_log(gLog, "nygl: Apple GL driver wrapped, %u/4 FillProgram hooks, OpenCL kernels %{public}s", n, cl ? "translated" : "stay Gen11");
}
