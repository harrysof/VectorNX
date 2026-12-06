/* perf.c -- low-overhead frame-time harness (see perf.h).
 *
 * Design constraints:
 *   - The render thread never formats or writes to SD. It records a 52-byte
 *     struct into a preallocated RAM ring and bumps a release-ordered head.
 *   - The GL thread may be different from the render thread. GPU timer queries
 *     are therefore created/ended entirely inside the eglSwapBuffers wrapper,
 *     where the EGL context is current. Results are published into a second
 *     RAM ring keyed by frame number.
 *   - With perf=0 the whole module is one predictable branch per entry point;
 *     no thread, no ring pages touched, no SD I/O.
 *
 * The worker wakes four times a second, samples kernel per-thread CPU ticks at
 * 1 Hz, and flushes CSV/summary only when asked. It runs at priority 0x3B on
 * any core, below the engine's render threads.
 */
#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdint.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include "perf.h"
#include "config.h"
#include "util.h"
#include "diag.h"
#include "opensles.h"

/* ------------------------------------------------------------------ tunables */
#define PERF_RING          4096u   /* 68 s at 60 fps; one capture needs 3604 */
#define PERF_RING_MASK     (PERF_RING - 1u)
#define PERF_CAPTURE_FRAMES 3600u  /* 600 warm-up + 3000 measured */
#define PERF_DRAIN_FRAMES   4u     /* let the last GPU query results land */
#define PERF_PERIODIC_NS   (60ull * 1000ull * 1000ull * 1000ull)
#define PERF_SAMPLE_NS     (1000ull * 1000ull * 1000ull)
#define PERF_FLUSH_WAIT_NS (250ull * 1000ull * 1000ull)
#define PERF_THREADS       32

#define PF_OVER16  0x0001u
#define PF_OVER33  0x0002u
#define PF_OVER50  0x0004u
#define PF_CPU_VALID 0x0008u

#define PERF_CSV_HEADER \
  "frame,capture,cap_frame,t_ms,total_ms,pre_ms,render_ms,main_cpu_ms," \
  "audio_cb,fmod_cb,audio_cpu_ms,fmod_cpu_ms,swap_ms,gpu_ms,flags\n"

typedef struct {
  uint32_t frame;
  uint32_t capture;
  uint32_t cap_frame;
  uint32_t t_ms;
  uint32_t total_ns;
  uint32_t pre_ns;       /* top of loop -> just before nativeRender */
  uint32_t render_ns;    /* just before nativeRender -> just after it */
  uint32_t main_cpu_ns;  /* kernel CPU time on the calling thread */
  uint32_t audio_cb;     /* SDL audio callbacks since boot at frame end */
  uint32_t fmod_cb;      /* FMOD buffer-queue completions since boot */
  uint32_t audio_cpu_ns; /* SDL callback CPU time during this frame */
  uint32_t fmod_cpu_ns;  /* FMOD completion CPU time during this frame */
  uint16_t flags;
  uint16_t reserved;
} PerfFrame;

/* Side-channel result keyed by frame number. Written on the GL thread and read
 * by the worker; validity is published last with release ordering. */
typedef struct {
  uint32_t frame;
  uint32_t valid;
  uint32_t ns;
  uint32_t reserved;
} PerfSide;

typedef struct {
  uint64_t tid;
  uint64_t last_ticks;
  uint64_t busy_ticks;
  uint64_t wall_ticks;
  uint64_t affinity;
  uint32_t max_pct;
  int      priority;
  int      wait_kind;
  int      seen;
  char     name[32];
} PerfThreadStat;

/* Allocated only when perf=1, so the off build costs no RAM beyond a few
 * pointers. The whole block is one calloc so the side-ring valid flags start
 * cleared and there is no fragmentation from three separate allocations. */
static PerfFrame   *g_ring;
static PerfSide    *g_swap_ring;
static PerfSide    *g_gpu_ring;
static uint32_t     g_head;          /* release-published by render thread */
static uint32_t     g_flush_seq;     /* worker-only */

static volatile int g_perf_on;
static volatile uint32_t g_cur_frame;

static uint64_t g_epoch_tick;
static uint64_t g_frame_start_tick;
static uint64_t g_render_start_tick;
static uint64_t g_last_begin_tick;
static int      g_have_last_begin;

/* The interval of frame N is only known at the start of frame N+1. Keep the
 * finished frame's work times here and commit it at the next begin, so total,
 * render, swap and CPU ticks all describe the same frame. */
static PerfFrame g_pending;
static int       g_pending_valid;
static uint64_t  g_main_tick_last;
static int       g_main_tick_have;
static uint64_t  g_audio_tick_last;
static uint64_t  g_fmod_tick_last;

