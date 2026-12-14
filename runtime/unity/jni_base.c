/*
 * jni_base.c -- fake JNI environment for a Unity 4.x Android game.
 *
 * Android JNI works through double-indirection:
 *   JavaVM *vm;   vm->GetEnv(vm, &env, version)
 *   JNIEnv *env;  env->FindClass(env, "com/foo/Bar")
 *
 * Both vm and env are pointers to a pointer to a function table. We
 * create large stub vtables (per-slot reporting trampolines) and override
 * the methods Unity 4.x actually uses: the MotionEvent/KeyEvent/InputDevice
 * surface its input path reflects over, the android.os.Build SystemInfo
 * probe, package/locale queries and RegisterNatives capture. Game SDK /
 * channel classes (anything reached through AndroidJavaObject) fall
 * through to the plugin first (u4_plugin.jni_method_id / jni_call), then
 * to the generic benign stub.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>

#include "jni_base.h"
#include "u4_plugin.h"
#include "../config/u4_config.h"
#include "u4_paths.h"
#include "util.h"

#define JNI_VTABLE_SIZE 512

typedef int jint;

static uintptr_t jni_env_vtable[JNI_VTABLE_SIZE];
static void *jni_env_ptr;

static uintptr_t java_vm_vtable[JNI_VTABLE_SIZE];
static void *java_vm_ptr;

/* ---- Tagged method/field IDs ---- */
enum {
  MID_UNKNOWN = 0,
  MID_GET_STORAGE_DIR,
  MID_GET_PACK_NAME,
  MID_GET_FILES_DIR,
  MID_GET_FILE_PATH,
  MID_SET_ACTIVITY,
  MID_ERROR_DIALOG,
  MID_GET_CLASS_LOADER,
  MID_LOAD_CLASS,
  MID_AUDIO_STREAM_PARAMS,
  MID_BATTERY_LEVEL,
  MID_BATTERY_STATUS,
  MID_GET_DEFAULT_LOCALE,
  MID_GET_LANGUAGE,
  MID_GET_COUNTRY,
  MID_GENERIC,
  /* Unity 4.7 Java-Activity input path — the engine consumes touches via
   * nativeInjectEvent(MotionEvent jobject) and reads the object through
   * these JNI methods. We feed coordinates from the tap injector. */
  MID_ME_GET_ACTION,
  MID_ME_GET_X,
  MID_ME_GET_Y,
  MID_ME_GET_POINTER_COUNT,
  MID_ME_GET_POINTER_ID,
  MID_ME_GET_PRESSURE,
  MID_ME_GET_SIZE,
  MID_ME_GET_HISTORY_SIZE,
  MID_ME_GET_EDGE_FLAGS,
  MID_ME_GET_META_STATE,
  MID_ME_GET_SOURCE,
  MID_ME_GET_ACTION_MASKED,
  MID_ME_GET_ACTION_INDEX,
  MID_ME_GET_TOOL_TYPE,
  MID_ME_GET_DEVICE_ID,
  MID_ME_GET_BUTTON_STATE,
  MID_ME_GET_RAW_X,
  MID_ME_GET_RAW_Y,
  MID_ME_GET_EVENT_TIME,
  MID_ME_GET_DOWN_TIME,
  /* InputDevice enumeration — the engine registers the touch device by
   * enumerating android.view.InputDevice over JNI; empty answers keep
   * the touch table empty. */
  MID_IDE_GET_DEVICE_IDS,
  MID_IDE_GET_DEVICE,
  MID_IDE_GET_SOURCES,
  MID_IDE_GET_NAME,
  MID_IDE_GET_ID,
  MID_IDE_GET_DEVICE_ID, /* InputDevice.getDeviceId()Ljava/lang/String; */
  MID_IDE_SUPPORTS_SOURCE,
  /* KeyEvent surface (nativeInjectEvent key path) */
  MID_KE_GET_KEYCODE,
  MID_KE_GET_ACTION,
  MID_KE_GET_REPEAT_COUNT,
  MID_KE_GET_META_STATE,
  MID_KE_GET_SCAN_CODE,
  FID_OBB_VERSIONCODE,
  FID_GENERIC,
};

static int g_method_tags[128]; /* 64..127: Build-field tags */

/* live MotionEvent state, fed by the tap injector in unity_main.c and
 * read back through the Call*Method dispatchers below. */
float u4_me_x = 0.0f, u4_me_y = 0.0f, u4_me_pressure = 1.0f;
int u4_me_action = 0, u4_me_pointer_id = 0;
static void *u4_obj_with_vtable(void *); /* fwd: defined below */
static char u4_motion_event_obj[64];
void *u4_make_motion_event(void) {
  return u4_obj_with_vtable(u4_motion_event_obj);
}
static char u4_key_event_obj[64];
int u4_ke_keycode = 0, u4_ke_action = 0;
void *u4_make_key_event(void) {
  return u4_obj_with_vtable(u4_key_event_obj);
}
/* getFilesDir()/getExternalFilesDir()/getCacheDir() return a
 * java.io.File OBJECT, not a String: Unity calls
 * File.getAbsolutePath()/getPath()/getCanonicalPath() on the result
 * (MID_GET_FILE_PATH below answers those on this exact object). */
static char g_save_file_obj[64];
static const char *u4_class_name(void *); /* fwd */
int64_t u4_monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
int64_t u4_me_down_time = 0; /* set on ACTION_DOWN in unity_main.c */

/* A tag pointer may get CALLED as a function by confused native code —
 * make every slot an executable trampoline so any such call lands safely
 * and reports its caller instead of crashing. */
static void u4_tag_trap(void) {
  fprintf(stderr, "[TAG-TRAP] a method-id tag was CALLED as code from %p\n",
          __builtin_return_address(0));
}
static int mprotect_tag_page(void) {
  extern int mprotect(void *, size_t, int);
  uintptr_t pg = ((uintptr_t)g_method_tags) & ~(uintptr_t)0xfff;
  return mprotect((void *)pg, 0x2000, 1 | 2 | 4); /* PROT_RWX */
}
static void u4_tag_trap2(void) {
  fprintf(stderr, "[TAG-CALL] &tags[42] EXECUTED, caller=%p\n",
          __builtin_return_address(0));
}
__attribute__((constructor(1020))) static void u4_tags_arm(void) {
  for (int i = 0; i < 64; i++) g_method_tags[i] = (int)(uintptr_t)u4_tag_trap;
  mprotect_tag_page();
  g_method_tags[42] = (int)0xe51ff004u; /* LDR PC, [PC,#-4] */
  g_method_tags[43] = (int)(uintptr_t)u4_tag_trap2;
}

/* ---- Configurable package/OBB (game.ini [game]) ---- */
static const char *g_package_name = NULL;

static const char *package_name(void) {
  if (!g_package_name) {
    if (u4_plugin_impl.package_name &&
        u4_plugin_impl.package_name()) {
      g_package_name = u4_plugin_impl.package_name();
    } else {
      g_package_name = u4_config_str("game", "package", "com.example.game");
    }
    fprintf(stderr, "[jni] package = %s\n", g_package_name);
  }
  return g_package_name;
}
static int g_obb_version = -1;
static int obb_version(void) {
  if (g_obb_version < 0)
    g_obb_version = (int)u4_config_int("game", "obb_version", 1);
  return g_obb_version;
}

/* Unity vtable-dispatches some JNI-returned objects (blx [obj]->vt[0x5c]
 * crashed on raw static bytes). Give every fake jobject a first word
 * pointing at a vtable full of benign stubs so any virtual call lands
 * safely. 1024 slots (0x400 words = 0x1000 bytes) covers every dispatch
 * seen in practice. */
static void u4_vt_stub(void) {}
static uintptr_t u4_fake_vtable[1024];
static int u4_vt_ready = 0;
static void u4_vt_init(void) {
  if (u4_vt_ready) return;
  for (int i = 0; i < 1024; i++) u4_fake_vtable[i] = (uintptr_t)u4_vt_stub;
  u4_vt_ready = 1;
}
static void *u4_obj_with_vtable(void *storage8) {
  u4_vt_init();
  uintptr_t *w = (uintptr_t *)storage8;
  w[0] = (uintptr_t)u4_fake_vtable;
  return storage8;
}
void *u4_make_fake_obj(void *storage, int len) {
  (void)len; /* caller guarantees >= 8 bytes */
  return u4_obj_with_vtable(storage);
}

