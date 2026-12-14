/*
 * util.h -- misc utility functions
 *
 * Based on max_arm64 by Jaakko Lukkari / fgsfds / Andy Nguyen
 */

#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>

int debugPrintf(const char *text, ...);
void u4_crash_note(int sig, int code, uintptr_t addr, uintptr_t pc, uintptr_t lr);

int ret0(void);
int ret1(void);
int retm1(void);

#endif
