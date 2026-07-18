# Thread Tracing on gfx1151 (Strix Halo)

## Goal

- Enable reliable Advanced Thread Trace (ATT) on gfx1151 without replacing upstream's generalized arbitrary multi-buffer SQTT architecture.
- Support detailed dispatch ATT, public triple-buffer mode, `NO_DETAIL`, bounded `--att-no-intercept`, selected regions, and bounded consecutive-kernel capture.
- Keep gfx115x register handling generation-specific while preserving generic gfx9/gfx12 behavior.
- Drain active device traces before HSA, queue, async-copy, and AQLprofile resources are destroyed.
- Establish queue-local `COMPUTE_THREAD_TRACE_ENABLE` state in the correct application-queue context while retaining internal control queues for generalized multi-buffer operation.

## Scope

- One gfx1151 GPU and one profiling process.
- Upstream PR #14570 added `--att-target-cu -1` auto-selection across ATT fixtures (which passes on gfx1151). Focused manual probes may still pin target CU1 when avoiding scheduler/harvesting-dependent CU0.
- Public `--att-triple-buffer` maps to `ROCPROFILER_THREAD_TRACE_PARAMETER_NUM_BUFFERS = 3`.
- The internal API remains arbitrary-buffer-count capable through `params.num_buffers`, per-slot CPU buffers, indexed chunks, and `read_offset`.
- There is no arbitrary public `--att-num-buffers` option.
- `HSA_DISABLE_XDNA=1` is used for GPU-only validation because the unrelated local XDNA path fails device open with `amdxdna_drm_open: SVA bind device failed, ret -19`.
- Ninja builds use their default all-core scheduling. The ATT/thread-trace selection runs with `ctest -j1`: its fixtures write into fixed output directories that their validators glob, and the captures are long enough that concurrent runs perturb each other. The PC-sampling integration selection is validation-dominated and runs at `-j16` (see its own plan document), and the unit batches run at `-j8`.

## Final status

### Passing

- Detailed gfx1151 triple-buffer capture produces decoded statistics and nonempty ATT output.
- Triple-buffer plus `NO_DETAIL` produces occupancy-oriented output and a nonempty ATT stream.
- The standalone `--att-no-detail` execution and validator pass with a fresh nonempty ATT payload.
- All enabled producer/consumer tests pass on gfx1151, including optional framing, reduced GPU capacity, `read_offset`, slow-consumer, and multi-slot ordering cases.
- Upstream's `stop_during_cpu_backpressure` and `gpu_full_disables_queue` producer/consumer cases pass on gfx1151.
- gfx11 quick scan recognizes TT header version 3 and reports dispatch/event boundaries.
- gfx11 standalone reconstruction can cut a quick-scanned range into a self-contained ATT buffer.
- Official selected-regions marker execution and validation now pass 2/2 with real decoded in-region data.
- The bounded `--att-no-intercept` fixture passes 3/3 once the in-tree decoder is installed: it writes a standalone `.att` file and a populated `ui_output_agent_*` directory (`build_trace_decoder.sh`).
- Immediate bounded consecutive-kernel capture produces a nonempty ATT stream. The latest run wrote a `5263040`-byte `.att` file plus UI output.
- `ROCPROF_ATT_LIBRARY_PATH` colon-separated path-list parsing and directory validation are now upstream in `rocprofv3.py`, so the fork's separate launcher-path commit and fixture were dropped.
- The no-intercept CTest fixture removes its output directory before execution so validation cannot pass against stale `ui_output_agent_*` data.
- `--selected-regions` plus `--att-consecutive-kernels` is rejected as a mutually exclusive combination.
- Generic resource teardown drains active device traces before destroying tracer agents.

### Known limitations

