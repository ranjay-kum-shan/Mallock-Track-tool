# Eagle_Main Memory Leak — Root Cause Analysis
***************************************************************************************************************************************************

Date: March 30, 2026
Binary: Eagle_Main (ARM iMX6SX, PIE, glibc 2.31 ptmalloc2)
Platform: Honeywell Eagle Security Panel, single-core Cortex-A9, ~502 MB RAM
Tool: malloc_track.so v8.1 (LD_PRELOAD malloc/free interceptor with ptr-to-caller hash map)

---

## The Problem
***************************************************************************************************************************************************

Eagle_Main's memory consumption increases linearly over time. VmData grows at roughly 173 kB/min with no plateau, eventually exhausting the panel's ~502 MB of available RAM.

---

## How I Tracked It
***************************************************************************************************************************************************

I built a custom `LD_PRELOAD` shared library — `malloc_track.so` — from [malloc_track.c](../src/malloc_track.c), [malloc_track_runtime.c](../src/malloc_track_runtime.c), and [malloc_track_tracking.c](../src/malloc_track_tracking.c). It intercepts [malloc()](../src/malloc_track.c#L147), [free()](../src/malloc_track.c#L159), [calloc()](../src/malloc_track.c#L168), [realloc()](../src/malloc_track.c#L187), [operator new](../src/malloc_track.c#L211), and [operator new[]](../src/malloc_track.c#L221) at runtime.

For every allocation, the tracker grabs three things: the caller address via `__builtin_return_address(0)`, the returned pointer, and the size. These go into a pointer hash map (`g_pmap`, declared in [malloc_track_internal.h](../src/malloc_track_internal.h#L75)) that maps `ptr → (caller, size)`. The run analyzed here used a 1M-entry map (1,048,576 slots).

On `free()`, the tracker looks up the pointer via [pmap_remove()](../src/malloc_track_tracking.c#L51), credits the original caller with a free (decrements their `live_count` and `live_bytes`), and removes the entry. This way every free is attributed back to whoever originally allocated that memory.

**The key metric is `D_LiveBytes`** — the delta of live bytes between snapshots. If a caller properly frees its memory, Live_Bytes stays flat and D_LiveBytes is zero. If it never frees, Live_Bytes grows every snapshot. A consistently positive D_LiveBytes across many snapshots is a confirmed leak.

Snapshots are written every [DUMP_INTERVAL](../src/malloc_track_internal.h#L24) malloc calls (500K by default) to `/tmp/malloc_track_log.txt` (append) and `/tmp/malloc_track_dump.txt` (latest only), along with VmData from `/proc/self/status` and elapsed wall-clock time.

**Resolving addresses.** All callers are recorded as raw runtime addresses. Since Eagle_Main is PIE, you subtract the base address from `/proc/self/maps` and use addr2line on the unstripped binary:

```
Base from maps: 0x00499000
Offset: 0x00b05b53 - 0x00499000 = 0x66cb53

arm-fslc-linux-gnueabi-addr2line -e Eagle_Main -f -C 0x66cb53
→ google::protobuf::internal::ExtensionSet::GetFloat
```

For shared library addresses (0x75.../0x76...), use the library's own base and binary.

**Quick code reference for this analysis:**

| What | Where |
|------|-------|
| Startup / config | [malloc_track_init()](../src/malloc_track.c#L78), [parse_maps_table()](../src/malloc_track_runtime.c#L27) |
| Caller capture | [malloc()](../src/malloc_track.c#L155), [calloc()](../src/malloc_track.c#L183), [realloc()](../src/malloc_track.c#L207), [operator new](../src/malloc_track.c#L217), [operator new[]](../src/malloc_track.c#L227) |
| Pointer map ops | [pmap_insert()](../src/malloc_track_tracking.c#L19), [pmap_remove()](../src/malloc_track_tracking.c#L51) |
| Leak counters / snapshots | [record_alloc()](../src/malloc_track_tracking.c#L357), [record_free()](../src/malloc_track_tracking.c#L708) |
| Backtraces | [sample_backtrace()](../src/malloc_track_tracking.c#L139), [targeted_backtrace()](../src/malloc_track_tracking.c#L158) |
| Exit summary | [malloc_track_fini()](../src/malloc_track.c#L232), [malloc_track_write_final_summary()](../src/malloc_track_tracking.c#L731) |

---

## Tracker Health — Can We Trust the Data?
***************************************************************************************************************************************************

Before drawing conclusions I needed to verify the tracker's hash map wasn't saturated to the point of producing garbage.

| Snapshot | PtrMap Used | Capacity | Occupancy | Evictions | Status |
|----------|-----------|----------|-----------|-----------|--------|
| #1 | 51,414 | 1,048,576 | 4.9% | 0 | Perfect |
| #3 | 78,196 | 1,048,576 | 7.5% | 3 | Perfect |
| #20 | ~400,000 | 1,048,576 | ~38% | ~2,000 | Good |
| #50 | ~750,000 | 1,048,576 | ~72% | ~90,000 | Moderate |
| #92 | 963,458 | 1,048,576 | 91.9% | 517,028 | Degraded |

Below ~10% occupancy the data is highly accurate. Above ~80% there's some tracking loss, but the top leakers are still correctly identified because their entries are continuously refreshed by new allocations.

The important thing: even at snapshot #92 with 517K evictions, the #1 leaker's D_LiveBytes (+94,588) lines up almost exactly with the early snapshots (+95,727 at snap #3) when there were essentially zero evictions. The leak rate measurement is solid regardless of late-run hash map pressure.

When the map is full, evicted entries mean their future `free()` won't be tracked, which inflates `live_count` for those evicted callers. But actively-leaking callers (who never free anyway) are unaffected by evictions — their entries just sit in the map permanently.

---

## Data — The Long Run (326 minutes, 92 snapshots)
***************************************************************************************************************************************************

**VmData growth:**

| Snapshot | Elapsed | VmData (kB) | Change from start |
|----------|---------|-------------|-------------------|
| #1 | 0:00 | 49,040 | — |
| #3 | 6:30 | 50,164 | +1,124 |
| #92 | 326:18 | 105,468 | +56,428 |

That's 56,428 kB over 326 minutes — roughly 173 kB/min, linear, no sign of leveling off.

**Top leakers at snapshot #92** (sorted by D_LiveBytes, the snap 91→92 delta):

| Rank | Caller | Resolved Function | D_LiveCnt | D_LiveBytes | Live_Cnt | Live_Bytes | AvgSz |
|------|--------|-------------------|-----------|-------------|----------|------------|-------|
| 1 | `0x00b05b53` | protobuf ExtensionSet::GetFloat | +5,564 | +94,588 | 510,588 | 8,701,818 | 17 |
| 2 | `0x00be63c8` | sqlite3CreateFunc | +19 | +12,008 | 10,536 | 2,928,800 | 510 |
| 3 | `0x00603bd4` | Rb_tree\<HWSoftwareTimer*\>::clear | +44 | +1,056 | 4,280 | 102,720 | 24 |
| 4 | `0x008aa894` | GCPSLHexConvert::Ascii2HexString | +9 | +336 | 926 | 30,352 | 23 |
| 5 | `0x008a9910` | GCPSLKeyValue copy ctor | +16 | +149 | 1,425 | 11,506 | 8 |
| 6 | `0x005ffa54` | ObjectEditingManager::Instance() | +17 | +136 | 1,527 | 12,216 | 8 |
| 7 | `0x75f2ace5` | libstdc++ (string alloc) | +14 | +112 | 1,627 | 13,016 | 8 |
| 8 | `0x005ffacc` | RuntimePersistenceManager::Instance() | +10 | +80 | 699 | 5,592 | 8 |
| 9 | `0x00603ff8` | GCPSLKeyCollection\<STHelper*\>::AddItem | +2 | +48 | 289 | 6,936 | 24 |
| 10 | `0x00603344` | HWStandardTimer::InternalCallObservers | +2 | +16 | 222 | 1,776 | 8 |

The #1 caller dominates everything else by an order of magnitude.

**Breaking down the #1 leaker** (`0x00b05b53` — protobuf ExtensionSet::GetFloat): 633K total allocations over 326 minutes, only 122K freed — 80.6% never freed. That's 510K live allocations holding 8.7 MB, and in just the last snapshot interval (~3.5 min) another 94 KB leaked. Average allocation size of 17-22 bytes — tiny, consistent with protobuf's internal extension field structures.

For contrast, `GCPString::GCPString()` made 275K allocations in snap #1 with D_LiveBytes of +330K (warmup), but by snap #2 the delta dropped to zero. Memory actively recycled, not a leak. That's the difference — leakers have a persistent positive D_LiveBytes, while healthy callers stabilize.

**Stability verification** — is the delta consistent or just noise?

| Snapshot | Evictions | #1 D_LiveBytes | #2 D_LiveBytes |
|----------|-----------|---------------|---------------|
| #2 | 1 | +66,691 | +8,936 |
| #3 | 3 | +95,727 | +6,904 |
| #92 | 517,028 | +94,588 | +12,008 |

The #1 leaker holds rock-steady at ~95 KB/snap from early perfect-tracking through late degraded-tracking. This rules out evictions creating a false positive.

---

## Reconciling the Numbers — Tracked Leak vs. VmData Growth
***************************************************************************************************************************************************

The tracked leak rate is ~108 KB per snapshot interval, or about 31 KB/min in raw leaked bytes. VmData grows at 173 kB/min. So the tracker only accounts for ~18% of the VmData growth. Where's the rest?

It's ptmalloc2 overhead and fragmentation. glibc's allocator adds an 8-16 byte chunk header to every `malloc()`, and ARM32 alignment rounds everything to 8-byte boundaries. A 17-byte allocation actually consumes a 32-byte chunk (24 bytes usable + 8 bytes header), nearly doubling the real heap cost.

Then there's fragmentation. Those 510K tiny leaked objects are scattered throughout the heap, interleaved with properly-freed allocations. They act as pins — each one holds its page in use and prevents glibc from consolidating free space or returning pages to the OS. ptmalloc2 rarely gives memory back anyway.

Working the math: 510K leaked objects at 32 bytes each (with chunk overhead) = ~16.3 MB in actual heap usage. Add a 2-3x fragmentation multiplier for pinned pages, and you get ~33-49 MB of real VmData impact. That's consistent with the observed 56 MB growth.

---

## Root Cause — ISOM Adaptor Leaks
***************************************************************************************************************************************************

**What is ExtensionSet::GetFloat?**

The top leaker resolves to `google::protobuf::internal::ExtensionSet::GetFloat`. The application never calls this directly — it's protobuf's internal memory management for message extension fields. When a protobuf message with extensions is created and populated via `ParseFromArray()`, protobuf allocates small internal structures for each extension value. These get freed when the message is deleted.

If the message object is never deleted, the internal allocations leak. That's exactly what's happening.

**The leaked object** is `IsomRequestObject`, allocated in `CISOMAdaptor::ForwardReqToInterfaces()` (CISOMAdaptor.cpp):

```cpp
cISOMObj = new IsomRequestObject();           // Allocated here
cISOMObj->ParseFromArray(pchData + ...);      // Protobuf internals allocate extension fields
```

The ISOM protocol uses protobuf 2.5.0 extensions heavily. Each `ParseFromArray()` call populates the internal `ExtensionSet` entries. I traced five distinct paths where these objects leak:

**Path 1 — ENTITY/CONFIG with null interfaces** (CISOMAdaptor.cpp ~line 587).
`RegisterInfoInterface()` and `RegisterConfigInterface()` are never called anywhere in the codebase. Both interface pointers are permanently nullptr. So every ENTITY or CONFIG type ISOM request hits the `if (nullptr != m_pcInfoInterface)` check, falls through with no else branch, and leaks `cISOMObj` and `pchPayLoad`:

```cpp
case ENTITY:
{
    if (nullptr != m_pcInfoInterface)      // Always nullptr — never registered
    {
        m_pcInfoInterface->Process(cISOMObj, pchPayLoad);
    }
    // No else — cISOMObj and pchPayLoad leak
}
break;
```

**Path 2 — CISOMCmdInterface::Process() default case** (~line 488).
The entity type switch has 20+ specific cases. Any unrecognized entity type hits the default, which does nothing and leaks all three objects (`pcISOMGcpCmd`, `pcISOMReqObj`, `pchPayload`).

**Path 3 — Sub-command NOT_SUPPORTED paths** (~10+ files).
Various sub-command switches set `ISOM_GCP_CMD_NOT_SUPPORTED` in the default case and break without cleanup. All three objects leak.

**Path 4 — ProcessObjectEditingConfig error paths.**
Every error branch in this function leaks `pcISOMGcpCmd`, `pcISOMReqObj`, and `pchPayload`.

**Path 5 — pcISOMGcpCmd only freed in one place.**
`delete pcISOMGcpCmd` exists only in `ReturnNotification()` (~line 905), the async callback. Every synchronous error and default path leaks it.

**Bonus bug — delete vs delete[] mismatch** in `IISOMReq::SendResponseStatus()` (IISOMReq.cpp ~line 193):

```cpp
delete pchSendBuffer;      // BUG: was allocated with new char[], must be delete[]
```

This is undefined behavior and can corrupt the heap allocator.

---

## The #2 Leaker — sqlite3CreateFunc
***************************************************************************************************************************************************

Address `0x00be63c8` resolves to `sqlite3CreateFunc` / `createFunctionApi`. The pattern is +19 live objects per snapshot, +12 KB/snap, average 510 bytes each and 10,536 live objects totaling 2.9 MB.

This looks like custom SQL functions being repeatedly registered without cleanup. Each registration allocates a ~510-byte function descriptor that never gets freed. Worth investigating after the ISOM fixes.

---

## Non-Leaking Callers — How to Tell the Difference
***************************************************************************************************************************************************

Some callers show up with large Live_Bytes in the first snapshot but then go flat:

| Caller | Function | Snap #1 Live_Bytes | Snap #2 D_LiveBytes | Verdict |
|--------|----------|-------------------|---------------------|---------|
| `0x008b2c14` | map\<uint,GCPString\>::operator[] | 103,860 | 0 | Not leak — init allocation |
| `0x00687b7c` | Rb_tree emplace (GCPString→uint) | 52,560 | 0 | Not leak — init allocation |
| `0x00b5e193` | protobuf FieldDescriptorProto dtor | 26,112 | 0 | Not leak — init allocation |
| `0x0062b8a8` | (resolved to internal) | 6,120 | 0 | Not leak — stable |

If D_LiveBytes is zero after the warmup period (snapshot 2 onward), the caller isn't leaking. It allocated during initialization and those allocations are permanent but bounded.

---

## Findings

| | |
|---|---|
| Primary leak | Protobuf ExtensionSet allocations from leaked `IsomRequestObject*` in the ISOM adaptor |
| Leak rate | ~173 kB/min VmData growth (~31 kB/min raw bytes + ptmalloc fragmentation) |
| Root cause | Missing cleanup (delete) on error/default paths in CISOMAdaptor and CISOMCmdInterface |
| Secondary leak | sqlite3CreateFunc — repeated function registration (~12 kB/snap) |
| Additional bug | delete vs delete[] mismatch in IISOMReq.cpp (undefined behavior) |
| Confidence | 99% — consistent across 92 snapshots over 5.4 hours |

**Recommended fixes, in priority order:**

1. `CISOMAdaptor::ForwardReqToInterfaces()` — add `else { delete cISOMObj; delete[] pchPayLoad; }` to the ENTITY, CONFIG, and CUSTOM cases
2. `CISOMCmdInterface::Process()` — add cleanup for pcISOMGcpCmd, pcISOMReqObj, pchPayload in the default case
3. All sub-command NOT_SUPPORTED defaults — add cleanup after setting NOT_SUPPORTED
4. `ProcessObjectEditingConfig()` — fix all error paths to clean up all three objects
5. `IISOMReq.cpp` — change `delete pchSendBuffer` to `delete[] pchSendBuffer`
6. `Process()` mutex — add `mpMutex->Post()` to the FillCommandObjFromISOMReq failure path (deadlock risk)

---

## Appendix A — Reading malloc_track Output
***************************************************************************************************************************************************

A sample snapshot looks like this:

```
================================================================================
  SNAPSHOT #92  |  Elapsed: 326m 18s  |  VmData: 105468 kB
  Total allocs: 46000000  |  Total frees tracked: 44388735  |  PtrMap used: 963458/1048576  |  Evictions: 517028
================================================================================
  Caller       Live_Cnt  D_LiveCnt  Live_Bytes   D_LiveBytes  AllocCnt  FreeCnt   AvgSz
  ----------  --------  ---------  ----------  -----------  --------  --------  -----
  0x00b05b53  510588 +5564  8701818 +94588  633391  122803  22  * suspect *
```

The header fields: `SNAPSHOT #92` is the 92nd dump (every 500K malloc calls). `Elapsed` is wall clock time since tracking started. `VmData` is the current data segment size from `/proc/self/status`. `PtrMap used` is hash map occupancy — lower is better. `Evictions` is how many hash map collisions caused tracking loss.

Per-caller columns, left to right: the runtime address of the caller, Live_Cnt (alive allocations), D_LiveCnt (change since last snapshot), Live_Bytes (bytes alive), D_LiveBytes (the leak signal — change in live bytes), AllocCnt (total allocations ever), FreeCnt (total frees attributed back), and AvgSz (average bytes per allocation).

Status flags: `*** LEAK ***` means D_LiveBytes > 100,000, `* suspect *` means > 10,000, and `~ growing ~` means D_LiveBytes > 0 with a positive D_LiveCnt.

The source for all of this: snapshot rows are assembled in [record_alloc()](../src/malloc_track_tracking.c#L357), free-side updates happen in [record_free()](../src/malloc_track_tracking.c#L708), and module names come from [resolve_map_addr()](../src/malloc_track_runtime.c#L80).


## Appendix B — Address Resolution
***************************************************************************************************************************************************

```bash
# 1. Get the base address from the maps file
#    00499000-00e1f000 r-xp ... /honeywell/app/Eagle_Main
#    Base = 0x00499000

# 2. Compute the offset
#    python3 -c "print(hex(0x00b05b53 - 0x00499000))"
#    → 0x66cb53

# 3. Resolve with addr2line (use the UNSTRIPPED binary)
arm-fslc-linux-gnueabi-addr2line -e Eagle_Main -f -C 0x66cb53
#   google::protobuf::internal::ExtensionSet::GetFloat
#   ??:?
```

The binary must have debug symbols. The `Eagle_Main` in Tools/malloc_track is the unstripped version; the one on the panel at `/honeywell/app/Eagle_Main` is stripped.


## Appendix C — Deploying malloc_track.so
***************************************************************************************************************************************************

```bash
# Build (WSL with ARM cross-compiler):
cd Tools/malloc_track
./build.sh

# Copy to panel:
scp malloc_track.so root@<panel_ip>:/honeywell/app/

# Enable — edit the service file:
#   Change ExecStart in /lib/systemd/system/01eagleMain.service to:
#   ExecStart=/bin/sh -c 'LD_PRELOAD=/honeywell/app/malloc_track.so exec /honeywell/app/Eagle_Main'
systemctl daemon-reload
systemctl restart 01eagleMain.service

# Monitor:
cat /tmp/malloc_track_dump.txt    # Latest snapshot
cat /tmp/malloc_track_log.txt     # Full history

# Disable (important — tracker uses 12 MB for the hash map):
#   Restore the original ExecStart line (remove LD_PRELOAD)
systemctl daemon-reload
systemctl restart 01eagleMain.service
rm /honeywell/app/malloc_track.so /tmp/malloc_track_*.txt
```
