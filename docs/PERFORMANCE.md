# VectorNX frame-time investigation

Status: harness implemented; hardware measurement still required. No frame-time
numbers in this document are invented. The existing `debug.log` excerpts in the
task are treated as the only hardware evidence so far.

## 1. Where a frame goes

Boot path (`source/main.c`):

```
main()
  read config.txt                       main.c:403-412
  nx_sd_async_init()                    low-priority sdmc commit worker
  load libmain/libunity/libil2cpp       main.c:509-520
  vector_install_patches()              Swappy off, choreographer waits off,
                                        FMOD output -> OpenSL
  JNI_OnLoad + fake lifecycle           main.c:542-608
  il2cpp_gc_disable()                   main.c:615-624
  perf_init()                           no-op unless perf=1
  while (appletMainLoop()) {
      perf_frame_begin(frame)           T0 for the real frame interval
      android_native_update_mode()
      android_native_feed_hid()         HID + nx_pointer update
      perf_hotkey()
      nx_choreo_tick()                  pulse 0x60B9BC counter
      Unity_nativeRender()              the engine's whole frame; includes
                                        game update, render submission and the
                                        eglSwapBuffers call
      perf_frame_end(frame)             T1 for interval + nativeRender CPU time
      vec_force_target_framerate()      every 60 frames
      nx_sd_flush_async()               every 120 frames, dirty-gated
  }
```

Presentation path:

```
Unity engine
  -> imported eglSwapBuffers
     imports.c:624 egl_SwapBuffers_log()
        nxp_draw()                      cursor overlay (only when visible)
        perf_swap_begin()               swap clock T0 + end GPU query
        eglSwapBuffers()                Mesa WSI -> libnx NWindow
        perf_swap_end()                 swap clock T1 + begin next GPU query
```

Pacing controls:

- `nwindowSetSwapInterval(1)` in `android_native_unity.c:96,117`
- `eglSwapInterval()` clamped to 1 in `unity_imports.c:175-180`
- Swappy `IsEnabledAndActive()` forced false (`vector_patches.c:507-511`)
- UnityChoreographer start-event wait skipped (`vector_patches.c:513-518`)
- frame-counter wait call NOPed (`vector_patches.c:520-525`)
- `Application.targetFrameRate=60` / `vSyncCount=1` re-asserted every 60 frames
  (`main.c:700`, `main.c:358-379`)
- `nx_choreo_tick()` advances the counter the disabled limiter used to wait on
  (`main.c:322-344`)

Audio path:

- FMOD output forced to OpenSL ES (`vector_patches.c:499-504`)
- `opensles.c` software-mixes all players and resamples to 48 kHz inside the SDL
  audio callback (`opensles.c:393-431`); the completion callback runs there too.
- SDL audio is a separate thread; it was not in the diag registry before this
  change, so its CPU time was invisible.

Thread creation:

- Unity threads go through `pthread_create_fake()` (`imports.c:260-303`).
  Scheduler attributes are accepted but **ignored**: `pthread_attr_setschedparam`
  and `pthread_setschedparam` are no-ops (`imports.c:244,310`). All engine
  threads therefore run at the newlib default priority unless a component sets
  it explicitly.
- Every untimed `pthread_cond_wait` is capped at 16 ms
  (`imports.c:176-197`). Timed waits are also clamped to 16 ms
  (`imports.c:198-224`). This is a lost-wakeup safety net, but it also wakes
  waiters once per frame, which matters for pacing.
- boot.config worker caps are appended in `unity_jni.c:367-390`
  (`background=3`, `job=2`).

## 2. What the supplied log already suggests

These are deductions from the task's log summary, not new measurements:

- 60.1 fps before the level proves the pipeline can hit 60 with the current
  pacing patches. The in-level deficit is added work or added jitter.
- Of 112 slow frames, ~60 are one-vsync (33 ms), ~12 are two-vsync (50 ms), and
  ~34 are 20-24 ms. The last group is **not** a vsync multiple, so either the
  present path is not quantizing those frames or the log is recording render
  call duration rather than interval (it is; see section 2).
- 100 of 112 slow frames had zero opens/reads/mmap/GC/SD commit. Asset streaming
  is not the remaining cause. That leaves CPU frame work, GPU frame work,
  scheduler preemption, or pacing.
- Hitches shrinking over time is consistent with shader/texture/page warm-up;
  it does not explain the steady-state 56-59 fps.
- The 7-9 frame recurrence (about 117-150 ms at 60 Hz) is too long to be the
  SDL 1024-frame/48 kHz audio callback (~21 ms) by itself. It could be a beat
  between the 60 Hz present clock and an audio/analytics/job timer, or a worker
  wakeup pattern. Do not attribute it without the per-frame CSV.

The stale slow-open re-dump made the I/O evidence look larger than it was. With
that fixed, the "no I/O on 100/112 slow frames" result becomes stronger, not
weaker.

