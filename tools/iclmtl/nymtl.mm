// NootedYellow ICL Metal front bundle.
//
// Metal loads this bundle (MetalPluginName = NootedYellowICLMTLDriver) in place
// of Apple's AppleIntelICLGraphicsMTLDriver. Its constructor loads Apple's
// driver, so the principal class MTLIGAccelDevice is Apple's, and hooks
// decodeKernelBinary, the single point every kernel binary (compiler output,
// libraries, built-in copy and MPS kernels) passes through, to swap in the
// Gen12 translation of the Gen11 kernel heap.
#include "ny_g11to12.hpp"
#include <algorithm>
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <os/log.h>
#include <pthread.h>
#include <unistd.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>

namespace {

const char *const kAppleDriver =
	"/System/Library/Extensions/AppleIntelICLGraphicsMTLDriver.bundle/Contents/MacOS/AppleIntelICLGraphicsMTLDriver";
const char *const kDecodeSymbol =
	"_Z18decodeKernelBinaryPN7iOpenCL23SKernelBinaryHeaderGen9EP16MTLIGAccelDevicePN10CHAL_INTEL24CHAL_DECODED_BINARY_INFOEP26MTLIGCompilerStatisticsRec";
// push rbp; mov rbp,rsp; push r15; push r14; push r13; push r12; push rbx
const uint8_t kPrologue[13] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53};

os_log_t gLog;

#pragma pack(push, 1)
struct KernelHeader { // iOpenCL::SKernelBinaryHeaderGen9
	uint32_t checkSum;
	uint64_t shaderHash;
	uint32_t nameSize, patchListSize, kernelHeapSize, generalStateHeapSize, dynamicStateHeapSize, surfaceStateHeapSize,
	    kernelUnpaddedSize;
};
#pragma pack(pop)
static_assert(sizeof(KernelHeader) == 40, "header");

using RelocMap = std::unordered_map<uint32_t, uint32_t>; // Gen11 -> Gen12 relocated immediate offset
struct Cached {
	uint8_t *binary; // translated copy, or nullptr when the original is used
	const RelocMap *relocs; // relocation table offsets of the translation
};
// Decoded binary info (CHAL_DECODED_BINARY_INFO) -> relocation map of the
// translation decoded into it; compute pipelines patch Apple's own relocation
// records, which carry the compiler's Gen11 offsets.
std::unordered_map<const void *, const RelocMap *> gInfoRelocs;
pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
// Translation dumps: $NYMTL_DUMP, or /var/tmp/nymtl/dump when it exists
// (daemons such as WindowServer do not inherit an environment).
const char *dumpDir() {
	if (const char *d = getenv("NYMTL_DUMP"))
		return d;
	return access("/var/tmp/nymtl/dump", W_OK) == 0 ? "/var/tmp/nymtl/dump" : nullptr;
}
std::unordered_map<uint64_t, Cached> gCache;

uint64_t fnv1a(const uint8_t *p, size_t n) {
	uint64_t h = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; i++)
		h = (h ^ p[i]) * 0x100000001b3ULL;
	return h;
}

// Patch tokens holding kernel heap offsets, remapped to the translation:
// THREAD_PAYLOAD (22) skip offsets, the symbol table (53: functions of the
// kernel or of a dynamic library) and the relocation table (54: 32-bit
// immediates the driver patches with function addresses).
constexpr uint32_t kThreadPayload = 22, kSymbolTable = 53, kRelocationTable = 54;
constexpr size_t kSymbolEntry = 12 + 1024, kRelocationEntry = 8 + 1024;

struct OffsetRef {
	uint32_t at;     // byte position in the patch list
	uint32_t value;  // Gen11 offset to map
	enum Kind { Plain, SymbolSize, Immediate } kind;
	uint32_t symbol; // SymbolSize: patch list position of the symbol's offset
};

bool collectOffsets(const uint8_t *list, uint32_t size, uint32_t codeSize, std::vector<OffsetRef> &refs) {
	auto rd = [&](uint32_t at) {
		uint32_t v;
		memcpy(&v, list + at, 4);
		return v;
	};
	for (uint32_t q = 0; q + 8 <= size;) {
		const uint32_t token = rd(q), tokenSize = rd(q + 4);
		if (tokenSize < 8 || q + tokenSize > size)
			return false;
		const uint32_t body = q + 8, end = q + tokenSize;
		if (token == kThreadPayload && tokenSize >= 8 + 14 * 4) {
			for (uint32_t f = 12; f < 14; f++)
				if (rd(body + f * 4))
					refs.push_back({body + f * 4, rd(body + f * 4), OffsetRef::Plain, 0});
		} else if (token == kSymbolTable || token == kRelocationTable) {
			const size_t entry = token == kSymbolTable ? kSymbolEntry : kRelocationEntry;
			if (end - body < 4 || 4 + rd(body) * entry > end - body)
				return false;
			for (uint32_t i = 0, n = rd(body); i < n; i++) {
				const uint32_t e = body + 4 + i * static_cast<uint32_t>(entry);
				if (token == kSymbolTable) {
					const uint32_t off = rd(e + 4), len = rd(e + 8);
					if (off > codeSize || len > codeSize - off)
						return false;
					refs.push_back({e + 4, off, OffsetRef::Plain, 0});
					refs.push_back({e + 8, off + len, OffsetRef::SymbolSize, e + 4});
				} else {
					const uint32_t off = rd(e + 4);
					if (off < 12 || off + 4 > codeSize)
						return false;
					refs.push_back({e + 4, off - 12, OffsetRef::Immediate, 0});
				}
			}
		}
		q += tokenSize;
	}
	return true;
}

// Writes the Gen12 offsets into a copy of the patch list. Marked offsets map to
// the no-op marker in front of their instruction; a relocated immediate is in
// the instruction after it (checked against the Gen11 placeholder value).
bool remapOffsets(const uint8_t *gen11, const std::vector<uint8_t> &g12, const std::vector<OffsetRef> &refs,
                  const std::vector<uint32_t> &offsets, const std::vector<uint32_t> &mapped, std::vector<uint8_t> &patch,
                  std::string &err) {
	auto map = [&](uint32_t v) { return mapped[std::find(offsets.begin(), offsets.end(), v) - offsets.begin()]; };
	for (const auto &r : refs) {
		uint32_t v = map(r.value);
		if (r.kind == OffsetRef::SymbolSize) {
			uint32_t start;
			memcpy(&start, patch.data() + r.symbol, 4);
			v -= start;
		} else if (r.kind == OffsetRef::Immediate) {
			uint32_t want;
			memcpy(&want, gen11 + r.value + 12, 4);
			uint32_t at = v + 16, found = ~0U;
			for (int k = 0; k < 4 && found == ~0U && at + 16 <= g12.size(); k++) {
				uint32_t dw0, imm;
				memcpy(&dw0, g12.data() + at, 4);
				memcpy(&imm, g12.data() + at + 12, 4);
				if (!(dw0 & (1U << 29)) && imm == want)
					found = at;
				at += (dw0 & (1U << 29)) ? 8 : 16;
			}
			if (found == ~0U) {
				err = "relocated immediate not found";
				return false;
			}
			v = found + 12;
		}
		memcpy(patch.data() + r.at, &v, 4);
	}
	return true;
}

