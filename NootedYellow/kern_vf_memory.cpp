//  Copyright © 2026 Stezza @ inc. Licensed under the Thou Shalt Not Profit License version 1.0. See LICENSE for
//  details.
#include "kern_vf_internal.hpp"
#include "kern_layout.hpp"

bool TglAccel::vfAllocMoreCommandBuffers(void *pool)
{
	VfSlowSubmitLog slow("command pool growth");
	PANIC_COND(!callback || !callback->oIOAccelAllocMoreCommandBuffers,
	           "nyellow", "Missing native command-pool growth trampoline");
	const bool target = pool && gVfIdentity == VfIdentity::Virtual &&
		gVfAccelerator &&
		getMember<void *>(pool, NYIOAccelCommandPool::acceleratorOffset) ==
			gVfAccelerator;
	const uint16_t maximum = target ?
		getMember<uint16_t>(pool, NYIOAccelCommandPool::maximumOffset) : 0;
	const uint16_t previousCount = target ?
		getMember<uint16_t>(pool, NYIOAccelCommandPool::countOffset) : 0;
	const bool nativeSuccess = FunctionCast(
		vfAllocMoreCommandBuffers,
		callback->oIOAccelAllocMoreCommandBuffers)(pool);
	if (!target || !nativeSuccess)
		return nativeSuccess;

	const uint16_t publishedCount =
		getMember<uint16_t>(pool, NYIOAccelCommandPool::countOffset);
	const int16_t current =
		getMember<int16_t>(pool, NYIOAccelCommandPool::currentOffset);
	if (previousCount >= NYIOAccelCommandPool::slotCapacity)
		return false;
	const size_t slot = NYIOAccelCommandPool::slotsOffset +
		static_cast<size_t>(previousCount) * NYIOAccelCommandPool::slotStride;
	const uintptr_t memory = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, slot));
	const uintptr_t gpuMapping = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, slot + sizeof(uintptr_t)));
	const uintptr_t cpuMapping = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, slot + 2 * sizeof(uintptr_t)));
	const bool complete = NYIOAccelCommandPool::completedGrowth(
		nativeSuccess, maximum, previousCount, publishedCount, current,
		memory, gpuMapping, cpuMapping);
	if (!complete)
		SYSLOG("nyellow", "V268: rejecting incomplete VF command-pool growth old=%u new=%u current=%d",
		       previousCount, publishedCount, current);
	return complete;
}

// V367: the 256-slot walk is for refusal diagnostics; the getter runs for
// every command write, so its pre-call snapshot skips it.
static NYIOAccelCommandPool::ControlFrame vfCommandPoolFrame(void *pool, bool slots = true)
{
	NYIOAccelCommandPool::ControlFrame frame {};
	frame.maximum = getMember<uint16_t>(pool, NYIOAccelCommandPool::maximumOffset);
	frame.count = getMember<uint16_t>(pool, NYIOAccelCommandPool::countOffset);
	frame.current = getMember<int16_t>(pool, NYIOAccelCommandPool::currentOffset);
	frame.bytes = getMember<uint32_t>(pool, NYIOAccelCommandPool::bufferBytesOffset);
	frame.reserved = getMember<uint32_t>(pool, NYIOAccelCommandPool::reservedBytesOffset);
	frame.allocationOptions = getMember<uint32_t>(pool, NYIOAccelCommandPool::allocationOptionsOffset);
	frame.mappingOptions = getMember<uint32_t>(pool, NYIOAccelCommandPool::mappingOptionsOffset);
	frame.alignment = getMember<uint64_t>(pool, NYIOAccelCommandPool::alignmentOffset);
	frame.start = getMember<uintptr_t>(pool, NYIOAccelCommandPool::startOffset);
	frame.end = getMember<uintptr_t>(pool, NYIOAccelCommandPool::endOffset);
	frame.cursor = getMember<uintptr_t>(pool, NYIOAccelCommandPool::cursorOffset);
	frame.links = (getMember<void *>(pool, 0x10) != nullptr ? 1U : 0U) |
		(getMember<void *>(pool, 0x18) != nullptr ? 2U : 0U) |
		(getMember<void *>(pool, 0x20) != nullptr ? 4U : 0U) |
		(getMember<void *>(pool, 0x28) != nullptr ? 8U : 0U) |
		(getMember<void *>(pool, NYIOAccelCommandPool::recordOffset) != nullptr ? 16U : 0U);
	for (size_t index = 0; slots && index < NYIOAccelCommandPool::slotCapacity; ++index) {
		const size_t slot = NYIOAccelCommandPool::slotsOffset + index * NYIOAccelCommandPool::slotStride;
		frame.slot(index, getMember<void *>(pool, slot) != nullptr,
			getMember<void *>(pool, slot + sizeof(uintptr_t)) != nullptr,
			getMember<void *>(pool, slot + 2 * sizeof(uintptr_t)) != nullptr);
	}
	return frame;
}

void *TglAccel::vfGetCommandBufferPtrNoInc(void *pool, uint32_t dwords)
{
	PANIC_COND(!callback || !callback->oIOAccelGetCommandBufferPtrNoInc,
	           "nyellow", "Missing native command-pool getter trampoline");
	const bool target = pool && gVfIdentity == VfIdentity::Virtual &&
		gVfAccelerator &&
		getMember<void *>(pool, NYIOAccelCommandPool::acceleratorOffset) ==
			gVfAccelerator;
	vfSlowMark(">getptr");
	const NYIOAccelCommandPool::ControlFrame before = target ?
		vfCommandPoolFrame(pool, false) : NYIOAccelCommandPool::ControlFrame {};
	vfSlowMark("getptr pre");
	void *const result = FunctionCast(
		vfGetCommandBufferPtrNoInc,
		callback->oIOAccelGetCommandBufferPtrNoInc)(pool, dwords);
	vfSlowMark("getptr native");
	if (!target)
		return result;

	const uint16_t maximum =
		getMember<uint16_t>(pool, NYIOAccelCommandPool::maximumOffset);
	const uint16_t count =
		getMember<uint16_t>(pool, NYIOAccelCommandPool::countOffset);
	const int16_t current =
		getMember<int16_t>(pool, NYIOAccelCommandPool::currentOffset);
	uintptr_t memory = 0, gpuMapping = 0, cpuMapping = 0;
	if (current >= 0 && static_cast<uint16_t>(current) < count &&
	    static_cast<uint16_t>(current) < NYIOAccelCommandPool::slotCapacity) {
		const size_t slot = NYIOAccelCommandPool::slotsOffset +
			static_cast<size_t>(current) * NYIOAccelCommandPool::slotStride;
		memory = reinterpret_cast<uintptr_t>(getMember<void *>(pool, slot));
		gpuMapping = reinterpret_cast<uintptr_t>(
			getMember<void *>(pool, slot + sizeof(uintptr_t)));
		cpuMapping = reinterpret_cast<uintptr_t>(
			getMember<void *>(pool, slot + 2 * sizeof(uintptr_t)));
	}
	const uintptr_t start = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, NYIOAccelCommandPool::startOffset));
	const uintptr_t end = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, NYIOAccelCommandPool::endOffset));
	const uintptr_t cursor = reinterpret_cast<uintptr_t>(
		getMember<void *>(pool, NYIOAccelCommandPool::cursorOffset));
	const bool complete = NYIOAccelCommandPool::hasReturnedCapacity(
		maximum, count, current, memory, gpuMapping, cpuMapping,
		start, end, cursor, reinterpret_cast<uintptr_t>(result), dwords,
		getMember<uint32_t>(pool, NYIOAccelCommandPool::bufferBytesOffset),
		getMember<uint32_t>(pool, NYIOAccelCommandPool::reservedBytesOffset));
	if (!complete) {
		const NYIOAccelCommandPool::ControlFrame after = vfCommandPoolFrame(pool);
		const char *const refusal = NYIOAccelCommandPool::returnedCapacityRefusal(
			maximum, count, current, memory, gpuMapping, cpuMapping,
			start, end, cursor, reinterpret_cast<uintptr_t>(result), dwords,
			getMember<uint32_t>(pool, NYIOAccelCommandPool::bufferBytesOffset),
			getMember<uint32_t>(pool, NYIOAccelCommandPool::reservedBytesOffset));
		const uintptr_t returned = reinterpret_cast<uintptr_t>(result);
		const uint64_t remaining = returned >= start && returned <= end ?
			static_cast<uint64_t>(end - returned) : 0;
		vfMarkProtocolFault("VF command-pool getter returned inadequate capacity");
		PANIC_COND(true, "nyellow",
		           "V272: refusing inadequate VF command buffer request=%u current=%d count=%u"
		           " V362: reason=%s remaining=%llu BEFORE" NY_POOL_FRAME_FORMAT
		           " AFTER" NY_POOL_FRAME_FORMAT,
		           dwords, current, count, refusal, remaining,
		           NY_POOL_FRAME_ARGS(before), NY_POOL_FRAME_ARGS(after));
	}
	vfSlowMark("getptr post");
	return result;
}

#undef NY_POOL_FRAME_ARGS
#undef NY_POOL_FRAME_FORMAT
#undef NY_POOL_MASK_ARGS
#undef NY_POOL_MASK_FORMAT

static bool vfEventVectorGrowChecked(void *vector, size_t requested,
	bool (*native)(void *, size_t))
{
	PANIC_COND(!vector || !native, "nyellow",
	           "Missing VF event-vector growth state or trampoline");
	if (gVfIdentity == VfIdentity::Virtual) {
		const size_t vectorSize =
			getMember<size_t>(vector, NYEventVector::sizeOffset);
		const size_t capacity =
			getMember<size_t>(vector, NYEventVector::capacityOffset);
		const uintptr_t storage = reinterpret_cast<uintptr_t>(
			getMember<void *>(vector, NYEventVector::storageOffset));
		if (!NYEventVector::hasConsistentState(vectorSize, capacity, storage) ||
		    !NYEventVector::hasRepresentableRequest(requested)) {
			vfMarkProtocolFault("VF event-vector growth received unsafe pre-state");
			PANIC_COND(true, "nyellow",
			           "V273: refusing unsafe VF event vector size=%llu capacity=%llu request=%llu",
			           static_cast<uint64_t>(vectorSize), static_cast<uint64_t>(capacity),
			           static_cast<uint64_t>(requested));
		}
	}
	const bool nativeResult = native(vector, requested);
	if (gVfIdentity != VfIdentity::Virtual)
		return nativeResult;
	const size_t vectorSize =
		getMember<size_t>(vector, NYEventVector::sizeOffset);
	const size_t capacity =
		getMember<size_t>(vector, NYEventVector::capacityOffset);
	const uintptr_t storage = reinterpret_cast<uintptr_t>(
		getMember<void *>(vector, NYEventVector::storageOffset));
	if (!NYEventVector::hasCapacity(
	        vectorSize, capacity, storage, requested)) {
		vfMarkProtocolFault("VF event-vector growth did not publish requested capacity");
		PANIC_COND(true, "nyellow",
		           "V273: refusing incomplete VF event vector size=%llu capacity=%llu request=%llu",
		           static_cast<uint64_t>(vectorSize), static_cast<uint64_t>(capacity),
		           static_cast<uint64_t>(requested));
	}
	return nativeResult;
}

bool TglAccel::vf2DEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVf2DEventVectorGrow,
	           "nyellow", "Missing 2D event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVf2DEventVectorGrow));
}

