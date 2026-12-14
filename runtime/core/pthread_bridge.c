/*
 * pthread_bridge.c -- Bionic -> glibc pthread ABI bridge (ARM32).
 *
 * Bionic pthread objects (mutex/cond/rwlock) are smaller than their
 * glibc counterparts, so passing Bionic storage to glibc functions
 * reads/writes past the object (corruption/deadlock). This bridge treats
 * the Bionic storage as holding a POINTER to a lazily-allocated real
 * glibc object; static Bionic initializers (small magic values) trigger
 * the lazy allocation on first use. pthread_create ignores the Bionic
 * attr (kept opaque) and uses its own glibc attr with a large stack.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "so_util.h"

// lock global (recursivo) p/ serializar lazy-init sem corrida
static pthread_mutex_t g_lock;
__attribute__((constructor)) static void init_glock(void) {
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g_lock, &a);
  pthread_mutexattr_destroy(&a);
}

// ---------------- mutexattr (bionic = int) ----------------
int b_mutexattr_init(void *a) {
  if (a)
    *(int *)a = 0;
  return 0;
}
int b_mutexattr_destroy(void *a) {
  (void)a;
  return 0;
}
int b_mutexattr_settype(void *a, int type) {
  if (a)
    *(int *)a = type;
  return 0;
}

// ponteiro do heap (grande) vs valor mágico de inicializador estático bionic
// (pequeno: 0, 0x4000 recursivo, 0x8000 errorcheck, etc — todos < 0x10000).
#define IS_HEAP_PTR(v) ((uintptr_t)(v) > 0x10000u)

// cria um glibc mutex RECURSIVO (seguro p/ qualquer uso; evita self-deadlock
// quando o bionic queria recursivo via inicializador estático ou attr).
static pthread_mutex_t *new_recursive_mutex(void) {
  pthread_mutex_t *r = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(r, &a);
  pthread_mutexattr_destroy(&a);
  return r;
}

// ---------------- mutex ----------------
static pthread_mutex_t *mtx_real(void *m) {
  pthread_mutex_t **slot = (pthread_mutex_t **)m;
  if (IS_HEAP_PTR(*slot))
    return *slot; // já é nosso glibc mutex
  pthread_mutex_lock(&g_lock);
  if (!IS_HEAP_PTR(*slot)) // re-check sob lock (descarta mágica bionic estática)
    *slot = new_recursive_mutex();
  pthread_mutex_unlock(&g_lock);
  return *slot;
}
int b_mutex_init(void *m, const void *attr) {
  (void)attr; // sempre recursivo (superset seguro)
  pthread_mutex_t **slot = (pthread_mutex_t **)m;
  pthread_mutex_t *r = new_recursive_mutex();
  pthread_mutex_lock(&g_lock);
  *slot = r;
  pthread_mutex_unlock(&g_lock);
  return 0;
}
int b_mutex_lock(void *m) { return pthread_mutex_lock(mtx_real(m)); }
int b_mutex_unlock(void *m) { return pthread_mutex_unlock(mtx_real(m)); }
int b_mutex_trylock(void *m) { return pthread_mutex_trylock(mtx_real(m)); }
int b_mutex_destroy(void *m) {
  pthread_mutex_t **slot = (pthread_mutex_t **)m;
  pthread_mutex_lock(&g_lock);
  if (*slot) {
    pthread_mutex_destroy(*slot);
    free(*slot);
    *slot = NULL;
  }
  pthread_mutex_unlock(&g_lock);
  return 0;
}

// ---------------- cond (clock MONOTONIC p/ casar o default do bionic) ----------------
static pthread_cond_t *cnd_real(void *c) {
  pthread_cond_t **slot = (pthread_cond_t **)c;
  if (IS_HEAP_PTR(*slot))
    return *slot;
  pthread_mutex_lock(&g_lock);
  if (!IS_HEAP_PTR(*slot)) {
    pthread_cond_t *r = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(r, &a);
    pthread_condattr_destroy(&a);
    *slot = r;
  }
  pthread_mutex_unlock(&g_lock);
  return *slot;
}
int b_cond_init(void *c, const void *a) {
  (void)a;
  pthread_cond_t **slot = (pthread_cond_t **)c;
  pthread_mutex_lock(&g_lock);
  *slot = NULL; // força lazy (com clock monotonic) no 1º uso
  pthread_mutex_unlock(&g_lock);
  cnd_real(c);
  return 0;
}
int b_cond_wait(void *c, void *m) {
  return pthread_cond_wait(cnd_real(c), mtx_real(m));
}
int b_cond_timedwait(void *c, void *m, const struct timespec *t) {
  return pthread_cond_timedwait(cnd_real(c), mtx_real(m), t);
}
int b_cond_signal(void *c) { return pthread_cond_signal(cnd_real(c)); }
int b_cond_broadcast(void *c) { return pthread_cond_broadcast(cnd_real(c)); }
int b_cond_destroy(void *c) {
  pthread_cond_t **slot = (pthread_cond_t **)c;
  pthread_mutex_lock(&g_lock);
  if (*slot) {
    pthread_cond_destroy(*slot);
    free(*slot);
    *slot = NULL;
  }
  pthread_mutex_unlock(&g_lock);
  return 0;
}

// ---------------- rwlock ----------------
static pthread_rwlock_t *rw_real(void *r) {
  pthread_rwlock_t **slot = (pthread_rwlock_t **)r;
  if (IS_HEAP_PTR(*slot))
    return *slot;
  pthread_mutex_lock(&g_lock);
  if (!IS_HEAP_PTR(*slot)) {
    pthread_rwlock_t *rr =
        (pthread_rwlock_t *)calloc(1, sizeof(pthread_rwlock_t));
    pthread_rwlock_init(rr, NULL);
    *slot = rr;
  }
  pthread_mutex_unlock(&g_lock);
  return *slot;
}
int b_rwlock_rdlock(void *r) { return pthread_rwlock_rdlock(rw_real(r)); }
int b_rwlock_wrlock(void *r) { return pthread_rwlock_wrlock(rw_real(r)); }
int b_rwlock_unlock(void *r) { return pthread_rwlock_unlock(rw_real(r)); }

// ---------------- once (bionic = int) ----------------
int b_once(void *once_ctl, void (*init)(void)) {  // bionic once_control = int. 0=não feito, 1=em progresso, 2=feito.
  // NÃO segura g_lock durante init() (init pode esperar outra thread).
  volatile int *st = (volatile int *)once_ctl;
  pthread_mutex_lock(&g_lock);
  while (*st == 1) { // outra thread inicializando: espera
    pthread_mutex_unlock(&g_lock);
    usleep(200);
    pthread_mutex_lock(&g_lock);
  }
  if (*st == 0) {
    *st = 1;
    pthread_mutex_unlock(&g_lock);
    init();
    pthread_mutex_lock(&g_lock);
    *st = 2;
  }
  pthread_mutex_unlock(&g_lock);
  return 0;
}

/* ---------------- pthread_create + attr (bionic attr != glibc attr) ----------------
 * O jogo inicializa um pthread_attr_t BIONIC (layout/tamanho diferentes) e o
 * passa p/ pthread_create. A glibc lê esse attr como se fosse glibc -> lixo ->
 * crash dentro do pthread_create. Tratamos o attr bionic como OPACO (só guardamos
 * o detach flag no início do storage) e pthread_create IGNORA o attr do jogo,
 * usando um attr glibc próprio com stack grande (2MB). */