static uint32_t g_capture_id = 1;
static uint32_t g_capture_start_frame;
static uint32_t g_capture_autoflush_frame;
static int      g_hotkey_frames;

/* worker state */
static Thread        g_thread;
static Mutex         g_lock;
static CondVar       g_cv;
static volatile int  g_run;
static volatile int  g_flush_req;
static volatile int  g_started;
static uint64_t      g_last_sample_tick;
static uint64_t      g_last_flush_tick;

/* thread CPU accounting (worker-only) */
static PerfThreadStat g_tstats[PERF_THREADS];
static int            g_tstat_n;
static int            g_thread_ticks_ok;

/* --------------------------------------------------------------- GL timing */
#define PERF_QN 4

typedef void (*PFN_GENQUERIES)(GLsizei, GLuint *);
typedef void (*PFN_BEGINQUERY)(GLenum, GLuint);
typedef void (*PFN_ENDQUERY)(GLenum);
typedef void (*PFN_GETQUERYUIV)(GLuint, GLenum, GLuint *);
typedef void (*PFN_GETQUERYUI64V)(GLuint, GLenum, uint64_t *);

#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_QUERY_RESULT
#define GL_QUERY_RESULT 0x8866
#endif
#ifndef GL_QUERY_RESULT_AVAILABLE
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#endif

static int g_gpu_wanted;      /* config.perf_gpu */
static int g_gpu_state;       /* 0 unprobed, 1 on, -1 off */
static const char *g_gpu_reason = "not probed";

static GLuint g_query[PERF_QN];
static int    g_qstate[PERF_QN];   /* 0 free, 1 active, 2 pending result */
static int    g_active_q = -1;
static uint32_t g_qframe[PERF_QN];
static PFN_GENQUERIES      g_gen_queries;
static PFN_BEGINQUERY      g_begin_query;
static PFN_ENDQUERY        g_end_query;
static PFN_GETQUERYUIV     g_get_query_uiv;
static PFN_GETQUERYUI64V   g_get_query_ui64v;

static inline uint32_t ticks_to_ns32(uint64_t t) {
  uint64_t ns = armTicksToNs(t);
  return ns > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ns;
}

static inline uint32_t now_ms(void) {
  uint64_t ns = armTicksToNs(armGetSystemTick() - g_epoch_tick);
  return (uint32_t)(ns / 1000000ull);
}

static void *gpu_proc(const char *name) {
  return (void *)(uintptr_t)eglGetProcAddress(name);
}

static int gpu_probe(void) {
  if (!g_gpu_wanted) { g_gpu_reason = "disabled by perf_gpu=0"; return 0; }
  const char *ext = (const char *)glGetString(GL_EXTENSIONS);
  if (ext && !strstr(ext, "GL_EXT_disjoint_timer_query")) {
    g_gpu_reason = "GL_EXT_disjoint_timer_query absent";
    return 0;
  }
  g_gen_queries = (PFN_GENQUERIES)gpu_proc("glGenQueriesEXT");
  if (!g_gen_queries) g_gen_queries = (PFN_GENQUERIES)gpu_proc("glGenQueries");
  g_begin_query = (PFN_BEGINQUERY)gpu_proc("glBeginQueryEXT");
  if (!g_begin_query) g_begin_query = (PFN_BEGINQUERY)gpu_proc("glBeginQuery");
  g_end_query = (PFN_ENDQUERY)gpu_proc("glEndQueryEXT");
  if (!g_end_query) g_end_query = (PFN_ENDQUERY)gpu_proc("glEndQuery");
  g_get_query_uiv = (PFN_GETQUERYUIV)gpu_proc("glGetQueryObjectuivEXT");
  if (!g_get_query_uiv) g_get_query_uiv = (PFN_GETQUERYUIV)gpu_proc("glGetQueryObjectuiv");
  g_get_query_ui64v = (PFN_GETQUERYUI64V)gpu_proc("glGetQueryObjectui64vEXT");
  if (!g_get_query_ui64v) g_get_query_ui64v = (PFN_GETQUERYUI64V)gpu_proc("glGetQueryObjectui64v");
  if (!g_gen_queries || !g_begin_query || !g_end_query || !g_get_query_uiv) {
    g_gpu_reason = "timer-query entry points unavailable";
    return 0;
  }
  glGetError();                         /* clear stale error */
  memset(g_query, 0, sizeof g_query);
  g_gen_queries(PERF_QN, g_query);
  if (glGetError() != GL_NO_ERROR) {
    g_gpu_reason = "glGenQueriesEXT failed";
    return 0;
  }
  for (int i = 0; i < PERF_QN; i++) {
    if (!g_query[i]) { g_gpu_reason = "glGenQueriesEXT returned 0"; return 0; }
    g_qstate[i] = 0;
  }
  g_gpu_reason = "enabled";
  return 1;
}

