/*
 * Xenos on Direct3D 12: HLSL compilation with DXC.
 *
 * dxcompiler.dll is loaded at run time (no import library, no hard
 * dependency): X360_DXC_DIR, the executable's directory, then the newest
 * Windows 10/11 SDK.  dxil.dll from the same directory is loaded first so
 * the compiler finds it to sign its output.  Kept free of QEMU and GLib
 * headers: plain C++ with a C interface (xenos_d3d12_dxc.h).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include <windows.h>
#include <dxcapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "xenos_d3d12_dxc.h"

static DxcCreateInstanceProc create_instance;

static char *dup_str(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) {
        memcpy(p, s, n);
    }
    return p;
}

/* load dxil.dll then dxcompiler.dll from dir (wide, no trailing slash) */
static bool load_from(const wchar_t *dir)
{
    wchar_t path[MAX_PATH];
    HMODULE m;

    _snwprintf(path, MAX_PATH, L"%ls\\dxil.dll", dir);
    path[MAX_PATH - 1] = 0;
    LoadLibraryW(path);                 /* optional: unsigned DXIL without */
    _snwprintf(path, MAX_PATH, L"%ls\\dxcompiler.dll", dir);
    path[MAX_PATH - 1] = 0;
    m = LoadLibraryW(path);
    if (!m) {
        return false;
    }
    create_instance = (DxcCreateInstanceProc)(void *)
        GetProcAddress(m, "DxcCreateInstance");
    return create_instance != nullptr;
}

/* newest "bin\10.*\x64" of the installed Windows SDK holding dxcompiler.dll */
static bool load_from_sdk(wchar_t *found, size_t found_len)
{
    wchar_t kits[MAX_PATH], root[MAX_PATH];
    wchar_t pattern[MAX_PATH], best[MAX_PATH] = L"", cand[MAX_PATH];
    DWORD size = sizeof(kits);
    WIN32_FIND_DATAW fd;
    HANDLE h;

    /* where the SDK installer put it, with a trailing backslash */
    if (RegGetValueW(HKEY_LOCAL_MACHINE,
                     L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
                     L"KitsRoot10", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY,
                     nullptr, kits, &size) != ERROR_SUCCESS) {
        return false;
    }
    _snwprintf(root, MAX_PATH, L"%lsbin", kits);
    root[MAX_PATH - 1] = 0;
    _snwprintf(pattern, MAX_PATH, L"%ls\\10.*", root);
    pattern[MAX_PATH - 1] = 0;
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            continue;
        }
        _snwprintf(cand, MAX_PATH, L"%ls\\%ls\\x64\\dxcompiler.dll", root,
                   fd.cFileName);
        cand[MAX_PATH - 1] = 0;
        /* version directories sort lexically within one major version */
        if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES &&
            wcscmp(fd.cFileName, best) > 0) {
            wcsncpy(best, fd.cFileName, MAX_PATH - 1);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (!best[0]) {
        return false;
    }
    _snwprintf(found, found_len, L"%ls\\%ls\\x64", root, best);
    found[found_len - 1] = 0;
    return load_from(found);
}

extern "C" bool xenos_dxc_init(char *where, size_t where_len, char **err)
{
    wchar_t dir[MAX_PATH];
    const char *env = getenv("X360_DXC_DIR");
    bool ok = false;

    if (create_instance) {
        return true;
    }
    if (env) {
        MultiByteToWideChar(CP_UTF8, 0, env, -1, dir, MAX_PATH);
        ok = load_from(dir);
    }
    if (!ok && GetModuleFileNameW(nullptr, dir, MAX_PATH)) {
        wchar_t *slash = wcsrchr(dir, L'\\');
        if (slash) {
            *slash = 0;
            ok = load_from(dir);
        }
    }
    if (!ok) {
        ok = load_from_sdk(dir, MAX_PATH);
    }
    if (!ok) {
        *err = dup_str("dxcompiler.dll not found (install the Windows SDK, "
                       "or put dxcompiler.dll and dxil.dll next to the "
                       "executable or in X360_DXC_DIR)");
        return false;
    }
    WideCharToMultiByte(CP_UTF8, 0, dir, -1, where, (int)where_len, nullptr,
                        nullptr);
    return true;
}

static wchar_t *widen(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    wchar_t *w = (wchar_t *)malloc(n * sizeof(wchar_t));
    if (w) {
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    }
    return w;
}

extern "C" void *xenos_dxc_compile(const char *src, size_t len,
                                   const char *entry, const char *profile,
                                   const char *const *defines,
                                   unsigned ndefines, size_t *size, char **err)
{
    IDxcCompiler3 *compiler = nullptr;
    IDxcResult *res = nullptr;
    IDxcBlob *obj = nullptr;
    IDxcBlobUtf8 *msgs = nullptr;
    unsigned nargs = 0, nalloc = 6 + 2 * ndefines;
    LPCWSTR *args = (LPCWSTR *)calloc(nalloc, sizeof(LPCWSTR));
    wchar_t **owned = (wchar_t **)calloc(nalloc, sizeof(wchar_t *));
    DxcBuffer buf = { src, len, DXC_CP_UTF8 };
    HRESULT hr, status = E_FAIL;
    void *out = nullptr;

    *err = nullptr;
    if (!create_instance || !args || !owned) {
        *err = dup_str("DXC not initialised");
        goto done;
    }
    /* one compiler per call: IDxcCompiler3 objects are not thread-safe */
    hr = create_instance(CLSID_DxcCompiler, __uuidof(IDxcCompiler3),
                         (void **)&compiler);
    if (FAILED(hr)) {
        *err = dup_str("DxcCreateInstance(CLSID_DxcCompiler) failed");
        goto done;
    }
    /* -E entry -T profile -HV 2021 (-D define)*: nalloc slots exactly */
    owned[0] = widen(entry);
    owned[1] = widen(profile);
    args[nargs++] = L"-E";
    args[nargs++] = owned[0];
    args[nargs++] = L"-T";
    args[nargs++] = owned[1];
    args[nargs++] = L"-HV";
    args[nargs++] = L"2021";
    for (unsigned i = 0; i < ndefines; i++) {
        owned[2 + i] = widen(defines[i]);
        args[nargs++] = L"-D";
        args[nargs++] = owned[2 + i];
    }
    hr = compiler->Compile(&buf, args, nargs, nullptr, __uuidof(IDxcResult),
                           (void **)&res);
    if (SUCCEEDED(hr)) {
        res->GetStatus(&status);
    }
    if (res && SUCCEEDED(res->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8),
                                        (void **)&msgs, nullptr)) &&
        msgs && msgs->GetStringLength()) {
        *err = dup_str(msgs->GetStringPointer());
    }
    if (FAILED(hr) || FAILED(status)) {
        if (!*err) {
            *err = dup_str("DXC compilation failed");
        }
        goto done;
    }
    if (SUCCEEDED(res->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob),
                                 (void **)&obj, nullptr)) && obj) {
        *size = obj->GetBufferSize();
        out = malloc(*size);
        if (out) {
            memcpy(out, obj->GetBufferPointer(), *size);
        }
    }
    free(*err);                         /* warnings only: drop them */
    *err = out ? nullptr : dup_str("DXC returned no object");
done:
    if (obj) {
        obj->Release();
    }
    if (msgs) {
        msgs->Release();
    }
    if (res) {
        res->Release();
    }
    if (compiler) {
        compiler->Release();
    }
    if (owned) {
        for (unsigned i = 0; i < nargs; i++) {
            free(owned[i]);
        }
    }
    free(owned);
    free(args);
    return out;
}