bool TglAccel::vfAcceleratorEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfAcceleratorEventVectorGrow,
	           "nyellow", "Missing accelerator event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfAcceleratorEventVectorGrow));
}

bool TglAccel::vfRenderEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfRenderEventVectorGrow,
	           "nyellow", "Missing render event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfRenderEventVectorGrow));
}

bool TglAccel::vfBlitEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfBlitEventVectorGrow,
	           "nyellow", "Missing blit event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfBlitEventVectorGrow));
}

bool TglAccel::vfGLEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfGLEventVectorGrow,
	           "nyellow", "Missing GL event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfGLEventVectorGrow));
}

bool TglAccel::vfResourceEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfResourceEventVectorGrow,
	           "nyellow", "Missing resource event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfResourceEventVectorGrow));
}

bool TglAccel::vfSharedEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfSharedEventVectorGrow,
	           "nyellow", "Missing shared event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfSharedEventVectorGrow));
}

bool TglAccel::vfSurfaceEventVectorGrow(void *vector, size_t requested)
{
	PANIC_COND(!callback || !callback->oVfSurfaceEventVectorGrow,
	           "nyellow", "Missing surface event-vector growth trampoline");
	using Grow = bool (*)(void *, size_t);
	return vfEventVectorGrowChecked(vector, requested,
		reinterpret_cast<Grow>(callback->oVfSurfaceEventVectorGrow));
}

static bool vfScratchReady();

bool TglAccel::IGMemoryManagerInitSegments(void *that)
{
	if (gVfIdentity != VfIdentity::Virtual || !that || !vfBootstrapDirectGgtt())
		return false;

	// The pinned native body only writes four IGAddressRange fields, but obtains
	// the first two from physical stolen memory and BAR2. A VF owns neither.
	// IGMemoryManager::init also ignores this method's return value, so an
	// unusable plan must fault the protocol and force the later global-page-table
	// initializer to fail instead of merely returning false here.
	const auto plan = NYGgtt::vfSegmentPlan(gVfGGTTBase, gVfGGTTSize);
	if (!plan.valid) {
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xA0)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xA8)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xB0)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xB8)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xC0)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xC8)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xD0)) = 0;
		getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xD8)) = 0;
		vfMarkProtocolFault("VF assignment cannot satisfy memory-manager segments");
		return false;
	}

	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xA0)) = plan.globalStart;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xA8)) = plan.globalLength;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xB0)) = plan.globalStart;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xB8)) = plan.globalLength;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xC0)) = plan.unified32Start;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xC8)) = plan.unified32Length;
	// This is the native 48-bit canonical PPGTT range. It is virtual address
	// space and must not be clipped to the VF's GGTT aperture.
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xD0)) = 0x40000000ULL;
	getMember<uint64_t>(that, NY_OFF(IGMemoryManager, 0xD8)) = 0xFFFFFFFFC0000000ULL;

	vfScratchReady();
	SYSLOG("nyellow", "V217: patched IGMemoryManager GGTT ranges global=[0x%llx,+0x%llx] unified=[0x%llx,+0x%llx]",
	       static_cast<unsigned long long>(plan.globalStart),
	       static_cast<unsigned long long>(plan.globalLength),
	       static_cast<unsigned long long>(plan.unified32Start),
	       static_cast<unsigned long long>(plan.unified32Length));
	return true;
}

// V410: any VF access to the GGTT PTE window in BAR0 (GSM), a read even more
// than a write, made while the PF is using the GPU can make a concurrent PF
// access go out as a DMA write to IOVA 0 under the PF requester ID (host
// DMAR "[00:02.0] fault addr 0x0 [fault reason 0x05]"). Plain register reads
// do not. The GGTT-update relay that avoids this (Wa_22018453856) exists only
// on MTL/ARL. So the guest never reads the window and stores only real
// changes, from two CPU-side views of every VF PTE, kept as page frame
// numbers (every guest PTE is encodeSystemMemory(): address | present);
// 0 = never stored, i.e. the PF provisioning value 0x1 (present, address 0).
//  view: what Apple's driver believes the GGTT holds, including the maps V407
//        keeps out of the hardware. Native reads return it, so the all-task
//        synchronizer copies the same entries into every PPGTT as without
//        V407 (copying the hardware value would replace live PPGTT mappings
//        of skipped surfaces with the dummy page on a display mode change).
//  hw:   what the GSM holds; decides whether a store is needed at all.
static uint32_t *gVfGgttView, *gVfGgttHw;
static uint64_t gVfGgttPages;
static constexpr uint64_t kVfPteUntouched = 0x1;

static inline bool vfGgttIndex(uint64_t gpu, uint64_t &index)
{
	if (!gVfGgttView || gpu < gVfGGTTBase)
		return false;
	index = (gpu - gVfGGTTBase) >> 12;
	return index < gVfGgttPages;
}

static inline uint32_t vfGgttPfn(uint64_t pte) { return static_cast<uint32_t>(pte >> 12); }

// Any map or unmap, stored or not, changes what native reads return
// (emptyKernelPpgttBootstrap is valid only before the first one).
static inline void vfGgttNoteMutation()
{
	if (!gVfGgttMutationSeen)
		OSCompareAndSwap(0, 1, &gVfGgttMutationSeen);
}

static inline void vfGgttHwStore(volatile uint64_t *pteBase, uint64_t gpu, uint64_t pte)
{
	pteBase[gpu >> 12] = pte;
}

// Map one page: the view always follows; the hardware only when `hardware`
// (not a V407-skipped map) and the GSM does not already hold it.
// Returns whether a GSM store happened.
static bool vfGgttMapPage(volatile uint64_t *pteBase, uint64_t gpu, uint64_t pte, bool hardware)
{
	vfGgttNoteMutation();
	uint64_t index = 0;
	if (!vfGgttIndex(gpu, index)) {
		vfGgttHwStore(pteBase, gpu, pte);
		return true;
	}
	const uint32_t pfn = vfGgttPfn(pte);
	gVfGgttView[index] = pfn;
	if (!hardware || gVfGgttHw[index] == pfn)
		return false;
	vfGgttHwStore(pteBase, gpu, pte);
	gVfGgttHw[index] = pfn;
	return true;
}

// Unmap one page to the dummy PTE. A GSM entry that already holds the dummy
// page or was never stored (skipped or never mapped) is left alone.
static bool vfGgttUnmapPage(volatile uint64_t *pteBase, uint64_t gpu, uint64_t dummyPte)
{
	vfGgttNoteMutation();
	uint64_t index = 0;
	if (!vfGgttIndex(gpu, index)) {
		vfGgttHwStore(pteBase, gpu, dummyPte);
		return true;
	}
	const uint32_t pfn = vfGgttPfn(dummyPte);
	gVfGgttView[index] = pfn;
	if (gVfGgttHw[index] == 0 || gVfGgttHw[index] == pfn)
		return false;
	vfGgttHwStore(pteBase, gpu, dummyPte);
	gVfGgttHw[index] = pfn;
	return true;
}

bool TglAccel::IGHardwareGlobalPageTableInitWithOptions(void *that,
                                                     void *accelerator,
                                                     const NYIGAddressRange &range,
                                                     void *mmioBase,
                                                     uint64_t dummyPage,
                                                     uint32_t options)
{
	if (gVfIdentity != VfIdentity::Virtual || !that || !accelerator ||
	    !NYGgtt::nativePhysicalRange(dummyPage, 0x1000)) {
		vfMarkProtocolFault("invalid VF GGTT receiver or truncated dummy DMA address");
		return false;
	}
	if (!vfBootstrapDirectGgtt())
		return false;

	// Native init's second loop clears from range.end to range.start + 4 GiB,
	// not to 4 GiB. A nonzero VF base would index beyond the 8 MiB PTE window.
	// Suppress both native loops for the admitted direct VF transport
	// (i915 nop_clear_range).
	// In this inspected payload the first loop is skipped by unsigned wrap,
	// and length == 4 GiB skips the second. No fabricated range is published.
	const NYIGAddressRange noDirectClear {UINT64_MAX, 0x100000000ULL};
	auto *cb = NYellow::callback;
	if (!cb || !cb->setRMMIOIfNecessary())
		return false;
	if (!cb->getRMMIOAddress() || cb->getRMMIOLength() < kVfDirectBar0Bytes) {
		SYSLOG("nyellow", "V219: full BAR0 mapping unavailable for direct GGTT");
		return false;
	}

	// Apple's accelerator-created mapping covered only the lower MMIO pages in
	// V216, so initWithOptions faulted when it reached BAR0+8 MiB. Reuse the
	// complete IOPCIDevice BAR0 mapping owned by NootedYellow; this is the direct
	// GGTT transport selected by Linux for this media-version-12 VF.
	void *fullBar0 = const_cast<UInt32 *>(cb->getRMMIOAddress());
	const bool result = FunctionCast(IGHardwareGlobalPageTableInitWithOptions,
	                                 callback->oIGHardwareGlobalPageTableInitWithOptions)(that,
	                                                                                      accelerator,
	                                                                                      noDirectClear,
	                                                                                      fullBar0,
	                                                                                      dummyPage,
	                                                                                      options);
	if (result) {
		gVfGlobalPageTable = that;
		// Both views start at "never stored" without touching the window: the
		// PF provisions every VF PTE before the guest runs and only the guest
		// changes them later.
		if (!gVfGgttView && vfDirectPteBase(that)) {
			const uint64_t pages = gVfGGTTSize >> 12;
			gVfGgttHw = static_cast<uint32_t *>(IOMallocZero(pages * sizeof(uint32_t)));
			gVfGgttView = gVfGgttHw ? static_cast<uint32_t *>(IOMallocZero(pages * sizeof(uint32_t))) : nullptr;
			if (gVfGgttView)
				gVfGgttPages = pages;
			SYSLOG("nyellow", "V410: GGTT PTE views %llu pages", gVfGgttPages);
		}
	}
	SYSLOG("nyellow", "V219: direct global GGTT init ret=%d AppleMMIO=%p fullBAR0=%p len=0x%llx range=[0x%llx,+0x%llx]",
	       result, mmioBase, fullBar0,
	       static_cast<unsigned long long>(cb->getRMMIOLength()),
	       static_cast<unsigned long long>(range.start),
	       static_cast<unsigned long long>(range.length));
	return result;
}

volatile uint64_t *vfDirectPteBase(void *that)
{
	auto *pteBase = that ? getMember<volatile uint64_t *>(that, NY_OFF(IGHardwareGlobalPageTable, 0x28)) : nullptr;
	auto *cb = NYellow::callback;
	if (!pteBase || !cb || !cb->getRMMIOAddress() ||
	    cb->getRMMIOLength() < kVfDirectBar0Bytes ||
	    pteBase != reinterpret_cast<volatile uint64_t *>(
	        const_cast<UInt32 *>(cb->getRMMIOAddress()) +
	        kVfGGTTPteBase / sizeof(UInt32)))
		return nullptr;
	return pteBase;
}

// V407: VF GGTT stores are rarer triggers than reads but still trigger at
// volume (~1 fault per 400k stores with the PF busy). The hot path: a resource
// without an IOAccelShared (a global IOSurface) belongs to the kernel GPU task
// (IOAccelResource2::getGPUTask -> accel+0x150), whose managed page-table list
// holds the GGTT besides its PPGTT, so every pageon of such a surface
// (VideoToolbox pixel transfers: ~1500 pages per frame) is also mapped page by
// page into the GGTT. That alias exists for display scanout and the CPU
// aperture. A VF has no display engine, the aperture uses its own mapping
// (addToAperture), and every hardware context, including the kernel task's,
// starts batches from its PPGTT (no context sets the GGTT batch bit,
// IGHardwareRingBuffer::getBatchBufferAddressSpaceIndicator), so skip only the
// GGTT half of these commits; the kernel task's own buffers (context images,
// rings, IGSharedMappedBuffer) still get their GGTT mappings, which GuC needs.
static thread_t gVfGgttSkipThreads[16];

