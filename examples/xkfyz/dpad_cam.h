/*
 * dpad_cam.h -- pure D-pad camera math (host-testable, no engine deps).
 *
 * Used by plugin_xkfyz.c's on_dpad_camera to step the game camera's
 * yaw/zoom/tilt fields one frame at a time. Kept in its own translation
 * unit so tests/dpad_cam_test.c compiles it on the host.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_DPAD_CAM_H
#define U4_DPAD_CAM_H

/* Angle step for an orbit yaw field. When the controller's own limits are
 * usable (mx > mn) the result clamps to [mn,mx]; otherwise the yaw is
 * treated as unconstrained and wraps into [0,360). */
float u4_cam_orbit_step(float cur, float delta, float mn, float mx, int wrap360);

/* Linear step for a zoom/tilt field. Clamps to [mn,mx] when the
 * controller's own limits are usable; falls back to [fb_min,fb_max] when
 * they are inverted (mx <= mn — broken prefabs do ship that way). */
float u4_cam_clamp_step(float cur, float delta, float mn, float mx,
                        float fb_min, float fb_max);

#endif