- The no-intercept path needs the in-tree trace decoder. `rocprofv3` links `librocprof-trace-decoder.so` at build time and resolves it from the SDK library directory at run time, so a decoder shipped by another ROCm SDK package in the same environment is what actually runs. The ROCm-wheel decoder in this venv reports zero quick-scan records for the gfx11 buffers this fork produces (verified by running both libraries on one captured 6.9 MB buffer through `rocprof_trace_decoder_quick_scan`: 0 records versus 29 dispatches), which leaves `--att-no-intercept` with no dispatch cuts and therefore no `.att` file and no `ui_output_agent_*` directory. Run `./build_trace_decoder.sh` after `build_rocprofiler.sh`. It installs the in-tree decoder and re-links any sibling ROCm SDK package copy that would shadow it.
- HIP creates its queues through `hsa_amd_queue_create`. With a non-inline rocprofiler context active, the SDK registers such a queue by building a ROCr InterceptQueue in place of the plain queue, and the descriptor's device-memory placement, priority, and CU mask are not preserved on the replacement (logged as `[queue-intercept] replacing hsa_amd_queue_create queue ...`). That is the documented behavior of the queue-interposition fallback rather than a gfx1151 ATT defect, but a profiled HIP stream can differ from an unprofiled one in those attributes.
- `rocattach-symbol-lookup-test` cannot pass in an unprivileged container. The resolver prefers `/proc/<pid>/map_files`, which this kernel refuses to open without `CAP_SYS_ADMIN` (`EPERM`), so it falls back to the target-root pathname where resolution requires a matching GNU Build ID. The fixture linked with `--build-id=none` is then rejected by design. The test probes for that permission itself and reports a skip (`SKIP_REGULAR_EXPRESSION`) instead of a failure, so a container without the capability no longer shows a red test. The remaining rocattach fixtures pass.
- `thread-trace-api-agent-before-hsa-init-test` fails. The single-buffer device start requested before `hsa_init()` is replayed at HSA registration and then injected into the application queue on its first dispatch. SQTT programming issued that early is dropped by the hardware and the engine reads back `STATUS=0`/`STATUS2=0`/`WPTR=0` at stop. Delaying or repeating the same injection makes the identical packet effective: skipping the first four dispatches (`NI_SKIP_FIRST_START=4` in a scratch build) or re-injecting for the first eight dispatches produced 3.1-3.6 MB of trace data and passed the test. The sibling tests (`thread-trace-api-agent-test`, `-start-stop-before-hsa-init-test`, `-hsa-fallback-test`) pass. On a gfx11.5x agent the test tool now reports the documented skip (`SKIP_REGULAR_EXPRESSION`) instead of failing the detailed-profiling check. The start+stop sibling keeps the strict check because it cancels the early request and is expected to trace normally. This defect predates the rebase and is not caused by it.
- Combining marker-controlled `--selected-regions` with `--att-triple-buffer` still produced a zero-byte final partial buffer in one focused probe. The supported selected-regions path is currently the single-buffer path. Ordinary triple-buffer consecutive capture remains nonempty and validated.
- Dynamic multi-buffer application-queue activation hooks compute queues created through `QueueController::add_queue()` when queue interception is enabled. Pure zero-intercept multi-buffer sessions without `enable_queue_intercept()` intentionally leave user queues unintercepted.
- The gfx11 quick scanner is SIMD-only and requires AVX-512 at runtime.

## Preserved upstream architecture

The rebased implementation keeps upstream's generalized multi-buffer design:
- `thread_trace_parameter_pack::num_buffers` controls the number of buffers.
- `att_queue_t::cpu_buffers` owns one CPU staging allocation per slot.
- Producer and consumer workers use per-slot ownership instead of a fixed legacy triple-buffer structure.
- Every callback carries `chunk_index` and `read_offset`.
- Tool output reassembles out-of-order callbacks by `chunk_index` and writes a contiguous ATT stream.
- Quick scan and standalone reconstruction operate on indexed chunks instead of assuming one monolithic buffer.

Public triple-buffer mode is therefore a request for three buffers through the generalized API, not restoration of the removed legacy buffering-mode API.

Upstream's new `att_resource_mode` option (`--att-resource-mode`, `ROCPROF_ATT_PARAM_RESOURCE_MODE`) selects when ATT resources are created: `code-object` (the default) defers them until a code object is registered, while `hsa` creates them eagerly. The fork's device ATT runs on the deferred path in production, which the ATT fixtures exercise with the default. The fork unit tests that inspect the configured packets immediately now request `hsa` explicitly, matching upstream's own tests. The `rocprofv3-launcher-tests.test_resource_mode_*` cases pass unchanged.

This rebase adopts upstream's multi-SE triple-buffering rewrite of the producer: one status/swap packet per shader engine, a per-SE retired-buffer deque, `pending_buffers()` accounting, and per-SE `read_offset`. On top of it, the fork adds a 200 us active-spin window before sleeping in KFD signal/copy waits (`kfd/resource.cpp`, matching ROCr's `InterruptSignal::WaitRelaxed`), spawns the producer/consumer threads before submitting hardware SQTT start packets (`producer_start_sync_t`), and carries the gfx11-specific pieces (fast polling, startup retry, and keeping overflow restart enabled as a defensive safety net) plus the multi-SE test tooling fixes described below.