/* ---- Fake jstring tracking ---- */
/* We return tagged pointers as jstrings and map them to C strings */
#define MAX_JSTRINGS 32
static struct {
  void *handle;
  const char *value;
} g_jstrings[MAX_JSTRINGS];
static int g_jstring_count = 0;
static pthread_mutex_t g_jni_lock = PTHREAD_MUTEX_INITIALIZER;

static void *make_jstring(const char *value) {
  /* 8-byte aligned slots — a char[32] array got trampled by the 4-byte
   * vtable writes in earlier rounds. */
  static uintptr_t jstring_storage[MAX_JSTRINGS][2];
  pthread_mutex_lock(&g_jni_lock);
  if (g_jstring_count >= MAX_JSTRINGS)
    g_jstring_count = 0;
  int idx = g_jstring_count++;
  g_jstrings[idx].handle = u4_obj_with_vtable(&jstring_storage[idx][0]);
  g_jstrings[idx].value = value;
  pthread_mutex_unlock(&g_jni_lock);
  return g_jstrings[idx].handle;
}

static const char *resolve_jstring(void *jstr) {
  for (int i = 0; i < g_jstring_count; i++) {
    if (g_jstrings[i].handle == jstr)
      return g_jstrings[i].value;
  }
  return "";
}

/* ---- Generic stub ---- */
/* unconditional stderr — stubbed JNI calls are prime suspects */
static intptr_t jni_stub(void) {
  fprintf(stderr, "[JNI-STUB] caller=%p\n", __builtin_return_address(0));
  return 0;
}
/* per-slot trampolines — every default vtable slot reports its own index
 * so we know WHICH JNI function each stub hit actually is. */
static intptr_t jni_stub2(int slot) {
  static int n = 0;
  if (n < 40) {
    n++;
    fprintf(stderr, "[JNI-STUB slot=%d] caller=%p\n", slot,
            __builtin_return_address(0));
  }
  return 0;
}
static uint32_t u4_slot_tramp[512][4];
static void *u4_slot_tramp_addr(int i) { return u4_slot_tramp[i]; }
static void u4_build_slot_tramps(void) {
  static int done = 0;
  if (done) return;
  done = 1;
  for (int i = 0; i < 512; i++) {
    u4_slot_tramp[i][0] = 0xe59f0000u; /* ldr r0,[pc,#0] -> [i][2] */
    u4_slot_tramp[i][1] = 0xe59ff000u; /* ldr pc,[pc,#0] -> [i][3] */
    u4_slot_tramp[i][2] = (uint32_t)i;
    u4_slot_tramp[i][3] = (uint32_t)(uintptr_t)jni_stub2;
  }
  uintptr_t pg = ((uintptr_t)u4_slot_tramp) & ~(uintptr_t)0xfff;
  size_t sz = (((uintptr_t)u4_slot_tramp + sizeof u4_slot_tramp) - pg + 0xfff) & ~(size_t)0xfff;
  mprotect((void *)pg, sz, PROT_READ | PROT_WRITE | PROT_EXEC);
  __builtin___clear_cache((char *)u4_slot_tramp,
                          (char *)u4_slot_tramp + sizeof u4_slot_tramp);
}

/* ---- JNIEnv functions ---- */

static jint jni_GetVersion(void *env) {
  (void)env;
  return 0x00010006;
}

/* file-level class registry so IsInstanceOf can match precisely */
static struct { const char *name; char obj[8]; } g_jni_classes[96];
static int g_jni_n_classes = 0;
static const char *u4_class_name(void *clazz) {
  for (int i = 0; i < g_jni_n_classes; i++)
    if ((void *)g_jni_classes[i].obj == clazz)
      return g_jni_classes[i].name;
  return NULL;
}

static void *jni_FindClass(void *env, const char *name) {
  (void)env;
  debugPrintf("jni_base: FindClass(%s)\n", name);
  pthread_mutex_lock(&g_jni_lock); /* released before each return below */
  /* per-name identity classes — Unity registers natives and queries
   * statics per class; a single shared fake class confused its bookkeeping. */
  for (int i = 0; i < g_jni_n_classes; i++)
    if (strcmp(g_jni_classes[i].name, name) == 0) {
      pthread_mutex_unlock(&g_jni_lock);
      return g_jni_classes[i].obj;
    }
  if (g_jni_n_classes < 96) {
    g_jni_classes[g_jni_n_classes].name = strdup(name);
    void *o = u4_obj_with_vtable(g_jni_classes[g_jni_n_classes].obj);
    g_jni_n_classes++;
    pthread_mutex_unlock(&g_jni_lock);
    return o;
  }
  static char generic_class[16];
  pthread_mutex_unlock(&g_jni_lock);
  return u4_obj_with_vtable(generic_class);
}

/* RegisterNatives capture — Unity 4.x registers nativeRender/nativeResume/
 * ... on com/unity3d/player/UnityPlayer; we log and KEEP the function
 * pointers (the render-loop driver needs them). */
typedef struct { const char *name; const char *sig; void *fn; } U4NativeMethod;
static U4NativeMethod u4_reg_natives[128];
static int u4_reg_natives_n = 0;

void *jni_shim_make_str(const char *s) { return make_jstring(s); }

void *jni_shim_find_native(const char *name) {
  for (int i = 0; i < u4_reg_natives_n; i++)
    if (strcmp(u4_reg_natives[i].name, name) == 0)
      return u4_reg_natives[i].fn;
  return NULL;
}

static jint jni_RegisterNatives(void *env, void *clazz, const void *methods,
                                jint nMethods) {
  (void)env;
  debugPrintf("jni_base: RegisterNatives(clazz=%p, n=%d)\n", clazz, (int)nMethods);
  const struct { const char *name; const char *sig; void *fn; } *m = methods;
  for (int i = 0; i < nMethods && u4_reg_natives_n < 128; i++) {
    u4_reg_natives[u4_reg_natives_n].name = m[i].name;
    u4_reg_natives[u4_reg_natives_n].sig = m[i].sig;
    u4_reg_natives[u4_reg_natives_n].fn = m[i].fn;
    debugPrintf("jni_base:   native %s %s -> %p\n", m[i].name, m[i].sig,
                m[i].fn);
    u4_reg_natives_n++;
  }
  return 0; /* JNI_OK */
}