static bool vfGgttSkipThisThread()
{
	const thread_t self = current_thread();
	for (auto t : gVfGgttSkipThreads)
		if (t == self)
			return true;
	return false;
}

// IOAccelResource2 +0x68: owning IOAccelShared (null for global resources).
static bool vfIsGlobalResource(void *resource)
{
	// Without the views a skipped map would be invisible to native reads.
	return gVfIdentity == VfIdentity::Virtual && gVfGgttView && !getMember<void *>(resource, 0x68);
}

static size_t vfGgttSkipEnter()
{
	const thread_t self = current_thread();
	for (size_t i = 0; i < arrsize(gVfGgttSkipThreads); i++)
		if (OSCompareAndSwapPtr(nullptr, self, &gVfGgttSkipThreads[i]))
			return i;
	return arrsize(gVfGgttSkipThreads);
}

static void vfGgttSkipLeave(size_t slot)
{
	if (slot < arrsize(gVfGgttSkipThreads))
		gVfGgttSkipThreads[slot] = nullptr;
}

uint64_t TglAccel::IGAccelResourcePageon(void *that, void *event, bool wait, uint64_t options)
{
	auto original = FunctionCast(IGAccelResourcePageon, callback->oIGAccelResourcePageon);
	if (!vfIsGlobalResource(that))
		return original(that, event, wait, options);
	const size_t slot = vfGgttSkipEnter();
	const uint64_t result = original(that, event, wait, options);
	vfGgttSkipLeave(slot);
	return result;
}

// pageoff prepares the resource in its GPU task as well.
uint64_t TglAccel::IGAccelResourcePageoff(void *that, void *event, bool wait, bool *done, uint64_t options)
{
	auto original = FunctionCast(IGAccelResourcePageoff, callback->oIGAccelResourcePageoff);
	if (!vfIsGlobalResource(that))
		return original(that, event, wait, done, options);
	const size_t slot = vfGgttSkipEnter();
	const uint64_t result = original(that, event, wait, done, options);
	vfGgttSkipLeave(slot);
	return result;
}

// V369: processes still create resources while the system shuts down (a
// Blit3D context at exit). Once every context is retired and translations are
// invalidated (gVfDmaQuiesced), no GPU work can consume a GGTT entry, so later
// maps need no invalidation; refusing them faulted the VF and the next
// mapping panicked.
static bool vfCanCompleteGgttUpdate()
{
	OSSynchronizeIO();
	if (!gVfCtbEverEnabled || gVfDmaQuiesced)
		return true;
	if (!gVfHardwareGuc || !gVfCtbEnabled || gVfCtbStopped ||
	    gVfProtocolFault || !vfCanWaitForGuc(gVfHardwareGuc)) {
		vfMarkProtocolFault("VF GGTT update has no synchronous TLB transport");
		return false;
	}
	return true;
}

static bool vfCompleteGgttUpdate()
{
	// An aligned volatile 64-bit store replaces Apple's split high/low PTE
	// writes. Drain the WC/MMIO aperture before publishing or invalidating it.
	OSSynchronizeIO();
	__asm__ volatile("sfence" ::: "memory");
	OSSynchronizeIO();
	if (!gVfCtbEverEnabled || gVfDmaQuiesced)
		return true;
	if (!gVfHardwareGuc || !vfInvalidateTLBSync(
		gVfHardwareGuc, NYVfGuCRequest::TlbTarget::Guc)) {
		vfMarkProtocolFault("VF GGTT update did not complete TLB invalidation");
		return false;
	}
	return true;
}

// V358: page-table commits map every resource segment separately; a GuC TLB
// round trip per segment (470 per Activity Monitor refresh, 16k for a
// wallpaper video) held the accelerator for up to 230 ms. Inside a commit or
// update transaction the maps only take effect once it returns, so retire
// them with one invalidation at its end.
static uint32_t gVfGgttDeferDepth = 0;
static bool gVfGgttDeferred = false;

static void vfRequireCompletedGgttUpdate()
{
	// Native commit failure does not publish the installed-PTE flag. Its
	// cleanup can therefore skip release_pte and drop the backing even though
	// our direct PTE stores have already happened. Never return into that
	// cleanup after a failed post-write invalidation. A Guest panic is NOT
	// proof that Host DMA has stopped; runtime containment remains mandatory.
	PANIC_COND(!vfCompleteGgttUpdate(), "nyellow",
		"VF GGTT stores lack confirmed invalidation; refusing native backing cleanup");
}

// Map paths: defer inside this thread's commit/update transaction.
static void vfRequireCompletedGgttMap()
{
	if (gVfGgttDeferDepth && gVfPageTableUpdateLock && IORecursiveLockHaveLock(gVfPageTableUpdateLock)) {
		gVfGgttDeferred = true;
		return;
	}
	vfRequireCompletedGgttUpdate();
}

// Enter/leave with gVfPageTableUpdateLock held.
static void vfDeferGgttMaps() { gVfGgttDeferDepth++; }
static void vfFlushGgttMaps()
{
	if (--gVfGgttDeferDepth || !gVfGgttDeferred)
		return;
	gVfGgttDeferred = false;
	vfRequireCompletedGgttUpdate();
}

// Native GGTT range loops store one PTE per page while gpu < start + length,
// so a sub-page length (e.g. a 0x240-byte dummy map) still covers its page.
static NYIGAddressRange vfPageRange(const NYIGAddressRange &range)
{
	return {range.start & ~0xFFFULL, (range.length + 0xFFFULL) & ~0xFFFULL};
}

bool TglAccel::IGHardwareGlobalPageTableMapRange(void *that,
                                              const NYIGAddressRange &nativeRange,
                                              uint64_t physical,
                                              uint64_t flags)
{
	const NYIGAddressRange range = vfPageRange(nativeRange);
	// Validate the complete operation before touching the direct PTE aperture.
	// Do not pass Apple's physical-driver cache attributes through: on Gen12
	// bits 4:2 are PF-owned VFID and bit 1 is local memory, neither of which a
	// media-12 integrated direct VF may encode.
	auto *pteBase = vfDirectPteBase(that);
	if (gVfIdentity != VfIdentity::Virtual || !gVfGGTTReady ||
	    gVfProtocolFault ||
	    !that || that != gVfGlobalPageTable ||
	    !NYGgtt::contains(gVfGGTTBase, gVfGGTTSize, range.start, range.length) ||
	    !NYGgtt::nativePhysicalRange(physical, range.length) || !pteBase ||
	    !NYVfGgttPte::validAppleAttributes(flags) ||
	    !vfCanCompleteGgttUpdate()) {
		vfMarkProtocolFault("invalid VF GGTT map range or transport state");
		return false;
	}
	const uint64_t end = range.start + range.length;
	const bool hardware = !vfGgttSkipThisThread();
	uint32_t stores = 0;
	for (uint64_t gpu = range.start; gpu < end; gpu += 0x1000ULL) {
		stores += vfGgttMapPage(pteBase, gpu, NYVfGgttPte::encodeSystemMemory(physical), hardware);
		physical += 0x1000ULL;
	}
	if (stores)
		vfRequireCompletedGgttMap();
	return true;
}

bool TglAccel::IGHardwareGlobalPageTableMapRangeRotated(void *that,
                                                     void *rangeIterator,
                                                     void *physicalIterator,
                                                     uint64_t flags)
{
	// Reconstructed from Tahoe's commitRange (0x14090) and global
	// mapRangeRotated (0x103a0). Native performs its first PTE store before
	// validating divisor/cursor bounds and can store at the exclusive end. Keep
	// the private ABI local and replace only the VF implementation.
	struct RotatedRangeIterator {
		const NYIGAddressRange *range;
		uint32_t sourcePage;
		uint32_t widthPages;
		uint32_t heightPages;
		uint32_t reserved;
		uint64_t cursor;
	};
	struct PhysicalSegmentIterator {
		IOMemoryDescriptor *memory;
		uint64_t length;
		uint32_t options;
		uint32_t reserved;
	};
	static_assert(sizeof(RotatedRangeIterator) == 0x20,
	              "Tahoe rotated-range iterator ABI drift");
	static_assert(offsetof(RotatedRangeIterator, cursor) == 0x18,
	              "Tahoe rotated-range cursor ABI drift");
	static_assert(offsetof(PhysicalSegmentIterator, options) == 0x10,
	              "Tahoe physical iterator ABI drift");

	if (gVfIdentity != VfIdentity::Virtual || !gVfGGTTReady ||
	    gVfProtocolFault || !that ||
	    that != gVfGlobalPageTable || !rangeIterator || !physicalIterator ||
	    !NYVfGgttPte::validAppleAttributes(flags) ||
	    !vfCanCompleteGgttUpdate()) {
		vfMarkProtocolFault("invalid VF rotated GGTT mapping state");
		return false;
	}
	auto *rotated = static_cast<RotatedRangeIterator *>(rangeIterator);
	auto *segments = static_cast<PhysicalSegmentIterator *>(physicalIterator);
	if (!rotated->range || !segments->memory) {
		vfMarkProtocolFault("missing VF rotated GGTT iterator backing");
		return false;
	}

	const uint64_t descriptorLength = segments->memory->getLength();
	if (!descriptorLength || descriptorLength > UINT64_MAX - 0xFFFULL) {
		vfMarkProtocolFault("invalid VF rotated physical descriptor length");
		return false;
	}
	const uint64_t alignedDescriptorLength =
		(descriptorLength + 0xFFFULL) & ~0xFFFULL;
	const NYGgttRotation::Spec spec {
		gVfGGTTBase, gVfGGTTSize,
		rotated->range->start, rotated->range->length,
		segments->length, rotated->cursor, rotated->sourcePage,
		rotated->widthPages, rotated->heightPages,
	};
	if (segments->length != alignedDescriptorLength ||
	    !NYGgttRotation::valid(spec)) {
		vfMarkProtocolFault("malformed VF rotated GGTT iterator geometry");
		return false;
	}

	auto *pteBase = vfDirectPteBase(that);
	const uint64_t dummyPage = getMember<uint64_t>(that, NY_OFF(IGHardwareGlobalPageTable, 0x38));
	if (!pteBase || !NYGgtt::nativePhysicalRange(dummyPage, 0x1000)) {
		vfMarkProtocolFault("VF rotated GGTT PTE aperture mismatch");
		return false;
	}

	// Preflight the entire descriptor before the first PTE write. The retained,
	// prepared descriptor is walked again for mapping; every segment is still
	// revalidated, and a rare second-pass failure rolls all written destinations
	// back to the pinned dummy page before returning failure.
	segments->memory->retain();
	bool validSegments = true;
	uint64_t offset = 0;
	while (offset < segments->length) {
		IOByteCount rawLength = 0;
		const uint64_t physical = segments->memory->getPhysicalSegment(
			offset, &rawLength, segments->options);
		if (!rawLength || rawLength > UINT64_MAX - 0xFFFULL) {
			validSegments = false;
			break;
		}
		const uint64_t length = (rawLength + 0xFFFULL) & ~0xFFFULL;
		if (length > segments->length - offset ||
		    !NYGgtt::nativePhysicalRange(physical, length)) {
			validSegments = false;
			break;
		}
		offset += length;
	}
	if (!validSegments || offset != segments->length) {
		segments->memory->release();
		vfMarkProtocolFault("invalid VF rotated physical segment sequence");
		return false;
	}

	const bool hardware = !vfGgttSkipThisThread();
	uint32_t stores = 0;
	uint64_t mappedPages = 0;
	offset = 0;
	while (offset < segments->length && validSegments) {
		IOByteCount rawLength = 0;
		uint64_t physical = segments->memory->getPhysicalSegment(
			offset, &rawLength, segments->options);
		if (!rawLength || rawLength > UINT64_MAX - 0xFFFULL) {
			validSegments = false;
			break;
		}
		const uint64_t length = (rawLength + 0xFFFULL) & ~0xFFFULL;
		if (length > segments->length - offset ||
		    !NYGgtt::nativePhysicalRange(physical, length)) {
			validSegments = false;
			break;
		}
		for (uint64_t consumed = 0; consumed < length; consumed += 0x1000ULL) {
			uint64_t destination = 0;
			if (!NYGgttRotation::destination(spec, mappedPages, destination)) {
				validSegments = false;
				break;
			}
			const uint64_t intended = NYVfGgttPte::encodeSystemMemory(physical);
			stores += vfGgttMapPage(pteBase, destination, intended, hardware);
			physical += 0x1000ULL;
			mappedPages++;
		}
		offset += length;
	}

	const uint64_t totalPages = spec.rangeLength >> 12;
	if (!validSegments || offset != segments->length || mappedPages != totalPages) {
		const uint64_t dummyPte = NYVfGgttPte::encodeSystemMemory(dummyPage);
		for (uint64_t source = 0; source < mappedPages; source++) {
			uint64_t destination = 0;
			if (NYGgttRotation::destination(spec, source, destination)) {
				vfGgttUnmapPage(pteBase, destination, dummyPte);
			}
		}
		vfRequireCompletedGgttUpdate();
		segments->memory->release();
		vfMarkProtocolFault("VF rotated physical segment changed during mapping");
		return false;
	}

	rotated->sourcePage = static_cast<uint32_t>(totalPages);
	rotated->cursor = spec.rangeStart + spec.rangeLength;
	if (stores)
		vfRequireCompletedGgttMap();
	segments->memory->release();

	return true;
}

