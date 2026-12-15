//  Copyright © 2026 Stezza @ inc. Licensed under the Thou Shalt Not Profit License version 1.0. See LICENSE for
//  details.
#include "kern_vf_internal.hpp"
#include <sys/sysctl.h>

// After a GuC context reset the image holds the saved state: log where the
// ring stopped and which batch it was in.
// The leaf PTE of a GPU virtual address in a 4-level PPGTT (0 if unmapped).
// V386: 1 GB / 2 MB entries (PS, bit 7) end the walk; the result is then the
// 4 KB frame's address within the large page. chain gets each level's entry.
// XNU's physical aperture (all of RAM mapped write-back): the gate reads page
// tables and GPU state through it. Creating and tearing down an IOMemoryMap
// per access cost ~11 ms per batch (TLB shootdown IPIs to every vCPU).
static uint8_t *gVfPhysmap;
static uint64_t gVfPhysmapSize;

void vfPhysInit(KernelPatcher &p) {
	auto *base = reinterpret_cast<uint64_t *>(p.solveSymbol(KernelPatcher::KernelID, "_physmap_base"));
	p.clearError();
	auto *max = reinterpret_cast<uint64_t *>(p.solveSymbol(KernelPatcher::KernelID, "_physmap_max"));
	p.clearError();
	if (base && max && *base && *max > *base) {
		gVfPhysmap = reinterpret_cast<uint8_t *>(*base);
		gVfPhysmapSize = *max - *base;
	}
	SYSLOG("nyellow", "VFPHYS: physmap %p size %llx", gVfPhysmap, static_cast<unsigned long long>(gVfPhysmapSize));
}

// A kernel pointer to a physical page, or null (then map it).
static inline volatile uint8_t *vfPhysPage(uint64_t pa) {
	if (!gVfPhysmap)
		return nullptr;
	return pa + PAGE_SIZE <= gVfPhysmapSize ? gVfPhysmap + (pa & ~0xFFFULL) : nullptr;
}

uint64_t vfPpgttLeaf(uint64_t root, uint64_t va, uint64_t *chain) {
	uint64_t table = root & 0x7FFFFFF000ULL, entry = 0;
	for (uint32_t level = 0; table && level < 4; level++) {
		const uint32_t index = (va >> (39 - 9 * level)) & 511;
		if (auto *page = vfPhysPage(table)) {
			entry = reinterpret_cast<volatile uint64_t *>(page)[index];
		} else {
			auto *desc = IOMemoryDescriptor::withPhysicalAddress(table, PAGE_SIZE, kIODirectionIn);
			auto *map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly) : nullptr;
			entry = map ? reinterpret_cast<volatile uint64_t *>(map->getVirtualAddress())[index] : 0;
			OSSafeReleaseNULL(map);
			OSSafeReleaseNULL(desc);
		}
		if (chain)
			chain[level] = entry;
		if (!(entry & 1))
			return 0;
		if ((level == 1 || level == 2) && (entry & 0x80)) {
			const uint64_t size = 1ULL << (39 - 9 * level);
			return ((entry & 0x7FFFFFF000ULL & ~(size - 1)) + (va & (size - 1) & ~0xFFFULL)) | (entry & 0xFFF);
		}
		table = level < 3 ? (entry & 0x7FFFFFF000ULL) : 0;
	}
	return entry;
}

// Copy dwords at a GPU virtual address of a 4-level PPGTT (false if unmapped).
bool vfPpgttRead(uint64_t root, uint64_t va, uint32_t *out, uint32_t count) {
	for (uint32_t i = 0; i < count;) {
		const uint64_t leaf = vfPpgttLeaf(root, va + i * 4);
		if (!leaf)
			return false;
		IOMemoryDescriptor *desc = nullptr;
		IOMemoryMap *map = nullptr;
		auto *page = reinterpret_cast<volatile uint32_t *>(vfPhysPage(leaf & 0x7FFFFFF000ULL));
		if (!page) {
			desc = IOMemoryDescriptor::withPhysicalAddress(leaf & 0x7FFFFFF000ULL, PAGE_SIZE, kIODirectionIn);
			map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly) : nullptr;
			if (!map) {
				OSSafeReleaseNULL(desc);
				return false;
			}
			page = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
		}
		for (uint32_t k = ((va + i * 4) & 0xFFF) / 4; k < 1024 && i < count; k++)
			out[i++] = page[k];
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(desc);
	}
	return true;
}

// debug.nyva_dump=N: dump the next N video batches (as relocated, V299).
static int gVaDump;
SYSCTL_INT(_debug, OID_AUTO, nyva_dump, CTLFLAG_RW | CTLFLAG_LOCKED, &gVaDump, 0, "");

void vfWakeVideoBatch(uint64_t root, volatile uint32_t *ring, uint32_t ringSize, uint32_t from, uint32_t to) {
	const uint32_t words = ringSize / 4;
	if (!root || !ring || !words || (words & (words - 1)))
		return;
	for (uint32_t i = from / 4 % words, end = to / 4 % words, guard = 0; i != end && guard < 256; i = (i + 1) & (words - 1), guard++) {
		if (ring[i] != 0x18800101)
			continue;
		const uint64_t bb = ring[(i + 1) & (words - 1)] | (static_cast<uint64_t>(ring[(i + 2) & (words - 1)] & 0xFFFF) << 32);
		const uint64_t leaf = vfPpgttLeaf(root, bb);
		if (!leaf || (bb & 0xFFF) > 0xFEC)
			continue;
		IOMemoryDescriptor *desc = nullptr;
		IOMemoryMap *map = nullptr;
		auto *page = vfPhysPage(leaf & 0x7FFFFFF000ULL);
		if (!page) {
			desc = IOMemoryDescriptor::withPhysicalAddress(leaf & 0x7FFFFFF000ULL, PAGE_SIZE, kIODirectionInOut);
			map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
			page = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
		}
		if (page) {
			auto *b = reinterpret_cast<volatile uint32_t *>(page + (bb & 0xFFF));
			static uint32_t dumpedBatches = 0;
			static int vaDumpArg = -1; // no guarded statics in the kext
			if (vaDumpArg < 0)
				vaDumpArg = checkKernelArgument("-nyvadump");
			const bool dumpNow = gVaDump > 0 && b[5] != 0x05000000 && gVaDump--;
			if (dumpNow || (vaDumpArg && b[5] != 0x05000000 && dumpedBatches++ < 3))
				for (uint32_t k = 0; k + 7 < (PAGE_SIZE - (bb & 0xFFF)) / 4 && k < 1024; k += 8) {
					SYSLOG("nyellow", "V299: batch %llx +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", static_cast<unsigned long long>(bb),
					       k * 4, b[k], b[k + 1], b[k + 2], b[k + 3], b[k + 4], b[k + 5], b[k + 6], b[k + 7]);
					bool end = false;
					for (uint32_t e = k; e < k + 8; e++) end |= b[e] == 0x05000000;
					if (end) break;
				}
			if (dumpNow)
				for (uint32_t k = 0; k + 2 < (PAGE_SIZE - (bb & 0xFFF)) / 4 && b[k] != 0x05000000; k++)
					if (b[k] == 0x73820077 || b[k] == 0x7383001B) {
						const uint64_t va = b[k + 1] | (static_cast<uint64_t>(b[k + 2] & 0xFFFF) << 32);
						SYSLOG("nyellow", "V299: %08x dw1 %llx pte %llx +4k %llx +1M %llx", b[k], static_cast<unsigned long long>(va),
						       static_cast<unsigned long long>(vfPpgttLeaf(root, va)), static_cast<unsigned long long>(vfPpgttLeaf(root, va + 0x1000)),
						       static_cast<unsigned long long>(vfPpgttLeaf(root, va + 0x100000)));
					}
			// V383: HEVC batches (HCP or HuC pipe mode select) run only when nyva
			// fixed them and marked them (MI_NOOP ID 0x4e47); the rest end at
			// their first dword, so the video engine runs nothing.
			// ICL accelerator: Tahoe's ICL VA driver's own (Gen11) batches start
			// with MI_FLUSH_DW + MI_STORE_DATA_IMM; only those nyva converted
			// (marker at dword 6) may run, the rest hang the Gen12 video engine.
			if (nyKext == NYKext::ICL && b[0] == 0x13000082 && b[5] == 0x10000002 && b[6] != 0x00404E47) {
				static uint32_t gen11Drops = 0;
				if (gen11Drops++ < 8) {
					char self[24] {};
					proc_selfname(self, sizeof(self));
					SYSLOG("nyellow", "ICLVA: dropped unconverted Gen11 video batch %llx (%s)", static_cast<unsigned long long>(bb), self);
				}
				b[0] = 0x05000000;
				__asm__ volatile("clflush (%0)\n\tmfence" :: "r"(&b[0]) : "memory");
			}
			if (b[0] != 0x05000000) {
				const uint32_t room = (PAGE_SIZE - (bb & 0xFFF)) / 4;
				bool marked = false;
				for (uint32_t k = 0; k < room && b[k] != 0x05000000; k++) {
					marked |= b[k] == 0x00404E47;
					if ((b[k] & 0xFFFF0000) != 0x73800000 && (b[k] & 0xFFFF0000) != 0x75800000)
						continue;
					static uint32_t runs = 0, drops = 0;
					if (marked) {
						if (runs++ < 4)
							SYSLOG("nyellow", "V383: HEVC batch %llx marked by nyva", static_cast<unsigned long long>(bb));
						break;
					}
					if (drops++ < 8)
						SYSLOG("nyellow", "V383: dropped HEVC batch %llx (%08x at +%03x)", static_cast<unsigned long long>(bb), b[k], k * 4);
					b[0] = 0x05000000;
					__asm__ volatile("clflush (%0)\n\tmfence" :: "r"(&b[0]) : "memory");
					break;
				}
			}
		}
		OSSafeReleaseNULL(map);
		OSSafeReleaseNULL(desc);
	}
}

// V281: the surface states a hung batch binds to the pixel shader. Takes the
// surface state base from STATE_BASE_ADDRESS and every PS binding table
// pointer in the batch page, and dumps the first entries' RENDER_SURFACE_STATE.
void vfDumpPsSurfaces(uint32_t id, uint64_t root, volatile uint32_t *page, uint64_t &surfaceBase) {
	static uint32_t dumps = 0;
	for (uint32_t i = 0; i + 4 < 1024 && dumps < 48; i++) {
		if (page[i] == 0x61010014 && (page[i + 4] & 1))
			surfaceBase = (page[i + 4] & ~0xFFFU) | (static_cast<uint64_t>(page[i + 5] & 0xFFFF) << 32);
		if (page[i] != 0x782A0000 || !surfaceBase)
			continue;
		uint32_t table[4] {};
		const uint64_t tableVa = surfaceBase + (page[i + 1] & 0xFFFE0);
		if (!vfPpgttRead(root, tableVa, table, 4)) {
			SYSLOG("nyellow", "V281: id=%u binding table %llx unmapped", id, static_cast<unsigned long long>(tableVa));
			continue;
		}
		for (uint32_t e = 0; e < 4 && dumps < 48; e++) {
			uint32_t ss[16] {};
			if (!table[e] || !vfPpgttRead(root, surfaceBase + (table[e] & ~0x3FU), ss, 16))
				continue;
			dumps++;
			const uint64_t surface = ss[8] | (static_cast<uint64_t>(ss[9] & 0xFFFF) << 32);
			// V306: every page the surface spans (pitch x height, Y-tiled rows padded to 32).
			const uint32_t height = ((ss[2] >> 16) & 0x3FFF) + 1, pitch = (ss[3] & 0x3FFFF) + 1;
			const uint64_t bytes = static_cast<uint64_t>(pitch) * (((ss[0] >> 12) & 3) == 3 ? (height + 31) & ~31U : height);
			uint32_t pages = 0, holes = 0;
			uint64_t firstHole = 0;
			for (uint64_t at = surface & ~0xFFFULL; at < surface + bytes && pages < 4096; at += PAGE_SIZE, pages++)
				if (!(vfPpgttLeaf(root, at) & 0x7FFFFFF000ULL) && !holes++) firstHole = at; // absent or scratch-at-0
			SYSLOG("nyellow", "V281: id=%u surface %llx pte=%llx pages=%u unmapped=%u first=%llx", id, static_cast<unsigned long long>(surface),
			       static_cast<unsigned long long>(vfPpgttLeaf(root, surface)), pages, holes, static_cast<unsigned long long>(firstHole));
			SYSLOG("nyellow", "V281: id=%u bt %llx[%u] ss %llx: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
			       id, static_cast<unsigned long long>(tableVa), e,
			       static_cast<unsigned long long>(surfaceBase + (table[e] & ~0x3FU)), ss[0], ss[1], ss[2], ss[3],
			       ss[4], ss[5], ss[6], ss[7], ss[8], ss[9], ss[10], ss[11], ss[12], ss[13], ss[14], ss[15]);
		}
	}
}