static void *jni_GetMethodID(void *env, void *clazz, const char *name,
                             const char *sig) {
  (void)env;
  (void)clazz;
  debugPrintf("jni_base: GetMethodID(%s, %s)\n", name, sig);
  /* MotionEvent getters (engine reads the injected touch) */
  if (strcmp(name, "getAction") == 0)
    return &g_method_tags[MID_ME_GET_ACTION];
  if (strcmp(name, "getX") == 0)
    return &g_method_tags[MID_ME_GET_X];
  if (strcmp(name, "getY") == 0)
    return &g_method_tags[MID_ME_GET_Y];
  if (strcmp(name, "getPointerCount") == 0)
    return &g_method_tags[MID_ME_GET_POINTER_COUNT];
  if (strcmp(name, "getPointerId") == 0)
    return &g_method_tags[MID_ME_GET_POINTER_ID];
  if (strcmp(name, "getPressure") == 0)
    return &g_method_tags[MID_ME_GET_PRESSURE];
  if (strcmp(name, "getSize") == 0)
    return &g_method_tags[MID_ME_GET_SIZE];
  if (strcmp(name, "getHistorySize") == 0)
    return &g_method_tags[MID_ME_GET_HISTORY_SIZE];
  if (strcmp(name, "getEdgeFlags") == 0)
    return &g_method_tags[MID_ME_GET_EDGE_FLAGS];
  if (strcmp(name, "getMetaState") == 0)
    return &g_method_tags[MID_ME_GET_META_STATE];
  /* the rest of the MotionEvent surface Unity 4.7 consumes */
  if (strcmp(name, "getSource") == 0)
    return &g_method_tags[MID_ME_GET_SOURCE];
  if (strcmp(name, "getActionMasked") == 0)
    return &g_method_tags[MID_ME_GET_ACTION_MASKED];
  if (strcmp(name, "getActionIndex") == 0)
    return &g_method_tags[MID_ME_GET_ACTION_INDEX];
  if (strcmp(name, "getToolType") == 0)
    return &g_method_tags[MID_ME_GET_TOOL_TYPE];
  if (strcmp(name, "getDeviceId") == 0)
    return &g_method_tags[MID_ME_GET_DEVICE_ID];
  if (strcmp(name, "getButtonState") == 0)
    return &g_method_tags[MID_ME_GET_BUTTON_STATE];
  if (strcmp(name, "getRawX") == 0)
    return &g_method_tags[MID_ME_GET_RAW_X];
  if (strcmp(name, "getRawY") == 0)
    return &g_method_tags[MID_ME_GET_RAW_Y];
  if (strcmp(name, "getEventTime") == 0)
    return &g_method_tags[MID_ME_GET_EVENT_TIME];
  if (strcmp(name, "getDownTime") == 0)
    return &g_method_tags[MID_ME_GET_DOWN_TIME];
  /* InputDevice surface */
  if (strcmp(name, "getDeviceIds") == 0)
    return &g_method_tags[MID_IDE_GET_DEVICE_IDS];
  if (strcmp(name, "getDevice") == 0)
    return &g_method_tags[MID_IDE_GET_DEVICE];
  if (strcmp(name, "getSources") == 0)
    return &g_method_tags[MID_IDE_GET_SOURCES];
  if (strcmp(name, "getName") == 0)
    return &g_method_tags[MID_IDE_GET_NAME];
  if (strcmp(name, "getId") == 0)
    return &g_method_tags[MID_IDE_GET_ID];
  if (strcmp(name, "supportsSource") == 0)
    return &g_method_tags[MID_IDE_SUPPORTS_SOURCE];
  /* KeyEvent surface */
  if (strcmp(name, "getKeyCode") == 0)
    return &g_method_tags[MID_KE_GET_KEYCODE];
  if (strcmp(name, "getRepeatCount") == 0)
    return &g_method_tags[MID_KE_GET_REPEAT_COUNT];
  if (strcmp(name, "getScanCode") == 0)
    return &g_method_tags[MID_KE_GET_SCAN_CODE];
  if (strcmp(name, "getClassLoader") == 0)
    return &g_method_tags[MID_GET_CLASS_LOADER];
  /* Unity Player init needs the package name */
  if (strcmp(name, "getPackageName") == 0)
    return &g_method_tags[MID_GET_PACK_NAME];
  /* writable app dirs: only claimed when a save dir is configured, so
   * the default build answers exactly like before */
  if (u4_paths_save_dir()[0] &&
      (strcmp(name, "getFilesDir") == 0 ||
       strcmp(name, "getExternalFilesDir") == 0 ||
       strcmp(name, "getCacheDir") == 0)) {
    fprintf(stderr, "[jni] %s -> save dir isolation\n", name);
    return &g_method_tags[MID_GET_FILES_DIR];
  }
  /* java.io.File path getters, called on the object returned above
   * (other File objects fall through to the generic answer at call
   * time — only g_save_file_obj gets the save dir string) */
  if (u4_paths_save_dir()[0] &&
      (strcmp(name, "getAbsolutePath") == 0 ||
       strcmp(name, "getPath") == 0 ||
       strcmp(name, "getCanonicalPath") == 0))
    return &g_method_tags[MID_GET_FILE_PATH];
  if (strcmp(name, "loadClass") == 0)
    return &g_method_tags[MID_LOAD_CLASS];
  if (strcmp(name, "GetDefaultAudioStreamParameters") == 0)
    return &g_method_tags[MID_AUDIO_STREAM_PARAMS];
  /* battery: engines throttle to 30fps in power-save mode. Answer 100% +
   * charging (level garbage / status discharging would cap the fps). */
  if (strcmp(name, "getBatteryLevel") == 0)
    return &g_method_tags[MID_BATTERY_LEVEL];
  if (strcmp(name, "getBatteryStatus") == 0)
    return &g_method_tags[MID_BATTERY_STATUS];
  /* locale: always en-US so asset-locale probes are deterministic */
  if (strcmp(name, "getLanguage") == 0)
    return &g_method_tags[MID_GET_LANGUAGE];
  if (strcmp(name, "getCountry") == 0)
    return &g_method_tags[MID_GET_COUNTRY];
  /* plugin first: game SDK / channel classes get their own method IDs */
  if (u4_plugin_impl.jni_method_id) {
    void *mid = u4_plugin_impl.jni_method_id(u4_class_name(clazz), name, sig);
    if (mid) {
      fprintf(stderr, "[jni] plugin method id: %s.%s%s\n",
              u4_class_name(clazz) ? u4_class_name(clazz) : "?", name,
              sig ? sig : "");
      return mid;
    }
  }
  if (getenv("U4_JNILOG"))
    fprintf(stderr, "[jni] generic GetMethodID(%s,%s)\n", name ? name : "?",
            sig ? sig : "?");
  return &g_method_tags[MID_GENERIC];
}

static void *jni_GetStaticMethodID(void *env, void *clazz, const char *name,
                                   const char *sig) {
  (void)env;
  (void)clazz;
  debugPrintf("jni_base: GetStaticMethodID(%s, %s)\n", name, sig);
  /* InputDevice statics */
  if (strcmp(name, "getDeviceIds") == 0)
    return &g_method_tags[MID_IDE_GET_DEVICE_IDS];
  if (strcmp(name, "getDevice") == 0)
    return &g_method_tags[MID_IDE_GET_DEVICE];
  if (strcmp(name, "getStorageDir") == 0)
    return &g_method_tags[MID_GET_STORAGE_DIR];
  if (strcmp(name, "getPackName") == 0)
    return &g_method_tags[MID_GET_PACK_NAME];
  if (strcmp(name, "setActivity") == 0)
    return &g_method_tags[MID_SET_ACTIVITY];
  if (strcmp(name, "errorDialog") == 0)
    return &g_method_tags[MID_ERROR_DIALOG];
  /* Locale.getDefault() -> a Locale object (non-null) for getLanguage() */
  if (strcmp(name, "getDefault") == 0)
    return &g_method_tags[MID_GET_DEFAULT_LOCALE];
  /* plugin first for statics too */
  if (u4_plugin_impl.jni_method_id) {
    void *mid = u4_plugin_impl.jni_method_id(u4_class_name(clazz), name, sig);
    if (mid) return mid;
  }
  return &g_method_tags[MID_GENERIC];
}

static void *jni_GetFieldID(void *env, void *clazz, const char *name,
                            const char *sig) {
  (void)env;
  (void)clazz;
  debugPrintf("jni_base: GetFieldID(%s, %s)\n", name, sig);
  return &g_method_tags[FID_GENERIC];
}

/* independent per-field tags — Unity caches several jfieldIDs before
 * reading values, so one shared tag mixes them up. Indices past the main
 * enum live in the extended tail of g_method_tags (64..127). */