One arithmetic point matters for the fix: if normal frames are 16.7 ms and only
periodic frames are 33.3 ms, the average deficit is caused by a **1-2 ms spike
that pushes one frame over the deadline**, not by the whole game being 5 ms
slow. A 1-2 ms audio callback every ~21 ms beats against 60 Hz and lands on a
frame every 7-9 frames; that matches the observed recurrence. The harness's
`audio_cpu_ms`/`fmod_cpu_ms` on the 33 ms frames will confirm or reject it.

## 3. What the old log can and cannot say

The old `[perf] frame N took Xms` line is the wall time of
`Unity_nativeRender()` (`main.c`, old block), not the interval between frames.
The `[fps]` average is `1000 / average nativeRender time`. It cannot separate:

- engine CPU work,
- time blocked inside `eglSwapBuffers`,
- GPU time,
- time between one `nativeRender` returning and the next call,
- scheduler preemption of the main thread.

It also has no CPU/GPU split. A 20-24 ms "frame" is therefore not proof of a
missed vsync; it may be a frame whose render call took 20-24 ms while the
present path was not throttling at all.

The `slow open` lines were a real bug: `nx_slow_open_dump()` printed all eight
ring slots on every >=50 ms frame without advancing a read cursor, so the same
eight boot-time opens were re-printed ~42 times. Fixed in `libc_shim.c`: each
slot now carries a sequence number and only entries added since the previous
dump are printed once.

## 4. Harness

Config (`config.txt`, defaults are safe):

```ini
log=0
perf=0          # 1 = arm the RAM frame-time harness
perf_gpu=1      # 1 = add GL_EXT_disjoint_timer_query GPU timing when perf=1
```

With `perf=0` the only cost is one branch at each entry point; no worker thread,
no ring, no SD I/O. The ~336 KB ring is `calloc`'d only when `perf=1` and is
freed at shutdown, so the off build does not pay for it in BSS.

With `perf=1`:

- render thread records a 52-byte struct per frame in a 4096-entry RAM ring:
  frame, capture id, capture frame, t_ms, frame interval, nativeRender time,
  flags;
- the `eglSwapBuffers` wrapper records the swap call duration in a second ring
  keyed by frame number;
- GPU time is bracketed on the GL thread only. A 4-query `GL_TIME_ELAPSED_EXT`
  ring is ended just before each swap and started just after the previous swap.
  Results are polled with `GL_QUERY_RESULT_AVAILABLE`; there is no blocking
  `glGetQueryObject`. If the extension or entry points are missing, GPU timing
  disables itself and says why in `perf_summary.txt`;
- a dedicated low-priority worker (priority `0x3B`, same band as the SD commit
  worker, any core) writes `sdmc:/switch/vector/perf.csv`,
  `perf_summary.txt` and `perf_threads.csv`; the game thread never formats or
  opens files. It is separate from the save-commit worker so a long CSV write
  cannot delay a save commit;
- every second the worker samples the kernel per-thread CPU tick counter
  (`svcGetInfo` id 25, fallback 0xF0000002) for all threads in the diag registry
  (UnityMain, UnityGfxDeviceW, job workers, loader threads, SDL audio). This is
  1 Hz, not per frame: a per-frame `svcGetInfo` per thread would itself perturb
  scheduling. Average and max 1 s CPU% are emitted.

Capture marker: hold **L + R + left-stick click** for 30 frames. That starts a
new capture id and auto-flushes 3604 frames later (3600 captured + 4 drain
frames so the last GPU query results land). The mark only recenters the
on-screen cursor (an existing nx_pointer binding); it does not send a swipe/tap
to the game. Each press while already recording starts the next run.

The worker also flushes on focus change (HOME), on exit, and every 120 s.
Each flush ends with one `fsdevCommitDevice("sdmc")` on the worker. That is a
filesystem-wide commit and can perturb the frame that happens to be in flight;
it is once per 60 s capture, not per frame. If a run shows a single isolated
hitch at the flush timestamp, ignore that frame rather than attributing it to
the game.

CSV columns:

```
frame,capture,cap_frame,t_ms,total_ms,pre_ms,render_ms,main_cpu_ms,audio_cb,fmod_cb,audio_cpu_ms,fmod_cpu_ms,swap_ms,gpu_ms,flags
```

`total_ms` is the true begin-to-begin interval; `pre_ms` is top-of-loop work
before the engine call (input, hotkey check, choreographer pulse); `render_ms`
is the time inside `Unity_nativeRender()` only; `main_cpu_ms` is the kernel CPU
time of the calling thread over the same interval; `audio_cb`/`fmod_cb` are the
SDL callback and FMOD buffer-queue completion counters at frame end (a change
means one landed in that frame); `audio_cpu_ms`/`fmod_cpu_ms` are the CPU time
those callbacks spent during the frame; `swap_ms` is the time inside
`eglSwapBuffers()`; `gpu_ms` is the GPU elapsed time for that frame, or `-` when
no query result was available. `flags` marks >16.7 / >33.3 / >50 ms intervals.

`main_cpu_ms` is the quickest scheduling test: if a 20 ms interval shows only
8 ms of main-thread CPU and ~0 ms of swap, the render thread was descheduled or
blocked for 12 ms. Per-thread 1 s samples then identify the competing thread.