// Migration phase 2 (ICL UMD on Gen12).
//
// -nyicldry: dump each batch the ICL UMD submits and replace its
// MI_BATCH_BUFFER_START with MI_NOOPs, so only the kernel's own ring commands
// (flushes, stamps) reach the GPU.
// -nyiclpatch: a compute batch (GPGPU_WALKER, no 3DPRIMITIVE) whose every
// kernel is in the Gen11->Gen12 table (debug.nyicl_isa, loaded from user space)
// runs instead: the kernels are rewritten in place and the Gen11-only
// L3CNTLREG write is removed. Anything else is still dropped.

namespace {
	// Last PPGTT root of each context (by id), for hung-batch reports.
	struct { uint32_t id; uint64_t root; } gIclRoots[256];
	// debug.nyicl_dumpproc=name: dump every batch that process submits.
	char gIclDumpProc[32];
	// debug.nyicl_rawdump=N: log the next N batches of debug.nyicl_dumpproc
	// verbatim, before and after patching.
	int gIclRawDump;
	SYSCTL_INT(_debug, OID_AUTO, nyicl_rawdump, CTLFLAG_RW | CTLFLAG_LOCKED, &gIclRawDump, 0, "");
	SYSCTL_STRING(_debug, OID_AUTO, nyicl_dumpproc, CTLFLAG_RW | CTLFLAG_LOCKED, gIclDumpProc, sizeof(gIclDumpProc), "");
	// debug.nyicl_kernels: result of the built-in kernel replacement.
	SYSCTL_STRING(_debug, OID_AUTO, nyicl_kernels, CTLFLAG_RD | CTLFLAG_LOCKED, gIclKernelStatus, sizeof(gIclKernelStatus), "");

	bool vfPpgttWrite(uint64_t root, uint64_t va, const uint32_t *in, uint32_t count) {
		for (uint32_t i = 0; i < count;) {
			const uint64_t leaf = vfPpgttLeaf(root, va + i * 4);
			if (!leaf)
				return false;
			IOMemoryDescriptor *desc = nullptr;
			IOMemoryMap *map = nullptr;
			auto *page = reinterpret_cast<volatile uint32_t *>(vfPhysPage(leaf & 0x7FFFFFF000ULL));
			if (!page) {
				desc = IOMemoryDescriptor::withPhysicalAddress(leaf & 0x7FFFFFF000ULL, PAGE_SIZE, kIODirectionInOut);
				map = desc ? desc->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
				if (!map) {
					OSSafeReleaseNULL(desc);
					return false;
				}
				page = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
			}
			for (uint32_t k = ((va + i * 4) & 0xFFF) / 4; k < 1024 && i < count; k++) {
				page[k] = in[i++];
				if ((k & 15) == 15 || i == count)
					__asm__ volatile("clflush (%0)" :: "r"(&page[k]) : "memory");
			}
			__asm__ volatile("mfence" ::: "memory");
			OSSafeReleaseNULL(map);
			OSSafeReleaseNULL(desc);
		}
		return true;
	}
}

bool vfIclDumpWanted() {
	if (!gIclDumpProc[0])
		return false;
	char self[32] {};
	proc_selfname(self, sizeof(self));
	const char *want = gIclDumpProc[0] == '@' ? gIclDumpProc + 1 : gIclDumpProc;
	return !strncmp(self, want, sizeof(self) - 1);
}

void vfIclRegisterSysctl() {
	static bool done = false;
	if (!done) {
		done = true;
		sysctl_register_oid(&sysctl__debug_nyicl_dumpproc);
		sysctl_register_oid(&sysctl__debug_nyicl_rawdump);
		sysctl_register_oid(&sysctl__debug_nyicl_kernels);
		sysctl_register_oid(&sysctl__debug_nyva_dump);
	}
}

static uint32_t iclCommandLength(uint32_t dw) {
	switch (dw >> 29) {
	case 0: {
		const uint32_t op = (dw >> 23) & 0x3F;
		if (op < 0x10)
			return 1;
		return (op == 0x22 ? (dw & 0xFF) : (dw & 0x3F)) + 2;
	}
	case 2:
		return (dw & 0xFF) + 2;
	case 3:
		// GFXPIPE subtype 1 opcode 1 (PIPELINE_SELECT etc.) is a single dword.
		if ((dw >> 24) == 0x69 || (dw >> 16) == 0x680B) // ..., 3DSTATE_VF_STATISTICS
			return 1;
		return (dw & 0xFF) + 2;
	default:
		return 0;
	}
}

// Rewrite one batch for Gen12 in place; false when it must not run.
//
// Compute: every GPGPU_WALKER kernel must be translated (marker or table).
// 3D: every enabled shader must carry the marker; of the Gen11 commands whose
// Gen12 layout differs only the null/disabled forms are accepted: the RCS
// prologue sets their Gen12 null state and they become MI_NOOPs here (null
// depth is rewritten in place). Gen11-only register writes become MI_NOOPs.
namespace {
	constexpr uint32_t kIclMaxEdits = 4096;
	constexpr uint32_t kIclMaxBlocks = 128;
	// V407 breadcrumbs: Apple's PIPE_CONTROLs (each 3D state preamble opens
	// with a stalling one, and they sit between draws) target the dummy page
	// at 0x40000000 (filled with 0xfeedbeef). They write an immediate to a
	// per-context slot there instead, batch serial << 12 | index, so a reset
	// shows between which two of them the GPU hung.
	constexpr uint32_t kCrumbDummy = 0x40000010, kCrumbBase = 0x40000800;
	inline uint32_t crumbSlot(uint32_t id) { return kCrumbBase + (id & 0xFF) * 8; }
	uint32_t gCrumbSerial;
	struct IclPatcher {
		uint32_t id;
		uint64_t root, bb;
		const uint32_t *batch;
		uint32_t len;
		bool renderEngine;
		bool dumpState = false;
		uint64_t dynamicBase = 0, instructionBase = 0, surfaceBase = 0, generalBase = 0, indirectBase = 0;
		uint32_t iddStart = 0, kernels = 0, shaders = 0, blits = 0, noops = 0;
		struct Edit {
			uint32_t at, count, value[2];
			bool noop;
		};
		Edit *edits;
		uint32_t editCount = 0;
		// Gen12 3DSTATE_TE has 5 dwords (Gen11: 4). An enabled TE takes the
		// dword of the closest preceding MI_NOOP: the 3D state commands in
		// between move back one dword (applied after all other edits).
		uint32_t lastNoop = ~0U;
		// Gen12 DEPTH + STENCIL without room in place (Firefox GL batches that
		// start with DEPTH, 2 NOOPs, STENCIL, then state up to NOOP NOOP
		// BB_END): the state commands up to the next MI_NOOP run move down,
		// like the TE shift. out[] replaces [at, from); [from, gap) follows.
		struct {
			uint32_t at, from, gap, count, out[32];
		} dsShift {};
		uint32_t reserved = 0; // NOOPs before this index belong to dsShift
		uint32_t crumbSerial = 0, crumbs = 0; // V407
		uint32_t vfeAt = ~0U; // the last MEDIA_VFE_STATE
		bool vfeUnfused = false;
		// Binding table pool on (Apple's GL driver): binding table pointers are
		// relative to the pool, not Surface State Base, so fixPitch cannot read
		// them; GL's texture pitch is fixed at the source by the front bundle.
		bool btPool = false;
		// PPGTT translations reused within this batch's gate run (the mappings
		// of a submission in flight do not change) instead of a four-level walk
		// per access; apply() writes through them in one pass.
		struct CachedPage {
			uint64_t vpage;
			volatile uint32_t *page;
		};
		mutable CachedPage pageCache[16] {};
		mutable uint32_t pageCacheUsed = 0, pageCacheNext = 0;
		volatile uint32_t *cachedPage(uint64_t va) const {
			const uint64_t vpage = va & ~0xFFFULL;
			for (uint32_t i = 0; i < pageCacheUsed; i++)
				if (pageCache[i].vpage == vpage)
					return pageCache[i].page;
			const uint64_t leaf = ::vfPpgttLeaf(root, vpage);
			auto *page = leaf ? reinterpret_cast<volatile uint32_t *>(vfPhysPage(leaf & 0x7FFFFFF000ULL)) : nullptr;
			if (!page)
				return nullptr;
			auto &slot = pageCache[pageCacheUsed < 16 ? pageCacheUsed++ : pageCacheNext++ % 16];
			slot = {vpage, page};
			return page;
		}
		// Shadow the free functions for this batch's own address space.
		bool vfPpgttRead(uint64_t r, uint64_t va, uint32_t *out, uint32_t count) const {
			for (uint32_t i = 0; i < count;) {
				auto *page = r == root ? cachedPage(va + i * 4) : nullptr;
				if (!page)
					return ::vfPpgttRead(r, va + i * 4, out + i, count - i);
				for (uint32_t k = ((va + i * 4) & 0xFFF) / 4; k < 1024 && i < count; k++)
					out[i++] = page[k];
			}
			return true;
		}
		bool vfPpgttWrite(uint64_t r, uint64_t va, const uint32_t *in, uint32_t count) const {
			for (uint32_t i = 0; i < count;) {
				auto *page = r == root ? cachedPage(va + i * 4) : nullptr;
				if (!page)
					return ::vfPpgttWrite(r, va + i * 4, in + i, count - i);
				for (uint32_t k = ((va + i * 4) & 0xFFF) / 4; k < 1024 && i < count; k++) {
					page[k] = in[i++];
					if ((k & 15) == 15 || i == count)
						__asm__ volatile("clflush (%0)" :: "r"(&page[k]) : "memory");
				}
			}
			__asm__ volatile("mfence" ::: "memory");
			return true;
		}
		// Translator marker of kernels that call functions (kNgCallMarker).
		static constexpr uint32_t kCallMarker[2] = {0x80030061, 0x7f050220};
		uint32_t teShift[4][2];
		uint32_t teShiftCount = 0;

