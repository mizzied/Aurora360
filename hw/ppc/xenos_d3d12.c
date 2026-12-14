/*
 * Xenos (Xbox 360 GPU) on Direct3D 12 (Windows).
 *
 * The Windows counterpart of xenos_metal.m, behind the same interface
 * (xenos_metal.h).  Like the Metal backend it relies on the GPU seeing
 * guest memory without a copy: guest RAM (one VirtualAlloc allocation)
 * and the EDRAM are opened as D3D12 heaps with
 * ID3D12Device3::OpenExistingHeapFromAddress and buffers are placed over
 * them, so resolves land in guest RAM and the CPU's software renderer and
 * the GPU share one EDRAM.  On a discrete GPU that memory is reached over
 * PCIe; a VRAM mirror kept coherent through the dirty log (Xenia's
 * approach) is a later optimisation.
 *
 * Status: resolves and clears (EDRAM -> guest RAM) run on the GPU, from
 * the HLSL port of the shader library (xenos_common.hlsl); draws still
 * go to the software renderer, which syncs first.  Synchronisation is
 * conservative: anything the guest can observe (CP memory writes,
 * interrupts, software draws) waits for the GPU.  At start a self-test
 * compares GPU resolves with the software resolve on synthetic EDRAM;
 * resolves stay in software if it fails.
 *
 * X360_GPU=d3d12 turns the backend on (X360_GPU=soft or unset: off).
 * X360_D3D12_RESOLVE=0 keeps resolves in software too.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#define COBJMACROS
#include <d3d12.h>
#include <dxgi1_6.h>
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "xenos_gpu.h"
#include "xenos_metal.h"
#include "xenos_d3d12_dxc.h"

/* the shared shader library (HLSL port of xenos_common.metal) */
static const char common_hlsl[] = {
#embed "xenos_common.hlsl"
    , 0
};

/* must match XeResolveArgs in xenos_common.hlsl */
typedef struct XeResolveArgs {
    int32_t x0, y0, x1, y1;
    uint32_t copy, clear_color, clear_depth, pad;
} XeResolveArgs;

/* register snapshot: 0x2000-0x23ff, 0x4000-0x49ff (as xenos_metal.m) */
#define ST_WORDS        (1024 + 0xa00)
#define ST_BYTES        (ST_WORDS * 4)
#define ST_STRIDE       ((ST_BYTES + 255) & ~255u)
#define ST_RING         (32u << 20)
#define NALLOC          4               /* command allocators in rotation */

/* parameters of the base root signature (XE_BASE_RS) */
enum { RP_ARGS, RP_RAM, RP_EDRAM, RP_ST, RP_WRITES, RP_NWRITES };

static struct {
    bool up;                        /* device and guest RAM mapping ready */
    bool on;                        /* resolves through D3D12 */
    QemuRecMutex lock;              /* CP thread vs. vCPU/main thread */
    ID3D12Device *dev;
    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc[NALLOC];
    uint64_t alloc_fence[NALLOC];   /* fence value that frees each one */
    unsigned next_alloc;
    ID3D12GraphicsCommandList *cl;
    bool open;                      /* cl is recording */
    bool pending;                   /* submitted, not waited for */
    ID3D12Fence *fence;
    HANDLE fence_ev;
    uint64_t fence_val;
    ID3D12Heap *ram_heap, *edram_heap;
    ID3D12Resource *ram;            /* guest RAM as a buffer (zero copy) */
    ID3D12Resource *edram;          /* EDRAM, shared with the CPU */
    uint8_t *ram_ptr;
    size_t ram_size;
    /* register snapshots (upload heap, persistently mapped) */
    ID3D12Resource *st;
    uint8_t *st_map;
    uint32_t st_used, last_st;
    bool have_last_st;
    uint32_t last_copy[ST_WORDS];
    D3D_FEATURE_LEVEL fl;
    bool rov;
    char name[128];
    /* base compute pipelines (XE_BASE), sharing one root signature */
    ID3D12RootSignature *base_rs;
    ID3D12PipelineState *resolve, *clear, *memwrite;
    char dxc_dir[MAX_PATH];
    uint64_t n_resolves, n_syncs;
} d;

#define D3D_FAIL(hr, what) \
    (FAILED(hr) ? (error_report("xenos-d3d12: %s failed (0x%08lx)", what, \
                                (unsigned long)(hr)), true) : false)

/* ------------------------------------------------------------------ */
/* device                                                              */