uint8_t *translate(const uint8_t *orig, const RelocMap **relocsOut) {
	KernelHeader h;
	memcpy(&h, orig, sizeof(h));
	const uint8_t *heap = orig + sizeof(h) + h.nameSize;
	const uint32_t rest = h.generalStateHeapSize + h.dynamicStateHeapSize + h.surfaceStateHeapSize;
	const uint8_t *list = heap + h.kernelHeapSize + rest;
	const char *name = reinterpret_cast<const char *>(orig + sizeof(h));
	if (!h.kernelUnpaddedSize || h.kernelUnpaddedSize > h.kernelHeapSize) {
		os_log_error(gLog, "nymtl: %{public}.*s: bad kernel sizes %u/%u", static_cast<int>(h.nameSize), name,
		             h.kernelUnpaddedSize, h.kernelHeapSize);
		return nullptr;
	}
	std::vector<uint8_t> patch(list, list + h.patchListSize);
	std::vector<OffsetRef> refs;
	if (!collectOffsets(list, h.patchListSize, h.kernelUnpaddedSize, refs)) {
		os_log_error(gLog, "nymtl: %{public}.*s: bad patch list; left untranslated", static_cast<int>(h.nameSize), name);
		return nullptr;
	}
	std::vector<uint32_t> offsets;
	for (const auto &r : refs)
		if (std::find(offsets.begin(), offsets.end(), r.value) == offsets.end())
			offsets.push_back(r.value);
	std::vector<uint32_t> mapped = offsets;
	std::vector<uint8_t> g12;
	std::string err;
	if (!nyTranslateGen11(heap, h.kernelUnpaddedSize, g12, err, nullptr, false, mapped.empty() ? nullptr : &mapped) ||
	    !remapOffsets(heap, g12, refs, offsets, mapped, patch, err)) {
		os_log_error(gLog, "nymtl: %{public}.*s: translation failed: %{public}s", static_cast<int>(h.nameSize), name, err.c_str());
		char path[1024];
		snprintf(path, sizeof(path), "/var/tmp/nymtl/fail-kernel-%.*s.g11.krn", static_cast<int>(std::min<uint32_t>(h.nameSize, 160)), name);
		for (char *c = path + 15; *c; c++)
			if (*c == ' ' || *c == '/')
				*c = '_';
		if (FILE *f = fopen(path, "wbx")) {
			fwrite(heap, 1, h.kernelUnpaddedSize, f);
			fclose(f);
		}
		return nullptr;
	}
	const uint32_t heapSize = std::max<uint32_t>(h.kernelHeapSize, (static_cast<uint32_t>(g12.size()) + 63) & ~63U);
	const size_t total = sizeof(h) + h.nameSize + heapSize + rest + h.patchListSize;
	auto *out = static_cast<uint8_t *>(calloc(1, total));
	if (!out)
		return nullptr;
	KernelHeader nh = h;
	nh.kernelHeapSize = heapSize;
	nh.kernelUnpaddedSize = static_cast<uint32_t>(g12.size());
	uint8_t *w = out;
	memcpy(w, &nh, sizeof(nh));
	w += sizeof(nh);
	memcpy(w, orig + sizeof(h), h.nameSize);
	w += h.nameSize;
	memcpy(w, g12.data(), g12.size());
	w += heapSize;
	memcpy(w, heap + h.kernelHeapSize, rest);
	memcpy(w + rest, patch.data(), h.patchListSize);
	os_log(gLog, "nymtl: %{public}.*s: gen11 %u -> gen12 %zu bytes", static_cast<int>(h.nameSize), name, h.kernelUnpaddedSize,
	       g12.size());
	auto *relocs = new RelocMap;
	for (const auto &r : refs)
		if (r.kind == OffsetRef::Immediate) {
			uint32_t now;
			memcpy(&now, patch.data() + r.at, 4);
			(*relocs)[r.value + 12] = now;
		}
	*relocsOut = relocs;
	if (const char *dir = dumpDir()) {
		char path[1024];
		const uint64_t key = fnv1a(heap, h.kernelUnpaddedSize);
		snprintf(path, sizeof(path), "%s/%016llx.g11.krn", dir, static_cast<unsigned long long>(key));
		if (FILE *f = fopen(path, "wb")) {
			fwrite(heap, 1, h.kernelUnpaddedSize, f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s/%016llx.g12.krn", dir, static_cast<unsigned long long>(key));
		if (FILE *f = fopen(path, "wb")) {
			fwrite(g12.data(), 1, g12.size(), f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s/%016llx.bin", dir, static_cast<unsigned long long>(key));
		if (FILE *f = fopen(path, "wb")) {
			fwrite(orig, 1, sizeof(h) + h.nameSize + h.kernelHeapSize + rest + h.patchListSize, f);
			fclose(f);
		}
		snprintf(path, sizeof(path), "%s/%016llx.t.bin", dir, static_cast<unsigned long long>(key));
		if (FILE *f = fopen(path, "wb")) {
			fwrite(out, 1, total, f);
			fclose(f);
		}
	}
	return out;
}

} // namespace

extern "C" {
uint64_t nyDecodeResume;
uint64_t nyOrigDecodeKernelBinary(const void *, void *, void *, void *);
}

// The 13 replaced prologue bytes, then back into Apple's function.
__asm__(".text\n"
        ".globl _nyOrigDecodeKernelBinary\n"
        "_nyOrigDecodeKernelBinary:\n"
        "  pushq %rbp\n"
        "  movq %rsp, %rbp\n"
        "  pushq %r15\n"
        "  pushq %r14\n"
        "  pushq %r13\n"
        "  pushq %r12\n"
        "  pushq %rbx\n"
        "  jmpq *_nyDecodeResume(%rip)\n");

extern "C" uint64_t nyDecodeKernelBinary(const void *header, void *device, void *info, void *stats) {
	const auto *orig = static_cast<const uint8_t *>(header);
	KernelHeader h;
	memcpy(&h, orig, sizeof(h));
	const size_t total = sizeof(h) + h.nameSize + h.kernelHeapSize + h.generalStateHeapSize + h.dynamicStateHeapSize +
	                     h.surfaceStateHeapSize + h.patchListSize;
	const uint64_t key = fnv1a(orig, total);
	pthread_mutex_lock(&gLock);
	auto it = gCache.find(key);
	uint8_t *use;
	const RelocMap *relocs = nullptr;
	if (it != gCache.end()) {
		use = it->second.binary;
		relocs = it->second.relocs;
	} else {
		use = translate(orig, &relocs);
		gCache[key] = {use, relocs};
	}
	if (relocs && !relocs->empty())
		gInfoRelocs[info] = relocs;
	else
		gInfoRelocs.erase(info);
	pthread_mutex_unlock(&gLock);
	const uint64_t ok = nyOrigDecodeKernelBinary(use ? use : header, device, info, stats);
	// decodeCompilerOutput finds the next SIMD variant's header at this one +
	// info->+8 (binary size after the header) + 0x28, computed from the binary
	// decoded: report the original's size, not the translation's.
	if (use && info) {
		KernelHeader t;
		memcpy(&t, use, sizeof(t));
		const size_t translated = sizeof(t) + t.nameSize + t.kernelHeapSize + t.generalStateHeapSize + t.dynamicStateHeapSize +
		                          t.surfaceStateHeapSize + t.patchListSize;
		*reinterpret_cast<uint32_t *>(static_cast<uint8_t *>(info) + 8) += static_cast<uint32_t>(total - translated);
	}
	return ok;
}

// Graphics shaders: ShaderInfo::initialize (vtable slot 0) points the object
// at the compiler output's kernel programs; replace them with translations.
namespace {

// Unslid addresses in the 25G332 driver (UUID 298157D9-63D0-37A4-8ED0-985F44C0B242).
constexpr uint64_t kDecodeKernelBinary = 0x7ffb0c99d319;
constexpr uint64_t kUpdateBlitKernels = 0x7ffb0c9ff522;
struct ShaderClass {
	const char *name;
	uint64_t vtable, initialize;
	bool pixel;
};
const ShaderClass kShaderClasses[] = {
	{"vertex", 0x7ffb418971c8, 0x7ffb0c9b0be4, false},
	{"pixel", 0x7ffb41897170, 0x7ffb0c9b0cd4, true},
	{"hull", 0x7ffb41897210, 0x7ffb0c95724c, false},
	{"domain", 0x7ffb41897258, 0x7ffb0c9b0e80, false},
};
using Initialize = uint64_t (*)(void *, void *);
Initialize gOrigInit[4];

std::unordered_map<uint64_t, std::vector<uint8_t> *> gPrograms;

// Translated program for a Gen11 program, or nullptr to keep the original.
const std::vector<uint8_t> *translateProgram(const uint8_t *program, uint32_t size, const char *kind) {
	if (!program || !size)
		return nullptr;
	const uint64_t key = fnv1a(program, size);
	pthread_mutex_lock(&gLock);
	auto it = gPrograms.find(key);
	if (it != gPrograms.end()) {
		auto *r = it->second;
		pthread_mutex_unlock(&gLock);
		return r;
	}
	auto *g12 = new std::vector<uint8_t>;
	std::string err;
	// Pixel shaders: uniform scalar jumps become SIMT selections, since Gen12LP
	// fused EU pairs may shade different primitives (AppKit rounded-rect edges).
	if (!nyTranslateGen11(program, size, *g12, err, nullptr, false, nullptr, !strcmp(kind, "pixel"))) {
		os_log_error(gLog, "nymtl: %{public}s shader (%u bytes) translation failed: %{public}s", kind, size, err.c_str());
		// Keep failures for offline translator work when /var/tmp/nymtl exists.
		char path[1024];
		snprintf(path, sizeof(path), "/var/tmp/nymtl/fail-%s-%016llx.g11.krn", kind, static_cast<unsigned long long>(key));
		if (FILE *f = fopen(path, "wbx")) {
			fwrite(program, 1, size, f);
			fclose(f);
		}
		delete g12;
		g12 = nullptr;
	} else {
		// The driver may copy a program with a length other than the size
		// field (WindowServer crashed in writePSState's memmove reading past
		// a translation that ended at a page boundary): keep readable slack.
		g12->reserve(std::max<size_t>(size, g12->size()) * 2 + 4096);
		os_log(gLog, "nymtl: %{public}s shader gen11 %u -> gen12 %zu bytes", kind, size, g12->size());
		if (const char *dir = dumpDir()) {
			char path[1024];
			snprintf(path, sizeof(path), "%s/%s-%016llx.g11.krn", dir, kind, static_cast<unsigned long long>(key));
			if (FILE *f = fopen(path, "wb")) {
				fwrite(program, 1, size, f);
				fclose(f);
			}
			snprintf(path, sizeof(path), "%s/%s-%016llx.g12.krn", dir, kind, static_cast<unsigned long long>(key));
			if (FILE *f = fopen(path, "wb")) {
				fwrite(g12->data(), 1, g12->size(), f);
				fclose(f);
			}
		}
	}
	gPrograms[key] = g12;
	pthread_mutex_unlock(&gLock);
	return g12;
}

template <int I>
uint64_t shaderInit(void *self, void *wa) {
	const uint64_t r = gOrigInit[I](self, wa);
	auto *o = static_cast<uint8_t *>(self);
	// initialize also sums the program sizes into +0x50 (total) and +0x54
	// (total plus alignment slack), which setupDatabufferSpace reserves in the
	// instruction heap before writePSState/... copy the programs. Left at the
	// Gen11 sizes, a draw could start a larger translation near the end of the
	// 1 MiB heap: the copy ran past it, the kernel read back as zeros and the
	// RCS hung (WindowServer's 443 KB blend ubershader, ~half the boots).
	int64_t grown = 0;
	if (kShaderClasses[I].pixel) {
		for (int simd = 0; simd < 3; simd++) {
			auto **program = reinterpret_cast<const uint8_t **>(o + 0xc8 + simd * 8);
			auto *size = reinterpret_cast<uint32_t *>(o + 0xe0 + simd * 4);
			if (const auto *g12 = translateProgram(*program, *size, "pixel")) {
				*program = g12->data();
				grown += static_cast<int64_t>(g12->size()) - *size;
				*size = static_cast<uint32_t>(g12->size());
			}
		}
	} else {
		auto **program = reinterpret_cast<const uint8_t **>(o + 0x78);
		auto *size = reinterpret_cast<uint32_t *>(o + 0x80);
		if (const auto *g12 = translateProgram(*program, *size, kShaderClasses[I].name)) {
			*program = g12->data();
			grown += static_cast<int64_t>(g12->size()) - *size;
			*size = static_cast<uint32_t>(g12->size());
		}
	}
	for (size_t at : {0x50, 0x54})
		if (auto *total = reinterpret_cast<uint32_t *>(o + at); *total)
			*total = static_cast<uint32_t>(*total + grown);
	return r;
}
const Initialize kShaderInit[4] = {shaderInit<0>, shaderInit<1>, shaderInit<2>, shaderInit<3>};

// Built-in raw Gen11 kernels copied with fixed sizes: IGRenderClearEncoder::
// writePSState (IGClear3DKernel_rt{1..8}_simd{8,16}) and IGAccelBlitCommand
// Encoder::updateBlitKernels (IGBLL::IGBlit3DKernel_*, fixed heap slots).
// They are rewritten in place (zero padded); a few only fit without the
// compiler's dbg0 clear.
const struct {
	uint64_t address;
	uint32_t size;
} kBuiltinKernels[] = {
	{0x7ffb0ce8b6a0, 320}, {0x7ffb0ce8b7e0, 256}, {0x7ffb0ce8b8e0, 256}, {0x7ffb0ce8b9e0, 512},
	{0x7ffb0ce8bbe0, 512}, {0x7ffb0ce8bde0, 704}, {0x7ffb0ce8c0a0, 704}, {0x7ffb0ce8c360, 128},
	{0x7ffb0ce8c3e0, 128}, {0x7ffb0ce8c460, 256}, {0x7ffb0ce8c560, 384}, {0x7ffb0ce8c6e0, 384},
	{0x7ffb0ce8c860, 448}, {0x7ffb0ce8ca20, 448}, {0x7ffb0ce8cbe0, 640}, {0x7ffb0ce8ce60, 640},
	// IGBlit3DKernel_*
	{0x7ffb0cfdfc10, 448}, {0x7ffb0cfdfdd0, 192}, {0x7ffb0cfdfe90, 448}, {0x7ffb0cfe0050, 448}, {0x7ffb0cfe0210, 448},
	{0x7ffb0cfe03d0, 320}, {0x7ffb0cfe0510, 640}, {0x7ffb0cfe0790, 1024}, {0x7ffb0cfe0b90, 256}, {0x7ffb0cfe0c90, 256},
	{0x7ffb0cfe0d90, 256}, {0x7ffb0cfe0e90, 256}, {0x7ffb0cfe0f90, 256}, {0x7ffb0cfe1090, 320}, {0x7ffb0cfe11d0, 320},
	{0x7ffb0cfe1310, 384}, {0x7ffb0cfe5470, 256}, {0x7ffb0cfe5570, 448}, {0x7ffb0cfe5730, 384}, {0x7ffb0cfe58b0, 384},
	{0x7ffb0cfe5a30, 256}, {0x7ffb0cfe5b30, 256}, {0x7ffb0cfe5c30, 256}, {0x7ffb0cfe5d30, 320}, {0x7ffb0cfe5e70, 640},
	{0x7ffb0cfe60f0, 256}, {0x7ffb0cfe61f0, 448}, {0x7ffb0cfe63b0, 1856}, {0x7ffb0cfe6af0, 320}, {0x7ffb0cfe6c30, 384},
	{0x7ffb0cfe6db0, 448}, {0x7ffb0cfe6f70, 512}, {0x7ffb0cfe7170, 320}, {0x7ffb0cfe72b0, 320}, {0x7ffb0cfe73f0, 320},
	{0x7ffb0cfe7530, 320},
};

void translateBuiltins(uint64_t slide) {
	unsigned done = 0;
	for (const auto &k : kBuiltinKernels) {
		auto *p = reinterpret_cast<uint8_t *>(k.address + slide);
		std::vector<uint8_t> g12;
		std::string err;
		std::string text;
		bool ok = nyTranslateGen11(p, k.size, g12, err, &text);
		if (ok && g12.size() > k.size)
			ok = nyTranslateGen11(p, k.size, g12, err, &text, true);
		if (!ok || g12.size() > k.size) {
			if (const char *dir = dumpDir()) {
				char path[1024];
				snprintf(path, sizeof(path), "%s/builtin-%llx.in", dir, k.address);
				if (FILE *f = fopen(path, "wb")) {
					fwrite(p, 1, k.size, f);
					fclose(f);
				}
				snprintf(path, sizeof(path), "%s/builtin-%llx.asm", dir, k.address);
				if (FILE *f = fopen(path, "w")) {
					fputs(text.c_str(), f);
					fclose(f);
				}
			}
			os_log_error(gLog, "nymtl: built-in kernel %#llx: %{public}s", k.address, err.empty() ? "too big" : err.c_str());
			continue;
		}
		const mach_vm_address_t first = reinterpret_cast<mach_vm_address_t>(p) & ~0xFFFULL;
		const mach_vm_size_t span = ((reinterpret_cast<mach_vm_address_t>(p) + k.size + 0xFFF) & ~0xFFFULL) - first;
		vm_region_basic_info_data_64_t info {};
		if (mach_vm_protect(mach_task_self(), first, span, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
			os_log_error(gLog, "nymtl: built-in kernel %#llx not writable", k.address);
			continue;
		}
		(void)info;
		memcpy(p, g12.data(), g12.size());
		memset(p + g12.size(), 0, k.size - g12.size());
		mach_vm_protect(mach_task_self(), first, span, 0, VM_PROT_READ);
		done++;
	}
	os_log(gLog, "nymtl: %u/%zu built-in kernels translated", done, sizeof(kBuiltinKernels) / sizeof(kBuiltinKernels[0]));
}

// The 3D init state flag (bit 0 of the context's encoder flags) is cleared
// once render/blit encoders wrote the one-time 3D state (URB/push constant
// allocation, drawing rectangle, GS, WM_HZ_OP, VF statistics, ...).
// Keep it set at the render encoder's initialize and pauseEncoding sites
// so later render submissions on the Gen12 VF don't lose their first draw.
// Leave the blit encoder's clear intact. Mipmap generation can prepare
// several blits in one command stream, and keeping the flag set re-emits
// initializeHWState on each call until it runs past the command buffer.
constexpr uint64_t kClearInitFlag[] {0x7ffb0c9ba065, 0x7ffb0c9c7bf5};
void keepRenderInitState(uint64_t slide) {
	if (getenv("NYMTL_NOINIT"))
		return;
	static const uint8_t kAnd[4] {0x66, 0x83, 0x20, 0xfe}, kNop[4] {0x0f, 0x1f, 0x40, 0x00};
	for (auto address : kClearInitFlag) {
		auto *at = reinterpret_cast<uint8_t *>(address + slide);
		if (memcmp(at, kAnd, sizeof(kAnd))) {
			os_log_error(gLog, "nymtl: init flag clear at %llx changed; 3D init state written once", address);
			continue;
		}
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(at) & ~0xFFFULL;
		if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
			os_log_error(gLog, "nymtl: cannot make %llx writable", address);
			continue;
		}
		memcpy(at, kNop, sizeof(kNop));
		mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	}
	// With the flag kept set, IGAccelBlitCommandEncoder::preparePipeline takes
	// its initializeHWState branch, which jumps past the blit pipeline
	// templates (SF, RASTER, PS_EXTRA, SBE, SBE_SWIZ, PS, ...). The blit then
	// inherits the last render pipeline's fields: a Metal [[flat]] varying
	// left SBE Constant Interpolation set, so the copy's texture coordinate
	// became flat and every pixel read one texel. Continue into the template
	// path after initializeHWState instead (it needs only rbx/r12/r15 and the
	// dirty mask already stored at -0x30(%rbp)).
	constexpr uint64_t kBlitInitJump = 0x7ffb0ca00167;
	static const uint8_t kOld[5] {0xe9, 0x36, 0x06, 0x00, 0x00}, kNew[5] {0xe9, 0x80, 0x01, 0x00, 0x00};
	auto *at = reinterpret_cast<uint8_t *>(kBlitInitJump + slide);
	if (getenv("NYMTL_NOBLITTPL") || memcmp(at, kOld, sizeof(kOld))) {
		os_log_error(gLog, "nymtl: blit init jump at %llx not patched (%02x %02x %02x %02x %02x, slide %llx)", kBlitInitJump, at[0], at[1],
		             at[2], at[3], at[4], slide);
		return;
	}
	const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(at) & ~0xFFFULL;
	if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
		os_log_error(gLog, "nymtl: cannot make %llx writable", kBlitInitJump);
		return;
	}
	memcpy(at, kNew, sizeof(kNew));
	mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
}

void hookShaderInfo(uint64_t slide) {
	for (int i = 0; i < 4; i++) {
		auto *slot = reinterpret_cast<uint64_t *>(kShaderClasses[i].vtable + slide + 0x10);
		if (*slot != kShaderClasses[i].initialize + slide) {
			os_log_error(gLog, "nymtl: %{public}s ShaderInfo vtable differs; graphics shaders stay Gen11", kShaderClasses[i].name);
			continue;
		}
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(slot) & ~0xFFFULL;
		if (mach_vm_protect(mach_task_self(), page, 0x1000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
			os_log_error(gLog, "nymtl: cannot make the %{public}s ShaderInfo vtable writable", kShaderClasses[i].name);
			continue;
		}
		gOrigInit[i] = reinterpret_cast<Initialize>(*slot);
		*slot = reinterpret_cast<uint64_t>(kShaderInit[i]);
		mach_vm_protect(mach_task_self(), page, 0x1000, 0, VM_PROT_READ);
	}
	os_log(gLog, "nymtl: ShaderInfo initializers hooked");
}

} // namespace

uint64_t gSlide;
namespace {
void translateBuiltins(uint64_t slide);
// IGA's tables are C++ globals, initialized only after this bundle's
// constructor: translate the built-in kernels on first use instead.
void ensureBuiltins() {
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		if (gSlide)
			translateBuiltins(gSlide);
	});
}
}

// IGAccelBlitCommandEncoder::updateBlitKernels copies the IGBlit3DKernel_*
// arrays into the kernel heap, possibly before parsePropertyListFile.
extern "C" {
uint64_t nyBlitResume;
void nyOrigUpdateBlitKernels(void *);
}
__asm__(".text\n"
        ".globl _nyOrigUpdateBlitKernels\n"
        "_nyOrigUpdateBlitKernels:\n"
        "  pushq %rbp\n"
        "  movq %rsp, %rbp\n"
        "  pushq %r15\n"
        "  pushq %r14\n"
        "  pushq %r13\n"
        "  pushq %r12\n"
        "  pushq %rbx\n"
        "  jmpq *_nyBlitResume(%rip)\n");
extern "C" void nyUpdateBlitKernels(void *encoder) {
	ensureBuiltins();
	nyOrigUpdateBlitKernels(encoder);
}

// Gen12 compression (CCS) needs the AUX translation table, which this
// driver never programs; HiZ formats differ too. The driver's own debug
// switches turn both off: force them after it parses its property list.
namespace {
IMP gOrigParsePlist;

void setDeviceSwitch(id device, const char *name) {
	Ivar ivar = class_getInstanceVariable(object_getClass(device), name);
	if (ivar)
		*(reinterpret_cast<uint8_t *>((__bridge void *)device) + ivar_getOffset(ivar)) = 1;
	else
		os_log_error(gLog, "nymtl: no %{public}s switch", name);
}

void nyParsePlist(id self, SEL sel) {
	reinterpret_cast<void (*)(id, SEL)>(gOrigParsePlist)(self, sel);
	ensureBuiltins();
	setDeviceSwitch(self, "bRenderCmpDisable");
	setDeviceSwitch(self, "bHizDisable");
}

// The driver keys binary archives on subType 0x110000 + 0x800/0x600 + revision
// and on "INTEL_ICL_<cfg>_<revision>", and passes the revision to the compiler.
// libGPUCompilerImpl only knows revision 7 (the shipping ICL stepping), so the
// VF's revision fails every archive with "cannot find info about 'unknown'
// arch". The revision is byte 0 of the hwInfo the driver fetches with
// IOConnectCallStructMethod(selector 0x18, 0x288 bytes); report 7 to Apple's
// Metal driver only. The kernel driver's stepping workarounds are untouched.
constexpr uint32_t kHwInfoSelector = 0x18, kArchiveRevision = 7;
constexpr size_t kHwInfoSize = 0x288;
using StructMethod = kern_return_t (*)(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);
StructMethod gStructMethod;
uintptr_t gAppleText, gAppleTextEnd;

kern_return_t nyStructMethod(mach_port_t conn, uint32_t sel, const void *in, size_t inSize, void *out, size_t *outSize) {
	const kern_return_t kr = gStructMethod(conn, sel, in, inSize, out, outSize);
	const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
	if (!kr && sel == kHwInfoSelector && out && outSize && *outSize == kHwInfoSize &&
		caller >= gAppleText && caller < gAppleTextEnd) {
		auto *rev = static_cast<uint8_t *>(out);
		if (*rev != kArchiveRevision) {
			os_log(gLog, "nymtl: hwInfo revision %u -> %u (binary archives)", *rev, kArchiveRevision);
			*rev = kArchiveRevision;
		}
	}
	return kr;
}

void hookHwInfoRevision(void *apple) {
	Dl_info info {};
	void *structMethod = dlsym(RTLD_DEFAULT, "IOConnectCallStructMethod");
	void *anchor = dlsym(apple, kDecodeSymbol);
	if (!structMethod || !anchor || !dladdr(anchor, &info)) {
		os_log_error(gLog, "nymtl: hwInfo hook anchors missing; binary archives fail");
		return;
	}
	auto *mh = static_cast<const mach_header_64 *>(info.dli_fbase);
	unsigned long textSize = 0, stubsSize = 0;
	auto *text = getsectiondata(mh, "__TEXT", "__text", &textSize);
	auto *stubs = getsectiondata(mh, "__TEXT", "__stubs", &stubsSize);
	if (!text || !stubs) {
		os_log_error(gLog, "nymtl: Apple's driver sections missing; binary archives fail");
		return;
	}
	gAppleText = reinterpret_cast<uintptr_t>(text);
	gAppleTextEnd = gAppleText + textSize;
	for (unsigned long i = 0; i + 6 <= stubsSize; i += 6) {
		if (stubs[i] != 0xFF || stubs[i + 1] != 0x25)
			continue;
		int32_t rel;
		memcpy(&rel, stubs + i + 2, 4);
		auto **slot = reinterpret_cast<void **>(stubs + i + 6 + rel);
		if (*slot != structMethod)
			continue;
		mach_vm_address_t region = reinterpret_cast<mach_vm_address_t>(slot);
		mach_vm_size_t regionSize = 0;
		vm_region_basic_info_data_64_t basic {};
		mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t object = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region, &regionSize, VM_REGION_BASIC_INFO_64,
			reinterpret_cast<vm_region_info_t>(&basic), &count, &object))
			basic.protection = VM_PROT_READ;
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(slot) & ~mach_vm_address_t(0xFFF);
		if (mach_vm_protect(mach_task_self(), page, 0x1000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
			os_log_error(gLog, "nymtl: cannot unprotect IOConnectCallStructMethod slot; binary archives fail");
			return;
		}
		gStructMethod = reinterpret_cast<StructMethod>(structMethod);
		*slot = reinterpret_cast<void *>(&nyStructMethod);
		mach_vm_protect(mach_task_self(), page, 0x1000, 0, basic.protection);
		return;
	}
	os_log_error(gLog, "nymtl: IOConnectCallStructMethod stub missing; binary archives fail");
}

// Apple's ICL driver only accepts archive slices built for deployment targets
// 13-15 (its last updated releases), so on 26 every serialized archive misses
// and recompiles. A slice whose compiler plugin version equals the running
// driver's came from this exact compiler; accept it.
IMP gOrigSliceCompatible;

BOOL nySliceCompatible(id self, SEL sel, uint32_t target, uint32_t platform, uint32_t sdk, uint32_t plugin) {
	if (reinterpret_cast<BOOL (*)(id, SEL, uint32_t, uint32_t, uint32_t, uint32_t)>(gOrigSliceCompatible)(self, sel, target, platform, sdk, plugin))
		return YES;
	Ivar archIvar = class_getInstanceVariable(object_getClass(self), "_targetDeviceArchitecture");
	id arch = archIvar ? object_getIvar(self, archIvar) : nil;
	if (!arch || ![arch respondsToSelector:sel_registerName("driverVersion")])
		return NO;
	const auto driver = static_cast<uint32_t>(reinterpret_cast<uint64_t (*)(id, SEL)>(objc_msgSend)(arch, sel_registerName("driverVersion")));
	return platform == 1 && plugin && plugin == driver;
}

void hookSliceCompatible() {
	Class cls = objc_getClass("MTLIGAccelDevice");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("isVendorSliceCompatibleWithDeploymentTarget:platform:sdkVersion:compilerPluginVersion:")) : nullptr;
	if (!m) {
		os_log_error(gLog, "nymtl: vendor slice check missing; serialized archives recompile");
		return;
	}
	gOrigSliceCompatible = method_setImplementation(m, reinterpret_cast<IMP>(nySliceCompatible));
}