void TglAccel::IGHardwareGlobalPageTableUnmapRange(void *that,
                                                const NYIGAddressRange &nativeRange)
{
	const NYIGAddressRange range = vfPageRange(nativeRange);
	// A void unmap cannot tell its caller not to free/reuse DMA backing.
	// Tahoe IOAccelMemoryMap::release_pte also ignores the Intel mapping
	// release bool, so returning false further up cannot preserve backing.
	// Refuse to continue teardown on invalid input or a faulted VF; silently
	// returning would turn a skipped PTE write into a use-after-free risk.
	PANIC_COND(gVfIdentity != VfIdentity::Virtual || !gVfGGTTReady ||
		(gVfCtbEverEnabled && gVfProtocolFault && !gVfDmaQuiesced) ||
		!that || that != gVfGlobalPageTable ||
		!NYGgtt::contains(gVfGGTTBase, gVfGGTTSize, range.start, range.length),
		"nyellow", "Cannot safely complete VF GGTT unmap; refusing DMA backing release");
	const auto invalidation = NYGgtt::unmapInvalidation(
		gVfCtbEverEnabled != 0, gVfCtbEnabled != 0,
		gVfCtbStopped != 0, gVfProtocolFault != 0,
		gVfDmaQuiesced != 0);
	auto *pteBase = vfDirectPteBase(that);
	const uint64_t dummyPage = getMember<uint64_t>(that, NY_OFF(IGHardwareGlobalPageTable, 0x38));
	PANIC_COND(invalidation == NYGgtt::TlbInvalidation::Unsafe,
		"nyellow", "VF GGTT unmap started without a usable TLB transport");
	PANIC_COND(!pteBase || !NYGgtt::nativePhysicalRange(dummyPage, 0x1000),
		"nyellow", "VF GGTT unmap has no valid direct PTE or dummy page");
	const uint64_t dummyPte = NYVfGgttPte::encodeSystemMemory(dummyPage);
	const uint64_t end = range.start + range.length;
	// Ranges whose map was skipped (V407) or never stored need no store and
	// therefore no invalidation either.
	uint32_t stores = 0;
	for (uint64_t gpu = range.start; gpu < end; gpu += 0x1000ULL)
		stores += vfGgttUnmapPage(pteBase, gpu, dummyPte);
	if (!stores)
		return;

	// Apple releaseRange calls this virtual method, sets only a deferred flush
	// bit and can then return to a caller that releases the DMA mapping. A
	// completed heavy GuC invalidation is therefore part of the unmap
	// transaction, not an optional diagnostic. The sfence matches the stock
	// physical invalidator and drains direct BAR0 PTE stores first.
	__asm__ volatile("sfence" ::: "memory");
	if (invalidation == NYGgtt::TlbInvalidation::NotRequired)
		return;
	PANIC_COND(!vfInvalidateTLBSync(
		gVfHardwareGuc, NYVfGuCRequest::TlbTarget::Guc),
		"nyellow", "VF GGTT unmap could not quiesce translations before DMA release");
}

bool TglAccel::IGHardwareGlobalPageTableMapRangeDummy(void *that,
                                                   const NYIGAddressRange &nativeRange,
                                                   uint64_t flags)
{
	const NYIGAddressRange range = vfPageRange(nativeRange);
	if (gVfIdentity != VfIdentity::Virtual || !gVfGGTTReady ||
	    gVfProtocolFault ||
	    !that || that != gVfGlobalPageTable ||
	    !NYGgtt::contains(gVfGGTTBase, gVfGGTTSize, range.start, range.length) ||
	    !NYVfGgttPte::validAppleAttributes(flags) ||
	    !vfCanCompleteGgttUpdate()) {
		SYSLOG("nyellow", "V370: dummy map rejected id=%u ready=%u fault=%u table=%u range=%llx+%llx ggtt=%llx+%llx flags=%llx",
		       gVfIdentity == VfIdentity::Virtual, gVfGGTTReady ? 1U : 0U, gVfProtocolFault ? 1U : 0U,
		       that && that == gVfGlobalPageTable, range.start, range.length,
		       static_cast<unsigned long long>(gVfGGTTBase), static_cast<unsigned long long>(gVfGGTTSize), flags);
		vfMarkProtocolFault("invalid VF dummy GGTT range or transport state");
		return false;
	}
	auto *pteBase = vfDirectPteBase(that);
	const uint64_t dummyPage = getMember<uint64_t>(that, NY_OFF(IGHardwareGlobalPageTable, 0x38));
	if (!pteBase || !NYGgtt::nativePhysicalRange(dummyPage, 0x1000)) {
		vfMarkProtocolFault("invalid VF dummy GGTT PTE aperture or DMA address");
		return false;
	}
	const uint64_t dummyPte = NYVfGgttPte::encodeSystemMemory(dummyPage);
	const uint64_t end = range.start + range.length;
	uint32_t stores = 0;
	for (uint64_t gpu = range.start; gpu < end; gpu += 0x1000ULL)
		stores += vfGgttUnmapPage(pteBase, gpu, dummyPte);
	if (stores)
		vfRequireCompletedGgttUpdate();
	return true;
}

bool TglAccel::IGHardwareGlobalPageTableRead(const void *that, uint64_t gpu,
                                              uint64_t &physical, uint64_t &flags)
{
	// Native: two 32-bit GSM loads per call, and all-task synchronization
	// walks whole ranges with it (~10M calls per boot, ~2M per display mode
	// change). Same result from the view: physical = pte & 0x7ffffff000,
	// flags = pte & 0xfff, present = pte & 1.
	uint64_t index = 0;
	if (!that || that != gVfGlobalPageTable || !vfGgttIndex(gpu, index))
		return FunctionCast(IGHardwareGlobalPageTableRead,
		                    callback->oIGHardwareGlobalPageTableRead)(that, gpu, physical, flags);
	const uint64_t pte = gVfGgttView[index] ?
		NYVfGgttPte::encodeSystemMemory(static_cast<uint64_t>(gVfGgttView[index]) << 12) : kVfPteUntouched;
	physical = pte & 0x7FFFFFF000ULL;
	flags = pte & 0xFFFULL;
	return (pte & 1U) != 0;
}

struct VfPpgttRangeRecord {
	uint64_t time;
	const void *table;
	uint64_t start;
	uint64_t length;
	uint32_t kind;
};
static VfPpgttRangeRecord gVfPpgttRanges[512];
static volatile SInt32 gVfPpgttRangeNext;

void vfRecordPpgttRange(uint32_t kind, const void *table, uint64_t start, uint64_t length)
{
	const uint32_t i = static_cast<uint32_t>(OSIncrementAtomic(&gVfPpgttRangeNext)) % arrsize(gVfPpgttRanges);
	gVfPpgttRanges[i] = {mach_absolute_time(), table, start, length, kind};
}

void vfDumpPpgttRanges(const char *reason, uint64_t windowMs)
{
	static volatile SInt32 dumps;
	if (OSIncrementAtomic(&dumps) >= 4)
		return;
	const uint64_t now = mach_absolute_time();
	const uint32_t next = static_cast<uint32_t>(gVfPpgttRangeNext);
	SYSLOG("nyellow", "V382: %s; last PPGTT unmap ranges (kind 1=unmap32 2=unmap64 3=shrink64 4=descriptor remap 5=sync kept private 6=sync replaced private):", reason);
	for (uint32_t n = 0; n < arrsize(gVfPpgttRanges); n++) {
		const auto &r = gVfPpgttRanges[(next + n) % arrsize(gVfPpgttRanges)];
		if (!r.time)
			continue;
		uint64_t ns;
		absolutetime_to_nanoseconds(now - r.time, &ns);
		if (windowMs && ns / 1000000 > windowMs)
			continue;
		SYSLOG("nyellow", "V382: -%llu ms kind=%u table=%p %llx+%llx", ns / 1000000, r.kind, r.table, r.start, r.length);
	}
}

static void vfRequireCompletedPpgttUpdate()
{
	// Before CTB enable no GPU work could have consumed a translation. After
	// device-wide shutdown all contexts and both TLB targets are already
	// retired. Every live interval in between requires the engine target, not
	// the GuC-internal target used for direct GGTT updates.
	OSSynchronizeIO();
	if (!gVfCtbEverEnabled || gVfDmaQuiesced)
		return;
	PANIC_COND(!gVfHardwareGuc || !vfInvalidateTLBSync(
		gVfHardwareGuc, NYVfGuCRequest::TlbTarget::Engines),
		"nyellow", "VF PPGTT update did not retire engine translations");
}

// V381: table pages released by a shrink, returned to PagePool only after the
// engines can no longer walk them (see vfPpgtt64ShrinkRange).
static uint32_t gVfShrinkDepth;
static struct { void *pool; const void *descriptor; } gVfShrinkPages[64];
static uint32_t gVfShrinkPageCount;
static void (*gVfShrinkPageRelease)(void *, const void *); // native IGPagePool::releasePage