static void gpu_poll(void) {
  for (int i = 0; i < PERF_QN; i++) {
    if (g_qstate[i] != 2) continue;
    GLuint avail = 0;
    g_get_query_uiv(g_query[i], GL_QUERY_RESULT_AVAILABLE, &avail);
    if (!avail) continue;
    uint64_t ns = 0;
    if (g_get_query_ui64v) {
      g_get_query_ui64v(g_query[i], GL_QUERY_RESULT, &ns);
    } else {
      GLuint v = 0;
      g_get_query_uiv(g_query[i], GL_QUERY_RESULT, &v);
      ns = v;
    }
    uint32_t f = g_qframe[i];
    if (f) {
      PerfSide *p = &g_gpu_ring[f & PERF_RING_MASK];
      p->frame = f;
      p->ns = ns > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ns;
      __atomic_store_n(&p->valid, 1u, __ATOMIC_RELEASE);
    }
    g_qstate[i] = 0;
  }
}

static void gpu_swap_begin(void) {
  if (g_gpu_state == 0) g_gpu_state = gpu_probe() ? 1 : -1;
  if (g_gpu_state < 0) return;
  if (g_active_q >= 0) {
    g_end_query(GL_TIME_ELAPSED_EXT);
    g_qstate[g_active_q] = 2;
    g_active_q = -1;
  }
  gpu_poll();
}

static void gpu_swap_end(void) {
  if (g_gpu_state <= 0) return;
  if (g_active_q >= 0) return;          /* previous frame produced no swap */
  int slot = -1;
  for (int i = 0; i < PERF_QN; i++)
    if (g_qstate[i] == 0) { slot = i; break; }
  if (slot < 0) return;                 /* all four still in flight */
  g_begin_query(GL_TIME_ELAPSED_EXT, g_query[slot]);
  g_qstate[slot] = 1;
  g_active_q = slot;
  g_qframe[slot] = g_cur_frame + 1u;    /* covers the next frame's GL work */
}

/* ----------------------------------------------------------------- public */
int perf_on(void) { return g_perf_on; }

static void perf_commit_prev(uint64_t now) {
  if (!g_pending_valid) return;
  uint32_t total = g_have_last_begin ? ticks_to_ns32(now - g_last_begin_tick) : 0;

  /* The kernel tick delta over the same interval is the calling thread's real
   * CPU time. If it is much below the interval while swap is ~0, the render
   * thread was descheduled or blocked, not computing. */
  uint64_t tk = 0;
  Result rc = svcGetInfo(&tk, 25u, CUR_THREAD_HANDLE, UINT64_MAX);
  if (R_FAILED(rc))
    rc = svcGetInfo(&tk, 0xF0000002u, CUR_THREAD_HANDLE, UINT64_MAX);
  if (R_SUCCEEDED(rc)) {
    if (g_main_tick_have) {
      g_pending.main_cpu_ns = ticks_to_ns32(tk - g_main_tick_last);
      g_pending.flags |= PF_CPU_VALID;
    } else {
      g_pending.main_cpu_ns = 0;
      g_pending.flags &= (uint16_t)~PF_CPU_VALID;
    }
    g_main_tick_last = tk;
    g_main_tick_have = 1;
  } else {
    g_pending.main_cpu_ns = 0;
    g_pending.flags &= (uint16_t)~PF_CPU_VALID;
  }

  g_pending.total_ns = total;
  g_pending.flags &= (uint16_t)~(PF_OVER16 | PF_OVER33 | PF_OVER50);
  if (total > 16700000u) g_pending.flags |= PF_OVER16;
  if (total > 33300000u) g_pending.flags |= PF_OVER33;
  if (total > 50000000u) g_pending.flags |= PF_OVER50;
  g_pending.reserved = 0;

  uint32_t idx = __atomic_load_n(&g_head, __ATOMIC_RELAXED);
  g_ring[idx & PERF_RING_MASK] = g_pending;
  __atomic_store_n(&g_head, idx + 1u, __ATOMIC_RELEASE);

  if (g_capture_autoflush_frame &&
      g_pending.frame >= g_capture_autoflush_frame) {
    g_capture_autoflush_frame = 0;
    perf_request_flush();
  }
  g_pending_valid = 0;
}