enum {
  XBF_RELEASE = 64, XBF_ID, XBF_INCREMENTAL, XBF_SDK_INT, XBF_MODEL,
  XBF_MANUFACTURER, XBF_PRODUCT, XBF_BRAND, XBF_DEVICE, XBF_HARDWARE,
  XBF_CPU_ABI, XBF_CPU_ABI2, XBF_FINGERPRINT, XBF_TYPE, XBF_TAGS,
  XBF_BOARD, XBF_BOOTLOADER, XBF_DISPLAY, XBF_RADIO, XBF_SERIAL,
  XBF_SUPPORTED_ABIS,
};
static void *jni_GetStaticFieldID(void *env, void *clazz, const char *name,
                                  const char *sig) {
  (void)env;
  (void)clazz;
  if (!name || !sig) return &g_method_tags[FID_GENERIC];
  debugPrintf("jni_base: GetStaticFieldID(%s, %s)\n", name, sig);
  if (strcmp(name, "OBB_VERSIONCODE") == 0)
    return &g_method_tags[FID_OBB_VERSIONCODE];
  /* android.os.Build.* string fields — Unity's SystemInfo probe. Returning
   * the generic fake here hands Unity a vtable-only object whose
   * GetStringUTFChars -> "" crashed the JIT. Give each a dedicated tag so
   * the field getter can return REAL jstrings. */
  static const struct { const char *n; int t; } bf[] = {
      {"RELEASE", XBF_RELEASE}, {"ID", XBF_ID}, {"INCREMENTAL", XBF_INCREMENTAL},
      {"SDK_INT", XBF_SDK_INT}, {"MODEL", XBF_MODEL},
      {"MANUFACTURER", XBF_MANUFACTURER}, {"PRODUCT", XBF_PRODUCT},
      {"BRAND", XBF_BRAND}, {"DEVICE", XBF_DEVICE}, {"HARDWARE", XBF_HARDWARE},
      {"CPU_ABI", XBF_CPU_ABI}, {"CPU_ABI2", XBF_CPU_ABI2},
      {"FINGERPRINT", XBF_FINGERPRINT}, {"TYPE", XBF_TYPE}, {"TAGS", XBF_TAGS},
      {"BOARD", XBF_BOARD}, {"BOOTLOADER", XBF_BOOTLOADER},
      {"DISPLAY", XBF_DISPLAY}, {"RADIO", XBF_RADIO}, {"SERIAL", XBF_SERIAL},
      {"SUPPORTED_ABIS", XBF_SUPPORTED_ABIS}, {NULL, 0}};
  for (int i = 0; bf[i].n; i++)
    if (strcmp(name, bf[i].n) == 0)
      return &g_method_tags[bf[i].t];
  return &g_method_tags[FID_GENERIC];
}

/* Fake parameter array for audio: [sampleRate, framesPerBurst]
 * (engines ask via GetDefaultAudioStreamParameters()[I]) */
static jint g_audio_params[2] = {44100, 1024};

/* high-risk missing slots */
static void *jni_PopLocalFrame(void *env, void *result) {
  (void)env; return result; /* keep the caller's result! */
}
static int jni_PushLocalFrame(void *env, int capacity) {
  (void)env; (void)capacity; return 0; /* JNI_OK */
}
static int jni_IsInstanceOf(void *env, void *obj, void *clazz) {
  (void)env;
  /* nativeInjectEvent dispatches on IsInstanceOf(event, KeyEvent) FIRST —
   * a blanket 1 sent every touch down the key path. Match precisely for
   * our injected events. */
  if (obj == (void *)u4_motion_event_obj || obj == (void *)u4_key_event_obj) {
    const char *cn = u4_class_name(clazz);
    int is_key = obj == (void *)u4_key_event_obj;
    int hit = cn && (strcmp(cn, "android/view/MotionEvent") == 0 ||
                     strcmp(cn, "android/view/InputEvent") == 0 ||
                     strcmp(cn, "java/lang/Object") == 0);
    if (is_key)
      hit = cn && (strcmp(cn, "android/view/KeyEvent") == 0 ||
                   strcmp(cn, "android/view/InputEvent") == 0 ||
                   strcmp(cn, "java/lang/Object") == 0) &&
            strcmp(cn, "android/view/MotionEvent") != 0;
    else
      hit = hit && strcmp(cn, "android/view/KeyEvent") != 0;
    /* the touch dispatcher passes a freshly built CLASS WRAPPER (not in
     * our class table) as clazz — on a real device it IS the MotionEvent
     * class ref and IsInstanceOf returns 1. Unknown classes on our
     * injected events therefore accept (1); known classes stay exact. */
    if (!cn && !is_key) hit = 1;
    fprintf(stderr, "[ME-ISINST] cls=%s -> %d\n", cn ? cn : "?", hit);
    return hit;
  }
  return 1; /* our fake objects "are" whatever Unity asks */
}
static int jni_Throw(void *env, void *obj) {
  (void)env;
  fprintf(stderr, "[JNI-THROW] obj=%p str=\"%s\" caller=%p\n", obj,
          resolve_jstring(obj), __builtin_return_address(0));
  extern void u4_scan_stack_text(uintptr_t sp);
  u4_scan_stack_text((uintptr_t)__builtin_frame_address(0));
  return 0;
}
static int jni_ThrowNew(void *env, void *clazz, const char *msg) {
  (void)env;
  fprintf(stderr, "[JNI-THROWNEW] clazz=%p msg=\"%s\" caller=%p\n", clazz,
          msg ? msg : "(null)", __builtin_return_address(0));
  extern void u4_scan_stack_text(uintptr_t sp);
  u4_scan_stack_text((uintptr_t)__builtin_frame_address(0));
  return 0;
}
static void jni_SetObjectArrayElement(void *env, void *arr, int idx, void *val) {
  (void)env; (void)arr; (void)idx; (void)val; /* no backing store */
}
static char u4_objarr_fake[8];
static void *jni_GetObjectArrayElement(void *env, void *arr, int idx) {
  (void)env; (void)arr; (void)idx;
  return u4_obj_with_vtable(u4_objarr_fake); /* benign fake */
}
static int jni_GetJavaVM(void *env, void **vm) {
  (void)env; if (vm) *vm = &java_vm_ptr; return 0;
}
static void *jni_call_object_impl(void *obj, void *methodID); /* fwd */
static void *jni_CallObjectMethodA(void *env, void *obj, void *mid, void *args) {
  (void)env; (void)args;
  return jni_call_object_impl(obj, mid);
}
static void *jni_CallStaticObjectMethodA(void *env, void *clazz, void *mid, void *args) {
  (void)env;(void)clazz;(void)mid;(void)args;
  static char fake[16];
  return u4_obj_with_vtable(fake);
}
static void *jni_GetObjectField(void *env, void *obj, void *fid) {
  (void)env;(void)obj;(void)fid;
  static char fake[16];
  return u4_obj_with_vtable(fake);
}
static void *jni_AllocObject(void *env, void *clazz) {
  (void)env;(void)clazz;
  static char fake[16];
  return u4_obj_with_vtable(fake);
}
static void *jni_NewWeakGlobalRef(void *env, void *obj) {
  (void)env; return obj;
}

/* CallObjectMethod (index 36) - shared dispatch for the variadic and A
 * variants */
static void *jni_call_object_impl(void *obj, void *methodID) {
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('O', methodID, &ret))
      return (void *)ret;
  }
  if (methodID == &g_method_tags[MID_AUDIO_STREAM_PARAMS]) {
    debugPrintf("jni_base:   -> AudioStreamParameters jintArray {%d,%d}\n",
                g_audio_params[0], g_audio_params[1]);
    return g_audio_params;
  }
  if (methodID == &g_method_tags[MID_GET_PACK_NAME]) {
    debugPrintf("jni_base:   -> getPackageName = \"%s\"\n", package_name());
    return make_jstring(package_name());
  }
  if (methodID == &g_method_tags[MID_GET_FILES_DIR]) {
    /* java.io.File contract: hand back the fake File OBJECT; Unity then
     * calls getAbsolutePath()/getPath()/getCanonicalPath() on it. */
    debugPrintf("jni_base:   -> app files dir File object (\"%s\")\n",
                u4_paths_save_dir());
    return u4_obj_with_vtable(g_save_file_obj);
  }
  if (methodID == &g_method_tags[MID_GET_FILE_PATH] &&
      obj == (void *)g_save_file_obj) {
    debugPrintf("jni_base:   -> File path = \"%s\"\n", u4_paths_save_dir());
    return make_jstring(u4_paths_save_dir());
  }
  if (methodID == &g_method_tags[MID_GET_LANGUAGE]) {
    return make_jstring("en");
  }
  if (methodID == &g_method_tags[MID_GET_COUNTRY]) {
    return make_jstring("US");
  }
  if (methodID == &g_method_tags[MID_IDE_GET_NAME])
    return make_jstring("touchscreen");
  /* InputDevice.getDeviceId()Ljava/lang/String; — a DIFFERENT beast from
   * MotionEvent.getDeviceId()I; the engine stringifies it. */
  if (methodID == &g_method_tags[MID_IDE_GET_DEVICE_ID])
    return make_jstring("1");
  /* bare &static int breaks vtable dispatch downstream */
  static char fake_obj[64];
  return u4_obj_with_vtable(fake_obj);
}

