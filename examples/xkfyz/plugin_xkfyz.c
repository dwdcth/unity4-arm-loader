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
 *   - B (cancel): inject Esc (KeyCode 27) for battle cancel, and on the
 *     Unity main thread close the topmost active modal panel (quit/save/
 *     system/settings/character/bag/quest/skills/companions/shop/etc.)
 *     via SendMessage so only open modals close and battle is untouched.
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
 *   - D-pad camera: in 3D scenes the D-pad steers the camera instead of
 *     the cursor — OrbitCam (town/world) via its public fields, battle
 *     CameraControl via its own KeyCode Q/E + Mouse ScrollWheel reads
 *     ([input] dpad_camera* keys in game.ini). 2D/UI scenes fall back
 *     to normal D-pad behavior.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "u4_plugin.h"
#include "u4_icall.h"
#include "dpad_cam.h"
#include "u4_config.h"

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
  /* Keep Esc (KeyCode 27) for battle targeting cancel (UINGUI.Update
   * checks GetKeyDown(Escape)). Modal panel closing runs on the Unity
   * main thread in on_cancel_main() so only an actually open modal is
   * closed. */
  if (keycode_out) *keycode_out = 27; /* Unity KeyCode.Escape */
  if (msg_out) *msg_out = NULL;
}

/* Check whether a modal form is currently visible. Most cForm* objects
 * stay active permanently and toggle a direct child named "Group"
 * (goGroup / m_Group) on Show/Hide; forms with child_name == NULL toggle
 * their own GameObject active state. */
static int modal_is_open(void *go, const char *child_name) {
  if (!go || !u4_real_activeinh(go)) return 0;
  if (!child_name) return 1;
  void *tr = u4_real_gogettr ? u4_real_gogettr(go) : NULL;
  if (!tr || !u4_real_childcount || !u4_real_getchild || !u4_real_intgo ||
      !u4_real_objname)
    return 0;
  int n = u4_real_childcount(tr);
  int matched = 0, any_active = 0;
  for (int i = 0; i < n; i++) {
    void *c = u4_real_getchild(tr, i);
    void *cgo = c ? u4_real_intgo(c) : NULL;
    if (!cgo) continue;
    int act = u4_real_activeinh(cgo) != 0;
    char nm[64] = "";
    u4_monostr_ascii(u4_real_objname(cgo), nm, sizeof nm);
    if (strcmp(nm, child_name) == 0) {
      matched = 1;
      if (act) return 1;
    }
    if (act) any_active = 1;
  }
  return matched ? 0 : any_active;
}

/* Main-thread B-button modal close: inspect closeable modal forms in
 * topmost-first priority order and close at most ONE open panel per
 * press using verified Assembly-CSharp close methods (SendMessageOptions
 * DontRequireReceiver = 1). */