static void vfReleaseShrinkPages()
{
	vfRequireCompletedPpgttUpdate();
	for (uint32_t i = 0; i < gVfShrinkPageCount; i++)
		gVfShrinkPageRelease(gVfShrinkPages[i].pool, gVfShrinkPages[i].descriptor);
	gVfShrinkPageCount = 0;
}

void TglAccel::vfPpgtt32UnmapRange(void *that,
	                             const NYIGAddressRange &range)
{
	PANIC_COND(!that || !callback->oVfPpgtt32UnmapRange,
		"nyellow", "Missing native VF 32-bit PPGTT unmap boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF 32-bit PPGTT unmap cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	vfRecordPpgttRange(1, that, range.start, range.length);
	FunctionCast(vfPpgtt32UnmapRange,
	             callback->oVfPpgtt32UnmapRange)(that, range);
	// This native body only installs dummy leaf PTEs. Confirm their engine-wide
	// visibility before releaseRange can return and free the mapped backing.
	vfRequireCompletedPpgttUpdate();
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfPpgtt64UnmapRange(void *that,
	                             const NYIGAddressRange &range)
{
	PANIC_COND(!that || !callback->oVfPpgtt64UnmapRange,
		"nyellow", "Missing native VF 64-bit PPGTT unmap boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF 64-bit PPGTT unmap cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// The original tail enters the separately routed shrink boundary. Keeping
	// this outer recursive hold prevents another mapper/task/pool operation from
	// observing the dummy-PTE prefix before pruning and retirement complete.
	vfRecordPpgttRange(2, that, range.start, range.length);
	FunctionCast(vfPpgtt64UnmapRange,
	             callback->oVfPpgtt64UnmapRange)(that, range);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfPpgtt64ShrinkRange(void *that,
	                              const NYIGAddressRange &range)
{
	PANIC_COND(!that || !callback->oVfPpgtt64ShrinkRange,
		"nyellow", "Missing native VF 64-bit PPGTT shrink boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF 64-bit PPGTT shrink cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// V381: native shrinkLevel stores the dummy parent entry and releases the
	// emptied table page in one step. PagePool zeroes a returned page and hands
	// it to the next table, while the engines' page-walk caches may still hold
	// the old parent entry: walks then read zeros (a command streamer fault,
	// unresettable CAT error on RCS) or another table's entries (DMA into an
	// arbitrary page). Hold the released pages until one engine invalidation
	// after all parent stores; it also retires unmapRange's dummy leaf PTEs
	// before the caller frees the unmapped backing.
	vfRecordPpgttRange(3, that, range.start, range.length);
	gVfShrinkDepth++;
	FunctionCast(vfPpgtt64ShrinkRange,
	             callback->oVfPpgtt64ShrinkRange)(that, range);
	if (!--gVfShrinkDepth)
		vfReleaseShrinkPages();
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

// V414: Apple's PPGTT represents every missing table by one dummy table page
// (IGMemoryManager+0xf8) whose 512 entries point to itself with
// present|read-only, and uses it as PDP, PD and PT alike: a stray GPU access
// to an unmapped region ends in that page, read-only. ICL drops such a write
// (fault-and-continue, and Gen11/12 PPGTT read-only is broken per i915, which
// never uses it there); a TGL VF under GuC turns it into a memory CAT, then a
// failed rcs0 reset that takes the host GPU down. Do what i915 does instead:
// one writable scratch chain per level, PDP -> PD -> PT -> data page, so a
// stray access at any depth reaches the data page and nothing else.
// Apple fills new PML4/PDP/PD tables with the dummy table (expandLevel's fill
// argument, the PT level gets the data dummy and is left alone) and stores it
// back into the parent when a child table empties (shrinkLevel). Apple keeps
// table ownership in its descriptor arrays and never reads these entries back.
// gVfScratch[0] = data page, [1] = PT, [2] = PD, [3] = PDP.
static uint64_t gVfScratch[4];
static IOBufferMemoryDescriptor *gVfScratchMem[4];
static uint64_t gVfDummyTable;
static IOLock *gVfScratchLock;
static constexpr uint64_t kVfPteAddressMask = 0x7FFFFFF000ULL;

static bool vfScratchReady()
{
	if (gVfScratch[3])
		return true;
	if (!gVfScratchLock) {
		IOLock *lock = IOLockAlloc();
		if (!lock || !OSCompareAndSwapPtr(nullptr, lock, &gVfScratchLock))
			if (lock)
				IOLockFree(lock);
		if (!gVfScratchLock)
			return false;
	}
	IOLockLock(gVfScratchLock);
	for (uint32_t level = 0; !gVfScratch[3] && level < 4; level++) {
		if (gVfScratch[level])
			continue;
		auto *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
			kIODirectionInOut | kIOMemoryPhysicallyContiguous, PAGE_SIZE, kVfPteAddressMask);
		if (!mem || mem->prepare() != kIOReturnSuccess) {
			OSSafeReleaseNULL(mem);
			break;
		}
		auto *page = static_cast<uint64_t *>(mem->getBytesNoCopy());
		const uint64_t phys = mem->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone) & kVfPteAddressMask;
		if (!page || !phys) {
			mem->complete();
			OSSafeReleaseNULL(mem);
			break;
		}
		for (uint32_t i = 0; i < 512; i++)
			page[i] = level ? (gVfScratch[level - 1] | 3) : 0;
		for (uint32_t i = 0; i < 512; i += 8)
			__asm__ volatile("clflush (%0)" :: "r"(&page[i]) : "memory");
		__asm__ volatile("mfence" ::: "memory");
		gVfScratchMem[level] = mem;
		gVfScratch[level] = phys;
	}
	IOLockUnlock(gVfScratchLock);
	static bool logged = false;
	if (!logged) {
		logged = true;
		SYSLOG("nyellow", "V414: scratch chain %s: data %llx pt %llx pd %llx pdp %llx", gVfScratch[3] ? "ready" : "FAILED",
		       gVfScratch[0], gVfScratch[1], gVfScratch[2], gVfScratch[3]);
	}
	return gVfScratch[3] != 0;
}

static uint64_t vfScratchFill(uint64_t fill, uint32_t level)
{
	if (!gVfDummyTable)
		gVfDummyTable = fill & kVfPteAddressMask;
	if ((fill & kVfPteAddressMask) != gVfDummyTable || !vfScratchReady())
		return fill;
	return gVfScratch[level];
}

static void vfScratchParent(void *parent, uint64_t index, uint32_t level)
{
	auto *descriptor = parent ? *static_cast<uint8_t **>(parent) : nullptr;
	auto *table = descriptor ? *reinterpret_cast<volatile uint64_t **>(descriptor + 0x20) : nullptr;
	if (!table || index >= 512 || !gVfDummyTable || !vfScratchReady() ||
	    (table[index] & kVfPteAddressMask) != gVfDummyTable)
		return;
	table[index] = gVfScratch[level] | 3;
	__asm__ volatile("clflush (%0); mfence" :: "r"(&table[index]) : "memory");
}

using VfExpandLevel = bool (*)(void *, void *, uint64_t, void *, uint64_t);
using VfShrinkLevel = bool (*)(void *, void *, void *, uint64_t);

bool TglAccel::vfPpgttExpandPml4(void *that, void *entry, uint64_t fill, void *parent, uint64_t index)
{
	return reinterpret_cast<VfExpandLevel>(callback->oVfPpgttExpandPml4)(that, entry, vfScratchFill(fill, 3), parent, index);
}

bool TglAccel::vfPpgttExpandPdp(void *that, void *entry, uint64_t fill, void *parent, uint64_t index)
{
	return reinterpret_cast<VfExpandLevel>(callback->oVfPpgttExpandPdp)(that, entry, vfScratchFill(fill, 2), parent, index);
}

bool TglAccel::vfPpgttExpandPd(void *that, void *entry, uint64_t fill, void *parent, uint64_t index)
{
	return reinterpret_cast<VfExpandLevel>(callback->oVfPpgttExpandPd)(that, entry, vfScratchFill(fill, 1), parent, index);
}

bool TglAccel::vfPpgttShrinkPt(void *that, void *entry, void *parent, uint64_t index)
{
	const bool done = reinterpret_cast<VfShrinkLevel>(callback->oVfPpgttShrinkPt)(that, entry, parent, index);
	vfScratchParent(parent, index, 1);
	return done;
}

bool TglAccel::vfPpgttShrinkPd(void *that, void *entry, void *parent, uint64_t index)
{
	const bool done = reinterpret_cast<VfShrinkLevel>(callback->oVfPpgttShrinkPd)(that, entry, parent, index);
	vfScratchParent(parent, index, 2);
	return done;
}

bool TglAccel::vfPpgttShrinkPdp(void *that, void *entry, void *parent, uint64_t index)
{
	const bool done = reinterpret_cast<VfShrinkLevel>(callback->oVfPpgttShrinkPdp)(that, entry, parent, index);
	vfScratchParent(parent, index, 3);
	return done;
}

// A map that needs a new page-table page replaces the parent's dummy entry.
// The engines may still hold that dummy parent in their page-walk caches and
// translate the new range through it: Geekbench OpenCL walkers faulted (GuC
// CAT, host rcs0 reset failure) at the same offset of a freshly mapped 5 MB
// output buffer, right past a 2 MB table boundary, while the CPU-side tables
// already mapped it. Retire engine translations before such a map returns.
static uint32_t gVfNewTablePages;
static void vfRetireNewTablePages(uint32_t before)
{
	if (gVfNewTablePages != before)
		vfRequireCompletedPpgttUpdate();
}

bool TglAccel::vfCommitPageTablesForTask(void *that, void *task, void *mapping)
{
	VfSlowSubmitLog slow("page-table commit");
	PANIC_COND(!that || !task || !mapping ||
	           !callback->oVfCommitPageTablesForTask ||
	           !callback->oVfReleasePageTablesForTask,
		"nyellow", "Missing VF page-table commit/rollback boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF page-table commit cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	vfDeferGgttMaps();
	const bool committed = FunctionCast(
		vfCommitPageTablesForTask,
		callback->oVfCommitPageTablesForTask)(that, task, mapping);
	vfFlushGgttMaps();
	// Existing leaf PTEs can replace cached dummy/scratch translations without
	// allocating any table pages (most commits): an engine then keeps writing
	// the dummy page. Retire engine translations on every commit, including a
	// partial failure, before publishing success or rolling back.
	vfRequireCompletedPpgttUpdate();
	if (committed) {
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return true;
	}

	// The native manager ANDs every table result without rolling back an
	// earlier successful table or segment. Its false result prevents the
	// inherited mapping from publishing installed-PTE ownership, so returning
	// directly would let later backing cleanup skip release_pte. Use the paired
	// native release fan-out before leaving this still-owned call frame. The
	// routed GGTT and PPGTT unmap boundaries synchronously retire the applicable
	// translation target before any native descriptor/backing release.
	const bool rolledBack = FunctionCast(
		vfCommitPageTablesForTask,
		callback->oVfReleasePageTablesForTask)(that, task, mapping);
	PANIC_COND(!rolledBack, "nyellow",
		"VF partial page-table commit could not be rolled back safely");
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	return false;
}

bool TglAccel::vfReleasePageTablesForTask(void *that, void *task, void *mapping)
{
	PANIC_COND(!that || !task || !mapping ||
	           !callback->oVfReleasePageTablesForTask,
		"nyellow", "Missing native VF page-table release boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF page-table release cannot enter the page-table transaction");
	const uint64_t start = mach_absolute_time();
	const uint32_t invalidations = gVfTlbInvalidations;
	IORecursiveLockLock(gVfPageTableUpdateLock);
	const bool released = FunctionCast(
		vfReleasePageTablesForTask,
		callback->oVfReleasePageTablesForTask)(that, task, mapping);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	static uint32_t logs = 0;
	if (ns >= 1000000 && logs++ < 200)
		SYSLOG("nyellow", "V356: page-table release took %llu us, %u TLB invalidations", ns / 1000,
		       gVfTlbInvalidations - invalidations);
	return released;
}

bool TglAccel::vfUpdatePageTablesForTask(void *that, void *task, void *mapping)
{
	VfSlowSubmitLog slow("page-table update");
	PANIC_COND(!that || !task || !mapping ||
	           !callback->oVfUpdatePageTablesForTask,
		"nyellow", "Missing native VF page-table update boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF page-table update cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	vfDeferGgttMaps();
	const bool updated = FunctionCast(
		vfUpdatePageTablesForTask,
		callback->oVfUpdatePageTablesForTask)(that, task, mapping);
	vfFlushGgttMaps();
	// A leaf replacement needs engine invalidation even with no new tables.
	vfRequireCompletedPpgttUpdate();
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	return updated;
}

void *TglAccel::vfNewPageTableForTask(void *that, void *task)
{
	PANIC_COND(!that || !task || !callback ||
	           !callback->oVfNewPageTableForTask ||
	           !callback->vfGetHardwareContextAddressMode ||
	           !callback->vfPpgtt32WithOptions ||
	           !callback->vfPpgtt64WithOptions ||
	           !callback->vfFlushHardwareAfterGttUpdate,
		"nyellow", "Missing VF initial page-table synchronization boundary");
	if (gVfIdentity != VfIdentity::Virtual)
		return FunctionCast(vfNewPageTableForTask,
		                    callback->oVfNewPageTableForTask)(that, task);
	SYSLOG("nyellow", "V312: entering initial VF page-table factory task=%p manager=%p",
	       task, that);

	if (!vfEnsurePageTableUpdateLock()) {
		SYSLOG("nyellow", "V282: cannot serialize initial VF page-table synchronization");
		return nullptr;
	}
	IORecursiveLockLock(gVfPageTableUpdateLock);

	auto *accelerator = getMember<void *>(that, NY_OFF(IGMemoryManager, 0x10));
	using GetAddressMode = uint32_t (*)(const void *);
	const uint32_t addressMode = reinterpret_cast<GetAddressMode>(
		callback->vfGetHardwareContextAddressMode)(task);
	using WithOptions = void *(*)(void *, void *);
	void *pageTable = nullptr;
	if (accelerator && addressMode == 1)
		pageTable = reinterpret_cast<WithOptions>(
			callback->vfPpgtt32WithOptions)(accelerator, task);
	else if (accelerator && addressMode == 3)
		pageTable = reinterpret_cast<WithOptions>(
			callback->vfPpgtt64WithOptions)(accelerator, task);
	SYSLOG("nyellow", "V312: initial VF page-table factory returned table=%p mode=%u",
	       pageTable, addressMode);
	if (!pageTable) {
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return nullptr;
	}

	void *source = nullptr;
	const bool kernelTask = IGAccelTaskIsKernelGPUTask(task);
	if (kernelTask) {
		source = getMember<void *>(that, NY_OFF(IGMemoryManager, 0x98));
	} else if (accelerator) {
		auto *bootstrapTask = getMember<void *>(accelerator, NY_OFF(IntelAccelerator, 0x150));
		if (bootstrapTask)
			source = getMember<void *>(bootstrapTask, NY_OFF(IGAccelTask, 0x260));
	}

	auto *destinationVtable =
		*reinterpret_cast<mach_vm_address_t **>(pageTable);
	auto *sourceVtable = source ?
		*reinterpret_cast<mach_vm_address_t **>(source) : nullptr;
	const NYIGAddressRange managerRange =
		getMember<NYIGAddressRange>(that, NY_OFF(IGMemoryManager, 0xA0));
	const bool sourceIsGlobal = source && source == gVfGlobalPageTable;
	const bool sourceOwnerValid = kernelTask ? sourceIsGlobal :
		(source && !sourceIsGlobal);
	const bool assignedRangeExact = managerRange.start == gVfGGTTBase &&
		managerRange.length == gVfGGTTSize && gVfGGTTSize != 0;
	const bool rangeValid =
		(managerRange.start & (PAGE_SIZE - 1U)) == 0 &&
		(managerRange.length & (PAGE_SIZE - 1U)) == 0 &&
		managerRange.length <= UINT64_MAX - managerRange.start;
	bool synchronized = destinationVtable && sourceVtable &&
		sourceOwnerValid && rangeValid;

	const bool destinationUsesDescriptors =
		(getMember<uint32_t>(pageTable, NY_OFF(IGHardwarePerProcessPageTable, 0x28)) & 1U) != 0;
	const bool sourceUsesDescriptors = source &&
		(getMember<uint32_t>(source, NY_OFF(IGHardwarePerProcessPageTable, 0x28)) & 1U) != 0;
	const bool destinationRootEmpty =
		addressMode == 3 &&
		getMember<uint64_t>(pageTable, NY_OFF(IGHardwarePerProcessPageTable, 0x40)) == 0 &&
		getMember<uint64_t>(pageTable, NY_OFF(IGHardwarePerProcessPageTable, 0x48)) == 0 &&
		getMember<uint64_t>(pageTable, NY_OFF(IGHardwarePerProcessPageTable, 0x50)) == 0 &&
		getMember<uint64_t>(pageTable, NY_OFF(IGHardwarePerProcessPageTable, 0x58)) == 0;
	const bool emptyKernelBootstrap = synchronized &&
		NYGgtt::emptyKernelPpgttBootstrap(
			kernelTask, sourceIsGlobal, assignedRangeExact, addressMode,
			destinationRootEmpty,
			gVfGgttMutationSeen != 0);
	if (kernelTask) {
		// Native Tahoe copies every page in managerRange from the global GGTT.
		// On this VF that is almost one million uncached MMIO reads over PF owner
		// tombstones.  The exact factory has returned a rootless 64-bit table and
		// no direct GGTT operation has occurred, so the correct initial PPGTT is
		// empty.  Later real mappings use routed commit/all-task transactions.
		synchronized = emptyKernelBootstrap;
		if (synchronized)
			SYSLOG("nyellow", "V315: admitted empty initial kernel PPGTT before any direct GGTT mutation");
	} else if (synchronized && destinationUsesDescriptors &&
	    sourceUsesDescriptors) {
		// Match the native 64-bit-to-64-bit clone window exactly. A missing
		// source descriptor is a sparse success; a present descriptor must be
		// accepted by the destination or the unpublished table is discarded.
		const NYIGAddressRange descriptorRange {0, 0x40000000ULL};
		void *descriptor = nullptr;
		using ReadDescriptor = bool (*)(const void *,
		                                const NYIGAddressRange &, void **);
		using MapDescriptor = bool (*)(void *, const NYIGAddressRange &, void *);
		auto readDescriptor = reinterpret_cast<ReadDescriptor>(
			sourceVtable[0x168 / sizeof(mach_vm_address_t)]);
		auto mapDescriptor = reinterpret_cast<MapDescriptor>(
			destinationVtable[0x158 / sizeof(mach_vm_address_t)]);
		synchronized = readDescriptor && mapDescriptor;
		const bool descriptorRead = synchronized &&
			readDescriptor(source, descriptorRange, &descriptor);
		if (descriptorRead && descriptor)
			synchronized =
				mapDescriptor(pageTable, descriptorRange, descriptor);
		if (synchronized && !descriptor)
			SYSLOG("nyellow", "V326: admitted sparse initial private PPGTT descriptor read=%d",
			       descriptorRead);
	} else if (synchronized) {
		using ReadEntry = bool (*)(const void *, uint64_t, uint64_t &, uint64_t &);
		using MapEntry = bool (*)(void *, const NYIGAddressRange &,
		                         uint64_t, uint64_t);
		auto readEntry = reinterpret_cast<ReadEntry>(
			sourceVtable[0x140 / sizeof(mach_vm_address_t)]);
		auto mapEntry = reinterpret_cast<MapEntry>(
			destinationVtable[0x118 / sizeof(mach_vm_address_t)]);
		synchronized = readEntry && mapEntry;
		uint64_t mappedEntries = 0;
		const uint64_t end = managerRange.start + managerRange.length;
		for (uint64_t address = managerRange.start;
		     synchronized && address != end; address += PAGE_SIZE) {
			uint64_t physical = 0;
			uint64_t flags = 0;
			const bool present = readEntry(source, address, physical, flags);
			// A non-kernel task is admitted only with its private bootstrap table.
			// Address zero is corruption here; PF GGTT owner tombstones are handled
			// solely by the later common synchronizer.
			const auto entry = NYGgtt::classifySynchronizationEntry(
				present, false, physical, flags);
			if (!entry.valid) {
				synchronized = false;
				break;
			}
			if (!entry.map)
				continue;
			const NYIGAddressRange pageRange {address, PAGE_SIZE};
			synchronized = mapEntry(pageTable, pageRange, physical, entry.flags);
			if (synchronized)
				mappedEntries++;
		}
		// Native synchronizeEachEntry always records the deferred flush,
		// including empty and failed ranges. Preserve that ordering before an
		// unpublished partial hierarchy can be released.
		using FlushGtt = void (*)(void *);
		reinterpret_cast<FlushGtt>(
			callback->vfFlushHardwareAfterGttUpdate)(accelerator);
		SYSLOG("nyellow", "V315: initial private page-table entry copy mapped=%llu synchronized=%d",
		       static_cast<unsigned long long>(mappedEntries), synchronized);
	}

	if (!synchronized) {
		using Release = void (*)(void *);
		auto release = destinationVtable ?
			reinterpret_cast<Release>(
				destinationVtable[0x28 / sizeof(mach_vm_address_t)]) : nullptr;
		PANIC_COND(!release, "nyellow",
			"Cannot release failed unpublished VF page table");
		release(pageTable);
		pageTable = nullptr;
		SYSLOG("nyellow", "V282: rejected partial VF page-table synchronization");
	}

	SYSLOG("nyellow", "V312: initial VF page-table synchronization returned table=%p kernel=%d synchronized=%d",
	       pageTable, kernelTask, synchronized);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	return pageTable;
}

void TglAccel::vfSynchronizeAllTasks(void *that)
{
	PANIC_COND(!that || !callback->oVfSynchronizeAllTasks ||
	           getMember<void *>(that, NY_OFF(IGMemoryManager, 0x10)) != gVfAccelerator,
		"nyellow", "Missing or foreign VF all-task synchronization owner");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF all-task synchronization cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// The native iterator borrows raw tasks from accelerator +0xc48. Task
	// construction and final free now use this same recursive domain, so every
	// +0x260 table remains published for the complete native walk.
	FunctionCast(vfSynchronizeAllTasks,
	             callback->oVfSynchronizeAllTasks)(that);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfSynchronizeEachEntry(void *that, const void *source,
	                                const NYIGAddressRange &range,
	                                bool remap)
{
	PANIC_COND(!that || !source || !callback->vfFlushHardwareAfterGttUpdate,
		"nyellow", "Missing VF entry synchronization owner");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF entry synchronization cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);

	auto *destinationVtable = *reinterpret_cast<mach_vm_address_t **>(that);
	auto *sourceVtable = *reinterpret_cast<mach_vm_address_t *const *>(source);
	auto *accelerator = getMember<void *>(that, NY_OFF(IGHardwarePerProcessPageTable, 0x10));
	const bool rangeValid =
		(range.start & (PAGE_SIZE - 1U)) == 0 &&
		(range.length & (PAGE_SIZE - 1U)) == 0 &&
		range.length <= UINT64_MAX - range.start;
	bool synchronized = destinationVtable && sourceVtable && rangeValid &&
		accelerator == gVfAccelerator &&
		getMember<void *>(const_cast<void *>(source), NY_OFF(IGHardwarePerProcessPageTable, 0x10)) == accelerator;

	using ReadEntry = bool (*)(const void *, uint64_t, uint64_t &, uint64_t &);
	using WriteEntry = bool (*)(void *, const NYIGAddressRange &,
	                           uint64_t, uint64_t);
	auto readEntry = synchronized ? reinterpret_cast<ReadEntry>(
		sourceVtable[0x140 / sizeof(mach_vm_address_t)]) : nullptr;
	auto mapEntry = synchronized ? reinterpret_cast<WriteEntry>(
		destinationVtable[0x118 / sizeof(mach_vm_address_t)]) : nullptr;
	auto remapEntry = synchronized && remap ? reinterpret_cast<WriteEntry>(
		destinationVtable[0x128 / sizeof(mach_vm_address_t)]) : nullptr;
	synchronized = readEntry && mapEntry && (!remap || remapEntry);
	const bool sourceIsGlobal = source == gVfGlobalPageTable;
	// The global table's unmapped pages hold its dummy page. A task's private
	// allocation can sit at the same address (the 32-bit unified range is
	// shared with the VF's GGTT): copying the dummy over it dropped that
	// buffer's pages while the GPU used them (Geekbench OpenCL: 16 pages of a
	// live 5 MB walker output pointing at the dummy page, data lost; GuC CATs).
	// Global-sourced entries carry no cache attributes (pte & 0xFF8 == 0); a
	// present destination entry with them is the task's own mapping and stays.
	const uint64_t globalDummy = sourceIsGlobal ?
		getMember<uint64_t>(gVfGlobalPageTable, NY_OFF(IGHardwareGlobalPageTable, 0x38)) & 0x7FFFFFF000ULL : 0;
	auto readDestination = synchronized ? reinterpret_cast<ReadEntry>(
		destinationVtable[0x140 / sizeof(mach_vm_address_t)]) : nullptr;
	uint32_t keptPrivate = 0, replaced = 0;
	uint64_t firstKept = 0, firstReplaced = 0;
	// Missing destination hierarchy is built by mapEntry: same stale
	// page-walk hazard as commit/update (see vfRetireNewTablePages).
	const uint32_t tablePages = gVfNewTablePages;

	const uint64_t end = range.start + range.length;
	for (uint64_t address = range.start;
	     synchronized && address != end; address += PAGE_SIZE) {
		uint64_t physical = 0;
		uint64_t flags = 0;
		const bool present = readEntry(source, address, physical, flags);
		const auto entry = NYGgtt::classifySynchronizationEntry(
			present, sourceIsGlobal, physical, flags);
		if (!entry.valid) {
			synchronized = false;
			break;
		}
		if (!entry.map)
			continue;
		uint64_t oldPhysical = 0, oldFlags = 0;
		if (readDestination && readDestination(that, address, oldPhysical, oldFlags) && oldPhysical &&
		    oldPhysical != physical && (oldFlags & 0xFF8ULL)) {
			if (globalDummy && physical == globalDummy) {
				if (!keptPrivate++)
					firstKept = address;
				continue;
			}
			if (!replaced++)
				firstReplaced = address;
		}
		const NYIGAddressRange pageRange {address, PAGE_SIZE};
		// A one-page remap can fail only before its store when the destination
		// hierarchy is absent. Build that missing hierarchy with mapRange rather
		// than letting the native void helper publish a silent prefix.
		synchronized = remap && remapEntry ?
			remapEntry(that, pageRange, physical, entry.flags) :
			mapEntry(that, pageRange, physical, entry.flags);
		if (!synchronized && remap)
			synchronized = mapEntry(that, pageRange, physical, entry.flags);
	}

	if (keptPrivate)
		vfRecordPpgttRange(5, that, firstKept, static_cast<uint64_t>(keptPrivate) * PAGE_SIZE);
	if (replaced)
		vfRecordPpgttRange(6, that, firstReplaced, static_cast<uint64_t>(replaced) * PAGE_SIZE);
	using FlushGtt = void (*)(void *);
	reinterpret_cast<FlushGtt>(
		callback->vfFlushHardwareAfterGttUpdate)(accelerator);
	vfRetireNewTablePages(tablePages);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	if (!synchronized) {
		vfMarkProtocolFault("VF entry synchronization failed inside void ABI");
		PANIC_COND(true, "nyellow",
			"Refusing partially synchronized VF page tables");
	}
}

bool TglAccel::vfPpgtt64RemapDescriptor(void *that,
	                                  const NYIGAddressRange &range,
	                                  void *descriptor)
{
	// synchronizeWith passes the source's 1 GiB descriptor unchecked; a source
	// with nothing mapped there (seen on a display mode change right after
	// boot, ICL) has none, and the native body would dereference it. Nothing
	// to share: leave the destination as it is.
	if (that && !descriptor) {
		SYSLOG("nyellow", "VF descriptor remap of %llx with no source descriptor skipped", static_cast<unsigned long long>(range.start));
		return false;
	}
	PANIC_COND(!that || !callback->oVfPpgtt64RemapDescriptor ||
	           !callback->vfPageDescriptorRetain ||
	           !callback->vfPageDescriptorRelease,
		"nyellow", "Missing VF shared-descriptor remap boundary");
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF shared-descriptor remap cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);

	auto *vtable = *reinterpret_cast<mach_vm_address_t **>(that);
	using ReadDescriptor = bool (*)(const void *,
	                               const NYIGAddressRange &, void **);
	auto readDescriptor = vtable ? reinterpret_cast<ReadDescriptor>(
		vtable[0x168 / sizeof(mach_vm_address_t)]) : nullptr;
	void *oldDescriptor = nullptr;
	const bool rangeValid = range.length == 0x40000000ULL &&
		(range.start & (range.length - 1U)) == 0 &&
		range.length <= UINT64_MAX - range.start;
	const bool oldPresent = rangeValid && readDescriptor &&
		readDescriptor(that, range, &oldDescriptor) && oldDescriptor;
	PANIC_COND(!oldPresent, "nyellow",
		"VF descriptor remap has no stable old shared descriptor");

	vfRecordPpgttRange(4, that, range.start, range.length);
	using DescriptorRef = void (*)(void *);
	reinterpret_cast<DescriptorRef>(
		callback->vfPageDescriptorRetain)(oldDescriptor);
	const bool remapped = FunctionCast(
		vfPpgtt64RemapDescriptor,
		callback->oVfPpgtt64RemapDescriptor)(that, range, descriptor);
	if (!remapped) {
		// The admitted native body is pinned as an unconditional store/success.
		// Preserve the retained old backing if that contract is ever violated.
		vfMarkProtocolFault("VF shared-descriptor remap violated its pinned ABI");
		PANIC_COND(true, "nyellow",
			"Cannot recover an unknown shared-descriptor remap state");
	}

	// The extra reference keeps the old descriptor and its CPU page out of
	// PagePool while native code releases the destination reference first. The
	// new parent entry is already stored here; retire all prior engine walks
	// before the retained old page is allowed to reach zero/reuse.
	vfRequireCompletedPpgttUpdate();
	reinterpret_cast<DescriptorRef>(
		callback->vfPageDescriptorRelease)(oldDescriptor);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	return true;
}

void *TglAccel::vfPagePoolAllocatePage(void *that)
{
	PANIC_COND(!vfAdmitPagePoolTransactionOwner(that) ||
	           !callback->oVfPagePoolAllocatePage ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF PagePool allocation transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	auto *descriptor = FunctionCast(
		vfPagePoolAllocatePage, callback->oVfPagePoolAllocatePage)(that);
	if (descriptor)
		gVfNewTablePages++;
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
	return descriptor;
}

void TglAccel::vfPagePoolReleasePage(void *that, const void *descriptor)
{
	PANIC_COND(!vfAdmitPagePoolTransactionOwner(that) || !descriptor ||
	           !callback->oVfPagePoolReleasePage ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF PagePool return transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// Inside a shrink (this thread holds the lock) the page waits for V381's
	// invalidation.
	if (gVfShrinkDepth) {
		gVfShrinkPageRelease = reinterpret_cast<decltype(gVfShrinkPageRelease)>(
			callback->oVfPagePoolReleasePage);
		if (gVfShrinkPageCount == arrsize(gVfShrinkPages))
			vfReleaseShrinkPages();
		gVfShrinkPages[gVfShrinkPageCount++] = {that, descriptor};
	} else {
		FunctionCast(vfPagePoolReleasePage,
		             callback->oVfPagePoolReleasePage)(that, descriptor);
	}
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfPagePoolPrune(void *that, uint32_t age)
{
	PANIC_COND(!vfAdmitPagePoolTransactionOwner(that) ||
	           !callback->oVfPagePoolPrune ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF PagePool prune transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	FunctionCast(vfPagePoolPrune,
	             callback->oVfPagePoolPrune)(that, age);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfPagePoolFree(void *that)
{
	PANIC_COND(!vfAdmitPagePoolTransactionOwner(that) ||
	           !callback->oVfPagePoolFree ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF PagePool final-free transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	FunctionCast(vfPagePoolFree,
	             callback->oVfPagePoolFree)(that);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfReleasePagePool(void *that)
{
	PANIC_COND(!that || !callback->oVfReleasePagePool ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF manager PagePool teardown transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	FunctionCast(vfReleasePagePool,
	             callback->oVfReleasePagePool)(that);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfMemoryManagerFree(void *that)
{
	PANIC_COND(!that || !callback->oVfMemoryManagerFree ||
	           !vfEnsurePageTableUpdateLock(), "nyellow",
		"Missing VF memory-manager final-free transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// The native destructor clears the kernel/global table, segment ranges and
	// device memory before delegating to OSObject::free(). Holding the outermost
	// boundary prevents a display-mode synchronization or task transaction from
	// observing those fields halfway through teardown.
	FunctionCast(vfMemoryManagerFree,
	             callback->oVfMemoryManagerFree)(that);
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}

void TglAccel::vfUpdateMappingCacheType(void *that, uint32_t requestedType)
{
	VfSlowSubmitLog slow("mapping cache type");
	PANIC_COND(!that || !callback || !callback->oVfUpdateMappingCacheType,
		"nyellow", "Missing VF cache-type transaction boundary");
	if (gVfIdentity != VfIdentity::Virtual) {
		FunctionCast(vfUpdateMappingCacheType,
		             callback->oVfUpdateMappingCacheType)(that, requestedType);
		return;
	}

	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF cache-type update cannot acquire a sleepable transaction lock");
	IORecursiveLockLock(gVfPageTableUpdateLock);

	constexpr uint32_t cacheFlagMask = 3U << 25;
	const uint32_t oldResourceFlags = getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108));
	const uint32_t newResourceFlags =
		(oldResourceFlags & ~cacheFlagMask) |
		((requestedType & 3U) << 25);
	auto *mapping = getMember<void *>(that, NY_OFF(IGAccelResource, 0x40));
	if (!mapping) {
		// Preserve native behavior for a resource whose mapping has not yet
		// been created: only its advertised low two cache bits change.
		getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108)) = newResourceFlags;
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return;
	}

	const uint32_t oldMappingType = getMember<uint32_t>(mapping, NY_OFF(IGAccelMemoryMap, 0x114));
	if (oldMappingType == requestedType) {
		getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108)) = newResourceFlags;
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return;
	}
	const bool installed = (getMember<uint32_t>(mapping, NY_OFF(IGAccelMemoryMap, 0x10)) & 4U) != 0;
	if (!installed) {
		getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108)) = newResourceFlags;
		getMember<uint32_t>(mapping, NY_OFF(IGAccelMemoryMap, 0x114)) = requestedType;
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return;
	}

	auto *vtable = *reinterpret_cast<mach_vm_address_t **>(mapping);
	using UpdateGPUPageTable = bool (*)(void *);
	auto updateGPUPageTable = vtable ?
		reinterpret_cast<UpdateGPUPageTable>(vtable[0x180 / sizeof(mach_vm_address_t)]) :
		nullptr;
	const bool admitted = updateGPUPageTable && gVfGGTTReady &&
		!gVfSubmissionStopped && !gVfProtocolFault &&
		gVfAccelerator && getMember<void *>(mapping, NY_OFF(IGAccelMemoryMap, 0x88)) == gVfAccelerator &&
		(!gVfCtbEverEnabled || vfNativeGpuWorkReady());
	if (!admitted) {
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		vfMarkProtocolFault("installed VF cache-type update lacks stable owners or transport");
		PANIC_COND(true, "nyellow",
			"Refusing installed VF cache-type update before page-table mutation");
		return;
	}

	// Match the native order: software state changes before the installed
	// mapping is fanned out across every task page table.
	getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108)) = newResourceFlags;
	getMember<uint32_t>(mapping, NY_OFF(IGAccelMemoryMap, 0x114)) = requestedType;
	if (updateGPUPageTable(mapping)) {
		IORecursiveLockUnlock(gVfPageTableUpdateLock);
		return;
	}

	// updatePageTableForTask and updateRange both preserve successful prefixes.
	// Under the native caller's existing ownership scope, replaying the same
	// range with the old type restores every entry written before the pinned
	// pre-write page-walk failure. Neither backing nor installed ownership may
	// be released by this void operation.
	getMember<uint32_t>(mapping, NY_OFF(IGAccelMemoryMap, 0x114)) = oldMappingType;
	getMember<uint32_t>(that, NY_OFF(IGAccelResource, 0x108)) = oldResourceFlags;
	const bool replayedOldType = updateGPUPageTable(mapping);
	OSSynchronizeIO();
	bool enginesRetired = !gVfCtbEverEnabled || gVfDmaQuiesced;
	bool gucRetired = enginesRetired;
	if (!enginesRetired && !gVfProtocolFault) {
		enginesRetired = gVfHardwareGuc && vfInvalidateTLBSync(
			gVfHardwareGuc, NYVfGuCRequest::TlbTarget::Engines);
		gucRetired = enginesRetired && vfInvalidateTLBSync(
			gVfHardwareGuc, NYVfGuCRequest::TlbTarget::Guc);
	}
	IORecursiveLockUnlock(gVfPageTableUpdateLock);

	SYSLOG("nyellow", "V281: cache-type update failed; old state replay=%d engines=%d guc=%d",
	       replayedOldType, enginesRetired, gucRetired);
	vfMarkProtocolFault("VF cache-type page-table update failed after rollback");
	PANIC_COND(true, "nyellow",
		"VF cache-type update failed; restored state cannot return through void ABI");
}

static void *vfRingVirtual(void *ring, size_t byteOffset)
{
	if (!ring || (byteOffset % sizeof(mach_vm_address_t)) != 0)
		return nullptr;
	auto *vtable = *reinterpret_cast<mach_vm_address_t **>(ring);
	if (!vtable)
		return nullptr;
	return reinterpret_cast<void *>(vtable[byteOffset / sizeof(mach_vm_address_t)]);
}

bool TglAccel::vfWaitForRingSpace(void *that, uint32_t requestedDwords)
{
	vfSlowMark(">rspace");
	PANIC_COND(!that || !callback->oVfWaitForRingSpace ||
	           gVfIdentity != VfIdentity::Virtual || gVfSubmissionStopped ||
	           gVfProtocolFault || !vfCanUseSleepingLock(),
		"nyellow", "Invalid VF ring reservation admission");
	auto *accelerator = getMember<void *>(that, NY_OFF(IGHardwareRingBuffer, 0x10));
	const uint8_t engine = getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x40));
	const uint32_t cursor = getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x64));
	const uint32_t ringBytes = getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x8C));
	const uint32_t ringMask = getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x90));
	PANIC_COND(!accelerator || !getMember<void *>(that, NY_OFF(IGHardwareRingBuffer, 0x18)) ||
	           !getMember<void *>(that, NY_OFF(IGHardwareRingBuffer, 0x80)) || engine >= 6 ||
	           ringBytes < 16 || ringMask != ringBytes - 1U ||
	           getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x6D)) != 0 ||
	           getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x6E)) != 0,
		"nyellow", "Malformed VF ring reservation state");

	const uint64_t engineMask = 1ULL << engine;
	const bool tlbPending =
		(getMember<uint64_t>(accelerator, NY_OFF(IntelAccelerator, 0x1340)) & engineMask) != 0;
	const bool auxPending = nyKext == NYKext::TGL &&
		(getMember<uint64_t>(accelerator, NY_OFF(IntelAccelerator, 0x1380)) & engineMask) != 0;
	uint32_t flushTlbDwords = 0;
	if (tlbPending) {
		using GetFlushTLBSpace = uint32_t (*)(void *);
		auto getFlushTLBSpace = reinterpret_cast<GetFlushTLBSpace>(
			vfRingVirtual(that, 0x150));
		PANIC_COND(!getFlushTLBSpace, "nyellow",
			"Missing VF ring TLB reservation virtual");
		flushTlbDwords = getFlushTLBSpace(that);
		PANIC_COND(flushTlbDwords != 5 && flushTlbDwords != 6 &&
		           flushTlbDwords != 10 && flushTlbDwords != 12,
			"nyellow", "Unexpected VF ring TLB reservation size");
	}
	const bool extendedRenderTrailer = engine == 0 &&
		(getMember<uint64_t>(accelerator, NY_OFF(IntelAccelerator, 0x1190)) & (1ULL << 14)) != 0;
	const auto callerRequest =
		NYVfSubmission::guardedRingCallerRequest(requestedDwords);
	PANIC_COND(!callerRequest.valid, "nyellow",
		"Overflowing VF ring caller reservation");
	const auto reservation = NYVfSubmission::ringReservation(
		callerRequest.dwords, ringBytes, cursor, extendedRenderTrailer,
		tlbPending, flushTlbDwords, auxPending);
	PANIC_COND(!reservation.valid, "nyellow",
		"Oversized or malformed VF ring reservation");

	// A hung render context (recovered only when GuC resets it, seconds
	// later) stops the engine; a busy client such as WindowServer then fills
	// its ring and Apple's wait gives up. Wait again a few times, then report
	// the failure to Apple's caller instead of panicking.
	bool nativeResult = false;
	vfSlowMark("rspace pre");
	for (uint32_t attempt = 0; attempt < 5 && !nativeResult; attempt++)
		nativeResult = FunctionCast(
			vfWaitForRingSpace,
			callback->oVfWaitForRingSpace)(that, callerRequest.dwords);
	vfSlowMark("rspace native");
	const uint32_t available = getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x88));
	const uint32_t committedCursor = getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x64));
	// Only Apple's own accounting counts: the modelled reservation above can
	// exceed what Apple reserves (it asked for 69 dwords with exactly 276
	// bytes free and was right to proceed).
	if (!nativeResult) {
		static uint32_t logs = 0;
		if (logs++ < 32)
			SYSLOG("nyellow", "V344: engine %u ring wait failed native=%d available=%u requested=%u cursor=0x%x",
			       engine, nativeResult, available, callerRequest.dwords, committedCursor);
		return false;
	}
	PANIC_COND(getMember<void *>(that, NY_OFF(IGHardwareRingBuffer, 0x10)) != accelerator ||
	           getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x40)) != engine ||
	           getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x8C)) != ringBytes ||
	           getMember<uint32_t>(that, NY_OFF(IGHardwareRingBuffer, 0x90)) != ringMask ||
	           committedCursor >= ringBytes || (committedCursor & 3U) != 0 ||
	           getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x6D)) != (tlbPending ? 1U : 0U) ||
	           getMember<uint8_t>(that, NY_OFF(IGHardwareRingBuffer, 0x6E)) != (auxPending ? 1U : 0U),
		"nyellow", "VF ring reservation returned without proven capacity");
	vfSlowMark("rspace post");
	return true;
}

