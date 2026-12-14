/*
 * util.c -- misc utility functions
 *
 * Based on max_arm64 by Jaakko Lukkari / fgsfds / Andy Nguyen
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "util.h"

#define LOG_NAME "debug.log"

/* SILENCIOSO por padrao: cada debugPrintf antes fazia fopen+fclose no "debug.log"
 * (I/O no eMMC/SD por CHAMADA) + vprintf no stdout (-> log.txt via tee). Com
 * centenas de chamadas por frame, isso travava a thread de audio (SFX somem/choppy)
 * e contribuia p/ crashes. Agora so loga com U4_DEBUG=1; senao no-op total. */
int debugPrintf(const char *text, ...) {
  static int dbg = -1;
  if (dbg < 0) dbg = getenv("U4_DEBUG") ? 1 : 0;
  if (!dbg) return 0;

  va_list list;
  FILE *f = fopen(LOG_NAME, "a");
  if (f) {
    va_start(list, text);
    vfprintf(f, text, list);
    va_end(list);
    fclose(f);
  }
  va_start(list, text);
  vprintf(text, list);
  va_end(list);
  fflush(stdout); /* consult-15: crash-truncated lines lose the JNI name */
  return 0;
}

int ret0(void) { return 0; }
/* note: ret1 must return a SAFE TRUTHY POINTER, not literal 1 — Unity stores
 * some imported-symbol results (ret1-shimmed) as pointers; literal 1 later
 * derefs as [1+0xc] = the addr=0xd crash (libunity+0x3db070 str [+0x108]). */
static void *u4_safe_obj_words[64];
static int u4_safe_ready = 0;
static void u4_safe_nop(void) {}
static void *u4_safe_obj(void) {
  if (!u4_safe_ready) {
    for (int i = 0; i < 64; i++) u4_safe_obj_words[i] = (void *)u4_safe_nop;
    u4_safe_ready = 1;
  }
  return (void *)u4_safe_obj_words;
}
int ret1(void) { return (int)(intptr_t)u4_safe_obj(); }
int retm1(void) { return -1; }