void perf_frame_begin(int frame) {
  if (!g_perf_on) return;
  uint64_t now = armGetSystemTick();
  perf_commit_prev(now);

  g_cur_frame = (uint32_t)frame;
  g_frame_start_tick = now;
  g_render_start_tick = now;
  g_last_begin_tick = now;
  g_have_last_begin = 1;
}

void perf_render_begin(void) {
  if (!g_perf_on) return;
  g_render_start_tick = armGetSystemTick();
}

void perf_frame_end(int frame) {
  if (!g_perf_on) return;
  uint64_t now = armGetSystemTick();
  memset(&g_pending, 0, sizeof g_pending);
  g_pending.frame = (uint32_t)frame;
  g_pending.capture = g_capture_id;
  g_pending.cap_frame = ((uint32_t)frame >= g_capture_start_frame)
                            ? (uint32_t)frame - g_capture_start_frame : 0u;
  g_pending.t_ms = now_ms();
  g_pending.pre_ns = ticks_to_ns32(g_render_start_tick - g_frame_start_tick);
  g_pending.render_ns = ticks_to_ns32(now - g_render_start_tick);
  g_pending.audio_cb = opensles_callback_count();
  g_pending.fmod_cb = opensles_fmod_cb_count();
  uint64_t at = opensles_audio_cb_ticks();
  uint64_t ft = opensles_fmod_cb_ticks();
  g_pending.audio_cpu_ns = ticks_to_ns32(at - g_audio_tick_last);
  g_pending.fmod_cpu_ns = ticks_to_ns32(ft - g_fmod_tick_last);
  g_audio_tick_last = at;
  g_fmod_tick_last = ft;
  g_pending_valid = 1;
}

/* eglSwapBuffers is normally called on the GL/render thread, which may not be
 * the same thread as the main loop. Keep the start timestamp thread-local so
 * the pair can never be crossed. */
static __thread uint64_t g_swap_t0;

void perf_swap_begin(void) {
  if (!g_perf_on) return;
  g_swap_t0 = armGetSystemTick();
  /* End the previous frame's GPU query here, before the real swap, so the
   * interval covers all GL work issued for the frame (including nxp_draw). */
  if (g_gpu_wanted) gpu_swap_begin();
}

void perf_swap_end(void) {
  if (!g_perf_on) return;
  uint64_t now = armGetSystemTick();
  uint64_t t0 = g_swap_t0 ? g_swap_t0 : now;
  g_swap_t0 = 0;
  uint32_t ns = ticks_to_ns32(now - t0);
  uint32_t f = g_cur_frame;
  PerfSide *p = &g_swap_ring[f & PERF_RING_MASK];
  p->frame = f;
  p->ns = ns;
  __atomic_store_n(&p->valid, 1u, __ATOMIC_RELEASE);
  if (g_gpu_wanted) gpu_swap_end();
}

void perf_hotkey(uint64_t held_buttons) {
  if (!g_perf_on) return;
  const uint64_t combo = HidNpadButton_L | HidNpadButton_R | HidNpadButton_StickL;
  if ((held_buttons & combo) == combo) {
    if (g_hotkey_frames < 1000) g_hotkey_frames++;
    if (g_hotkey_frames == 30) {
      g_capture_id++;
      if (!g_capture_id) g_capture_id = 1;
      g_capture_start_frame = g_cur_frame;
      g_capture_autoflush_frame = g_cur_frame + PERF_CAPTURE_FRAMES + PERF_DRAIN_FRAMES;
      /* Write out pre-mark idle frames now so they cannot occupy ring space
       * that the new 3604-frame capture is about to need. */
      perf_request_flush();
      debugPrintf("[perf] capture %u started at frame %u (auto-flush in %u frames)\n",
                  g_capture_id, g_cur_frame, PERF_CAPTURE_FRAMES);
    }
  } else {
    g_hotkey_frames = 0;
  }
}

void perf_request_flush(void) {
  if (!g_started) return;
  mutexLock(&g_lock);
  g_flush_req = 1;
  condvarWakeOne(&g_cv);
  mutexUnlock(&g_lock);
}