`perf_summary.txt` gives n, avg, p50, p95, p99, max and >16.7 / >33.3 / >50
counts per 1000 frames for total, pre, render, main-thread CPU, audio-callback
CPU, swap and GPU, plus slow-frame buckets (16.7-20, 20-25, 25-33.3, 33.3-40,
40-50, >50 ms).

## 5. Repeatable test

Use the same level and the same route or an idle spot, handheld, `1280x720`,
`log=0`, `perf=1`, `perf_gpu=1`.

1. Boot to the level and wait until it is playable.
2. Hold L+R+StickL for 30 frames to start capture N.
3. Play the fixed route (or stand still) for 60 s. The capture auto-flushes at
   frame 3604.
4. Press HOME once to force a focus flush, then repeat from step 1 for runs 2
   and 3.
5. Copy `perf.csv` and, if present, `perf_threads.csv` off the SD card.
   `perf.csv` is append-only across launches; delete or rename it before a new
   test session so capture ids from different boots cannot collide.
6. Run:

```bash
python tools/perf_report.py perf.csv --warmup 600 --frames 3000
# if the file also contains the boot capture (id 1), pick the marked runs:
python tools/perf_report.py perf.csv --capture 2 --capture 3 --capture 4
```

The tool discards the first 600 frames of every capture (level load, shader
compilation, first-touch page faults) and reports the next 3000. It prints
run-to-run mean and population standard deviation. With three runs, treat a
change smaller than roughly 2x the standard deviation as noise.

A/B rule: change one variable per pair of runs. For the GPU timer itself, run
one pair with `perf_gpu=0` and one with `perf_gpu=1`; if the GPU-on numbers are
worse by more than run variance, the timer queries perturb timing and only the
GPU-off runs should be used for pacing comparisons.

## 6. What to look for (STEP 3)

The report applies the requested rules to each capture:

- median GPU time on slow frames > 14 ms -> GPU-bound;
- median swap < 1 ms and average interval > 16.7 ms -> CPU/scheduling-bound; use
  `perf_threads.csv` to identify the thread with high CPU or low average CPU but
  a low-priority wait (preemption);
- swap repeatedly > 8 ms -> present/vsync-bound;
- render and GPU both under budget but intervals still 20-24 ms -> pacing or
  scheduler jitter, not raw frame work.

`perf_threads.csv` is sampled at 1 Hz, so it can identify a thread consuming
20-30% of a core, but it cannot resolve a 3 ms preemption spike. If the verdict
is scheduling jitter, the next experiment is a thread-priority/affinity A/B,
not a rendering change.

## 7. Candidate causes (not yet confirmed)

Ranked by what the code makes plausible; each needs the harness before a fix.

1. **A periodic 1-2 ms spike (audio callback or worker preemption).** This is
   the best fit for a fixed 7-9 frame recurrence and for 20-24 ms nativeRender
   durations that are not vsync multiples. The SDL callback asks for 1024
   frames at 48 kHz (46.875 Hz); beat against 60 Hz gives a 4.57-frame period
   (9.14 every other beat). If SDL actually returns 44.1 kHz (43.07 Hz), the
   beat is 7.08 frames, very close to the observed recurrence. FMOD's 256-frame
   buffers make 172-188 Hz completions at 44.1/48 kHz, whose beats with 60 Hz
   also fall in the 7-8 frame range. The `audio_cb`/`fmod_cb` counters,
   `audio_cpu_ms`/`fmod_cpu_ms`, and the summary's "slow frames with a
   callback" lines test this directly.
2. **Main-thread preemption.** `pthread_create_fake()` drops Unity's requested
   priorities/affinity. Five engine workers plus audio and the loader share
   three cores at the same default priority. The per-thread CSV records actual
   `priority`/`affinity`; if the audio/job threads are 0x2C like the main
   thread, this is structurally confirmed.
3. **GPU work at 1280x720.** The pre-level menu hit 60.1 fps; in-level work adds
   sprites/particles. `perf_gpu` answers this directly, but a GPU-bound run
   should show broad GPU times near the budget on most frames, not a clean 7-9
   frame recurrence.
4. **Swap is not actually throttling.** If `swap_ms` is near zero on most
   frames, the engine is free-running and `nativeRender` duration is not the
   frame rate. The NWindow swap interval is set, but Mesa WSI may build its own
   swapchain; the harness measures the real call.
5. **16 ms condition-variable cap.** Every untimed wait becomes a 16 ms timed
   wait. It prevents lost-wakeup hangs but turns long waits into 60 Hz wakeups
   and can add latency to job/audio handoffs.
6. **Cursor overlay cost.** `nxp_draw()` issues ~20 GL state queries and a draw
   call before every swap while the cursor is visible (default). Press `+` to
   hide it for one A/B run; the harness does not depend on it.
7. **Memory pressure.** The boot log reports ~3 MB "free", but that value comes
   from `InfoType_TotalMemorySize`/`UsedMemorySize` (process address-space
   accounting), not necessarily physical DRAM. The harness records the same
   numbers at every flush; a falling free value over time is the signal. Do not
   disable GC further or shrink the heap without that evidence.

Do not change several of these at once. The point of the harness is to pick the
one the data supports.