static bool want_adapter(IDXGIAdapter1 *a, DXGI_ADAPTER_DESC1 *desc)
{
    IDXGIAdapter1_GetDesc1(a, desc);
    if ((desc->Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
        !getenv("X360_D3D12_WARP")) {
        return false;               /* WARP only on request (debugging) */
    }
    return SUCCEEDED(D3D12CreateDevice((IUnknown *)a, D3D_FEATURE_LEVEL_11_0,
                                       &IID_ID3D12Device, NULL));
}

/* X360_D3D12_ADAPTER=n picks the n-th adapter, else the fastest */
static IDXGIAdapter1 *pick_adapter(void)
{
    IDXGIFactory6 *f6 = NULL;
    IDXGIFactory1 *f1 = NULL;
    IDXGIAdapter1 *a = NULL;
    DXGI_ADAPTER_DESC1 desc;
    const char *e = getenv("X360_D3D12_ADAPTER");
    int want = e ? atoi(e) : -1;

    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f1))) {
        return NULL;
    }
    if (SUCCEEDED(IDXGIFactory1_QueryInterface(f1, &IID_IDXGIFactory6,
                                               (void **)&f6))) {
        for (UINT i = 0; IDXGIFactory6_EnumAdapterByGpuPreference(
                 f6, i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                 &IID_IDXGIAdapter1, (void **)&a) == S_OK; i++) {
            if ((want < 0 || (int)i == want) && want_adapter(a, &desc)) {
                break;
            }
            IDXGIAdapter1_Release(a);
            a = NULL;
        }
        IDXGIFactory6_Release(f6);
    } else {
        for (UINT i = 0;
             IDXGIFactory1_EnumAdapters1(f1, i, &a) == S_OK; i++) {
            if ((want < 0 || (int)i == want) && want_adapter(a, &desc)) {
                break;
            }
            IDXGIAdapter1_Release(a);
            a = NULL;
        }
    }
    IDXGIFactory1_Release(f1);
    if (a) {
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, d.name,
                            sizeof(d.name), NULL, NULL);
    }
    return a;
}

static bool create_device(void)
{
    static const D3D_FEATURE_LEVEL levels[] = {
        D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
    };
    D3D12_FEATURE_DATA_FEATURE_LEVELS fls = {
        .NumFeatureLevels = ARRAY_SIZE(levels),
        .pFeatureLevelsRequested = levels,
    };
    D3D12_FEATURE_DATA_D3D12_OPTIONS opt = { 0 };
    D3D12_COMMAND_QUEUE_DESC qd = { .Type = D3D12_COMMAND_LIST_TYPE_DIRECT };
    IDXGIAdapter1 *a;
    HRESULT hr;

    if (getenv("X360_D3D12_DEBUG")) {
        ID3D12Debug *dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug,
                                             (void **)&dbg))) {
            ID3D12Debug_EnableDebugLayer(dbg);
            ID3D12Debug_Release(dbg);
        }
    }
    a = pick_adapter();
    if (!a) {
        error_report("xenos-d3d12: no Direct3D 12 adapter");
        return false;
    }
    hr = D3D12CreateDevice((IUnknown *)a, D3D_FEATURE_LEVEL_11_0,
                           &IID_ID3D12Device, (void **)&d.dev);
    IDXGIAdapter1_Release(a);
    if (D3D_FAIL(hr, "D3D12CreateDevice")) {
        return false;
    }
    d.fl = SUCCEEDED(ID3D12Device_CheckFeatureSupport(
               d.dev, D3D12_FEATURE_FEATURE_LEVELS, &fls, sizeof(fls))) ?
           fls.MaxSupportedFeatureLevel : D3D_FEATURE_LEVEL_11_0;
    if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(
            d.dev, D3D12_FEATURE_D3D12_OPTIONS, &opt, sizeof(opt)))) {
        d.rov = opt.ROVsSupported;
    }

    hr = ID3D12Device_CreateCommandQueue(d.dev, &qd, &IID_ID3D12CommandQueue,
                                         (void **)&d.q);
    if (D3D_FAIL(hr, "CreateCommandQueue")) {
        return false;
    }
    for (int i = 0; i < NALLOC; i++) {
        hr = ID3D12Device_CreateCommandAllocator(
                 d.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                 &IID_ID3D12CommandAllocator, (void **)&d.alloc[i]);
        if (D3D_FAIL(hr, "CreateCommandAllocator")) {
            return false;
        }
    }
    hr = ID3D12Device_CreateCommandList(d.dev, 0,
                                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        d.alloc[0], NULL,
                                        &IID_ID3D12GraphicsCommandList,
                                        (void **)&d.cl);
    if (D3D_FAIL(hr, "CreateCommandList")) {
        return false;
    }
    ID3D12GraphicsCommandList_Close(d.cl);
    hr = ID3D12Device_CreateFence(d.dev, 0, D3D12_FENCE_FLAG_NONE,
                                  &IID_ID3D12Fence, (void **)&d.fence);
    if (D3D_FAIL(hr, "CreateFence")) {
        return false;
    }
    d.fence_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    return d.fence_ev != NULL;
}

