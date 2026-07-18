# Retained PM4 Graph Execution on gfx1151

This document records the implemented design and validation of the retained-PM4 graph path for gfx1151.

## Status and scope

The implementation combines three relevant parts of pwilkin's fork:
- `2f725f1807` (`hip: merge collapsed graph packet batches`): optional merging of collapsed single-stream packet batches.
- `78d1160060` (`fix: prefer selected ROCr headers in HIP build`): selected-ROCr-header integration for the paired HIP build.
- The gfx1151-relevant portions of `04210923fe` (`hip: add retained PM4 graph command lists`): the ROCr vendor API, GFX11 encoder, ROCclr integration, HIP graph selection, tests, and documentation.

The port preserves the existing local PC-sampling, thread-tracing, and late-DSO work.

The GFX11 encoder itself was revised after the first benchmark round. It now mirrors ROCm's own AQL->PM4 compute translation (`projects/rocr-runtime/libhsakmt/src/dxg/wddm/cmd_util.cpp`, `CmdUtil::BuildDispatch()`) field for field, because the packet processor executes a retained list against one shared register file.

The first encoding cached register values across dispatches and, on `UD-Q4_K_XL` prompts of 384-512 tokens, parked the command processor inside the list: the GPU reported 100 % busy at 2900 MHz while drawing 35 W, the CUs were idle (a second process still ran a 2048x2048 GEMM in 0.24 s), one host thread spun in the queue wait, and nothing timed the AQL queue out. See "GFX11 PM4 encoder" for the resulting contract. The GFX12-specific fork change `c4b77ac5cb` was not ported, and `f2d302f951` from `pwilkin/hip-update-fix` was excluded because it targets metadata-prefetch behavior that is not enabled on this machine.

## Design

### Graph parameter and update path

The HIP graph execution path uses the contiguous, aligned parameter storage and explicit overflow/input validation that pwilkin's fork introduced and upstream merged as `2d760bf4a3`. Graph executable updates retain enough topology and node information to distinguish unchanged graphs, parameter-only changes, and structural changes without repeatedly reconstructing all state.

The update path also includes:
- Topology-version tracking and cached update ordering.
- Reusable packet, metadata, and kernarg capture storage.
- Batched AQL packet updates.
- Safe kernarg-slot reuse.
- A shared execution/update lock.
- Recapture when direct packet patching is not valid.
- Disabled-node rebuild handling that preserves dependency waits and completion signals.
- Common packet-refresh handling for kernel, memcpy, memset, event, cooperative, child-graph, symbol, and batch-memory-operation setters.

