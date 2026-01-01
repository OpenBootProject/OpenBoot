# GpuMmu and the 16 KiB UAT page: risk analysis and options

Driver-night, fourth list, item K3 (2026-11-22). Question of the hardware run: what does it cost that our GPU MMU (the UAT) has 16 KiB pages only while WDDM's
GpuMmu model manages GPU virtual addresses in 4 KiB units, and which way out is the least risky.

Sources: our own code (`core/agx_uat.[ch]`, `core/agx_gpu_render.c`, `core/agx_render.c`)
`the task notes`, and Microsoft public documentation and the WDK header `d3dkmddi.h` 10.0.26100.0 (on the build VM: `C:\build\wdk26100\Include\10.0.26100.0\shared\d3dkmddi.h`).
`d3dukmdt.h` is NOT in that WDK tree on the VM; `DXGK_PTE`, `DXGK_MAX_PAGE_TABLE_LEVEL_COUNT` and `DXGK_PTE_PAGE_SIZE` are quoted from the Microsoft Learn pages
(retrieved 2026-11-22), not from a header. Nothing here was run on Windows. Labels: [hdr] WDK header, [doc] Microsoft Learn, [code] our code, [hw] hardware result,
[hyp] inference, UNRESOLVED = not derivable from these sources.

## (i) What our UAT is

- 43-bit GPU VA per context. VA bit 42 = bank, VA[41:36] = root index (64 entries, a 512-byte root per bank inside a 16 KiB page), VA[35:25] = PDE index (2048),
  VA[24:14] = PTE index (2048), VA[13:0] = offset in a **16 KiB** page. A PDE table and a leaf table are 2048 x 8 bytes = 16 KiB each. [code `agx_uat.h`: `AGX_UAT_PAGE`
  0x4000, `AGX_UAT_ROOT_ENTRIES` 64, `AGX_UAT_TABLE_ENTRIES` 2048, `AGX_UAT_VA_BITS` 43]
- The only leaf the kext writes is a 16 KiB page; no block descriptors are emitted (D:1254 of the kext notes: "the kext has none"; hardware acceptance of a block
  descriptor is UNRESOLVED). Fact #52 (as named in the task): 16 KiB pages only. A PTE output address is `pa & 0x3ffffffc000`: bits 41:14, so **a leaf can name only a 16 KiB
  aligned physical address**. [code `AGX_UAT_PA_MASK`]
- Ownership: the GPTBAT (iBoot's, 0xd0802c) holds one 16-byte record per context (root0 | ctx << 48 | 1, root1 | ctx << 48 | 1). Bank 0 (VA bit 42 clear) is the context's own
  root (`agx_uat_ctx_init`: own bank-0 root); bank 1 is the root of context 0, shared by every context (the "kernel half": firmware-visible mappings, slot 2 through the shared L2).
  So the **user half = bank 0, VA < 2^42**, per context; our `agx_gpuva_*` functions refuse bank 1.
- The mapping rule for kernel records: the firmware's kick state machine units (requestor 0xdb gKSM_DSFR, 0xd8 gKSM_RCE) read through **context 0**,
  the job's units through the job's context. So the render instance's kick queues are mapped in context 0 only, and the records, channel pages, PMS / PML / PMB / RTM / CSW are mapped
  in context 0 AND in the user context at the same address (`AGX_RND_C0_ONLY`, `AGX_RND_C0_BOTH`, `agx_rnd_alloc`), in a per-slot 64 MiB window of range 6
  (`AGX_RND_S6_BASE` 0x7220000000 + slot * 0x4000000). These windows lie inside bank 0, i.e. **inside VA space that VidMm would otherwise hand out**: the driver must keep VidMm
  and the UMD out of them (reserve them: `DxgkCbReserveGpuVirtualAddressRange` from `DxgkDdiCreateProcess` [doc, WDDM-DESIGN 3.1]) or the user half would collide with the
  firmware windows. `agx_gpuva_range_ok` encodes the reserved set (below).
- While the firmware is live the context-0 tables are grow-only (`uat->fw_live`: unmap refused, a valid leaf is not replaced, Ruling D-11). A USER context's tables are not
  fw_live (K1: `agx_rnd_park` unmaps there); what reaches the GPU's translation caches is the CPU TLBI by ASID (`tlbi_asid`), proven for the removal of a context record (test c,
  test d E2) and NOT available in the Windows glue yet (`AGX UNRESOLVED(tlbi_asid under Windows)`, `agx_os_wdm.c`).