static void *jni_CallObjectMethod(void *env, void *obj, void *methodID, ...) {
  (void)env;
  debugPrintf("jni_base: CallObjectMethod(mid=%p)\n", methodID);
  return jni_call_object_impl(obj, methodID);
}

/* NewObject (index 28/29/30) — engines building Java-side manager objects
 * (e.g. GameControllerManager) require a non-null jobject handle; NULL
 * here = init failure. */
static void *jni_NewObject(void *env, void *clazz, void *methodID, ...) {
  (void)env; (void)clazz;
  debugPrintf("jni_base: NewObject(mid=%p) -> fake\n", methodID);
  /* AndroidJavaObject ctor requires a non-null jobject handle — a bare
   * &static int reads as IntPtr.Zero in C# ("null ptr!" exception). */
  static char fake_new_obj[64];
  return u4_obj_with_vtable(fake_new_obj);
}

/* slots 7/8 — Unity's ReflectionHelper turns reflected Constructor/Method/
 * Field objects into IDs via these; stubbing them to 0 starved
 * AndroidJavaObject ("Init'd AndroidJavaObject with null ptr!"). */
static void *jni_FromReflectedMethod(void *env, void *method) {
  (void)env; (void)method;
  return &g_method_tags[MID_GENERIC];
}
static void *jni_FromReflectedField(void *env, void *field) {
  (void)env; (void)field;
  return &g_method_tags[FID_GENERIC];
}

/* ---- Fake generic arrays (int/float) for JNI Region/Elements ---- */
#define MAX_FAKE_ARRAYS 16
static struct {
  void *handle;
  const void *data; /* int32 or float */
  int len;
} g_fake_arrays[MAX_FAKE_ARRAYS];
static int g_fake_array_count = 0;
void *jni_shim_new_string(const char *value) {
  return make_jstring(value);
}

void *jni_shim_make_array(const void *data, int len) {
  static char handles[MAX_FAKE_ARRAYS];
  if (g_fake_array_count >= MAX_FAKE_ARRAYS) g_fake_array_count = 0;
  int i = g_fake_array_count++;
  g_fake_arrays[i].handle = &handles[i];
  g_fake_arrays[i].data = data;
  g_fake_arrays[i].len = len;
  return g_fake_arrays[i].handle;
}
static int find_fake_array(void *h) {
  for (int i = 0; i < g_fake_array_count; i++)
    if (g_fake_arrays[i].handle == h) return i;
  return -1;
}

/* CallBooleanMethod (index 49) */
static unsigned char jni_CallBooleanMethod(void *env, void *obj,
                                           void *methodID, ...) {
  (void)env;
  (void)obj;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('B', methodID, &ret))
      return (unsigned char)ret;
  }
  /* engines gate on consent/age/touch-capability booleans — default true
   * keeps the primary path; U4_BOOL_FALSE restores 0 for debugging. */
  return getenv("U4_BOOL_FALSE") ? 0 : 1;
}

static jint jni_CallIntMethod_args(void *env, void *obj, void *methodID,
                                   va_list ap) {
  (void)env;
  (void)obj;
  (void)ap;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('I', methodID, &ret))
      return (jint)ret;
  }
  if (methodID == &g_method_tags[MID_ME_GET_ACTION]) {
    int is_key = (const char *)obj == u4_key_event_obj;
    return is_key ? u4_ke_action : u4_me_action;
  }
  if (methodID == &g_method_tags[MID_ME_GET_POINTER_COUNT])
    return 1;
  if (methodID == &g_method_tags[MID_ME_GET_POINTER_ID])
    return u4_me_pointer_id;
  if (methodID == &g_method_tags[MID_ME_GET_HISTORY_SIZE])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_EDGE_FLAGS])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_META_STATE])
    return 0;
  if (methodID == &g_method_tags[MID_KE_GET_KEYCODE])
    return u4_ke_keycode;
  if (methodID == &g_method_tags[MID_KE_GET_REPEAT_COUNT])
    return 0;
  if (methodID == &g_method_tags[MID_KE_GET_SCAN_CODE])
    return 0;
  if (methodID == &g_method_tags[MID_KE_GET_ACTION])
    return u4_ke_action;
  if (methodID == &g_method_tags[MID_ME_GET_SOURCE]) {
    /* keys must report SOURCE_KEYBOARD, touches SOURCE_TOUCHSCREEN.
     * U4_MOUSE_SOURCE=1 reports SOURCE_MOUSE (0x2002) so a multi-source
     * dispatcher routes the event to the mouse path — some UI toolkits
     * only read Input.mousePosition. */
    static int mouse_src = -1;
    if (mouse_src < 0) mouse_src = getenv("U4_MOUSE_SOURCE") ? 1 : 0;
    int is_key = (const char *)obj == u4_key_event_obj;
    if (is_key) return 0x0101;
    return mouse_src ? 0x2002 : 0x1002;
  }
  if (methodID == &g_method_tags[MID_ME_GET_ACTION_MASKED])
    return u4_me_action & 0xff;
  if (methodID == &g_method_tags[MID_ME_GET_ACTION_INDEX])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_TOOL_TYPE]) {
    /* full mouse disguise — TOOL_TYPE_MOUSE so the mouse dispatcher
     * (SOURCE_MOUSE 0x2002) adopts the event */
    static int msrc_t = -1;
    if (msrc_t < 0) msrc_t = getenv("U4_MOUSE_SOURCE") ? 1 : 0;
    return msrc_t ? 3 : 1; /* MOUSE : FINGER */
  }
  if (methodID == &g_method_tags[MID_ME_GET_DEVICE_ID])
    return 1;
  if (methodID == &g_method_tags[MID_ME_GET_BUTTON_STATE])
    return u4_me_action == 0 ? 1 : 0; /* BUTTON_PRIMARY while pressed */
  if (methodID == &g_method_tags[MID_IDE_GET_SOURCES]) {
    static int ns = 0;
    if (ns++ < 8) fprintf(stderr, "[IDE] getSources -> 0x1002 (call #%d)\n", ns);
    return 0x1002; /* touchscreen device — the whole point */
  }
  if (methodID == &g_method_tags[MID_IDE_GET_ID])
    return 1;
  if (methodID == &g_method_tags[MID_BATTERY_STATUS])
    return 2; /* BATTERY_STATUS_CHARGING — no power-save fps cap */
  return 0;
}

/* CallIntMethod / CallIntMethodV */
static jint jni_CallIntMethod(void *env, void *obj, void *methodID, ...) {
  va_list ap;
  va_start(ap, methodID);
  jint ret = jni_CallIntMethod_args(env, obj, methodID, ap);
  va_end(ap);
  return ret;
}

static jint jni_CallIntMethodV(void *env, void *obj, void *methodID,
                               va_list ap) {
  return jni_CallIntMethod_args(env, obj, methodID, ap);
}

