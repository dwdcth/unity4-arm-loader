/*
 * u4_plugin.h -- game-specific extension interface.
 *
 * The runtime (runtime/) is game-agnostic: every piece of logic that is
 * specific to ONE game lives in a plugin translation unit that implements
 * `u4_plugin_impl` and is linked on top of the runtime (see
 * runtime/plugin_default.c for the empty default and
 * examples/xkfyz/plugin_xkfyz.c for a full example).
 *
 * Linkage: plugin_default.c defines `u4_plugin_impl` as a WEAK symbol.
 * A plugin provides a strong definition which overrides it at link time,
 * so `make generic` builds a universal loader with no game code and
 * `make example-xkfyz` builds the same runtime + game plugin.
 *
 * All callbacks run on the engine's own thread(s) noted per callback and
 * may be omitted (NULL) — the runtime checks before every call.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_PLUGIN_H
#define U4_PLUGIN_H

#include <stddef.h>

typedef struct u4_plugin {
  const char *name; /* for the boot log */

  /* Boot-time customization of the fake-JNI identity. Called once before
   * the game libraries load. Return a package name the engine's
   * getPackageName() / getPackName() queries should report, or NULL to
   * use the [game] package value from game.ini. (main thread) */
  const char *(*package_name)(void);

  /* A game SDK / channel class (anything the C# side reaches through
   * AndroidJavaObject) needs a bespoke JNI answer. Called from the fake
   * JNIEnv on every GetMethodID whose (name, sig) was NOT matched by the
   * built-in Unity/Android surface. class_name is the FindClass-registered
   * name of the receiver (NULL when unknown) — SCOPE YOUR ANSWER TO YOUR
   * GAME'S OWN CLASSES or you will shadow engine-relevant Java methods
   * that happen to share a name. Return a stable pointer to hand back as
   * the method ID, or NULL to fall through to the generic tag. */
  void *(*jni_method_id)(const char *class_name, const char *name,
                         const char *sig);

  /* Called before the generic Call*Method dispatch. kind is 'O' object,
   * 'I' int, 'F' float, 'B' boolean, 'V' void, 'S' static-object,
   * 's' static-int... Return 1 when the call was fully handled (the
   * generic stub is skipped), 0 to fall through. `ret` receives the
   * 64-bit result (floats: softfp bit pattern). */
  int (*jni_call)(char kind, void *mid, unsigned long *ret);

  /* Main-thread safe point: fires on every Input.GetTouchCount icall
   * after the engine is up (the proven-safe spot to walk the managed
   * object tree, fix colliders, ...). (Unity/Mono thread) */
  void (*on_touch_poll)(void);

  /* GameObject.SendMessage interception. go_name/method are ASCII copies
   * (never NULL, "?" when unreadable). Return 1 to swallow the message,
   * 0 to forward it to the engine untouched. (Mono thread) */
  int (*on_send_message)(void *go, const char *go_name, const char *method);

  /* Walk-mode probe: return 1 when the in-game virtual joystick object
   * exists (scene where the left stick should drive a synthesized drag
   * instead of the mouse cursor). Called at most once per drag start.
   * (Unity/Mono thread) */
  int (*probe_walk_mode)(void);

  /* Texture substitution hook inside glTexImage2D: return 1 when the
   * upload was fully replaced (e.g. re-uploaded as compressed ASTC), 0
   * to let the original upload proceed. (GL render thread) */
  int (*on_teximage2d)(int w, int h, int level, int internalformat,
                       unsigned format, unsigned type,
                       const unsigned char *pixels);

  /* START-button menu sequence: the gamepad core fires the entries in
   * order (one per frame pump) whenever the player presses START alone;
   * idx counts from 0 on each press. Return NULL to stop. Each string is
   * one "GameObject|Method" UnitySendMessage message. */
  const char *(*menu_message)(int idx);

  /* CANCEL-button (B) extra behavior on its press edge: `keycode_out`
   * receives a Unity KeyCode to inject through the key pump (0 = none),
   * `msg_out` (may be NULL) one "GameObject|Method" message (NULL =
   * none). (gamepad thread) */
  void (*on_cancel_press)(int *keycode_out, const char **msg_out);

  /* Main-thread safe point: fires at most once per CANCEL (B) press edge
   * inside Unity's main-thread input poll so the plugin can inspect active
   * UI modals and close only the topmost one via SendMessage.
   * (Unity/Mono thread) */
  void (*on_cancel_main)(void);

  /* Main-thread D-pad camera hook: called once per frame inside Unity's
   * main-thread input poll with raw D-pad axes (hat_x: -1 left/+1 right,
   * hat_y: -1 up/+1 down) and frame dt in seconds (clamped 0.001..0.1).
   * Return 1 when an active 3D camera controller owns the D-pad (the
   * runtime then suppresses D-pad cursor/walk movement so left stick
   * walks, right stick moves cursor, and D-pad controls the camera).
   * Return 0 when no 3D camera is active or the feature is disabled.
   * (Unity/Mono thread) */
  int (*on_dpad_camera)(int hat_x, int hat_y, float dt);
} u4_plugin_t;

/* The plugin instance. Weak definition in plugin_default.c (all-NULL);
 * a game plugin overrides it by defining a strong `u4_plugin_impl`. */
extern const u4_plugin_t u4_plugin_impl;

#endif