// hwCLCaps[0] is the hardware thread count of the ICL configuration Apple's
// driver sees (8 subslices x 8 EUs x 7 = 448). It sizes the per-thread private
// memory and scratch buffers, indexed by the thread's FFTID, and MEDIA_VFE_STATE's
// thread limit. Gen12LP FFTIDs reach 6 DSS x 16 EUs x 7 = 672: threads past 448
// wrote stacks (function calls) beyond the buffer and faulted.
constexpr uint32_t kGen12HwThreads = 6 * 16 * 7;
IMP gOrigInitDevice;

uintptr_t nyInitDevice(id self, SEL sel, void *a, void *b) {
	const uintptr_t r = reinterpret_cast<uintptr_t (*)(id, SEL, void *, void *)>(gOrigInitDevice)(self, sel, a, b);
	if (Ivar caps = class_getInstanceVariable(object_getClass(self), "hwCLCaps")) {
		auto *threads = reinterpret_cast<uint32_t *>(reinterpret_cast<uint8_t *>((__bridge void *)self) + ivar_getOffset(caps));
		if (*threads && *threads < kGen12HwThreads) {
			os_log(gLog, "nymtl: hardware threads %u -> %u", *threads, kGen12HwThreads);
			*threads = kGen12HwThreads;
		}
	}
	return r;
}