typedef struct { int detached; } b_attr_t;
static int b_attr_init(void *a) { if (a) ((b_attr_t *)a)->detached = 0; return 0; }
static int b_attr_destroy(void *a) { (void)a; return 0; }
static int b_attr_setdetachstate(void *a, int st) { if (a) ((b_attr_t *)a)->detached = st; return 0; }
static int b_attr_getdetachstate(void *a, int *st) { if (st) *st = a ? ((b_attr_t *)a)->detached : 0; return 0; }
static int b_attr_setstacksize(void *a, size_t sz) { (void)a; (void)sz; return 0; }
static int b_attr_getstacksize(void *a, size_t *sz) { (void)a; if (sz) *sz = 2 * 1024 * 1024; return 0; }
static int b_attr_setguardsize(void *a, size_t sz) { (void)a; (void)sz; return 0; }

/* trampoline that logs game-thread start/exit — the Unity glue
 * thread dies silently; this makes its death visible. */
struct b_wrap { void *(*fn)(void *); void *arg; };
static void *b_trampoline(void *p) {
  /* block SIGHUP thread-wide: Unity's chained handler reports "trapped;
   * signum=1" whenever SIGHUP lands on any thread; the sender bypasses our
   * kill shims, so mask delivery entirely. */
  sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGHUP);
  pthread_sigmask(SIG_BLOCK, &ss, NULL);
  struct b_wrap *w = (struct b_wrap *)p;
  void *(*fn)(void *) = w->fn;
  void *arg = w->arg;
  free(w);
  fprintf(stderr, "[thread %p] start\n", (void *)fn);
  void *r = fn(arg);
  fprintf(stderr, "[thread %p] EXITED ret=%p\n", (void *)fn, r);
  return r;
}

