/*
 * Xenos (Xbox 360 GPU) on Direct3D 12 (Windows).
 *
 * The Windows counterpart of xenos_metal.m, behind the same interface
 * (xenos_metal.h).  Like the Metal backend it relies on the GPU seeing
 * guest RAM without a copy: the RAM block (one VirtualAlloc allocation) is
 * opened as a D3D12 heap with ID3D12Device3::OpenExistingHeapFromAddress
 * and a buffer is placed over it, so resolves and memory exports land in
 * guest RAM and the GPU reads what the CPU wrote.  On a discrete GPU that
 * memory is reached over PCIe; a VRAM mirror kept coherent through the
 * dirty log (Xenia's approach) is a later optimisation.
 *
 * Status: device bring-up and the guest RAM mapping, checked by a
 * round-trip self-test.  Draws and resolves are not implemented yet, so
 * the backend never reports itself enabled and the software renderer
 * keeps drawing.  X360_GPU=d3d12 brings it up; X360_GPU=soft (or unset)
 * leaves it off.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#define COBJMACROS
#include <d3d12.h>
#include <dxgi1_6.h>
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "xenos_gpu.h"
#include "xenos_metal.h"
#include "xenos_d3d12_dxc.h"

/* the shared shader library (HLSL port of xenos_common.metal) */
static const char common_hlsl[] = {
#embed "xenos_common.hlsl"
    , 0
};