void hookThreadCount() {
	Class cls = objc_getClass("MTLIGAccelDevice");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("initializeDevice:sharedRef:")) : nullptr;
	if (!m) {
		os_log_error(gLog, "nymtl: -[MTLIGAccelDevice initializeDevice:sharedRef:] missing; private memory sized for ICL");
		return;
	}
	gOrigInitDevice = method_setImplementation(m, reinterpret_cast<IMP>(nyInitDevice));
}

// Compute relocations: -[MTLIGComputePipelineState patchInstructionStateHeap]
// writes symbol addresses at offsets from Apple's relocation records (the
// compiler's Gen11 offsets), not from the kernel's patch list. Before it runs,
// move each record to the main kernel's translated offset. Record: list node
// of mRelocationMap[mSIMDSelect], offset at +0x43c (25G332 driver). Its site
// base (+0x844) is where the main kernel landed in the fixed heap, not 0;
// records are only made for main kernel sites (function libraries'
// relocations go through their patch lists).
constexpr size_t kNodeNext = 8, kNodeOffset = 0x43c;
IMP gOrigPatchISH;
std::unordered_map<const void *, uint32_t> gRemappedNodes; // node -> offset we wrote

ptrdiff_t ivarOffset(id obj, const char *name) {
	Ivar iv = class_getInstanceVariable(object_getClass(obj), name);
	return iv ? ivar_getOffset(iv) : -1;
}

