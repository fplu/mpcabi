## [refuted] [critical] POSIX fixed-address mapping uses MAP_FIXED without checking that the target lies inside the caller's reservation
src/os/posix/shared_memory.cpp:157 (scope os)

mapDescriptor() serves every fixed-address request with mmap(requestedAddress, size, ..., MAP_SHARED | MAP_FIXED, fd, 0). The header (include/mpcabi/os/shared_memory.hpp:79-97) states a precondition: the call replaces 'a caller-owned reserved placeholder'. Nothing checks that precondition, and MAP_FIXED silently discards any mapping already in the range. The callers recompute address and size from the shared HeapControlBlock every time they map: SharedHeap::refreshMappings() (src/heap/shared_heap.cpp:888-898, via segmentAddress() at 876-878, which re-reads control_->fixedBaseAddress and control_->segmentBytes) and resolveFaultAddress() (src/heap/fault_mapping_registry.cpp:383-395). Every participant maps that block read-write, and SECURITY.md treats peer-originated counts and offsets as untrusted. Yet these values are never compared with the window this process actually reserved. Windows behaves differently: the same call fails cleanly there, because MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) needs an existing placeholder. So an inconsistent control block gives an error on Windows and silent corruption of the local address space on POSIX. A related issue: refreshMappings() and supportsRawPointers() loop up to the shared segmentCount without clamping it to MaxHeapSegmentCount before they index the process-local segments_ array.

Failure scenario: A client opens ClientHeap 'h' and reserves window [B, B+R). A peer with a heap-metadata bug writes a larger control->segmentBytes and raises segmentCount. On the client's next malloc(), refreshMappings() calls openExistingAt(name, record.bytes, B + index*segmentBytes). That address is past B+R. mmap(MAP_FIXED) succeeds and replaces whatever the client had mapped there (thread stacks, allocator arenas, library data), so the client crashes or corrupts data far from the heap code. With the same input on Windows, MapViewOfFile3 fails and malloc throws.

Suggested fix: Make the fixed-address entry points (createNewAt/openExistingAt/createOrOpenAt/mapSharedMemoryAtNoThrow) take the owning VirtualAddressWindow, or its base and size. Reject any [address, address+size) that is not fully inside it, with overflow checks. In SharedHeap and the fault registry, copy fixedBaseAddress, segmentBytes, reservedBytes and maxSegments into process-local fields at open time. Validate segmentCount and SegmentRecord::bytes against those copies before mapping.

Verifier: refuted (none): The code facts in the report are correct. The failure scenario is not reachable under the library's own invariants and its trust model.

Facts I confirmed:
- src/os/posix/shared_memory.cpp:156-157 calls mmap(MAP_SHARED|MAP_FIXED) with no range check.
- On Windows, src/os/windows/shared_memory.cpp:140-156 needs a placeholder (MapViewOfFile3 with MEM_REPLACE_PLACEHOLDER), so the same bad call fails there instead of clobbering.
- segmentAddress (src/heap/shared_heap.cpp:876-878), refreshMappings (888-898) and resolveFaultAddress (src/heap/fault_mapping_registry.cpp:383-395) re-read the layout from the shared control block every time.

Why the trigger cannot happen through library code:
1. The layout fields (reservedBytes, segmentBytes, fixedBaseAddress, fixedAddressRequired, maxSegments) are written only once, in initializeControl (shared_heap.cpp:834-839), before Ready is published (859-860). A grep finds no other write anywhere in src/.
2. segmentCount is advanced only by the owner, in growLocked, under control_->lock. It is bounded by count < maxSegments, and maxSegments <= MaxHeapSegmentCount (=32) is validated at 784. It is also bounded by (count+1)*segmentBytes <= reservedBytes (921-925).
3. Every record.bytes equals segmentBytes (932). Records are published with release stores (938-942) and read with acquire loads (888, 894).
4. So for every i < segmentCount, the range [base+i*S, base+i*S+record.bytes) lies inside [base, base+reservedBytes), and segmentCount <= 32. The ou

Verifier: refuted (none): The code really has no window check. But no legitimate writer can produce an out-of-window target. The reported trigger needs a peer to corrupt or forge the control block, and the heap's design does not defend against that anywhere, on any OS.

1. Every legitimate writer keeps segments inside the window.
- reservedBytes, segmentBytes, fixedBaseAddress and maxSegments are written once, in initializeControl (src/heap/shared_heap.cpp:834-839), before publishSharedInitializationReady (860). Nothing else in src/ writes them (grep).
- validateCreateParameters (784-806) enforces 1 <= maxSegments <= MaxHeapSegmentCount (32) and reservedBytes <= maxSegments*segmentBytes.
- growLocked (907-944) is the only writer of segmentCount and SegmentRecord. Only the owner runs it (909), under the heap lock (575-576, 853-854). It refuses unless count < maxSegments and (count+1)*segmentBytes <= reservedBytes (921-925). It sets record.bytes = segmentBytes (932) and publishes segmentCount last (942).
- ClientHeap reserves exactly the published [fixedBaseAddress, +reservedBytes) (1198-1200; the C API does the same at src/heap/c_api.cpp:213-217 and 236-245). openExistingServerHeapAt checks the layout version and the base (552-553). createOrOpenAt openers must match every layout parameter (102-113, 816-819).
- So for every i < segmentCount, [B+i*S, B+(i+1)*S) lies inside [B, B+R), and segmentCount <= 32. Neither the MAP_FIXED target (shared_heap.cpp:897-898, fault_mapping_registry.cpp:392-395) nor segm

## [confirmed] [high] POSIX unmapping of fixed-address mappings leaves holes in the reserved window; the later window munmap can destroy unrelated mappings
src/os/posix/shared_memory.cpp:204 (scope os)

SharedMemory::close() (line 204) and unmapSharedMemoryNoThrow() (line 258) release fixed-address mappings with a plain munmap(). After that the range is no longer reserved. The owning VirtualAddressWindow still treats [base_, base_+size_) as its own and later munmaps the whole range in close() (src/os/posix/virtual_memory_signal.cpp:29, src/os/posix/virtual_memory_userfaultfd.cpp:29). The Windows backend restores the reservation with UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) (src/os/windows/shared_memory.cpp:46); POSIX has no equivalent. ServerHeap and ClientHeap tear down in this order (src/heap/shared_heap.hpp:225-227, 264-266): heap_ first, which unmaps segments and lazy mappings; then faultMapping_, where the userfaultfd guard joins a service thread that polls with a 50 ms timeout (src/os/linux/fault_mapping_userfaultfd.cpp:33, 234-238); then window_. In that interval, any mmap(NULL, ...) from another thread can be placed in the hole: glibc large-block malloc, pthread stacks, dlopen. Top-down placement favours the hole because the window sits high in the mmap area. window_.close() then unmaps that unrelated mapping. The defaulted ServerHeap/ClientHeap move assignment is worse still. It assigns window_ first, which unmaps the old window while the old heap's segments are still recorded. Those segments are munmapped again afterwards, over a range that may already belong to someone else. The same double-unmap happens when refreshMappings() re-maps a segment the fault registry has already mapped lazily: both owners later munmap the same range.

Failure scenario: An RPC server tears down a ServerHeap of 4 x 4 MiB segments while new sessions are being accepted. During the guard join, a new ServerSessionThread stack (or a large malloc) lands in the hole left by the unmapped segments. window_.close() then munmaps [base, base+16 MiB), and the thread faults on its own stack, or another component's buffer disappears.

Suggested fix: For fixed-address mappings, do not munmap. Atomically swap the shared mapping for a fresh reservation with mmap(addr, size, <window protection>, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0), which is the POSIX counterpart of MEM_PRESERVE_PLACEHOLDER. Only VirtualAddressWindow::close() should ever unmap the range. Also make the ServerHeap/ClientHeap move assignment release heap_ before window_.

Verifier: confirmed (medium): I traced every path the finding names. Nothing in the code stops it.

1. **How segments are mapped.** On POSIX, fixed-address segments are mapped with mmap(addr, MAP_SHARED|MAP_FIXED) on top of the window reservation (src/os/posix/shared_memory.cpp:156-157). That swap is atomic. Unmapping is not handled the same way:
   - SharedMemory::close() calls a plain munmap(data_, size_) (shared_memory.cpp:204).
   - unmapSharedMemoryNoThrow() calls a plain munmap (shared_memory.cpp:258).
   - POSIX keeps no "fixed" flag, so nothing restores the reservation. After the munmap the range is a free gap.
   - VirtualAddressWindow::close() still calls munmap(base_, size_) over the whole range (src/os/posix/virtual_memory_userfaultfd.cpp:29, virtual_memory_signal.cpp:29).
   - Windows does keep the reservation: UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) at src/os/windows/shared_memory.cpp:46, and close coalesces placeholders at windows/virtual_memory.cpp:72.

2. **Teardown order.** ServerHeap and ClientHeap declare window_, faultMapping_, heap_ (include/mpcabi/heap/shared_heap.hpp:225-227 and 264-266; the finding cites src/ by mistake). They are destroyed in reverse:
   - ~SharedHeap runs unregisterFaultMappedHeap, which munmaps the lazy mappings (src/heap/fault_mapping_registry.cpp:345-348).
   - The segments_ array is destroyed next, and each SharedMemory::close munmaps its segment.
   - ~FaultMappingGuard (userfaultfd, the default Linux backend per CMakeLists.txt:5) sets running=0 and join

Verifier: confirmed (medium): I could not refute this. Every code fact in the report checks out, and the failure follows directly from documented munmap/mmap semantics. One citation is wrong: the class header is include/mpcabi/heap/shared_heap.hpp, not src/heap/shared_heap.hpp. The line numbers are correct.

1. POSIX fixed mappings replace the reservation and leave nothing behind when unmapped.
   - src/os/posix/shared_memory.cpp:156-157 maps segments with MAP_SHARED|MAP_FIXED over the window's private anonymous reservation. Per mmap(2), the overlapped part of the reservation is discarded.
   - close() at :200-206 and unmapSharedMemoryNoThrow() at :253-258 then call plain munmap. SharedMemory does not even record whether the mapping was fixed (:194-195).
   - After that munmap the range has no mapping at all, so the kernel may hand it to any mmap(NULL). POSIX/Linux: "It is not an error if the indicated range does not contain any mapped pages."
   - Windows behaves differently: it keeps the placeholder via UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) (src/os/windows/shared_memory.cpp:39-51, 206). The documented contract is "replacing a caller-owned reserved placeholder" (include/mpcabi/os/shared_memory.hpp:79-97; comment at src/os/posix/shared_memory.cpp:142-143). On POSIX the window no longer owns that placeholder.

2. The window later unmaps the whole range unconditionally.
   - src/os/posix/virtual_memory_signal.cpp:25-33 and virtual_memory_userfaultfd.cpp:25-33 both munmap(base_, size_).

3. Teardown ord

## [confirmed] [high] Windows VirtualAddressWindow::close() merges split placeholders but never releases them
src/os/windows/virtual_memory.cpp:72 (scope os)

close() calls VirtualFree(base_, size_, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) and falls back to VirtualFree(base_, 0, MEM_RELEASE) only if that call fails. MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS merges adjacent placeholders into one placeholder. It does not free the address range; releasing a placeholder takes a separate VirtualFree(base, 0, MEM_RELEASE). A window gets split as soon as a segment smaller than the reservation is mapped (src/os/windows/shared_memory.cpp:145-148), and SharedMemory::close() turns the views back into placeholders. For such a window the merge succeeds, close() returns, and the range stays reserved for the life of the process. If a view is still mapped, the merge fails and the fallback frees only the placeholder that starts at base_, so the remaining placeholders leak.

Failure scenario: In one process: mpcabi_heap_create_at("h1", 32768, 8192, 4, A, &h); mpcabi_heap_destroy(h); then mpcabi_heap_create_at("h2", 32768, 8192, 4, A, &h2) fails with 'VirtualAlloc2 reserve fixed failed with error 487', because [A, A+32 KiB) is still a placeholder. Reopening a ClientHeap fails the same way: examples/vector_math/vector_math_remote.cpp initialize(), then shutdown(), then initialize() again, and the second ClientHeap's reserveAt(base) throws os::Error. Every ServerHeap lifetime also leaks its whole reservation.

Suggested fix: After a successful merge, call VirtualFree(base_, 0, MEM_RELEASE). If the merge fails, walk the range with VirtualQuery and release each remaining placeholder, after confirming that no views are left.

Verifier: confirmed (medium): I could not refute it. The code path and the behaviour on this host (Windows 10.0.26200) both confirm the finding.

Code path (Windows):
- src/os/windows/virtual_memory.cpp:72-77: close() calls only VirtualFree(base_, size_, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS). It falls back to VirtualFree(base_, 0, MEM_RELEASE) only when that call returns FALSE. Nothing else in the tree releases the window; the only VirtualFree calls are virtual_memory.cpp:43/72/74 and shared_memory.cpp:146.
- The window is split as soon as a segment is mapped. Segments sit at base + i*segmentBytes (src/heap/shared_heap.cpp:870-879). Segment 0 is created during creation (shared_heap.cpp:855, via growLocked at 927-928) and mapped during open (refreshMappings, 888-899). mapMapping splits the placeholder when RegionSize > size (src/os/windows/shared_memory.cpp:145-148) and maps with MEM_REPLACE_PLACEHOLDER (150-151).
- Fixed mappings get nativeHandle_=1 (shared_memory.cpp:196), so SharedMemory::close() unmaps them with UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) (39-47, 206). Lazy fault mappings do the same: nativeHandle=1 at shared_memory.cpp:237, unmapped through unmapSharedMemoryNoThrow (fault_mapping_registry.cpp:345-348).
- Teardown order: the heap is destroyed before the window. In mpcabi_heap_handle (src/heap/c_api.cpp:18-25), ServerHeap and ClientHeap (include/mpcabi/heap/shared_heap.hpp:225-227, 264-266), window_ is declared first, so it is destroyed last. ~SharedHeap (shared_heap.cpp:370-376) unre

Verifier: confirmed (medium): Code path:
- src/os/windows/virtual_memory.cpp:72-75. close() calls VirtualFree(base_, size_, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS). Only if that fails does it call VirtualFree(base_, 0, MEM_RELEASE). Nothing else in the tree releases the range: grep finds VirtualFree only at virtual_memory.cpp:43, :72, :74 and shared_memory.cpp:146.
- The split: src/os/windows/shared_memory.cpp:141-149. mapMapping calls VirtualQuery on the target address. If RegionSize > size, it splits with VirtualFree(addr, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER). This happens on the first segment whenever reservedBytes > segmentBytes. The owner maps segment 0 in initializeControl -> growLocked (src/heap/shared_heap.cpp:855, 927-928). Clients map it in refreshMappings (shared_heap.cpp:897).
- Views go back to placeholders: shared_memory.cpp:39-47 unmaps with UnmapViewOfFile2(..., MEM_PRESERVE_PLACEHOLDER). That applies to fixed mappings, which get nativeHandle_ = 1 at :196 (owned) and :237 (lazy). Lazy mappings are unmapped in unregisterFaultMappedHeap (src/heap/fault_mapping_registry.cpp:345-348), which ~SharedHeap calls (shared_heap.cpp:370-376).
- Teardown order unmaps every view before the window closes:
  - mpcabi_heap_handle declares window, then heap (src/heap/c_api.cpp:18-25), and mpcabi_heap_destroy does delete handle (c_api.cpp:253).
  - ServerHeap and ClientHeap declare window_, faultMapping_, heap_ (include/mpcabi/heap/shared_heap.hpp:225-227, 264-266).
  - So by close() time the windo

## [confirmed] [high] Windows mapMapping() cannot map a range that is the tail of a larger placeholder, so out-of-order lazy faults fail
src/os/windows/shared_memory.cpp:145 (scope os)

The split decision uses information.RegionSize from VirtualQuery(requestedAddress). That value runs from the queried page to the end of the placeholder, not from its AllocationBase. Suppose the placeholder that contains requestedAddress starts earlier and ends exactly at requestedAddress+size. Then RegionSize == size, no split is done, and MapViewOfFile3(..., MEM_REPLACE_PLACEHOLDER) gets an address and size that do not exactly match a placeholder, which the API rejects. The code assumes segments are mapped in ascending order. That holds for growLocked() and refreshMappings(), but the fault resolver maps whichever segment faulted (src/heap/fault_mapping_registry.cpp:392-395). An interior target depends on splitting from the middle of a placeholder. Also, the VirtualQuery / VirtualFree split / MapViewOfFile3 sequence is not serialized, so two threads faulting on different new segments race on the same split.

Failure scenario: A ServerHeap reserves 4 segments. A client opens it while segmentCount == 1, so the client's window is view [B, B+S) plus placeholder [B+S, B+4S). The server then allocates enough to create segments 1-3 and hands the client a pointer into segment 3. The client's first access faults at B+3S. VirtualQuery reports RegionSize == S, so there is no split, and MapViewOfFile3 at B+3S fails. resolveFaultAddress returns MappingFailed, the vectored handler continues the search, and the client dies with an access violation on a valid heap pointer.

Suggested fix: Work from information.AllocationBase and the full placeholder extent. If AllocationBase < requestedAddress, split off the head first: VirtualFree(AllocationBase, requestedAddress - AllocationBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER). Then split off the tail if needed. Check State == MEM_RESERVE before splitting. Serialize split-and-map per window, or pre-split the window into segment-sized placeholders when it is reserved.

Verifier: confirmed (high): I traced the path from the public API and could not refute it. I also reproduced the API-level failure on this Windows 11 machine (10.0.26200).

Code path:
1. src/os/windows/virtual_memory.cpp:35. `reserveAt` reserves the whole window as one placeholder. Nothing in the repo pre-splits it: the only VirtualFree/MEM_PRESERVE_PLACEHOLDER call is in mapMapping.
2. src/heap/shared_heap.cpp:1196-1203, 470-489 and 882-904. The ClientHeap constructor calls activateFaultMappedHeap, and its refreshMappings maps only segments [0, segmentCount) as they exist at open. With segmentCount == 1, the client ends up with a view at [B, B+S) and a placeholder at [B+S, B+4S).
3. The only other calls to refreshMappings are in SharedHeap::malloc (shared_heap.cpp:577, 585). The header-only RPC layer never calls it. In examples/vector_math, the client only reads server pointers returned by load_range and never mallocs from its ClientHeap.
4. The server grows in ascending order (growLocked, shared_heap.cpp:907-944). Its own mappings always start at the beginning of the remaining placeholder, so the server is fine.
5. On the client, a fault goes through the VEH (src/os/windows/fault_mapping.cpp:26) to resolveFaultAddress (src/heap/fault_mapping_registry.cpp:361-406). That function maps only the segment that faulted (lines 392-395), and claimSegmentMapping (lines 190-214) serializes per segment only.
6. mapMapping (src/os/windows/shared_memory.cpp:141-151) calls VirtualQuery(B+3S), which returns Allocatio

Verifier: confirmed (high): I could not refute the main failure scenario. I traced it from start to end, and every step either follows from the code or is documented Win32 behaviour.

1. **The window is one placeholder and is never pre-split.** VirtualAddressWindow::reserve/reserveAt call VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER) once for the whole range (src/os/windows/virtual_memory.cpp:35).

2. **The client maps only the segments that exist when it opens, in ascending order.** ClientHeap's constructor (src/heap/shared_heap.cpp:1196-1200) calls openExistingServerHeapAt, then activateFaultMappedHeap, then refreshMappings (shared_heap.cpp:470-488, 882-904). That maps segments [0, segmentCount) only. Each map splits the head of the remaining placeholder, which leaves the placeholder [B+cS, B+R), where c is segmentCount at open.
   - After that, refreshMappings runs only from malloc (shared_heap.cpp:577, 585). free, the RPC layer and the fault path never call it.

3. **Server growth does not notify the client.** growLocked (shared_heap.cpp:907-944) maps each new segment at B+count*S and sets record.bytes = segmentBytes (line 932).

4. **The fault path maps exactly the faulting segment.**
   - The VEH (src/os/windows/fault_mapping.cpp:18-34) calls resolveFaultAddress.
   - resolveFaultAddress (src/heap/fault_mapping_registry.cpp:376-401) does a CAS on that one segment only, then calls mapSharedMemoryAtNoThrow(name, S, base+index*S).

