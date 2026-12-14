/*
 * plugin_xkfyz.c -- game plugin for 《侠客风云传》 (Tale of Wuxia,
 * com.bianfeng.xkdj.taptap, Unity 4.7.2f1 Mono, armeabi-v7a).
 *
 * This is the ONLY file with game-specific knowledge; it links on top
 * of the generic runtime (u4_plugin_impl overrides the weak default).
 * Everything it needs from the engine is exported through u4_icall.h.
 *
 * What lives here and why:
 *   - BFSdk channel SDK fake JNI: the C# side probes the publish channel
 *     through AndroidJavaObject; answer enough to keep the boot flow on
 *     its "channel OK" path.
 *   - START menu sequence: hide the tutorial-joystick guide overlay, then
 *     pop the settings/save panel (cFormGuide|HideJoyStick ->
 *     cFormSettingNew|Show) through the UnitySendMessage channel.
 *   - B (cancel): inject Esc (KeyCode 27) plus the modal's own close
 *     handler (cFormSettingNew|OnBtnClose).
 *   - NGUI collider wake-up: the game's UI buttons ship flat prefab
 *     BoxColliders (size.z == 0 / isTrigger == 1) that PhysX never
 *     registers, so NGUI raycast clicks can never land. On the first
 *     touch of every UI interaction we walk UI Root, thicken + untrigger
 *     + re-enable the colliders of active input controls.
 *   - zero-Z scale restore: NGUI flattens some 2D transforms to Z=0; a
 *     local BoxCollider thickness cannot survive a zero scale on its
 *     path, so restore localScale.z from scale.x up the chain.
 *   - fullscreen Mask kill: the game covers the screen with a "Mask"
 *     GameObject that eats clicks; deactivate it on first sight.
 *   - walk mode probe: in develop/town scenes the on-screen ETJoyStick
 *     object exists — the runtime then synthesizes its drag from the
 *     left stick ([input] joy_x/joy_y/joy_r in game.ini) and the cursor
 *     follows the right stick alone.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "u4_plugin.h"
#include "u4_icall.h"

/* ---------------- BFSdk channel SDK fake JNI ----------------
 * Method IDs handed out from our own tag space (odd pointers, never
 * colliding with the generic tags). */
#define BF_TAG_BASE 0x1000
static int bf_tag_of(const char *name, const char *sig);

/* Only answer on the game's own channel classes — generic names like
 * "init"/"onResume" exist on engine-relevant Java classes too. */
static int is_bfsdk_class(const char *class_name) {
  return class_name && (strstr(class_name, "bfsdk") ||
                        strstr(class_name, "BFSdk") ||
                        strstr(class_name, "bianfeng"));
}

static void *bf_jni_method_id(const char *class_name, const char *name,
                              const char *sig) {
  if (!is_bfsdk_class(class_name))
    return NULL;
  int t = bf_tag_of(name, sig);
  if (t)
    fprintf(stderr, "[BFSdk] %s.%s%s -> tag 0x%x\n", class_name, name,
            sig ? sig : "", t);
  return t ? (void *)(uintptr_t)(BF_TAG_BASE + t) : NULL;
}

/* All channel calls succeed benignly: booleans true, ints 0/1, voids
 * absorbed. The boot flow only checks "no exception thrown". */
static int bf_jni_call(char kind, void *mid, unsigned long *ret) {
  uintptr_t t = (uintptr_t)mid;
  if (t < BF_TAG_BASE || t >= BF_TAG_BASE + 64)
    return 0; /* not ours */
  switch (kind) {
    case 'B': case 'b': *ret = 1; break;   /* consent/age/login gates */
    case 'I': case 's': *ret = 0; break;   /* no pending ads/cdkey */
    case 'O': case 'S': *ret = 0; break;   /* null object results */
    default: break;                        /* 'V'/'v'/'F': nothing */
  }
  static int n = 0;
  if (n++ < 30)
    fprintf(stderr, "[BFSdk] call kind=%c tag=0x%lx -> %lu\n", kind,
            (unsigned long)t, kind == 'B' || kind == 'b' ? 1ul : *ret);
  return 1;
}