void nyPatchISH(id self, SEL sel) {
	const ptrdiff_t mapAt = ivarOffset(self, "mRelocationMap"), simdAt = ivarOffset(self, "mSIMDSelect"),
	                binAt = ivarOffset(self, "chalDecodedKernelBinaries");
	auto *o = reinterpret_cast<uint8_t *>((__bridge void *)self);
	if (mapAt >= 0 && simdAt >= 0 && binAt >= 0) {
		pthread_mutex_lock(&gLock);
		const RelocMap *main = nullptr;
		for (int i = 0; i < 3 && !main; i++) {
			auto it = gInfoRelocs.find(*reinterpret_cast<void **>(o + binAt + 8 * i));
			if (it != gInfoRelocs.end())
				main = it->second;
		}
		const uint32_t simd = *reinterpret_cast<uint32_t *>(o + simdAt);
		auto *head = o + mapAt + simd * 24;
		unsigned moved = 0, missing = 0;
		for (auto *n = *reinterpret_cast<uint8_t **>(head + kNodeNext); main && n && n != head; n = *reinterpret_cast<uint8_t **>(n + kNodeNext)) {
			auto *offset = reinterpret_cast<uint32_t *>(n + kNodeOffset);
			auto done = gRemappedNodes.find(n);
			if (done != gRemappedNodes.end() && done->second == *offset)
				continue;
			auto r = main->find(*offset);
			if (r == main->end()) {
				missing++;
				continue;
			}
			*offset = r->second;
			gRemappedNodes[n] = r->second;
			moved++;
		}
		pthread_mutex_unlock(&gLock);
		if (moved || missing)
			os_log_with_type(gLog, missing ? OS_LOG_TYPE_ERROR : OS_LOG_TYPE_DEFAULT, "nymtl: compute relocations moved %u, unknown %u", moved, missing);
	}
	reinterpret_cast<void (*)(id, SEL)>(gOrigPatchISH)(self, sel);
}