		bool refuse(const char *why, uint32_t at) {
			// Per-reason counts; log the 1st, 2nd, 4th, 8th, ... occurrence.
			static struct {
				const char *why;
				uint32_t count;
			} reasons[16];
			uint32_t n = 0;
			for (auto &r : reasons) {
				if (r.why == why || !r.why) {
					r.why = why;
					n = ++r.count;
					break;
				}
			}
			if ((n && !(n & (n - 1))) || vfIclDumpWanted()) {
				char self[32] {};
				proc_selfname(self, sizeof(self));
				SYSLOG("nyellow", "ICLRUN: ctx=%u (%s) batch %llx +%x %08x: %s (#%u)", id, self, static_cast<unsigned long long>(bb),
				       at * 4, batch[at], why, n);
			}
			return false;
		}
		bool noop(uint32_t at, uint32_t count) {
			if (editCount >= kIclMaxEdits)
				return refuse("too many edits", at);
			edits[editCount++] = {at, count, {}, true};
			noops++;
			return true;
		}
		uint32_t urbGroupEnd = 0;
		bool urbGroup(uint32_t k) {
			constexpr uint32_t kUrbEnd = 256 * 1024, kMin[4] = {64, 8, 40, 8};
			uint32_t size[4], n[4], start0 = (batch[k + 1] >> 25) * 8192;
			uint64_t total = 0;
			for (int i = 0; i < 4; i++) {
				const uint32_t v = batch[k + 1 + 2 * i];
				size[i] = (((v >> 16) & 0x1FF) + 1) * 64;
				n[i] = v & 0xFFFF;
				total += static_cast<uint64_t>(n[i]) * size[i];
			}
			if (start0 >= kUrbEnd)
				start0 = 32 * 1024;
			uint32_t out[4] {}, f = 1024; // scale in 1/1024
			if (start0 + total > kUrbEnd)
				f = static_cast<uint32_t>((static_cast<uint64_t>(kUrbEnd - start0) * 1024) / total);
			for (int tries = 0; tries < 64; tries++, f = f * 15 / 16) {
				uint32_t at = start0;
				bool fits = true;
				for (int i = 0; i < 4; i++) {
					uint32_t m = n[i] ? static_cast<uint32_t>((static_cast<uint64_t>(n[i]) * f / 1024) & ~7ULL) : 0;
					if (n[i] && m < kMin[i])
						m = kMin[i] < n[i] ? kMin[i] : n[i];
					at = (at + 8191) & ~8191U;
					if (at + m * size[i] > kUrbEnd && m) {
						fits = false;
						break;
					}
					const uint32_t st = at < kUrbEnd ? at : kUrbEnd - 8192;
					out[i] = (st / 8192) << 25 | (batch[k + 1 + 2 * i] & 0x01FF0000) | m;
					at += m * size[i];
				}
				if (fits) {
					for (int i = 0; i < 4; i++)
						if (out[i] != batch[k + 1 + 2 * i] && !rewrite(k + 1 + 2 * i, out[i]))
							return false;
					static uint32_t logs;
					if (logs++ < 4)
						SYSLOG("nyellow", "ICLURB: %08x %08x %08x %08x -> %08x %08x %08x %08x", batch[k + 1], batch[k + 3], batch[k + 5],
						       batch[k + 7], out[0], out[1], out[2], out[3]);
					return true;
				}
			}
			return refuse("URB layout does not fit 256 KiB", k);
		}
		uint32_t prev[2] = {~0U, ~0U}; // starts of the two previous commands
		uint32_t noopRun = 0, lastCmd = ~0U; // MI_NOOPs right before the command; last non-NOOP command
		// Gen12 PIPE_CONTROL: dataport writes reach L3 only with HDC Pipeline
		// Flush (dw0 bit 9, reserved on Gen11); render target and depth writes
		// pass the tile cache (Tile Cache Flush, dw1 bit 28). Mesa sets both.
		static void pcFix(uint32_t &dw0, uint32_t &dw1) {
			// Gen11 HDC writes land in L3 directly, so its barriers only
			// invalidate the texture cache: flush HDC for any barrier-like
			// PIPE_CONTROL (DC flush, texture invalidate, CS stall).
			if (dw1 & ((1U << 5) | (1U << 10) | (1U << 20)))
				dw0 |= 1U << 9;
			// Render target and depth writes pass the Gen12 tile cache: add
			// Tile Cache Flush to any depth/DC/RT flush. (Bit 27 is Protected
			// Memory Disable on Gen12, not an L3 flush: setting it made the GPU
			// issue stray PF-RID writes to IOVA 0, the host's DMAR faults.)
			if (dw1 & ((1U << 12) | (1U << 5) | 1U))
				dw1 |= 1U << 28;
			// Wa_14010840176 (TGL/ADL/RPL): Constant Cache Invalidate (bit 3)
			// must become HDC Pipeline Flush plus State Cache Invalidate. GL's
			// texture-rebind barrier after a draw (glBlitFramebuffer from a new
			// source following a draw) otherwise hangs the 3D pipeline.
			if (dw1 & (1U << 3)) {
				dw1 = (dw1 & ~(1U << 3)) | (1U << 2);
				dw0 |= 1U << 9;
			}
		}
		struct Block {
			uint32_t at, count, value[32];
		} *blocks {nullptr};
		uint32_t blockCount = 0;
		bool block(uint32_t at, const uint32_t *value, uint32_t count) {
			if (blockCount >= kIclMaxBlocks || count > 32)
				return refuse("too many block rewrites", at);
			blocks[blockCount] = {at, count, {}};
			memcpy(blocks[blockCount++].value, value, count * 4);
			return true;
		}
		// The first run of `extra` MI_NOOPs after `from` with only 3D state
		// commands before it (no draws, MI commands or state with its own shift).
		uint32_t stencilGap(uint32_t from, uint32_t extra) const {
			for (uint32_t q = from, z = 0; q < len && q - from < 128;) {
				const uint32_t c = batch[q], o = c >> 16, n = iclCommandLength(c);
				if (!c) {
					if (++z == extra)
						return q + 1 - extra;
					q++;
					continue;
				}
				z = 0;
				if (((c >> 24) != 0x78 && (c >> 24) != 0x79) || !n || q + n > len || (o >= 0x7804 && o <= 0x7807) || o == 0x781C)
					return ~0U;
				q += n;
			}
			return ~0U;
		}
		// A contiguous run of CLEAR_PARAMS / DEPTH_BUFFER / STENCIL_BUFFER /
		// HIER_DEPTH_BUFFER (each at most once) is re-emitted as Gen12 DEPTH (8)
		// + STENCIL (8): Gen11 STENCIL has 5 dwords and keeps width, height,
		// LOD, array and stencil write enable in DEPTH. The rest is filled with
		// null HIER (HiZ is off), CLEAR_PARAMS and NOOPs. Returns the run length.
		uint32_t depthGroup(uint32_t k) {
			int at[4] = {-1, -1, -1, -1}; // CLEAR, DEPTH, STENCIL, HIER
			uint32_t run = 0;
			for (uint32_t q = k; q < len;) {
				// Gecko's batches separate DEPTH and STENCIL with MI_NOOPs:
				// they belong to the group (and are room for the rewrite).
				uint32_t z = q;
				while (z < len && !batch[z])
					z++;
				if (z > q && z < len && (batch[z] >> 16) >= 0x7804 && (batch[z] >> 16) <= 0x7807)
					q = z;
				const uint32_t o = batch[q] >> 16, n = iclCommandLength(batch[q]);
				if (o < 0x7804 || o > 0x7807 || !n || q + n > len || at[o - 0x7804] >= 0)
					break;
				const uint32_t want[4] = {3, 8, 5, 5};
				if (n != want[o - 0x7804])
					break;
				at[o - 0x7804] = static_cast<int>(q);
				q += n;
				run = q - k;
			}
			if (!run)
				return 0;
			// Room borrowed from neighbours: LRIs and 3D_MODE are dropped on Gen12
			// anyway; a PIPE_CONTROL right before the group is moved ahead of it.
			uint32_t start = k, pc = ~0U;
			auto isLri = [&](uint32_t q) { return (batch[q] & 0xFFFFFF00) == 0x11000000; };
			if (noopRun) {
				// MI_NOOPs before the group, and a PIPE_CONTROL or LRI before them.
				// Expansion needs three extra dwords. Leave a longer padding
				// prefix alone so it cannot overflow the bounded rewrite block.
				start = k - (noopRun < 3 ? noopRun : 3);
				if (lastCmd != ~0U && batch[lastCmd] == 0x7a000004 && lastCmd + 6 == start)
					start = pc = lastCmd;
				else if (lastCmd != ~0U && isLri(lastCmd) && lastCmd + iclCommandLength(batch[lastCmd]) == start)
					start = lastCmd;
			} else if (prev[0] != ~0U && batch[prev[0]] == 0x7a000004) {
				pc = prev[0];
				start = pc;
				if (prev[1] != ~0U && isLri(prev[1]) && prev[1] + iclCommandLength(batch[prev[1]]) == pc)
					start = prev[1];
			} else if (prev[0] != ~0U && isLri(prev[0])) {
				start = prev[0];
			}
			uint32_t end = k + run;
			while (end < len && (!batch[end] || batch[end] == 0x791e0000 || isLri(end)) &&
			       end + iclCommandLength(batch[end]) <= len && end + iclCommandLength(batch[end]) - start <= 32)
				end += iclCommandLength(batch[end]);
			const uint32_t *d = at[1] >= 0 ? &batch[at[1]] : nullptr, *st = at[2] >= 0 ? &batch[at[2]] : nullptr;
			// A stencil buffer without writable backing (e.g. purged icon
			// caches of iconservicesagent): Gen11 ignored the scratch PTEs' R/W
			// bit, Gen12 faults (GuC CAT). Its contents are undefined anyway:
			// bind no stencil buffer (this decoder's copy; the rewrite follows).
			if (st && (st[1] >> 31) && !writable(st[2] | (static_cast<uint64_t>(st[3] & 0xFFFF) << 32))) {
				static uint32_t logs = 0;
				if (logs++ < 8)
					SYSLOG("nyellow", "ICLDS: ctx=%u unbacked stencil buffer %08x%08x unbound", id, st[3] & 0xFFFF, st[2]);
				auto *copy = const_cast<uint32_t *>(batch); // vfIclDryRun's static copy
				copy[at[2] + 1] &= ~(1U << 31);
				if (d)
					copy[at[1] + 1] &= ~(1U << 27);
			}
			if (at[3] >= 0)
				for (uint32_t q = 1; q < 5; q++)
					if (batch[at[3] + q])
						return refuse("HiZ buffer set", at[3]), 0;
			if (d && ((d[1] >> 22) & 1))
				return refuse("HiZ enabled in depth buffer", at[1]), 0;
			const uint32_t room = end - start - (pc != ~0U ? 6 : 0);
			// Null depth without stencil keeps the original group in place
			// (null depth rewritten, stencil NOOP, HIER and CLEAR_PARAMS kept):
			// the full rewrite drops HIER when short of room, which hung WS.
			const bool nullOnly = d && (d[1] >> 29) == 7 && !((d[1] >> 27) & 1) && (!st || !(st[1] >> 31));
			const bool nullAddr = d && !d[2] && !d[3] && !((d[1] >> 27) & 1) && (!st || !(st[1] >> 31));
			// Gen12 output: [PIPE_CONTROL] DEPTH STENCIL [CLEAR_PARAMS].
			const uint32_t want = (pc != ~0U ? 6 : 0) + 16 + (at[0] >= 0 ? 3 : 0);
			uint32_t gap = ~0U;
			if (d && st && (st[1] >> 31) && room < 16 && !nullOnly && !nullAddr && !dsShift.count && want > end - start)
				gap = stencilGap(end, want - (end - start));
			if (gap == ~0U && (!d || !st || room < 16 || nullOnly || nullAddr)) {
				// Not enough room for Gen12 STENCIL: only the old null forms.
				if (st && (st[1] >> 31)) {
					static uint32_t dumps = 0;
					if (dumps++ < 3) {
						const uint32_t from = k >= 16 ? k - 16 : 0;
						for (uint32_t q = from; q < from + 48 && q + 8 <= len; q += 8)
							SYSLOG("nyellow", "ICLRUN: group +%04x: %08x %08x %08x %08x %08x %08x %08x %08x", q * 4, batch[q],
							       batch[q + 1], batch[q + 2], batch[q + 3], batch[q + 4], batch[q + 5], batch[q + 6], batch[q + 7]);
					}
					return refuse("stencil buffer enabled without room", at[2]), 0;
				}
				if (d && !nullAddr && ((d[1] >> 29) != 7 || ((d[1] >> 27) & 1))) {
					// Depth without an enabled stencil buffer (Apple's GL driver
					// sends DEPTH + STENCIL apart from HIER/CLEAR_PARAMS): Gen12
					// DEPTH has the same length; rewrite it in place and drop the
					// Gen11 STENCIL (Gen12 stencil stays disabled).
					if (!st || !(st[1] >> 31)) {
						const uint32_t lod = d[4] & 0xF, width = (d[4] >> 4) & 0x3FFF, height = d[4] >> 18;
						const uint32_t minArray = (d[5] >> 10) & 0x7FF, depth = d[5] >> 21;
						const uint32_t g12[8] = {0x78050006,
						                         (d[1] & 0x3FFFF) | (((d[1] >> 18) & 7) << 24) | (d[1] & (1U << 28)) | (d[1] & (7U << 29)),
						                         d[2], d[3], (width << 1) | (height << 17), (d[5] & 0x7F) | (minArray << 8) | (depth << 20),
						                         d[6], (d[7] & 0x7FFF) | (lod << 16) | (d[7] & (0x7FFU << 21))};
						if (!block(at[1], g12, 8) || (st && !noop(at[2], 5)))
							return 0;
						return run;
					}
					return refuse("depth buffer set without room", at[1]), 0;
				}
				if (st && !noop(at[2], 5))
					return 0;
				if (d && !rewrite(at[1] + 1, (7U << 29) | (((d[1] >> 18) & 7) << 24)))
					return 0;
				return run;
			}
			uint32_t out[32] {};
			uint32_t n = 0;
			if (gap == ~0U && end - start > 32)
				return refuse("depth/stencil region too long", k), 0;
			if (pc != ~0U) {
				for (uint32_t q = 0; q < 6; q++)
					out[n + q] = batch[pc + q];
				pcFix(out[n], out[n + 1]);
				n += 6;
			}
			// DEPTH_BUFFER
			const uint32_t lod = d[4] & 0xF, width = (d[4] >> 4) & 0x3FFF, height = d[4] >> 18;
			const uint32_t minArray = (d[5] >> 10) & 0x7FF, depth = d[5] >> 21;
			// Gen11 stencil-only passes use a 2D depth buffer at address 0 for the
			// dimensions; Gen12 stencil has its own, so depth becomes NULL.
			const bool noDepth = (d[1] >> 29) == 7 || (!d[2] && !d[3]);
			out[n++] = 0x78050006;
			if (noDepth) {
				out[n++] = (7U << 29) | (((d[1] >> 18) & 7) << 24);
				n += 6;
			} else {
				out[n++] = (d[1] & 0x3FFFF) | (((d[1] >> 18) & 7) << 24) | (d[1] & (1U << 28)) | (d[1] & (7U << 29));
				out[n++] = d[2];
				out[n++] = d[3];
				out[n++] = (width << 1) | (height << 17);
				out[n++] = (d[5] & 0x7F) | (minArray << 8) | (depth << 20);
				out[n++] = d[6];
				out[n++] = (d[7] & 0x7FFF) | (lod << 16) | (d[7] & (0x7FFU << 21));
			}
			// STENCIL_BUFFER
			const bool stencil = st[1] >> 31;
			out[n++] = 0x78060006;
			// Gen11 stencil is W-tiled, its pitch field twice the row width;
			// Gen12 stores stencil Y-tiled with the real pitch. Kept as is, the
			// GPU wrote twice the allocation, over whatever followed it (Maps'
			// batch buffers: hangs on 0x80808080 "commands").
			const uint32_t stencilPitch = ((st[1] & 0x1FFFF) + 1) / 2 - 1;
			out[n++] = stencil ? stencilPitch | (((d[1] >> 27) & 1) << 28) | (1U << 29) : (7U << 29);
			out[n++] = stencil ? st[2] : 0;
			out[n++] = stencil ? st[3] : 0;
			out[n++] = stencil ? (width << 1) | (height << 17) : 0;
			out[n++] = stencil ? ((st[1] >> 22) & 0x7F) | (minArray << 8) | (depth << 20) : 0;
			out[n++] = 0;
			out[n++] = stencil ? (st[4] & 0x7FFF) | (lod << 16) | (d[7] & (0x7FFU << 21)) : 0;
			const uint32_t total = gap != ~0U ? want : end - start;
			if (total - n >= 5) {
				out[n++] = 0x78070003;
				n += 4;
			}
			if (at[0] >= 0 && total - n >= 3) {
				out[n++] = batch[at[0]];
				out[n++] = batch[at[0] + 1];
				out[n++] = batch[at[0] + 2];
			}
			if (stencil) {
				static uint32_t logs = 0;
				if (logs++ < 12) {
					char self[32] {};
					proc_selfname(self, sizeof(self));
					SYSLOG("nyellow", "ICLDS: %s ctx=%u +%x D %08x %08x %08x %08x %08x %08x %08x S %08x %08x %08x %08x", self, id, at[2] * 4,
					       d[1], d[2], d[3], d[4], d[5], d[6], d[7], st[1], st[2], st[3], st[4]);
				}
			}
			if (gap != ~0U) {
				dsShift.at = start, dsShift.from = end, dsShift.gap = gap, dsShift.count = total;
				memcpy(dsShift.out, out, total * 4);
				reserved = gap + (total - (end - start));
				static uint32_t logs = 0;
				if (logs++ < 4)
					SYSLOG("nyellow", "ICLDS: ctx=%u +%x stencil group shifts %u dwords of state by %u", id, start * 4, gap - end,
					       total - (end - start));
				return end - k;
			}
			// The rest stays zero (MI_NOOP). Edits inside [start, end) are
			// superseded: apply() writes blocks last.
			return block(start, out, total) ? end - k : 0;
		}
		// The page at va has a present, writable translation (not ICL's
		// read-only scratch page).
		bool writable(uint64_t va) const {
			uint64_t chain[4] {};
			const uint64_t leaf = vfPpgttLeaf(root, va & ~0xFFFULL, chain);
			return leaf && (leaf & 2) && (chain[0] & 2) && (chain[1] & 2) && (!(chain[2] & 1) || (chain[2] & 0x80) || (chain[2] & 2));
		}
		bool rewrite(uint32_t at, uint32_t value) {
			if (editCount >= kIclMaxEdits)
				return refuse("too many edits", at);
			edits[editCount++] = {at, 1, {value}, false};
			return true;
		}
		// Apple's ICL driver binds WindowServer's display surfaces (IOP) with
		// Surface Pitch field 0x3FFFF (256 KiB rows); rendering then writes far
		// past the surface into unbacked read-only scratch tables: GuC CAT. Use
		// the packed pitch of the surface width instead (Y-tile: 128-byte rows).
		// The front bundle fixes the texture's cached states at the source (that
		// also covers the bindless heap); this is the kernel-side backstop.
		void fixPitch(uint32_t table, uint32_t op) {
			uint32_t bt[16] {};
			if (!vfPpgttRead(root, surfaceBase + table, bt, 16))
				return;
			for (uint32_t e = 0; e < 16; e++) {
				uint32_t ss[4] {};
				if (!bt[e] || !vfPpgttRead(root, surfaceBase + (bt[e] & ~0x3FU), ss, 4) || (ss[3] & 0x3FFFF) != 0x3FFFF ||
				    (ss[0] >> 29) != 1)
					continue;
				const uint32_t fmt = (ss[0] >> 18) & 0x1FF;
				const uint32_t bpp = fmt < 0x80 ? 16 : fmt < 0xC0 ? 8 : fmt < 0x100 ? 4 : fmt < 0x140 ? 2 : 1;
				const uint32_t pitch = ((((ss[2] & 0x3FFF) + 1) * bpp) + 127) & ~127U;
				const uint32_t dw3 = (ss[3] & ~0x3FFFFU) | (pitch - 1);
				vfPpgttWrite(root, surfaceBase + (bt[e] & ~0x3FU) + 12, &dw3, 1);
				static uint32_t logs = 0;
				if (logs++ < 4)
					SYSLOG("nyellow", "ICLPITCH: op %04x bt[%u] ss %08x %08x %08x -> pitch %u", op, e, ss[0], ss[1], ss[2], pitch);
			}
		}
		// The kernel at instruction base + ksp must be a Gen12 translation.
		bool kernelOk(uint64_t ksp, uint32_t at) {
			uint32_t kernel[4];
			// Translator marker: compacted (W) mov (8|M0) r127.0<1>:f r127.0<8;8,1>:f,
			// or the older uncompacted mov null 0x4E474B31.
			static const uint32_t kMarker[2] = {0x647f0061, 0x00107f00};
			static const uint32_t kOldMarker[4] = {0x80000061, 0x00014220, 0x00000000, 0x4E474B31};
			if (!instructionBase)
				return refuse("shader before STATE_BASE_ADDRESS", at);
			const uint64_t va = instructionBase + (ksp & ~0x3FULL);
			if (!vfPpgttRead(root, va, kernel, 4))
				return refuse("kernel unmapped", at);
			if (!memcmp(kernel, kMarker, sizeof(kMarker)) || !memcmp(kernel, kCallMarker, sizeof(kCallMarker)) ||
			    !memcmp(kernel, kOldMarker, sizeof(kOldMarker)))
				return true;
			static uint32_t logs = 0;
			logs++;
			char self[24] {};
			proc_selfname(self, sizeof(self));
			if (logs < 16 || !(logs & (logs - 1)))
				SYSLOG("nyellow", "ICLRUN: ctx=%u (%s) batch %llx +%x %08x: kernel %llx untranslated (%08x %08x %08x %08x) (#%u)", id,
				       self, static_cast<unsigned long long>(bb), at * 4, batch[at], static_cast<unsigned long long>(va), kernel[0], kernel[1],
				       kernel[2], kernel[3], logs);
			return false;
		}
		uint64_t ksp(uint32_t at) const { return batch[at] | (static_cast<uint64_t>(batch[at + 1] & 0xFFFF) << 32); }