/* --------------------------------------------------------------- worker */
static void thread_stats_sample(void) {
  uint64_t now = armGetSystemTick();
  uint64_t wall = now - g_last_sample_tick;
  if (!wall) return;
  g_last_sample_tick = now;

  DiagThreadTick s[PERF_THREADS];
  int n = diag_sample_thread_ticks(s, PERF_THREADS);
  if (n <= 0) return;
  for (int j = 0; j < g_tstat_n; j++) g_tstats[j].seen = 0;
  for (int i = 0; i < n; i++) {
    if (!s[i].ticks) continue;
    g_thread_ticks_ok = 1;
    int k = -1;
    for (int j = 0; j < g_tstat_n; j++)
      if (g_tstats[j].tid == s[i].tid) { k = j; break; }
    if (k < 0 && g_tstat_n < PERF_THREADS) {
      k = g_tstat_n++;
      memset(&g_tstats[k], 0, sizeof g_tstats[k]);
      g_tstats[k].tid = s[i].tid;
      g_tstats[k].last_ticks = s[i].ticks;
    }
    if (k < 0) continue;
    PerfThreadStat *t = &g_tstats[k];
    t->seen = 1;
    t->wait_kind = s[i].wait_kind;
    t->priority = s[i].priority;
    t->affinity = s[i].affinity;
    strncpy(t->name, s[i].name, sizeof t->name - 1);
    t->name[sizeof t->name - 1] = 0;
    uint64_t delta = (s[i].ticks >= t->last_ticks) ? s[i].ticks - t->last_ticks : 0;
    t->last_ticks = s[i].ticks;
    t->busy_ticks += delta;
    t->wall_ticks += wall;
    uint32_t pct = wall ? (uint32_t)((delta * 100ull) / wall) : 0;
    if (pct > t->max_pct) t->max_pct = pct;
  }
}

static int cmp_u32(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return x < y ? -1 : (x > y ? 1 : 0);
}

static void write_stats(FILE *f, const char *name, uint32_t *v, int n) {
  if (n <= 0) { fprintf(f, "  %-7s n=0\n", name); return; }
  qsort(v, (size_t)n, sizeof v[0], cmp_u32);
  uint64_t sum = 0;
  for (int i = 0; i < n; i++) sum += v[i];
  uint32_t p50 = v[(n * 50) / 100];
  uint32_t p95 = v[(n * 95) / 100];
  uint32_t p99 = v[(n * 99) / 100];
  uint32_t over16 = 0, over33 = 0, over50 = 0;
  for (int i = 0; i < n; i++) {
    if (v[i] > 16700000u) over16++;
    if (v[i] > 33300000u) over33++;
    if (v[i] > 50000000u) over50++;
  }
#define PCT1000(x) ((unsigned)(((uint64_t)(x) * 1000u + (unsigned)n / 2u) / (unsigned)n))
  fprintf(f,
          "  %-7s n=%d avg=%.2fms p50=%.2f p95=%.2f p99=%.2f max=%.2f "
          ">16.7=%u(%u/1000) >33.3=%u(%u/1000) >50=%u(%u/1000)\n",
          name, n, (double)sum / n / 1000000.0,
          p50 / 1000000.0, p95 / 1000000.0, p99 / 1000000.0,
          v[n - 1] / 1000000.0,
          over16, PCT1000(over16), over33, PCT1000(over33),
          over50, PCT1000(over50));
#undef PCT1000
}

static const char *wait_name(int k) {
  switch (k) {
    case DIAG_W_COND: return "cond";
    case DIAG_W_JOIN: return "join";
    case DIAG_W_SEM:  return "sem";
    case DIAG_W_MUTEX:return "mutex";
    case DIAG_W_RWLOCK:return "rwlock";
    case DIAG_W_FUTEX:return "futex";
    default: return "run";
  }
}

