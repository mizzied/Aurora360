/*
 * Xenos on Direct3D 12: HLSL compilation with DXC (C interface to the C++
 * shim in xenos_d3d12_dxc.cpp; dxcapi.h has no C bindings).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_PPC_XENOS_D3D12_DXC_H
#define HW_PPC_XENOS_D3D12_DXC_H

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Load dxcompiler.dll (and dxil.dll, which signs the output): from
 * X360_DXC_DIR, next to the executable, or from the newest Windows SDK.
 * On failure *err (free()) says why.  The path loaded is in *where.
 */
bool xenos_dxc_init(char *where, size_t where_len, char **err);

/*
 * Compile HLSL source (HLSL 2021) for entry point `entry` and `profile`
 * (e.g. "cs_6_0"), with defines "NAME" or "NAME=VALUE".  Returns the
 * DXIL container (free()) and its size, or NULL with *err (free()) holding
 * the compiler's messages.  Thread-safe.
 */
void *xenos_dxc_compile(const char *src, size_t len, const char *entry,
                        const char *profile, const char *const *defines,
                        unsigned ndefines, size_t *size, char **err);

#ifdef __cplusplus
}
#endif

#endif