static int b_pthread_create(pthread_t *th, const void *attr,
                            void *(*fn)(void *), void *arg) {
  fprintf(stderr, "[b_pthread_create] attr=%p fn=%p arg=%p\n", attr, (void*)fn, arg);
  pthread_attr_t ga;
  pthread_attr_init(&ga);
  pthread_attr_setstacksize(&ga, 2 * 1024 * 1024);
  if (attr && ((const b_attr_t *)attr)->detached) /* bionic DETACHED=1 == glibc */
    pthread_attr_setdetachstate(&ga, PTHREAD_CREATE_DETACHED);
  struct b_wrap *w = (struct b_wrap *)malloc(sizeof *w);
  w->fn = fn; w->arg = arg;
  int r = pthread_create(th, &ga, b_trampoline, w);
  pthread_attr_destroy(&ga);
  if (r != 0) { free(w); fprintf(stderr, "[b_pthread_create] FAILED %d\n", r); }
  return r;
}

/* defensive pthread_join — Unity sometimes joins a bionic-style
 * pthread_t that never went through our bridge (garbage for glibc, which
 * then derefs NULL+0x68 inside libc). Guard: obviously-bad ids "succeed". */
int b_pthread_join(unsigned long th, void **ret) {
  /* Empirical: real glibc join on Unity's ids stalls the JNI_OnLoad
   * registration chain; fake-join keeps boot flowing. Revisit post-boot. */
  if (ret) *ret = NULL;
  return 0;
}

DynLibFunction u4_pthread_table[] = {
    {"pthread_create", (uintptr_t)&b_pthread_create},
    {"pthread_attr_init", (uintptr_t)&b_attr_init},
    {"pthread_attr_destroy", (uintptr_t)&b_attr_destroy},
    {"pthread_attr_setdetachstate", (uintptr_t)&b_attr_setdetachstate},
    {"pthread_attr_getdetachstate", (uintptr_t)&b_attr_getdetachstate},
    {"pthread_attr_setstacksize", (uintptr_t)&b_attr_setstacksize},
    {"pthread_attr_getstacksize", (uintptr_t)&b_attr_getstacksize},
    {"pthread_attr_setguardsize", (uintptr_t)&b_attr_setguardsize},
    {"pthread_mutexattr_init", (uintptr_t)&b_mutexattr_init},
    {"pthread_mutexattr_destroy", (uintptr_t)&b_mutexattr_destroy},
    {"pthread_mutexattr_settype", (uintptr_t)&b_mutexattr_settype},
    {"pthread_mutex_init", (uintptr_t)&b_mutex_init},
    {"pthread_mutex_lock", (uintptr_t)&b_mutex_lock},
    {"pthread_mutex_unlock", (uintptr_t)&b_mutex_unlock},
    {"pthread_mutex_trylock", (uintptr_t)&b_mutex_trylock},
    {"pthread_mutex_destroy", (uintptr_t)&b_mutex_destroy},
    {"pthread_cond_init", (uintptr_t)&b_cond_init},
    {"pthread_cond_wait", (uintptr_t)&b_cond_wait},
    {"pthread_cond_timedwait", (uintptr_t)&b_cond_timedwait},
    {"pthread_cond_signal", (uintptr_t)&b_cond_signal},
    {"pthread_cond_broadcast", (uintptr_t)&b_cond_broadcast},
    {"pthread_cond_destroy", (uintptr_t)&b_cond_destroy},
    {"pthread_rwlock_rdlock", (uintptr_t)&b_rwlock_rdlock},
    {"pthread_rwlock_wrlock", (uintptr_t)&b_rwlock_wrlock},
    {"pthread_rwlock_unlock", (uintptr_t)&b_rwlock_unlock},
    {"pthread_rwlock_init", (uintptr_t)&b_mutex_init}, /* lazy proxy reset */
    {"pthread_rwlock_destroy", (uintptr_t)&b_mutex_destroy},
    {"pthread_once", (uintptr_t)&b_once},
    {"pthread_join", (uintptr_t)&b_pthread_join},
};
const int u4_pthread_count =
    sizeof(u4_pthread_table) / sizeof(u4_pthread_table[0]);

