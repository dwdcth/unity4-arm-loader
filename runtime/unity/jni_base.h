/*
 * jni_base.h -- fake JNI environment for a Unity 4.x Android game.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef __JNI_BASE_H__
#define __JNI_BASE_H__

/* Build the fake JavaVM + JNIEnv vtables. *out_vm / *out_env receive the
 * fake handle pointers (vm->GetEnv(vm,&env,...) indirection pattern). */
void jni_shim_init(void **out_vm, void **out_env);

/* Tracked jstring for driving registered natives (nativeFile etc.). */
void *jni_shim_make_str(const char *s);
void *jni_shim_new_string(const char *value);
/* Fake jintArray/jfloatArray backed by caller-owned storage. */
void *jni_shim_make_array(const void *data, int len);

/* RegisterNatives capture: Unity 4.x registers nativeRender/nativeResume/
 * ... on com/unity3d/player/UnityPlayer; we keep the function pointers
 * so the driver can invoke the UnityPlayer lifecycle itself. */
void *jni_shim_find_native(const char *name);

/* Tagged pointer handed to FMOD's GetDirectBufferAddress JNI call: maps
 * one (data,len) pair synchronously on the mixer thread. */
void *jni_shim_direct_buffer(void *data, int bytes);

/* Wrap a caller-owned >=8-byte storage as a fake jobject whose first
 * word points at a benign stub vtable (Unity vtable-dispatches some
 * JNI-returned objects; a raw static address would crash). */
void *u4_make_fake_obj(void *storage, int len);

#endif