		bool scan() {
			for (uint32_t k = 0; k < len;) {
				const uint32_t dw = batch[k], cl = iclCommandLength(dw), op = dw >> 16;
				if (!cl || k + cl > len)
					return refuse("unparsable command", k);
				if (!dw && k >= reserved)
					lastNoop = k;
				else if (dw && (dw >> 24) != 0x78 && (dw >> 24) != 0x79)
					lastNoop = ~0U;
				if (!renderEngine && (dw >> 29) != 0) {
					// Copy engine: MI commands plus XY_FAST_COPY_BLT and XY_SRC_COPY_BLT,
					// whose Gen9-12 encodings are unchanged (render compression is off).
					// XY_COLOR_BLT (0x50) is unchanged as well.
					const uint32_t bop = (dw >> 22) & 0x7F;
					if ((dw >> 29) != 2 || (bop != 0x42 && bop != 0x53 && bop != 0x50))
						return refuse("unsupported command on a non-render engine", k);
					blits++;
					k += cl;
					continue;
				}
				if ((op == 0x7810 || op == 0x7820 || op == 0x781D || op == 0x7811 || op == 0x781B) && cl > 5 && (batch[k + 4] | batch[k + 5])) {
					static uint32_t scratchLogs = 0;
					if (scratchLogs++ < 32) {
						char self[24] {};
						proc_selfname(self, sizeof(self));
						SYSLOG("nyellow", "ICLSCRATCH: %s ctx=%u %04x dw4=%08x dw5=%08x (general base %llx)", self, id, op, batch[k + 4], batch[k + 5],
						       static_cast<unsigned long long>(generalBase));
					}
				}
				if (op == 0x7000 && cl >= 9) { // MEDIA_VFE_STATE
					static uint32_t vfeLogs = 0;
					if (vfeLogs++ < 32) {
						char self[24] {};
						proc_selfname(self, sizeof(self));
						SYSLOG("nyellow", "ICLSCRATCH: %s ctx=%u VFE %08x %08x %08x %08x", self, id, batch[k + 1], batch[k + 2], batch[k + 3], batch[k + 4]);
					}
					vfeAt = k;
					// Each MEDIA_VFE_STATE replaces the previous fusion setting.
					vfeUnfused = (batch[k + 3] & 0x40) != 0;
				}
				bool pcDone = false;
				if (renderEngine && op == 0x7A00 && cl == 6) {
					// One edit per dword: the Gen12 flush fix-up below, then breadcrumbs.
					uint32_t d0 = dw, flags = batch[k + 1];
					pcFix(d0, flags);
					pcDone = true;
					if (d0 != dw && !rewrite(k, d0))
						return false;
					// Every PIPE_CONTROL aimed at the dummy page becomes a breadcrumb
					// (adding the immediate write where it had none).
					const bool crumb = batch[k + 2] == kCrumbDummy && !batch[k + 3] && ((flags >> 14) & 3) <= 1;
					if (crumb)
						flags |= 1U << 14;
					if (flags != batch[k + 1] && !rewrite(k + 1, flags))
						return false;
					if (crumb && !crumbSerial)
						crumbSerial = ++gCrumbSerial & 0xFFFFF;
					if (crumb && (!rewrite(k + 2, crumbSlot(id)) || !rewrite(k + 4, (crumbSerial << 12) | (crumbs++ & 0xFFF)) || !rewrite(k + 5, id)))
						return false;
				}
				if (op == 0x7830 && cl == 2 && k + 8 <= len && batch[k + 2] >> 16 == 0x7831 &&
				           batch[k + 4] >> 16 == 0x7832 && batch[k + 6] >> 16 == 0x7833 &&
				           (batch[k + 2] & 0xFF) == 0 && (batch[k + 4] & 0xFF) == 0 && (batch[k + 6] & 0xFF) == 0 &&
				           ((batch[k + 3] | batch[k + 5]) & 0xFFFF)) {
					// 3DSTATE_URB_VS/HS/DS/GS of a tessellation draw (HS or DS
					// entries): Apple's ICL driver lays out a 512 KiB URB, the VF's L3
					// configuration gives 256 KiB. Clipping each stage left the DS
					// (placed after VS and HS) with no entries and the 3D pipeline
					// hung; scale the active stages together instead (8 KiB starts,
					// entries in 8s, minimums).
					if (!urbGroup(k))
						return false;
					urbGroupEnd = k + 8;
				} else if (op >= 0x7830 && op <= 0x7833 && cl == 2 && k >= urbGroupEnd) {
					// 3DSTATE_URB_VS/HS/DS/GS: Apple's ICL driver lays out a 512 KiB
					// URB; the VF's L3 configuration gives 256 KiB, and entries past
					// it corrupt VS inputs. Shrink each stage to fit.
					constexpr uint32_t kUrbEnd = 256 * 1024;
					const uint32_t v = batch[k + 1], size = (((v >> 16) & 0x1FF) + 1) * 64;
					uint32_t start = (v >> 25) * 8192, n = v & 0xFFFF;
					if (!n && start >= kUrbEnd)
						start = kUrbEnd - 8192;
					else if (start + n * size > kUrbEnd)
						n = start < kUrbEnd ? ((kUrbEnd - start) / size) & ~7U : 0;
					const uint32_t nv = (start / 8192) << 25 | (v & 0x01FF0000) | n;
					if (nv != v && !rewrite(k + 1, nv))
						return false;
				}
				if (dw == 0x79190002 && renderEngine && k + 1 < len && (batch[k + 1] & (1U << 11))) {
					vfIclMarkGlContext(id); // binding table pool enabled: context keeps 3D state
					btPool = true;
				}
				// STATE_BASE_ADDRESS: Metal emits 22 dwords, OpenCL the 16-dword
				// form; the bases the gate needs (dw1-11) have the same layout.
				if (op == 0x6101 && cl >= 12) {
					if (batch[k + 1] & 1)
						generalBase = (batch[k + 1] & ~0xFFFULL) | (static_cast<uint64_t>(batch[k + 2] & 0xFFFF) << 32);
					if (batch[k + 4] & 1)
						surfaceBase = (batch[k + 4] & ~0xFFFULL) | (static_cast<uint64_t>(batch[k + 5] & 0xFFFF) << 32);
					if (batch[k + 6] & 1)
						dynamicBase = (batch[k + 6] & ~0xFFFULL) | (static_cast<uint64_t>(batch[k + 7] & 0xFFFF) << 32);
					if (batch[k + 10] & 1)
						instructionBase = (batch[k + 10] & ~0xFFFULL) | (static_cast<uint64_t>(batch[k + 11] & 0xFFFF) << 32);
					if (batch[k + 8] & 1)
						indirectBase = (batch[k + 8] & ~0xFFFULL) | (static_cast<uint64_t>(batch[k + 9] & 0xFFFF) << 32);
				} else if ((dw & 0xFFFFFF00) == 0x11000000) {
					// MI_LOAD_REGISTER_IMM: Gen11 tuning registers (GT_MODE,
					// L3CNTLREG, ...); the prologue programs the Gen12 ones.
					// Command streamer arithmetic is kept (same on Gen12): GPRs,
					// MI_PREDICATE, 3DPRIM indirect draw and GPGPU dispatch
					// dimensions (mesh emulation computes its draw with MI_MATH).
					bool csMath = !(dw & (1U << 19));
					for (uint32_t q = k + 1; csMath && q + 1 < k + cl; q += 2) {
						const uint32_t reg = batch[q] & 0x7FFFFC;
						csMath = (reg >= 0x2600 && reg < 0x2680) || (reg >= 0x2400 && reg < 0x2420) ||
						         (reg >= 0x2420 && reg < 0x244C) || (reg >= 0x2500 && reg < 0x250C);
					}
					if (!csMath && !noop(k, cl))
						return false;
				} else if (op == 0x7a00 && cl >= 2 && !pcDone) { // PIPE_CONTROL
					uint32_t d0 = batch[k], d1 = batch[k + 1];
					pcFix(d0, d1);
					if (d0 != batch[k] && !rewrite(k, d0))
						return false;
					if (d1 != batch[k + 1] && !rewrite(k + 1, d1))
						return false;
				} else if (dumpState && (op == 0x7821 || op == 0x7823 || op == 0x780e || op == 0x7824 || op == 0x780f) && dynamicBase) {
					uint32_t st[16] {};
					const uint64_t va = dynamicBase + (batch[k + 1] & ~0x1FU);
					if (vfPpgttRead(root, va, st, 16))
						SYSLOG("nyellow", "ICLSTATE: +%x %04x @%llx: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
						       k * 4, op, static_cast<unsigned long long>(va), st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
						       st[8], st[9], st[10], st[11], st[12], st[13], st[14], st[15]);
				} else if (op >= 0x7826 && op <= 0x782A && surfaceBase) {
					if (!btPool)
						fixPitch(batch[k + 1] & 0xFFE0, op);
					uint32_t bt[8] {};
					if (dumpState && op == 0x782A && vfPpgttRead(root, surfaceBase + (batch[k + 1] & 0xFFE0), bt, 8))
						for (uint32_t e = 0; e < 8; e++) {
							uint32_t ss[12] {};
							if (bt[e] && vfPpgttRead(root, surfaceBase + (bt[e] & ~0x3FU), ss, 12))
								SYSLOG("nyellow", "ICLSTATE: +%x ps bt[%u]=%x ss %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, e,
								       bt[e], ss[0], ss[1], ss[2], ss[3], ss[4], ss[5], ss[6], ss[7], ss[8], ss[9], ss[10], ss[11]);
						}
				} else if (dumpState && op == 0x782f && dynamicBase && batch[k + 1]) {
					uint32_t sm[8] {};
					if (vfPpgttRead(root, dynamicBase + (batch[k + 1] & ~0x1FU), sm, 8))
						SYSLOG("nyellow", "ICLSTATE: +%x ps sampler %08x %08x %08x %08x | %08x %08x %08x %08x", k * 4, sm[0], sm[1], sm[2], sm[3],
						       sm[4], sm[5], sm[6], sm[7]);
				} else if (op == 0x7002) {
					iddStart = batch[k + 3];
				} else if (op == 0x7100 || op == 0x7103 || op == 0x7104) {
					// Media pipeline MEDIA_OBJECT / _WALKER / _GRPID (Apple's ICL
					// VA driver's VPHAL kernels): an untranslated Gen11 kernel
					// hangs the render engine (GuC reset).
					uint32_t idd[8] {};
					if (!dynamicBase || !vfPpgttRead(root, dynamicBase + iddStart + (batch[k + 1] & 0x3F) * 32, idd, 8))
						return refuse("media interface descriptor unreadable", k);
					kernels++;
					// Untranslated (the ICL VA driver's frame analysis kernels of
					// H.264 encode): the walker becomes MI_NOOPs and the rest of the
					// batch, with its completion stores, runs instead of the whole
					// batch being dropped. The analysis results stay unwritten.
					if (!kernelOk(idd[0], k)) {
						for (uint32_t j = 0; j < cl; j += 16)
							if (!noop(k + j, cl - j < 16 ? cl - j : 16))
								return false;
						static uint32_t skipped = 0;
						const uint32_t n = ++skipped;
						if (!(n & (n - 1)))
							SYSLOG("nyellow", "ICLRUN: ctx=%u media walker %04x of an untranslated kernel skipped (#%u)", id, op, n);
					}
				} else if (op == 0x7105) {
					uint32_t idd[8] {};
					if (!dynamicBase || !vfPpgttRead(root, dynamicBase + iddStart + (batch[k + 1] & 0x3F) * 32, idd, 8))
						return refuse("interface descriptor unreadable", k);
					kernels++;
					// Gen12LP fuses EU thread pairs (VFE DW3 bit 6 = 0): an indirect
					// call takes one thread's target for both threads of a pair, so
					// Metal function pointers ran the wrong function on odd threads.
					// Gen11 code has no fused-call workaround: kernels that call
					// functions (the translator's call marker) run unfused. Fusion
					// stays on otherwise: unfused dispatch halves compute throughput.
					uint32_t head[2] {};
					if (instructionBase && vfPpgttRead(root, instructionBase + (idd[0] & ~0x3FU), head, 2) &&
					    head[0] == kCallMarker[0] && head[1] == kCallMarker[1]) {
						if (vfeAt == ~0U) {
							static uint32_t noVfe = 0;
							const uint32_t n = ++noVfe;
							if (!(n & (n - 1)))
								SYSLOG("nyellow", "ICLFUSE: ctx=%u kernel %x calls functions but the batch has no VFE state (#%u)", id, idd[0], n);
						} else if (!vfeUnfused) {
							if (!rewrite(vfeAt + 3, batch[vfeAt + 3] | 0x40))
								return false;
							vfeUnfused = true;
						}
					}
					if (surfaceBase) {
						// A8_UNORM compute bindings: logged (Gen12 samples them differently).
						static uint32_t a8Logs = 0;
						uint32_t bt[16] {};
						if (vfPpgttRead(root, surfaceBase + (idd[4] & 0xFFE0), bt, 16))
							for (uint32_t e = 0; e < 16; e++) {
								uint32_t ss0 = 0;
								if (!bt[e] || !vfPpgttRead(root, surfaceBase + (bt[e] & ~0x3FU), &ss0, 1) || ((ss0 >> 18) & 0x1FF) != 0x144)
									continue;
								if (a8Logs < 24) {
									a8Logs++;
									char self[24] {};
									proc_selfname(self, sizeof(self));
									SYSLOG("nyellow", "ICLA8: %s compute ksp %x binds A8 at bt[%u]", self, idd[0], e);
								}
							}
					}
					if (surfaceBase && !btPool)
						fixPitch(idd[4] & 0xFFE0, 0x7105);
					// Shared local memory of at least 8 bytes per lane: the mesh
					// emulation's second prefix-sum pass has all 512 lanes write an
					// 8-byte slot into a 1 KB allocation; Gen11 dropped the writes
					// past the end, Gen12 wraps them over the live entries (zero
					// scan, draw with no vertices).
					if ((idd[6] >> 16) & 0x1F) {
						const uint32_t lanes = (idd[6] & 0x3FF) * (8U << ((batch[k + 4] >> 30) & 3));
						uint32_t enc = (idd[6] >> 16) & 0x1F, want = enc;
						while (want < 7 && (512U << want) < lanes * 8)
							want++;
						if (want != enc) {
							const uint32_t dw6 = (idd[6] & ~(0x1FU << 16)) | (want << 16);
							vfPpgttWrite(root, dynamicBase + iddStart + (batch[k + 1] & 0x3F) * 32 + 24, &dw6, 1);
							static uint32_t slmLogs = 0;
							if (slmLogs++ < 8)
								SYSLOG("nyellow", "ICLSLM: ksp %x %u lanes: SLM %u -> %u", idd[0], lanes, enc, want);
						}
					}
					if (dumpState && surfaceBase) {
						uint32_t bt[8] {};
						SYSLOG("nyellow", "ICLSTATE: +%x walker idd %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, idd[0], idd[1], idd[2],
						       idd[3], idd[4], idd[5], idd[6], idd[7]);
						if (vfPpgttRead(root, surfaceBase + (idd[4] & 0xFFE0), bt, 8))
							for (uint32_t e = 0; e < 8; e++) {
								uint32_t ss[16] {};
								if (bt[e] && vfPpgttRead(root, surfaceBase + (bt[e] & ~0x3FU), ss, 16))
									SYSLOG("nyellow", "ICLSTATE:   bt[%u]=%x ss %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x", e, bt[e], ss[0],
									       ss[1], ss[2], ss[3], ss[4], ss[5], ss[6], ss[7], ss[8], ss[9], ss[10], ss[11]);
							}
					}
					if (!kernelOk(idd[0], k))
						return false;
				} else if (op == 0x7810 || op == 0x781D || op == 0x7811) { // VS, DS, GS
					if (batch[k + 7] & 1) {
						shaders++;
						if (!kernelOk(ksp(k + 1), k))
							return false;
					}
				} else if (op == 0x781B) { // HS
					if (batch[k + 2] >> 31) {
						shaders++;
						if (!kernelOk(ksp(k + 3), k))
							return false;
					}
				} else if (op == 0x7820) { // PS
					// Dispatch enables 8/16/32 (dw6 bits 0-2) select the KSPs in use:
					// a lone width uses KSP0; with several, SIMD8 -> KSP0,
					// SIMD32 -> KSP1, SIMD16 -> KSP2.
					const uint32_t modes = batch[k + 6] & 7;
					if (modes) {
						shaders++;
						const bool lone = !(modes & (modes - 1));
						const bool use0 = lone || (modes & 1), use1 = !lone && (modes & 4), use2 = !lone && (modes & 2);
						if ((use0 && !kernelOk(ksp(k + 1), k)) || (use1 && !kernelOk(ksp(k + 8), k)) ||
						    (use2 && !kernelOk(ksp(k + 10), k))) {
							static uint32_t logs = 0;
							if (logs++ < 8)
								SYSLOG("nyellow", "ICLRUN: PS %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x ib=%llx",
								       batch[k], batch[k + 1], batch[k + 2], batch[k + 3], batch[k + 4], batch[k + 5], batch[k + 6],
								       batch[k + 7], batch[k + 8], batch[k + 9], batch[k + 10], batch[k + 11],
								       static_cast<unsigned long long>(instructionBase));
							return false;
						}
					}
				} else if (op >= 0x7804 && op <= 0x7807) { // depth/stencil/HiZ/clear params
					const uint32_t run = depthGroup(k);
					if (!run)
						return false;
					prev[1] = prev[0] = ~0U;
					noopRun = 0, lastCmd = ~0U;
					// A preceding NOOP may now hold depth/stencil state. TE must
					// not borrow it again and shift the rewritten block.
					lastNoop = ~0U;
					k += run;
					continue;
				} else if (op == 0x781C) { // TE: Gen12 has 5 dwords
					if (batch[k + 1] & 1) {
						if (cl != 4 || lastNoop == ~0U || k - lastNoop > 192 || teShiftCount >= 4)
							return refuse("tessellation enabled without room for Gen12 TE", k);
						teShift[teShiftCount][0] = lastNoop;
						teShift[teShiftCount++][1] = k;
						lastNoop = ~0U;
					} else if (!noop(k, cl)) {
						return false;
					}
				} else if (op == 0x781F && cl == 6) {
					// 3DSTATE_SBE: Apple's blit/clear paths leave Attribute Active
					// Component Format at 0 (disabled); Gen12 then delivers no
					// attribute setup and the PS reads stale GRFs (blits sampled
					// clamp-to-edge garbage). Activate xyzw for every attribute.
					if (((batch[k + 1] >> 22) & 0x3F) && !batch[k + 4] && !batch[k + 5] &&
					    !(rewrite(k + 4, ~0U) && rewrite(k + 5, ~0U)))
						return false;
				} else if (op == 0x791E) { // 3D_MODE: Gen12 hashing bits differ
					if (!noop(k, cl))
						return false;
				} else if (op == 0x7822) {
					return refuse("3DSTATE_CPS (Gen11 only)", k);
				}
				prev[1] = prev[0];
				prev[0] = k;
				if (dw)
					noopRun = 0, lastCmd = k;
				else if (k >= reserved)
					noopRun++;
				k += cl;
			}
			// State-only batches (device and context setup) passed the same
			// checks; they run on the render engine only.
			return kernels || shaders || blits || renderEngine || refuse("state-only batch on a non-render engine", 0);
		}