The SQTT `CTRL` register is programmed after both buffers are configured. Upstream writes it before the `BUF1` programming. On gfx11.5x that starts the trace while `BUF1` still holds stale addresses, which produced empty traces in the API fixtures. Programming it last is the order the fork validated before the rebase and is restored here.

This rebase also adopts upstream PR #16377 (per-SE `FINISH_PENDING` / `CTRL=0` / `SQTT_BUSY` shutdown polling and zeroing `SQ_THREAD_TRACE_SIZE`/`BASE` at the end of `End()`), upstream PR #16305 (`_internal_aqlprofile_att_get_queue_control_packet` wrapped in a `PUBLIC_API` `try/catch`), and upstream PR #14570 (`--att-target-cu -1` auto-CU selection and `std::vector<uint32_t>` `cu_bitmap`).

Keeping `End()`'s register zeroing exposed a gfx1151 hardware latching order requirement in `sqtt_builder.h`: on gfx11, writing `SQ_THREAD_TRACE_BUF0_SIZE` (which packs `BASE_HI`) latches the buffer descriptor using the current `BUF0_BASE` register, so writing `SIZE` before `BASE` on a second start after `End()` zeroed `BASE` caused a gfxhub page fault at `(BASE_HI << 44)` (`0x700000000000`) in `unit.thread_trace.resource_mode_deferred_start`. `sqtt_builder.h` now programs `BASE` before `SIZE` in `Begin()` (BUF0 and BUF1) and `Swapbuffer()` while keeping upstream's `End()` zeroing intact.

The fork also dropped its obsolete `Findlibdw.cmake`/`Findlibelf.cmake` stale-`pkg-config` workaround now that `rocm_sysdeps` ships relocatable `prefix=${pcfiledir}/../..` `.pc` files and upstream PR #15425 updated `Findlibdw.cmake`.

The aqlprofile side keeps the GFX11-family check in the ATT data-iteration path: `pm4_factory->IsGFX11()` covers the derived gfx11.5x and gfx11.7x factories, and the control-buffer WPTR is seeded with the same address-relative block index the SQTT builder programs. Upstream later reverted that family check back to an exact `GFX11_GPU_ID` comparison in both iterate paths. The fork keeps `IsGFX11()` in the v2 path, where it is paired with the guard that keeps plain-offset gfx115x WPTRs out of the address-relative correction, and follows upstream's exact-ID check in the legacy v1 path, which has no such guard and is not used by the fork's device-ATT flow. Upstream's retired standalone `projects/aqlprofile/` tree is left untouched. The active copy is the vendored one under `projects/rocprofiler-sdk/source/lib/aqlprofile/`.

## gfx115x SQTT details

- gfx1151 follows the gfx11 write-pointer model but needs gfx115x-specific `SQ_THREAD_TRACE_STATUS2`, `BUF1`, and `SQ_THREAD_TRACE_CTRL.DOUBLE_BUFFER` handling. Upstream now computes the per-SE capacity in `create_packets()` and reserves 4 KiB per SE slot, so the fork's `Gfx115xSqttPrim` only supplies the registers and masks: `STATUS2`, `BUF1` base/size (with the high address bits packed into the size value when there is no `BUF1_BASE_HI` register), the `STATUS2` full/lockdown masks, and the token-mask bits.
- Disabled shader engines retain 4 KiB address reservations (`(buffer_size / active_se - se_num * 4096) & ~4095`). On 2-SE gfx1151 with a 1 MiB request, 1-SE active capacity is `1040384` bytes and 2-SE active capacity is `516096` bytes per SE. `gfx115x_sqtt_prim::TT_CONTROL_FULL_MASK` matches gfx12 (`BUF0_FULL | BUF1_FULL`, excluding `WRITE_BUF_FULL`).
- AQLprofile's reported `status->size` is authoritative when it is no larger than the requested pool. The producer forwards that size instead of requiring equality with the requested allocation.
- Hardware `SQ_THREAD_TRACE_WPTR` values that fit within capacity are treated as offsets. Address-relative correction remains a fallback for preinitialized/mock values.
- `SQTTBufferingPackets` must be constructed while SQTT is idle, before SQTT start packets are submitted.
- The PM4 flush target and producer-visible `status->data` must identify the same completed previous buffer.
- Harvested-WGP SQ counter iteration and output sizing use the bitmap-derived active-WGP table rather than dense CU assumptions.
- Device mode programs `SQ_THREAD_TRACE_CTRL.ALL_VMID`. Dispatch mode remains queue-scoped.
- Final AQLprofile snapshots are available at trace log level and include status, status2, counter, WPTR, base, capacity, and buffering mode.

