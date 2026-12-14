/*
 * Xenos host GPU backend tunables for hosts without a GPU backend.
 *
 * xbox360.c sets these from X360_CTL on every host; with no backend
 * (anything but macOS for now) Xenos is drawn by the software renderer and
 * they have no effect.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "xenos_metal.h"

int xenos_metal_decode_all = -1;
int xenos_metal_hostrt_live = 1;
uint32_t xenos_metal_skip_ps;
char xenos_metal_defs[128];
int xenos_metal_prof;
__thread bool xenos_metal_on_cp_thread;
unsigned xenos_metal_defs_gen;
unsigned xenos_metal_framelog;
unsigned xenos_metal_swlog;
int xenos_metal_vsconc = 1;