/* ------------------------------------------------------------------ */
/* command recording and submission                                    */

static void wait_value(uint64_t v)
{
    if (ID3D12Fence_GetCompletedValue(d.fence) < v) {
        ID3D12Fence_SetEventOnCompletion(d.fence, v, d.fence_ev);
        WaitForSingleObject(d.fence_ev, INFINITE);
    }
}

/* start recording (if not already) on the next free allocator */
static bool list_open(void)
{
    unsigned i = d.next_alloc;

    if (d.open) {
        return true;
    }
    wait_value(d.alloc_fence[i]);       /* its last list has run */
    if (D3D_FAIL(ID3D12CommandAllocator_Reset(d.alloc[i]), "allocator Reset") ||
        D3D_FAIL(ID3D12GraphicsCommandList_Reset(d.cl, d.alloc[i], NULL),
                 "list Reset")) {
        return false;
    }
    d.next_alloc = (i + 1) % NALLOC;
    d.alloc_fence[i] = UINT64_MAX;      /* in use until submitted */
    d.open = true;
    return true;
}

/* submit what was recorded, without waiting */
static void submit(void)
{
    ID3D12CommandList *lists[] = { (ID3D12CommandList *)d.cl };
    unsigned i = (d.next_alloc + NALLOC - 1) % NALLOC;

    if (!d.open) {
        return;
    }
    d.open = false;
    if (D3D_FAIL(ID3D12GraphicsCommandList_Close(d.cl), "list Close")) {
        d.alloc_fence[i] = 0;
        return;
    }
    ID3D12CommandQueue_ExecuteCommandLists(d.q, 1, lists);
    ID3D12CommandQueue_Signal(d.q, d.fence, ++d.fence_val);
    d.alloc_fence[i] = d.fence_val;
    d.pending = true;
}

/* everything recorded so far has run; the snapshot ring is free again */
static void wait_idle(void)
{
    submit();
    if (d.pending) {
        wait_value(d.fence_val);
        d.pending = false;
        d.n_syncs++;
    }
    d.st_used = 0;
    d.have_last_st = false;
}

static void uav_barrier(void)
{
    D3D12_RESOURCE_BARRIER b = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
        .UAV.pResource = NULL,          /* all UAV accesses */
    };
    ID3D12GraphicsCommandList_ResourceBarrier(d.cl, 1, &b);
}

/* ------------------------------------------------------------------ */
/* memory                                                              */

static ID3D12Resource *new_buffer(D3D12_HEAP_TYPE type, uint64_t size,
                                  D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES hp = { .Type = type };
    D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
        .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
    };
    ID3D12Resource *r = NULL;

    if (D3D_FAIL(ID3D12Device_CreateCommittedResource(
                     d.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL,
                     &IID_ID3D12Resource, (void **)&r), "buffer")) {
        return NULL;
    }
    return r;
}

/*
 * Open host memory (inside one VirtualAlloc allocation) as a heap and
 * place a UAV-capable buffer over it.  The heap spans the whole
 * allocation; the memory may start inside it at a 64 KiB boundary.
 */
static bool open_host_memory(void *p, size_t size, const char *what,
                             ID3D12Heap **heap, ID3D12Resource **res)
{
    MEMORY_BASIC_INFORMATION mbi;
    ID3D12Device3 *dev3 = NULL;
    D3D12_HEAP_DESC hd;
    uint64_t off;
    HRESULT hr;

    if (!VirtualQuery(p, &mbi, sizeof(mbi))) {
        return false;
    }
    off = (uint8_t *)p - (uint8_t *)mbi.AllocationBase;
    if (off & (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)) {
        error_report("xenos-d3d12: %s is not 64 KiB aligned", what);
        return false;
    }
    hr = ID3D12Device_QueryInterface(d.dev, &IID_ID3D12Device3,
                                     (void **)&dev3);
    if (D3D_FAIL(hr, "ID3D12Device3 (Windows 10 1709 or later)")) {
        return false;
    }
    hr = ID3D12Device3_OpenExistingHeapFromAddress(dev3, mbi.AllocationBase,
                                                  &IID_ID3D12Heap,
                                                  (void **)heap);
    ID3D12Device3_Release(dev3);
    if (D3D_FAIL(hr, "OpenExistingHeapFromAddress")) {
        return false;
    }
    (*heap)->lpVtbl->GetDesc(*heap, &hd);   /* aggregate return */
    if (hd.SizeInBytes < off + size) {
        error_report("xenos-d3d12: %s heap too small (%" PRIu64 " < %"
                     PRIu64 ")", what, (uint64_t)hd.SizeInBytes, off + size);
        return false;
    }
    {
        D3D12_RESOURCE_DESC rd = {
            .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
            .Width = size, .Height = 1, .DepthOrArraySize = 1,
            .MipLevels = 1, .SampleDesc.Count = 1,
            .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            .Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER |
                     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        };
        hr = ID3D12Device_CreatePlacedResource(d.dev, *heap, off, &rd,
                                               D3D12_RESOURCE_STATE_COMMON,
                                               NULL, &IID_ID3D12Resource,
                                               (void **)res);
    }
    return !D3D_FAIL(hr, what);
}