/* slot 51 (A variant) — Unity 4.7 dispatches some getters through it. */
static jint jni_CallIntMethodA(void *env, void *obj, void *methodID, void *args) {
  (void)args;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('I', methodID, &ret))
      return (jint)ret;
  }
  /* ME getters take no arguments — replay the ME dispatch only */
  if (methodID == &g_method_tags[MID_ME_GET_ACTION]) {
    int is_key = (const char *)obj == u4_key_event_obj;
    return is_key ? u4_ke_action : u4_me_action;
  }
  if (methodID == &g_method_tags[MID_ME_GET_ACTION_MASKED])
    return u4_me_action & 0xff;
  if (methodID == &g_method_tags[MID_ME_GET_SOURCE]) {
    static int mouse_src_a = -1;
    if (mouse_src_a < 0) mouse_src_a = getenv("U4_MOUSE_SOURCE") ? 1 : 0;
    int is_key = (const char *)obj == u4_key_event_obj;
    if (is_key) return 0x0101;
    return mouse_src_a ? 0x2002 : 0x1002;
  }
  if (methodID == &g_method_tags[MID_KE_GET_KEYCODE])
    return u4_ke_keycode;
  if (methodID == &g_method_tags[MID_KE_GET_ACTION])
    return u4_ke_action;
  if (methodID == &g_method_tags[MID_KE_GET_REPEAT_COUNT] ||
      methodID == &g_method_tags[MID_KE_GET_SCAN_CODE])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_POINTER_COUNT])
    return 1;
  if (methodID == &g_method_tags[MID_ME_GET_POINTER_ID])
    return u4_me_pointer_id;
  if (methodID == &g_method_tags[MID_ME_GET_TOOL_TYPE])
    return 1;
  if (methodID == &g_method_tags[MID_ME_GET_DEVICE_ID])
    return 1;
  if (methodID == &g_method_tags[MID_ME_GET_ACTION_INDEX])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_HISTORY_SIZE])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_EDGE_FLAGS])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_META_STATE])
    return 0;
  if (methodID == &g_method_tags[MID_ME_GET_BUTTON_STATE])
    return u4_me_action == 0 ? 1 : 0; /* BUTTON_PRIMARY while pressed */
  return 0;
}
static int64_t jni_CallLongMethod_common(void *env, void *obj, void *methodID) {
  (void)env; (void)obj;
  /* slots 52/53/54 (CallLongMethod/V/A) — Unity 4.7 reads
   * MotionEvent.getEventTime()/getDownTime() as jlong timestamps. */
  if (methodID == &g_method_tags[MID_ME_GET_EVENT_TIME])
    return u4_monotonic_ms();
  if (methodID == &g_method_tags[MID_ME_GET_DOWN_TIME])
    return u4_me_down_time; /* the press instant, not "now" */
  return 0;
}
static int64_t jni_CallLongMethod(void *env, void *obj, void *methodID, ...) {
  (void)env; (void)obj;
  return jni_CallLongMethod_common(env, obj, methodID);
}
static int64_t jni_CallLongMethodV(void *env, void *obj, void *methodID, va_list ap) {
  (void)ap;
  return jni_CallLongMethod_common(env, obj, methodID);
}
static int64_t jni_CallLongMethodA(void *env, void *obj, void *methodID, void *args) {
  (void)args;
  return jni_CallLongMethod_common(env, obj, methodID);
}

/* CallFloatMethod (index 55-57) — without this the float return was
 * garbage in s0 (getBatteryLevel read anything -> power-save 30fps) */
static float jni_CallFloatMethod_common(void *env, void *obj, void *methodID) {
  (void)env;
  (void)obj;
  if (methodID == &g_method_tags[MID_ME_GET_X] ||
      methodID == &g_method_tags[MID_ME_GET_RAW_X]) {
    static int lx = 0;
    if (lx++ < 20) fprintf(stderr, "[ME-GETX] -> %.1f caller=%p\n", u4_me_x,
                            __builtin_return_address(0));
    return u4_me_x;
  }
  if (methodID == &g_method_tags[MID_ME_GET_Y] ||
      methodID == &g_method_tags[MID_ME_GET_RAW_Y]) {
    static int ly = 0;
    if (ly++ < 20) fprintf(stderr, "[ME-GETY] -> %.1f\n", u4_me_y);
    return u4_me_y;
  }
  if (methodID == &g_method_tags[MID_ME_GET_PRESSURE])
    return u4_me_pressure;
  if (methodID == &g_method_tags[MID_ME_GET_SIZE])
    return 1.0f;
  if (methodID == &g_method_tags[MID_BATTERY_LEVEL])
    return 100.0f; /* 100% — above every power-save threshold */
  return 0.0f;
}
/* libunity.so is SOFTFP (pcs("aapcs")) — it reads float returns from r0.
 * We compile hardfp (result in s0), so every float crossing the JNIEnv
 * boundary must be explicitly marked aapcs or Unity reads garbage. */
#define JNI_SF __attribute__((pcs("aapcs")))
JNI_SF static float jni_CallFloatMethod(void *env, void *obj, void *methodID, ...) {
  return jni_CallFloatMethod_common(env, obj, methodID);
}
JNI_SF static float jni_CallFloatMethodV(void *env, void *obj, void *methodID, va_list ap) {
  (void)ap; /* ME getters read no args */
  return jni_CallFloatMethod_common(env, obj, methodID);
}
JNI_SF static float jni_CallFloatMethodA(void *env, void *obj, void *methodID, void *args) {
  (void)args;
  return jni_CallFloatMethod_common(env, obj, methodID);
}

static void jni_CallVoidMethod_args(void *env, void *obj, void *methodID,
                                    va_list ap) {
  (void)env;
  (void)obj;
  (void)ap;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('V', methodID, &ret))
      return;
  }
}

/* CallVoidMethod / CallVoidMethodV */
static void jni_CallVoidMethod(void *env, void *obj, void *methodID, ...) {
  va_list ap;
  va_start(ap, methodID);
  jni_CallVoidMethod_args(env, obj, methodID, ap);
  va_end(ap);
}

static void jni_CallVoidMethodV(void *env, void *obj, void *methodID,
                                va_list ap) {
  jni_CallVoidMethod_args(env, obj, methodID, ap);
}

/* CallStaticObjectMethod (index 113) */
static void *jni_CallStaticObjectMethod(void *env, void *clazz,
                                        void *methodID, ...) {
  (void)env;
  (void)clazz;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('S', methodID, &ret))
      return (void *)ret;
  }
  /* InputDevice.getDeviceIds() -> int[]{1}; getDevice(id) -> a
   * touchscreen device object whose getSources() reports 0x1002. */
  static jint device_ids[1] = {1};
  static char input_device_obj[64];
  if (methodID == &g_method_tags[MID_IDE_GET_DEVICE_IDS]) {
    return jni_shim_make_array(device_ids, 1);
  }
  if (methodID == &g_method_tags[MID_IDE_GET_DEVICE]) {
    fprintf(stderr, "[IDE] getDevice -> touchscreen obj\n");
    return u4_obj_with_vtable(input_device_obj);
  }
  if (methodID == &g_method_tags[MID_GET_STORAGE_DIR]) {
    const char *sd = u4_paths_save_dir();
    debugPrintf("jni_base: CallStaticObjectMethod -> getStorageDir = \"%s\"\n",
                sd[0] ? sd : ".");
    return make_jstring(sd[0] ? sd : ".");
  }
  if (methodID == &g_method_tags[MID_GET_PACK_NAME]) {
    debugPrintf("jni_base: CallStaticObjectMethod -> getPackName = \"%s\"\n",
                package_name());
    return make_jstring(package_name());
  }
  /* Locale.getDefault() -> fake non-null Locale object (for getLanguage) */
  if (methodID == &g_method_tags[MID_GET_DEFAULT_LOCALE]) {
    debugPrintf("jni_base: CallStaticObjectMethod -> Locale.getDefault (fake)\n");
    return make_jstring("locale");
  }

  debugPrintf("jni_base: CallStaticObjectMethod(mid=%p) -> NULL\n", methodID);
  static int fake_result;
  return &fake_result;
}

/* CallStaticBooleanMethod (index 124) */
static unsigned char jni_CallStaticBooleanMethod(void *env, void *clazz,
                                                 void *methodID, ...) {
  (void)env;
  (void)clazz;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('b', methodID, &ret))
      return (unsigned char)ret;
  }
  // Return true for hasTouchScreen — prevents the game from managing
  // gamepad button layouts that don't exist.
  return 1;
}

/* CallStaticIntMethod (index 136) */
static jint jni_CallStaticIntMethod(void *env, void *clazz, void *methodID,
                                    ...) {
  (void)env;
  (void)clazz;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('s', methodID, &ret))
      return (jint)ret;
  }
  return 0;
}

/* CallStaticVoidMethod (index 145) */
static void jni_CallStaticVoidMethod(void *env, void *clazz, void *methodID,
                                     ...) {
  (void)env;
  (void)clazz;
  if (u4_plugin_impl.jni_call) {
    unsigned long ret = 0;
    if (u4_plugin_impl.jni_call('v', methodID, &ret))
      return;
  }
  debugPrintf("jni_base: CallStaticVoidMethod(mid=%p)\n", methodID);
}