/* Channel surface the game probes at boot. Anything else falls back to
 * the runtime's generic stub. */
static int bf_tag_of(const char *name, const char *sig) {
  (void)sig;
  static const struct { const char *n; int t; } tab[] = {
      {"init", 1},          {"onGameStart", 2},   {"onGameExit", 3},
      {"login", 4},         {"logout", 5},        {"isLogin", 6},
      {"getUserID", 7},     {"getChannelID", 8},  {"showExitDialog", 9},
      {"pay", 10},          {"onPayFinish", 11},  {"showBanner", 12},
      {"showInterstitial", 13}, {"showVideo", 14}, {"onVideoFinish", 15},
      {"openUserCenter", 16}, {"switchAccount", 17}, {"submitGameData", 18},
      {"onCreate", 19}, {"onResume", 20}, {"onPause", 21}, {"onDestroy", 22},
      {NULL, 0}};
  if (!name)
    return 0;
  for (int i = 0; tab[i].n; i++)
    if (strcmp(name, tab[i].n) == 0)
      return tab[i].t;
  return 0;
}

/* ---------------- START menu / B cancel ---------------- */
static const char *menu_message(int idx) {
  static const char *const msgs[] = {
      "cFormGuide|HideJoyStick", /* hide the tutorial guide mask first so
                                  * it cannot eat the panel clicks */
      "cFormSettingNew|Show",
  };
  if (idx < 0 || idx >= 2) return NULL;
  return msgs[idx];
}

static void on_cancel_press(int *keycode_out, const char **msg_out) {
  /* the game's cancel paths (battle targeting via UINGUI.Update's
   * GetKey(Escape)) key off Esc, which the touch channel alone never
   * reaches; the game also has no Esc handler for modals, so post the
   * settings panel's own close handler. */
  if (keycode_out) *keycode_out = 27; /* Unity KeyCode.Escape */
  if (msg_out) *msg_out = "cFormSettingNew|OnBtnClose";
}

/* ---------------- zero-Z scale restore ----------------
 * NGUI flattens some 2D transforms (including difficulty cards) to Z=0.
 * A local BoxCollider thickness cannot survive a zero scale on its
 * path. */
static void restore_ui_depth(void *tr) {
  if (!u4_real_getlossy || !u4_get_local_scale || !u4_set_local_scale ||
      !u4_get_parent)
    return;
  float scale[3];
  u4_real_getlossy(tr, scale);
  if (scale[2] != 0.0f) return;
  for (; tr; tr = u4_get_parent(tr)) {
    u4_get_local_scale(tr, scale);
    if (scale[2] == 0.0f && scale[0] != 0.0f && scale[1] != 0.0f) {
      scale[2] = scale[0];
      u4_set_local_scale(tr, scale);
    }
  }
}

/* ---------------- NGUI collider wake-up ---------------- */
typedef struct {
  void *box, *listener, *button, *input;
} UiTypes;

/* Only active, enabled UI buttons need registering with PhysX. Test the
 * trigger flag itself so later scenes do not depend on cached Mono
 * objects. */
static void sweep_colliders(void *tr, const UiTypes *types) {
  int children = u4_real_childcount(tr);
  for (int i = 0; i < children; i++) {
    void *child = u4_real_getchild(tr, i);
    void *go = child ? u4_real_intgo(child) : NULL;
    if (!go || !u4_real_activeinh(go)) continue;
    void *col = u4_real_getcomp(go, types->box);
    if (col && u4_real_colenabled(col)) {
      char name[96] = "";
      u4_monostr_ascii(u4_real_objname(go), name, sizeof name);
      float size[3];
      u4_real_boxgetsize(col, size);
      int trigger = u4_real_colistrigger(col);
      /* A flattened background panel can cover every card in the same
       * plane. Only register the colliders belonging to input controls. */
      if (strcmp(name, "Mask") != 0 && strcmp(name, "NameBackground") != 0 &&
          (trigger || size[2] < 1.0f) &&
          (u4_real_getcomp(go, types->listener) ||
           u4_real_getcomp(go, types->button) ||
           u4_real_getcomp(go, types->input))) {
        restore_ui_depth(child);
        if (size[2] < 1.0f) {
          size[2] = 10.0f;
          u4_real_boxsetsize(col, size);
        }
        if (trigger) u4_real_colsettrigger(col, 0);
        u4_real_colsetenabled(col, 0);
        u4_real_colsetenabled(col, 1);
        if (getenv("U4_INDBG"))
          fprintf(stderr,
                  "[SWEEP] enabled %s size=%.0f,%.0f,%.0f trigger=%d\n",
                  name, size[0], size[1], size[2], trigger);
      }
    }
    sweep_colliders(child, types);
  }
}