## (ii) What GpuMmu assumes (WDK header + Microsoft docs)

Documented:
1. "GPU virtual addresses are managed logically at a fixed 4-observation page granularity through the DDI interface. System memory is managed at 4-observation physical granularity while memory
   segments are managed at either 4 KB or 64 KB at the driver's choice. All VidMm allocations are aligned and sized to be a multiple of the page size chosen by the driver." [doc gpummu-model]
2. `DXGK_PAGE_TABLE_LEVEL_DESC::PageTableIndexBitCount`: "The video memory manager sets up the page table entries, assuming that each entry covers a 4 KB page." Entries per table =
   2^PageTableIndexBitCount; the size must be a multiple of the CPU page size; for a table in system memory (segment 0) "the page table size cannot be more than 4 KB".
   [hdr: struct has PageTableIndexBitCount, PageTableSegmentId, PagingProcessPageTableSegmentId, PageTableSizeInBytes, PageTableAlignmentInBytes ("0 means the page size of the memory segment")]
3. `DXGK_GPUMMUCAPS` [hdr, 26100]: bit caps ReadOnlyMemorySupported, NoExecuteMemorySupported, ZeroInPteSupported, ExplicitPageTableInvalidation, CacheCoherentMemorySupported,
   PageTableUpdateRequireAddressSpaceIdle, LargePageSupported, DualPteSupported, AllowNonAlignedLargePageAddress, SysMem64KBPageSupported, InvalidTlbEntriesNotCached,
   SysMemLargePageSupported, CachedPageTables; then PageTableUpdateMode (CPU_VIRTUAL / GPU_VIRTUAL / GPU_PHYSICAL), VirtualAddressBitCount, LeafPageTableSizeFor64KPagesInBytes,
   PageTableLevelCount, LegacyBehaviors.SourcePageTableVaInTransfer. The current doc page lists two more bits that the 26100 header on the VM does not have: `PerPtePageSize`,
   `OpportunisticSysMem64KBPageSupported` (no description text on the page: UNRESOLVED what they promise).
   - `PageTableLevelCount`: minimum 2 (`DXGK_MIN_PAGE_TABLE_LEVEL_COUNT`), maximum `DXGK_MAX_PAGE_TABLE_LEVEL_COUNT` (value not in the header set on the VM: UNRESOLVED). With 2 levels the root is
     resizable (`DxgkDdiGetRootPageTableSize`: "minimum root page table size in bytes needed to hold the given number of page table entries", NumberOfPte in / out); with more than 2 all levels
     have a fixed size from the level descriptors. [doc]
   - `LargePageSupported`: "all levels of page tables, except the leaf one, support large pages"; the `LargePage` bit then makes a non-leaf entry point to an allocation as large as the VA range the lower level covers;
     "cannot be set for the leaf page tables". `AllowNonAlignedLargePageAddress`: the OS may set LargePage when the physical address is not aligned to the leaf coverage. So "large page" means a
     **non-leaf** entry that maps a whole leaf-table-sized range (with a 4 KB leaf of 512 entries that is 2 MiB; the leaf coverage is the product of entries and page size, not a fixed 2 MiB constant in the header).
   - `LeafPageTableSizeFor64KPagesInBytes` + `DualPteSupported`: "two pointers to page tables in the level one page table (4 KB page table and 64 KB page table)". `DXGK_PTE::PageTablePageSize` (2 bits, `DXGK_PTE_PAGE_SIZE`)
     "For the level 1 page table entry defines the page size of the leaf page table PTEs ... ignored when dual-PTE is supported". [doc DXGK_PTE]
   - **A driver cannot declare a page size other than 4 KB or 64 KB.** No cap, no level-desc field, no PTE field offers 16 KiB. The documented page sizes are 4 KB (always) and 64 KB (`Use64KBPages` on a segment,
     `DXGK_SEGMENTFLAGS::Use64KBPages` [hdr, bit 0x800], `DXGK_UPDATEPAGETABLEFLAGS::Use64KBPages` [hdr]). 2 MiB exists only as the large-page mechanism above.