void hookComputeRelocations() {
	Class cls = objc_getClass("MTLIGComputePipelineState");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("patchInstructionStateHeap")) : nullptr;
	if (!m) {
		os_log_error(gLog, "nymtl: -[MTLIGComputePipelineState patchInstructionStateHeap] missing; function calls stay unpatched");
		return;
	}
	gOrigPatchISH = method_setImplementation(m, reinterpret_cast<IMP>(nyPatchISH));
}

void hookDeviceSwitches() {
	Class cls = objc_getClass("MTLIGAccelDevice");
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName("parsePropertyListFile")) : nullptr;
	if (!m) {
		os_log_error(gLog, "nymtl: -[MTLIGAccelDevice parsePropertyListFile] missing; compression stays on");
		return;
	}
	gOrigParsePlist = method_setImplementation(m, reinterpret_cast<IMP>(nyParsePlist));
	os_log(gLog, "nymtl: render compression and HiZ forced off");
}

// Apple's ICL driver leaves Surface Pitch 0 (field 0x3FFFF = 256 KiB rows) in
// the surface states of WindowServer's display surfaces; every copy out of
// them (ScreenCaptureKit, Looking Glass) samples garbage, and render writes
// run past the surface. Patch the texture's cached states (which the driver
// copies into binding tables and the bindless heap) with the resource pitch.
// MTLIGAccelTexture: m_Info at 576 -> hwSurfaceState 584, hwSurfaceStateTarget
// 648, resInfo.pitch 864 (checked against Apple's ivar layout at load).
constexpr size_t kInfoOffset = 576, kStateOffset = 584, kTargetOffset = 648, kResPitchOffset = 864;
IMP gOrigInitHWState, gOrigGenTarget;

