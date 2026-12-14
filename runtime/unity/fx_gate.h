/*
 * fx_gate.h -- per-level gating for the camera post-effect disable pass.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef U4_FX_GATE_H
#define U4_FX_GATE_H

int u4_fx_all_enabled(void);   /* [fx] all (default on) */
int u4_fx_enabled(void);       /* all || legacy */
int u4_fx_legacy_level(void);  /* [fx] legacy_level, default 7 (>=1) */
int u4_fx_gate_active(int level); /* does gating apply to this level? */
void u4_fx_reset(void); /* forget cached answers (tests) */

#endif