4. Paging operations [hdr `DXGK_BUILDPAGINGBUFFER_OPERATION`]: TRANSFER 0 / FILL 1 / DISCARD 2 / READ_PHYSICAL 3 / WRITE_PHYSICAL 4 are "WDDMv1 only"; MAP_APERTURE_SEGMENT 5 / UNMAP 6 common; VIRTUAL_TRANSFER 8 and
   VIRTUAL_FILL 9 (WDDMv2); INIT_CONTEXT_RESOURCE 10; **UPDATE_PAGE_TABLE 11**; **FLUSH_TLB 12**; UPDATE_CONTEXT_ALLOCATION 13; COPY_PAGE_TABLE_ENTRIES 14; NOTIFY_RESIDENCY 15; SIGNAL_MONITORED_FENCE 16; MAP_APERTURE_SEGMENT2 17;
   NOTIFY_FENCE_RESIDENCY 18; and in WDDM 3.2: **MAP_MMU 19, UNMAP_MMU 20**, NOTIFY_RESIDENCY2 21, NOTIFY_ALLOC 22.
   - `DXGK_BUILDPAGINGBUFFER_UPDATEPAGETABLE` [hdr]: PageTableLevel, hAllocation, PageTableAddress (CPU virtual / GPU physical / GPU virtual per UpdateMode), pPageTableEntries (`DXGK_PTE*`), StartIndex, NumPageTableEntries,
     Flags (Repeat, InitialUpdate, ..., `Use64KBPages`), DriverProtection, AllocationOffsetInBytes, hProcess, UpdateMode, **pPageTableEntries64KB**, **FirstPteVirtualAddress** (the GPU VA of the first PTE of the update: this gives the driver
     the VA without reverse-engineering it from the table address).
   - `DXGK_PTE` [doc]: Valid, Zero, CacheCoherent, ReadOnly, NoExecute, Segment (5 bits, segment 0 = system memory), LargePage, PhysicalAdapterIndex, PageTablePageSize (2), BlockAccessMode (2), then
     PageAddress = "the high 52 bits of the 64 bit physical address of a memory page. The low 12 bits are zero" (whether the field holds the PFN or the shifted address is not spelled out: the experiment logs the raw 64 bits).
   - The MAP_MMU / UNMAP_MMU operations carry `hAllocation, VirtualAddress, MmuId, SegmentId, AllocationOffsetInPages, DXGK_ADL Adl` (an address-descriptor list: PageCount, Contiguous flag, base page number or an array of
     `DXGK_PAGE_NUMBER` (UINT_PTR)) [hdr]; `DXGKQAITYPE_QUERYMMUCOUNT / QUERYMMUS` with a `DXGK_MMUDESCRIPTOR` (Flags reserved, Size) exist. A WDDM 3.2 model in which VidMm hands the driver the page lists and the driver writes its own
     tables fits our UAT in principle; the Microsoft Learn pages for these structures were not retrievable (404) and the header carries no semantics: **UNRESOLVED(mapmmu-model)**: unit of AllocationOffsetInPages and of the page numbers (4 KB OS pages
     [hyp]), whether the model replaces GpuMmu or complements it, the minimum OS (the build uses WDDM 3.0 / 3.2 interface version).
5. `ExplicitPageTableInvalidation` "is typically used by a software driver that needs to emulate page table and need to keep track of information on a per page table entry basis" [doc]: the OS itself foresees a driver that
   treats the OS's tables as a model and keeps its own. `PageTableUpdateRequireAddressSpaceIdle` makes VidMm suspend the contexts that share the address space around PTE updates and TLB flushes.

NOT documented / not in the sources: that VidMm will never issue a 4 KB leaf update when the only segment has 64 KB pages (the eviction, paging-process and TransferVirtual paths: Q2 of WDDM-DESIGN); the behaviour
of a system-memory (segment 0) allocation when SysMem64KBPageSupported is set but the pages are not contiguous (the doc names `OpportunisticSysMem64KBPageSupported` without text); the value of
DXGK_MAX_PAGE_TABLE_LEVEL_COUNT; the meaning of PerPtePageSize; what DXGK_PTE.Segment carries for a driver that has several segments.

Consequences for the UAT (all [hyp] from the above): (a) the OS-side table shape (leaf = 2^PageTableIndexBitCount entries of 4 KB, or of 64 KB with the 64K leaf size) is NOT the UAT shape (leaf = 2048 entries of 16 KiB): an OS leaf can never be
the hardware's leaf, so every option below keeps the hardware tables private to the driver and treats the OS tables as a software model whose updates the driver translates. (b) A physical page handed to a PTE is a 4 KB page unless the segment is
64 KB: for a UAT leaf only runs of four consecutive, 16 KiB-aligned 4 KB pages can be expressed.

