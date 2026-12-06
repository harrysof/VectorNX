# VectorNX frame-time investigation

Status: harness implemented and hardware-measured. The 16 vs 100 ms wait-cap
A/B is complete (section 3); the GPU is the limiter at 1280x720. 540p fits the
budget but is visibly soft, so the port keeps 720p and disables MSAA plus the
play-mode harness instead. 960x540 remains an opt-in fallback. All numbers below
come from the harness's `perf.csv`, except where a section says it is reading
the older `debug.log`.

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
- Every untimed and timed `pthread_cond_wait` / futex wait is capped by
  `config.wait_cap_ms` (default 100 ms; `16` was the old hardcoded value)
  (`imports.c:176-224`, `libc_shim.c:172-196`). This is a lost-wakeup safety
  net. The 16 vs 100 ms A/B is in section 3: it does not change steady-state
  frame pacing when the GPU is under budget.
- boot.config worker caps are appended in `unity_jni.c:367-390`
  (`background=3`, `job=2`).

## 2. Initial deductions from the supplied log (superseded by section 3)

These are deductions from the task's log summary, not new measurements. The
per-frame data in section 3 replaces the audio-beat and wait-cap hypotheses
below; keep this section only to show what the old log could and could not say.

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

## 3. Hardware A/B: 16 ms vs 100 ms wait cap (2026-12-06)

Two builds were measured at 1280x720, handheld, `perf=1`, `perf_gpu=1`: the old
hardcoded 16 ms cap and the same source with `wait_cap_ms=100`. The captures are
partial windows, not a clean 3x3000 protocol, but they answer the cap question.

Light scenes (GPU <= 11 ms):

| build | n | total p50 | total p95 | >20 ms |
|---|---:|---:|---:|---:|
| 16 ms cap | 1955 | 16.68 | 16.98 | 4.5% |
| 100 ms cap | 2932 | 16.67 | 16.91 | 3.6% |

Both hold 60 fps. The cap change is neutral, with a marginally tighter p95. The
first read of the baseline over-interpreted the 16.7-20 ms bucket: most of those
frames were 16.7-17.0 ms, a threshold artifact, not a 3 ms pacing error.

The 100 ms run contains the heavier scenes as well. Grouped by per-frame GPU
time (all captures, warm-up excluded where available):

| per-frame gpu_ms | frames | total p50 | >20 ms |
|---|---:|---:|---:|
| <= 8 | 1519 | 16.67 | 0.9% |
| 8-10 | 365 | 16.49 | 4.9% |
| 10-11 | 2456 | 16.68 | 2.4% |
| 11-12 | 284 | 17.03 | 17.3% |
| 12-13 | 235 | 20.36 | 58.7% |
| 13-14 | 141 | 22.17 | 73.8% |
| 14-16 | 83 | 21.42 | 80.7% |

The same threshold appears in the 16 ms build: 10-12 ms GPU still holds about
16.8 ms; 12-14 ms GPU produces 20-23 ms frames. A two-dimensional split confirms
it is not CPU co-variance: GPU 10-12 ms with main CPU >= 4 ms has a 16.94 ms
median, while GPU 12-14 ms breaks to 20-22 ms even with main CPU < 4 ms. Audio,
swap and preemption remain excluded by the same run (0.05 ms, 0.2 ms, and main
priority 44 vs worker 59).

So the remaining limit is **GPU throughput at 1280x720**, not wait handling. The
effective budget is about 12 ms of GPU time, not 16.7 ms: roughly 4-5 ms of the
frame is present/compositor work that does not overlap the app's GL work. The
heaviest scenes need 12-16 ms at 720p, hence the 20-22 ms frames and the 33/50 ms
vsync-multiple hitches when a frame misses.

At 960x540 (56% of the pixels) the same GL work should fall to 7-9 ms, which is
inside the measured budget. That is the performance fallback, but it is visibly
soft on the 720p panel. The port therefore keeps 1280x720 by default and removes
the largest GPU costs that are under loader control: `msaa=0` drops Unity's
multisampled target and its resolve, and `perf=0` removes the timer-query
overhead from play. `handheld_quality=0` is still available as a last-resort
960x540 mode; `handheld_quality=1` (default) honors the configured size.

The isolated ~54 ms hitches (one every few seconds in some areas) are not
explained by GPU time and cluster around scene transitions and asset work. They
are tracked separately from the steady-state frame rate.

`wait_cap_ms` stays configurable. 100 ms is the current default; `16` reproduces
the old behavior for an A/B. A lost-wakeup backstop above one frame is correct,
but it is not the 60 fps fix.

## 4. What the old log can and cannot say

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

## 5. Harness

Config (`config.txt`, defaults are safe):

