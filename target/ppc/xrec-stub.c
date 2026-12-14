/*
 * xrec stub for hosts other than AArch64.
 *
 * xrec emits AArch64 code, so elsewhere (x86-64 Windows and Linux) every
 * block is translated by TCG.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "cpu.h"
#include "xrec.h"

/* -1: xrec is not running, X360_CTL ras= / fwd= are ignored */
int xrec_ras_on = -1;
int xrec_fwd_on = -1;

void xrec_init(void)
{
    const char *e = getenv("X360_XREC");

    if (e && atoi(e)) {
        warn_report("X360_XREC: xrec needs an AArch64 host, using TCG");
    }
}