static struct {
    bool up;                        /* device and guest RAM mapping ready */
    bool on;                        /* drawing through D3D12 */
    ID3D12Device *dev;
    ID3D12CommandQueue *q;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *cl;
    ID3D12Fence *fence;
    HANDLE fence_ev;
    uint64_t fence_val;
    ID3D12Heap *ram_heap;
    ID3D12Resource *ram;            /* guest RAM as a buffer (zero copy) */
    uint8_t *ram_ptr;
    size_t ram_size;
    D3D_FEATURE_LEVEL fl;
    bool rov;
    char name[128];
    /* base compute pipelines (XE_BASE), sharing one root signature */
    ID3D12RootSignature *base_rs;
    ID3D12PipelineState *resolve, *clear, *memwrite;
    char dxc_dir[MAX_PATH];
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
    hr = ID3D12Device_CreateCommandAllocator(d.dev,
                                             D3D12_COMMAND_LIST_TYPE_DIRECT,
                                             &IID_ID3D12CommandAllocator,
                                             (void **)&d.alloc);
    if (D3D_FAIL(hr, "CreateCommandAllocator")) {
        return false;
    }
    hr = ID3D12Device_CreateCommandList(d.dev, 0,
                                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                                        d.alloc, NULL,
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

/* run the recorded command list and wait for it */
static bool submit_wait(void)
{
    ID3D12CommandList *lists[] = { (ID3D12CommandList *)d.cl };
    HRESULT hr = ID3D12GraphicsCommandList_Close(d.cl);

    if (D3D_FAIL(hr, "Close")) {
        return false;
    }
    ID3D12CommandQueue_ExecuteCommandLists(d.q, 1, lists);
    ID3D12CommandQueue_Signal(d.q, d.fence, ++d.fence_val);
    if (ID3D12Fence_GetCompletedValue(d.fence) < d.fence_val) {
        ID3D12Fence_SetEventOnCompletion(d.fence, d.fence_val, d.fence_ev);
        WaitForSingleObject(d.fence_ev, INFINITE);
    }
    return true;
}

static bool begin_list(void)
{
    return !D3D_FAIL(ID3D12CommandAllocator_Reset(d.alloc), "allocator Reset") &&
           !D3D_FAIL(ID3D12GraphicsCommandList_Reset(d.cl, d.alloc, NULL),
                     "list Reset");
}

/* ------------------------------------------------------------------ */
/* guest RAM                                                           */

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
 * Open the guest RAM allocation as a heap and place a buffer over it.
 * The heap spans the whole VirtualAlloc allocation; the RAM block may
 * start inside it.
 */
static bool map_ram(void *ram, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;
    ID3D12Device3 *dev3 = NULL;
    D3D12_HEAP_DESC hd;
    uint64_t off;
    HRESULT hr;

    if (!VirtualQuery(ram, &mbi, sizeof(mbi))) {
        return false;
    }
    off = (uint8_t *)ram - (uint8_t *)mbi.AllocationBase;
    if (off & (D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1)) {
        error_report("xenos-d3d12: guest RAM is not 64 KiB aligned");
        return false;
    }
    hr = ID3D12Device_QueryInterface(d.dev, &IID_ID3D12Device3,
                                     (void **)&dev3);
    if (D3D_FAIL(hr, "ID3D12Device3 (Windows 10 1709 or later)")) {
        return false;
    }
    hr = ID3D12Device3_OpenExistingHeapFromAddress(dev3, mbi.AllocationBase,
                                                  &IID_ID3D12Heap,
                                                  (void **)&d.ram_heap);
    ID3D12Device3_Release(dev3);
    if (D3D_FAIL(hr, "OpenExistingHeapFromAddress")) {
        return false;
    }
    d.ram_heap->lpVtbl->GetDesc(d.ram_heap, &hd);   /* aggregate return */
    if (hd.SizeInBytes < off + size) {
        error_report("xenos-d3d12: guest RAM heap too small (%" PRIu64
                     " < %" PRIu64 ")", (uint64_t)hd.SizeInBytes, off + size);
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
        hr = ID3D12Device_CreatePlacedResource(d.dev, d.ram_heap, off, &rd,
                                               D3D12_RESOURCE_STATE_COMMON,
                                               NULL, &IID_ID3D12Resource,
                                               (void **)&d.ram);
    }
    if (D3D_FAIL(hr, "guest RAM buffer")) {
        return false;
    }
    d.ram_ptr = ram;
    d.ram_size = size;
    return true;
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
    if (!begin_list()) {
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
    if (!submit_wait()) {
        goto restore;
    }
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
/* interface (xenos_metal.h)                                           */

bool xenos_metal_init(XenosGPU *g, void *ram, size_t ram_size)
{
    const char *e = getenv("X360_GPU");

    if (!e || strcmp(e, "d3d12")) {
        return false;               /* opt-in until draws are implemented */
    }
    if (!create_device() || !map_ram(ram, ram_size) || !ram_selftest()) {
        error_report("xenos-d3d12: unavailable, using the software renderer");
        return false;
    }
    d.up = true;
    info_report("xenos-d3d12: %s, feature level %d.%d, ROV %s, guest RAM "
                "mapped zero-copy; drawing still uses the software renderer",
                d.name, d.fl >> 12, (d.fl >> 8) & 0xf, d.rov ? "yes" : "no");
    if (!d.rov) {
        warn_report("xenos-d3d12: no rasterizer ordered views: exact EDRAM "
                    "emulation will not be available on this GPU");
    }
    if (!base_pipelines()) {
        error_report("xenos-d3d12: shader library unavailable");
    }
    return false;                   /* not taking over rendering yet */
}

bool xenos_metal_enabled(void)
{
    return d.on;
}

bool xenos_metal_draw(XenosGPU *g, uint32_t initiator, const uint32_t *imm,
                      unsigned nimm, uint32_t index_base, uint32_t index_info)
{
    return false;                   /* software renderer */
}

void xenos_metal_resolve(XenosGPU *g, int x0, int y0, int x1, int y1)
{
}

void xenos_metal_sync(void)
{
}

void xenos_metal_mig_pre_save(void)
{
}

void xenos_metal_mig_post_load(void)
{
}

void xenos_metal_new_frame(void)
{
}

void xenos_metal_after(void (*fn)(void *), void *opaque)
{
    fn(opaque);                     /* no GPU work outstanding */
}

void xenos_metal_flush(void)
{
}

bool xenos_metal_mem_write(uint32_t addr, uint32_t le_value)
{
    return false;                   /* the caller writes it now */
}

void xenos_metal_stats(char *buf, size_t len)
{
    snprintf(buf, len, "%s", d.up ? "d3d12 up (software draws)" : "");
}

void xenos_metal_counters(uint64_t c[5])
{
    memset(c, 0, 5 * sizeof(*c));
}
