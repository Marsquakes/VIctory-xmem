# Windows 11 port experiment

**Status: diagnostic prototype only.** The original Linux runtime is unchanged.
This is not a playable Windows port and does not bypass the existing unified
memory requirement.

## Diagnostic tests

The standalone probe uses stock Windows Direct3D 12, with no game files or
driver modifications. It reports GPU upload heap support on an AMD adapter,
attempts an allocation and CPU map, and checks whether a shared system-memory
section can be opened as a D3D12 heap with a UAV-capable buffer. GPU copies
verify visibility in both directions across two CPU aliases. Version 2 also
maps a third view at a fixed CPU virtual address, unmaps and remaps it while
the GPU resource stays alive, then dispatches a compute shader directly over
the shared buffer and verifies the result through all three aliases.

Download the Windows probe build artifact if available, extract it, and
double-click run-probe.cmd. The result is saved as probe-result.txt.
Alternatively, build locally with build.cmd (Visual Studio C++ Build Tools
and a recent Windows SDK required).

A pass is evidence for a **system-memory** backend only. It does not establish
arbitrary GPU-local VRAM aliases, general shader correctness, sparse binding, page migration,
or performance. GPU-upload heaps are CPU-write/GPU-read resources, not a
drop-in implementation of bidirectional console memory.

## Port milestones

1. Verify the probe on actual AMD Windows hardware. A hosted CI runner only
   establishes compilation, not hardware support.
2. Evaluate fixed-address section aliases (MapViewOfFile3), GPU shader writes,
   synchronization, unmapping and remapping lifetimes, and GPU VA stability.
3. Implement a separate native Windows backend behind the existing um API;
   preserve the Linux RADV implementation. Do not bypass um::require or
   simulate success for unsupported mappings.
4. Investigate GPU-local caching and explicit transfers for suitable resources;
   use GPU-upload heaps for compatible read-only GPU workloads where beneficial.
5. Add a game launcher only after correctness tests and actual hardware testing.

Relevant upstream code: crates/victory-gpu/src/um.rs, um/lazy.rs,
um/residency.rs, inplace.rs and crates/victory-hle/src/modules/xmem.rs.

Microsoft API references:
- https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12device3-openexistingheapfromfilemapping
- https://learn.microsoft.com/en-us/windows/win32/api/d3d12/ne-d3d12-d3d12_heap_type

No native Windows game build or performance improvement is claimed.

## Hardware validation (RX 7900 XTX, Windows 11)

User-reported v1 and v2 results: all checks passed, including GPU-upload heap
creation, bidirectional shared system-memory visibility, same-section fixed
alias remapping and actual compute shader read/modify/write. These are not
VRAM alias tests.

Version 3 extracts a native system-memory pool and fixed-page alias primitive
into `tools/windows-memory-probe/native_pool.h`. It tests remapping one CPU
address to different offsets and pools, resolving the new GPU virtual address,
retaining the old backing via a resource reference, and rejecting cross-page
lookups. It is not wired into the Rust game runtime. Existing shaders assume
large contiguous title-address mirrors, so a pool-aware GPU translation layer
and synchronization/lifetime design are still needed. The v3 test checks CPU
aliasing and address resolution, not shader dispatch after switching pools.

## Rust integration groundwork

All v3 checks also passed on the target RX 7900 XTX (user-reported).
The native pool and alias implementation now lives in `crates/victory-gpu/src/um/native_windows.rs` behind the `native-windows-memory` Cargo feature. This is compile-only integration, not an active backend. CI checks the GPU crate with this feature enabled. The original RADV path remains the only game runtime backend. No new hardware test is requested for this commit; the next milestone is guest-to-GPU address translation and lifetime integration.

## Native runtime build and launcher groundwork

The Windows Rust module passed cargo check in CI. The new translation table
resolves disjoint guest page ranges into contiguous backing-pool spans, retaining
strong resource references and rejecting holes. It has deterministic unit tests.
It is not yet wired into the GPU command or shader address paths. The full Windows
runtime build and launcher are developed in CI, but deliberately marked
**not playable**. The launcher asks the runtime for its native-backend status
before allowing a game launch; the current runtime returns not ready. No fake
success or removal of the existing RADV startup check.

## Native shader directory bridge

The native translation table can now produce the existing `SLOT_MEMORY` shader ABI: a relative raw UAV descriptor index and an offset for each guest page. Views are split at 128 MiB boundaries, identical backing views are reused, and the reserved null entry and descriptor budget are enforced. The snapshot owns pool references, and exposes methods for writing a fresh descriptor run and a fresh directory. It is not yet selected by the live submission path: HLE mapping events, per-submission directory allocation/fence retirement, buffer and texture paths, and optional VRAM caching still need integration. The original startup guard remains enabled.