```ini
log=0
perf=0          # 1 = arm the RAM frame-time harness
perf_gpu=1      # 1 = add GL_EXT_disjoint_timer_query GPU timing when perf=1
wait_cap_ms=100 # lost-wakeup backstop for otherwise infinite cond/futex waits
handheld_quality=1 # 1 = honor render size in handheld; 0 = cap at 960x540
msaa=0          # 0 = force anti-aliasing off; 1 = keep the game's MSAA
```

With `perf=0` the only cost is one branch at each entry point; no worker thread,
no ring, no SD I/O. The ~336 KB ring is `calloc`'d only when `perf=1` and is
freed at shutdown, so the off build does not pay for it in BSS.

With `perf=1`, boot creates `perf.csv` (header only) and `perf_status.txt`
(`perf init: ...`) before the first frame. If those files do not appear, the
setting did not reach the loader, an old NRO is running, or the SD path is not
writable; check `debug.log` for `[perf] armed` / the failure line. If they appear
but contain no rows, the worker or capture/flush path is the problem.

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

## 6. Repeatable test

Use the same level and the same route or an idle spot, handheld, `1280x720`,
`log=0`, `perf=1`, `perf_gpu=1`. Use `960x540` (`handheld_quality=0`) only for
the performance-fallback comparison.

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

## 7. What to look for (STEP 3)

The report applies the requested rules to each capture:

- median GPU time on slow frames > 14 ms -> GPU-bound;
- median swap < 1 ms and average interval > 16.7 ms -> CPU/scheduling-bound; use
  `perf_threads.csv` to identify the thread with high CPU or low average CPU but
  a low-priority wait (preemption);
- swap repeatedly > 8 ms -> present/vsync-bound;
- render and GPU both under budget but intervals still 20-24 ms -> pacing or
  scheduler jitter, not raw frame work.

The A/B verdict is GPU throughput, not the wait cap: with GPU <= 11 ms the frame
interval is 16.67-17.0 ms in both builds; with GPU 12-16 ms it is 20-22 ms even
when the main thread uses less than 4 ms of CPU. Swap, audio and preemption are
all below their thresholds. The fix must remove 2-4 ms of GPU work at 720p:
`msaa=0` is the first lever, with 960x540 as the fallback if a scene still
cannot hold 60.

## 8. Candidate causes, after the A/B

The measurements and the 16 vs 100 ms comparison changed the ranking:

1. **GPU work at 1280x720 -- confirmed for the heavy scenes.** The GPU-time
   dose-response and the CPU cross-tab are unambiguous: 12-16 ms of GPU time
   produces 20-22 ms frames even when the main thread is under 4 ms. The
   720p path removes MSAA and the play-mode harness; 960x540 is the fallback
   if that is not enough.
2. **Present/compositor time -- confirmed as a budget cost.** The interval holds
   at 16.67 ms only while GPU + main CPU is below ~12 ms. The other ~4-5 ms does
   not overlap the app's GL work and does not appear in `swap_ms`. Do not treat
   16.7 ms as the usable GPU budget; use ~11-12 ms.
3. **Wait cap -- excluded as the cause.** `wait_cap_ms=16` and `100` both hold
   60 fps at the same GPU load; p95 differs by 0.07 ms. Keep the knob for
   diagnostics, but it is not the 60 fps fix.
4. **Audio callback -- excluded.** SDL callback CPU 0.04-0.07 ms, FMOD ~0.00 ms;
   callbacks occur in most frames, so total slow-frame correlation was
   misleading. The counters/CPU columns remain for regression.
5. **Same-priority worker preemption -- excluded.** Main thread priority is 44
   (`0x2C`); workers and audio are 59 (`0x3B`). Affinity is 0x7 for everyone; a
   core-pinning experiment is still possible but not the first fix.
6. **Swap is not throttling.** `swap_ms` is 0.16-0.29 ms, so `eglSwapBuffers` is
   not the pacing wait. The observed blocking happens inside nativeRender.
7. **Memory pressure -- not supported.** Used 3185 MB / free 3 MB is process
   address-space accounting, not proof of physical DRAM pressure. The harness
   logs it per flush; do not shrink the heap or disable GC further without a
   falling trend.
8. **Remaining hitches.** Frames around 54 ms (three vsync periods plus present
   cost) cluster around scene/asset transitions. They are not explained by GPU
   time and need `log=1` open/read/mmap/shader instrumentation; do not average
   them into the steady-state result or try to fix them with a pacing knob.

Do not change several of these at once. The port keeps 720p and removes MSAA
(`msaa=0`) plus the play-mode harness; `handheld_quality=0` is the 960x540
fallback if a particular scene still cannot hold 60. The remaining work is the
scene/asset hitches in item 8.