static void perf_flush(void) {
  if (!g_ring) return;
  uint32_t head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
  uint32_t tail = g_flush_seq;
  uint32_t dropped = 0;
  if (head - tail > PERF_RING) {
    dropped = head - tail - PERF_RING;
    tail = head - PERF_RING;
  }
  if (head == tail) return;

  FILE *csv = fopen(GAME_HOME "/perf.csv", "a+");
  if (!csv) return;
  fseek(csv, 0, SEEK_END);
  if (ftell(csv) == 0) fputs(PERF_CSV_HEADER, csv);

  FILE *sum = fopen(GAME_HOME "/perf_summary.txt", "a");
  FILE *thr = fopen(GAME_HOME "/perf_threads.csv", "a+");
  if (thr) {
    fseek(thr, 0, SEEK_END);
    if (ftell(thr) == 0)
      fputs("t_ms,name,tid,cpu_pct,max_1s_pct,wait,priority,affinity\n", thr);
  }

  /* First pass: CSV rows and capture bounds. */
  int n = 0;
  uint32_t cap_min = 0xFFFFFFFFu, cap_max = 0;
  for (uint32_t i = tail; i != head; i++) {
    const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
    PerfSide *sp = &g_swap_ring[r->frame & PERF_RING_MASK];
    PerfSide *gp = &g_gpu_ring[r->frame & PERF_RING_MASK];
    int sw_ok = (__atomic_load_n(&sp->valid, __ATOMIC_ACQUIRE) && sp->frame == r->frame);
    int gp_ok = (__atomic_load_n(&gp->valid, __ATOMIC_ACQUIRE) && gp->frame == r->frame);
    char swbuf[16], gpbuf[16];
    if (sw_ok) snprintf(swbuf, sizeof swbuf, "%.3f", sp->ns / 1000000.0);
    else       snprintf(swbuf, sizeof swbuf, "-");
    if (gp_ok) snprintf(gpbuf, sizeof gpbuf, "%.3f", gp->ns / 1000000.0);
    else       snprintf(gpbuf, sizeof gpbuf, "-");
    fprintf(csv, "%u,%u,%u,%u,%.3f,%.3f,%.3f,%.3f,%u,%u,%.3f,%.3f,%s,%s,0x%x\n",
            r->frame, r->capture, r->cap_frame, r->t_ms,
            r->total_ns / 1000000.0, r->pre_ns / 1000000.0,
            r->render_ns / 1000000.0, r->main_cpu_ns / 1000000.0,
            r->audio_cb, r->fmod_cb,
            r->audio_cpu_ns / 1000000.0, r->fmod_cpu_ns / 1000000.0,
            swbuf, gpbuf, r->flags);

    n++;
    if (r->capture < cap_min) cap_min = r->capture;
    if (r->capture > cap_max) cap_max = r->capture;
  }

  /* Per-capture summary. Normally one capture per 60 s window, but a periodic
   * flush can land in the middle of one. */
  if (sum) {
    u64 mem_total = 0, mem_used = 0;
    svcGetInfo(&mem_total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&mem_used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    fprintf(sum, "\n===== perf window: %d frames, %u dropped =====\n", n, dropped);
    fprintf(sum, " config: render=%dx%d log=%d perf_gpu=%d\n",
            screen_width, screen_height, config.log, config.perf_gpu);
    if (mem_total)
      fprintf(sum, " memory: used=%llu MB free=%llu MB\n",
              (unsigned long long)(mem_used >> 20),
              (unsigned long long)(((mem_total > mem_used) ? (mem_total - mem_used) : 0) >> 20));
    for (uint32_t cap = cap_min; cap <= cap_max; cap++) {
      int nc = 0, nsw = 0, ngp = 0;
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) nc++;
      }
      if (!nc) continue;
      fprintf(sum, " capture %u: %d frames\n", cap, nc);
      uint32_t *tmp = malloc((size_t)nc * sizeof(uint32_t));
      if (!tmp) break;
      /* total */
      for (uint32_t i = tail, k = 0; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) tmp[k++] = r->total_ns;
      }
      write_stats(sum, "total", tmp, nc);
      /* pre-render (input, hotkey, choreographer pulse, legacy timers) */
      for (uint32_t i = tail, k = 0; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) tmp[k++] = r->pre_ns;
      }
      write_stats(sum, "pre", tmp, nc);
      /* nativeRender only */
      for (uint32_t i = tail, k = 0; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) tmp[k++] = r->render_ns;
      }
      write_stats(sum, "render", tmp, nc);
      /* main-thread CPU time over the same interval */
      int ncpu = 0;
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap && (r->flags & PF_CPU_VALID))
          tmp[ncpu++] = r->main_cpu_ns;
      }
      write_stats(sum, "maincpu", tmp, ncpu);
      /* audio callback CPU time attributed to the frame it completed in */
      for (uint32_t i = tail, k = 0; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) tmp[k++] = r->audio_cpu_ns;
      }
      write_stats(sum, "audioC", tmp, nc);
      for (uint32_t i = tail, k = 0; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture == cap) tmp[k++] = r->fmod_cpu_ns;
      }
      write_stats(sum, "fmodC", tmp, nc);
      /* swap */
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture != cap) continue;
        PerfSide *sp = &g_swap_ring[r->frame & PERF_RING_MASK];
        if (__atomic_load_n(&sp->valid, __ATOMIC_ACQUIRE) && sp->frame == r->frame)
          tmp[nsw++] = sp->ns;
      }
      write_stats(sum, "swap", tmp, nsw);
      /* gpu */
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture != cap) continue;
        PerfSide *gp = &g_gpu_ring[r->frame & PERF_RING_MASK];
        if (__atomic_load_n(&gp->valid, __ATOMIC_ACQUIRE) && gp->frame == r->frame)
          tmp[ngp++] = gp->ns;
      }
      write_stats(sum, "gpu", tmp, ngp);
      fprintf(sum, "  gpu     timer: %s (%d frames with a result)\n", g_gpu_reason, ngp);
      /* hitches outside vsync multiples */
      uint32_t b16 = 0, b20 = 0, b25 = 0, b33 = 0, b40 = 0, b50 = 0;
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture != cap) continue;
        uint32_t v = r->total_ns;
        if (v < 16700000u) continue;
        if (v < 20000000u) b16++;
        else if (v < 25000000u) b20++;
        else if (v < 33400000u) b25++;
        else if (v < 40000000u) b33++;
        else if (v < 50000000u) b40++;
        else b50++;
      }
      fprintf(sum, "  buckets: 16.7-20=%u 20-25=%u 25-33.3=%u 33.3-40=%u 40-50=%u >50=%u\n",
              b16, b20, b25, b33, b40, b50);
      /* Does an SDL audio callback coincide with a slow frame? This is the
       * direct check for the "slow every 7-9 frames" audio-cycle hypothesis. */
      uint32_t slow = 0, slow_cb = 0, frames_cb = 0;
      uint32_t slow_fmod = 0, frames_fmod = 0;
      uint32_t prev_cb = 0, prev_fmod = 0;
      int have_prev = 0;
      for (uint32_t i = tail; i != head; i++) {
        const PerfFrame *r = &g_ring[i & PERF_RING_MASK];
        if (r->capture != cap) continue;
        if (have_prev && r->audio_cb != prev_cb) {
          frames_cb++;
          if (r->total_ns > 16700000u) slow_cb++;
        }
        if (have_prev && r->fmod_cb != prev_fmod) {
          frames_fmod++;
          if (r->total_ns > 16700000u) slow_fmod++;
        }
        if (r->total_ns > 16700000u) slow++;
        prev_cb = r->audio_cb;
        prev_fmod = r->fmod_cb;
        have_prev = 1;
      }
      fprintf(sum, "  audio: SDL cb in %u frames (%u/%u slow); FMOD cb in %u frames (%u/%u slow)\n",
              frames_cb, slow_cb, slow, frames_fmod, slow_fmod, slow);
      free(tmp);
      if (cap == 0xFFFFFFFFu) break;
    }
    if (g_tstat_n == 0)
      fprintf(sum, " per-thread CPU: no sample yet (first sample is at 1 s)\n");
    else if (!g_thread_ticks_ok)
      fprintf(sum, " per-thread CPU: kernel tick counter unavailable/zero\n");
    else
      fprintf(sum, " per-thread CPU: see perf_threads.csv\n");
    fprintf(sum, "\n");
    fclose(sum);
  }

  /* Thread CPU table. Percentages are over the sampled window, not per frame. */
  if (thr) {
    uint32_t tms = now_ms();
    for (int i = 0; i < g_tstat_n; i++) {
      PerfThreadStat *t = &g_tstats[i];
      if (!t->wall_ticks) continue;
      double pct = (double)t->busy_ticks * 100.0 / (double)t->wall_ticks;
      fprintf(thr, "%u,%s,%llu,%.1f,%u,%s,%d,0x%llx\n", tms,
              t->name[0] ? t->name : "?", (unsigned long long)t->tid,
              pct, t->max_pct, wait_name(t->wait_kind),
              t->priority, (unsigned long long)t->affinity);
      t->busy_ticks = 0;
      t->wall_ticks = 0;
      t->max_pct = 0;
    }
    fclose(thr);
  }
  fclose(csv);
  g_flush_seq = head;
  fsdevCommitDevice("sdmc");
}