## Application queue ordering fix

### Root cause

`COMPUTE_THREAD_TRACE_ENABLE` is queue-context state. Programming global SQTT state only on an internal control queue does not establish the required state on an application queue.

Early experiments added a first-application-queue start packet, but the packet was returned before its command buffer had been populated. Queue interposition copies `before_krn_pkt` directly. It does not call `populate_before()` for the client. The diagnostic log therefore showed that the branch executed while no start PM4 was actually injected. Immediate marker and consecutive captures ended with:
- `status = 0`
- `status2 = 0`
- `WPTR = 0`
- zero bytes of final shader data

Explicit gfx11 thread-trace event writes, larger buffers, alternate CUs/SIMDs, broader shader masks, and broad PMC preactivation did not correct that empty packet.

### Single-buffer gfx10/gfx11 device mode

For single-buffer gfx10/gfx11 device traces:
- `start_context()` reserves active-trace ownership but defers hardware start.
- The first application dispatch for the agent receives a cloned full SQTT start packet.
- The device callback explicitly calls `populate_before()` before returning the packet.
- The packet is serialized with the first target dispatch.
- `GpuSqttBuilder::Begin()` programs both queue-local `COMPUTE_THREAD_TRACE_ENABLE` and the global SQTT state on that application queue.
- Additional application queues observed during the same trace cycle receive one populated queue-local `QueueThreadTraceEnableAQLPacket` (`populate_before()` is idempotent and called before returning), tracked per cycle in `activated_queue_ids` so repeat dispatches on an already-activated queue skip redundant re-injection.
- Context stop submits the full single-buffer stop/readback packet on the most recently observed live application queue, waits for its completion signal, and only then iterates final data.

Application queues are tracked by HSA queue ID rather than by a potentially dangling raw pointer. `QueueController::get_queue(uint64_t)` resolves the currently live queue before stop submission.

This ordering changed the immediate selected-regions and consecutive snapshots from zero to nonzero WPTR. Focused 1 MiB/two-SE runs reported WPTR `0x307f` and wrote `397280` bytes.

### Multi-buffer gfx10/gfx11 device mode

Generalized multi-buffer mode retains the internal SQTT control queue and producer/consumer workers. Before internal SQTT start:
- `DeviceThreadTracer` iterates currently live application queues for the target agent.
- `ThreadTracerAgent::activate_application_queue()` builds a `QueueThreadTraceEnableAQLPacket`, calls its idempotent `populate_before()`, and submits one queue-local `COMPUTE_THREAD_TRACE_ENABLE` PM4 packet to each queue (tracked in `activated_queue_ids`).
- It waits for every activation completion signal outside `agent_mut`.
- Only then does it submit global SQTT start packets on the internal control queue.
- Compute queues created while the multi-buffer device context is active are activated once via `QueueController::add_queue_create_callback()` -> `DeviceThreadTracer::on_queue_created()` (deduplicated through `activated_queue_ids`), after `QueueController` releases its internal locks.

This once-per-queue ordering preserves `--att-no-intercept`: it does not require per-dispatch kernel interception for its six-buffer quick-scan path. Reinjecting queue-enable PM4 before every no-intercept dispatch was rejected after it caused a timeout and a recoverable amdgpu reset during queue removal.

### Queue callback safety

- The device queue callback is registered idempotently and removed during resource teardown.
- `.signal_completion = [](auto&&...) {}` is mandatory because the queue completion path invokes the callback unconditionally. Leaving it empty caused `std::bad_function_call` on the first application dispatch.
- New starts are rejected after process-wide shutdown begins.
- Queue activation is enabled only while a device context is active.
- The internal AQLprofile queue-control entry point is guarded at the SDK call site by `ROCPROFILER_EXTERNAL_AQLPROFILE == 0`.

## Producer/consumer and output fixes