		bool apply() {
			// Edits are single dwords or short runs in batch order: write them
			// all, flush each touched cache line once, one fence at the end
			// (a clflush + mfence per edit cost ~25 us per WindowServer batch).
			static const uint32_t zeros[16] {};
			volatile uint32_t *lastLine = nullptr;
			for (uint32_t i = 0; i < editCount; i++) {
				const auto &e = edits[i];
				const uint32_t *v = e.noop ? zeros : e.value;
				for (uint32_t j = 0; j < e.count; j++) {
					const uint64_t va = bb + (e.at + j) * 4ULL;
					auto *page = cachedPage(va);
					if (!page) {
						if (!::vfPpgttWrite(root, va, v + j, 1))
							return false;
						continue;
					}
					auto *dw = page + ((va & 0xFFF) >> 2);
					*dw = v[j];
					auto *line = reinterpret_cast<volatile uint32_t *>(reinterpret_cast<uintptr_t>(dw) & ~static_cast<uintptr_t>(63));
					if (line != lastLine) {
						if (lastLine)
							__asm__ volatile("clflush (%0)" :: "r"(lastLine) : "memory");
						lastLine = line;
					}
				}
			}
			if (lastLine)
				__asm__ volatile("clflush (%0)" :: "r"(lastLine) : "memory");
			__asm__ volatile("mfence" ::: "memory");
			for (uint32_t i = 0; i < blockCount; i++)
				if (!vfPpgttWrite(root, bb + blocks[i].at * 4ULL, blocks[i].value, blocks[i].count))
					return false;
			if (dsShift.count) {
				// [group][state...][NOOP x extra] -> [Gen12 group][state...], the
				// state read back with its edits applied.
				const uint32_t n = dsShift.gap - dsShift.from;
				uint32_t region[32 + 128];
				memcpy(region, dsShift.out, dsShift.count * 4);
				if (!vfPpgttRead(root, bb + dsShift.from * 4ULL, region + dsShift.count, n) ||
				    !vfPpgttWrite(root, bb + dsShift.at * 4ULL, region, dsShift.count + n))
					return false;
			}
			for (uint32_t i = 0; i < teShiftCount; i++) {
				// [noop][cmds...][TE 4] -> [cmds...][TE 5], read back with edits applied.
				const uint32_t from = teShift[i][0], te = teShift[i][1], n = te + 4 - (from + 1);
				uint32_t region[200];
				if (!vfPpgttRead(root, bb + (from + 1) * 4ULL, region, n))
					return false;
				const uint32_t *t = region + (te - from - 1);
				uint32_t gen12[5] = {0x781C0003, t[1] & ~((1U << 19) | (1U << 20) | (3U << 22)), t[2], t[3], 0};
				uint32_t out[201];
				memcpy(out, region, (te - from - 1) * 4);
				memcpy(out + (te - from - 1), gen12, sizeof(gen12));
				if (!vfPpgttWrite(root, bb + from * 4ULL, out, n + 1))
					return false;
			}
			return true;
		}
	};
}