static void perf_worker(void *arg) {
  (void)arg;
  g_last_sample_tick = armGetSystemTick();
  g_last_flush_tick = g_last_sample_tick;
  for (;;) {
    mutexLock(&g_lock);
    if (!g_run && !g_flush_req) { mutexUnlock(&g_lock); break; }
    if (!g_flush_req)
      condvarWaitTimeout(&g_cv, &g_lock, PERF_FLUSH_WAIT_NS);
    int flush = g_flush_req;
    g_flush_req = 0;
    int run = g_run;
    mutexUnlock(&g_lock);

    if (g_perf_on) {
      uint64_t now = armGetSystemTick();
      if (now - g_last_sample_tick >= PERF_SAMPLE_NS) {
        thread_stats_sample();   /* updates g_last_sample_tick itself */
      }
      if (now - g_last_flush_tick >= PERF_PERIODIC_NS) {
        flush = 1;
        g_last_flush_tick = now;
      }
    }
    if (flush) perf_flush();
    if (!run) break;
  }
}

/* Boot-time proof that perf=1 actually reached this module. This is the only
 * write done on the game thread: no frame data, just a header/status file so a
 * missing perf.csv immediately distinguishes "harness off/old NRO" from
 * "worker never flushed". */
static void perf_prepare_files(const char *status) {
  FILE *csv = fopen(GAME_HOME "/perf.csv", "a+");
  if (csv) {
    fseek(csv, 0, SEEK_END);
    if (ftell(csv) == 0) fputs(PERF_CSV_HEADER, csv);
    fclose(csv);
  } else {
    debugPrintf("[perf] cannot create/open %s/perf.csv\n", GAME_HOME);
  }
  FILE *st = fopen(GAME_HOME "/perf_status.txt", "a");
  if (st) {
    fprintf(st, "%s\n", status);
    fclose(st);
  } else {
    debugPrintf("[perf] cannot create/open %s/perf_status.txt\n", GAME_HOME);
  }
}