/*
 * Move the EDRAM into GPU-visible host memory: the software renderer
 * keeps using it through g->edram, resolves and clears read and write the
 * same bytes on the GPU.
 */
static bool share_edram(XenosGPU *g)
{
    void *p = VirtualAlloc(NULL, XENOS_EDRAM_SIZE, MEM_COMMIT | MEM_RESERVE,
                           PAGE_READWRITE);

    if (!p) {
        return false;
    }
    if (!open_host_memory(p, XENOS_EDRAM_SIZE, "EDRAM", &d.edram_heap,
                          &d.edram)) {
        VirtualFree(p, 0, MEM_RELEASE);
        return false;
    }
    memcpy(p, g->edram, XENOS_EDRAM_SIZE);
    g_free(g->edram);
    g->edram = p;
    return true;
}

static bool snapshot_ring(void)
{
    D3D12_RANGE none = { 0, 0 };

    d.st = new_buffer(D3D12_HEAP_TYPE_UPLOAD, ST_RING,
                      D3D12_RESOURCE_STATE_GENERIC_READ);
    return d.st && !D3D_FAIL(ID3D12Resource_Map(d.st, 0, &none,
                                                (void **)&d.st_map),
                             "snapshot ring Map");
}

/* register snapshot for the next GPU operation (deduplicated) */
static uint32_t snapshot(XenosGPU *g)
{
    uint32_t off;

    if (d.have_last_st &&
        !memcmp(d.last_copy, &g->regs[0x2000], 1024 * 4) &&
        !memcmp(d.last_copy + 1024, &g->regs[0x4000], 0xa00 * 4)) {
        return d.last_st;
    }
    if (d.st_used + ST_STRIDE > ST_RING) {
        wait_idle();                    /* every snapshot consumed */
    }
    memcpy(d.last_copy, &g->regs[0x2000], 1024 * 4);
    memcpy(d.last_copy + 1024, &g->regs[0x4000], 0xa00 * 4);
    off = d.st_used;
    d.st_used += ST_STRIDE;
    memcpy(d.st_map + off, d.last_copy, ST_BYTES);
    d.last_st = off;
    d.have_last_st = true;
    return off;
}

/*
 * Check that the GPU reads what the CPU wrote to guest RAM and the CPU
 * sees what the GPU wrote, on the last 4 KiB of RAM (saved and restored:
 * no vCPU runs yet).
 */