5. **mapMapping never splits off the head of a placeholder** (sr

## [confirmed] [high] The userfaultfd backend reserves the heap window as ordinary read-write private memory, so any unregistered or pre-populated part silently diverges from the shared heap
src/os/posix/virtual_memory_userfaultfd.cpp:15 (scope os)

reserve() and reserveAt() map the window PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, without MAP_NORESERVE (src/os/posix/virtual_memory_posix.hpp:25 and 45). The signal backend's PROT_NONE reservation and a Windows placeholder both fault on access. This window does not: touching a part that is neither mapped nor registered with userfaultfd silently reads zero pages and writes to process-private memory. Full coverage is not guaranteed. ClientHeap maps the segments that exist when openExistingServerHeapAt() runs refreshMappings() (src/heap/shared_heap.cpp:1200). The guard is created afterwards (line 1201) and registers only [base + segmentCount*segmentBytes, ...), using the segmentCount read at snapshot time (src/heap/fault_mapping_registry.cpp:437, src/os/linux/fault_mapping_userfaultfd.cpp:111-130). Segments the server creates between those two steps are neither mapped nor registered. Separately, in a process that calls mlockall(MCL_FUTURE), as the real-time setups targeted by the PI mutexes often do, the whole RW window is populated at mmap time. MISSING faults then never occur and lazy mapping never runs. The window is also counted as committed memory, so large reservations fail under strict or heuristic overcommit.

Failure scenario: The server grows from 1 to 2 segments while a client is constructing its ClientHeap. refreshMappings() maps segment 0, the guard snapshot sees segmentCount == 2 and registers from base+2S. The server then passes a pointer into segment 1. The client reads zeros and its writes never reach the server, with no fault and no error. The signal backend would fault and map the segment instead.

Suggested fix: Register every range this process has not actually mapped. Compute the ranges from the process's own segment and lazy-mapping state rather than the shared segmentCount, or register the whole window and let MAP_FIXED carve out the mapped parts. Refresh again after registering. Reserve with MAP_NORESERVE. Detect or document mlockall(MCL_FUTURE) as unsupported with this backend so the window fails closed.

Verifier: confirmed (medium): The root cause is real. The specific ClientHeap failure scenario in the report is not.

WHY THE REPORTED CLIENTHEAP RACE IS BLOCKED
- The ClientHeap constructor (src/heap/shared_heap.cpp:1199-1203) runs reserveAt, then openExistingServerHeapAt, which calls refreshMappings (:882-904) and maps segments [0,count1). It then creates FaultMappingGuard, which snapshots count2 (src/heap/fault_mapping_registry.cpp:437). Last it calls requireRawPointerHeapReady (:116-127).
- That last check calls supportsRawPointers() (:656-679). It reloads segmentCount (count3) and requires segments_[i] to be valid for every i < count3.
- segmentCount only grows: its only store is :942, plus the initial value at :840. A client never grows the heap (growLocked returns false when !ownsStorage_, :909-912), and nothing maps segments_ between :1200 and :1202.
- So if count2 > count1, then count3 > count1 and segments_[count1] is invalid. The constructor throws "client heap raw-pointer mapping failed", which fails closed. The client never receives the pointer into segment 1.

THE SAME DEFECT IS REACHABLE ELSEWHERE
1. Deterministic, through public headers, in the project's own test.
   - The fault server (tests/multiprocess_peer.cpp:570-597) creates the heap and writes 73 into segment 0, so segmentCount is 1.
   - The fault client (:615-650) calls VirtualAddressWindow::reserveAt, which gives a MAP_PRIVATE|MAP_ANONYMOUS read-write range on the uffd build (src/os/posix/virtual_memory_userfaultfd.cpp:21 and vir

Verifier: confirmed (medium): The defect is real, but the failure scenario the reporter chose is wrong.

REFUTED: the ClientHeap growth race fails closed.
- src/heap/shared_heap.cpp:1196-1203 runs these steps in order:
  1. reserveAt.
  2. openExistingServerHeapAt. This calls activateFaultMappedHeap and refreshMappings (:488), which map segments [0,c1), with c1 read at :888.
  3. FaultMappingGuard. Its snapshot reads c2 (src/heap/fault_mapping_registry.cpp:437).
  4. requireRawPointerHeapReady (:116-127). This calls supportsRawPointers (:656-679), which reads c3 (:662) and requires segments_[i].valid() for every i < c3.
- segmentCount is written only at :840 (initialization, before ready is published) and at :942 (count+1, under the heap lock), so it only grows. Read-read coherence on one atomic gives c1 <= c2 <= c3.
- If c2 > c1, segments_[c1].valid() is false (valid() is data_ != nullptr, src/os/shared_memory_common.cpp:186-189). ClientHeap then throws HeapError "client heap raw-pointer mapping failed". The scenario ends in an exception, not in silent zeros.
- ServerHeap has no concurrent grower, because only the owner grows the heap (:909).

CONFIRMED: the same root cause produces silent divergence on other paths.
- The window is reserved PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS (src/os/posix/virtual_memory_userfaultfd.cpp:15,21, via virtual_memory_posix.hpp:25,45). userfaultfd is the default Linux backend (CMakeLists.txt:5,42-43).
- The registered range starts at the shared segmentCount, not at

## [confirmed] [medium] prepareSharedInitializationState() can overwrite a concurrent creator's state with Empty
include/mpcabi/os/shared_initialization.hpp:88 (scope os)

The helper's comment says it ensures the state object exists 'without overwriting a concurrent owner'. It actually does a plain memcpy read of the word and, if it read 0, a placement-new that performs a plain store of 0. Between that read and that store, another process can CAS Empty->Initializing or publish Ready, and the store then puts the word back to Empty. Openers call this helper on objects a creator may still be initializing: ClientConnector::initializeIfNeeded (include/mpcabi/rpc/listener.hpp:538), the client side of SharedChannel (include/mpcabi/rpc/channel.hpp:223) and waitForExistingControlReady (src/heap/shared_heap.cpp:195). There are two consequences. (a) If the store lands after the creator's Ready, the word stays Empty for good and every opener times out; a listener in that state accepts no client until the server restarts. (b) With createOrOpen-based initialization (SharedHeap::createOrOpenAt, then initializeControl at shared_heap.cpp:813-815), a second process can win the Empty->Initializing CAS, and both run the creator path. initializeControl makes this worse: after winning the CAS it zeroes the whole control block (about 4 KiB), initState included, and only then rebuilds Initializing (shared_heap.cpp:824-827). That reopens the Empty window for the length of the memset.

Failure scenario: Two processes call SharedHeap::createOrOpenAt("h", ...) at the same time. B reads initState == 0 in prepare, A wins the CAS to Initializing, B's reconstruct stores 0, and B's CAS then succeeds. Both zero and initialize the control block and its mutex. One of them fails in createNewAt(segment 0) and publishes Failed, while the other believes the heap is Ready. In the default createNew flows the window is only a few instructions wide, so the listener case needs the opener to be descheduled at exactly that point. When it does happen, it cannot be recovered.

Suggested fix: Never store from prepare. Rely on zero-filled storage being a valid lock-free std::atomic<uint32_t> (static_assert is_always_lock_free) and drop the reconstruct, or read through an atomic load or atomic_ref. In initializeControl, zero everything except initState, or keep it Initializing throughout.

Verifier: confirmed (low): I could not refute the core defect. The race is real, and the shipped binaries contain it. Some secondary claims are wrong or overstated (listed at the end).

1. The helper does an unguarded check-then-store. include/mpcabi/os/shared_initialization.hpp:84-93 promises "without overwriting a concurrent owner". It actually does a memcpy read (line 88) and then, through reconstructSharedInitializationState (line 81), a placement-new that stores 0. There is no CAS and no lock around it. The MSVC Release build keeps the store:
   - build/windows-msvc/examples/vector_math/mpcabi_vector_math_remote_client.dir/Release/vector_math_remote.obj, ClientConnector::initializeIfNeeded: `cmpl $0x0,0x4(%rax); jne; movl $0x0,0x4(%rax)`
   - build/windows-msvc/mpcabi_heap.dir/Release/shared_heap.obj, waitForExistingControlReady: `cmpl $0x0,0x8(%rcx); jne; movl $0x0,0x8(%rcx)`
   - clang 18 at -O2 also keeps it in a test snippet.
   The creator publishes Ready with a plain store (lines 96-100 and 146-149). Nothing ever publishes Ready again: the only calls are listener.hpp:374, channel.hpp:251 and shared_heap.cpp:860. So if a stale 0 lands after Ready, it stays.

2. Listener path (consequence a) is reachable from public calls.
   - Listener::Listener runs createNew (listener.hpp:218), then prepare and the CAS (359-361), then Ready (374).
   - ClientConnector uses openExisting (530-533), which succeeds as soon as the object exists, and then runs prepare at 538.
   - Failure: the client reads 0 befo

## [confirmed] [medium] On Windows, SharedMemory never removes the object name when the owner is destroyed, contrary to the createNew/createOrOpen contract
src/os/windows/shared_memory.cpp:202 (scope os)

include/mpcabi/os/shared_memory.hpp:59-77 says the creating process 'owns the name and unlinks/removes it' when it is destroyed. The POSIX backend calls shm_unlink in close(). The Windows close() only unmaps the view, closes its own handle and clears unlinkOnClose_. A named section stays alive while any other process holds a handle, and every SharedMemory keeps its section handle open for its whole lifetime. So on Windows a restarted owner's createNew() for the same name throws 'shared memory object already exists' as long as any stale opener is alive. New openers can also attach to an orphaned object whose owner is gone; POSIX returns ENOENT in that case. Each Listener restarts session names at '.session.1' (include/mpcabi/rpc/listener.hpp:203, 633), so stale client sessions also collide with a restarted server's first sessions.

Failure scenario: On Windows, a supervisor restarts a server process that owns ServerHeap 'svc.heap' while a client still holds ClientHeap 'svc.heap' and will only drop it when it reconnects. The new ServerHeap calls createNew("svc.heap.heap.control"), gets ERROR_ALREADY_EXISTS, and the server cannot start until every client drops the heap. On Linux the old owner unlinked the names, so the same restart succeeds.

Suggested fix: Make object names unique per owner incarnation, for example with a nonce published through the listener or heap layout. Otherwise, document the Windows behaviour in the README limitations. In either case, make ownsName() and the header comments reflect that Windows cannot remove a name that other processes still hold.

Verifier: confirmed (medium): I could not refute it. I traced the path from public entry points and found no guard, per-incarnation nonce or documented limitation that covers it.

1. **What the header promises.** include/mpcabi/os/shared_memory.hpp:59-63, 71-77 and 92-97 say the creating owner "unlinks/removes" the name when it is destroyed. Line 111 says ownsName() means the handle "owns the named object lifetime".

2. **What Windows actually does on close.** SharedMemory::close() in src/os/windows/shared_memory.cpp:202-217 only unmaps the view, calls CloseHandle and resets unlinkOnClose_. That flag is set from `created` at :196-197 and is never acted on. By contrast, the POSIX close() calls shm_unlink at src/os/posix/shared_memory.cpp:212-216.

3. **Names are fixed and creation is strict.** On Windows the section name is always "Local\\" + name + "." + size (localName, :54-62). No PID or nonce is added; I grepped include/ and src/ and found none. In CreateNew mode (:103-114), CreateFileMappingA on a name that still exists returns ERROR_ALREADY_EXISTS, and the code throws "shared memory object already exists".

4. **Openers keep the name alive.** Every SharedMemory holds mappingHandle_ until close(). ClientHeap keeps the control section open through SharedHeap::controlMemory_ (src/heap/shared_heap.cpp:541-556). It keeps segment sections open through refreshMappings (:897-898). The fault registry's lazy mappings hold their section handles until the heap is unregistered (src/heap/fault_mapping_registry.cpp

## [confirmed] [medium] Base names are checked against the full 95-character OS limit and then get suffixes, so long endpoint and heap names fail later, as generic OS errors
include/mpcabi/rpc/listener.hpp:112 (scope os)

isValidObjectName() (include/mpcabi/os/name.hpp:25-45) accepts at most 95 characters. checkedEndpointName() and SharedHeap::createAtImpl() (src/heap/shared_heap.cpp:446) check the user's base name against that same limit. The objects actually created, however, are base + '.listener' (9 more characters), base + '.session.' + id (9 plus the digits of the id, listener.hpp:671-672), base + '.heap.control' (13 more) and base + '.heap.segment.' + i (14 plus digits). validateOpenArguments() or the SharedChannel check (include/mpcabi/rpc/channel.hpp:43) rejects these derived names later. Session ids only ever increase and are never reused. The failures surface as os::Error('invalid shared memory name'), which the C API maps to mpcabi_heap_status_os_error / mpcabi_error_os_error (src/heap/c_api.cpp:55-59). LastErrorCode::InvalidName, documented as mpcabi_error_invalid_name, is never set anywhere in the code.

Failure scenario: With an 85-character endpoint name, the Server starts and the first 9 clients connect. Session id 10 gives a 96-character channel name, SharedChannel throws, and startSession() rejects the slot. From then on, every connect for the rest of the server's life fails with 'listener session creation failed'. With 86 characters no session can ever be created. With 87-95 characters the Server constructor throws an OS error. mpcabi_heap_create() with an 83-95 character name returns mpcabi_heap_status_os_error rather than invalid_argument or invalid_name.

Suggested fix: Check base names against MaxObjectNameBytes minus the longest suffix each subsystem appends, counting up to 20 digits for session ids. Report the failure as InvalidArgument or InvalidName. Give os::Error a code, or add a dedicated invalid-name error, so callers can map it correctly.

Verifier: confirmed (medium): I traced every path on both platforms and found nothing that blocks the failures.

**The limit.** include/mpcabi/os/name.hpp:15,34: `isValidObjectName` accepts at most 95 characters (it rejects any name with a character at index 95). The check is applied twice: to the name the user passes in, and again to every name the library derives from it.
- Base names: rpc/listener.hpp:112 (`checkedEndpointName`, used by Server at remote.hpp:750, by Listener at :217 and by ClientConnector at :452) and src/heap/shared_heap.cpp:446.
- Derived names: src/os/windows/shared_memory.cpp:67-69 and src/os/posix/shared_memory.cpp:52-54 (`validateOpenArguments`, which throws `os::Error("invalid shared memory name")`), and rpc/channel.hpp:43-45 (throws `TransportError`).

**Server and session path.**
- Listener name is endpoint + ".listener" (listener.hpp:218, :351, 9 more characters). An endpoint of 87-95 characters passes `checkedEndpointName`, then `Listener` construction at remote.hpp:753 throws `os::Error`. By contrast, "invalid/name" throws `TransportError` (tests/test_negative.cpp:54).
- Session name is endpoint + ".session." + id (listener.hpp:671-672). The id comes from `nextSessionId.fetch_add` (:633). It starts at 1 (:203), is only ever set at initialization and is never reset or reused.
- The session name goes into a `MaxEndpointNameBytes = 128` buffer (rpc/limits.hpp), so the client-side `copyCheckedCString` never rejects it.
- On the server, `ServerSessionThread` (remote.hpp:621) buil

## [unverified] [low] ManualResetEvent move assignment leaks the native event
src/os/windows/event.cpp:46 (scope os)

The move-assignment operator is defaulted, so it only move-assigns the unique_ptr<Impl>. The old Impl is deleted through its trivial destructor. The cleanup (CloseHandle on Windows; pthread_cond_destroy and pthread_mutex_destroy on POSIX, src/os/posix/event.cpp:87) exists only in ~ManualResetEvent and never runs for the object being replaced. The class is public API (mpcabi/os/event.hpp, also aliased as mpcabi::thread::ManualResetEvent).

Failure scenario: Running mpcabi::os::ManualResetEvent a{false}; a = mpcabi::os::ManualResetEvent{true}; in a loop leaks one event HANDLE per assignment on Windows; the process handle count keeps growing.

Suggested fix: Write the move assignment explicitly: release the current native object with the same code the destructor uses, then take other.impl_. Alternatively, give Impl a destructor that owns the native cleanup.

## [unverified] [low] The signal backend's failure path builds strings and throws C++ exceptions inside the SIGSEGV handler
src/os/posix/shared_memory.cpp:234 (scope os)

mapSharedMemoryAtNoThrow() runs inside the SIGSEGV/SIGBUS handler (src/os/posix/fault_mapping.cpp:59, then src/heap/fault_mapping_registry.cpp:393). It is built on openDescriptor() and mapDescriptor(), whose error paths call throwSystemError() (std::string concatenation, std::strerror, a throw that allocates the exception) or throw Error{...}. mapSharedMemoryAtNoThrow() then catches the exception and returns an empty mapping. docs/fault-backends.md states 'The handler path still avoids C++ allocation and C++ locks.' The success path does avoid allocation, but every failure allocates and unwinds in signal context: segment already unlinked by its owner, EMFILE, size mismatch, mmap ENOMEM.

Failure scenario: The server destroys its heap, unlinking the segments, while a client thread dereferences a pointer into a segment it has not mapped yet. The handler's shm_open fails with ENOENT, and malloc, strerror and the exception runtime all run inside the signal handler. None of them is async-signal-safe; if the interrupted code was inside the allocator, the process deadlocks instead of crashing.

Suggested fix: Give the handler its own non-throwing open-and-map path that returns errno values and uses no std::string or exceptions. Build diagnostic messages only outside the handler.

## [unverified] [low] POSIX create/open does not size the object atomically: a concurrent opener can see it before ftruncate and fail with 'size mismatch'
src/os/posix/shared_memory.cpp:132 (scope os)

CreateNew and CreateOrOpen create the object with shm_open(O_CREAT | O_EXCL) and size it with a separate ftruncate() (lines 71-118). A concurrent openExisting() or createOrOpen() in another process can open the object in between. It then sees st_size == 0 from fstat and throws Error{"shared memory size mismatch"}. On Windows the section is created with its size in one step. This undoes the concurrent-creator handling that the shared_initialization helper provides (it waits up to 5 s for a creator in the Initializing state), for example in SharedHeap::createOrOpenAt. It also means a client connecting while the server starts can get a size-mismatch error instead of the usual not-found error.

Failure scenario: Two processes call SharedMemory::createOrOpen("x", 4096) at the same moment. A's O_EXCL create succeeds. B gets EEXIST, opens the object and runs fstat before A's ftruncate. B throws 'shared memory size mismatch', even though A sizes the object correctly microseconds later.

Suggested fix: On the opener paths, treat st_size == 0 (or any size smaller than requested while the creator may still be working) as 'not ready yet' and retry fstat until a bounded deadline. Alternatively, have the creator hold an advisory lock on the descriptor until ftruncate finishes, and have openers wait on that lock.

## [unverified] [high] POSIX: a client killed while waiting on the listener's shared condvar can permanently wedge the server's accept broadcasts (glibc 2.25-2.40)
src/thread/posix/shared_sync.cpp:240 (scope thread)

On POSIX, SharedConditionVariableRef is a raw process-shared pthread_cond_t (wait/waitUntil at lines 199-228, notifyOne/notifyAll at 230-244). In glibc's condvar from 2.25 up to the 2.41 rework, __pthread_cond_wait_common takes a group reference (atomic_fetch_add on __g_refs[g]) before it futex-waits, and drops it only after waking. pthread_cond_signal and pthread_cond_broadcast call __condvar_quiesce_and_switch_g1 when they need to switch groups. That function does an untimed futex_wait until every reference on the old G1 has been dropped. A waiter whose process dies while blocked never drops its reference.

mpcabi puts every connecting client on one shared condvar: ListenerState::acceptedCondition, waited on by ClientConnector::waitUntilAccepted (listener.hpp:587). The server broadcasts it while holding ListenerState::mutex in tryCompleteAccept (listener.hpp:288), rejectAccept (307) and requestStop (339).

The documented limitation (README:226, architecture.md:32) covers only a process that dies while holding a mutex. A waiter blocked in pthread_cond_timedwait holds no mutex. The Windows emulation tolerates waiter death: an inflated `waiters` count only causes spurious wake-ups.

Failure scenario: Linux with glibc 2.35 or 2.39 (Ubuntu 22.04/24.04, Debian 12, RHEL 9):
1. Start an Rpc::Server.
2. Client X calls Rpc::connect and is SIGKILLed while blocked in waitUntilAccepted, before its slot is accepted (for example a slow accept, or a supervisor killing it during the 10 s handshake). X's __g_refs reference leaks.
3. Client W1 connects. Its accept broadcast switches groups, so X's group becomes G1, and W1 wakes normally.
4. Client W2 connects. tryCompleteAccept calls notifyAll, so pthread_cond_broadcast must quiesce X's group. It blocks forever in futex_wait_simple while holding the listener mutex.
5. W2 cannot reacquire the mutex when its timed wait returns, so it hangs. Every later connect blocks in allocateSlot, where the mutex lock has no timeout. Listener::requestStop and ~Server block on the listener mutex, so server shutdown hangs.

Suggested fix: Do not share a pthread_cond_t among killable, untrusted peers. Two options:
- Implement the POSIX shared CV as a 32-bit sequence word plus FUTEX_WAIT/FUTEX_WAKE (no per-waiter state).
- Give each listener slot its own wake word or futex, so clients never wait on a common condvar.

At minimum, document the glibc version dependency (fixed when __g_refs was removed in glibc 2.41) next to the owner-death limitation.

## [unverified] [high] Windows: SharedPriorityMutexRef::lock() silently accepts WAIT_ABANDONED, so peers continue on half-updated shared state
src/thread/windows/shared_sync.cpp:130 (scope thread)

lock() treats WAIT_ABANDONED like WAIT_OBJECT_0. The same lock() is used to re-acquire the mutex inside SharedConditionVariableRef::waitFor (line 185). WAIT_ABANDONED means the previous owner thread or process died inside the critical section, so the protected shared-memory state may be inconsistent.

This contradicts two documented contracts:
- The header contract (shared_sync.hpp:133: "failures indicate broken invariants and terminate").
- The failure model in architecture.md:32: a heap or endpoint whose lock owner died "should be treated as failed".

On Windows the library neither fails nor exposes the event, so no caller or supervisor can react. On POSIX the same event hangs, which is documented. Also, because every Ref opens the named mutex transiently, if the dead process held the only open handles the object is destroyed and even this signal disappears.

Failure scenario: Client process A calls ClientHeap::free(p). SharedHeap::free takes control_->lock. In freeInSegment, coalesce() has already removed the next block from the free list and grown the current block. A is killed (TerminateProcess or a crash in another thread) before insertFreeBlock runs.

Server process B is blocked in SharedHeap::malloc on the same named mutex and gets WAIT_ABANDONED. lock() returns normally, and B allocates from free lists that no longer match the block headers: a block marked free but unlinked, or a merged region still linked. Both processes can then receive overlapping allocations, which is cross-process memory corruption.

The same applies to a peer killed inside SharedChannel::pushLocked or popLocked: head, tail and count become inconsistent, so torn or stale WireMessages are delivered.

Suggested fix: On WAIT_ABANDONED, mark the word as poisoned with a shared flag set before releasing, so later lock sites and their callers fail with TransportError or HeapError. Alternatively, terminate as the contract says.

Document the Windows behaviour next to the POSIX owner-death limitation.

## [unverified] [medium] POSIX timed waits silently use CLOCK_REALTIME: _POSIX_CLOCK_SELECTION is tested without including <unistd.h>
src/thread/posix/shared_sync.cpp:26 (scope thread)

Both `#if defined(CLOCK_MONOTONIC) && defined(_POSIX_CLOCK_SELECTION) ...` checks (line 26 for ConditionClock, line 133 for pthread_condattr_setclock) depend on a macro that glibc defines only in <bits/posix_opt.h>, which only <unistd.h> includes. This translation unit includes <cerrno>, <chrono>, <ctime>, <exception>, <pthread.h> and mpcabi headers, and none of them brings in <unistd.h>. I checked the libc++ and glibc headers used by the cross build. As far as I know, libstdc++ does not pull it in from these headers in C++17 mode either.

Result: ConditionClock is CLOCK_REALTIME and the condattr clock is never set. Evidence from the Linux cross-build objects:
- build/claude-linux-userfaultfd/CMakeFiles/mpcabi_thread.dir/src/thread/posix/shared_sync.cpp.o references pthread_condattr_setpshared and pthread_cond_timedwait, but has no pthread_condattr_setclock symbol and no "pthread_condattr_setclock(CLOCK_MONOTONIC) failed" string.
- The claude-linux-signal object is identical.

This breaks the guarantee in docs/architecture.md:16 ("timed waits are configured against CLOCK_MONOTONIC so wall-clock adjustments do not lengthen or shorten setup deadlines") and the header's "monotonic duration/deadline" contract (shared_sync.hpp:172-176, 208-214).

Failure scenario: A Linux client connects to a server that is slow to accept or stuck. ClientConnector::waitUntilAccepted calls acceptedCondition.waitUntil(deadline), which computes realtime_now + remaining.
- If NTP or an admin steps the wall clock back by 1 hour during the wait, pthread_cond_timedwait sleeps about 1 hour beyond the 10 s handshake budget.
- If the clock steps forward by more than the remaining budget, the wait returns ETIMEDOUT immediately and connect throws "listener connect timed out" early.

SharedEventRef::waitFor and waitUntil behave the same way.

Suggested fix: Add `#include <unistd.h>` before the checks, or key only on CLOCK_MONOTONIC and handle a runtime failure of pthread_condattr_setclock. Add an `#error` or static_assert for Linux so the monotonic branch cannot be compiled out silently. Add a test that reads back the clock with pthread_condattr_getclock.

## [unverified] [medium] SharedChannel::close() publishes closure and broadcasts without holding the queue mutex, so a waiter can miss it and sleep forever
include/mpcabi/rpc/channel.hpp:180 (scope thread)

This file is outside the thread-layer list, but the defect is about how both CV backends must be used. send() and receive() evaluate isClosedForSend/isClosedForReceive while holding queue.mutex, then block in notFull.wait or notEmpty.wait with no timeout.

close() (lines 174-183) stores the flag and calls notifyAllQueueWaiters (355-367) without taking the queue mutex. If the store and broadcast land between a waiter's predicate check and its registration in the CV, the broadcast finds no waiter and the waiter then blocks indefinitely:
- POSIX: the waiter has not yet entered pthread_cond_wait, which bumps __wseq before releasing the mutex.
- Windows: the waiter has not yet reached waiters.fetch_add in waitFor.

This contradicts synchronization.md:91-96 ("a producer blocked on a full queue wakes when the peer disappears"; "a receiver blocked on an empty queue wakes ...").

Failure scenario: More than queueCapacity client threads issue calls concurrently, so client thread T blocks in SharedChannel::send() on a full client-to-server queue. The server shuts down:
1. ~ServerSessionThread calls Runtime::requestStop(). Its trySend(Client, Stop) is refused because the queue is full.
2. The worker exits and is joined.
3. ~Runtime runs ~SharedChannel, which calls close(Server): it stores serverClosed=1 and calls notFull.notifyAll() without the mutex.
4. If T has just read serverClosed==0 under the mutex and not yet registered in the CV, the broadcast is lost and T blocks forever in send().

The window is narrow but the hang is permanent. The same pattern can leave a server worker blocked in send() when the client tears down. Requestop's Stop message targets the other queue, and trySend refuses once clientClosed is set, so the join in ~ServerSessionThread then hangs.

Suggested fix: In close(), for each queue: lock queue.mutex with SharedPriorityMutexGuard, store the flag (or at least lock and unlock after storing), and notify before releasing. lock() is noexcept, so this is safe in the noexcept destructor path.

## [unverified] [medium] Windows condition-variable emulation: notifyAll does not wake all current waiters, so an accepted client can stall until its handshake deadline
src/thread/windows/shared_sync.cpp:183 (scope thread)

waitFor() registers itself (waiters++), releases the mutex (line 183) and only then calls WaitForSingleObject (line 184). notifyAll() (lines 228-241) releases `waiters` semaphore tokens, and any thread that enters WaitForSingleObject can take them.

A thread woken by the broadcast may re-check its predicate, find it false, and re-wait before a registered-but-not-yet-blocked waiter reaches WaitForSingleObject. It then consumes that waiter's token. This is harmless when all waiters share one predicate, as with the per-queue CVs.

ListenerState::acceptedCondition, however, is shared by all connecting clients, each waiting on its own slot (listener.hpp:574-587). The header promises "Wakes all current waiters" (shared_sync.hpp:181), which pthread_cond_broadcast provides and this emulation does not.

Failure scenario: Clients A and B connect concurrently on Windows, and B is already blocked in waitUntilAccepted.
1. A registers in waitFor (waiters=2) and releases the mutex, but is preempted before WaitForSingleObject. A likely cause is the server accept thread, readied and boosted by A's ReleaseMutex.
2. The server runs tryCompleteAccept(A), and notifyAll calls ReleaseSemaphore(2). B is woken and one token remains.
3. B re-locks and sees its own slot still Requested. It re-enters waitFor, takes the leftover token immediately, re-checks, re-waits and blocks.
4. A reaches WaitForSingleObject with no token left and sleeps until its handshake deadline (10 s by default).

Only at the deadline does the sequence check report a notification, and A finally sees that it was accepted. Connects stall by up to the full handshake timeout under concurrent accepts.

Suggested fix: Make the emulation generation-based: each broadcast reserves releases for the waiters registered before it, and later waiters cannot consume them (for example a per-generation release count checked under the mutex before returning). Alternatively, give each listener slot its own named event so a client only waits on its own notification.

## [unverified] [medium] POSIX shared and local mutexes hard-require PI futexes: initialization fails without kernel PI support, and contended locks across PID namespaces block forever
src/thread/posix/shared_sync.cpp:92 (scope thread)

initializeSharedPriorityMutex (line 92) and LocalMutex() (src/thread/posix/local_mutex.cpp:31) always request PTHREAD_PRIO_INHERIT and throw if it fails. There is no fallback, although architecture.md:32 says PI is used "when the platform supports it". This causes two problems:

1. glibc's pthread_mutex_init returns ENOTSUP for PI mutexes when the kernel lacks PI futexes (its prio_inherit_missing probe: FUTEX_UNLOCK_PI returns ENOSYS, e.g. CONFIG_FUTEX_PI=n or WSL1). Every Runtime (three LocalMutex members), Listener, SharedChannel and heap construction then throws.

2. A PI futex word stores the owner's TID. A contended FUTEX_LOCK_PI resolves that TID in the caller's PID namespace (attach_to_pi_owner, then find_get_task_by_vpid). For peers in different PID namespaces that share /dev/shm, the lookup returns ESRCH, or it attaches to an unrelated task, after which unlock fails and lock()/unlock() calls std::terminate. On ESRCH, glibc's non-robust PI lock path waits forever.

Plain (non-PI) process-shared mutexes store no TID and have neither problem.

Failure scenario: The server runs in a container with its own PID namespace (docker --ipc=host without --pid=host, or bubblewrap --unshare-pid binding /dev/shm), and the client runs on the host. The first time the two sides contend on a queue mutex, for example a client send() while the server holds c2s.mutex in receive(), the waiter gets ESRCH and pthread_mutex_lock never returns. The session deadlocks.

On WSL1, constructing Rpc::Server or Remote throws SharedSyncError("pthread_mutex_init failed").

Suggested fix: If PI initialization returns ENOTSUP, fall back to PTHREAD_PRIO_NONE and report that through protocol(). Consider non-PI mutexes, or making PI opt-in, for cross-process words, and document the PID-namespace restriction.

## [unverified] [low] initializeSharedEvent is not idempotent: a late caller resets `signaled` with a plain store outside the event mutex
src/thread/posix/shared_sync.cpp:159 (scope thread)

initializeSharedPriorityMutex and initializeSharedConditionVariable implement the documented one-initializer protocol (synchronization.md:135-146): later callers just observe Initialized and return. initializeSharedEvent (POSIX lines 155-160, Windows lines 102-107) then writes word.signaled unconditionally, with a non-atomic store and without the event's mutex, even when this caller lost the race and the event is already live. That is a data race with set() and wait() in other processes, and it can erase a signal.

This is reachable only through the public thread API, since the library's own callers initialize under an outer creator role.

Failure scenario: 1. Process A calls initializeSharedEvent(w, "e", false), then SharedEventRef{w}.set().
2. Process B starts later and follows the same initialization protocol: initializeSharedEvent(w, "e", false). Both inner initializers return early, then `signaled = 0` runs.
3. Every later SharedEventRef{w}.wait() in any process blocks forever, although nobody called reset() after A's set().

Suggested fix: Write `signaled` only when this caller actually performed initialization. For example, have the inner initializers return whether they won, or give the event its own initialized marker and set `signaled` before publishing it. Perform the write under the event mutex.

## [disputed] [critical] refreshMappings/supportsRawPointers trust unvalidated segmentCount, causing OOB access on a corrupt or hostile control block
src/heap/shared_heap.cpp:889 (scope heap-core)

refreshMappings() reads count = control_->segmentCount (line 888) and loops `for (index=0; index<count; ++index)` (line 889), indexing both segments_ (a std::array of MaxHeapSegmentCount=32 os::SharedMemory objects) and control_->segments (array of 32) with the raw count, and at line 897 performs `segments_[index] = os::SharedMemory::openExistingAt(...)`. supportsRawPointers() (lines 662/667) has the same unbounded loop. The control block lives in peer-writable shared memory; segmentCount is never range-checked against MaxHeapSegmentCount on the open/validate path (openExistingServerHeapAt validates only magic, layoutVersion and fixedBaseAddress) nor before refreshMappings is re-run on every malloc (line 577). Notably checkInvariants() at line 722 DOES reject count > MaxHeapSegmentCount, so the required bound is known but omitted here.

Failure scenario: A client opens a server heap (or any process that can map the control shared-memory object by name - the trust boundary per SECURITY.md) whose segmentCount field holds a value > 32 (malicious peer write, or corruption). openExistingServerHeapAt() passes its magic/layout/base checks, then activateFaultMappedHeap()->refreshMappings() iterates index past 31. At index>=32, `segments_[index]` and `control_->segments[index]` read out of bounds, and `segments_[index] = openExistingAt(...)` writes a full os::SharedMemory object (192-byte name array plus pointers) past the end of the SharedHeap object (segments_ is its last member) -> heap/stack memory corruption. The same happens on the next malloc of an already-open heap if a peer corrupts segmentCount at runtime.

Suggested fix: Clamp the loop bound to MaxHeapSegmentCount in refreshMappings() and supportsRawPointers() (e.g. `const std::size_t count = std::min<std::size_t>(MaxHeapSegmentCount, control_->segmentCount.load(acquire));`), and reject segmentCount > MaxHeapSegmentCount during openExistingServerHeapAt()/createOrOpen validation, matching the bound already enforced in checkInvariants().

Verifier: confirmed (medium): I traced the code and the defect is real. Nothing on the open path or the malloc path limits segmentCount before it is used as an array index.

1. The unbounded index.
- src/heap/shared_heap.cpp:888-899: refreshMappings reads count from control_->segmentCount, which lives in shared memory. It then indexes two arrays with that count and no bound:
  - segments_[index], which is std::array<os::SharedMemory, MaxHeapSegmentCount=32> and the last member of SharedHeap (include/mpcabi/heap/shared_heap.hpp:186, include/mpcabi/heap/limits.hpp:16);
  - control_->segments[index], which is std::array<SegmentRecord,32> (include/mpcabi/heap/shared_structs.hpp:85).
- The loop never exits early. With segmentCount=33 and only segment 0 active (the layout of a normal one-segment heap), it always reaches index 32.
- src/heap/shared_heap.cpp:662-677: supportsRawPointers has the same loop, but it only reads, and it reaches index 32 only if segments 0-31 are all valid.

2. No guard on the way.
- fixedLayoutOfExistingServerHeap (lines 506-528) and openExistingServerHeapAt (lines 531-557) check only initState, magic, layoutVersion and fixedBaseAddress (lines 73-99, 193-217).
- registerFaultMappedHeap (src/heap/fault_mapping_registry.cpp:278-306) checks only fixedAddressRequired and fixedBaseAddress.
- activateFaultMappedHeap (line 488) then calls refreshMappings.
- The createOrOpenAt opener path (lines 102-113) compares reservedBytes, segmentBytes and maxSegments, never segmentCount.
- malloc (lines 

Verifier: refuted (none): Mechanically, the reporter is right that src/heap/shared_heap.cpp:888-899 (refreshMappings) and :662-677 (supportsRawPointers) loop to segmentCount without clamping to 32 (MaxHeapSegmentCount), and that `segments_` is the last member of SharedHeap (include/mpcabi/heap/shared_heap.hpp:186). The precondition, segmentCount > 32, cannot be reached through the library. It requires a process that is outside the documented trust model.

1) The bound is an invariant kept by every writer:
- segmentCount is written in only two places: shared_heap.cpp:840 (set to 0 during initialization) and :942 (set to count+1). Line 942 is reached only when count < control_->maxSegments (:921), under the heap lock.
- maxSegments is written only at :839, from a parameter that :784 has already checked is at most 32. Openers that pass different options are rejected at :107-108.
- Openers only read a fully published block. openExistingServerHeapAt waits for Ready plus the magic value (:193-217, :551). createOrOpenAt gets the Opener role only after the same Ready-plus-magic check (include/mpcabi/os/shared_initialization.hpp:108-128).
- A build with a different layout cannot open the block. On Windows the section name contains the byte size (src/os/windows/shared_memory.cpp:54-62). On POSIX the open requires an exact size match (src/os/posix/shared_memory.cpp:132-136).
- No grep hit in src, include, tests or examples writes segmentCount anywhere else; the two test writes (test_heap.cpp:422, test_heap_posix

## [confirmed] [high] Shared-heap payloads are under-aligned on Linux (DefaultAlignment=16 not honored)
src/heap/shared_heap.cpp:959 (scope heap-core)

initializeSegment() sets firstBlockOffset = alignUp(sizeof(SegmentHeader), DefaultAlignment) and the allocator returns payloadAfter(block) = &block + sizeof(BlockHeader). This aligns the block HEADER, not the payload. sizeof(SegmentHeader)=624 and sizeof(BlockHeader)=56 (verified by compiling the layout for both targets). On Linux x86-64 DefaultAlignment = alignof(max_align_t) = 16: firstBlockOffset = alignUp(624,16) = 624, so the first payload sits at segment offset 624+56 = 680, and since segment bases are page-aligned the absolute payload address is 680 mod 16 = 8 - only 8-byte aligned. Block headers being 56 bytes (a multiple of 8 but not 16) make payload alignment alternate 8/16 per block, so roughly half of all allocations (including the very first) are 8-aligned. This violates the allocator contract (allocator_algorithm.hpp RequiredAlignment = DefaultAlignment; src/heap/allocator_algorithm/README.md 'returned pointer is aligned to alignment'). On Windows alignof(max_align_t)=8 and 56 is a multiple of 8, so the defect is invisible there - which is why /W4 Windows tests pass while the (unrun) Linux build is affected.

Failure scenario: On Linux, mpcabi::heap::SharedHeapAllocator<T> with alignof(T)==16 (explicitly permitted: allocate() only rejects alignof(T) > DefaultAlignment) - e.g. a type containing __m128/long double, or std::vector of such - receives storage at a 16n+8 address. Aligned SIMD stores (movaps) fault with SIGSEGV; for other 16-aligned types it is silent undefined behavior. The first malloc() from any fresh segment (offset 680) is already misaligned, so this is hit in ordinary use.

Suggested fix: Compute firstBlockOffset (and each split point) so that the PAYLOAD is DefaultAlignment-aligned, e.g. firstBlockOffset = alignUp(sizeof(SegmentHeader) + sizeof(BlockHeader), DefaultAlignment) - sizeof(BlockHeader), and ensure sizeof(BlockHeader) is padded to a multiple of DefaultAlignment so subsequent blocks stay aligned; add a static_assert that (firstBlockOffset + sizeof(BlockHeader)) % DefaultAlignment == 0.

Verifier: confirmed (medium): I could not refute it. Every number in the report checks out, and no guard, invariant or documented limitation covers it.

1. Alignment target: include/mpcabi/heap/limits.hpp:37 sets DefaultAlignment = alignof(std::max_align_t). That is 16 on Linux x86-64 and aarch64. It is 8 on MSVC, because MSVC 14.44 <cstddef>:30 has `using max_align_t = double;`.

2. Struct sizes (include/mpcabi/heap/shared_structs.hpp):
   - SegmentHeader (lines 89-120) is 624 bytes: 44 bytes of fields, padding to 112, then a 512-byte freeListHeads array.
   - BlockHeader (lines 123-148) is 56 bytes: six uint64 and two uint32. Its alignment is 8, and 56 % 16 == 8.

3. Allocator arithmetic (src/heap/shared_heap.cpp):
   - Line 959: `firstBlockOffset = alignUp(sizeof(SegmentHeader), DefaultAlignment)` = alignUp(624, 16) = 624. This aligns the header, not the payload.
   - Line 574 rounds the requested size up to a multiple of 16.
   - Line 1063 places the next block at `blockOffset + sizeof(BlockHeader) + requestedBytes`, which is blockOffset + 8 (mod 16).
   - Line 1027 returns `detail::payloadAfter(*block)`, i.e. block + 56 (include/mpcabi/heap/detail/layout_access.hpp:61-64). Nothing re-aligns it.
   - malloc (lines 578-590), calloc (line 603) and mpcabi_heap_malloc/calloc (src/heap/c_api.cpp:258-270) all return that pointer unchanged.

4. Segment bases are page-aligned on Linux, so the absolute address has the same remainder mod 16 as the segment offset:
   - The window comes from mmap (src/os/posix/vi

Verifier: confirmed (medium): I could not refute it. I traced the code and checked it with the compiler. On Linux, every segment's first payload, and about half of all later payloads, is only 8-byte aligned, even though the library promises 16.

1. The promise. include/mpcabi/heap/limits.hpp:36-37 sets `DefaultAlignment = alignof(std::max_align_t)` and documents it as "Alignment used by the plain malloc-style API". include/mpcabi/heap/allocator_algorithm.hpp:55 sets `RequiredAlignment = DefaultAlignment`. src/heap/allocator_algorithm/README.md:69 and :87 say "returned pointer is aligned to alignment", where alignment is DefaultAlignment. The README's limitations section and docs/shared-heap.md say nothing that relaxes this.

2. The layout. SegmentHeader is declared at include/mpcabi/heap/shared_structs.hpp:89-120 and BlockHeader at :123-148. I checked the real headers with `-fsyntax-only` static_asserts:
   - zig/clang 21, `-target x86_64-linux-gnu` and `aarch64-linux-gnu`: sizeof(SegmentHeader)=624, sizeof(BlockHeader)=56, alignof(BlockHeader)=8, DefaultAlignment=16. `(firstBlockOffset + sizeof(BlockHeader)) % 16` gives 8.
   - clang 18, `--target=x86_64-pc-windows-msvc`: DefaultAlignment=8, and both alignment checks pass. Windows is not affected.

3. The code path.
   - src/heap/shared_heap.cpp:959 sets `firstBlockOffset = alignUp(624,16) = 624`, which aligns the block header, not the payload.
   - :977 places the first block at offset 624.
   - include/mpcabi/heap/detail/layout_access.hpp:61-64 `payloa

## [refuted] [medium] free() reads a block header below the payload before validating the boundary (OOB read, breaks documented defensive no-op)
src/heap/shared_heap.cpp:1039 (scope heap-core)

freeInSegment() computes block = blockBeforePayload(pointer) = (BlockHeader*)(pointer - sizeof(BlockHeader)) and its validation condition at line 1040 dereferences block->magic before any check that `pointer` lies at or beyond the first legal block boundary (base + firstBlockOffset + sizeof(BlockHeader)). free()/contains() only verify, via containsInSegment(), that the pointer is within [segmentBase, segmentBase+size). A pointer in the first sizeof(BlockHeader)=56 bytes of a segment therefore makes `block` point below the segment base. docs/synchronization.md states non-block payload addresses must be defensive no-ops, so this unchecked read contradicts the documented guarantee.

Failure scenario: A misbehaving peer hands back a raw heap pointer in the first 56 bytes of segment 0 (addresses [fixedBaseAddress, fixedBaseAddress+56)), which contains()/containsInSegment() accept. This is reachable directly in the shipped RPC pattern where a peer sends a raw int* that the server passes to heap.free (see tests/multiprocess_peer.cpp freeServerPair / checkAndRewritePair). freeInSegment then reads block->magic at pointer-56, which is below segment 0's base (i.e. below the reserved heap window) - an out-of-bounds read that faults when the preceding page is unmapped, crashing the receiving process instead of performing the promised no-op.

Suggested fix: Before reading the candidate header, validate that the pointer is a legal payload position: reject when offset = (bytePointer - segmentBase) < (header->firstBlockOffset + sizeof(BlockHeader)) or when the pointer is not sizeof(BlockHeader)-displaced from an aligned block start; only then read block->magic.

Verifier: refuted (none): Code observation is accurate: src/heap/shared_heap.cpp:1039-1041 reads block->magic at pointer-56 (include/mpcabi/heap/detail/layout_access.hpp:55-58; BlockHeader = 56 bytes, include/mpcabi/heap/shared_structs.hpp:123-148) before any lower-bound check. free() (shared_heap.cpp:612-628) and containsInSegment() (:1126-1136) only check [segBase, segBase+size). For a pointer in segment 0's first 56 bytes, the read lands below the reserved window. The window gets no guard prefix (src/os/windows/virtual_memory.cpp:35; src/os/posix/virtual_memory_posix.hpp:111/131). The fault resolver only handles [base, base+reservedBytes) (src/heap/fault_mapping_registry.cpp:122-125, 234), and the VEH passes anything else on (src/os/windows/fault_mapping.cpp:26-33). So the read may fault, depending on what is mapped below the window. For segments after 0, pointer-56 falls in the previous, mapped segment.

It is still not a defect, because the input is explicitly outside the contract:
(1) docs/shared-heap.md:63-67 ("Free contract"): "The pointer must be null or an exact live payload pointer previously returned by this heap. Interior pointers, foreign pointers, and double frees are outside the supported contract." mpcabi_heap_free "is not a validator"; contains is "only a coarse ownership check". src/heap/allocator_algorithm/README.md:142: invalid pointer input is undefined behavior. base+[0,56) is inside the SegmentHeader; the first payload is at base+680 (initializeSegment, shared_heap.cpp:959).
(2

## [refuted] [medium] findFreeBlock has no cycle/range guard; peer-corruptible free-list offsets cause OOB read or a lock-holding infinite loop
src/heap/shared_heap.cpp:340 (scope heap-core)

findFreeBlock() walks a segment free list with `while (current != 0U) { block = blockAt(base, current); ... current = block->nextFreeOffset; }` (lines 340-348). `current` is used as a segment offset with no range check (only a magic/free/size test that gates the return, not the traversal) and the walk has no visited bound. Segment memory, including freeListHeads and nextFreeOffset links, is mapped writable into every peer process. This is inconsistent with checkInvariants() (lines 739-765), which deliberately bounds its traversal by segment capacity and range-checks every offset. (The allocator README treats segment-metadata corruption as out-of-contract, but findFreeBlock already defends by checking block->magic, so the missing bound/cycle guard is a partial-hardening gap rather than a deliberate omission.)

Failure scenario: A malicious or buggy peer sets a free block's nextFreeOffset to its own offset (self-cycle) or to an out-of-range value while the block's payloadBytes is smaller than a pending request. The owner's next malloc() enters findFreeBlock under the process-shared heap control lock and either dereferences blockAt(base, current) far outside the segment (out-of-bounds read / crash) or spins forever following the cycle - hanging that process and, because the heap control lock is held, blocking heap malloc/free in every other participating process (denial of service).

Suggested fix: In findFreeBlock, bound the per-list walk by a maximum block count (as checkInvariants does) and reject current offsets where current + sizeof(BlockHeader) > segment size or current is not a valid aligned block offset, returning nullptr on violation.

Verifier: refuted (none): The mechanics are accurate. If a free-list link is corrupted, findFreeBlock (src/heap/shared_heap.cpp:339-348) follows it with no range or cycle check. But the reported failure only happens when allocator metadata has been corrupted by a heap participant, and that state is outside the documented contract and trust model. No doc claims the hot path survives it.

1) Participants are trusted co-owners of this metadata by design. They are not untrusted peers.
- ClientHeap::malloc and ClientHeap::free (shared_heap.cpp:1207-1222) run the same allocator code on the same segments, under the same shared lock (575-578, 618-627).
- Segments and the control block are mapped read-write in every participant: src/os/windows/shared_memory.cpp:92,104,127,151 (FILE_MAP_ALL_ACCESS / PAGE_READWRITE) and src/os/posix/shared_memory.cpp:72,81,148,157 (O_RDWR, mode 0600, PROT_READ|PROT_WRITE).
- SECURITY.md:3-5 says the library is "not an authentication or sandbox boundary" and that applications decide which processes may open the shared-memory names (also :25-26).
- The "offsets ... range-checked" bullet (SECURITY.md:19) is about wire and stack offsets. Those are checked in rpc/stack.hpp:459-467 (checkRange) and carried in rpc/wire.hpp:72,113,122,131.
- The next bullets (SECURITY.md:20-24) say raw heap pointers are deliberately not validated.

2) The docs place corruption out of contract.
- The allocator README states its preconditions: the segment must be maintained by this allocator and the calle

## [refuted] [critical] Peer-writable heap control block drives MAP_FIXED placement and unbounded segment indexing (reached from every C heap entry point)
src/heap/shared_heap.cpp:888 (scope c-api)

SharedHeap::refreshMappings is reached from mpcabi_heap_open_existing_server_heap (via activateFaultMappedHeap) and from every mpcabi_heap_malloc/calloc (shared_heap.cpp:577). It reads segmentCount, segments[i].active/name/bytes, segmentBytes and fixedBaseAddress live from the shared HeapControlBlock, which every participant maps read-write.

None of these values is range-checked:
- the loop index is not bounded by MaxHeapSegmentCount (32) or by maxSegments, yet it indexes the process-local std::array segments_ and control_->segments;
- record.bytes is never compared with segmentBytes;
- segmentAddress() (lines 870-879) is never checked against this process's reserved window. fixedBaseAddress is validated only once, at open; segmentBytes is never validated on the open path.

The address and size go to os::SharedMemory::openExistingAt, which on POSIX is mmap(..., MAP_SHARED | MAP_FIXED) (src/os/posix/shared_memory.cpp:156-157). MAP_FIXED silently replaces whatever is mapped at that address. supportsRawPointers (lines 662-677, reached by mpcabi_heap_supports_raw_pointers) has the same unbounded loop over segments_. SECURITY.md requires peer counts and offsets to be range-checked.

Failure scenario: POSIX. A misbehaving process that opened the same heap creates its own S-byte shm object named "evil.seg". In the control block it then writes segments[k] = {active=1, name="evil.seg", bytes=S}, segmentBytes = (T - fixedBaseAddress) / k (k = 1 with wraparound reaches any address), and segmentCount = k + 1. Here k is the victim's current segment count and T is a page-aligned address in the victim: its stack, heap or GOT.

The victim's next mpcabi_heap_malloc (server or client handle) calls refreshMappings, which calls openExistingAt("evil.seg", S, T). MAP_FIXED then replaces the victim's memory at T with attacker-controlled shared pages; initializeSegment may also zero S bytes there.

Windows variant: writing segmentCount = 1000 (plus active=1 in the tail of the control-block page) makes segments_[32..] index past the array inside the heap-allocated mpcabi_heap_handle. The move-assignment then calls close() on garbage memory (UnmapViewOfFile/CloseHandle or munmap/close/shm_unlink on garbage values).

Suggested fix: At open, snapshot and validate the layout into the process-local SharedHeap: segmentBytes, maxSegments <= MaxHeapSegmentCount, reservedBytes <= the window size, base == window base. In refreshMappings, supportsRawPointers and growLocked:
- clamp the count to min(snapshot.maxSegments, MaxHeapSegmentCount);
- require record.bytes == snapshot.segmentBytes;
- build the segment name locally from the heap name and the index instead of using record.name;
- check that base + index*segmentBytes .. +bytes lies inside the reserved window before calling MAP_FIXED.

Verifier: refuted (none): The code really is missing these checks, but the scenario needs a heap participant that misbehaves, and the shared-heap design already trusts every participant. So this is not a vulnerability the library is supposed to defend against.

1. The missing checks are real.
- refreshMappings (src/heap/shared_heap.cpp:888-901) loops up to the live control_->segmentCount without clamping to MaxHeapSegmentCount. It indexes segments_ and control_->segments, and passes record.name, record.bytes and segmentAddress(index) to openExistingAt.
- segmentAddress (870-879) uses the live segmentBytes and fixedBaseAddress.
- supportsRawPointers (662-677) has the same unbounded loop.
- The opener path validates only the layout version and the fixed base (551-553).
- POSIX maps with MAP_FIXED (src/os/posix/shared_memory.cpp:156-157).

2. No correct participant can trigger it.
- The only writer of segmentCount is growLocked (921-942). It runs under the heap lock and stops at count >= maxSegments.
- maxSegments is limited to 1..MaxHeapSegmentCount at creation (784).
- So segmentCount <= 32 always holds, and segments are always written at base + i*segmentBytes inside the reserved window. Reaching the bug requires another process to write garbage into shared memory.

3. Heap participants are trusted by design.
- Every opener must map the control block and the segments read-write: O_RDWR plus PROT_WRITE (posix/shared_memory.cpp:81, 148), FILE_MAP_ALL_ACCESS on Windows (windows/shared_memory.cpp:92, 127).

Verifier: refuted (none): The code mechanics in the report are accurate. The failure scenario is not. It only happens if a heap participant writes the shared control block outside the protocol, and the documented design and the whole implementation treat such a participant as trusted. That participant also gains nothing it does not already have.

1. **The mechanics are real.**
   - In refreshMappings (src/heap/shared_heap.cpp:888-903), the loop bound comes from the shared segmentCount. It indexes `std::array<os::SharedMemory,32> segments_` (include/mpcabi/heap/shared_heap.hpp:186) and `control_->segments` (include/mpcabi/heap/shared_structs.hpp:85) with no clamp.
   - segmentAddress (shared_heap.cpp:870-879) reads segmentBytes and fixedBaseAddress live.
   - On POSIX, openExistingAt ends in `mmap(..., MAP_SHARED|MAP_FIXED)` with no window check (src/os/posix/shared_memory.cpp:156-157).

2. **Peers that follow the protocol cannot produce that state.**
   - Only the owner writes segmentCount and segments[]. growLocked returns early unless ownsStorage_ (shared_heap.cpp:909-912) and stores records and the count at :930-942.
   - Growth is bounded by `count < maxSegments` and `(count+1)*segmentBytes <= reservedBytes` (:921-925).
   - Creation requires maxSegments <= MaxHeapSegmentCount (:784-787).
   - segmentBytes and fixedBaseAddress are written once, at init (:835-836).
   - Records are published with a release store (:938-942) and read with an acquire load (:888, :894).
   - A layout from a different b

## [confirmed] [high] C heap handles never install the fault-mapping backend, so raw pointers into later segments crash or silently read zero pages
src/heap/c_api.cpp:18 (scope c-api)

struct mpcabi_heap_handle holds only a VirtualAddressWindow and a SharedHeap. ServerHeap and ClientHeap (src/heap/shared_heap.cpp:1149-1157 and 1196-1204) construct a FaultMappingGuard and call requireRawPointerHeapReady. mpcabi_heap_create, mpcabi_heap_create_at, mpcabi_heap_open_existing_server_heap and mpcabi_heap_open_existing_server_heap_at do neither.

The Windows VEH (src/os/windows/fault_mapping.cpp:53-55), the userfaultfd registration (src/os/linux/fault_mapping_userfaultfd.cpp:248-289) and the POSIX signal handlers are installed only by FaultMappingGuard. There is no C function that installs one. So a C client maps only the segments that exist at open time (refreshMappings inside activateFaultMappedHeap). Segments the server creates later are never resolved when touched.

This contradicts docs/shared-heap.md:22: "Initialization fails if the published heap window cannot be ... attached to the fault backend". The C API also succeeds when the backend is unavailable, for example userfaultfd denied by vm.unprivileged_userfaultfd. Even so, mpcabi_heap_supports_raw_pointers returns 1. tests/test_heap.cpp:167-177 encodes this: it expects 1 unconditionally, while ServerHeapRejectsUnavailableFaultBackend expects the C++ owner to fail.

The C open paths have no successful test at all.

Failure scenario: 1. Server process: mpcabi_heap_create("svc.heap", 65536, 16384, 4, &s). Only segment 0 exists.
2. Client process: mpcabi_heap_open_existing_server_heap("svc.heap", &c) returns ok, and mpcabi_heap_supports_raw_pointers(c) == 1.
3. The server calls mpcabi_heap_malloc(s, 10000) twice. The second block cannot fit in segment 0's remaining payload, so it lives in segment 1, created after the client opened. The server writes data there and sends the pointer to the client.
4. The client dereferences it:
- Windows: access violation on the PAGE_NOACCESS placeholder, no handler, process crash.
- Linux signal backend: SIGSEGV on the PROT_NONE window.
- Linux default userfaultfd backend: the window is MAP_PRIVATE|MAP_ANONYMOUS with PROT_READ|PROT_WRITE (src/os/posix/virtual_memory_userfaultfd.cpp:15,21) and is not registered with any userfaultfd. Reads silently return zeros, and writes land in private memory the server never sees. A later client mpcabi_heap_malloc then maps the real segment over it with MAP_FIXED, discarding those writes.

Suggested fix: Build the C handle on ServerHeap/ClientHeap, or add a FaultMappingGuard member constructed after the heap is created or opened. Declare it after the heap so it is destroyed first. Fail creation/open with a status and last error when !guard.installed() or !heap.supportsRawPointers(), as requireRawPointerHeapReady does. Add a multiprocess C-API test where the server grows the heap after the client opened it.

Verifier: confirmed (high): I could not refute it. I traced the code on every platform and the failure path holds.

1. **The C handle never installs a backend.**
   - `src/heap/c_api.cpp:18-25`: `mpcabi_heap_handle` holds only a `VirtualAddressWindow` and a `SharedHeap`.
   - The create paths (`c_api.cpp:169-174`, `191-197`) and open paths (`212-219`, `235-247`) reserve the window, call `SharedHeap::createNewAt` or `openExistingServerHeapAt`, and store the handle. There is no `FaultMappingGuard` and no `requireRawPointerHeapReady`.
   - The C++ RAII types do both: `src/heap/shared_heap.cpp:1154-1156` and `1201-1203`.

2. **Opening a heap only fills the registry and maps the current segments.**
   - `SharedHeap::activateFaultMappedHeap` (`shared_heap.cpp:470-489`) calls `registerFaultMappedHeap`, which only fills a process-local registry slot (`fault_mapping_registry.cpp:278-306`). It then calls `refreshMappings`, which maps only segments with index < `segmentCount` (`shared_heap.cpp:888-903`).

3. **Only `FaultMappingGuard` installs a handler.** A grep for `AddVectoredExceptionHandler`, `sigaction(` and `__NR_userfaultfd` finds them only in the guard constructors:
   - Windows: `src/os/windows/fault_mapping.cpp:53-55`
   - POSIX signal: `src/os/posix/fault_mapping.cpp:110-136`
   - userfaultfd: `src/os/linux/fault_mapping_userfaultfd.cpp:248-289` and `314`

   Nothing in the RPC layer constructs a guard. `c_api.h` and `c_api/error.h` export no function that installs one or refreshes mappings. So a C cal

Verifier: confirmed (high): I could not refute it. I traced the whole path and found nothing in the code or docs that prevents the failure.

1. The C handle has no fault handler. `src/heap/c_api.cpp:18-25` defines `mpcabi_heap_handle` as only {VirtualAddressWindow, SharedHeap}. The four create/open entry points (`c_api.cpp:157-248`) call `SharedHeap::createNewAt` or `openExistingServerHeapAt` and then `storeNewHandle`. None of them builds a FaultMappingGuard or checks that a backend exists. The C++ wrappers do both: `ServerHeap` at `src/heap/shared_heap.cpp:1149-1157` and `ClientHeap` at `1196-1204`, via `requireRawPointerHeapReady` (`116-127`).

2. Nothing else installs a handler. A search for AddVectoredExceptionHandler, sigaction and UFFDIO_REGISTER finds them only inside the FaultMappingGuard constructors:
   - Windows VEH: `src/os/windows/fault_mapping.cpp:53-56`
   - Linux userfaultfd: `src/os/linux/fault_mapping_userfaultfd.cpp:248-289` and `314`
   - POSIX signal: `src/os/posix/fault_mapping.cpp:110-136`

   The RPC headers never create a guard, and `include/mpcabi/heap/c_api.h` has no function that installs one. A C or FFI caller therefore cannot get a backend at all.

3. A client handle never maps later segments when a pointer is touched.
   - `openExistingServerHeapAt` (`shared_heap.cpp:531-557`) calls `activateFaultMappedHeap` (`470-489`), and its `refreshMappings` (`882-904`) maps only segments with index below `segmentCount` at that moment.
   - After that, `refreshMappings` runs only insi

## [confirmed] [medium] mpcabi_heap_free silently ignores pointers in segments this handle has not refreshed, and reports success
src/heap/shared_heap.cpp:620 (scope c-api)

SharedHeap::free searches only segments_, the handle's own mappings. It never calls refreshMappings; only malloc does (line 577). A pointer allocated by the owner in a segment created after this handle last refreshed (at open or at its last malloc) fails containsInSegment for every index, so free returns without freeing anything.

mpcabi_heap_free then calls clearLastError (src/heap/c_api.cpp:279), so the C caller sees success. mpcabi_heap_contains also returns 0 for that valid heap pointer.

docs/shared-heap.md:36 makes any exact live payload pointer returned by this heap valid input to free. ClientHeap has the same behaviour: its VEH maps such segments lazily into the fault registry, not into segments_.

Failure scenario: 1. Server: mpcabi_heap_create("svc.heap", 65536, 16384, 4, &s). Client: mpcabi_heap_open_existing_server_heap("svc.heap", &c).
2. The server allocates two 10000-byte blocks; the second goes into the new segment 1. It hands that pointer to the client, whose contract is to release it.
3. The client calls mpcabi_heap_free(c, p) without an intervening malloc. Nothing is freed, and mpcabi_last_error_code() == mpcabi_error_none.

A consumer client that never allocates leaks every block in segments >= 1. Eventually the server's mallocs fail with mpcabi_heap_status_exhausted.

Suggested fix: Under the heap lock in free, compute index = (p - fixedBase) / segmentBytes. If that segment is active but absent from segments_, map it first with a noexcept mapping helper (or refresh just that index), then free. If the pointer cannot be resolved, report the failure through last error instead of clearing it.

Verifier: confirmed (medium): I could not refute it. The code path is deterministic and matches the report on every platform.

1. `free` checks only this handle's mappings. `SharedHeap::free` (src/heap/shared_heap.cpp:612-628) takes the heap lock and loops `containsInSegment(index, p)`. That function (shared_heap.cpp:1126-1136) returns false unless `segments_[index].valid()`. With no match, `free` returns without doing anything. `free` never calls `refreshMappings`, and neither does `contains` (688-702).

2. Nothing else fills `segments_` for a non-owner. Only two places write it:
   - `refreshMappings` (882-904), called from `activateFaultMappedHeap` (488, at open) and from `malloc` (577, 585).
   - `growLocked` (940), which returns false for non-owners (909-912).

   All three fault backends call `resolveFaultAddress`: Windows VEH (src/os/windows/fault_mapping.cpp:26), userfaultfd (src/os/linux/fault_mapping_userfaultfd.cpp `handleUserFaultMessage`) and the POSIX signal handler (src/os/posix/fault_mapping.cpp). It stores the lazy view in the process-global registry `slot.lazyMappings[index]` (src/heap/fault_mapping_registry.cpp:393-403), never in `SharedHeap::segments_`. So `ClientHeap` behaves the same way.

3. The C API reports no error. `mpcabi_heap_free` calls `clearLastError` unconditionally (src/heap/c_api.cpp:274-280).

4. The scenario's numbers hold. `SegmentHeader` is 624 bytes and `BlockHeader` is 56 bytes, so segment 0 has 15704 payload bytes.
   - The first 10000-byte block splits segment 0 

## [confirmed] [medium] Heap C API never produces mpcabi_error_timeout or mpcabi_error_invalid_name, the codes documented for exactly these failures
src/heap/c_api.cpp:46 (scope c-api)

HeapErrorCode (include/mpcabi/heap/error.hpp:15-31) has no timeout or name category, and statusFromHeapError maps by category only.

- Timeouts: waitForExistingControlReady (src/heap/shared_heap.cpp:210-214) is the initialization wait reachable from the C open functions. On timeout it throws HeapError{RuntimeError, "timeout while waiting for shared heap initialization"}, so the C caller gets mpcabi_heap_status_error with mpcabi_error_runtime_error.
- Overwriting: where a lower layer does record Timeout (include/mpcabi/os/shared_initialization.hpp:137-139 sets LastErrorCode::Timeout and then throws std::runtime_error), the catch-all at c_api.cpp:99-101 overwrites it with RuntimeError.
- Invalid names: these throw HeapError{InvalidArgument} (shared_heap.cpp:446-449, 508-511, 533-536). LastErrorCode::InvalidName is assigned nowhere in the tree.

include/mpcabi/c_api/error.h:26-30 defines mpcabi_error_timeout as "An initialization ... wait timed out" and mpcabi_error_invalid_name as "A shared-memory or OS object name is invalid".

Failure scenario: POSIX: a server crashes, or is stopped, after shm_open of "svc.heap.heap.control" but before publishing Ready, so the state stays Initializing and the object is not unlinked. The client calls mpcabi_heap_open_existing_server_heap("svc.heap", &h). It blocks about 5 s and returns mpcabi_heap_status_error with mpcabi_last_error_code() == mpcabi_error_runtime_error. A C caller that retries on mpcabi_error_timeout never retries.

mpcabi_heap_create("bad/name", ...) reports mpcabi_error_invalid_argument, never mpcabi_error_invalid_name.

Suggested fix: Add Timeout and InvalidName categories to HeapErrorCode, use them at the throw sites, and map them to LastErrorCode::Timeout/InvalidName in statusFromHeapError. Do not overwrite an already-recorded Timeout. Otherwise, document that the heap API never returns these codes.

Verifier: confirmed (low): I could not refute the finding. I traced both paths and they behave as reported.

TIMEOUT PATH (both platforms)
1. `mpcabi_heap_open_existing_server_heap` (src/heap/c_api.cpp:212-214) and the `_at` variant (c_api.cpp:236-237) call `SharedHeap::fixedLayoutOfExistingServerHeap` (src/heap/shared_heap.cpp:506-522). That function calls `waitForExistingControlReady` (shared_heap.cpp:193-216). The call is outside the try block at 513-520, so nothing on the way wraps the exception. `openExistingServerHeapAt` (shared_heap.cpp:551) waits the same way.
2. After 5000 ms (include/mpcabi/os/shared_initialization.hpp:48, steady_clock deadline in include/mpcabi/detail/deadline.hpp:17-27), the wait throws `HeapError{HeapErrorCode::RuntimeError, "timeout while waiting for shared heap initialization"}` (shared_heap.cpp:210-213).
3. `runHeapStatusApi` catches it (c_api.cpp:91-93). `statusFromHeapError` (c_api.cpp:46-48) stores `LastErrorCode::RuntimeError` and returns `mpcabi_heap_status_error`, which src/c_api/error.cpp:31-32 turns into `mpcabi_error_runtime_error`.
4. `HeapErrorCode` (include/mpcabi/heap/error.hpp:15-31) has no timeout or name category, so no heap throw site can produce either code.

The timeout is reachable:
- POSIX: createNew is shm_open(O_CREAT|O_EXCL) followed by ftruncate (src/os/posix/shared_memory.cpp:69-77, 109-119). openExisting only checks that the size matches (122-136). If the server is killed after ftruncate and before `publishSharedInitializationReady` (shared_he

## [confirmed] [medium] mpcabi_heap_free can std::terminate on Windows: noexcept SharedHeap::free constructs a throwing mutex reference
src/heap/shared_heap.cpp:618 (scope c-api)

SharedHeap::free is declared noexcept but constructs thread::SharedPriorityMutexRef. On Windows that constructor calls CreateMutexA(word.name) and throws SharedSyncError on failure (src/thread/windows/shared_sync.cpp:109-117). A throw inside a noexcept function calls std::terminate, so mpcabi_heap_free (src/heap/c_api.cpp:278) aborts the process instead of recording a last error.

The same failure inside malloc is caught by runHeapStatusApi/runHeapPointerApi and reported as runtime_error, so the two C calls behave differently.

Two things make this reachable:
- The mutex name is stored in the peer-writable control block.
- Every malloc/free opens and closes its own handle, so when no call is in progress the kernel mutex does not exist and its name can be taken by an object of another type.

Failure scenario: Server and client have "svc.heap" open, and no malloc/free is currently running. Any process in the same session calls CreateEventA(NULL, TRUE, FALSE, "svc.heap.heap.lock"); alternatively, a peer writes a backslash into control->lock.name.

The next mpcabi_heap_malloc returns NULL with mpcabi_error_runtime_error. The next mpcabi_heap_free(h, p) fails in CreateMutexA (ERROR_INVALID_HANDLE), throws SharedSyncError inside a noexcept function, and std::terminate kills the process.

Suggested fix: Keep one mutex handle per process-local SharedHeap, opened at create/open where failures are reportable. Alternatively, catch the construction failure inside free and surface it, for example with a bool result that mpcabi_heap_free turns into setLastError. Do not throw from code reachable from noexcept C entry points.

Verifier: confirmed (low): Code path traced from the C entry point (nothing was built or run, per the read-only rules):
- src/heap/c_api.cpp:274-285: mpcabi_heap_free (noexcept) calls handle->heap.free(pointer) with no try/catch. By contrast, mpcabi_heap_malloc (c_api.cpp:258-263) goes through runHeapPointerApi (c_api.cpp:112-145). That wrapper catches std::exception and records LastErrorCode::RuntimeError, which maps to mpcabi_error_runtime_error (src/c_api/error.cpp:31-32).
- src/heap/shared_heap.cpp:612-619: SharedHeap::free is noexcept. The only guards are pointer==nullptr and control_==nullptr (line 614). It then constructs thread::SharedPriorityMutexRef lock{control_->lock} (line 618) before checking whether the pointer belongs to the heap.
- include/mpcabi/thread/shared_sync.hpp:125: that constructor is not noexcept. On Windows (src/thread/windows/shared_sync.cpp:109-117) it calls CreateMutexA(nullptr, FALSE, word.name.data()) and throws SharedSyncError (a std::runtime_error, shared_sync.hpp:31) when the result is NULL. An exception leaving a noexcept function calls std::terminate.
- On POSIX the constructor does nothing (src/thread/posix/shared_sync.cpp:162), so Linux is not affected. The defect is Windows-only, as reported.

Why the name is free in the steady state:
- Every mutex handle is opened per call: malloc at shared_heap.cpp:575, free at :618, and initializeControl at :853 (scoped to the try block). ~SharedPriorityMutexRef closes it (windows/shared_sync.cpp:119-125).
- SharedHeap has no

## [unverified] [low] Caller argument errors surface as mpcabi_heap_status_os_error (window reserved before validation; heap-name limit ignores derived suffixes)
src/heap/c_api.cpp:170 (scope c-api)

mpcabi_heap_create reserves the address window (c_api.cpp:170) before SharedHeap::validateCreateParameters runs. Sizes the heap would reject as InvalidArgument therefore reach the OS first. reserved_bytes == 0 makes mmap fail with EINVAL (VirtualAlloc2 also rejects a zero size), and the call returns mpcabi_heap_status_os_error / mpcabi_error_os_error instead of invalid_argument.

createAtImpl validates the heap name against the 95-character object-name limit (src/heap/shared_heap.cpp:446). But the derived names add ".heap.control" (13 characters) and ".heap.segment.N" (15-16 characters), and validateOpenArguments re-checks them against the same limit:
- names of 83-95 characters fail at the control object;
- names of 81-82 characters fail at the initial segment;
- both report os_error "invalid shared memory name";
- an 80-character name creates fine, but every growth past segment 9 throws, so mpcabi_heap_malloc returns NULL with mpcabi_error_os_error instead of mpcabi_error_exhausted.

Failure scenario: mpcabi_heap_create("h", 0, 4096, 1, &h) returns mpcabi_heap_status_os_error with message "mmap reserve failed: Invalid argument". The C++ validation for the same input would say "segment size is too small" (InvalidArgument).

mpcabi_heap_create(<a valid 90-character name>, 65536, 16384, 4, &h) returns mpcabi_heap_status_os_error with message "invalid shared memory name".

Suggested fix: Run validateCreateParameters, and a name-length check that accounts for the longest derived suffix (maximum heap name 95 - 16 = 79 characters), before reserving the window. Report these failures as invalid_argument or invalid_name.

## [unverified] [low] C ABI contract test cannot detect C incompatibility and its opacity assertion is vacuous
tests/test_c_abi_contract.cpp:74 (scope c-api)

static_assert(std::is_pointer<mpcabi_heap_handle*>::value, ...) is true for any type, so it does not check that mpcabi_heap_handle stays an incomplete (opaque) type in the public header.

The suite is built only as C++ (tests/CMakeLists.txt:64), even though the project enables C. All of its checks are unevaluated decltype/static_assert expressions, and the single runtime test only compares enum constants. So the suite never compiles the "stable C headers" (README.md:18) as C and never references the C entry points.

I syntax-checked both headers with clang -std=c99/c11/c17 -pedantic and they compile cleanly today; only C89 rejects the // comments.

Failure scenario: Someone edits include/mpcabi/heap/c_api.h to use bool, nullptr, enum class, a default argument or a C++ include, or exposes the struct definition, or deletes one definition from src/heap/c_api.cpp. mpcabi_c_abi_contract_tests still passes, and C consumers break.

Suggested fix: Add a .c test source compiled with -std=c99 -pedantic -Werror (/TC on MSVC). It should include both headers, take the address of every function, and be linked into the contract test. Replace the tautology with an incompleteness check, for example SFINAE on sizeof(mpcabi_heap_handle) failing.

## [confirmed] [high] The userfaultfd guard skips segments it wrongly assumes are mapped, so accesses there silently read and write private zero pages
src/heap/fault_mapping_registry.cpp:437 (scope fault-mapping)

snapshotFaultMappedHeapWindows fills FaultMappedHeapWindow::mappedSegments from control->segmentCount. That is the number of segments the owner has created in the shared control block, not the number this process has mapped. The header documents the field as 'segments already mapped by the owning heap handle', and the registry's own externallyMapped[] flags hold the real value. registerWindow (src/os/linux/fault_mapping_userfaultfd.cpp:103-129) then registers only [base + segmentCount*segmentBytes, end). The userfaultfd build reserves the window as ordinary PROT_READ|PROT_WRITE private anonymous memory (src/os/posix/virtual_memory_userfaultfd.cpp:15,21). Any segment below segmentCount that this process has not mapped therefore never faults. Its first access gets a private zero-filled page, with no error. The same silent-zero behaviour applies to every other gap in userfaultfd coverage, for example C API handles, which never create a guard.

Failure scenario: 1) The project's own MultiprocessFaultMapping.MapsCommittedHeapSegmentOnFault test (tests/multiprocess_peer.cpp:599-659; described in docs/testing.md:60). The client registers the heap without mapping segment 0. The snapshot reports mappedSegments=1, so the guard registers only [base+16384, base+65536). `*pointer` (in segment 0) reads 0 instead of 73, and the test fails on the default Linux backend. 2) Normal use: the ClientHeap constructor maps segments [0,n) in refreshMappings. If the server grows to n+1 before `faultMapping_ = FaultMappingGuard{}` takes its snapshot, segment n is neither mapped nor registered. Server pointers into it read zeros, and client writes go to private pages. A later client malloc then MAP_FIXEDs the real segment over those pages, discarding the writes.

Suggested fix: Report the segments this process has actually mapped: the leading run with externallyMapped or lazyState==Mapped set in the slot, not segmentCount. Register every other segment range. If coverage cannot be established, fail closed: never leave a range both unmapped and unregistered in a readable/writable reservation.

Verifier: confirmed (medium): The root cause is real, and the reporter's first scenario (the project's own test) is reachable and deterministic. The second scenario (the ClientHeap race) fails closed, so I lowered the severity from high to medium.

Root cause:
- src/heap/fault_mapping_registry.cpp:433-437 fills mappedSegments from control->segmentCount. That is the number of segments the owner has created, not the number this process has mapped.
- The registry already tracks the real per-segment state in externallyMapped[] and lazyState[] (lines 68-72, set at 319 and 403). probeRegisteredHeap uses those flags (260-265), so the registry contradicts itself.
- include/mpcabi/heap/fault_mapping.hpp:54 documents the field as "leading segments already mapped by the owning heap handle".
- src/os/linux/fault_mapping_userfaultfd.cpp:103-131 registers only [base + mappedSegments*segmentBytes, end).
- The userfaultfd build reserves the window as PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS (src/os/posix/virtual_memory_userfaultfd.cpp:15,21; virtual_memory_posix.hpp:25,45). Any range that is neither mapped nor registered is therefore ordinary zero-fill memory and never faults. The signal backend reserves PROT_NONE (virtual_memory_signal.cpp:15,21), so the same gap faults there.
- userfaultfd is the default Linux backend (CMakeLists.txt:5).

Scenario 1, traced:
1. The server creates segment 0, so segmentCount becomes 1 (shared_heap.cpp:855, 942). It then writes 73 into segment 0 (tests/multiprocess_peer.cpp:577-580

Verifier: confirmed (medium): I could not refute the core claim. Failure scenario 1 is real. The reporter's ClientHeap version of scenario 2 is wrong, because that path fails closed.

**Root cause**
- src/heap/fault_mapping_registry.cpp:433-437 fills `mappedSegments` from `control->segmentCount`. That is the shared count of segments the owner has created.
- What this process has actually mapped is tracked per process in `externallyMapped[]` and `lazyState[]` (lines 68-72). These are set by `noteFaultMappedSegment` (309-323) and by the resolver (403). The snapshot never reads them.
- The field is documented as "Number of leading segments already mapped by the owning heap handle" (include/mpcabi/heap/fault_mapping.hpp:54-55).
- `registerWindow` registers only `[base + mappedSegments*segmentBytes, end)` with `UFFDIO_REGISTER_MODE_MISSING` (src/os/linux/fault_mapping_userfaultfd.cpp:103-130).
- On the userfaultfd build, the window is reserved as `PROT_READ|PROT_WRITE`, `MAP_PRIVATE|MAP_ANONYMOUS` (src/os/posix/virtual_memory_userfaultfd.cpp:15,21; src/os/posix/virtual_memory_posix.hpp:43). An access to an unregistered part of it therefore never reaches userfaultfd. The kernel just supplies a zero-filled anonymous page.
- The other backends fail closed here:
  - The signal backend reserves `PROT_NONE` (virtual_memory_signal.cpp:15,21).
  - Windows reserves a `PAGE_NOACCESS` placeholder (windows/virtual_memory.cpp:35-36).
  - Both fault into the resolver, which checks the per-process flags (fault_mapping_regist

## [confirmed] [high] userfaultfd: a later guard cannot re-register windows already owned by another guard (EBUSY), so a second heap in one process fails
src/os/linux/fault_mapping_userfaultfd.cpp:265 (scope fault-mapping)

createUserFaultState snapshots every registered heap and calls UFFDIO_REGISTER for each one on its new descriptor; a single failure discards the whole guard. The kernel returns EBUSY when a VMA in the range is already registered with a different userfaultfd context. Every ServerHeap/ClientHeap creates its own guard after registering its heap. So once a heap with an unmapped suffix exists, the next heap's guard always tries to register the first heap's window on a second descriptor and fails. ServerHeap/ClientHeap then throw (src/heap/shared_heap.cpp:1154-1156, 1201-1203). The same happens when a guarded heap follows a guard-less one: the throwaway member-init guard in the constructor grabs the other window first.

Failure scenario: A proxy process, as described in docs/shared-heap.md:14: `ClientHeap up{"up.heap"}; ServerHeap own{"own.heap", 65536, 16384, 4};`. The second constructor's guard gets EBUSY on up.heap's range [base+16384, base+65536) and installed() is false, so it throws "server heap fault mapping backend unavailable". tests/test_heap.cpp:146-165 (MultipleFaultMappingGuardsRemainIndependentlyInstalled) fails at `EXPECT_TRUE(first.installed())` on Linux. tests/test_heap.cpp:126-134 also fails, because a guard with no registered heap returns nullptr.

Suggested fix: Use one process-wide, reference-counted userfaultfd and service thread, and register each heap's unmapped ranges when that heap registers (unregister them when it unregisters). Do not create one descriptor per guard that re-registers every window in the process.

Verifier: confirmed (high): Code path (src/os/linux/fault_mapping_userfaultfd.cpp): createUserFaultState (248-289) opens a NEW descriptor on every guard (line 250; there is no process-wide or reference-counted state anywhere in the file). It snapshots ALL active registry slots (256-257) and runs UFFDIO_REGISTER (MODE_MISSING, line 131) on each heap's unmapped tail [base+segmentCount*segmentBytes, base+min(reserved, max*segment)) (103-133). Any Failed result closes the fd and returns nullptr (263-268). snapshotFaultMappedHeapWindows (src/heap/fault_mapping_registry.cpp:409-442) has no notion of which guard already owns a window. Kernel contract: the UFFDIO_REGISTER(2const) man page (fetched from man7.org) says "EBUSY: A mapping in the specified range is registered with another userfaultfd object." The heap window is private anonymous RW (src/os/posix/virtual_memory_userfaultfd.cpp:13-22). Segments replace pieces of it via MAP_FIXED|MAP_SHARED (src/os/posix/shared_memory.cpp:156-157), so the unmapped tail remains one anonymous VMA owned by the first guard's context.

Scenario A, two RAII heaps in one process: heap A's guard (shared_heap.cpp:1154 or 1201) registers A's tail on fd1 and stays alive inside A. Heap B's constructor builds `faultMapping_ = FaultMappingGuard{}`. That guard's snapshot is [A, B]; UFFDIO_REGISTER of A's tail on a new fd returns EBUSY, so installed() is false. requireRawPointerHeapReady (shared_heap.cpp:116-127) then throws "server heap fault mapping backend unavailable" (1155) or "c

Verifier: confirmed (medium): I could not refute this. The code, C++ evaluation order and documented kernel behaviour all lead to the reported failure.

**Kernel rule.** `UFFDIO_REGISTER` returns EBUSY when a VMA in the range is already registered with a different userfaultfd context. ioctl_userfaultfd(2) documents this ("EBUSY A mapping in the specified range is registered with another userfaultfd object"). The check in fs/userfaultfd.c `userfaultfd_register()` is `if (cur->vm_userfaultfd_ctx.ctx && cur->vm_userfaultfd_ctx.ctx != ctx) ret=-EBUSY`. Several userfaultfd objects can exist in one process, but each VMA can belong to only one of them.

**The first registration succeeds and keeps the range.**
- In the userfaultfd build, windows are private anonymous `PROT_READ|PROT_WRITE` mappings (src/os/posix/virtual_memory_userfaultfd.cpp:13-22, src/os/posix/virtual_memory_posix.hpp:25,45).
- Such a mapping is anonymous with VM_MAYWRITE, so MISSING-mode registration of `[base+mappedBytes, base+boundedBytes)` succeeds (src/os/linux/fault_mapping_userfaultfd.cpp:125-135).
- After that, the first guard's context owns that range.

**Each guard re-registers every window on its own descriptor.**
- `FaultMappingGuard()` always calls `createUserFaultState()` (fault_mapping_userfaultfd.cpp:314-316). That function opens a new fd (250) and snapshots every active registry slot (257; src/heap/fault_mapping_registry.cpp:409-442, which has no per-guard ownership).
- It calls `registerWindow` for each window (263-265). One `

## [confirmed] [high] A concurrent first touch of a lazily mapped segment crashes the process: the losing thread gives up after a bounded spin with no yield
src/heap/fault_mapping_registry.cpp:192 (scope fault-mapping)

While another resolver holds a segment InProgress, claimSegmentMapping spins at most 65536 iterations, each just two L1-resident loads plus a compiler-only atomic_signal_fence (roughly 50-200 us), then returns MappingFailed. The winning thread meanwhile runs OpenFileMappingA/VirtualQuery/VirtualFree/MapViewOfFile3, or shm_open/fstat/mmap, and can be preempted or slowed (EDR hooks on section mapping, memory pressure). On MappingFailed the VEH returns EXCEPTION_CONTINUE_SEARCH (src/os/windows/fault_mapping.cpp:27-33) and the signal handler resets to SIG_DFL and re-raises (src/os/posix/fault_mapping.cpp:65-74). The result is an unhandled access violation that kills the process, even though the segment is being mapped correctly.

Failure scenario: The server grows its heap and hands a buffer in the new segment to a client that has several worker threads. Two workers read it at the same time; thread A wins the claim and is preempted inside MapViewOfFile3. Thread B exhausts its budget, and the process dies with an access violation (Windows) or SIGSEGV (Linux signal backend). On a single core, or when threads outnumber CPUs, the spinning thread keeps the winner off the CPU, so it always loses.

Suggested fix: Wait without a bound while the slot is Active and lazyState is InProgress, yielding (SwitchToThread/sched_yield) after a short spin. The winner always leaves InProgress (Mapped, or back to Unmapped on failure), so no budget is needed. After a failure, re-check the state instead of reporting MappingFailed.

Verifier: confirmed (high): The failure is real on the Windows VEH backend (the Windows default) and on the Linux signal fallback.

1. The waiting thread gives up after a fixed count and never yields.
- src/heap/fault_mapping_registry.cpp:48 sets MaxConcurrentMappingSpinCount = 65536.
- In claimSegmentMapping (:190-214), when lazyState is InProgress, an iteration only runs std::atomic_signal_fence (:211), which is a compiler-only barrier. After 65536 iterations it returns MappingFailed (:213).
- resolveFaultAddress passes that result straight back (:376-381). Nothing re-checks the state.
- I disassembled build/windows-msvc/mpcabi_heap.dir/Release/fault_mapping_registry.obj with llvm-objdump (read-only). In resolveFaultAddress+0x85..0xb9 the inlined loop is two plain `movl` loads (state, then lazyState at 0xf4+4*idx), compares, `incq`, `cmpq $0x10000` and `jb`. It has no `pause` and no call. On exit it hits `movl $0x4` (MappingFailed) at +0xbb.
- That loop is about 11 instructions per iteration, so the whole budget is only about 30-70 us on a 3-4 GHz core. This is at or below the low end of the reviewer's 50-200 us estimate.

2. A MappingFailed result is fatal.
- Windows: src/os/windows/fault_mapping.cpp:26-33 returns EXCEPTION_CONTINUE_SEARCH. The library installs no other handler (the only AddVectoredExceptionHandler call is at :54), so the access violation goes unhandled and the process terminates.
- POSIX signal backend: src/os/posix/fault_mapping.cpp:65-74 calls the previous action, or resets the si

Verifier: confirmed (medium): I traced the whole path. No guard, invariant, platform guarantee or documented limitation applies.

1. How a lazy fault becomes reachable. `ClientHeap` maps only the segments that exist when it opens the heap: `src/heap/shared_heap.cpp:481-488` and `refreshMappings` at 882-904, which also marks them `externallyMapped`. After that, only `malloc` refreshes (line 577), and only the owner grows (`growLocked` returns false when `!ownsStorage_`, 909-912). A segment the server adds later is therefore reached in a client or proxy only through the fault resolver. Multi-threaded clients are supported (`tests/test_rpc.cpp:367` `AllowsConcurrentCallsFromOneRemote`), and a proxy server runs one session thread per client.

2. Thread B reaches the spin. `probeRegisteredHeap` returns a mapping candidate whenever `externallyMapped` is 0 and `lazyState` is not `Mapped` (`src/heap/fault_mapping_registry.cpp:260-271`). That includes the `InProgress` state held by thread A. `resolveFaultAddress` then calls `claimSegmentMapping` (376-381).

3. The spin is bounded and never yields. For `InProgress` it loops `MaxConcurrentMappingSpinCount = 65536` times (48, 192-212). Each iteration is two acquire loads, which are plain loads on x86, plus `std::atomic_signal_fence` (211), which C++17 [atomics.fences] defines as a compiler-only barrier. It then returns `MappingFailed` (213). Because the budget is an iteration count, its wall time is roughly tens of µs in Release and shrinks on faster CPUs. The same f

## [confirmed] [high] The lazy resolver and SharedHeap::refreshMappings map the same segment independently; on Windows the second mapper always fails
src/heap/fault_mapping_registry.cpp:393 (scope fault-mapping)

resolveFaultAddress maps segment k into a registry-private lazyMappings[k], and SharedHeap never learns about it. refreshMappings (src/heap/shared_heap.cpp:888-900, called at the start of every malloc/calloc) still sees segments_[k] as invalid and calls openExistingAt at the same fixed address. On Windows, mapMapping (src/os/windows/shared_memory.cpp:140-155) needs a placeholder at that address. The range is now a mapped view, so MapViewOfFile3(MEM_REPLACE_PLACEHOLDER) fails and malloc throws os::Error, now and on every later call. The opposite race also fails: externallyMapped is set only after openExistingAt returns, so a fault that raced a refreshMappings sees no mapping and claims the segment. Its MapViewOfFile3 then fails (the placeholder is gone), and the VEH lets the access violation crash the process. On Linux the second MAP_FIXED silently replaces the first, leaving two owners that both munmap the range at teardown. SharedHeap::free/contains also ignore lazily mapped segments.

Failure scenario: On Windows: open a ClientHeap while the server has 1 segment. The server grows and returns a pointer into segment 1. The client reads it (the VEH maps it lazily), then calls clientHeap.malloc(16). That call throws "MapViewOfFile3 failed", and so does every later call. clientHeap.free(p) for that segment is silently ignored, and mpcabi_heap_contains returns 0.

Suggested fix: Give each segment a single owner. Either refreshMappings adopts or skips segments the registry has mapped (lazyState Mapped, moving the RawSharedMemoryMapping into segments_), or the resolver publishes its mapping to the heap. In the Windows resolver, treat a range that is already a view of the same section as success rather than as MappingFailed.

Verifier: confirmed (high): I could not refute the finding. I traced the Windows failure from public API calls: `ClientHeap` construction, then `ServerHeap::malloc` growing the heap, then a client read, then `ClientHeap::malloc`. Nothing on that path stops it.

1. **Setup.** `ClientHeap` reserves the whole window as one placeholder (src/os/windows/virtual_memory.cpp:35). `openExistingServerHeapAt` then calls `activateFaultMappedHeap`, which registers the heap and runs `refreshMappings` (src/heap/shared_heap.cpp:472-488). That maps only the segments that exist at that moment; the rest of the window stays a placeholder. The VEH is installed last (shared_heap.cpp:1201).

2. **Server grows.** In the server, `growLocked` creates segment k, sets `record.committed` and `record.active`, then bumps `segmentCount` (shared_heap.cpp:926-942). This only happens in the server process; the client is not told.

3. **Client read is mapped lazily.** The client dereferences the returned pointer and takes an access violation. The VEH calls `resolveFaultAddress` (src/os/windows/fault_mapping.cpp:26).
   - The probe sees `externallyMapped[k]==0` and `lazyState==Unmapped` (src/heap/fault_mapping_registry.cpp:260-271), and the resolver claims the segment (line 376).
   - `mapSharedMemoryAtNoThrow` splits the placeholder and replaces it with a view (lines 393-395; src/os/windows/shared_memory.cpp:145-151).
   - The mapping is stored in the registry-private `slot.lazyMappings[k]`, marked Mapped (registry lines 402-403), and exec

Verifier: confirmed (high): I could not refute this. I traced the code and nothing makes the two mappers aware of each other. No platform guarantee or design note covers the gap either.

**Main Windows path (deterministic):**
1. The ClientHeap constructor (src/heap/shared_heap.cpp:1196-1204) reserves the whole window as one placeholder. It then calls openExistingServerHeapAt -> activateFaultMappedHeap -> refreshMappings, which maps only the segments that are active at that moment. For segment 0 this is followed by noteFaultMappedSegment (line 900), which sets externallyMapped[0].
2. The server's growLocked (lines 907-944) creates segment 1, sets record.committed/active and raises segmentCount to 2.
3. The client reads a server pointer into segment 1. The VEH (src/os/windows/fault_mapping.cpp:26) calls resolveFaultAddress.
   - probeRegisteredHeap (fault_mapping_registry.cpp:252-271) sees the segment as committed, with externallyMapped[1]==0 and lazyState Unmapped, and claims it.
   - mapSharedMemoryAtNoThrow (line 393) uses the same name ("<heap>.heap.segment.1"), the same size (record.bytes) and the same address as growLocked.
   - mapMapping splits the remaining placeholder and calls MapViewOfFile3(MEM_REPLACE_PLACEHOLDER), which succeeds.
   - The mapping is stored only in the registry: lazyMappings[1] and lazyState=Mapped (lines 402-403). Nothing writes to SharedHeap::segments_.
4. The client calls clientHeap.malloc(16). This reaches refreshMappings (shared_heap.cpp:577), and calloc also goes throug

## [confirmed] [high] Windows VirtualAddressWindow::close only coalesces the placeholders; it never releases them
src/os/windows/virtual_memory.cpp:72 (scope fault-mapping)

Mapping segments splits the window's placeholder (VirtualFree with MEM_PRESERVE_PLACEHOLDER), and unmapping them with UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) leaves several adjacent placeholders. VirtualFree(base, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) merges them into one placeholder and returns TRUE; it does not free anything (a real release needs dwSize == 0 without the coalesce flag). The fallback VirtualFree(base, 0, MEM_RELEASE) therefore never runs, and the whole reservation stays reserved after the heap is destroyed. If coalescing fails instead, the fallback frees only the first split piece. Either way the window leaks whenever it was split, which is any heap with reservedBytes > segmentBytes, the normal configuration.

Failure scenario: Every ServerHeap, ClientHeap or C-API heap lifetime leaks reservedBytes of address space. A client that destroys its ClientHeap and opens the same server heap again in the same process (a reconnect) fails in VirtualAddressWindow::reserveAt with "VirtualAlloc2 reserve fixed failed", because the leaked placeholder still occupies the fixed base.

Suggested fix: After coalescing successfully (or when the window was never split), also call VirtualFree(base_, 0, MEM_RELEASE) on the merged placeholder, and check its result.

Verifier: confirmed (medium): I could not refute it. I traced the code path and reproduced it on this machine (Windows 11 10.0.26200).

Code path:
1. Reserve: `src/os/windows/virtual_memory.cpp:35-36` reserves one placeholder with `VirtualAlloc2(MEM_RESERVE|MEM_RESERVE_PLACEHOLDER)`. Callers:
   - ServerHeap via `reserve` (`src/heap/shared_heap.cpp:1151`).
   - ClientHeap via `reserveAt(layout.baseAddress, ...)` (`src/heap/shared_heap.cpp:1199`).
   - The C API at `src/heap/c_api.cpp:170, 193, 215-216, 243-244`.
2. Split: each fixed-address segment map goes through `mapMapping` (`src/os/windows/shared_memory.cpp:141-151`). When `RegionSize > size` it splits the placeholder with `VirtualFree(MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER)`, then maps with `MEM_REPLACE_PLACEHOLDER`. Segment 0 always splits the window when reservedBytes > segmentBytes. This covers eager maps (`refreshMappings` / `growLocked`, `shared_heap.cpp:897, 928`) and lazy VEH maps (`fault_mapping_registry.cpp:393-395`).
3. Unmap: fixed mappings get `nativeHandle=1` (`shared_memory.cpp:196, 237`). They are unmapped with `UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER)` (`shared_memory.cpp:41-47`, called from 206 and 256, and from `fault_mapping_registry.cpp:347`). Each unmap leaves a separate placeholder behind.
4. Order: members are declared `window_, faultMapping_, heap_` (`include/mpcabi/heap/shared_heap.hpp:225-227, 264-266`) and `window, heap` in the C API (`c_api.cpp:21-24`). So every segment view is already unmapped when the window closes.
5. 

Verifier: confirmed (high): Code path (Windows):
1. Every heap splits its window. The window is one placeholder (src/os/windows/virtual_memory.cpp:35-36). When segment 0 is mapped at the base, src/os/windows/shared_memory.cpp:141-149 calls VirtualQuery. Because RegionSize (= reservedBytes) is larger than segmentBytes, it splits with VirtualFree(addr, size, MEM_RELEASE|MEM_PRESERVE_PLACEHOLDER), then maps with MEM_REPLACE_PLACEHOLDER (:150).
   - The owner maps segment 0 during construction: shared_heap.cpp:855 -> growLocked -> :927-928 createNewAt(segmentAddress(0)).
   - Openers map it in refreshMappings: shared_heap.cpp:897-898.
   - So any heap with reservedBytes > segmentBytes is split. That covers every test configuration (32768/8192) and the docs example (65536/16384).
2. Teardown leaves only placeholders. Fixed-address mappings get nativeHandle_ = 1 (shared_memory.cpp:196), so close() unmaps them with UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) (shared_memory.cpp:39-47, 206). unregisterFaultMappedHeap does the same for lazily mapped segments (fault_mapping_registry.cpp:345-348). window_ is declared before heap_ (shared_heap.hpp:225-227 and 264-266; c_api.cpp:18-25), so heap_ is destroyed first. When window_.close() runs, the range is N adjacent placeholders.
3. close() never releases them. src/os/windows/virtual_memory.cpp:72 calls VirtualFree(base_, size_, MEM_RELEASE|MEM_COALESCE_PLACEHOLDERS). Per the VirtualFree documentation, that flag pair only merges placeholders into one. It returns TRUE, 

## [confirmed] [medium] registerFaultMappedHeap resets activeUsers, corrupting the reference count of in-flight readers (counter wrap leads to hang or use-after-free)
src/heap/fault_mapping_registry.cpp:299 (scope fault-mapping)

acquireActiveSlot increments activeUsers after its first state check and undoes the increment if the re-check fails. A reader from the previous generation of the slot can therefore increment the counter after unregister has drained it and the slot has been claimed again (Initializing). registerFaultMappedHeap then executes activeUsers.store(0), erasing that increment. When the reader decrements, the counter wraps to UINT32_MAX. Alternatively, the reader's re-check sees the new Active state and it holds an uncounted reference. The store is unnecessary: after a drain the counter is 0, apart from transient increments that their owners undo.

Failure scenario: Thread R (any fault handler or probeFaultAddress, scanning all slots) loads state==Active for slot s and is preempted. Thread U destroys heap A, which frees s; thread N creates heap B and claims s. R does fetch_add (users=1), N stores 0, and R's re-check sees Initializing and decrements, so users=0xFFFFFFFF. From then on acquireActiveSlot on s always fails (previous==max), so B's lazy faults are never resolved (crash or abort), and B's ~SharedHeap spins forever in waitForSlotUsersToDrain. In the other ordering, R holds an uncounted reference and a concurrent unregister of B unmaps the control block while R is still reading it.

Suggested fix: Remove `slot.activeUsers.store(0U, ...)` from registration and rely on the drain in unregister. Optionally assert that the counter is 0 before publishing Active.

Verifier: confirmed (medium): I traced every read and write of `activeUsers` and every caller on all three backends. Nothing prevents the reported race. Line numbers refer to src/heap/fault_mapping_registry.cpp unless another file is named.

**What the protocol is meant to do**
- A reader enters through `acquireActiveSlot` (135-153). It loads `state==Active` (137), then increments the counter (`fetch_add`, 141), then checks the state again (147) and undoes the increment if the slot is no longer Active (149).
- Unregister flips the state Active to Unregistering (CAS, 336). It then waits for readers in `waitForSlotUsersToDrain` (162-177). That wait is `while(activeUsers!=0)` with no timeout. Finally it sets the slot Free (349).
- Register claims the first Free slot (CAS, 294). It then runs `activeUsers.store(0)` (299), stores `control` (300) and publishes Active (301).
- The counter is written only at lines 141, 144, 149, 158 and 299. The registry is static and zero-initialized (92), so line 299 is the only reset and is not needed for initialization.
- Nothing ties a reader's increment to one generation of the slot, and the registry has no lock.

**Who scans the slots**
- `probeRegisteredHeap` calls `acquireActiveSlot` on every slot before it checks the address range (220-238). So a reader touches the counter of unrelated heaps too.
- `probeRegisteredHeap` is reached from:
  - the Windows exception handler, on every access violation in the process (src/os/windows/fault_mapping.cpp:21-26);
  - the POSIX sign

## [refuted] [medium] Faults inside an already-mapped segment are reported as resolved, turning a real SIGBUS or access violation into an endless re-fault loop
src/os/posix/fault_mapping.cpp:60 (scope fault-mapping)

probeRegisteredHeap returns AlreadyMappedCommittedRange whenever the segment is marked externallyMapped or lazily mapped (fault_mapping_registry.cpp:260-265). Both handlers then resume execution without checking that the fault was actually a missing mapping. The POSIX handler does this for SIGBUS as well as SIGSEGV, and does not look at si_code. The VEH (src/os/windows/fault_mapping.cpp:26-31) does not look at ExceptionInformation[0] (read/write/execute). A fault on a page that is genuinely mapped re-executes the same instruction forever.

Failure scenario: Linux signal backend inside a Docker container with the default 64 MiB /dev/shm: ServerHeap{"h", 256 MiB, 64 MiB, 4}. Once touched pages exceed the tmpfs limit, shmem returns ENOSPC and the kernel raises SIGBUS at an address in a segment this process mapped. The handler returns, the store re-executes, SIGBUS fires again, and the process spins at 100% CPU instead of terminating. The same happens if a peer ftruncates a segment object. On Windows, a DEP execute fault on a heap address loops through EXCEPTION_CONTINUE_EXECUTION.

Suggested fix: Only treat SIGSEGV as a lazy-mapping candidate on Linux (chain SIGBUS when the segment is already mapped). On Windows, chain execute faults (EXCEPTION_EXECUTE_FAULT). Return 'resolved' for an already-mapped segment only when that mapping completed after the fault, for example when this or a concurrent resolver just finished it, or when VirtualQuery shows the page was not accessible before.

Verifier: refuted (none): The code does what the finding says. Neither handler checks the fault kind: src/os/posix/fault_mapping.cpp:59-64 returns on AlreadyMappedCommittedRange for SIGBUS and SIGSEGV alike, without looking at si_code, and src/os/windows/fault_mapping.cpp:26-31 ignores ExceptionInformation[0]. But none of the reported failure scenarios can happen through a public entry point, or through a peer writing shared memory.

1) The Docker /dev/shm ENOSPC scenario cannot happen. Every page of a segment is allocated before the segment is published as committed:
- growLocked (src/heap/shared_heap.cpp:927-941) creates the segment with O_CREAT|O_EXCL (src/os/posix/shared_memory.cpp:69-78), which gives a fresh, zero-filled, sparse object. ftruncate runs only for created objects (lines 109-118).
- It then calls initializeSegment. The magic is absent, so it memsets the whole segment (shared_heap.cpp:954-958; zeroBytes is std::memset, include/mpcabi/detail/object_representation.hpp:24-27). That write touches and allocates every tmpfs page.
- Only after that does growLocked set record.committed and record.active (938-939) and call noteFaultMappedSegment (941).
- So a tmpfs-exhaustion SIGBUS fires inside that memset while committed==0. probeRegisteredHeap returns InReservedButUncommitted (src/heap/fault_mapping_registry.cpp:252-258), and the handler chains or does SIG_DFL+raise (posix/fault_mapping.cpp:65-74), so the process terminates.
- The first segment is created in initializeControl (shared_heap.cp

## [confirmed] [medium] The POSIX window close munmaps the whole range after segments left holes in it, destroying mappings that other threads placed there
src/os/posix/virtual_memory_userfaultfd.cpp:29 (scope fault-mapping)

Fixed segment mappings replace parts of the reservation with MAP_FIXED. At teardown they are released with a plain munmap: SharedMemory::close (src/os/posix/shared_memory.cpp:204) and unregisterFaultMappedHeap's unmapSharedMemoryNoThrow (fault_mapping_registry.cpp:345-348). That leaves real holes rather than restored reservations. VirtualAddressWindow::close (here and in virtual_memory_signal.cpp:29) later munmaps [base, base+size) blindly. In ServerHeap/ClientHeap the order is heap_, then faultMapping_, then window_. With userfaultfd, destroying the guard joins a service thread that sleeps in poll(50 ms), so the holes stay open for up to 50 ms. The defaulted ServerHeap/ClientHeap move-assignment (include/mpcabi/heap/shared_heap.hpp:207,246) is worse: it closes the old window first, while the old heap is still registered and mapped, and then munmaps the old segments a second time.

Failure scenario: Thread A destroys a ServerHeap while thread B allocates a 200 KiB buffer (glibc uses mmap). The top-down allocator places B's mapping in the just-freed segment hole. ~VirtualAddressWindow then munmaps the whole window range, B's buffer disappears, and B crashes or later corrupts whatever is mapped at that address.

Suggested fix: When a fixed segment or lazy mapping inside a window is released, re-reserve the range: mmap(addr, size, the backend's reservation protection, MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED). The window then owns the range until close. Write explicit ServerHeap/ClientHeap move-assignments that release heap_, then the guard, then the window.

Verifier: confirmed (medium): I traced the code and could not refute the finding. Nothing in the code guards the teardown order, and no document permits it.

1. Segments replace the window and are released with a plain munmap. `mapDescriptor` maps segments over the reservation with MAP_SHARED|MAP_FIXED (src/os/posix/shared_memory.cpp:156-157). `SharedMemory::close` releases them with a plain `munmap(data_, size_)` (shared_memory.cpp:204). Lazy mappings are released the same way by `unmapSharedMemoryNoThrow` (shared_memory.cpp:258), called from `unregisterFaultMappedHeap` (src/heap/fault_mapping_registry.cpp:345-348). After either call the range is unmapped, not re-reserved. Windows, by contrast, unmaps with MEM_PRESERVE_PLACEHOLDER (src/os/windows/shared_memory.cpp:39-51), so the window keeps owning its range. POSIX does not keep that ownership, and `supportsAtomicSharedMappingReplacement()` returns false on POSIX but no code calls it.

2. The window close then unmaps the whole range without checking what is there. `VirtualAddressWindow::close` calls `::munmap(base_, size_)` (src/os/posix/virtual_memory_userfaultfd.cpp:29; virtual_memory_signal.cpp:29).

3. Destruction order leaves the holes open first. Members are declared window_, faultMapping_, heap_ (include/mpcabi/heap/shared_heap.hpp:225-227 and 264-266), and there is no user-defined destructor (grep finds no ~ServerHeap or ~ClientHeap). So destruction runs:
   - `~SharedHeap` unregisters the heap (src/heap/shared_heap.cpp:370-376), which unmaps any

## [confirmed] [medium] userfaultfd is created without UFFD_USER_MODE_ONLY, so unprivileged processes get EPERM on default kernels and the default Linux backend is unavailable
src/os/linux/fault_mapping_userfaultfd.cpp:39 (scope fault-mapping)

createUserfaultFd calls syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK) with UserModeOnlyFlag fixed at 0. Since Linux 5.11 the default vm.unprivileged_userfaultfd=0 lets callers without CAP_SYS_PTRACE create a userfaultfd only when they pass UFFD_USER_MODE_ONLY; otherwise the call fails with EPERM. Docker's default seccomp profile blocks the syscall entirely. The default backend therefore reports unavailable for ordinary users, and ServerHeap/ClientHeap throw. The docs say policy may reject userfaultfd, but the code picks the one flag set that the default policy rejects.

Failure scenario: As an unprivileged user on Ubuntu 22.04/24.04 or a stock kernel 5.11 or later: faultMappingBackendAvailable() returns false, and `ServerHeap{"h", 65536, 16384, 4}` throws "server heap fault mapping backend unavailable". Most heap tests return early and the fault tests exit with 77, so a Linux run looks green while exercising nothing.

Suggested fix: On EPERM, retry with UFFD_USER_MODE_ONLY (value 1; define it locally when the header lacks it), and optionally try /dev/userfaultfd. Document that kernel-mode accesses to unmapped segments then return EFAULT.

Verifier: confirmed (medium): I traced the path from the public constructor to the failure. No guard, fallback or document refutes the finding.

**Code path**
1. `ServerHeap(name, reserved, segment, max)` (src/heap/shared_heap.cpp:1149-1157) reserves the window, creates the heap, then runs `faultMapping_ = FaultMappingGuard{}` and `requireRawPointerHeapReady(...)`. `ClientHeap` does the same at shared_heap.cpp:1196-1203.
2. `FaultMappingGuard()` (src/os/linux/fault_mapping_userfaultfd.cpp:314) calls `createUserFaultState()` (248-253). That calls `createUserfaultFd()` and returns nullptr when the fd is negative.
3. `createUserfaultFd()` (53-59) makes the call `::syscall(__NR_userfaultfd, O_CLOEXEC | O_NONBLOCK | UserModeOnlyFlag)`, where `UserModeOnlyFlag = 0` (line 39). On any failure it returns -1. There is no EPERM retry, no `UFFD_USER_MODE_ONLY` and no /dev/userfaultfd path.
4. Upstream since Linux 5.11, `vm.unprivileged_userfaultfd` defaults to 0. In that state a caller without CAP_SYS_PTRACE in the initial user namespace gets -EPERM unless it passes `UFFD_USER_MODE_ONLY`. Root inside a rootless container is in the same position.
5. The guard's `token_` therefore stays nullptr, and `installed()` returns `token_ != nullptr` (src/os/fault_mapping_guard_helpers.hpp:36-39).
6. `requireRawPointerHeapReady` then throws `HeapError(RuntimeError, "server heap fault mapping backend unavailable")` (shared_heap.cpp:119-121, 1155). `ServerHeap{"h",65536,16384,4}` passes parameter validation first: `MinimumSegmentB

## [refuted] [medium] The resolver trusts live, peer-writable control-block geometry and record.bytes for a MAP_FIXED mapping
src/heap/fault_mapping_registry.cpp:392 (scope fault-mapping)

On every fault, probeRegisteredHeap and resolveFaultAddress re-read fixedBaseAddress, reservedBytes and segmentBytes, plus each segment's bytes, objectId, active and committed fields, from the shared control block. Every ClientHeap maps that block read-write. The only checks are index < 32 and address overflow. Nothing verifies that [base + index*segmentBytes, + record.bytes) lies inside the window this process reserved, or that record.bytes == segmentBytes. On Linux, mapDescriptor uses MAP_FIXED, which silently replaces any existing mapping. SECURITY.md requires peer-originated counts and offsets to be range-checked before use.

Failure scenario: A misbehaving participant raises control->segmentBytes and sets segments[k].bytes and objectId to name a large shm object it created. When another client next takes a lazy fault, the index is computed with the new geometry, and resolveFaultAddress MAP_FIXED-maps that object at base + index*segmentBytes for record.bytes bytes. The mapping runs past the reserved window and overwrites the victim's other mappings (libraries, stacks, heap).

Suggested fix: At registration, capture base, reservedBytes and segmentBytes in the process-local slot, validated against the local VirtualAddressWindow. Then require record.bytes == segmentBytes and objectId == index, and reject any mapping not entirely inside the captured window.

Verifier: refuted (none): The code is described accurately. The failure needs a participant that deliberately rewrites the heap control block, and under the library's documented trust model that participant can already corrupt every peer. A check in the resolver would not create a boundary.

1. What the finding gets right:
   - On each fault, probeRegisteredHeap re-reads fixedBaseAddress, reservedBytes, segmentBytes and the record's active/committed flags from shared memory (src/heap/fault_mapping_registry.cpp:232-254). The only bound is `index >= MaxHeapSegmentCount` (line 247).
   - resolveFaultAddress then uses the live base, segmentBytes, record.objectId and record.bytes (lines 383-395). Its only check is the overflow check at line 386.
   - On Linux the map is done with MAP_FIXED (src/os/posix/shared_memory.cpp:156-157). The only size check is that the object's st_size equals the requested size (lines 132-136). Nothing checks the range against the local VirtualAddressWindow.

2. No benign path changes these fields after initialization:
   - Geometry is written once in initializeControl (src/heap/shared_heap.cpp:834-839), before the magic is published (line 859).
   - Only the owner grows the heap (line 909). growLocked writes record.bytes = segmentBytes and objectId = count (lines 932-934).
   - Openers check the layout version and base address (lines 102-113 and 551-553). ClientHeap reserves its window from the same published reservedBytes (lines 1198-1199).
   - So the scenario requires deliber

## [confirmed] [medium] The VEH and signal backends cannot resolve kernel-mode accesses: syscalls on lazily unmapped heap buffers fail
src/os/windows/fault_mapping.cpp:18 (scope fault-mapping)

The VEH only receives user-mode exceptions. When the kernel probes a user buffer inside a not-yet-mapped placeholder, it reports STATUS_ACCESS_VIOLATION as an error code and never dispatches to the VEH. On Linux with the signal backend, copy_from_user/copy_to_user on the PROT_NONE reservation returns EFAULT without raising SIGSEGV. A raw heap pointer into a segment created after this process attached is therefore unusable in syscalls until user-mode code has touched it. That contradicts docs/shared-heap.md:20, which says pointers are valid after initialization, and fault-backends.md does not list it as a limitation.

Failure scenario: On Windows, the server grows its heap and returns a large copy-free buffer in the new segment, and the client passes it straight to WriteFile or send. WriteFile fails with ERROR_NOACCESS (998), and send fails with WSAEFAULT. On Linux with the signal backend, write(fd, ptr, n) returns EFAULT.

Suggested fix: Map newly committed segments eagerly when the heap is refreshed, or provide (and use internally) a 'prefault range' helper before handing pointers to OS APIs. At minimum, document the limitation per backend.

Verifier: confirmed (medium): I traced the full path and found no guard that prevents the failure.

1. How the reservation is left in a peer process
- Windows: `src/os/windows/virtual_memory.cpp:35-36` reserves the whole window with `VirtualAlloc2(MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS)`.
- Linux signal build: `src/os/posix/virtual_memory_signal.cpp:21` with `virtual_memory_posix.hpp:45` reserves it as an anonymous private PROT_NONE mmap.
- In both cases a segment's range only becomes usable when `SharedMemory::openExistingAt`/`mapSharedMemoryAtNoThrow` replaces it. On Windows that is `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` (`shared_memory.cpp:145-151`). On POSIX it is `mmap(MAP_SHARED|MAP_FIXED)` (`posix/shared_memory.cpp:156-157`).

2. When a client maps segments
- The `ClientHeap` constructor (`src/heap/shared_heap.cpp:1196-1201`) goes through `openExistingServerHeapAt` and then `activateFaultMappedHeap` (`:488`).
- That calls `refreshMappings()` (`:882-904`), which maps only the `segmentCount` segments that exist at attach time.

3. How the heap grows
- `SharedHeap::malloc` (`:577-591`) calls `growLocked` (`:907-944`) only when `ownsStorage_` is true, i.e. in the owner.
- `growLocked` creates and maps the new segment in the owner process only, then publishes `record.active`/`committed` and `segmentCount`.
- Any other process maps that segment only in two ways:
  - its own `malloc`/`calloc` calls `refreshMappings` (`:577`, `:585`), or
  - a fault resolution: the VEH (`src/os/windows/fau

## [unverified] [low] The signal hook is installed without SA_ONSTACK, so alt-stack handlers installed earlier never see stack overflows
src/os/posix/fault_mapping.cpp:123 (scope fault-mapping)

The SIGSEGV/SIGBUS handler is installed with sa_flags = SA_SIGINFO only, replacing any earlier handler, and is chained to manually from inside mpcabi's own frame. Without SA_ONSTACK, a stack-overflow SIGSEGV must be delivered on the exhausted stack. The kernel cannot build the frame and kills the process, so a previously installed SA_ONSTACK/sigaltstack handler (crash reporters, language runtimes) never runs. Chained handlers also run with mpcabi's mask, and their own sa_mask, SA_RESETHAND and SA_NODEFER settings are ignored. The last guard's release also restores the saved action even if another component installed a handler afterwards.

Failure scenario: An application installs Breakpad or Crashpad (SA_ONSTACK + sigaltstack), then creates a ServerHeap built with the signal backend. A thread overflows its stack, and the process dies immediately without a crash report.

Suggested fix: Install with SA_SIGINFO | SA_ONSTACK. For non-heap faults, either restore the previous action and return so the re-fault is delivered with its own flags and mask, or apply the previous sa_mask and flags when calling it.

## [unverified] [low] The slot reference protocol is a store-buffering pattern but uses acq_rel instead of seq_cst
src/heap/fault_mapping_registry.cpp:141 (scope fault-mapping)

A reader does activeUsers.fetch_add(acq_rel) and then state.load(acquire). Unregister does state.compare_exchange(acq_rel) and then activeUsers.load(acquire). This is the classic store-buffering (Dekker) pattern on two variables. Without seq_cst ordering, the C++ memory model allows the reader's re-check to see Active while the unregistering thread's drain sees activeUsers==0. It works on x86 and ARMv8 hardware but is allowed to fail on non-multi-copy-atomic CPUs such as POWER.

Failure scenario: On ppc64le, a resolver acquires a slot at the same moment unregisterFaultMappedHeap runs. Both checks pass, so unregister clears the slot, and SharedHeap unmaps the control block while the resolver is still reading control->segments[] inside the fault handler, which then crashes.

Suggested fix: Make the fetch_add, the state re-check, the unregister CAS and the drain load memory_order_seq_cst, or put a seq_cst fence between each thread's write and its subsequent read.

## [unverified] [low] The userfaultfd window is reserved as accounted private read-write memory (no MAP_NORESERVE)
src/os/posix/virtual_memory_userfaultfd.cpp:15 (scope fault-mapping)

The userfaultfd variant reserves the whole heap window with PROT_READ|PROT_WRITE and MAP_PRIVATE|MAP_ANONYMOUS (src/os/posix/virtual_memory_posix.hpp:25,45), without MAP_NORESERVE. The kernel charges a writable private mapping's full size against commit. Under the default heuristic overcommit, one reservation larger than RAM+swap is refused; under strict overcommit, every participating process is charged the entire window. The signal backend's PROT_NONE reservation is not charged.

Failure scenario: With vm.overcommit_memory=0 on a 16 GiB machine without swap, ServerHeap{"h", 32 GiB, 1 GiB, 32} throws "mmap reserve failed: Cannot allocate memory" under the default userfaultfd backend, yet succeeds with the signal backend.

Suggested fix: Add MAP_NORESERVE to the userfaultfd reservation (both reserve and reserveAt).

## [api unverified] [high] C heap handles never install or require the fault-mapping backend, so a C opener cannot follow the owner's growth
src/heap/c_api.cpp:18-25, 200-248; src/heap/shared_heap.cpp:612-628, 656-702, 882-904, 1151-1156, 1196-1204; src/os/windows/fault_mapping.cpp:52-56; src/os/linux/fault_mapping_userfaultfd.cpp:313-316; src/os/posix/virtual_memory_userfaultfd.cpp:13-22; docs/shared-heap.md:22; docs/fault-backends.md:14

Problem: mpcabi_heap_handle holds only a VirtualAddressWindow and a SharedHeap (c_api.cpp:18-25). ServerHeap and ClientHeap (shared_heap.cpp:1151-1156, 1196-1204) construct a FaultMappingGuard and call requireRawPointerHeapReady. The C create/open paths do neither, and a C caller cannot construct the C++ guard itself. The VEH, the userfaultfd registration and the signal handler that map owner-added segments on first touch exist only while a guard is alive (windows/fault_mapping.cpp:52-56, linux/fault_mapping_userfaultfd.cpp:313-316). An opener handle therefore sees only the segments mapped at open time or refreshed by its own malloc/calloc: refreshMappings is called only from open and from malloc. mpcabi_heap_free and mpcabi_heap_contains read the process-local segments_ table without refreshing it (shared_heap.cpp:612-628, 688-702). mpcabi_heap_supports_raw_pointers returns 1 even when faultMappingBackendAvailable() is false. The C-API tests in tests/test_heap.cpp are not gated on the backend, while every ServerHeap test is. This contradicts docs/shared-heap.md:22 ('Initialization fails if the published heap window cannot be ... attached to the fault backend') and docs/fault-backends.md:14, which says raw SharedHeap users must create a FaultMappingGuard.

Impact: Repro: process A calls mpcabi_heap_create('svc.heap', 4*8192, 8192, 4, &a). Process B calls mpcabi_heap_open_existing_server_heap('svc.heap', &b), which returns ok with supports_raw_pointers == 1. A then mallocs 3 x 6000 bytes, so the heap grows to segments 1-2. A fills the last block and sends its address to B. What B gets when it dereferences that address: on Windows, an unhandled access violation on the PAGE_NOACCESS placeholder; on a Linux signal build, SIGSEGV; on a Linux userfaultfd build the window is MAP_PRIVATE|MAP_ANONYMOUS read/write, so B silently reads zeros and its writes never reach A. In B, mpcabi_heap_contains(b, p) returns 0 and mpcabi_heap_free(b, p) silently does nothing: the block leaks and the last error is cleared. The same read through a C++ ClientHeap is resolved by its guard (tests/multiprocess_peer.cpp:636-645). The copy-free path of the C ABI breaks as soon as the owner grows the heap.

Proposal: Build the C handle on ServerHeap/ClientHeap. Alternatively, give mpcabi_heap_handle a FaultMappingGuard constructed after heap registration, exactly as ClientHeap does. Either way, fail create/open with a distinct status when the backend is unavailable or raw-pointer mapping failed. In SharedHeap, make free, contains and supportsRawPointers refresh under the heap lock, or consult control_->segmentCount plus the registry's lazy mappings, so opener handles see owner growth. That also fixes the same free/contains staleness in ClientHeap. Add a two-process C-API test where the owner grows after the opener has attached.

## [api unverified] [high] Remote function pointers throw C++ exceptions through plain C function-pointer types; only callback stubs use the C last-error channel
include/mpcabi/rpc/remote.hpp:73-151, 231-247, 654-670, 717-720, 787-849; include/mpcabi/rpc/runtime.hpp:375-381, 977-982, 1554-1591; include/mpcabi/rpc/callback.hpp:274-307; include/mpcabi/c_api/error.h:17-50; docs/callbacks.md:80-82; README.md:3, 22, 84-100; tests/test_rpc.cpp:506, 753-762, 776

Problem: Remote::get<T>() returns &RemoteFunctionPointerSlot<T,Slot>::invoke, which is not noexcept. It throws RpcError for remote Failure responses, such as an unknown function name (get() never validates the name), and throws 'remote function pointer is not bound' after Remote::close(). It also throws TransportError when the peer closes while it waits (runtime.hpp:981) and StackError. The project's own tests assert these throws through the plain pointer (tests/test_rpc.cpp:506, 753-762, 776). get() cannot be instantiated for a noexcept pointer type, because only the non-noexcept partial specialization exists (remote.hpp:76-77), so there is no non-throwing opt-in. The reverse direction does the opposite. CallbackStub::call is noexcept, swallows every exception, records mpcabi_error_runtime_error and returns a value-initialized result (callback.hpp:274-291, runtime.hpp:1554-1591), and docs/callbacks.md:82 promises 'No exception is allowed to cross a C ABI callback boundary'. Server-side failures (accept loop, session start, session thread) are recorded with setLastError on library-owned threads that then exit (remote.hpp:654-670, 787-849), and Server::run() just joins and returns normally. error.h describes a 'Stable thread-local error code used by the C ABI' but never says which entry points set it.

Impact: README.md:3 and README.md:22 promise 'ordinary typed function pointers' for 'APIs that must expose simple function pointers'. That invites passing get() results to C code, C plugin vtables, ctypes or Rust extern C callers. Any failure then unwinds a C++ exception through C/FFI frames: a mistyped name, a server that has stopped, or a call after the owning Remote was closed. In C this is undefined behaviour, Rust aborts on the foreign unwind, and ctypes is left with corrupted interpreter state. The README client (README.md:90-99) calls through the pointer without try/catch. A supervisor cannot tell a server whose accept loop died from one that stopped on request.

Proposal: Define one C-boundary failure contract for every pointer the library hands out. Provide a noexcept trampoline that catches everything, records an mpcabi_error_code plus message and returns a CallbackPolicy-style fallback. Make it the default for C-shaped use, or select it with a policy or a getC<T>(). Accept noexcept function-pointer types in get(), and keep the throwing form under an explicit name for C++ callers. Report server worker failures through Server::run()'s result or an error callback instead of a thread-local nobody can read. Document in error.h which functions set or clear the last error.

## [api unverified] [high] The 'stable C ABI' ships only as static C++ archives, with no export, visibility or calling-convention annotations
CMakeLists.txt:27, 52, 125, 149; include/mpcabi/heap/c_api.h:13-89; include/mpcabi/c_api/error.h:9-58; include/mpcabi/detail/last_error.hpp:53-57; src/c_api/error.cpp:39-54; tests/test_c_abi_contract.cpp; scripts/run-windows-full-tests.ps1 (consumer step)

Problem: Every compiled library is hard-coded STATIC (CMakeLists.txt:27/52/125), and the 0.17.2 CHANGELOG says this is deliberate. No declaration carries an export or visibility macro (there is no __declspec, visibility attribute or MPCABI_API anywhere) or an explicit calling convention. So no build of mpcabi exports the 15 mpcabi_* entry points from a DLL or .so. The exported targets carry INTERFACE_COMPILE_FEATURES cxx_std_17 and IMPORTED_LINK_INTERFACE_LANGUAGES CXX (see the generated mpcabiTargets*.cmake), so a C consumer must also bring a C++ toolchain and runtime. The C last-error state is not owned by the compiled library. lastErrorState() is an inline function-local static thread_local in a detail header (last_error.hpp:53-57). It is written both by the archives and by header-only RPC templates compiled into the user's own modules (callback.hpp:280, channel.hpp:100). Nothing compiles the C headers as C. The 'c-abi' contract test is a C++ file, and the install gate's consumer uses LANGUAGES CXX with a main() that references no symbol. The headers do pass clang -std=c99/c11 -Wall -Wextra -Wpedantic; strict C89 rejects their // comments.

Impact: Python ctypes/cffi, JNA, P/Invoke and dlopen-based plugin hosts cannot load the C API at all. Rust, Go and Zig users must link three archives plus libstdc++ or msvcprt, and match the MSVC runtime flavour. A C-only CMake project (project(x C)) cannot link mpcabi::heap unless it enables CXX. Wrapping the archives in your own Windows DLL gives two copies of the last-error TLS: one in the DLL, and one in the EXE where the RPC templates are compiled. A callback-stub failure recorded in the EXE is then invisible to the DLL-exported mpcabi_last_error_code(). A 32-bit Windows consumer built with /Gz or /Gr mis-declares every entry point. A 'stable ABI' means little while there is no binary to keep stable.

Proposal: Add include/mpcabi/c_api/export.h defining MPCABI_C_API (dllexport/dllimport, visibility('default')) and MPCABI_CALL (__cdecl on Windows x86), and apply them to every C declaration. Add an optional SHARED mpcabi_c target: hidden visibility, a version script or .def that exports only mpcabi_*, and no cxx_std_17 interface requirement. Move last-error storage behind a non-inline accessor in one compiled file that both the archives and the RPC templates call. Add a plain .c file and a C install consumer that actually call mpcabi_heap_create and mpcabi_last_error_code.

## [api unverified] [medium] Two parallel C error enums with conflicting values, a lossy status, and three reporting conventions
include/mpcabi/heap/c_api.h:24-41, 64-84; include/mpcabi/c_api/error.h:17-53; src/heap/c_api.cpp:30-52, 76-81, 110-145, 250-333; src/c_api/error.cpp:13-35; include/mpcabi/rpc/channel.hpp:100, 124; tests/test_c_abi_contract.cpp:29-42

Problem: mpcabi_heap_status and mpcabi_error_code agree only on 0 and 1. The value 2 means 'exhausted' in the heap enum but 'timeout' in the error enum, 3 means 'os_error' versus 'invalid_name', and 4 means the generic heap 'error' versus 'protocol_mismatch'; error_code puts exhausted at 5 and os_error at 6. The status loses information: HeapError ProtocolMismatch and RuntimeError, including initialization timeouts, all become mpcabi_heap_status_error (c_api.cpp:43-48). mpcabi_error_invalid_name is never produced anywhere: LastErrorCode::InvalidName appears only in error.cpp's mapping. mpcabi_error_timeout cannot be seen through any C-callable path. Heap timeouts are HeapError RuntimeError, statusFromException overwrites the Timeout set by acquireSharedInitialization, and callback stubs always record RuntimeError. Reporting also differs per function. create/open return a status. malloc/calloc return NULL, including NULL with mpcabi_error_none for size 0. free/destroy return void. The queries return a 0 that cannot be told apart from 'false'. Every successful call clears the last error, including free, destroy and each successful RPC send/receive. test_c_abi_contract.cpp freezes both numberings.

Impact: C enumerators are plain int constants. So `if (mpcabi_last_error_code() == mpcabi_heap_status_exhausted)` compiles with no warning (checked with clang -std=c11 -Wall -Wextra -Wpedantic): it is true for a timeout and false for real exhaustion. FFI wrappers that use one mapping table for both enums report the wrong error. The usual C cleanup `if (!p) { mpcabi_heap_destroy(h); log(mpcabi_last_error_message()); }` logs an empty string. Because the values are frozen as 'ABI', fixing this after 1.0 would be an ABI break.

Proposal: Before 1.0, merge into one mpcabi_status: an int32_t typedef with named constants and a documented rule that callers treat unknown values as failure. Return it from every fallible call and from mpcabi_last_error_code(). Make mpcabi_heap_status an alias or delete it. Offer out-parameter forms: mpcabi_status mpcabi_heap_alloc(h, n, void** out), and queries that return a status. Set the last error only on failure, errno-style, and clear it only through mpcabi_clear_last_error(). Either produce invalid_name and timeout or remove them, and add mpcabi_status_string().

## [api unverified] [medium] Heap failures callers need to act on are reported as os_error or runtime_error, so they cannot retry or diagnose
src/heap/c_api.cpp:55-59, 169-174; src/heap/shared_heap.cpp:192-217, 506-528, 531-557; src/os/windows/shared_memory.cpp:54-62; src/os/posix/shared_memory.cpp:62-131; include/mpcabi/os/error.hpp:15-21; tests/test_heap.cpp (DuplicateCreateReturnsEnumErrorCode); tests/test_negative.cpp:156

Problem: mpcabi::os::Error carries no category, so the C layer maps every OS-layer failure to mpcabi_heap_status_os_error.
(a) Creating a heap whose name already exists returns os_error; DuplicateCreateReturnsEnumErrorCode pins this.
(b) Opening a heap that does not exist yet returns os_error (test_negative.cpp:156).
(c) fixedLayoutOfExistingServerHeap and openExistingServerHeapAt turn every openExisting exception, including EACCES and size mismatch, into 'shared heap does not exist' (shared_heap.cpp:513-520, 542-549). Windows puts the object size in the section name (Local\<name>.<size>) and POSIX rejects a size mismatch. So a peer built with a different sizeof(HeapControlBlock) gets 'does not exist', and the layoutVersion/ProtocolMismatch check never runs.
(d) A control block stuck in Initializing times out after 5 s as HeapError RuntimeError (shared_heap.cpp:210-214), which becomes status_error/runtime_error instead of timeout.
(e) mpcabi_heap_create reserves the address window before validating the sizes (c_api.cpp:170), so reserved_bytes == 0 or an absurd size returns os_error instead of invalid_argument.
errno and GetLastError survive only inside the message text.

Impact: A C client started before its server cannot tell 'not created yet, retry' from 'permission denied' or 'incompatible library version' without parsing English messages. A restarting server cannot tell 'name still in use or stale object' from a mapping failure. Version skew is reported as a missing heap.

Proposal: Give os::Error a category derived from errno/GetLastError (not_found, already_exists, access_denied, address_unavailable, invalid_name, timeout, other) and map each one to its own C code. Stop rewriting open failures into 'does not exist'. Validate create parameters before reserving the window. Make the version check independent of object size, for example with a small fixed-size version header object, or by dropping the size from the Windows name. Expose the native error code through mpcabi_last_error_os_code().

## [api unverified] [medium] C callers cannot see the creation constraints, and heap-name validation is incomplete: 80-character names fail only once the heap grows
include/mpcabi/heap/c_api.h:44-59; src/heap/shared_heap.cpp:219-236, 446-454, 771-807, 926-928; include/mpcabi/os/name.hpp:15-45; include/mpcabi/heap/limits.hpp:16-19, 34; src/heap/fault_mapping_registry.cpp:24

Problem: c_api.h documents none of the creation rules and exposes none of them as C constants:
- names must match [A-Za-z0-9._-] and be under 96 bytes;
- sizes must be page-size multiples of at least 4096;
- max_segments must be 32 or less;
- reserved_bytes must not exceed max_segments*segment_bytes;
- segment_bytes must fit in 32 bits (UINT32_MAX);
- fixed_base_address must be page-aligned (allocation-granularity on Windows);
- a process can hold at most 16 heaps; the 17th returns mpcabi_heap_status_exhausted, whose description is 'Heap memory was exhausted';
- a process can hold one handle per heap.
createAtImpl validates only the user-supplied name (shared_heap.cpp:446). The library derives '<name>.heap.control' (+13 characters) and '<name>.heap.segment.N' (+15 or +16), and each derived name must also pass isValidObjectName, which requires under 96 bytes. Names of 83-95 characters fail at create with os_error 'invalid shared memory name'. Names of 81-82 characters fail while creating segment 0. An 80-character name is accepted and works until growLocked() builds segment index 10, whose 96-byte name is rejected.

Impact: Repro: take a name of 80 'a' characters. mpcabi_heap_create(name, 11*8192, 8192, 11, &h) returns ok, and ten mpcabi_heap_malloc(h, 6000) calls succeed. The eleventh returns NULL with mpcabi_error_os_error 'invalid shared memory name', although reserved capacity remains. The failure shows up under load in production instead of at startup. C callers otherwise find the limits by trial and error, and have to call OS page-size APIs themselves.

Proposal: Validate the longest derived name (name + '.heap.segment.' + digits(max_segments-1)) in create and open, and return invalid_argument when it is too long. Publish MPCABI_HEAP_MAX_NAME_LENGTH (79), MPCABI_HEAP_MAX_SEGMENTS and MPCABI_HEAP_MIN_SEGMENT_BYTES, plus size_t mpcabi_heap_page_size(void), in c_api.h. Document each constraint and the per-process limits on the declarations. Map RegistryFull to its own code.

## [api unverified] [medium] mpcabi_heap_destroy is documented as releasing only the handle, but on the creator's handle it removes the shared heap
include/mpcabi/heap/c_api.h:61-62; src/heap/c_api.cpp:250-255, 274-285; src/heap/shared_heap.cpp:456-461, 927-928; include/mpcabi/os/shared_memory.hpp:59-63; src/os/posix/shared_memory.cpp:212-215; tests/test_heap.cpp (ServerHeapUnlinksControlAndSegmentsOnDestruction)

Problem: The header says destroy 'Destroys a process-local heap handle without destroying the shared heap itself'. A handle from mpcabi_heap_create or _create_at owns objects created with SharedMemory::createNew/createNewAt, which unlink on close (shared_memory.hpp:59-63; POSIX close() calls shm_unlink). So destroy deletes the control object and every segment name. The C++ test ServerHeapUnlinksControlAndSegmentsOnDestruction asserts exactly this for ServerHeap. On Windows the objects disappear when the last handle closes, so the outcome also depends on which openers still hold handles. The C API has no close verb and no way to tell whether a handle is the owner (SharedHeap::ownsStorage() exists only in C++). It checks handles only for NULL. destroy(NULL) is accepted and clears the last error, while free(NULL, p) returns invalid_argument. A stale or double-destroyed handle is plain undefined behaviour.

Impact: Suppose a C server trusts the header and releases its handle during reconfiguration. On POSIX, new clients can no longer open the heap: open returns os_error 'shared heap does not exist'. Segments that existing openers had not mapped yet can no longer be mapped by name, so later accesses crash or abort the process; the userfaultfd service thread aborts on unresolved faults.

Proposal: Correct the contract: destroying the owner handle ends the shared heap (names are unlinked, existing mappings stay valid), and the owner must outlive every raw pointer it handed out. Add mpcabi_heap_close as the verb for openers, or rename destroy to close for both roles and document what each role does. Add int mpcabi_heap_is_owner(const mpcabi_heap_handle*). Consider a magic/generation field so a double destroy or a stale handle fails with invalid_argument.

## [api unverified] [medium] No thread-safety or blocking contract for C heap handles, and contains/supports_raw_pointers race with malloc
include/mpcabi/heap/c_api.h:44-84; src/heap/shared_heap.cpp:192-217, 560-593, 612-628, 656-702, 882-904, 907-944; src/thread/windows/shared_sync.cpp:109-141; src/thread/posix/shared_sync.cpp:166-180

Problem: Neither header says whether one handle may be used from several threads, whether destroy may race other calls, or which calls block.
- malloc/calloc change the process-local segment table while holding the heap lock: refreshMappings (shared_heap.cpp:897) and growLocked (:940) move-assign SharedMemory objects. mpcabi_heap_contains and mpcabi_heap_supports_raw_pointers read those same objects with no lock (shared_heap.cpp:656-679, 688-702). That is a data race on the non-atomic data_ and size_ fields.
- Open blocks for up to a hard-coded 5 s (DefaultInitializationTimeoutMs) waiting for the owner to finish initializing.
- malloc, calloc and free wait on a process-shared mutex with no timeout and no owner-death recovery.
- Lock and unlock failures call std::terminate. On Windows, a failing CreateMutexA inside the noexcept SharedHeap::free terminates the process from mpcabi_heap_free.

Impact: docs/shared-heap.md:38 recommends mpcabi_heap_contains as the ownership check before crossing an API boundary. A multi-threaded server that checks incoming pointers while another thread allocates (and grows) the same heap has a race ThreadSanitizer would report, and gets wrong answers some of the time. A UI thread that opens a heap while the server is starting can freeze for 5 s. Plugin hosts have no way to know that heap calls may block forever or terminate the process.

Proposal: First make contains/supports_raw_pointers take the heap lock or read an atomic segment-presence bitmap. Then document, per function: concurrent malloc/calloc/free/contains on one handle is safe; destroy must not race any other call; which calls block and for how long; internal lock failures terminate the process. Expose the open timeout, either through an options struct or mpcabi_heap_open_ex(name, timeout_ms, &h).

## [api unverified] [medium] Calling Remote::get() twice with the same signature silently retargets one shared trampoline
include/mpcabi/rpc/remote.hpp:73-151, 231-247; docs/manual-stack-calls.md:7

Problem: get<T, TSlot = 0>() returns the single process-wide trampoline for the pair (T, TSlot). bind() always overwrites runtime_ and functionName_ (remote.hpp:88-102), and unbinding the earlier binding's token then does nothing. This behaviour is documented in docs/manual-stack-calls.md:7 and in the get() comment. But with the default slot, the hazardous case is the default case, and nothing detects it.

Impact: Typical C APIs have several functions that share a signature. After `auto shutdown = remote.get<int(*)(void)>('shutdown'); auto flush = remote.get<int(*)(void)>('flush');`, shutdown == flush, and calling shutdown() runs the remote flush. In the other order, flush() shuts the server down. Two Remote objects in one process, for example in a proxy, redirect each other's calls to the wrong peer. No error or log is produced.

Proposal: Fail fast. Either make bind() throw RpcError when (T, TSlot) is already bound to a different name or runtime, with a message that points at TSlot, or allocate slots automatically from a fixed per-signature pool, as CallbackStubSet does, and throw when it runs out. Show two functions with the same signature in the README example.

## [api unverified] [medium] No runtime version or protocol query, and the CMake package accepts any 0.x as compatible
include/mpcabi/version.hpp:6-9; CMakeLists.txt:3, 253-256; README.md:18; include/mpcabi/rpc/limits.hpp:75-78; src/heap/shared_heap.cpp:46

Problem: version.hpp contains only macros, has a C++ extension, is not included by either C header, and is kept by hand separately from project(VERSION 0.17.2); there is no configure_file. The C ABI has no mpcabi_version() or mpcabi_version_string(). The numbers that decide cross-process compatibility cannot be queried at all: ProtocolVersion = 4 in rpc/limits.hpp, and HeapLayoutVersion = 1 in an anonymous namespace in shared_heap.cpp. write_basic_package_version_file uses SameMajorVersion while the major version is 0, so 0.18 or 0.99 satisfies find_package(mpcabi 0.17.2). README.md:18 calls the C headers 'stable' without any stated policy for 0.x.

Impact: An FFI or dynamically loaded consumer cannot check which version it is bound to. A client and server built from different installs fail at runtime with status_error or a misleading 'does not exist', instead of a clear version message. An install with a bumped ProtocolVersion silently satisfies a project that asked for 0.17.

Proposal: Generate a C-compatible include/mpcabi/version.h from CMake, and keep version.hpp as a header that includes it. Add uint32_t mpcabi_version(void), const char* mpcabi_version_string(void), uint32_t mpcabi_protocol_version(void) and mpcabi_heap_layout_version(void). Use SameMinorVersion until 1.0. Document which headers the stability promise covers.

## [api unverified] [medium] Installed package: Debug and Release archives overwrite each other, and the consumer gate never links a symbol
CMakeLists.txt:231-261; cmake/mpcabiConfig.cmake.in:1-5; scripts/run-windows-full-tests.ps1 (install and consumer steps)

Problem: There is no DEBUG_POSTFIX and no per-configuration install directory. The generated mpcabiTargets-debug.cmake and mpcabiTargets-release.cmake both set IMPORTED_LOCATION to ${_IMPORT_PREFIX}/lib/mpcabi_os.lib, and the same holds for thread and heap. Installing Debug and Release into one prefix keeps both config files but only the archives installed last. The validation script installs Release only. Its consumer is a C++ program whose main() returns 0 without referencing any mpcabi symbol, so mismatched or broken archives still pass, and no Debug or C consumer is built. mpcabiConfig.cmake.in calls check_required_components(mpcabi) but defines no components. As a result find_package(mpcabi REQUIRED COMPONENTS heap) fails even though mpcabi::heap exists.

Impact: With MSVC, a consumer built in whichever configuration was not installed last fails to link with LNK2038 (_ITERATOR_DEBUG_LEVEL / RuntimeLibrary mismatch) as soon as it calls any mpcabi function. The publication gate cannot catch this.

Proposal: Set DEBUG_POSTFIX (for example 'd') on the compiled targets, or install each configuration into its own directory. Set mpcabi_<component>_FOUND for os, thread, rpc and heap in the config file. Make the consumer gate build Debug and Release consumers that call mpcabi_heap_create and mpcabi_last_error_code, plus one consumer written in C.

## [api unverified] [medium] Object permissions and namespace are hard-coded, although SECURITY.md makes access control the application's job
include/mpcabi/heap/c_api.h:44-59; src/os/posix/shared_memory.cpp:72, 80, 91; src/os/windows/shared_memory.cpp:54-62, 102-103; src/thread/windows/shared_sync.cpp:111; SECURITY.md:3-5, 25-26

Problem: SECURITY.md says applications must decide which processes may open endpoint and shared-memory names, and must apply OS-level access controls. No C or C++ API lets them do so. POSIX objects are always created with shm_open(..., 0600), minus the umask. Windows sections are always Local\<name>.<size>, created with a NULL security descriptor. The heap mutex is CreateMutexA(nullptr, ...) in the session namespace. mpcabi_heap_create takes only positional parameters, with no options or flags argument, so permissions, namespace or an open timeout cannot be added without new symbols.

Impact: A daemon that owns a device and runs as a service account cannot share a heap with user processes on Linux: the open fails with EACCES, reported as 'shared heap does not exist'. A Windows service in session 0 is invisible to clients in user sessions. An application that needs a narrower ACL, such as one group or one AppContainer SID, has no way to get it. The README's 'service supervision' and 'device ownership' scenarios need changes inside the library.

Proposal: Add mpcabi_heap_create_ex and mpcabi_heap_open_ex taking a const mpcabi_heap_options* whose first field is size_t struct_size. Include the sizes and base address, a POSIX mode, a Windows SECURITY_ATTRIBUTES* or SDDL string with an opt-in for the Global\ namespace, and an open timeout. Keep the current functions as thin wrappers.

## [api unverified] [low] Inconsistent C naming and header layout
include/mpcabi/heap/c_api.h:44-84; include/mpcabi/c_api/error.h:45-53; src/heap/c_api.cpp:223-248; include/mpcabi/version.hpp

Problem: create/create_at sit next to open_existing_server_heap/open_existing_server_heap_at, which says 'heap' twice and spells out 'existing' and 'server', both implied by open. They pair with destroy rather than close. The _at open variant cannot choose an address. It accepts only the base the server already published, and otherwise returns invalid_argument 'fixed heap base mismatch' (c_api.cpp:239-242), while the C++ layer reports the same condition as ProtocolMismatch. The error API mixes noun-first and verb-first names (mpcabi_last_error_code vs mpcabi_clear_last_error) and repeats words (mpcabi_error_os_error, mpcabi_error_runtime_error). Success is _ok in one enum and _none in the other. Query functions take non-const handles. The two C headers use opposite layouts (mpcabi/c_api/error.h vs mpcabi/heap/c_api.h), there is no umbrella C header, and the only version header has a C++ extension.

Impact: Users have to guess names and include paths. The _at open suggests a heap can be relocated per process, which it cannot. Const-correct C code must cast away const to ask whether a pointer is contained.

Proposal: Adopt mpcabi_<module>_<verb>: mpcabi_heap_create, mpcabi_heap_open and mpcabi_heap_close, and mpcabi_error_last_code, mpcabi_error_last_message and mpcabi_error_clear. Drop the open _at variant or rename it mpcabi_heap_open_expect_base. Take const mpcabi_heap_handle* in queries. Put all C headers in one directory with an umbrella mpcabi.h. Keep the old names as deprecated aliases until 1.0.

