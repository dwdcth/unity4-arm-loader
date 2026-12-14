/*
 * u4_icall.h -- engine API surface exported by unity_main.c for game
 * plugins. The runtime intercepts mono_add_internal_call and captures the
 * Unity icall implementations; a plugin uses these pointers to inspect
 * and adjust the live managed scene (walk UI trees, fix colliders, gate
 * effects...) from the documented safe points.
 *
 * All pointers stay NULL until the engine registers the corresponding
 * icall — always null-check before use. Functions marked (softfp) take or
 * return float arguments as raw uint32 bit patterns (the Mono icall
 * thunks are softfp; our build is hardfp).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_ICALL_H
#define U4_ICALL_H

#include <stdint.h>

/* ---- module bookkeeping ---- */
void *u4_mod_base(const char *name);     /* load arena base (name substring) */
const char *u4_mod_path(const char *name);

/* ---- real panel resolution (egl_shim) ---- */
extern int sonic_screen_w, sonic_screen_h;
/* the game's virtual canvas as last seen at glViewport clamping */
extern int u4_logic_w, u4_logic_h;

/* ---- mono runtime helpers (resolved from libmono at load) ---- */
extern void *(*u4_mono_domget)(void);
extern void *(*u4_mono_strnew)(void *, const char *);
extern void *(*u4_mono_refltype)(const char *, void *); /* mono_reflection_type_from_name */

/* ASCII copy of a MonoString (safe for NULL/small pointers). */
void u4_monostr_ascii(void *monostr, char *out, unsigned cap);

/* ---- mono field access (resolved lazily from libmono) ----
 * Raw API pointers: mono_object_get_class / mono_class_get_field_from_name
 * / mono_field_get_value / mono_field_set_value. NULL until first use. */
extern void *(*u4_mono_obj_class)(void *);
extern void *(*u4_mono_class_field)(void *, const char *);
extern void (*u4_mono_field_getv)(void *obj, void *field, void *out);
extern void (*u4_mono_field_setv)(void *obj, void *field, void *in);

/* Typed wrappers with a per-(class,name) MonoClassField* cache. The
 * getters return `def` and the setters return 0 whenever the object,
 * field or libmono API is unavailable. Call from the Unity/Mono thread. */
void *u4_mono_field_of(void *obj, const char *name);
float u4_mono_get_float(void *obj, const char *name, float def);
int u4_mono_set_float(void *obj, const char *name, float v);
int u4_mono_get_bool(void *obj, const char *name, int def);
int u4_mono_set_bool(void *obj, const char *name, int v);

/* ---- D-pad camera key/axis injection ----
 * Feed held Unity KeyCodes + a "Mouse ScrollWheel" axis value straight
 * into the virtual input layer so the game's OWN camera controller
 * (reading e.g. KeyCode Q/E + Mouse ScrollWheel) does the steering.
 * Key 0 disables that key slot; scroll 0.0 forwards the real axis. */
void u4_input_set_cam_keys(int key_left, int key_right, float scroll_axis);

/* ---- captured Unity icalls (Unity 4.x) ---- */
extern int (*u4_loaded_level)(void);                  /* Application::get_loadedLevel */
extern void *(*u4_main_camera)(void);                 /* Camera::get_main */
extern int (*u4_effect_enabled)(void *);              /* Behaviour::get_enabled */
extern void (*u4_enable_effect)(void *, int);         /* Behaviour::set_enabled */
extern void (*u4_target_rate)(int);                   /* Application::set_targetFrameRate */
extern int (*u4_allcams_count)(void);                 /* Camera::get_allCamerasCount */
extern void (*u4_allcams_fill)(void *);               /* Camera::get_allCameras (array arg OR return; see unity_main) */
extern void *(*u4_tr_getroot)(void *);                /* Transform::get_root */
extern int (*u4_ps_count)(void *);                    /* ParticleSystem::get_particleCount */
extern uint32_t (*u4_ps_getrate)(void *);             /* ParticleSystem::get_emissionRate (softfp bits) */
extern void (*u4_ps_setrate)(void *, uint32_t);       /* ParticleSystem::set_emissionRate (softfp bits) */
extern int (*u4_ps_getmaxp)(void *);                  /* ParticleSystem::get_maxParticles */
extern void (*u4_ps_setmaxp)(void *, int);            /* ParticleSystem::set_maxParticles */
extern void (*u4_ps_setemit)(void *, unsigned char);  /* ParticleSystem::set_enableEmission */
extern void (*u4_real_partclear)(void *);             /* ParticleSystem::Internal_Clear */
extern void *(*u4_findobjsof)(void *);                /* Object::FindObjectsOfType(Type) */
extern void *(*u4_real_gofind)(void *);               /* GameObject::Find(MonoString) */
extern void *(*u4_real_intgo)(void *);                /* Component::InternalGetGameObject */
extern void *(*u4_real_getcomp)(void *, void *);      /* GameObject::GetComponentByName(go, MonoString) */
extern void *(*u4_real_objname)(void *);              /* Object::get_name -> MonoString */
extern unsigned char (*u4_real_activeinh)(void *);    /* GameObject::get_activeInHierarchy */
extern void (*u4_real_setactive)(void *, int);        /* GameObject::SetActive */
extern void *(*u4_real_gogettr)(void *);              /* GameObject::get_transform */
extern int (*u4_real_childcount)(void *);             /* Transform::get_childCount */
extern void *(*u4_real_getchild)(void *, int);        /* Transform::GetChild */
extern void (*u4_real_getpos)(void *, float *);       /* Transform::INTERNAL_get_position */
extern void (*u4_real_getlossy)(void *, float *);     /* Transform::INTERNAL_get_lossyScale */
extern void (*u4_get_local_scale)(void *, float *);   /* Transform::INTERNAL_get_localScale */
extern void (*u4_set_local_scale)(void *, float *);   /* Transform::INTERNAL_set_localScale */
extern void *(*u4_get_parent)(void *);                /* Transform::get_parentInternal */
extern unsigned char (*u4_real_colenabled)(void *);   /* Collider::get_enabled */
extern void (*u4_real_colsetenabled)(void *, unsigned char); /* Collider::set_enabled */
extern unsigned char (*u4_real_colistrigger)(void *);  /* Collider::get_isTrigger */
extern void (*u4_real_colsettrigger)(void *, unsigned char); /* Collider::set_isTrigger */
extern void (*u4_real_boxgetsize)(void *, void *);    /* BoxCollider::INTERNAL_get_size(self, out V3) */
extern void (*u4_real_boxsetsize)(void *, void *);    /* BoxCollider::INTERNAL_set_size(self, in V3) */
extern void *(*u4_real_addcomp)(void *, void *);      /* GameObject::AddComponent(go, MonoString) */
extern void (*u4_real_destroy)(void *, uint32_t);     /* Object::Destroy(obj, t-bits softfp) */
extern void (*u4_real_gosend)(void *, void *, void *, int); /* GameObject::SendMessage */

/* walk-mode flag shared with gamepad_evdev (1 = left stick drives the
 * synthesized joystick drag, cursor follows the right stick alone) */
extern int u4_walk_now;

#endif