## (iii) Options

Terms: "leaf" = one 16 KiB UAT page = 4 consecutive 4 KB OS pages (VA and physical).

**A. GpuMmu with a driver-declared leaf covering 4 x 4 KB.** Would need a cap or level descriptor that says "entry covers 16 KiB". There is none (ii.3): PageTableIndexBitCount assumes 4 KB entries; 64 KB is the only other size. **Not possible**; do not pursue.
Cost: none; risk: none (excluded).

**B. GpuMmu, allocations forced to 16 / 64 KB alignment and granularity, OS updates coalesced.** The UMD controls the VA and size of its mappings; the driver can only influence it through the allocation sizes and alignments it demands
(`DXGK_ALLOCATIONINFO::Alignment`, `Size`; `Use64KBPages` segment: all allocations a multiple of 64 KB [doc gpummu-model]) and by the private data it gives the UMD. Mapping a 16 KiB-aligned VA to a 16 KiB-aligned physical run needs both ends to cooperate:
- physical side: a 64 KB-page memory segment (a carve-out the driver exposes; unified memory, so it is a firmware/Windows reserved DDR region) gives 64 KB-aligned contiguous chunks, each = four leaves. System memory (no aperture, or an aperture that is never mapped for GPU use) gives 4 KB scatter: **not expressible**
  unless `SysMem64KBPageSupported` / `Opportunistic...` deliver contiguous 64 KB runs (opportunistic = not guaranteed [hyp]).
- virtual side: the UMD must map 16 KiB-aligned ranges at 16 KiB multiples (`pfnMapGpuVirtualAddressCb` with the offset and size in 64 KB units). A D3D12 placed / committed resource has 64 KB alignment by API (D3D12 resource alignment 64 KB, 4 MB for MSAA; reserved
  resources are tiled at 64 KB tiles [hyp: from the D3D12 specification, not re-fetched in this session]); that matches. A sub-allocation of a 4 KB heap piece (buffer suballocation inside one 64 KB heap page) is fine if the heap page is mapped as a whole; **what breaks** is a VidMm operation that maps or
  evicts a single 4 KB page: partial eviction / residency of part of an allocation, tiled-resource tile remaps (64 KB tiles map fine, a 4 KB sparse page would not), `CopyPageTableEntries` of a range that is not 4-page aligned, `FillVirtual` of a 4 KB hole.
- Cost: low in code (the translator below plus alignment demands), memory waste (every allocation rounded to 64 KB), no system memory for GPU mappings. Risk: medium; correctness depends on the unproven Q2 (VidMm never emits 4 KB leaf updates); a violation is detectable at runtime
  (the core refuses with a distinct status, section "core half") but not recoverable for a live allocation: the mapping would fail, the context would fault.