static bool ram_selftest(void)
{
    enum { N = 4096 };
    uint64_t at = d.ram_size - N;
    uint8_t *p = d.ram_ptr + at, *save = g_malloc(N), *m;
    ID3D12Resource *rb = new_buffer(D3D12_HEAP_TYPE_READBACK, N,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Resource *up = new_buffer(D3D12_HEAP_TYPE_UPLOAD, N,
                                    D3D12_RESOURCE_STATE_GENERIC_READ);
    D3D12_RANGE none = { 0, 0 }, all = { 0, N };
    bool ok = false;

    if (!rb || !up) {
        goto out;
    }
    memcpy(save, p, N);
    for (int i = 0; i < N; i++) {
        p[i] = i * 7 + 1;           /* CPU -> GPU pattern */
    }
    if (SUCCEEDED(ID3D12Resource_Map(up, 0, &none, (void **)&m))) {
        for (int i = 0; i < N; i++) {
            m[i] = i * 13 + 5;      /* GPU -> CPU pattern */
        }
        ID3D12Resource_Unmap(up, 0, &all);
    }
    if (!list_open()) {
        goto restore;
    }
    /*
     * guest RAM -> readback (COMMON promotes to COPY_SOURCE), then
     * upload -> guest RAM: a read state doesn't promote to a write state,
     * so transition explicitly.
     */
    ID3D12GraphicsCommandList_CopyBufferRegion(d.cl, rb, 0, d.ram, at, N);
    {
        D3D12_RESOURCE_BARRIER b = {
            .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {
                .pResource = d.ram,
                .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                .StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE,
                .StateAfter = D3D12_RESOURCE_STATE_COPY_DEST,
            },
        };
        ID3D12GraphicsCommandList_ResourceBarrier(d.cl, 1, &b);
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(d.cl, d.ram, at, up, 0, N);
    wait_idle();
    ok = true;
    if (SUCCEEDED(ID3D12Resource_Map(rb, 0, &all, (void **)&m))) {
        for (int i = 0; i < N && ok; i++) {
            ok = m[i] == (uint8_t)(i * 7 + 1);
        }
        ID3D12Resource_Unmap(rb, 0, &none);
    } else {
        ok = false;
    }
    if (!ok) {
        error_report("xenos-d3d12: GPU does not see CPU writes to guest RAM");
    }
    for (int i = 0; i < N && ok; i++) {
        ok = p[i] == (uint8_t)(i * 13 + 5);
    }
    if (!ok) {
        error_report("xenos-d3d12: CPU does not see GPU writes to guest RAM");
    }
restore:
    memcpy(p, save, N);
out:
    if (rb) {
        ID3D12Resource_Release(rb);
    }
    if (up) {
        ID3D12Resource_Release(up);
    }
    g_free(save);
    return ok;
}

/* ------------------------------------------------------------------ */
/* shaders                                                             */

/* compile an entry point of the shared library; NULL on error (reported) */
static void *compile_hlsl(const char *entry, const char *profile,
                          const char *const *defs, unsigned ndefs,
                          size_t *size)
{
    char *err = NULL;
    void *blob = xenos_dxc_compile(common_hlsl, sizeof(common_hlsl) - 1,
                                   entry, profile, defs, ndefs, size, &err);

    if (!blob) {
        error_report("xenos-d3d12: %s: %s", entry, err ? err : "failed");
    }
    free(err);
    return blob;
}

static ID3D12PipelineState *compute_pso(ID3D12RootSignature *rs,
                                        const void *blob, size_t size,
                                        const char *what)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {
        .pRootSignature = rs,
        .CS = { blob, size },
    };
    ID3D12PipelineState *pso = NULL;

    if (D3D_FAIL(ID3D12Device_CreateComputePipelineState(
                     d.dev, &pd, &IID_ID3D12PipelineState, (void **)&pso),
                 what)) {
        return NULL;
    }
    return pso;
}

/*
 * The base kernels (resolve, clear, memory writes): compiled once at
 * start.  Their root signature is embedded in the library
 * ([RootSignature(XE_BASE_RS)]) and taken from the first blob.
 */
static bool base_pipelines(void)
{
    static const char *const defs[] = { "XE_BASE" };
    static const char *const entries[] = {
        "xe_resolve", "xe_clear", "xe_memwrite",
    };
    ID3D12PipelineState **psos[] = { &d.resolve, &d.clear, &d.memwrite };
    int64_t t0 = get_clock_realtime();
    char *err = NULL;
    bool ok = true;

    if (!xenos_dxc_init(d.dxc_dir, sizeof(d.dxc_dir), &err)) {
        error_report("xenos-d3d12: %s", err ? err : "no DXC");
        free(err);
        return false;
    }
    for (int i = 0; i < ARRAY_SIZE(entries) && ok; i++) {
        size_t size;
        void *blob = compile_hlsl(entries[i], "cs_6_0", defs, 1, &size);

        if (!blob) {
            ok = false;
            break;
        }
        if (!d.base_rs &&
            D3D_FAIL(ID3D12Device_CreateRootSignature(
                         d.dev, 0, blob, size, &IID_ID3D12RootSignature,
                         (void **)&d.base_rs), "base root signature")) {
            ok = false;
        } else {
            *psos[i] = compute_pso(d.base_rs, blob, size, entries[i]);
            ok = *psos[i] != NULL;
        }
        free(blob);
    }
    if (ok) {
        info_report("xenos-d3d12: base pipelines ready (DXC from %s, %" PRId64
                    " ms)", d.dxc_dir, (get_clock_realtime() - t0) / 1000000);
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* resolves                                                            */

/* log2 bytes per element of a resolve destination format (as the HLSL
 * fmt_log_bpb: tex_canon_fmt + tex_log_bpb) */
static unsigned fmt_log_bpb(unsigned fmt)
{
    switch (fmt) {
    case 50: fmt = 6; break;
    case 51: fmt = 18; break;
    case 52: fmt = 19; break;
    case 53: fmt = 20; break;
    case 54: fmt = 7; break;
    case 55: fmt = 16; break;
    case 56: fmt = 17; break;
    case 27: fmt = 30; break;
    case 28: fmt = 31; break;
    case 29: fmt = 32; break;
    }
    switch (fmt) {
    case 0: case 1: case 2: case 8: case 9:
        return 0;
    case 3: case 4: case 5: case 10: case 11: case 13: case 15: case 24:
    case 30:
        return 1;
    case 18: case 26: case 32: case 34: case 37: case 58: case 59: case 60:
        return 3;
    case 19: case 20: case 35: case 38: case 49:
        return 4;
    }
    return 2;
}

/* record a resolve (copy and/or clears) of the rectangle; caller locks */
static void record_resolve(XenosGPU *g, int x0, int y0, int x1, int y1,
                           bool copy, bool cl_color, bool cl_depth)
{
    uint32_t *R = g->regs;
    XeResolveArgs a = { x0, y0, x1, y1, copy, cl_color, cl_depth, 0 };
    uint32_t st = snapshot(g);
    D3D12_GPU_VIRTUAL_ADDRESS stva =
        ID3D12Resource_GetGPUVirtualAddress(d.st) + st;
    ID3D12GraphicsCommandList *cl;

    if (!list_open()) {
        return;
    }
    cl = d.cl;
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, d.base_rs);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, RP_ARGS, 8,
                                                           &a, 0);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
        cl, RP_RAM, ID3D12Resource_GetGPUVirtualAddress(d.ram));
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
        cl, RP_EDRAM, ID3D12Resource_GetGPUVirtualAddress(d.edram));
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, RP_ST,
                                                               stva);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, RP_WRITES,
                                                               stva);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(cl, RP_NWRITES, 0,
                                                          0);
    uav_barrier();                      /* after earlier resolves/clears */
    if (copy) {
        unsigned lb = fmt_log_bpb((R[0x231b] >> 7) & 0x3f);
        unsigned per = lb >= 2 ? 1 : 4 >> lb;      /* pixels per dword */
        unsigned w = (x1 - (x0 & ~(int)(per - 1)) + per - 1) / per;
        uint32_t dp = R[0x231a];
        uint64_t dw = (dp & 0x3fff) ? (dp & 0x3fff) : (uint32_t)x1;
        uint64_t dh = ((dp >> 16) & 0x3fff) ? ((dp >> 16) & 0x3fff)
                                          : (uint32_t)(y1 - (y0 & ~31));

        /* the resolve writes guest RAM behind QEMU's back */
        dw = (dw + 31) & ~31ull;
        dh = (dh + 31) & ~31ull;
        x360_ram_gpu_wrote(R[0x2319] & 0x1fffffff,
                           (uint32_t)MIN((dw * dh) << lb, (uint64_t)64 << 20));
        ID3D12GraphicsCommandList_SetPipelineState(cl, d.resolve);
        ID3D12GraphicsCommandList_Dispatch(cl, DIV_ROUND_UP(w, 8),
                                           DIV_ROUND_UP(y1 - y0, 8), 1);
    }
    if (cl_color || cl_depth) {
        if (copy) {
            uav_barrier();              /* the copy reads what we clear */
        }
        ID3D12GraphicsCommandList_SetPipelineState(cl, d.clear);
        ID3D12GraphicsCommandList_Dispatch(cl, DIV_ROUND_UP(x1 - x0, 8),
                                           DIV_ROUND_UP(y1 - y0, 8), 1);
    }
    d.n_resolves++;
}