static IclPatcher::Edit gIclEdits[kIclMaxEdits];
static IclPatcher::Block gIclBlocks[kIclMaxBlocks];

static bool iclPatchBatch(uint32_t id, uint64_t root, uint64_t bb, const uint32_t *batch, uint32_t len, bool renderEngine) {
	IclPatcher p {id, root, bb, batch, len, renderEngine};
	p.edits = gIclEdits;
	p.blocks = gIclBlocks;
	if (gIclDumpProc[0]) {
		char self[32] {};
		proc_selfname(self, sizeof(self));
		// "@proc" dumps only the bound state (ICLSTATE), not the batches.
		const char *want = gIclDumpProc[0] == '@' ? gIclDumpProc + 1 : gIclDumpProc;
		p.dumpState = !strncmp(self, want, sizeof(self) - 1);
	}
	// STATE_BASE_ADDRESS lives in the hardware context, so a batch may use the
	// bases an earlier batch of the same context programmed. Kept per context
	// (a shared id-hashed table let one context evict another's instruction
	// base: every later VPHAL batch of it was dropped, video came out black).
	VfGucContext *ctx = gVfContexts && id < gVfContextCount ? &gVfContexts[id] : nullptr;
	if (ctx) {
		p.generalBase = ctx->iclBases[0];
		p.surfaceBase = ctx->iclBases[1];
		p.dynamicBase = ctx->iclBases[2];
		p.instructionBase = ctx->iclBases[3];
		p.indirectBase = ctx->iclBases[4];
		p.btPool = ctx->iclGlLrca && ctx->iclGlLrca == ctx->lrcaPage;
	}
	const bool raw = p.dumpState && gIclRawDump > 0 && OSDecrementAtomic(&gIclRawDump) > 0;
	auto rawDump = [&](const char *tag, const uint32_t *words) {
		SYSLOG("nyellow", "ICLRAW: %s ctx=%u batch %llx dwords=%u engine=%s", tag, id, static_cast<unsigned long long>(bb), len,
		       renderEngine ? "render" : "copy");
		for (uint32_t k = 0; k < len && k < 4096; k += 8)
			SYSLOG("nyellow", "ICLRAW: %s +%04x: %08x %08x %08x %08x %08x %08x %08x %08x", tag, k * 4, words[k], k + 1 < len ? words[k + 1] : 0,
			       k + 2 < len ? words[k + 2] : 0, k + 3 < len ? words[k + 3] : 0, k + 4 < len ? words[k + 4] : 0,
			       k + 5 < len ? words[k + 5] : 0, k + 6 < len ? words[k + 6] : 0, k + 7 < len ? words[k + 7] : 0);
	};
	if (raw)
		rawDump("in", batch);
	vfSlowMark("gate read");
	if (!p.scan())
		return false;
	vfSlowMark("gate scan");
	if (!p.apply())
		return false;
	vfSlowMark("gate apply");
	if (raw) {
		static uint32_t out[4096];
		const uint32_t n = len < 4096 ? len : 4096;
		for (uint32_t k = 0; k < n;) {
			const uint32_t take = static_cast<uint32_t>((0x1000 - ((bb + k * 4) & 0xFFF)) / 4), c = take < n - k ? take : n - k;
			if (!vfPpgttRead(root, bb + k * 4ULL, out + k, c))
				break;
			k += c;
		}
		rawDump("out", out);
	}
	if (ctx) {
		ctx->iclBases[0] = p.generalBase;
		ctx->iclBases[1] = p.surfaceBase;
		ctx->iclBases[2] = p.dynamicBase;
		ctx->iclBases[3] = p.instructionBase;
		ctx->iclBases[4] = p.indirectBase;
	}
	static uint32_t runs = 0;
	if (runs++ < 32)
		SYSLOG("nyellow", "ICLRUN: ctx=%u batch %llx runs: %u kernels, %u shaders, %u commands nooped", id,
		       static_cast<unsigned long long>(bb), p.kernels, p.shaders, p.noops);
	return true;
}

// TGL mode debug: the batches (first 512 dwords of each) a process named by
// debug.nyicl_dumpproc submits, for comparing with the ICL driver's.
void vfTglDumpBatches(uint32_t id, uint64_t root, volatile uint32_t *ring, uint32_t ringSize, uint32_t from, uint32_t to) {
	const uint32_t words = ringSize / 4;
	if (!root || !ring || !words || (words & (words - 1)) || !vfIclDumpWanted())
		return;
	static uint32_t batch[512], dumps;
	for (uint32_t i = from / 4 % words, end = to / 4 % words, guard = 0; i != end && guard < 1024 && dumps < 16; i = (i + 1) & (words - 1), guard++) {
		if (ring[i] != 0x18800101)
			continue;
		const uint64_t bb = ring[(i + 1) & (words - 1)] | (static_cast<uint64_t>(ring[(i + 2) & (words - 1)] & 0xFFFF) << 32);
		uint32_t n = 0;
		while (n < 512) {
			const uint32_t take = static_cast<uint32_t>((0x1000 - ((bb + n * 4) & 0xFFF)) / 4);
			const uint32_t c = take < 512 - n ? take : 512 - n;
			if (!vfPpgttRead(root, bb + n * 4, batch + n, c))
				break;
			n += c;
		}
		dumps++;
		SYSLOG("nyellow", "TGLDUMP: ctx=%u batch %llx dwords=%u", id, static_cast<unsigned long long>(bb), n);
		for (uint32_t k = 0; k + 8 <= n; k += 8) {
			SYSLOG("nyellow", "TGLDUMP: %llx+%04x: %08x %08x %08x %08x %08x %08x %08x %08x", static_cast<unsigned long long>(bb), k * 4,
			       batch[k], batch[k + 1], batch[k + 2], batch[k + 3], batch[k + 4], batch[k + 5], batch[k + 6], batch[k + 7]);
			bool end = false;
			for (uint32_t e = k; e < k + 8; e++)
				end |= batch[e] == 0x05000000;
			if (end)
				break;
		}
	}
}