/* GetStaticIntField (index 155) */
static jint jni_GetStaticIntField(void *env, void *clazz, void *fieldID) {
  (void)env;
  (void)clazz;
  if (fieldID == (void *)&g_method_tags[XBF_SDK_INT]) return 22; /* API 5.1 */
  if (fieldID == &g_method_tags[FID_OBB_VERSIONCODE]) {
    debugPrintf("jni_base: GetStaticIntField -> OBB_VERSIONCODE = %d\n",
                obb_version());
    return obb_version();
  }
  debugPrintf("jni_base: GetStaticIntField(fid=%p) -> 0\n", fieldID);
  return 0;
}

/* GetStaticObjectField (index 156) */
static void *jni_GetStaticObjectField(void *env, void *clazz, void *fieldID) {
  (void)env;
  (void)clazz;
  (void)fieldID;
  /* Build.* probes get REAL strings (plausible Android values) so Unity's
   * GetStringUTFChars path returns actual text, never "". */
  static const struct { int t; const char *v; } bv[] = {
      {XBF_RELEASE, "5.1.1"}, {XBF_ID, "LMY47V"}, {XBF_INCREMENTAL, "1"},
      {XBF_MODEL, "Linux Handheld"}, {XBF_MANUFACTURER, "unknown"},
      {XBF_PRODUCT, "linux-handheld"}, {XBF_BRAND, "generic"},
      {XBF_DEVICE, "generic"}, {XBF_HARDWARE, "generic"},
      {XBF_CPU_ABI, "armeabi-v7a"},
      {XBF_CPU_ABI2, "armeabi"},
      {XBF_FINGERPRINT, "generic/linux_handheld/generic:5.1.1/LMY47V/1:user/release-keys"},
      {XBF_TYPE, "user"}, {XBF_TAGS, "release-keys"}, {XBF_BOARD, "generic"},
      {XBF_BOOTLOADER, "unknown"}, {XBF_DISPLAY, "generic_1.0"},
      {XBF_RADIO, "unknown"}, {XBF_SERIAL, "unknown"},
      {XBF_SUPPORTED_ABIS, "armeabi-v7a"}, {0, NULL}};
  for (int i = 0; bv[i].v; i++) {
    if (fieldID == (void *)&g_method_tags[bv[i].t]) {
      debugPrintf("jni_base: GetStaticObjectField -> build %s\n", bv[i].v);
      return make_jstring(bv[i].v);
    }
  }
  debugPrintf("jni_base: GetStaticObjectField -> fake-with-vtable\n");
  static char fake[16];
  return u4_obj_with_vtable(fake);
}

/* NewStringUTF (index 167) */
static void *jni_NewStringUTF(void *env, const char *str) {
  (void)env;
  debugPrintf("jni_base: NewStringUTF(%s)\n", str ? str : "(null)");
  return make_jstring(str ? str : "");
}

/* GetStringUTFLength (index 168) */
static jint jni_GetStringUTFLength(void *env, void *jstr) {
  (void)env;
  const char *s = resolve_jstring(jstr);
  return (jint)strlen(s);
}

/* GetStringUTFChars (index 169) */
static const char *jni_GetStringUTFChars(void *env, void *jstr,
                                         void *isCopy) {
  (void)env;
  (void)isCopy;
  const char *s = resolve_jstring(jstr);
  debugPrintf("jni_base: GetStringUTFChars -> \"%s\"\n", s);
  return s;
}

/* ReleaseStringUTFChars (index 170) */
static void jni_ReleaseStringUTFChars(void *env, void *jstr,
                                      const char *chars) {
  (void)env;
  (void)jstr;
  (void)chars;
}

/* Ref management */
static void *jni_NewGlobalRef(void *env, void *obj) {
  (void)env;
  return obj;
}
static void *jni_NewLocalRef(void *env, void *obj) {
  (void)env;
  return obj;
}
static void jni_DeleteGlobalRef(void *env, void *obj) {
  (void)env;
  (void)obj;
}
static void jni_DeleteLocalRef(void *env, void *obj) {
  (void)env;
  (void)obj;
}
static void *jni_GetObjectClass(void *env, void *obj) {
  /* the engine reflects on the injected events via their class */
  if (obj == (void *)u4_motion_event_obj)
    return jni_FindClass(env, "android/view/MotionEvent");
  if (obj == (void *)u4_key_event_obj)
    return jni_FindClass(env, "android/view/KeyEvent");
  (void)env;
  (void)obj;
  static int fake_obj_class;
  return &fake_obj_class;
}

/* Exception handling */
static unsigned char jni_ExceptionCheck(void *env) {
  (void)env;
  return 0;
}
static void jni_ExceptionClear(void *env) { (void)env; }
static void *jni_ExceptionOccurred(void *env) {
  (void)env;
  return 0;
}

/* FMOD passes one direct ByteBuffer back to JNI synchronously on its mixer
 * thread. Other Java handles must never be treated as raw PCM pointers. */
static _Thread_local struct {
  void *data;
  int bytes;
} direct_buffer;

void *jni_shim_direct_buffer(void *data, int bytes) {
  direct_buffer.data = data;
  direct_buffer.bytes = bytes;
  return &direct_buffer;
}

static void *jni_GetDirectBufferAddress(void *env, void *buffer) {
  (void)env;
  return buffer == &direct_buffer ? direct_buffer.data : NULL;
}

static int64_t jni_GetDirectBufferCapacity(void *env, void *buffer) {
  (void)env;
  return buffer == &direct_buffer ? direct_buffer.bytes : -1;
}

/* Array */
static jint jni_GetArrayLength(void *env, void *array) {
  (void)env;
  if (array == g_audio_params) return 2;
  int i = find_fake_array(array);
  if (i >= 0) return g_fake_arrays[i].len;
  return 0;
}
static void jni_GetIntArrayRegion(void *env, void *array, jint start, jint len,
                                  jint *buf) {
  (void)env;
  int i = find_fake_array(array);
  debugPrintf("jni_base: GetIntArrayRegion(%p, %d, %d) idx=%d\n", array,
              (int)start, (int)len, i);
  if (i < 0 || !buf) return;
  const jint *d = (const jint *)g_fake_arrays[i].data;
  for (jint k = 0; k < len && (start + k) < g_fake_arrays[i].len; k++)
    buf[k] = d[start + k];
}
static void jni_GetFloatArrayRegion(void *env, void *array, jint start,
                                    jint len, float *buf) {
  (void)env;
  int i = find_fake_array(array);
  if (i < 0 || !buf) return;
  const float *d = (const float *)g_fake_arrays[i].data;
  for (jint k = 0; k < len && (start + k) < g_fake_arrays[i].len; k++)
    buf[k] = d[start + k];
}
static jint *jni_GetIntArrayElements(void *env, void *array, unsigned char *isCopy) {
  (void)env;
  if (isCopy) *isCopy = 0;
  debugPrintf("jni_base: GetIntArrayElements(%p)\n", array);
  if (array == g_audio_params) return g_audio_params;
  static jint zeros[8];
  return zeros;
}
static void jni_ReleaseIntArrayElements(void *env, void *array, jint *elems,
                                        jint mode) {
  (void)env; (void)array; (void)elems; (void)mode;
}

/* ---- JavaVM functions ---- */

static jint vm_DestroyJavaVM(void *vm) {
  (void)vm;
  return 0;
}

static jint vm_AttachCurrentThread(void *vm, void **penv, void *args) {
  (void)vm;
  (void)args;
  debugPrintf("jni_base: AttachCurrentThread\n");
  if (penv)
    *penv = &jni_env_ptr;
  return 0;
}

static jint vm_DetachCurrentThread(void *vm) {
  (void)vm;
  return 0;
}

static jint vm_GetEnv(void *vm, void **penv, jint version) {
  (void)vm;
  (void)version;
  debugPrintf("jni_base: GetEnv(version=0x%x)\n", version);
  if (penv)
    *penv = &jni_env_ptr;
  return 0;
}

static jint vm_AttachCurrentThreadAsDaemon(void *vm, void **penv, void *args) {
  (void)vm;
  (void)args;
  if (penv)
    *penv = &jni_env_ptr;
  return 0;
}

