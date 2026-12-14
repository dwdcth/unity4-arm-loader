/* round-304 particle-precompute step 2: opt-in observation of the
 * UnityEngine.ParticleSystem::Internal_Simulate icall. Default OFF; when
 * off every entry point is a single flag test. Never prints on the call
 * path — stats accumulate and one [PARTSIM] summary line is flushed per
 * level window and at teardown. Device-verified on Unity 4.7 builds. */
#ifndef U4_PARTSIM_H
#define U4_PARTSIM_H

#include <stdint.h>

int u4_partsim_enabled(void); /* 1 when U4_PARTICLE_TRACE is on */
void u4_partsim_init(void);   /* parse env (call once, early) */

/* bracket one Internal_Simulate icall on UnityMain; t is passed as raw
 * float BITS (softfp icall ABI, see u4_vi_rcallall precedent in main.c).
 * level = Application.loadedLevel at call time, or -2 if unavailable. */
void u4_partsim_begin(void);
void u4_partsim_end(uint32_t t_bits, int level);

/* one-shot summary; also flushed automatically on level change */
void u4_partsim_report(const char *why);

/* round-304 step 3: device run showed zero Internal_Simulate summaries
 * with no [ICALL] probe line, so the sim hook may never have been
 * installed (registration not passing through our mono_add_internal_call
 * interception) and/or the 60s precompute runs inside the native Play
 * path (libunity prewarm string: "Precision issue while prewarming
 * particle system..."). These add default-off counters for the two
 * void(self) sibling icalls (UnityEngine.dll sig 20 00 01, RVA=0) so the
 * next run can tell the cases apart. */
void u4_partsim_play_begin(void);
void u4_partsim_play_end(int level); /* like end, no t */
void u4_partsim_clear(int level);    /* count + time one Internal_Clear */

/* record which icall takeovers actually got installed (0/1 each); printed
 * with every summary so a zero-call line is interpretable */
void u4_partsim_hooks(int sim, int play, int clear);

#endif