/*
 * Compare GPU resolves with the software resolve (xenos_gpu.c) on a
 * synthetic EDRAM: colour 8888 -> 8_8_8_8, 2_10_10_10 -> 2_10_10_10,
 * depth -> 32_FLOAT, and a copy with a colour clear, over an unaligned
 * rectangle.  Registers, the EDRAM and the scratch RAM are restored.
 */
static unsigned selftest_words;         /* non-zero words compared */

static bool resolve_selftest(XenosGPU *g)
{
    static const struct {
        const char *name;
        uint32_t src_fmt, dfmt, src_sel, clear;
    } cases[] = {
        { "8888", 0, 6, 0, 0 },
        { "2_10_10_10", 2, 7, 0, 0 },
        { "depth to 32_FLOAT", 0, 36, 4, 0 },
        { "8888 + colour clear", 0, 6, 0, 1 },
    };
    enum { SCRATCH = 256 * 1024 };
    const int x0 = 8, y0 = 4, x1 = 56, y1 = 30;
    uint32_t *R = g->regs;
    uint32_t dst = d.ram_size - 2 * 1024 * 1024;
    uint8_t *ram = d.ram_ptr + dst;
    uint32_t *save_regs = g_memdup2(&R[0x2000], 1024 * 4);
    uint8_t *save_ram = g_memdup2(ram, SCRATCH);
    uint32_t *save_edram = g_memdup2(g->edram, XENOS_EDRAM_SIZE);
    uint32_t *pattern = g_malloc(XENOS_EDRAM_SIZE);
    uint8_t *ref = g_malloc(SCRATCH);
    uint32_t *ref_edram = g_malloc(XENOS_EDRAM_SIZE);
    uint32_t seed = 0x12345678;
    bool ok = true;

    for (int i = 0; i < XENOS_EDRAM_SIZE / 4; i++) {
        seed = seed * 1664525u + 1013904223u;
        pattern[i] = seed;
    }
    for (int c = 0; c < ARRAY_SIZE(cases) && ok; c++) {
        int bad = 0;

        R[0x2000] = 64;                             /* pitch 64, no MSAA */
        R[0x2001] = cases[c].src_fmt << 16;         /* colour 0 at tile 0 */
        R[0x2002] = 0x100;                          /* depth at tile 256 */
        R[0x2318] = cases[c].src_sel | (cases[c].clear << 8);
        R[0x2319] = dst;
        R[0x231a] = 64 | (32 << 16);                /* dest pitch/height */
        R[0x231b] = 2 | (cases[c].dfmt << 7);       /* 8-in-32 swap */
        R[0x231c] = 0;
        R[0x231d] = 0x12345678;
        R[0x231e] = 0xdeadbeef;
        R[0x231f] = 0xcafef00d;

        /* reference: the software resolve */
        memset(ram, 0, SCRATCH);
        memcpy(g->edram, pattern, XENOS_EDRAM_SIZE);
        xenos_sw_resolve(g, x0, y0, x1, y1);
        memcpy(ref, ram, SCRATCH);
        memcpy(ref_edram, g->edram, XENOS_EDRAM_SIZE);

        /* the GPU */
        memset(ram, 0, SCRATCH);
        memcpy(g->edram, pattern, XENOS_EDRAM_SIZE);
        record_resolve(g, x0, y0, x1, y1, true, cases[c].clear, false);
        wait_idle();
        if (getenv("X360_D3D12_SELFTEST_BREAK")) {
            ((uint32_t *)ram)[64] ^= 1;     /* check that the test can fail */
        }

        int nz = 0;
        for (int i = 0; i < SCRATCH / 4; i++) {
            uint32_t a = bswap32(((uint32_t *)ram)[i]);
            uint32_t b = bswap32(((uint32_t *)ref)[i]);
            /* float results: the GPU's division may differ by an ulp */
            uint32_t tol = cases[c].dfmt == 36 ? 2 : 0;
            nz += b != 0;
            if ((a > b ? a - b : b - a) > tol) {
                if (bad++ < 4) {
                    error_report("xenos-d3d12: resolve self-test %s: word "
                                 "%d: GPU %08x, software %08x",
                                 cases[c].name, i, a, b);
                }
            }
        }
        /* a test that writes nothing would pass vacuously */
        if (nz < (x1 - x0) * (y1 - y0) / 2) {
            error_report("xenos-d3d12: resolve self-test %s: the software "
                         "resolve wrote only %d words", cases[c].name, nz);
            bad++;
        }
        if (cases[c].clear &&
            !memcmp(ref_edram, pattern, XENOS_EDRAM_SIZE)) {
            error_report("xenos-d3d12: resolve self-test %s: the clear "
                         "changed nothing", cases[c].name);
            bad++;
        }
        if (memcmp(g->edram, ref_edram, XENOS_EDRAM_SIZE)) {
            error_report("xenos-d3d12: resolve self-test %s: EDRAM differs "
                         "after the clear", cases[c].name);
            bad++;
        }
        if (bad) {
            error_report("xenos-d3d12: resolve self-test %s: %d "
                         "mismatches", cases[c].name, bad);
            ok = false;
        }
        selftest_words += nz;
    }

    memcpy(&R[0x2000], save_regs, 1024 * 4);
    memcpy(ram, save_ram, SCRATCH);
    memcpy(g->edram, save_edram, XENOS_EDRAM_SIZE);
    d.have_last_st = false;
    g_free(save_regs);
    g_free(save_ram);
    g_free(save_edram);
    g_free(pattern);
    g_free(ref);
    g_free(ref_edram);
    return ok;
}