void fixStatePitch(id self, size_t offset, const char *which) {
	auto *o = reinterpret_cast<uint8_t *>((__bridge void *)self);
	auto *ss = reinterpret_cast<uint32_t *>(o + offset);
	if ((ss[3] & 0x3FFFF) != 0x3FFFF || (ss[0] >> 29) != 1)
		return;
	const uint32_t fmt = (ss[0] >> 18) & 0x1FF;
	const uint32_t bpp = fmt < 0x80 ? 16 : fmt < 0xC0 ? 8 : fmt < 0x100 ? 4 : fmt < 0x140 ? 2 : 1;
	const uint32_t res = *reinterpret_cast<const uint32_t *>(o + kResPitchOffset);
	const uint32_t width = (ss[2] & 0x3FFF) + 1;
	const uint32_t pitch = res && res >= width * bpp && res < 0x40000 ? res : (width * bpp + 127) & ~127U;
	ss[3] = (ss[3] & ~0x3FFFFU) | (pitch - 1);
	static int logs = 0;
	if (logs++ < 8)
		os_log(gLog, "nymtl: %{public}s pitch 0 -> %u (w %u fmt %x tile %u res %u)", which, pitch, width, fmt, (ss[0] >> 12) & 3, res);
}

void nyInitHWState(id self, SEL sel, id arg) {
	reinterpret_cast<void (*)(id, SEL, id)>(gOrigInitHWState)(self, sel, arg);
	fixStatePitch(self, kStateOffset, "state");
	fixStatePitch(self, kTargetOffset, "target");
}

void nyGenTarget(id self, SEL sel) {
	reinterpret_cast<void (*)(id, SEL)>(gOrigGenTarget)(self, sel);
	fixStatePitch(self, kTargetOffset, "target");
}

void hookSurfaceStates() {
	Class cls = objc_getClass("MTLIGAccelTexture");
	Ivar info = cls ? class_getInstanceVariable(cls, "m_Info") : nullptr;
	if (!info || ivar_getOffset(info) != kInfoOffset) {
		os_log_error(gLog, "nymtl: MTLIGAccelTexture layout changed; display surface pitch left alone");
		return;
	}
	Method a = class_getInstanceMethod(cls, sel_registerName("initializeHWSurfaceState:"));
	Method b = class_getInstanceMethod(cls, sel_registerName("generateSurfaceStateTarget"));
	if (a)
		gOrigInitHWState = method_setImplementation(a, reinterpret_cast<IMP>(nyInitHWState));
	if (b)
		gOrigGenTarget = method_setImplementation(b, reinterpret_cast<IMP>(nyGenTarget));
	os_log(gLog, "nymtl: surface state pitch hooks %d %d", a != nullptr, b != nullptr);
}
} // namespace

// MPS picks its Intel device class by CPUID.7:EBX.SGX: Ice Lake has SGX, but the
// VM's host CPU (11th gen) does not, and MPS then takes a class whose NDArray
// matmul encodes through an MPSMatrixMultiplication it never creates (MPSGraph
// matmul and MPSNDArrayMatrixMultiplication wrote nothing). Take the SGX branch.
namespace {
void classifyMpsDevice(const mach_header *, intptr_t) {
	auto *fn = static_cast<uint8_t *>(dlsym(RTLD_DEFAULT, "_ZN9MPSDevice12GetMPSDeviceEPU19objcproto9MTLDevice11objc_object"));
	uint8_t *at = nullptr;
	for (size_t i = 0; fn && i + 2 < 0x1800 && !at; i++)
		if (fn[i] == 0x0f && fn[i + 1] == 0xa2) // cpuid
			for (size_t j = i + 2; j < i + 0x30; j++)
				if (!memcmp(fn + j, "\xf6\xc3\x04\x0f\x85", 5)) { // testb $4,%bl; jne rel32
					at = fn + j + 3;
					break;
				}
	if (!at) {
		os_log_error(gLog, "nymtl: MPS device class check not found; NDArray matmul may not run");
		return;
	}
	const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(at) & ~0xFFFULL;
	if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
		return;
	at[0] = 0x90; // nop; jmp rel32 (same displacement, one byte later)
	at[1] = 0xe9;
	mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	os_log(gLog, "nymtl: MPS uses the Ice Lake device class");
}

// AppleGVA's H.264 encoder takes per-model switches from its Info.plist
// ("System Support", read with CFDictionaryGetValue); "allowFrameReordering"
// false makes it encode I and P pictures only, as on Macs listed with it.
// nyva runs H.264 encode on Tahoe's ICL VA driver, whose Gen11 VDEnc code
// rejects B pictures (CodechalVdencAvcStateG11::SetPictureStructs), so the
// encoder failed at the first B picture. Gen12 VDEnc cannot encode them either:
// Intel's driver reports no H.264 list 1 reference for VDEnc before Xe-LPM+
// (Meteor Lake); with the driver's checks bypassed, a B picture hung VDEnc. "hweBGRA" false likewise: with it the
// driver converts BGRA input with its VPHAL media kernels (Gen11 ISA, which the
// kext drops), and their completion events never signal (the encoder stops
// after 32 frames). Answer false for these keys through
// AppleGVA's own import only (nyva's /Users/Shared/nyva-tgl turns it off).
using DictionaryGet = const void *(*)(CFDictionaryRef, const void *);
DictionaryGet gDictionaryGet;
const void *gvaDictionaryGet(CFDictionaryRef dictionary, const void *key) {
	if (key && CFGetTypeID(key) == CFStringGetTypeID() &&
	    (CFEqual(static_cast<CFStringRef>(key), CFSTR("allowFrameReordering")) || CFEqual(static_cast<CFStringRef>(key), CFSTR("hweBGRA"))))
		return kCFBooleanFalse;
	return gDictionaryGet(dictionary, key);
}
void noGvaFrameReordering(const mach_header *mh) {
	if (access("/Users/Shared/nyva-tgl", F_OK) == 0)
		return;
	void *get = dlsym(RTLD_DEFAULT, "CFDictionaryGetValue");
	unsigned long stubsSize = 0;
	auto *stubs = getsectiondata(reinterpret_cast<const mach_header_64 *>(mh), "__TEXT", "__stubs", &stubsSize);
	for (unsigned long i = 0; get && stubs && i + 6 <= stubsSize; i += 6) {
		if (stubs[i] != 0xFF || stubs[i + 1] != 0x25)
			continue;
		int32_t rel;
		memcpy(&rel, stubs + i + 2, 4);
		auto **slot = reinterpret_cast<void **>(stubs + i + 6 + rel);
		if (*slot != get)
			continue;
		mach_vm_address_t region = reinterpret_cast<mach_vm_address_t>(slot);
		mach_vm_size_t regionSize = 0;
		vm_region_basic_info_data_64_t basic {};
		mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t object = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region, &regionSize, VM_REGION_BASIC_INFO_64,
			reinterpret_cast<vm_region_info_t>(&basic), &count, &object))
			basic.protection = VM_PROT_READ;
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(slot) & ~mach_vm_address_t(0xFFF);
		if (mach_vm_protect(mach_task_self(), page, 0x1000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
			os_log_error(gLog, "nymtl: cannot unprotect AppleGVA's CFDictionaryGetValue slot; H.264 B frames stay on");
			return;
		}
		gDictionaryGet = reinterpret_cast<DictionaryGet>(get);
		*slot = reinterpret_cast<void *>(&gvaDictionaryGet);
		mach_vm_protect(mach_task_self(), page, 0x1000, 0, basic.protection);
		os_log(gLog, "nymtl: AppleGVA H.264 encode without frame reordering");
		return;
	}
	os_log_error(gLog, "nymtl: AppleGVA CFDictionaryGetValue stub missing; H.264 B frames stay on");
}

