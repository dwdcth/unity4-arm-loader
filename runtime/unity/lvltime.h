/* round-304: opt-in scene-load timing + thread CPU sampler.
 * All timestamps come from CLOCK_MONOTONIC (u4_lt_now_ms) so [LVLTIME] and
 * [THRSAMP] lines can be joined with each other and with the HUD clock.
 * Event lines carry wall/thread/process deltas since the previous event:
 *   d_thr ~= dt        -> UnityMain-bound single-core work
 *   d_proc >> d_thr    -> worker threads (UnityWorker deserialize, IO)
 *   d_thr ~= 0, d_proc ~= 0 -> idle that frame — NOT proof of storage
 *   wait: round-304 showed low thread CPU can be sampling artifacts, and
 *   the real stall was main-thread compute (frame 700: render=6394ms
 *   with frame_thr=5751ms). Only rule things out with d_proc evidence.
 * The sampler thread only reads /proc — it never touches Unity APIs. */
#ifndef U4_LVLTIME_H
#define U4_LVLTIME_H

int u4_lvltime_enabled(void); /* 1 when U4_LVLTIME is on */
void u4_lvltime_init(void);   /* parse env, maybe start sampler (call once, early) */
void u4_lvltime_quit(void);   /* ask the sampler thread to exit */

/* called from UnityMain around the LoadLevelAsync icall */
void u4_lvltime_loadlevel_enter(const char *scene, int index, int block);
void u4_lvltime_loadlevel_ret(const char *scene, int index);

/* called from the render thread around nativeRender; level = current
 * Application.loadedLevel (or -1 if the icall is unavailable) */
void u4_lvltime_render_begin(void);
void u4_lvltime_render_end(int level, unsigned long frame);

#endif