/* ------------------------------------------------------------------ */
/* interface (xenos_metal.h)                                           */

bool xenos_metal_init(XenosGPU *g, void *ram, size_t ram_size)
{
    const char *e = getenv("X360_GPU");

    if (!e || strcmp(e, "d3d12")) {
        return false;               /* opt-in while draws are in software */
    }
    qemu_rec_mutex_init(&d.lock);
    if (!create_device() ||
        !open_host_memory(ram, ram_size, "guest RAM", &d.ram_heap, &d.ram)) {
        error_report("xenos-d3d12: unavailable, using the software renderer");
        return false;
    }
    d.ram_ptr = ram;
    d.ram_size = ram_size;
    if (!ram_selftest()) {
        error_report("xenos-d3d12: unavailable, using the software renderer");
        return false;
    }
    d.up = true;
    info_report("xenos-d3d12: %s, feature level %d.%d, ROV %s, guest RAM "
                "mapped zero-copy", d.name, d.fl >> 12, (d.fl >> 8) & 0xf,
                d.rov ? "yes" : "no");
    if (!d.rov) {
        warn_report("xenos-d3d12: no rasterizer ordered views: exact EDRAM "
                    "emulation will not be available on this GPU");
    }
    if (!base_pipelines() || !share_edram(g) || !snapshot_ring()) {
        error_report("xenos-d3d12: resolves stay in software");
        return false;
    }
    if (!resolve_selftest(g)) {
        error_report("xenos-d3d12: GPU resolves differ from the software "
                     "ones: resolves stay in software");
        return false;
    }
    e = getenv("X360_D3D12_RESOLVE");
    d.on = !e || atoi(e) != 0;
    info_report("xenos-d3d12: resolve self-test passed (%u words match the "
                "software resolve); resolves %s, draws in software",
                selftest_words,
                d.on ? "on the GPU" : "in software (by request)");
    return d.on;
}

