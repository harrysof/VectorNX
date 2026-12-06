/* perf.h -- low-overhead frame-time harness.
 *
 * Disabled by default (config perf=0): every entry point is a single branch.
 * Enabled (perf=1), the game thread only stores timestamps and records into a
 * preallocated RAM ring. All formatting and SD I/O happens on a low-priority
 * worker thread.
 */
#ifndef PERF_H
#define PERF_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start the worker if config.perf is set. Call once after read_config(). */
void perf_init(void);
void perf_shutdown(void);

/* Cheap gate for the render loop. */
int  perf_on(void);

/* Render-thread timing. begin() at the top of the frame, render_begin() right
 * before the native render call, end() after it returns. All are no-ops when
 * perf is off. */
void perf_frame_begin(int frame);
void perf_render_begin(void);
void perf_frame_end(int frame);

/* Called from the eglSwapBuffers wrapper on the GL thread. begin() is the
 * instant before the real eglSwapBuffers, end() the instant after it. The GPU
 * timer query is bracketed between one swap's end and the next swap's begin. */
void perf_swap_begin(void);
void perf_swap_end(void);

/* L+R+StickL for 30 frames starts a new capture window. The window auto-flushes
 * 3604 frames later (600 warm-up + 3000 measured + 4 drain). Pass the current
 * held buttons; cheap when perf is off. */
void perf_hotkey(uint64_t held_buttons);

/* Ask the worker to write the RAM ring to SD. Safe from any thread. */
void perf_request_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* PERF_H */