/* fires from the runtime on every Input.GetTouchCount icall; do the
 * one-per-press sweep at the touch's BEGAN */
static void on_touch_poll(void) {
  extern int u4_vi_state;
  static int checked_press;
  if (u4_vi_state != 1) checked_press = 0;
  if (u4_vi_state == 1 && !checked_press &&
      u4_real_gofind && u4_real_gogettr && u4_real_getchild &&
      u4_real_childcount && u4_real_intgo && u4_real_activeinh &&
      u4_real_getcomp && u4_real_objname && u4_real_boxgetsize &&
      u4_real_boxsetsize && u4_real_colenabled && u4_real_colsetenabled &&
      u4_real_colistrigger && u4_real_colsettrigger && u4_mono_strnew &&
      u4_mono_domget) {
    checked_press = 1;
    void *dom = u4_mono_domget();
    void *root = u4_real_gofind(u4_mono_strnew(dom, "UI Root"));
    void *tr = root ? u4_real_gogettr(root) : NULL;
    if (tr) {
      UiTypes types = {u4_mono_strnew(dom, "BoxCollider"),
                       u4_mono_strnew(dom, "UIEventListener"),
                       u4_mono_strnew(dom, "UIButton"),
                       u4_mono_strnew(dom, "UIInput")};
      sweep_colliders(tr, &types);
    }
  }
}

/* ---------------- fullscreen Mask kill ---------------- */
static int on_send_message(void *go, const char *go_name, const char *method) {
  (void)method;
  extern int u4_vi_state;
  if (u4_vi_state != 0 && u4_real_setactive && strcmp(go_name, "Mask") == 0) {
    static int killed = 0;
    if (killed++ < 20) {
      fprintf(stderr, "[VI] *** killing fullscreen Mask %p ***\n", go);
      u4_real_setactive(go, 0);
    }
    return 1; /* swallow — the engine would just forward it anyway */
  }
  return 0;
}

/* ---------------- walk mode probe ----------------
 * Return 1 when the in-game virtual joystick object exists (develop /
 * town scenes): the runtime then synthesizes its drag from the left
 * stick and the cursor tracks the right stick alone. */
static int probe_walk_mode(void) {
  static int n = 0;
  void *o = NULL;
  if (u4_real_gofind && u4_mono_domget && u4_mono_strnew)
    o = u4_real_gofind(u4_mono_strnew(u4_mono_domget(), "ETJoyStick"));
  (n++ < 8) && fprintf(stderr, "[WALK] ETJoyStick probe -> %p\n", o);
  return o != NULL;
}

/* ---------------- the plugin ---------------- */
const u4_plugin_t u4_plugin_impl = {
    .name = "xkfyz (Tale of Wuxia)",
    .package_name = NULL, /* game.ini [game] package carries it */
    .jni_method_id = bf_jni_method_id,
    .jni_call = bf_jni_call,
    .on_touch_poll = on_touch_poll,
    .on_send_message = on_send_message,
    .probe_walk_mode = probe_walk_mode,
    .on_teximage2d = NULL, /* ASTC atlas substitution not needed on the
                            * device target (Mali-G52 has no ASTC but the
                            * game's UI ships RGBA4444 already) */
    .menu_message = menu_message,
    .on_cancel_press = on_cancel_press,
};