bool xenos_metal_enabled(void)
{
    return d.on;
}

bool xenos_metal_draw(XenosGPU *g, uint32_t initiator, const uint32_t *imm,
                      unsigned nimm, uint32_t index_base, uint32_t index_info)
{
    return false;                   /* software renderer (it syncs first) */
}

void xenos_metal_resolve(XenosGPU *g, int x0, int y0, int x1, int y1)
{
    uint32_t *R = g->regs;
    uint32_t cc = R[0x2318];
    bool copy = ((cc >> 20) & 3) != 3 && R[0x2319];
    bool cl_color = (cc >> 8) & 1, cl_depth = (cc >> 9) & 1;

    if (x1 <= x0 || y1 <= y0 || (!copy && !cl_color && !cl_depth)) {
        return;
    }
    qemu_rec_mutex_lock(&d.lock);
    record_resolve(g, x0, y0, x1, y1, copy, cl_color, cl_depth);
    submit();
    qemu_rec_mutex_unlock(&d.lock);
}

void xenos_metal_sync(void)
{
    if (!d.on) {
        return;
    }
    qemu_rec_mutex_lock(&d.lock);
    wait_idle();
    qemu_rec_mutex_unlock(&d.lock);
}

void xenos_metal_mig_pre_save(void)
{
    xenos_metal_sync();
}

void xenos_metal_mig_post_load(void)
{
    xenos_metal_sync();
}

void xenos_metal_new_frame(void)
{
}

/* conservative for now: the callback runs once the GPU is idle */
void xenos_metal_after(void (*fn)(void *), void *opaque)
{
    xenos_metal_sync();
    fn(opaque);
}

void xenos_metal_flush(void)
{
    if (!d.on) {
        return;
    }
    qemu_rec_mutex_lock(&d.lock);
    submit();
    qemu_rec_mutex_unlock(&d.lock);
}

/* the caller writes it once the GPU work before it has landed */
bool xenos_metal_mem_write(uint32_t addr, uint32_t le_value)
{
    xenos_metal_sync();
    return false;
}

void xenos_metal_stats(char *buf, size_t len)
{
    if (!d.up) {
        buf[0] = 0;
        return;
    }
    snprintf(buf, len, "d3d12: %" PRIu64 " resolves, %" PRIu64 " syncs",
             d.n_resolves, d.n_syncs);
}

void xenos_metal_counters(uint64_t c[5])
{
    memset(c, 0, 5 * sizeof(*c));
}