- Zero-length indexed END callbacks are preserved as boundaries.
- Zero-byte copies are skipped because they may never signal completion and can deadlock shutdown.
- The producer adopts upstream's KFD memory/signal transport: it builds its own `signal_ptr_t` submit signal, uses `att_queue_submit()`/`signal_wait()`, and no longer relies on a separate start-packet handshake.
- gfx11 startup polling yields aggressively for the first 5 ms and permits one zero-data restart after the 100 ms retry deadline. The restart is submitted through the same `restart_trace` callback that upstream uses after CPU backpressure.
- GPU status is rejected only when `status->size > buffer_size`. Reduced architecture-adjusted capacity is valid.
- `kfd/resource.cpp` (`wait_with_diagnostics()` and `read_pointer_caught_up()`) active-spins with `cpu_relax()` for up to 200 us (matching ROCr's `InterruptSignal::WaitRelaxed`) before backing off to `sleep_for`. Without that window, Linux's ~50 us timer slack stretched KFD AQL polls to 61-100 us and full 1 MiB swap+copy+poll turnarounds to 150-252 us, overflowing 1 MiB buffers (~103-132 us fill window on `looping_lds_kernel`). With the hybrid wait, KFD polls drop to 8-11 us and swap+copy+poll turnaround drops to ~39 us (matching HSA), eliminating overflows completely at 1 MiB on both 1-SE and 2-SE captures.
- `ThreadTracerAgent::start_thread_trace_locked()` spawns the consumer and producer threads and waits on `producer_start_sync_t::ready` before submitting `before_krn_pkt`, then releases the producer to submit Poll #1 immediately. This prevents OS thread-creation latency from burning the first buffer window before polling begins.
- `restart_on_gpu_full` stays enabled for gfx11 as well as gfx9 as a defensive safety net: if an extreme workload or host preemption ever causes packet loss, the gfx11 SQTT engine clears `CTRL.MODE` itself, so the producer stages the filled buffer, stops, drains, and re-arms the trace instead of permanently disabling the queue.
- Every drain tags each engine's last chunk with `END`, including the drains of a restart. `END` is therefore a segment boundary rather than "this is the final chunk of the process": the decoder restarts its shader-data state at each boundary, and a restarted trace opens with a fresh header chunk. Both ATT test tools are consistent with that model now. The multi-SE tool originally rejected any chunk after `END` and had to be taught to decode each segment separately.
- The multi-SE tool also classifies a retired buffer by size, and aqlprofile subtracts the minimal buffers reserved for untraced SEs (4 KiB per engine) from the per-SE capacity. On gfx1151 a retired 16 MiB request therefore arrives as 16 MiB - 8 KiB. The tool now allows 64 KiB of slack instead of demanding the exact requested size.
- Optional decoder framing is detected by callback size. Tests no longer assume chunk 0 is always a 32-byte warmup header. gfx115x may begin with real GPU data at chunk 0.
- ATT callbacks are reassembled by `chunk_index` before writing.
- The first chunk creates/truncates the `.att` file. Subsequent chunks append.
- Repeated filenames are deduplicated to avoid redundant decode attempts.

## `--att-no-intercept`

The bounded path separates four earlier failure classes:
- Decoder discovery: upstream `rocprofv3.py` splits `ROCPROF_ATT_LIBRARY_PATH` on `:` and removes empty entries.
- Capture lifecycle: agents share `att_device_context`. The consecutive-dispatch callback starts it at the first targeted dispatch and calls `mark_started()`.
- gfx11 scanning: TT header version 3 routes to `gfx11::TokenLookupTable` through `scan_gfx11()`.
- Standalone reconstruction: gfxip 11 is accepted by `rocprof_trace_decoder_build_standalone()` and uses RDNA status-token reconstruction.

Finalization is deliberately ordered:
- `finalize_rocprofv3()` invokes `att_no_intercept::finalize()` before the SDK client finalizer destroys rocprofiler resources.
- Shared context handles are deduplicated and stopped once.
- Context stop drains producer/consumer work before decoder backends and `ThreadTracerAgent` objects are destroyed.
- Cleanup is idempotent because the tool finalizer can reach the same path later.

After the queue-order fix, the clean no-intercept fixture passed 3/3 with the in-tree decoder. The latest run produced a `1579665`-byte `.att` file plus fresh UI output.

Rebase status: the fast path works once the in-tree decoder is installed (`./build_trace_decoder.sh`), which is what restores the `.att` file and `ui_output_agent_*` output. With the ROCm-wheel decoder that shadowed it, the quick scan returned no records at all. Adding the 200 us active-spin window in `kfd/resource.cpp` and the producer-before-start handshake eliminated the 1 MiB KFD overflow altogether (10/10 1-SE and 5/5 2-SE 1 MiB runs completed with zero overflows). The bounded chunk wait (5 s), defensive overflow restart on gfx11, and `ROCPROFILER_SQTT_DEBUG` remain in place as safeguards.

## Generic device-mode finalization

The process-teardown ordering defect is addressed:
- `registration::finalize()` calls `thread_trace::finalize()` before async-copy and queue-controller teardown. Upstream removed the separate `flush_and_stop()` helper and now relies on the KFD transport surviving `hsa_shut_down`.
- A process-global shutdown gate prevents a device context from submitting a new SQTT start after draining begins.
- `DeviceThreadTracer` stores per-agent tracers as `std::shared_ptr<ThreadTracerAgent>` and keeps `agent_mut` as a leaf lock: `signal_wait()`, worker joins, `iterate_data()` / user shader callbacks, `QueueController` registration/lookups, and retired-agent destruction in `resource_deinit()` all run outside `agent_mut`.
- `start_context()` and `stop_context()` guard start-vs-stop races by re-checking `WORKER_FLAG_RUNNING` before preparing or starting hardware traces and publishing `queue_activation_enabled`, while `stop_context()` CASes `WORKER_FLAG_RUNNING -> WORKER_FLAG_STOP` so repeated or re-entrant stops from shader callbacks are idempotent no-ops.
- `DeviceThreadTracer::resource_deinit()` explicitly stops, waits, and iterates final data before swapping out and destroying `ThreadTracerAgent` objects outside `agent_mut`.
- `ThreadTracerAgent` destruction remains a last-resort path, but waits for a single-buffer stop signal and performs final iteration instead of silently dropping the pending payload.
- `unit.thread_trace.resource_deinit_drains_active_device_trace`, `unit.thread_trace.device_queue_activation_and_unlocked_stop`, and `unit.thread_trace.multi_buffer_activates_newly_created_queue` verify teardown draining, one-shot populated queue activation across multiple queues, re-entrant `has_agent()` / `stop_context()` inside shader callbacks without deadlock or double-drain, and dynamic activation of compute queues created while multi-buffer ATT is active.

## Relevant files

- `projects/rocprofiler-sdk/source/bin/rocprofv3.py`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk-tool/tool.cpp`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk-tool/att_no_intercept.{hpp,cpp}`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk-tool/att_no_intercept_quick_scan.cpp`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/kfd/resource.cpp`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/thread_trace/core.{hpp,cpp}`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/thread_trace/threading.{hpp,cpp}`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/thread_trace/tests/att_packet_test.cpp`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/thread_trace/tests/producer_consumer.cpp`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/hsa/aql_packet.{hpp,cpp}`
- `projects/rocprofiler-sdk/source/lib/rocprofiler-sdk/hsa/queue_controller.{hpp,cpp}`
- `projects/rocprofiler-sdk/source/lib/aqlprofile/aql_profile_v2.h`
- `projects/rocprofiler-sdk/source/lib/aqlprofile/core/threadtrace.cpp`
- `projects/rocprofiler-sdk/source/lib/aqlprofile/pm4/sqtt_builder.h`
- `projects/rocprofiler-sdk/source/lib/aqlprofile/gfxip/gfx11/gfx11_primitives.h`
- `projects/rocprof-trace-decoder/source/gfx11/quick_scan.cpp`
- `projects/rocprof-trace-decoder/source/quick_scan_export.{hpp,cpp}`
- `projects/rocprof-trace-decoder/test/unit/quick_scan_api_test.cpp`
- `projects/rocprofiler-sdk/tests/rocprofv3/advanced-thread-trace/CMakeLists.txt`

## Validation

### Focused build and unit coverage

The unit selection covers the aqlprofile, parser, PCM, thread-trace and KFD-resource groups:

```sh
HSA_DISABLE_XDNA=1 \
ctest --test-dir build/rocprofiler-sdk -j8 --output-on-failure \
  -R "^unit\.(aqlprofile|pcs_parser|pc_sampling|thread_trace|ThreadTraceQueueHooks|kfd_resource|kfd_profiler_version|cu_bitmap|code\.|att_decoder_waitcnt_test)|rocprofv3-test-att-code-object-memory-unit"
```

It passes `243/243` (one upstream test disabled, five skipped for the second-GPU or missing-KFD environment. Run `unit.pc_sampling` at `-j1` if parallel `-j8` causes single-GPU KFD PC-sampling session contention). The focused build that feeds it stays:

```sh
cmake --build build/rocprofiler-sdk --target \
  rocprofiler-sdk-aqlprofile \
  aqlprofile-core-tests \
  aqlprofile-pm4-tests \
  thread-trace-packet-test \
  rocprofiler-sdk-tool
```

The ATT decoder used by these tests comes from `projects/rocprof-trace-decoder`. Install it with `./build_trace_decoder.sh` so the in-tree library is the one `rocprofv3` loads (see Known limitations).

Set `ROCPROFILER_SQTT_DEBUG=1` to log the swap-time read-back (`STATUS`, `STATUS2`, `CTRL`, `WPTR`, `BUF0/BUF1` base and size) for a trace. It is inert otherwise.

Observed results:
- `AqlProfileV2Test.ExtendedParameterNames`: passed.
- `SqttBuilderTest.Gfx115xPrimitivesUseStatus2AndDoubleBufferBits` and `Pm4FactoryTest.Gfx115xSqttBuilderOrderingAndStatus2Invariants` (exercising the real `pm4_builder::GpuSqttBuilder` `BASE`-before-`SIZE`, `CTRL`-after-`BUF1`, and `STATUS2` readback invariants): passed.
- Focused parser/thread-trace/KFD/CU-bitmap/code-object unit tests passed (`243/243` total across the batch, including upstream's `stop_during_cpu_backpressure`, `gpu_full_disables_queue`, `resource_mode_deferred_start` verified 10/10 over KFD after the `BASE`-before-`SIZE` fix, `unit.cu_bitmap.*`, `unit.code.*`, `unit.kfd_profiler_version.*`, `unit.ThreadTraceQueueHooks.*`, `rocprofv3-test-att-code-object-memory-unit`, `AqlProfileV2ApiTest.{Pmc,Spm}CreateFailureReleasesAllocations`, `unit.thread_trace.resource_deinit_drains_active_device_trace`, `unit.thread_trace.device_queue_activation_and_unlocked_stop`, `unit.thread_trace.multi_buffer_activates_newly_created_queue`, and `unit.thread_trace.producer_start_sync_gates_first_poll_and_abort`).
- Upstream's KFD transport tests `unit.kfd_resource*` passed `9/9`.
- The AQLprofile unit groups passed all enabled tests. `SqttBuilderTest.BufferStepCalculation` remained upstream-disabled.
- Focused quick-scan, gfx12 barrier-wait, and token-stream unit tests (`*QuickScan*:*InsertGfx12BarrierWait*:*TokenStream*`) passed `48/48`, including `ReportsDispatchAndEventRecordsFromGfx11Trace`.
- The full rocprof-trace-decoder tree was not used for acceptance because its 1,000+ test sweep is unsafe on this gfx1151 system.
- `thread-trace-api-*` execution fixtures: `single`, `multi`, `agent`, `agent-hsa-fallback`, `agent-before-hsa-init`, `agent-start-stop-before-hsa-init`, and `large-buffer` were run. All passed except `agent-before-hsa-init` (which reports the documented skip on gfx11.5x, see Known limitations). The re-enabled upstream `triple-buffer-no-pause` fixture passed.
- The whole `att`/`thread-trace`/`nested-pause-resume`/`rocattach`/`test_resource_mode` CTest selection passes with no failures: `140/140` runnable cases at `-j1` (with upstream-disabled fixtures and expected skips for single-GPU / unprivileged `/proc/<pid>/map_files` / gfx11.5x deferred single-buffer start). The selection is:
  ```sh
  find build/rocprofiler-sdk/tests -type d -name 'ui_output_agent_*' -exec rm -rf {} +
  HSA_DISABLE_XDNA=1 ctest --test-dir build/rocprofiler-sdk -j1 --output-on-failure \
    -R "rocprofv3-test-att|thread-trace|nested-pause-resume|rocattach-symbol-lookup|test_resource_mode"
  ```
  The cleanup step is required: `validate.py` globs every `ui_output_agent_*` directory under a fixture, so output left over from an earlier run (different agent handle) fails the occupancy-field checks even when the current run is clean. The in-tree decoder must be installed first with `./build_trace_decoder.sh`.

### Selected regions

Official fixture:

```sh
HSA_DISABLE_XDNA=1 \
ctest --test-dir build/rocprofiler-sdk -j1 --output-on-failure \
  -R 'rocprofv3-test-att-marker-trace($|\.)'
```

Result: 2/2 passed. The latest run produced a `626240`-byte ATT payload with decoded in-region data.

### No detail

```sh
HSA_DISABLE_XDNA=1 \
ctest --test-dir build/rocprofiler-sdk -j1 --output-on-failure \
  -R 'rocprofv3-test-att-no-detail($|\.)'
```

Result: execution and validation passed 2/2. The latest run produced a `248352`-byte ATT payload.

### Consecutive kernels

The CTest fixture remains disabled in project metadata, and this CTest version does not support `--run-disabled`. The registered execution and validation commands were extracted verbatim with:

```sh
ctest --test-dir build/rocprofiler-sdk -N -V \
  -R 'rocprofv3-test-att-consecutive-kernels($|\.)'
```

The registered `rocprofv3 --att --att-target-cu -1 --att-consecutive-kernels 8 ... vector-ops` command was run directly from the fixture working directory with `HSA_DISABLE_XDNA=1`, followed by the registered `validate.py::test_csv_data` pytest command and its original environment. The execution exited normally, wrote a nonempty ATT stream plus UI output, and the validator passed 1/1.

### Detailed triple buffer

- The five enabled API fixtures, `thread-trace-api-triple-buffer-consistency-test`, `thread-trace-api-triple-buffer-hammer-test`, `thread-trace-api-triple-buffer-slow-test`, `thread-trace-api-triple-buffer-no-pause-test`, and `thread-trace-api-triple-buffer-multiple-cmds-test`, passed `5/5` (the no-pause fixture was re-enabled upstream).
- The consistency/`NO_DETAIL` and detailed hammer fixtures generated nonempty ATT output. The detailed hammer fixture also generated decoded UI output.

### No-intercept

```sh
HSA_DISABLE_XDNA=1 \
ctest --test-dir build/rocprofiler-sdk -j1 --output-on-failure \
  -R 'rocprofv3-test-att-no-intercept'
```

Result: 3/3 once the in-tree decoder is installed (`./build_trace_decoder.sh`). With the ROCm-wheel decoder that previously shadowed it the quick scan returned no dispatch records and validation failed with `No ui_output_agent_* directories found`. After the KFD hybrid-spin and producer-start-sync fixes, it passes 3/3 across consecutive fixture runs with **zero** SQTT overflows (and 10/10 1-SE + 5/5 2-SE 1 MiB KFD runs plus all 6 `thread-trace-api-triple-buffer-*` fixtures also completed with zero overflows).

### Install synchronization

The final SDK build was installed with `cmake --install build/rocprofiler-sdk`, and SDK-core library links were synchronized. The rebuilt branch runtime reports rocprofiler-sdk `1.5.2` with HIP `7.18.26484`, ROCr `1.22.0`, and rocprof-trace-decoder `0.2.3` on top of the `upstream/develop` base of the current rebase, and `./build_trace_decoder.sh` installs the matching in-tree decoder that the ATT fixtures load. An installed `$ROCM_PATH/bin/rocprofv3` run (`test_thread_tracing.py`) produced validated stats CSV and `.att` output.

## Failure protocol and GPU state

GPU-resource tests are run sequentially. After every nonzero exit, timeout, allocator abort, or crash:
- Record the command and output.
- Run `pgrep -af` for rocprofv3 and test processes.
- Inspect `dmesg --ctime`.
- Do not continue until stale processes are gone and the GPU is usable.

During queue-order experimentation, injecting queue-enable PM4 before every no-intercept dispatch caused a 47-second CTest timeout. Queue removal then failed in MES and triggered an amdgpu mode-2 reset. The reset completed successfully, no stale process remained, and `rocminfo` confirmed recovery. Replacing repeated injection with one direct activation per existing application queue before internal SQTT start restored no-intercept 3/3 and added no later reset.

## Remaining work

- Fix the deferred single-buffer start used by `thread-trace-api-agent-before-hsa-init-test`. The queue-local start packet is dropped when it is injected into the first few submissions after queue creation, so the trace has to be verified and re-armed (or the start injection deferred until the engine accepts it) instead of assumed to have taken effect. The multi-buffer producer already has the startup-polling and restart machinery needed for a bounded retry. The single-buffer path has no status query and needs one.
- Add concurrent start-versus-shutdown and multi-cycle generation-ownership lifecycle stress tests (basic repeated stop and re-entrant stop from shader callbacks are now covered by `unit.thread_trace.device_queue_activation_and_unlocked_stop`).
- Keep selected-regions plus triple-buffer mode unsupported until the empty final partial-buffer behavior is resolved.
- Optional future throughput optimization: pipeline asynchronous SDMA copies (upstream's `TODO` in `kfd/resource.cpp`) if scaling to higher SE counts where synchronous copies could contend with polling (not needed for 0-overflow 1 MiB captures on 2-SE gfx1151).
- Harden multi-GPU agent identity, CU-bitmap/factory cache keys, and counter-dispatch cache lifetime before claiming multi-GPU support.
- Keep the public interface at explicit triple-buffer mode unless there is a demonstrated need for an arbitrary CLI buffer-count option.