static bool vfPpgttTaskHasNoDirectContexts(void *task)
{
	if (!task)
		return false;
	if (!gVfContextLock && !gVfContexts && !gVfContextCapacity)
		return true;
	if (!gVfContextLock || !gVfContexts || !gVfContextCapacity)
		return false;

	bool empty = true;
	const IOInterruptState interruptState =
		IOSimpleLockLockDisableInterrupt(gVfContextLock);
	for (uint32_t id = 0; id < gVfContextCapacity; id++) {
		if (gVfContexts[id].task == task) {
			empty = false;
			break;
		}
	}
	IOSimpleLockUnlockEnableInterrupt(gVfContextLock, interruptState);
	return empty;
}

void TglAccel::vfAccelTaskFree(void *that)
{
	PANIC_COND(!that || !callback->oVfAccelTaskFree,
		"nyellow", "Missing native VF task-free boundary");
	if (gVfIdentity != VfIdentity::Virtual) {
		FunctionCast(vfAccelTaskFree, callback->oVfAccelTaskFree)(that);
		return;
	}
	PANIC_COND(!vfEnsurePageTableUpdateLock(), "nyellow",
		"VF task free cannot enter the page-table transaction");
	IORecursiveLockLock(gVfPageTableUpdateLock);
	// Native final free releases the Aux table and private PPGTT before its
	// inherited owner. Ordinary hardware contexts retain the task; the special
	// task-owned contexts are released by IGAccelTask::release before free can
	// run. Our direct record independently proves that no GuC context still
	// names this task. With no producer left, the engine completion cannot be
	// followed by a refill from the soon-to-be-freed tables.
	OSSynchronizeIO();
	const bool ownsPageTable = getMember<void *>(that, NY_OFF(IGAccelTask, 0x260)) ||
	                           getMember<void *>(that, NY_OFF(IGAccelTask, 0x278));
	if (ownsPageTable && gVfCtbEverEnabled && !gVfDmaQuiesced) {
		PANIC_COND(!vfPpgttTaskHasNoDirectContexts(that), "nyellow",
			"VF task reached page-table free with a live GuC context");
		vfRequireCompletedPpgttUpdate();
	}
	FunctionCast(vfAccelTaskFree, callback->oVfAccelTaskFree)(that);
	// The original Intel body delegates to inherited IOAccelTask::free before
	// returning, so accelerator-list unlink is complete before this transaction
	// is opened to synchronizeAllTasks or another task factory.
	IORecursiveLockUnlock(gVfPageTableUpdateLock);
}