/* ---- Init ---- */

void jni_shim_init(void **out_vm, void **out_env) {
  u4_build_slot_tramps();
  for (int i = 0; i < JNI_VTABLE_SIZE; i++) {
    jni_env_vtable[i] = (uintptr_t)(void *)u4_slot_tramp_addr(i);
    java_vm_vtable[i] = (uintptr_t)(void *)u4_slot_tramp_addr(i);
  }

  /*
   * JNIEnv vtable indices from the Android NDK jni.h.
   * C++ wrappers in the .so call the *V (va_list) variants, so we set
   * both the variadic and V slots. See the NDK's jni.h for the full map;
   * the entries below are the ones Unity 4.x actually reaches.
   */
  jni_env_vtable[4] = (uintptr_t)jni_GetVersion;
  jni_env_vtable[6] = (uintptr_t)jni_FindClass;
  jni_env_vtable[15] = (uintptr_t)jni_ExceptionOccurred;
  jni_env_vtable[17] = (uintptr_t)jni_ExceptionClear;
  jni_env_vtable[21] = (uintptr_t)jni_NewGlobalRef;
  jni_env_vtable[22] = (uintptr_t)jni_DeleteGlobalRef;
  jni_env_vtable[23] = (uintptr_t)jni_DeleteLocalRef;
  jni_env_vtable[25] = (uintptr_t)jni_NewLocalRef;
  jni_env_vtable[28] = (uintptr_t)jni_NewObject;
  jni_env_vtable[29] = (uintptr_t)jni_NewObject;           /* V variant */
  jni_env_vtable[30] = (uintptr_t)jni_NewObject;           /* A variant */
  jni_env_vtable[31] = (uintptr_t)jni_GetObjectClass;
  jni_env_vtable[33] = (uintptr_t)jni_GetMethodID;
  jni_env_vtable[215] = (uintptr_t)jni_RegisterNatives;
  jni_env_vtable[19] = (uintptr_t)jni_PushLocalFrame;
  jni_env_vtable[32] = (uintptr_t)jni_IsInstanceOf;
  jni_env_vtable[7] = (uintptr_t)jni_FromReflectedMethod;
  jni_env_vtable[8] = (uintptr_t)jni_FromReflectedField;
  jni_env_vtable[51] = (uintptr_t)jni_CallIntMethodA;
  jni_env_vtable[52] = (uintptr_t)jni_CallLongMethod;
  jni_env_vtable[53] = (uintptr_t)jni_CallLongMethodV;
  jni_env_vtable[54] = (uintptr_t)jni_CallLongMethodA;
  jni_env_vtable[13] = (uintptr_t)jni_Throw;
  jni_env_vtable[14] = (uintptr_t)jni_ThrowNew;
  jni_env_vtable[173] = (uintptr_t)jni_GetObjectArrayElement;
  jni_env_vtable[174] = (uintptr_t)jni_SetObjectArrayElement;
  jni_env_vtable[228] = (uintptr_t)jni_ExceptionCheck;
  jni_env_vtable[230] = (uintptr_t)jni_GetDirectBufferAddress;
  jni_env_vtable[231] = (uintptr_t)jni_GetDirectBufferCapacity;
  jni_env_vtable[34] = (uintptr_t)jni_CallObjectMethod;
  jni_env_vtable[35] = (uintptr_t)jni_CallObjectMethod;    /* V variant */
  jni_env_vtable[37] = (uintptr_t)jni_CallBooleanMethod;
  jni_env_vtable[38] = (uintptr_t)jni_CallBooleanMethod;   /* V */
  jni_env_vtable[49] = (uintptr_t)jni_CallIntMethod;
  jni_env_vtable[50] = (uintptr_t)jni_CallIntMethodV;      /* V */
  jni_env_vtable[55] = (uintptr_t)jni_CallFloatMethod;
  jni_env_vtable[56] = (uintptr_t)jni_CallFloatMethodV;    /* V */
  jni_env_vtable[57] = (uintptr_t)jni_CallFloatMethodA;    /* A */
  jni_env_vtable[61] = (uintptr_t)jni_CallVoidMethod;
  jni_env_vtable[62] = (uintptr_t)jni_CallVoidMethodV;     /* V */
  jni_env_vtable[94] = (uintptr_t)jni_GetFieldID;
  jni_env_vtable[113] = (uintptr_t)jni_GetStaticMethodID;
  jni_env_vtable[114] = (uintptr_t)jni_CallStaticObjectMethod;
  jni_env_vtable[115] = (uintptr_t)jni_CallStaticObjectMethod; /* V */
  jni_env_vtable[117] = (uintptr_t)jni_CallStaticBooleanMethod;
  jni_env_vtable[118] = (uintptr_t)jni_CallStaticBooleanMethod; /* V */
  jni_env_vtable[129] = (uintptr_t)jni_CallStaticIntMethod;
  jni_env_vtable[130] = (uintptr_t)jni_CallStaticIntMethod; /* V */
  jni_env_vtable[141] = (uintptr_t)jni_CallStaticVoidMethod;
  jni_env_vtable[142] = (uintptr_t)jni_CallStaticVoidMethod; /* V */
  jni_env_vtable[144] = (uintptr_t)jni_GetStaticFieldID;
  jni_env_vtable[145] = (uintptr_t)jni_GetStaticObjectField;
  jni_env_vtable[150] = (uintptr_t)jni_GetStaticIntField;
  jni_env_vtable[167] = (uintptr_t)jni_NewStringUTF;
  jni_env_vtable[168] = (uintptr_t)jni_GetStringUTFLength;
  jni_env_vtable[169] = (uintptr_t)jni_GetStringUTFChars;
  jni_env_vtable[170] = (uintptr_t)jni_ReleaseStringUTFChars;
  jni_env_vtable[171] = (uintptr_t)jni_GetArrayLength;
  jni_env_vtable[187] = (uintptr_t)jni_GetIntArrayElements;
  jni_env_vtable[195] = (uintptr_t)jni_ReleaseIntArrayElements;
  jni_env_vtable[203] = (uintptr_t)jni_GetIntArrayRegion;
  jni_env_vtable[205] = (uintptr_t)jni_GetFloatArrayRegion;
  jni_env_vtable[20] = (uintptr_t)jni_PopLocalFrame;      /* PopLocalFrame */
  jni_env_vtable[27] = (uintptr_t)jni_AllocObject;         /* AllocObject */
  jni_env_vtable[36] = (uintptr_t)jni_CallObjectMethodA;   /* CallObjectMethodA */
  jni_env_vtable[95] = (uintptr_t)jni_GetObjectField;      /* GetObjectField */
  jni_env_vtable[116] = (uintptr_t)jni_CallStaticObjectMethodA; /* CallStaticObjectMethodA */
  jni_env_vtable[219] = (uintptr_t)jni_GetJavaVM;          /* GetJavaVM */
  jni_env_vtable[224] = (uintptr_t)jni_NewWeakGlobalRef;   /* NewWeakGlobalRef */
  java_vm_vtable[3] = (uintptr_t)vm_DestroyJavaVM;
  java_vm_vtable[4] = (uintptr_t)vm_AttachCurrentThread;
  java_vm_vtable[5] = (uintptr_t)vm_DetachCurrentThread;
  java_vm_vtable[6] = (uintptr_t)vm_GetEnv;
  java_vm_vtable[7] = (uintptr_t)vm_AttachCurrentThreadAsDaemon;

  fprintf(stderr, "[jni] env_vt=%p vm_vt=%p &env_ptr=%p &vm_ptr=%p\n",
          (void *)jni_env_vtable, (void *)java_vm_vtable,
          (void *)&jni_env_ptr, (void *)&java_vm_ptr);

  jni_env_ptr = jni_env_vtable;
  java_vm_ptr = java_vm_vtable;

  if (out_vm)
    *out_vm = &java_vm_ptr;
  if (out_env)
    *out_env = &jni_env_ptr;

  debugPrintf("jni_base: Initialized (vm=%p, env=%p)\n", &java_vm_ptr,
              &jni_env_ptr);
}