**C. IoMmu model / no GpuMmu ("legacy" physical mode).**
- IoMmu: "both the CPU and GPU share a common address space and CPU page tables ... GPU sends a request with a shared virtual address and a PASID to a compliant IOMMU" [doc iommu-model]. The UAT is a private multi-context MMU, not an IOMMU on the CPU page tables. **Not possible**.
- Physical mode: "In physical mode, the scheduling model remains the same as it is with WDDM v1.x. The UMD continues to generate the allocation and patch location lists ... patched to actual physical addresses before submission" [doc gpu-virtual-memory-in-wddm-2-0]; engines may be physical or virtual
  independently. A render-only WDDM 2.x driver without `VirtualAddressingSupported` therefore exists as a model. Whether the D3D12 runtime accepts such an adapter and whether a D3D12 UMD can work with patched addresses (descriptor heaps hold raw addresses that shaders read: the
  patch list cannot reach them; WDDM-DESIGN 3.1) is **UNRESOLVED(d3d12-without-virtual-addressing)**: Microsoft documentation read here does not say; the third-party note found by search says only that WDDM 2.0 is the D3D12 floor. Physical mode also needs the allocation to stay at
  one physical address while used (pinned), which with unified memory is natural. Cost: large (patching in `DxgkDdiPatch`/`Render`, the UMD's allocation lists); risk: high for D3D12 (descriptor heaps). Bring-up hack only.

**D. Carve-out segment with driver-chosen VAs (the earlier note's proposal).** A 64 KB-page local-memory segment backed by a firmware-reserved DDR region, no aperture, and the driver chooses the GPU VAs of its own allocations. In GpuMmu the VA is chosen by the UMD or VidMm, not the driver; what the
driver controls is *where the VA space it owns is carved out*: the kernel windows (reserve them), and the segment, whose 64 KB pages make every VidMm physical allocation 16 KiB-expressible. So D is not an alternative to B but its physical half; the "driver-chosen VAs" part is only available for kernel-owned allocations
(`DxgkCbMapContextAllocation`, `DxgkCbReserveGpuVirtualAddressRange`). Cost: a physical reservation that Windows never sees as RAM (ACPI / firmware work: Q10 of WDDM-DESIGN), no cross-adapter / system memory resource, no readback through sysmem aperture (the first triangle reads back through the carve-out, which is CPU-visible).
Risk: low for the page granule, medium for the platform work.

**E. Shadow: Windows-facing 4 KB virtual tables translated by the driver into 16 KiB UAT leaves, the constraint checked at MakeResident time.** The driver declares ordinary 4 KB GpuMmu caps (fixed-size levels, `PageTableUpdateMode = GPU_PHYSICAL` or `CPU_VIRTUAL` as the segment allows,
`ExplicitPageTableInvalidation = 1` to see every table entry written and cleared, `PageTableUpdateRequireAddressSpaceIdle` if needed) and keeps the OS tables as shadows in driver memory. Each `UPDATE_PAGE_TABLE` is applied to the shadow; when a run of four consecutive shadow entries
is valid, 16 KiB aligned in VA and physically contiguous + 16 KiB aligned, the driver writes one UAT leaf (`agx_gpuva_map`); otherwise the mapping cannot be expressed: the driver cannot fail an `UpdatePageTable` (it returns void in the paging buffer path), so the check must happen **earlier**: at
`DxgkDdiMakeResident` / `NotifyResidency` / the allocation's commit (`BuildPagingBuffer` `MAP_APERTURE_SEGMENT`, `TRANSFER` into the segment) where the driver sees the allocation's physical pages and can refuse residency (the residency path returns a status) or choose a segment/placement that keeps the pages in
64 KB runs. For a partially-written leaf (one of four 4 KB entries valid) the shadow stays pending and the UAT leaf is not written: a GPU access faults (Page Invalid), which is a clean failure (log "AGX-PARTIAL-LEAF") not a wrong picture.
Cost: highest (shadow tables, translator, flush mapping, per-process bookkeeping). Risk: medium-low: no assumption about VidMm's behaviour beyond the DDI contract; failures are detected at the shadow. It composes with B / D: with a 64 KB segment the translator degenerates to 1:4.

## (iv) The experiment in Windows that decides

Build a logging variant of the KMD (no GPU work needed; the glue stubs exist) that claims `GpuMmuSupported = 1`, one 64 KB-page memory segment (carve-out) and no aperture, `PageTableLevelCount` per the shadow shape, `DualPteSupported = 0`, and implements
`DxgkDdiBuildPagingBuffer` for UPDATE_PAGE_TABLE / FLUSH_TLB / FILL_VIRTUAL / TRANSFER_VIRTUAL / COPY_PAGE_TABLE_ENTRIES / NOTIFY_RESIDENCY only as **logging and assertion**. Drive it with the smallest D3D12 (or D3DKMT) program that creates committed buffers of 4 KB, 64 KB,
65 KB and 1 MiB, a placed resource in a heap, a reserved (tiled) resource with a 64 KB tile remap, maps / unmaps ranges, and forces eviction (a second allocation larger than the segment).

Per paging operation, log one line (`AGX-GPUMMU-PT ...`): operation, PageTableLevel, `Flags.Use64KBPages`, which of `pPageTableEntries` / `pPageTableEntries64KB` is non-NULL, StartIndex, NumPageTableEntries, FirstPteVirtualAddress, UpdateMode, the raw 64-bit `Flags` and `PageAddress`
of the first and last entry (to settle PFN versus shifted address), the PTE's Segment / LargePage / Zero / PageTablePageSize. Assert and count (`AGX-4KIB-LEAF`) every leaf-level entry whose page address is not 16 KiB aligned, every update that starts or ends at a StartIndex not a multiple of 4
(or of 1 with `Use64KBPages`), every Zero / LargePage entry. Log FLUSH_TLB ranges (EndVirtualAddress - StartVirtualAddress). The core half's refusal statuses (`AGX_GPUVA_*`) are the same predicates, so the experiment can feed the recorded updates into `agx_gpuva_map` offline on the host (the log is the test vector).

Decision table: no `AGX-4KIB-LEAF` and all updates use 64 KB entries on the carve-out segment: **B + D** is enough. 4 KB leaf updates appear only for page-table pages themselves, scratch or the paging process: the driver keeps those private (they are not UAT leaves): B + D. 4 KB leaf updates for user allocations
(eviction, tiled 4 KB pages): **E**. Large-page or Zero entries needed by D3D12 features (tiled resources): not expressible at all [UAT has no zero page class: UNRESOLVED(uat-zero-pte)]: leave `ZeroInPteSupported = 0` and `LargePageSupported = 0` and see whether the D3D12 runtime still creates the device.

## (v) Recommendation

1. Take GpuMmu (not IoMmu: no PASID IOMMU; not physical mode: raw addresses in D3D12 descriptor heaps) and keep the hardware tables private to the driver: the OS tables are a model, the UAT is written only through `agx_gpuva_map` / `agx_gpuva_unmap`.
2. Declare one **64 KB-page local memory segment** (firmware-reserved carve-out, no aperture, no sysmem GPU mapping) so that every VidMm allocation is 64 KB aligned and sized: options B + D. Claim `LargePageSupported = 0`, `ZeroInPteSupported = 0`, `DualPteSupported = 0`.
3. Reserve the kernel windows (range-6 render windows, the UMA pool, the KSM buffers) in each process address space (`DxgkDdiCreateProcess` + `DxgkCbReserveGpuVirtualAddressRange`); `agx_gpuva_range_ok` is the check.
4. Run the section (iv) experiment before writing more glue; if any user-allocation 4 KB leaf update appears, add the shadow (option E) in front of `agx_gpuva_map`, which already refuses what cannot be expressed with a distinct status (no silent partial mapping).
5. Not decided and not derivable here: the MapMmu model of WDDM 3.2 (`UNRESOLVED(mapmmu-model)`), DXGK_MAX_PAGE_TABLE_LEVEL_COUNT, PerPtePageSize, whether D3D12 works without virtual addressing (`UNRESOLVED(d3d12-without-virtual-addressing)`), TLB invalidate for a user context under Windows (`AGX UNRESOLVED(tlbi_asid under Windows)`).

## The core half (host-tested, no WDDM glue)

`core/agx_gpuva.[ch]`: maps / unmaps a list of physical pages given as PFN runs (4 KB OS page numbers, as `DXGK_ADL` / `DXGK_PTE` deliver them) at a GPU VA range into ONE user context's tables with 16 KiB granularity checks.
- `agx_gpuva_map(uat, va, runs, nruns, cls, &res)`: all-or-nothing. Refuses, with `res.why` distinct and `AGX_EINVAL` (`AGX_EUNRESOLVED` for a grow-only table, `AGX_ENOMEM` for a table page): `AGX_GPUVA_E_ARG`, `E_BANK1` (VA bit 42 set or the range reaches the kernel half), `E_VA_ALIGN`
  (VA not 16 KiB aligned), `E_LEN` (total pages not a multiple of 4), `E_PFN_ALIGN` (a leaf's first page not 16 KiB aligned), `E_PFN_SPLIT` (the four pages of a leaf are not physically consecutive: a run ends inside a leaf and the next does not continue it),
  `E_PA_RANGE` (physical address >= 2^42), `E_RESERVED` (the range overlaps a kernel-owned window), `E_MAPPED` (a leaf in the range is already valid: no silent replacement), `E_RUN` (a zero-length run or an overflowing run).
- `agx_gpuva_unmap(uat, va, pages4k, &res)`: same alignment rules, clears the leaves; the caller does the TLB invalidate (`agx_uat_tlb_invalidate` / the CPU TLBI by ASID).
- `agx_gpuva_range_ok(va, bytes)`: the policy predicate (bank 0, outside the kernel windows).
Stub marked in the code: the WDDM glue (`DxgkDdiBuildPagingBuffer` UPDATE_PAGE_TABLE -> these functions) is NOT written: `AGX UNRESOLVED(gpummu-paging)`.