`hipGraphExecBatchMemOpNodeSetParams` uses the common graph-executable update path, so it does not maintain a separate recapture mechanism. The underlying graph parameter/update rework (`4f1d7ef589`) was merged upstream as `2d760bf4a3` (`fix(clr): fix quadratic case, optimize memory usage`, PR #11069), so the fork no longer carries it. This document keeps the description as the context the retained-PM4 port builds on.

The result is an optimized ordinary AQL graph path as well as the foundation needed to invalidate and rebuild retained PM4 state correctly after graph updates.

### Collapsed graph batch merging

When the existing graph scheduler collapses a graph onto one stream, `DEBUG_HIP_GRAPH_MERGE_COLLAPSED=1` can merge its packet batches into one batch. Merging is deliberately restricted to graphs that are:
- Fully captured.
- Child-graph free.
- Represented by one packet batch per segment.

The merge preserves dependency ordering and inserts the required join behavior when independently rooted segments are concatenated. On this rebase, merging was adapted to upstream PR #12210 (multi-stream child graphs) and PR #17056 (leaf completion signals): `ApplyCollapseSelection()` records `collapsed_to_single_stream_`, the merge runs before `waits_on_parent_entry` / PASS 1 while preserving `segments_.front().stream_id` (for collapsed child graphs inheriting a parent stream), `max_streams_` is updated to `std::max(1, merged_stream_id + 1)`, and `sync_plan_.seg_to_child_entry_hw_event` and `sync_plan_.child_leaf_wait_patches` are resized to size 1. The flag defaults to `0`, so existing collapsed scheduling behavior remains the default.

### ROCr graph command list API

ROCr exposes an optional vendor API in `hsa_ven_amd_graph.h` for:
- Querying graph-command capabilities.
- Creating and destroying opaque command lists.
- Querying materialized command-list information.
- Materializing a command list into a queue-specific vendor packet.

The API is exported by the HSA runtime shared library and is loaded dynamically by ROCclr. If the symbols are absent, the capability query fails, command-list creation fails, or packet materialization fails, HIP continues with its normal AQL submission path.

The API's command-list description carries dispatch packets, dependency kinds, and per-kernel flags. ROCr obtains the code-object kernel descriptor through the loader and uses it to construct the PM4 image without requiring HIP to know the hardware register layout.

### GFX11 PM4 encoder

The retained encoder is implemented for GFX11 and uses code-object metadata to program the compute registers and dispatch packets. It emits the required PM4 setup, dependency, cache-acquire, dispatch, and compute-idle sequences.

The per-dispatch register image follows `CmdUtil::BuildDispatch()`:
- The complete register set is re-emitted for every dispatch (`PGM_LO/HI`, `PGM_RSRC1/2/3`, `NUM_THREAD_X/Y/Z`, `RESOURCE_LIMITS`, `USER_DATA0..5`). The compute register file is shared by every dispatch in the list and the packet processor may rewrite parts of it between dispatches, so a value written for an earlier dispatch is not a valid default for the next one.
- `COMPUTE_PGM_RSRC1.PRIV = 1`. The compiler never sets it (`llvm`'s `SIProgramInfo::Priv` stays 0 for compute kernels) and `BuildDispatch()` sets it for gfx11.
- `COMPUTE_RESOURCE_LIMITS.WAVES_PER_SH = 0x3ff`, i.e. no occupancy throttle, as `BuildDispatch()`.
- `COMPUTE_TMPRING_SIZE` is queue state, not dispatch state: one placeholder is emitted before the first dispatch and patched at materialization time with the queue's current value, so a list neither zeroes the queue's scratch configuration nor depends on it.
- `COMPUTE_DISPATCH_INITIATOR = COMPUTE_SHADER_EN | FORCE_START_AT_000 | CS_W32_EN` for wave32 kernels. `USE_THREAD_DIMENSIONS` (bit 5) must stay clear: `BuildDispatch()` sets it, but with the work-item `DIM_*` encoding used here it makes the packet processor under-dispatch, which `Unit_hipGraph_SimpleGraphWithKernel` catches (the tail of the grid is left unwritten). The hardware default - thread-group dimensions from `COMPUTE_NUM_THREAD_*` - is what applies.
- `COMPUTE_STATIC_THREAD_MGMT_SE0..7` are left alone. They carry the queue's CU mask, the kernel programs them at MQD creation (all CUs for a normal queue), and a `hsa` CU mask cannot be mapped to the per-SE register layout here. Writing all ones would silently widen a CU-masked queue. They are also not contiguous: `COMPUTE_TMPRING_SIZE` sits between SE1 and SE2.

Validation is conservative. The encoder rejects unsupported or unsafe cases, including:
- Dynamic call stacks.
- Unsupported kernel-code properties.
- Invalid code-entry alignment.
- Kernarg preload usage.
- Zero workgroups in any dimension, and grids that are not a whole number of thread groups: such a dispatch produces no end-of-pipe event, and the event write that separates it from the next dispatch would then wait for it forever.
- Excessive LDS allocation.
- Unsupported private-segment and scratch combinations.
- Missing kernarg addresses when required.
- Unverified VMEM-only dependencies.

The encoder has golden-word, dispatch-state, ABI-boundary, LDS, scratch-register and capability-table tests. The capability table reports GFX11 as compile-supported but marks only gfx1151 as runtime-qualified.

### ROCclr materialization

ROCclr adds `GraphPm4Batch` as the backend-neutral retained batch abstraction and `RocrGraphPm4Batch` for the ROCr implementation. The ROCr backend:
- Checks the runtime capability and graph eligibility.
- Converts the flat HIP dispatch packets to the ROCr command-list description.
- Loads kernel metadata and rejects packets that cannot be encoded safely.
- Creates and retains the opaque ROCr command list.
- Queries dispatch count, PM4 dword count, and maximum private-segment size.
- Materializes a queue-specific vendor packet at launch time.
- Submits the packet through the native AQL queue.

Command-list ownership is reference-counted through the graph batch object. Because every list carries the `COMPUTE_TMPRING_SIZE` placeholder, materialization keeps one patched copy of the list per queue (allocated on first use and reused). Scratch-capable lists additionally take the queue's scratch for the lifetime of that copy, so queued work cannot observe resources being reclaimed prematurely.

The retained-PM4 submission path uses upstream's AQL slot-reservation API: `ReserveAqlSlots()` waits for ring space before claiming slots, so the path no longer calls the removed `WaitForQueueSlot()`, and it publishes pending-dispatch and system-scope state through `hasPendingDispatch()` and `ClearStateFlag(kAddSystemScope)`. The fork does not carry its own AQL slot-cap change: upstream merged the equivalent fix as PR #13236 with a regression test (`Unit_hipGraphSegmentOrdering_LongChainBatches`).

Two further upstream changes sit next to the retained path and needed no fork adjustment: the batch path now caps a chunk at half the ring (`min(DEBUG_HIP_GRAPH_BATCH_SIZE, queueSize / 2)`) so a full-capacity chunk is grantable only once the read index has caught up exactly, and CPU-wait markers release the execution lock and wait in `VirtualGPU::CompleteCpuWait()`. The retained path reserves one slot at a time and completes its barrier wait inline, and it was re-verified active after the rebase.

### HIP graph PM4 selection

Retained PM4 is an explicit opt-in optimization. A graph batch must satisfy all of the following before ROCclr attempts materialization:
- `DEBUG_HIP_GRAPH_PM4=1`.
- The runtime reports the exact qualified gfx1151 capability.
- The batch contains at least two dispatches.
- All packets are kernel dispatches.
- No per-dispatch completion signals are present.
- No disabled-node or unsupported graph state requires a fallback path.
- Dispatch profiling is not active.
- Kernel objects and code-object metadata are available.
- Encoder validation succeeds.

PM4 caches are invalidated when AQL batches are rebuilt or graph updates recapture packets. Graph execution and update operations share the relevant lock, and retained command lists and scratch leases remain alive until queued work has completed.

## Eligibility and fallback

The design is fail-closed. A graph that is not provably safe for retained PM4 remains an AQL graph. This includes unsupported kernels, child graphs, non-kernel packets, completion-signal packets, profiling paths, unqualified ASICs, missing ROCr symbols, failed metadata lookup, and failed command-list materialization.

The unqualified override exists as a separate debug flag for development, but it is not used for this machine and is not part of the normal configuration:

```text
DEBUG_HIP_GRAPH_PM4=0
DEBUG_HIP_GRAPH_PM4_UNQUALIFIED=0
DEBUG_HIP_GRAPH_MERGE_COLLAPSED=0
```

The encoder-level rejections above are part of that fallback: a dispatch shape the packet processor cannot retire, or a kernel property the encoder cannot reproduce, sends the whole batch back to AQL instead of producing a list that may stall.

PM4 remains opt-in. On the two target models it is a gain for token generation (+16.7 % on IQ4_NL, +7.8 % on UD-Q4_K_XL) and neutral for prompt processing, but it is a second dispatch path that has to keep matching AQL, so the default stays `0` and the graph test suites are the gate.

## Files and integration points

The main implementation areas are:
- `projects/clr/hipamd/src/hip_graph.cpp`
- `projects/clr/hipamd/src/hip_graph_internal.cpp`
- `projects/clr/hipamd/src/hip_graph_internal.hpp`
- `projects/clr/rocclr/platform/command.hpp`
- `projects/clr/rocclr/device/rocm/rocrctx.cpp`
- `projects/clr/rocclr/device/rocm/rocrctx.hpp`
- `projects/clr/rocclr/device/rocm/rocvirtual.cpp`
- `projects/clr/rocclr/device/rocm/rocvirtual.hpp`
- `projects/clr/rocclr/utils/flags.hpp`
- `projects/clr/rocclr/cmake/ROCclrHSA.cmake`
- `projects/rocr-runtime/runtime/hsa-runtime/inc/hsa_ven_amd_graph.h`
- `projects/rocr-runtime/runtime/hsa-runtime/core/inc/amd_graph_command_encoder.h`
- `projects/rocr-runtime/runtime/hsa-runtime/core/runtime/hsa_ven_amd_graph.cpp`
- ROCr CMake and shared-library export definitions.

Upstream moved HRR playback out of CLR into the standalone `projects/hrr` tree during this rebase, so the fork's `projects/clr/hipamd/src/hrr/playback/CMakeLists.txt` hsa-runtime64 link change was dropped with the file. The standalone tree links `hip::host` and names `hsa-runtime64` only where a test calls ROCr directly.

The focused tests and documentation are:
- `projects/rocr-runtime/rocrtst/suites/functional/graph/graph_command_encoder_test.cc`
- `projects/hip-tests/catch/unit/graph/hipGraphExecUpdate.cc`
- `projects/hip-tests/catch/unit/graph/hipGraphExecBatchMemOpNodeSetParams.cc`
- `projects/hip-tests/catch/unit/graph/hipGraphSegmentOrdering.cc`
- `projects/hip-tests/catch/performance/scenarios/graph/hipGraphCollapseCorrectness.cc`
- `projects/rocr-runtime/runtime/docs/contribution/retained-pm4-command-lists.rst`
- `projects/rocr-runtime/runtime/docs/index.rst`
- `projects/rocr-runtime/runtime/docs/sphinx/_toc.yml.in`

The retained-PM4 documentation records the experimental status, gfx1151 qualification, AQL fallback, scratch and lifetime constraints, fork-author benchmark provenance, and adapted-code licensing information. GFX12-specific retained-PM4 claims are not presented as applicable to gfx1151.

## Build and install integration

The existing private-prefix workflow builds and installs the paired libraries without changing the installer:

```sh
./build_rocr.sh
./build_hip_runtime.sh
```

Both scripts use `ROCM_PATH` as the install prefix and invoke `sync_rocm_sdk_links.py` to update the development-library aliases and remove stale version links. The resulting ROCr and HIP libraries, headers, CMake metadata, and graph API exports are available from the existing Python virtual-environment SDK prefix.

For GPU validation on this machine, `HSA_DISABLE_XDNA=1` is used to bypass the unrelated local XDNA discovery problem. This environment setting is not part of the retained-PM4 design.

## Validation

Graph validation commands (the retained path is opt-in, so the graph tests must be run with it enabled to cover the fork's code):

```sh
./build_rocr.sh
./build_hip_runtime.sh
./build/rocr-runtime-rocrtst/graph_command_encoder_test

DEBUG_HIP_GRAPH_PM4=1 HSA_DISABLE_XDNA=1 \
ctest --test-dir build/hip-tests -j1 -R "^Unit_hipGraph"

DEBUG_HIP_GRAPH_PM4=1 HSA_DISABLE_XDNA=1 \
ctest --test-dir build/hip-tests -j2 -R "^Performance_Graph"

DEBUG_HIP_GRAPH_MERGE_COLLAPSED=1 DEBUG_HIP_GRAPH_PM4=1 HSA_DISABLE_XDNA=1 \
ctest --test-dir build/hip-tests -j1 -R "^Performance_Graph_Collapse"
```

`ctest -R "^Unit_hipGraph"` must run at `-j1`: `Unit_hipGraphStreamPool_InstantiateFootprint` asserts on total device allocation and fails when another test allocates concurrently. The performance group is fine at `-j2`.

Results for the current tree (ROCr and `libamdhip64` 7.18.26485 built and installed from it):
- `./build_rocr.sh`: passed, including ROCr, `rocrtst64` and the KFD test builds.
- `./build_hip_runtime.sh`: passed, including `libamdhip64` and HIPRTC installation.
- ROCr `graph_command_encoder_test`: `7/7` (`Gfx11WordsMatchRedline20474`, `Gfx11VmemBoundaryRequiresVerifiedMetadata`, `Gfx11RejectsUnsupportedAbiShapes`, `Gfx11DispatchStateMatchesBuildDispatch`, `QueueScratchUsesPatchableTmpRingState`, `CapabilityTableQualifiesOnlyGfx1151`, `DynamicLdsIsEncodedAndOverflowRejected`).
- HIP `Unit_hipGraph*` with `DEBUG_HIP_GRAPH_PM4=1`: `461/461` runnable cases passed (5 disabled, 8 skipped). `Performance_Graph*`: `21/21`. `Performance_Graph_Collapse*` with `DEBUG_HIP_GRAPH_MERGE_COLLAPSED=1`: `2/2`. `hipGraphSegmentOrdering|hipGraphCollapse` with the same flag: `5/5`.
- Retained execution is confirmed active rather than falling back. With `AMD_LOG_LEVEL=3` on the `UD-Q4_K_XL` `pp512` workload the runtime logs, 59 times per ubatch and with no `ROCR command-list fallback` line:

```text
[hipGraph][PM4] retained 5 dispatches in 193 dwords, max private 0 bytes
```

Cross-checks performed while fixing the encoder (gfx1151, current tree):
- Initiator bit 3 versus 5: with `USE_THREAD_DIMENSIONS` set, `Unit_hipGraph_SimpleGraphWithKernel` fails (`Mismatch at indx:2048 2048 0`, the tail of the grid unwritten). With bit 3 (the encoding used here) the whole suite passes. Bit 5 is therefore not usable with this `DIM_*` convention.
- Register caching: the previous encoding emitted 130 dwords for a five-dispatch batch and stalled `UD-Q4_K_XL` at `pp512` with `-ub 512`, `-ub 2048`, `-ub 4096` and `-ub 8192` (reproduced in 5 of 5 attempts, and again in 3 of 3 attempts with `--repack 0`). The current encoding completes that workload 3 times out of 3 at `-ub 512` (1573-1596 t/s, 98-104 W peak) and at `-ub 8192`, and the output is byte-identical to the AQL path.
- LDS size is not the difference: CLR sets `group_segment_size = WorkgroupGroupSegmentByteSize() + sharedMemBytes` (`rocvirtual.cpp`, `VirtualGPU::dispatchAqlPacket`), i.e. static plus dynamic, so the encoder's `LDS_SIZE` equals what AQL programs.
- The dependency barrier is encoded correctly: `0x407` is `EVENT_TYPE(CS_PARTIAL_FLUSH=7) | EVENT_INDEX(4)`, the same value `gfx_v9_0_ring_emit_event_write(ring, CS_PARTIAL_FLUSH, 4)` writes.

The validation is intentionally focused on the ported graph and ROCr behavior. It does not run the whole repository test suite. The llama.cpp benchmark below is the target-workload check.

### Qwen3.8-Flash-Next workload benchmark

The three target models are benchmarked with the invocations and the warm-up protocol recorded in `~/llama.cpp/docs/gfx1151/qwen4exp_plan.md` ("Current state" and "Measurement protocol and gates"), which is the single source for the command lines, the per-model `-lzm` mode, the `--shard` PLE argument and the compiler/build provenance. The retained path is the only difference between the two arms: everything runs twice, once with `DEBUG_HIP_GRAPH_PM4=1` and once with it unset. Both arms use `-b 4096 -ub 4096`, `-fa on`, `-ngl 99 -dev ROCm0`, `-lm mmap`.

| Model | Test | PM4 disabled | PM4 enabled | Change |
| --- | --- | ---: | ---: | ---: |
| IQ4_NL | `pp512` @ d0 | 1202.2 | 1234.5 | +2.7 % |
| IQ4_NL | `tg128` @ d0 | 33.94 | 38.00 | +12.0 % |
| IQ4_NL | `pp16384` @ d0 | 1492.7 | 1488.0 | -0.3 % |
| GSQ-RCO-Q2_0 | `pp512` @ d0 | 1074.3 | 1084.6 | +1.0 % |
| GSQ-RCO-Q2_0 | `tg128` @ d0 | 32.42 | 33.20 | +2.4 % |
| GSQ-RCO-Q2_0 | `pp16384` @ d0 | 1278.1 | 1268.5 | -0.8 % |
| UD-Q4_K_XL | `pp512` @ d0 | 1596.3 | 1613.8 | +1.1 % |
| UD-Q4_K_XL | `tg128` @ d0 | 25.43 | 27.20 | +7.0 % |
| UD-Q4_K_XL | `pp16384` @ d0 | 1908.9 | 1919.9 | +0.6 % |

Reading the numbers:
- Token generation is where the retained path pays: it removes the per-packet AQL cost, which was a large fraction of a 26-36 ms token. The size of the gain tracks how much of a token is submission rather than kernel work, which is why IQ4_NL gains 12.0 %, UD-Q4_K_XL 7.0 % and GSQ-RCO-Q2_0 2.4 %.
- Prefill is neutral: +2.7/-0.3 % (IQ4_NL), +1.0/-0.8 % (GSQ-RCO-Q2_0), +1.1/+0.6 % (UD-Q4_K_XL). The retained path removes the per-dispatch AQL cost there as well, but a 512-token prompt is only ~0.32 s and pp16384 is kernel-bound, so it does not show.
- Correctness: with `--temp 0` on a 120-token reproduction prompt, `UD-Q4_K_XL` produces byte-identical text with PM4 on and off (837 characters, identical).
- The retained path is active rather than falling back: with `AMD_LOG_LEVEL=3` the decode workload reports 30 command lists of 33-198 dispatches and no `ROCR command-list fallback` line.
- The first encoding of this path cached registers across dispatches, which cost 130 dwords per five-dispatch list against 193 now, and stalled the command processor on `UD-Q4_K_XL`. The denser stream is not worth re-arming that.

## Optimisation backlog (token generation)

Measurements that frame the backlog (`IQ4_NL` decode, current tree. The token-level host and bandwidth accounting is in `~/llama.cpp/docs/gfx1151/tg_overhead.md`):
- Coverage: 0 encoder rejections and 0 `ROCR command-list fallback` for decode on both models, so every packet batch of a decode graph already runs retained. Widening what the encoder accepts has no payoff on this workload.
- List structure: 30 distinct command lists of 33-198 dispatches, ~38 dwords per dispatch. A token parses on the order of 200k dwords against a command-processor capability of ~1G dwords/s, so encoding density is not a factor.
- Launch API: `hipGraphLaunch` costs a median of 9 us (p90 15 us) and decode issues ~15 launches per token, i.e. ~0.15 ms per token, 0.6 % of a 26 ms token.

Runtime-side ideas, i.e. implementable in this tree:

| idea | mechanism | expected gain | outcome |
| --- | --- | --- | --- |
| Drop the per-dispatch `EVENT_WRITE(CS_PARTIAL_FLUSH)` | removes the compute-idle drain that separates dependent dispatches, 5100 drains per token | unknown, potentially the largest single item | measured: not removable. Without it the run dies with `ROCm error: unspecified launch failure` (`ggml_backend_cuda_synchronize`), because the drain is also what protects the shared compute register file |
| Drop the per-dispatch `ACQUIRE_MEM` | removes the L1 invalidate, 5100 per token | unknown | measured +0.6 %, i.e. inside the run-to-run spread. The per-dispatch acquire costs ~30 ns, and it is needed for WAR reuse of activation buffers, so it stays |
| Skip the leading system `ACQUIRE_MEM` on replay | the list opens with a system-scope writeback+invalidate so host-written kernargs are visible. On a replay of an unchanged list the host has written nothing | 30 full acquires per token | measured -1.2 % (noise). Not implemented. The 29 extra acquires per token are not measurable |
| `COMPUTE_DISPATCH_INITIATOR.DISABLE_DISP_PREMPT_EN` (bit 17) | removes per-dispatch preemption bookkeeping in the MEC. Nothing on this machine preempts a running list | small | measured -0.3 % (noise). Not implemented |
| `COMPUTE_DISPATCH_INITIATOR.TUNNEL_ENABLE` (bit 13) | lets the command processor chain into the next dispatch without returning to the ring | unknown | measured -0.2 % (noise). Not implemented |
| Merge the two lists that a launch produces | halves the leading acquires and doorbells | <= 1 % | not worth the CLR surgery: `hipGraphLaunch` is 0.6 % of a token in total, and `DEBUG_HIP_GRAPH_MERGE_COLLAPSED=1` was measured at 34.95/37.94 t/s against 35.70/38.37 (noise, 30 lists either way) |
| Hazard-aware dependency boundaries | drop the drain/acquire only for edges whose consumer does not read the producer's output | potentially double digits | not implementable at this layer: `VirtualGPU::CreateGraphPm4Batch()` hardcodes `SAME_AGENT_RMW` for every edge and the packet batch carries no buffer information. It also needs the drain for register-file protection, and the AQL path serializes its packets as well, so it is not "restoring AQL's overlap". A real implementation needs per-node buffer analysis in llama.cpp, passed down as dependency metadata |
| Encoding density (`SET_SH_REG_PAIRS`, register cache) | fewer dwords per dispatch | < 1 % | not done: the command processor is not the bottleneck, `SET_SH_REG_PAIRS` is a GC 12.0 feature, and re-introducing a register cache re-arms the wedge whose root cause was never bisected |
| Skip eligibility/validation checks | fewer host-side checks | 0 % | not done: validation runs once per distinct list (30 times per process), not per launch |

The measurements above are from one temporary build with an `HSA_GRAPH_PM4_EXPERIMENT` switch (one flag per row, `IQ4_NL`, `tg128`, `-r 4`, first sample dropped, 38.89 t/s baseline), which was then removed. Every safe knob sits inside the +-1.2 % run-to-run spread, so no runtime-side change was kept: the ordering machinery costs on the order of ~30 ns per dispatch and is not what limits token generation.

What is left in the runtime is the ~0.6 % of a token spent in `hipGraphLaunch` plus the per-list fences, so further work here is not where the gain is. The runtime-side gate for any future change that relaxes ordering or per-dispatch state: the 120-token reproduction prompt (byte-comparison against AQL), `llama-perplexity --chunks 2` on the target models, and the `UD-Q4_K_XL` `pp512 -ub 512` shape, which is the only one that ever wedged.

## Constraints and follow-up

The current design intentionally leaves these constraints in place:
- GFX12 retained PM4 requires a separate architecture-specific design and qualification effort (different packed register map, `COMPUTE_STATIC_THREAD_MGMT_SE8`, and a different `COMPUTE_DISPATCH_INITIATOR` convention).
- PM4 remains disabled by default. AQL is the compatibility and failure fallback.
- Kernels with a non-zero private segment size are still rejected, so scratch-capable batches stay on AQL. The placeholders for that path (patched `COMPUTE_TMPRING_SIZE`, queue scratch lease) are kept, but the `COMPUTE_DISPATCH_SCRATCH_BASE_*` programming and the user-SGPR variants (`dispatch_ptr`, `queue_ptr`, `dispatch_id`, `flat_scratch_init`, `private_segment_size`) are not implemented.
- A wedged AQL queue has no timeout in the kernel (`kfd_hws_hang` covers HWS fences only, and `amdgpu.lockup_timeout` covers kernel-managed rings). Containment would need an amdkfd change and
  is out of scope here.
- Performance claims must be established with target workload measurements. The numbers above are provenance for this machine, not guarantees.
- Installer behavior, model downloads, and unrelated runtime changes remain outside this design.