// Espresso (Core ML NeuralNetwork models, Vision) moves every network to the
// CPU when kern.hv_vmm_present is set: "VM detected: Adjusted requested
// context ... (eng=0 dev=-1)". The VM has a real GPU. Its two cached checks
// (Espresso::hardware::is_virtual_machine, is_espresso_running_on_virtual_
// apple_machine) are blocks: lea rdi,"kern.hv_vmm_present"; sysctlbyname;
// test eax,eax; jne skip; mov eax,[rbp-4]; mov result,eax. Never store, and
// clear a result stored before this bundle loaded. Only Espresso is changed;
// the sysctl stays set for its ~50 other readers. Lilu's user patcher cannot
// do this at exec: it reads the target from disk, and Espresso exists only in
// the shared cache. A network created before the process first used Metal
// therefore still runs on the CPU.
void unflagEspressoVm(const mach_header *mh) {
	unsigned long textSize = 0, strSize = 0;
	auto *mh64 = reinterpret_cast<const mach_header_64 *>(mh);
	auto *text = getsectiondata(mh64, "__TEXT", "__text", &textSize);
	auto *strs = getsectiondata(mh64, "__TEXT", "__cstring", &strSize);
	static const char kName[] = "kern.hv_vmm_present";
	const uint8_t *name = nullptr;
	for (unsigned long i = 0; strs && i + sizeof(kName) <= strSize && !name; i++)
		if (!memcmp(strs + i, kName, sizeof(kName)) && (!i || !strs[i - 1]))
			name = strs + i;
	unsigned patched = 0;
	for (unsigned long i = 0; name && i + 40 <= textSize; i++) {
		uint8_t *p = text + i;
		int32_t rel;
		if (p[0] != 0x48 || p[1] != 0x8d || p[2] != 0x3d) // lea rdi,[rip+rel32]
			continue;
		memcpy(&rel, p + 3, 4);
		if (p + 7 + rel != name)
			continue;
		// xor ecx,ecx; xor r8d,r8d; call; test eax,eax; jne; mov eax,[rbp-4]; mov [rip+rel32],eax
		if (memcmp(p + 7, "\x31\xc9\x45\x31\xc0\xe8", 6) || memcmp(p + 17, "\x85\xc0\x75", 3) ||
		    memcmp(p + 21, "\x8b\x45\xfc\x89\x05", 5))
			continue;
		memcpy(&rel, p + 26, 4);
		*reinterpret_cast<int32_t *>(p + 30 + rel) = 0;
		const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(p + 19) & ~0xFFFULL;
		if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY))
			continue;
		p[19] = 0xeb; // jne -> jmp
		mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		patched++;
	}
	if (patched != 2)
		os_log_error(gLog, "nymtl: Espresso VM checks patched %u/2", patched);
	else
		os_log(gLog, "nymtl: Espresso keeps the GPU in the VM");
}

void imageAdded(const mach_header *mh, intptr_t slide) {
	Dl_info info {};
	if (!dladdr(mh, &info) || !info.dli_fname)
		return;
	if (strstr(info.dli_fname, "/MPSCore.framework/"))
		classifyMpsDevice(mh, slide);
	else if (strstr(info.dli_fname, "/Espresso.framework/"))
		unflagEspressoVm(mh);
	else if (strstr(info.dli_fname, "/AppleGVA.framework/"))
		noGvaFrameReordering(mh);
}
} // namespace

__attribute__((constructor)) static void nymtlInit() {
	gLog = os_log_create("dev.umeow0716.NootedYellow.iclmtl", "nymtl");
	_dyld_register_func_for_add_image(imageAdded);
	void *apple = dlopen(kAppleDriver, RTLD_NOW | RTLD_GLOBAL);
	if (!apple) {
		os_log_error(gLog, "nymtl: cannot load Apple's driver: %{public}s", dlerror());
		return;
	}
	hookDeviceSwitches();
	hookHwInfoRevision(apple);
	hookSliceCompatible();
	hookThreadCount();
	hookComputeRelocations();
	hookSurfaceStates();
	auto *target = static_cast<uint8_t *>(dlsym(apple, kDecodeSymbol));
	if (!target || memcmp(target, kPrologue, sizeof(kPrologue))) {
		os_log_error(gLog, "nymtl: decodeKernelBinary missing or changed; kernels stay Gen11");
		return;
	}
	nyDecodeResume = reinterpret_cast<uint64_t>(target + sizeof(kPrologue));
	uint8_t jump[13] = {0x48, 0xB8}; // movabs rax, hook; jmp rax; nop
	const uint64_t hook = reinterpret_cast<uint64_t>(&nyDecodeKernelBinary);
	memcpy(jump + 2, &hook, 8);
	jump[10] = 0xFF;
	jump[11] = 0xE0;
	jump[12] = 0x90;
	const mach_vm_address_t page = reinterpret_cast<mach_vm_address_t>(target) & ~0xFFFULL;
	if (mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
		os_log_error(gLog, "nymtl: cannot make decodeKernelBinary writable");
		return;
	}
	memcpy(target, jump, sizeof(jump));
	mach_vm_protect(mach_task_self(), page, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	os_log(gLog, "nymtl: decodeKernelBinary hooked; Gen11 kernels are translated for Gen12");
	hookShaderInfo(reinterpret_cast<uint64_t>(target) - kDecodeKernelBinary);
	gSlide = reinterpret_cast<uint64_t>(target) - kDecodeKernelBinary;
	// Same 13-byte prologue: route updateBlitKernels through nyUpdateBlitKernels.
	auto *blit = reinterpret_cast<uint8_t *>(kUpdateBlitKernels + gSlide);
	if (memcmp(blit, kPrologue, sizeof(kPrologue))) {
		os_log_error(gLog, "nymtl: updateBlitKernels changed; blit kernels translated late");
		return;
	}
	nyBlitResume = reinterpret_cast<uint64_t>(blit + sizeof(kPrologue));
	const uint64_t blitHook = reinterpret_cast<uint64_t>(&nyUpdateBlitKernels);
	memcpy(jump + 2, &blitHook, 8);
	const mach_vm_address_t blitPage = reinterpret_cast<mach_vm_address_t>(blit) & ~0xFFFULL;
	if (mach_vm_protect(mach_task_self(), blitPage, 0x2000, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY)) {
		os_log_error(gLog, "nymtl: cannot make updateBlitKernels writable");
		return;
	}
	memcpy(blit, jump, sizeof(jump));
	mach_vm_protect(mach_task_self(), blitPage, 0x2000, 0, VM_PROT_READ | VM_PROT_EXECUTE);
	keepRenderInitState(gSlide);
}