void vfIclDryRun(uint32_t id, uint64_t root, volatile uint32_t *ring, uint32_t ringSize, uint32_t from, uint32_t to, bool renderEngine) {
	const uint32_t words = ringSize / 4;
	if (!root || !ring || !words || (words & (words - 1)))
		return;
	gIclRoots[id % 256] = {id, root};
	static uint32_t dumped = 0, dropped = 0;
	static constexpr uint32_t kBatchWords = 65536; // 256 KiB
	static uint32_t batch[kBatchWords];
	static uint32_t ringDumps = 0;
	if (ringDumps < 6) {
		ringDumps++;
		const uint32_t a = from / 4 % words, b = to / 4 % words, n = (b - a) & (words - 1);
		SYSLOG("nyellow", "ICLRING: ctx=%u from=%x to=%x (%u dwords)", id, from, to, n);
		for (uint32_t k = 0; k < n && k < 96; k += 8) {
			auto r = [&](uint32_t q) { return ring[(a + k + q) & (words - 1)]; };
			SYSLOG("nyellow", "ICLRING: +%03x: %08x %08x %08x %08x %08x %08x %08x %08x", k * 4, r(0), r(1), r(2), r(3), r(4), r(5), r(6), r(7));
		}
	}
	for (uint32_t i = from / 4 % words, end = to / 4 % words, guard = 0; i != end && guard < 1024; i = (i + 1) & (words - 1), guard++) {
		auto r = [&](uint32_t k) -> volatile uint32_t & { return ring[(i + k) & (words - 1)]; };
		if (renderEngine && ring[i] == 0x7a000004) {
			// The ring's own PIPE_CONTROLs (end of a submission) need the Gen12
			// tile cache / HDC flushes as well, or a copy engine job of the same
			// command buffer reads render targets before they reach memory.
			uint32_t d0 = r(0), d1 = r(1);
			IclPatcher::pcFix(d0, d1);
			if (d0 != r(0) || d1 != r(1)) {
				r(0) = d0, r(1) = d1;
				__asm__ volatile("clflush (%0)\n\tclflush (%1)\n\tmfence" :: "r"(&r(0)), "r"(&r(1)) : "memory");
			}
			i = (i + 5) & (words - 1), guard += 5;
			continue;
		}
		if (ring[i] != 0x18800101)
			continue;
		const uint64_t bb = r(1) | (static_cast<uint64_t>(r(2) & 0xFFFF) << 32);
		// A command buffer may chain segments with MI_BATCH_BUFFER_START (not
		// second level); every segment is read (up to 64 KiB), walked to its
		// BB_END or chain, checked and patched.
		uint64_t seg = bb;
		bool good = false;
		for (uint32_t segments = 0; segments < 32; segments++) {
			uint32_t have = 0, len = 0;
			bool ended = false, unknown = false;
			uint64_t next = 0;
			while (!ended && !next && len < kBatchWords) {
				if (len + 3 > have) {
					const uint64_t va = seg + have * 4ULL;
					const uint32_t n = static_cast<uint32_t>((0x1000 - (va & 0xFFF)) / 4);
					if (have + n > kBatchWords || !vfPpgttRead(root, va, batch + have, n))
						break;
					have += n;
					if (len + 3 > have)
						continue;
				}
				const uint32_t dw = batch[len], cl = iclCommandLength(dw);
				if (!cl) {
					unknown = true;
					break;
				}
				if ((dw >> 23) == 0x31) { // MI_BATCH_BUFFER_START inside the batch
					if ((dw >> 22) & 1) {
						static uint32_t logs = 0;
						if (logs++ < 8)
							SYSLOG("nyellow", "ICLDRY: ctx=%u batch %llx +%x: second-level batch %08x%08x", id,
							       static_cast<unsigned long long>(seg), len * 4, batch[len + 2], batch[len + 1]);
						unknown = true;
						break;
					}
					next = batch[len + 1] | (static_cast<uint64_t>(batch[len + 2] & 0xFFFF) << 32);
				}
				ended = dw == 0x05000000;
				len += cl;
			}
			if (len > have)
				len = have;
			char self[32] {};
			if (gIclDumpProc[0])
				proc_selfname(self, sizeof(self));
			bool wanted = gIclDumpProc[0] && !strncmp(self, gIclDumpProc, sizeof(self));
			if ((dumped < 24 && seg == bb) || wanted) {
				dumped++;
				SYSLOG("nyellow", "ICLDRY: ctx=%u batch %llx dwords=%u ended=%u%s", id, static_cast<unsigned long long>(seg), len,
				       ended, unknown ? " (unknown command)" : next ? " (chained)" : "");
				for (uint32_t k = 0; wanted && k < len; k += 8)
					SYSLOG("nyellow", "ICLDRY: %llx+%04x: %08x %08x %08x %08x %08x %08x %08x %08x",
					       static_cast<unsigned long long>(seg), k * 4, batch[k], batch[k + 1], batch[k + 2], batch[k + 3],
					       batch[k + 4], batch[k + 5], batch[k + 6], batch[k + 7]);
			}
			if (unknown || (!ended && !next)) {
				static uint32_t odd = 0;
				odd++;
				if (odd < 8 || !(odd & (odd - 1)))
				{
					char self[32] {};
					proc_selfname(self, sizeof(self));
					SYSLOG("nyellow", "ICLDRY: ctx=%u (%s) batch %llx +%x %08x %s (#%u)", id, self, static_cast<unsigned long long>(seg),
					       len * 4, len < have ? batch[len] : 0, unknown ? "has an unknown command" : "has no BB_END in 256 KB", odd);
					if (!have) {
						uint64_t chain[4] {};
						vfPpgttLeaf(root, seg, chain);
						SYSLOG("nyellow", "ICLDRY: ctx=%u batch %llx unreadable: chain %llx %llx %llx %llx", id, static_cast<unsigned long long>(seg),
						       static_cast<unsigned long long>(chain[0]), static_cast<unsigned long long>(chain[1]),
						       static_cast<unsigned long long>(chain[2]), static_cast<unsigned long long>(chain[3]));
					}
				}
				break;
			}
			if (!iclPatchBatch(id, root, seg, batch, len, renderEngine))
				break;
			if (wanted) {
				static uint32_t after[4096];
				const uint32_t n = len < 4096 ? len : 4096;
				if (vfPpgttRead(root, seg, after, n))
					for (uint32_t k = 0; k < n; k += 8)
						SYSLOG("nyellow", "ICLPATCHED: %llx+%04x: %08x %08x %08x %08x %08x %08x %08x %08x",
						       static_cast<unsigned long long>(seg), k * 4, after[k], after[k + 1], after[k + 2], after[k + 3],
						       after[k + 4], after[k + 5], after[k + 6], after[k + 7]);
			}
			if (ended) {
				good = true;
				break;
			}
			seg = next;
		}
		if (good)
			continue;
		r(0) = r(1) = r(2) = 0;
		for (uint32_t k = 0; k < 3; k++)
			__asm__ volatile("clflush (%0)" :: "r"(&r(k)) : "memory");
		__asm__ volatile("mfence" ::: "memory");
		dropped++;
		static uint32_t lastReported = 0;
		if (dropped != lastReported && (dropped < 32 || dropped % 256 == 0)) {
			lastReported = dropped;
			SYSLOG("nyellow", "ICLDRY: %u user batches dropped", dropped);
		}
	}
}

// Debug for GuC context resets: the commands of the submission that hung
// (reported by vfDumpResetContext), as the GPU sees them after patching.
void vfIclNoteHungBatch(uint32_t id, uint64_t bb) {
	static uint32_t reports = 0;
	if (reports++ >= 4)
		return;
	const uint64_t root = gIclRoots[id % 256].id == id ? gIclRoots[id % 256].root : 0;
	static uint32_t b[65536];
	uint32_t have = 0;
	while (root && have < 65536) {
		const uint64_t va = bb + have * 4ULL;
		const uint32_t n = static_cast<uint32_t>((0x1000 - (va & 0xFFF)) / 4);
		if (have + n > 65536 || !vfPpgttRead(root, va, b + have, n))
			break;
		have += n;
	}
	// V408: a nyva-converted video batch (Gen12 prologue): the page-table
	// state of every address it names (0x4xxxxxxx with a zero high dword).
	if (root && have > 1 && b[0] == 0x0E800000) {
		uint32_t checked = 0, missing = 0;
		for (uint32_t k = 0, cmd = 0; k + 1 < have && b[k] != 0x05000000;) {
			const uint32_t cl = iclCommandLength(b[k]);
			if (!cl || k + cl > have)
				break;
			cmd = k;
			for (uint32_t d = 1; d + 1 < cl; d++) {
				const uint32_t lo = b[cmd + d];
				if ((lo >> 28) != 4 || b[cmd + d + 1] != 0)
					continue;
				checked++;
				const uint64_t leaf = vfPpgttLeaf(root, lo & ~0xFFFULL);
				if (!(leaf & 1) && missing++ < 24)
					SYSLOG("nyellow", "V408: id=%u batch %llx +%03x %08x dw%u -> %08x not mapped (pte %llx)", id,
					       static_cast<unsigned long long>(bb), cmd * 4, b[cmd], d, lo, static_cast<unsigned long long>(leaf));
			}
			k += cl;
		}
		SYSLOG("nyellow", "V408: id=%u batch %llx: %u addresses, %u not mapped", id, static_cast<unsigned long long>(bb), checked, missing);
	}
	// V407: the last breadcrumb this context wrote; the hang is between that
	// PIPE_CONTROL and the next one.
	uint32_t slot[2] {}, from = 0, to = have;
	if (root && vfPpgttRead(root, crumbSlot(id), slot, 2)) {
		uint32_t segs = 0, hit = ~0U;
		uint64_t chain = 0;
		for (uint32_t k = 0; k < have;) {
			const uint32_t cl = iclCommandLength(b[k]);
			if (!cl || k + cl > have)
				break;
			if ((b[k] & 0xFF8000FFU) == 0x18800001U && k + 2 < have) {
				chain = b[k + 1] | (static_cast<uint64_t>(b[k + 2] & 0xFFFF) << 32);
				SYSLOG("nyellow", "ICLCRUMB: id=%u +%05x %08x chains to %llx (%u breadcrumbs before)", id, k * 4, b[k],
				       static_cast<unsigned long long>(chain), segs);
				break;
			}
			if ((b[k] >> 16) == 0x7A00 && cl == 6 && b[k + 2] == crumbSlot(id)) {
				segs++;
				if (hit != ~0U && to == have)
					to = k;
				if (b[k + 4] == slot[0]) {
					hit = b[k + 4] & 0xFFF;
					from = k;
				}
			}
			if (b[k] == 0x05000000)
				break;
			k += cl;
		}
		SYSLOG("nyellow", "ICLCRUMB: id=%u slot %08x:%08x, batch %u breadcrumbs, hang after %d (+%05x..+%05x)", id, slot[1], slot[0], segs,
		       hit == ~0U ? -1 : static_cast<int>(hit), from * 4, to * 4);
		if (hit == ~0U)
			from = 0;
		// The shaders of the hung range (VS, PS) as the GPU runs them: up to
		// 4 KiB from each kernel start (hex, for IGA).
		const uint64_t ib = gVfContexts && id < gVfContextCount ? gVfContexts[id].iclBases[3] : 0;
		if (hit != ~0U && ib) {
			uint32_t seen[8] {}, nseen = 0;
			for (uint32_t k = from; k < to && k < have;) {
				const uint32_t cl = iclCommandLength(b[k]);
				if (!cl || k + cl > have)
					break;
				const uint32_t op = b[k] >> 16;
				if ((op == 0x7820 || op == 0x7810) && cl > 2 && b[k + 1]) {
					const uint32_t ksp = b[k + 1] & ~0x3FU;
					bool dup = false;
					for (uint32_t i = 0; i < nseen; i++)
						dup |= seen[i] == ksp;
					if (!dup && nseen < 8) {
						seen[nseen++] = ksp;
						static uint32_t code[1024];
						uint32_t got = 0;
						while (got < 1024) {
							const uint64_t va = ib + ksp + got * 4ULL;
							const uint32_t n = static_cast<uint32_t>((0x1000 - (va & 0xFFF)) / 4);
							if (got + n > 1024 || !vfPpgttRead(root, va, code + got, n))
								break;
							got += n;
						}
						SYSLOG("nyellow", "ICLKERN: id=%u %s ksp %x (+%05x), %u dwords", id, op == 0x7820 ? "PS" : "VS", ksp, k * 4, got);
						for (uint32_t i = 0; i < got; i += 8) {
							SYSLOG("nyellow", "ICLKERN: %x+%03x: %08x %08x %08x %08x %08x %08x %08x %08x", ksp, i * 4, code[i], code[i + 1],
							       code[i + 2], code[i + 3], code[i + 4], code[i + 5], code[i + 6], code[i + 7]);
							// stop after an EOT send (Gen12 send/sends with EOT bit 34 of dw1)
							bool eot = false;
							for (uint32_t q = i; q < i + 8; q += 4)
								eot |= ((code[q] & 0x7F) == 0x31 || (code[q] & 0x7F) == 0x32) && !(code[q] & (1U << 29)) && (code[q + 1] & (1U << 2));
							if (eot && i > 64)
								break;
						}
					}
				}
				k += cl;
			}
		}
		// Not in this buffer: follow its chain (second level / continuation).
		static uint32_t depth = 0;
		if (hit == ~0U && chain && chain != bb && depth < 2) {
			depth++;
			reports--;
			vfIclNoteHungBatch(id, chain);
			depth--;
			return;
		}
	}
	uint32_t lines = 0;
	for (uint32_t k = from; k < to && lines < 400;) {
		const uint32_t cl = iclCommandLength(b[k]);
		if (!cl || k + cl > have)
			break;
		if (b[k]) {
			SYSLOG("nyellow", "ICLHUNGCMD: id=%u +%05x [%u] %08x %08x %08x %08x %08x %08x %08x %08x", id, k * 4, cl, b[k], cl > 1 ? b[k + 1] : 0,
			       cl > 2 ? b[k + 2] : 0, cl > 3 ? b[k + 3] : 0, cl > 4 ? b[k + 4] : 0, cl > 5 ? b[k + 5] : 0, cl > 6 ? b[k + 6] : 0,
			       cl > 7 ? b[k + 7] : 0);
			lines++;
		}
		if (b[k] == 0x05000000)
			break;
		k += cl;
	}
}