static void on_cancel_main(void) {
  if (!u4_real_gofind || !u4_real_activeinh || !u4_real_gosend ||
      !u4_mono_domget || !u4_mono_strnew)
    return;
  void *dom = u4_mono_domget();
  if (!dom) return;

  static const struct {
    const char *go_name;
    const char *child_name;
    const char *close_method;
  } modals[] = {
      /* Topmost confirmation / alert dialogs */
      {"cFormQuitGame", "Group", "Hide"},
      {"cFormSerialDlg", "Group", "Hide"},
      /* Settings / Save-Load / System overlays */
      {"cFormSaveLoad", "Group", "FormClose"},
      {"cFormSystem", "Group", "SystemClose"},
      {"cFormSettingNew", "Group", "OnBtnClose"},
      /* Achievements / Shop / Post / Legacy Status */
      {"cFormAchievementNew", "Group", "OnBtnClose"},
      {"cFormAchievement", "BackGround", "BtnExitOnClick"},
      {"cFormStore", "Group", "BtnCloseOnClick"},
      {"cFormRelay", "Group", "FormClose"},
      {"cFormStatus", "Group", "BtnCloseOnClick"},
      /* In-game menu panels (character, bag, quest, chronicle, skills, team) */
      {"cFormPlayer", "Group", "Hide"},
      {"cFormPackage", "Group", "Hide"},
      {"cFormTask", "Group", "Hide"},
      {"cFormJingLi", "Group", "Hide"},
      {"cFormWuYi", "Group", "Hide"},
      {"cFormXiaKe", "Group", "OnBtnClose"},
      /* Strategy sub-panel under cFormTime (self-toggled) */
      {"UI Root/cFormTime/Group/UIStrategy", NULL, "OnClickBtnClose"},
  };

  for (size_t i = 0; i < sizeof(modals) / sizeof(modals[0]); i++) {
    void *go = u4_real_gofind(u4_mono_strnew(dom, modals[i].go_name));
    if (!modal_is_open(go, modals[i].child_name)) continue;
    fprintf(stderr, "[PAD] B -> close %s.%s()\n", modals[i].go_name,
            modals[i].close_method);
    u4_real_gosend(go, u4_mono_strnew(dom, modals[i].close_method), NULL, 1);
    return;
  }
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

/* ---------------- D-pad camera ----------------
 * In 3D scenes the D-pad steers the camera instead of the cursor:
 *   - town/world: OrbitCam on Camera.main — we step its public
 *     Rotation/Distance/Tilt fields directly; its own LateUpdate then
 *     applies damping, clamping and wall collision natively.
 *   - battle: CameraControl (on the camera, its parent pivot, or the
 *     object named "CameraControl") — the component itself reads
 *     KeyCode Q/E + "Mouse ScrollWheel", so we just enable its two
 *     flags and feed the keys/axis through the runtime's injection
 *     slots.
 * Returns 1 while a controller owns the D-pad so the runtime suppresses
 * hat->cursor/walk (left stick walks, right stick moves the cursor);
 * returns 0 in 2D/UI scenes so the D-pad keeps its normal behavior. */
static struct {
  int read, on, vertical_tilt;
  float speed, zoom_speed;
} cam_cfg;

static void cam_cfg_load(void) {
  if (cam_cfg.read) return;
  cam_cfg.read = 1;
  cam_cfg.on = u4_config_bool("input", "dpad_camera", 1);
  cam_cfg.speed = (float)u4_config_float("input", "dpad_camera_speed", 90.0);
  if (cam_cfg.speed < 10.0f) cam_cfg.speed = 10.0f;
  if (cam_cfg.speed > 360.0f) cam_cfg.speed = 360.0f;
  cam_cfg.zoom_speed = (float)u4_config_float("input", "dpad_camera_zoom_speed", 12.0);
  if (cam_cfg.zoom_speed < 1.0f) cam_cfg.zoom_speed = 1.0f;
  if (cam_cfg.zoom_speed > 60.0f) cam_cfg.zoom_speed = 60.0f;
  const char *v = u4_config_str("input", "dpad_camera_vertical", "zoom");
  cam_cfg.vertical_tilt = v && strcmp(v, "tilt") == 0;
}

/* find the camera controller for the current Camera.main; cached per
 * camera pointer and re-probed when it changes or every ~60 frames
 * (~1 s) so scene switches are picked up quickly. kind: 1 OrbitCam,
 * 2 CameraControl. */
static void cam_controller_probe(void **out, int *kind) {
  *out = NULL;
  *kind = 0;
  void *cam = u4_main_camera ? u4_main_camera() : NULL;
  void *go = cam ? u4_real_intgo(cam) : NULL;
  void *dom = u4_mono_domget();
  if (!go || !dom) return;
  void *orbit = u4_real_getcomp(go, u4_mono_strnew(dom, "OrbitCam"));
  if (orbit && u4_effect_enabled(orbit)) {
    *out = orbit;
    *kind = 1;
    return;
  }
  /* battle: CameraControl may sit on the camera itself, on its parent
   * pivot, or on the standalone object named "CameraControl" */
  void *cc = u4_real_getcomp(go, u4_mono_strnew(dom, "CameraControl"));
  if (!cc && u4_real_gogettr && u4_get_parent) {
    void *tr = u4_real_gogettr(go);
    void *par = tr ? u4_get_parent(tr) : NULL;
    void *pg = par ? u4_real_intgo(par) : NULL;
    if (pg) cc = u4_real_getcomp(pg, u4_mono_strnew(dom, "CameraControl"));
  }
  if (!cc && u4_real_gofind) {
    void *ccgo = u4_real_gofind(u4_mono_strnew(dom, "CameraControl"));
    if (ccgo) cc = u4_real_getcomp(ccgo, u4_mono_strnew(dom, "CameraControl"));
  }
  if (cc && u4_effect_enabled(cc)) {
    *out = cc;
    *kind = 2;
  }
}

/* A freshly hooked OrbitCam: log its initial bounds once, then widen
 * any locked (Min==Max) Distance/Tilt pair. Town prefabs ship
 * Distance pinned to a single value — OrbitCam.LateUpdate clamps
 * every step straight back to it, so Up/Down would visibly never move
 * until Min/Max themselves are widened around the current value
 * (CheckCollisions still runs natively, so wall clipping stays
 * guarded). Generous scene bounds are left untouched. */
static void orbit_cam_on_hook(void *oc, void *cam) {
  float rot = u4_mono_get_float(oc, "Rotation", 0.0f);
  float rmn = u4_mono_get_float(oc, "MinRotation", -180.0f);
  float rmx = u4_mono_get_float(oc, "MaxRotation", 180.0f);
  float dist = u4_mono_get_float(oc, "Distance", 10.0f);
  float dmn = u4_mono_get_float(oc, "MinDistance", 0.0f);
  float dmx = u4_mono_get_float(oc, "MaxDistance", 0.0f);
  float tilt = u4_mono_get_float(oc, "Tilt", 45.0f);
  float tmn = u4_mono_get_float(oc, "MinTilt", 0.0f);
  float tmx = u4_mono_get_float(oc, "MaxTilt", 0.0f);
  fprintf(stderr,
          "[CAM] OrbitCam hooked (cam=%p rot=%.1f[%.1f..%.1f] "
          "dist=%.1f[%.1f..%.1f] tilt=%.1f[%.1f..%.1f])\n",
          cam, (double)rot, (double)rmn, (double)rmx, (double)dist,
          (double)dmn, (double)dmx, (double)tilt, (double)tmn, (double)tmx);
  float dlo, dhi, tlo, thi;
  int dw = u4_cam_unlock_bounds(dist, dmn, dmx, 1.5f, 0.5f, 2.0f, 3.5f,
                                20.0f, &dlo, &dhi);
  int tw = u4_cam_unlock_bounds(tilt, tmn, tmx, 5.0f, 0.5f, 1.5f, 15.0f,
                                70.0f, &tlo, &thi);
  if (dw) {
    u4_mono_set_float(oc, "MinDistance", dlo);
    u4_mono_set_float(oc, "MaxDistance", dhi);
  }
  if (tw) {
    u4_mono_set_float(oc, "MinTilt", tlo);
    u4_mono_set_float(oc, "MaxTilt", thi);
  }
  if (dw || tw)
    fprintf(stderr,
            "[CAM] OrbitCam bounds unlocked: dist=[%.1f..%.1f] "
            "tilt=[%.1f..%.1f]\n",
            (double)(dw ? dlo : dmn), (double)(dw ? dhi : dmx),
            (double)(tw ? tlo : tmn), (double)(tw ? thi : tmx));
}

static int on_dpad_camera(int hat_x, int hat_y, float dt) {
  cam_cfg_load();
  if (!cam_cfg.on)
    return 0;
  if (!u4_main_camera || !u4_real_intgo || !u4_effect_enabled ||
      !u4_real_getcomp || !u4_mono_domget || !u4_mono_strnew)
    return 0;
  static void *cached_cam, *controller;
  static int cached_kind, age;
  void *cam = u4_main_camera();
  void *go = cam ? u4_real_intgo(cam) : NULL;
  if (!go) {
    /* no Camera.main (scene transition): drop every cached pointer so a
     * reloaded scene can never inherit a stale controller */
    cached_cam = NULL;
    controller = NULL;
    cached_kind = 0;
    return 0;
  }
  if (cam != cached_cam || ++age > 60) {
    void *found = NULL;
    int kind = 0;
    cam_controller_probe(&found, &kind);
    if (found != controller || kind != cached_kind) {
      if (found && kind == 1)
        orbit_cam_on_hook(found, cam);
      else if (found)
        fprintf(stderr, "[CAM] CameraControl hooked (cam=%p)\n", cam);
      controller = found;
      cached_kind = kind;
    }
    cached_cam = cam;
    age = 0;
  }
  /* still return 1 while the cached controller is alive but idle: the
   * D-pad belongs to the camera for the whole scene, not per press */
  if (!controller || !u4_effect_enabled(controller))
    return 0;
  if (cached_kind == 1) {
    /* OrbitCam: steer the public fields; its LateUpdate applies damping
     * + clamping + wall collision natively */
    u4_input_set_cam_keys(0, 0, 0.0f);
    if (hat_x) {
      float rot = u4_mono_get_float(controller, "Rotation", 0.0f);
      float mn = u4_mono_get_float(controller, "MinRotation", 0.0f);
      float mx = u4_mono_get_float(controller, "MaxRotation", 0.0f);
      u4_mono_set_float(controller, "Rotation",
                        u4_cam_orbit_step(rot, (float)hat_x * cam_cfg.speed * dt,
                                          mn, mx, 1));
    }
    if (hat_y) {
      if (cam_cfg.vertical_tilt) {
        float tilt = u4_mono_get_float(controller, "Tilt", 0.0f);
        float mn = u4_mono_get_float(controller, "MinTilt", 0.0f);
        float mx = u4_mono_get_float(controller, "MaxTilt", 0.0f);
        u4_mono_set_float(controller, "Tilt",
                          u4_cam_clamp_step(tilt,
                                            -(float)hat_y * cam_cfg.speed * 0.5f * dt,
                                            mn, mx, 10.0f, 80.0f));
      } else {
        float dist = u4_mono_get_float(controller, "Distance", 10.0f);
        float mn = u4_mono_get_float(controller, "MinDistance", 0.0f);
        float mx = u4_mono_get_float(controller, "MaxDistance", 0.0f);
        u4_mono_set_float(controller, "Distance",
                          u4_cam_clamp_step(dist,
                                            (float)hat_y * cam_cfg.zoom_speed * dt,
                                            mn, mx, 4.0f, 40.0f));
      }
    }
    static int logged, last_dir;
    int dir = (hat_x << 8) | (hat_y & 0xff);
    if (dir != last_dir) { /* fresh press direction gets fresh logs */
      logged = 0;
      last_dir = dir;
    }
    if ((hat_x || hat_y) && logged++ < 8)
      fprintf(stderr, "[CAM] OrbitCam rot=%.1f dist=%.1f tilt=%.1f\n",
              (double)u4_mono_get_float(controller, "Rotation", 0.0f),
              (double)u4_mono_get_float(controller, "Distance", 0.0f),
              (double)u4_mono_get_float(controller, "Tilt", 0.0f));
    return 1;
  }
  /* CameraControl: enable its key/wheel flags once per instance and let
   * its own Update() do the steering (Q=113 left, E=101 right; Up gives
   * positive scroll = zoom in, Down negative = zoom out) */
  static void *cc_hooked;
  static int cc_flags;
  if (cc_hooked != controller) {
    cc_hooked = controller;
    cc_flags = u4_mono_set_bool(controller, "enableKeyRotate", 1) +
               u4_mono_set_bool(controller, "enableMouseWheelZoom", 1);
    if (cc_flags)
      fprintf(stderr, "[CAM] CameraControl flags hooked (%d/2)\n", cc_flags);
  }
  if (!cc_flags) return 0;
  u4_input_set_cam_keys(hat_x < 0 ? 113 : 0, hat_x > 0 ? 101 : 0,
                        hat_y ? -(float)hat_y * 0.5f : 0.0f);
  return 1;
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
    .on_cancel_main = on_cancel_main,
    .on_dpad_camera = on_dpad_camera,
};