void perf_init(void) {
  g_perf_on = 0;
  if (!config.perf) return;
  {
    char status[160];
    snprintf(status, sizeof status,
             "perf init: render=%dx%d perf_gpu=%d log=%d",
             screen_width, screen_height, config.perf_gpu, config.log);
    perf_prepare_files(status);
  }

  size_t bytes = (size_t)PERF_RING * (sizeof(PerfFrame) + 2 * sizeof(PerfSide));
  void *mem = calloc(1, bytes);
  if (!mem) {
    perf_prepare_files("perf init: ring allocation FAILED; harness off");
    fsdevCommitDevice("sdmc");
    debugPrintf("[perf] ring allocation (%u bytes) failed; harness off\n",
                (unsigned)bytes);
    return;
  }
  g_ring = (PerfFrame *)mem;
  g_swap_ring = (PerfSide *)(g_ring + PERF_RING);
  g_gpu_ring = g_swap_ring + PERF_RING;

  g_epoch_tick = armGetSystemTick();
  g_last_begin_tick = g_epoch_tick;
  g_last_sample_tick = g_epoch_tick;
  g_last_flush_tick = g_epoch_tick;
  g_audio_tick_last = opensles_audio_cb_ticks();
  g_fmod_tick_last = opensles_fmod_cb_ticks();
  g_head = 0;
  g_flush_seq = 0;
  g_capture_id = 1;
  g_capture_start_frame = 0;
  g_capture_autoflush_frame = 0;
  g_have_last_begin = 0;
  g_hotkey_frames = 0;
  g_gpu_wanted = config.perf_gpu;
  g_gpu_state = 0;
  g_gpu_reason = config.perf_gpu ? "not probed" : "disabled by perf_gpu=0";
  memset(g_query, 0, sizeof g_query);
  for (int i = 0; i < PERF_QN; i++) g_qstate[i] = 0;
  g_active_q = -1;

  mutexInit(&g_lock);
  condvarInit(&g_cv);
  g_run = 1;
  Result rc = threadCreate(&g_thread, perf_worker, NULL, NULL, 0x8000, 0x3B, -2);
  if (R_SUCCEEDED(rc)) {
    rc = threadStart(&g_thread);
    if (R_FAILED(rc)) threadClose(&g_thread);
  }
  if (R_FAILED(rc)) {
    g_run = 0;
    free(mem);
    g_ring = NULL; g_swap_ring = NULL; g_gpu_ring = NULL;
    char status[96];
    snprintf(status, sizeof status, "perf init: worker start FAILED rc=0x%x", rc);
    perf_prepare_files(status);
    fsdevCommitDevice("sdmc");
    debugPrintf("[perf] worker start failed rc=0x%x; harness off\n", rc);
    return;
  }
  g_started = 1;
  g_perf_on = 1;
  perf_prepare_files("perf init: worker started; waiting for frames");
  fsdevCommitDevice("sdmc");
  debugPrintf("[perf] armed: ring=%u frames, GPU timer=%s, flush worker prio=0x3B\n",
              PERF_RING, config.perf_gpu ? "requested" : "off");
}

void perf_shutdown(void) {
  if (!g_started) { g_perf_on = 0; return; }
  mutexLock(&g_lock);
  g_run = 0;
  g_flush_req = 1;
  condvarWakeAll(&g_cv);
  mutexUnlock(&g_lock);
  threadWaitForExit(&g_thread);
  threadClose(&g_thread);
  g_started = 0;
  g_perf_on = 0;
  void *mem = g_ring;
  g_ring = NULL; g_swap_ring = NULL; g_gpu_ring = NULL;
  free(mem);
}

#ifdef PERF_HOST_TEST
/* Host-side unit test hooks: the fake thread layer does not run the worker. */
void perf_test_flush(void) { perf_flush(); }
void perf_test_sample(void) { thread_stats_sample(); }
#endif