// Debug for GuC CAT errors: which addresses a batch uses are not mapped in
// the context's PPGTT (vfPpgttRead fails on a non-present translation).
void vfIclProbeBatch(uint32_t id, uint64_t root, uint64_t bb) {
	static uint32_t batch[16384];
	uint32_t have = 0;
	while (have < 16384) {
		const uint64_t va = bb + have * 4ULL;
		const uint32_t n = static_cast<uint32_t>((0x1000 - (va & 0xFFF)) / 4);
		if (have + n > 16384 || !vfPpgttRead(root, va, batch + have, n))
			break;
		have += n;
	}
	if (have < 4)
		SYSLOG("nyellow", "ICLPROBE: id=%u root=%llx batch %llx readable %u dwords", id, static_cast<unsigned long long>(root),
		       static_cast<unsigned long long>(bb), have);
	uint64_t surface = 0, dynamic = 0, instruction = 0, general = 0;
	uint32_t bad = 0;
	auto probe = [&](const char *what, uint32_t at, uint64_t va) {
		if (!va)
			return;
		uint64_t chain[4] {};
		const uint64_t leaf = vfPpgttLeaf(root, va & ~3ULL, chain);
		const bool ro = leaf && (!(leaf & 2) || !(chain[0] & 2) || !(chain[1] & 2) || ((chain[2] & 1) && !(chain[2] & 0x80) && !(chain[2] & 2)));
		if ((!leaf || ro) && bad++ < 24)
			SYSLOG("nyellow", "ICLPROBE: id=%u +%x %s %llx %s (%llx %llx %llx %llx)", id, at * 4, what, static_cast<unsigned long long>(va),
			       leaf ? "READ-ONLY" : "NOT MAPPED", chain[0], chain[1], chain[2], chain[3]);
	};
	for (uint32_t k = 0; k < have;) {
		const uint32_t dw = batch[k], cl = iclCommandLength(dw), op = dw >> 16;
		if (!cl || k + cl > have)
			break;
		auto a64 = [&](uint32_t i) { return (batch[k + i] | (static_cast<uint64_t>(batch[k + i + 1] & 0xFFFF) << 32)); };
		if (dw == 0x61010014) {
			general = a64(1) & ~0xFFFULL;
			surface = a64(4) & ~0xFFFULL;
			dynamic = a64(6) & ~0xFFFULL;
			instruction = a64(10) & ~0xFFFULL;
			probe("general base", k, general);
			probe("surface base", k, surface);
			probe("dynamic base", k, dynamic);
			probe("instruction base", k, instruction);
		} else if (op == 0x7808) {
			for (uint32_t i = 1; i + 3 < cl; i += 4) {
				const uint64_t base = a64(i + 1), size = batch[k + i + 3];
				const uint32_t before = bad;
				for (uint64_t off = 0; base && off < size && off < 16ULL * 1024 * 1024 && bad == before; off += 0x1000)
					probe("vertex buffer", k, base + off);
				if (base && size)
					probe("vertex buffer end", k, base + size - 1);
			}
		} else if ((op == 0x782B || op == 0x782C || op == 0x782D || op == 0x782E || op == 0x782F) && dynamic && batch[k + 1]) {
			uint32_t sm[64] {};
			if (vfPpgttRead(root, dynamic + (batch[k + 1] & ~0x1FU), sm, 64))
				for (uint32_t i = 0; i < 16; i++)
					if (sm[i * 4 + 2] & 0xFFFFE0)
						probe("border color", k, dynamic + (sm[i * 4 + 2] & 0xFFFFE0));
		} else if (op == 0x780A) {
			probe("index buffer", k, a64(2));
		} else if ((op == 0x7805 || op == 0x7806 || op == 0x7807) && cl >= 4) {
			static uint32_t dsLogs = 0;
			if (dsLogs++ < 48)
				SYSLOG("nyellow", "ICLPROBE: id=%u +%x %s %08x %08x %08x %08x %08x %08x %08x %08x", id, k * 4,
				       op == 0x7805 ? "DEPTH" : op == 0x7806 ? "STENCIL" : "HIZ", batch[k], batch[k + 1], batch[k + 2], batch[k + 3],
				       cl > 4 ? batch[k + 4] : 0, cl > 5 ? batch[k + 5] : 0, cl > 6 ? batch[k + 6] : 0, cl > 7 ? batch[k + 7] : 0);
			probe(op == 0x7805 ? "depth buffer" : op == 0x7806 ? "stencil buffer" : "hiz buffer", k, a64(2));
		} else if ((dw >> 29) == 0 && ((dw >> 23) == 0x24 || (dw >> 23) == 0x20 || (dw >> 23) == 0x29 || (dw >> 23) == 0x1C ||
		                               (dw >> 23) == 0x2E || (dw >> 23) == 0x2F || (dw >> 23) == 0x26) && (dw & (1U << 22))) {
			// MI_STORE_REGISTER_MEM / STORE_DATA_IMM / LOAD_REGISTER_MEM / SEMAPHORE_WAIT
			// / ATOMIC / FLUSH_DW with a GGTT address inside a user batch.
			static uint32_t ggttLogs = 0;
			if (ggttLogs++ < 64)
				SYSLOG("nyellow", "ICLPROBE: id=%u +%x GGTT command %08x %08x %08x %08x", id, k * 4, dw, batch[k + 1], k + 2 < have ? batch[k + 2] : 0,
				       k + 3 < have ? batch[k + 3] : 0);
		} else if (op == 0x7A00 && cl >= 6 && ((batch[k + 1] >> 14) & 3)) {
			if (!(batch[k + 1] & (1U << 24)))
				probe("pipe control post-sync", k, a64(2));
			else {
				static uint32_t pcLogs = 0;
				if (pcLogs++ < 64)
					SYSLOG("nyellow", "ICLPROBE: id=%u +%x GGTT PIPE_CONTROL %08x %08x %08x %08x", id, k * 4, batch[k + 1], batch[k + 2], batch[k + 3],
					       batch[k + 4]);
			}
		} else if ((op >= 0x7826 && op <= 0x782A) && surface) {
			uint32_t bt[16] {};
			if (!vfPpgttRead(root, surface + (batch[k + 1] & 0xFFE0), bt, 16))
				probe("binding table", k, surface + (batch[k + 1] & 0xFFE0));
			else
				for (uint32_t e = 0; e < 16; e++) {
					uint32_t ss[10] {};
					if (!bt[e])
						continue;
					if (!vfPpgttRead(root, surface + (bt[e] & ~0x3FU), ss, 10))
						probe("surface state", k, surface + (bt[e] & ~0x3FU));
					else if ((ss[0] >> 29) != 7 && ((ss[6] & 7) || (ss[7] & 0xC0000000U))) {
						static uint32_t auxLogs = 0;
						if (auxLogs++ < 16)
							SYSLOG("nyellow", "ICLPROBE: id=%u +%x bt[%u] AUX/compression ss6=%08x ss7=%08x", id, k * 4, e, ss[6], ss[7]);
					}
					if (ss[0] && (ss[0] >> 29) != 7) {
						const uint64_t base = ss[8] | (static_cast<uint64_t>(ss[9] & 0xFFFF) << 32);
						const uint64_t width = (ss[2] & 0x3FFF) + 1, height = ((ss[2] >> 16) & 0x3FFF) + 1, pitch = (ss[3] & 0x3FFFF) + 1;
						const uint32_t fmt = (ss[0] >> 18) & 0x1FF, tile = (ss[0] >> 12) & 3;
						const uint64_t bpp = (fmt >= 0x80 && fmt < 0xC0) ? 8 : fmt >= 0x100 ? 2 : 4;
						const uint32_t before = bad;
						if ((ss[0] >> 29) == 4) {
							probe("buffer", k, base);
						} else if (tile == 3) { // Y-major: 128 B x 32 row tiles
							const uint64_t tilesX = (width * bpp + 127) / 128, tilesY = (height + 31) / 32;
							for (uint64_t ty = 0; ty < tilesY && bad == before; ty++)
								for (uint64_t tx = 0; tx < tilesX && bad == before; tx++)
									probe("Y tile", k, base + ty * pitch * 32 + tx * 4096);
						} else if (tile == 0) {
							for (uint64_t y = 0; y < height && bad == before; y++) {
								probe("linear row", k, base + y * pitch);
								probe("linear row end", k, base + y * pitch + width * bpp - 1);
							}
						}
						if (bad != before)
							SYSLOG("nyellow", "ICLPROBE: id=%u   bt[%u] surface %llx %llux%llu pitch %llu tile %u fmt %x", id, e, static_cast<unsigned long long>(base),
							       static_cast<unsigned long long>(width), static_cast<unsigned long long>(height),
							       static_cast<unsigned long long>(pitch), tile, fmt);
					}
				}
		} else if ((op == 0x7810 || op == 0x7820 || op == 0x781D || op == 0x781B || op == 0x7811) && instruction) {
			probe("kernel", k, instruction + (batch[k + 1] & ~0x3FU));
		} else if ((op == 0x7821 || op == 0x7823 || op == 0x780E || op == 0x7824) && dynamic) {
			probe("dynamic state", k, dynamic + (batch[k + 1] & ~0x3FU));
		} else if (op == 0x7815 || op == 0x7816 || op == 0x7817 || op == 0x7819 || op == 0x781A) {
			for (uint32_t i = 3, b = 0; i + 1 < cl && i < 11; i += 2, b++) {
				const uint32_t len = b < 2 ? (batch[k + 1] >> (16 * b)) & 0xFFFF : (batch[k + 2] >> (16 * (b - 2))) & 0xFFFF;
				const uint64_t va = a64(i) & ~0x1FULL;
				if (!va || !len)
					continue;
				probe("push constant buffer", k, va);
				probe("push constant buffer end", k, va + len * 32ULL - 1);
				if (b == 0 && dynamic)
					probe("push constant buffer0 (dynamic-relative)", k, dynamic + va);
			}
		}
		if (dw == 0x05000000)
			break;
		k += cl;
	}
	if (bad)
		SYSLOG("nyellow", "ICLPROBE: id=%u batch %llx: %u unmapped", id, static_cast<unsigned long long>(bb), bad);
}
