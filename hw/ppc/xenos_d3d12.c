/*
 * Xenos (Xbox 360 GPU) on Direct3D 12 (Windows).
 *
 * The Windows counterpart of xenos_metal.m, behind the same interface
 * (xenos_metal.h).  Like the Metal backend it relies on the GPU seeing
 * guest memory without a copy: guest RAM (one VirtualAlloc allocation) is
 * opened as a D3D12 heap with ID3D12Device3::OpenExistingHeapFromAddress
 * and a buffer is placed over it, so resolves land in guest RAM.  On a
 * discrete GPU that memory is reached over PCIe, so the textures pixel
 * shaders read come from a mirror in VRAM, to which the pages they use
 * are copied when the write tracking in xbox360.c says they changed
 * (X360_D3D12_MIRROR=0: read guest RAM directly).  The EDRAM, which every pixel reads and writes, lives in
 * VRAM and is copied to and from g->edram when the CPU needs it (software
 * draws, captures, snapshots); X360_D3D12_EDRAM=host keeps it in host
 * memory too.
 *
 * Status: resolves, clears and draws run on the GPU, from the HLSL port of
 * the shader library (xenos_common.hlsl) and an HLSL dialect of the
 * shader translator; draws it cannot do yet go to the software renderer,
 * which syncs first.  Fences, interrupts and cache flushes the guest asks
 * the command processor for take effect when the GPU has done the work
 * before them, from a thread that follows the D3D12 fence, without
 * holding up the command processor (X360_D3D12_ASYNC=0: wait instead).  At start self-tests compare GPU resolves and draws with the
 * software renderer on synthetic EDRAM; what fails stays in software.
 *
 * X360_GPU=d3d12 turns the backend on (X360_GPU=soft or unset: off).
 * X360_D3D12_DRAW=0 keeps draws in software, X360_D3D12_RESOLVE=0 both.
 * X360_HLSLDUMP=<dir> keeps the translated guest shaders.
 * X360_SHADER_CACHE=<dir> says where compiled shaders and pipelines are
 * kept between runs (default %LOCALAPPDATA%\Aurora360\shaders; 0: off).
 * X360_D3D12_SCALE=2 or 3 renders that many pixels for each of the guest's
 * in both directions (see "internal resolution scale").
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#define COBJMACROS
#include <math.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/timer.h"
#include "qemu/main-loop.h"
#include "qemu/notify.h"
#include "qemu/rcu.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "exec/cpu-common.h"
#include "system/system.h"
#include "xenos_gpu.h"
#include "xenos_metal.h"
#include "xenos_translate.h"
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

/* must match XeDraw in xenos_common.hlsl (13 root constants) */
typedef struct XeDraw {
    uint32_t count, prim, index_mode, index_base, index_endian, index32;
    uint32_t ninterp, vtx_base, stride, rt_w, rt_h, corner_base, hires;
} XeDraw;

/* a draw recorded for the next batch */
typedef struct PendingDraw {
    XeDraw dd;
    uint32_t st_off;                /* its register snapshot */
    unsigned nverts;                /* assembled triangle corners */
    ID3D12PipelineState *vs, *ps;
    D3D12_RECT sc;
    bool mirror;                    /* its textures are in ram_vram */
} PendingDraw;

/* a guest pixel shader: DXIL, and its pipelines by (MSAA, depth clamp) */
typedef struct PsEntry {
    void *blob;                     /* NULL: compile failed */
    size_t size;
    XenosShaderInfo info;
    ID3D12PipelineState *pso[2][2];
} PsEntry;

/* register snapshot: 0x2000-0x23ff, 0x4000-0x49ff (as xenos_metal.m) */
#define ST_WORDS        (1024 + 0xa00)
#define ST_BYTES        (ST_WORDS * 4)
#define ST_STRIDE       ((ST_BYTES + 255) & ~255u)
#define ST_RING         (32u << 20)
#define VTX_RING        (64u << 20)     /* post-VS vertices */
#define IMM_RING        (16u << 20)     /* immediate indices, corner tables */
#define RT_SIZE         8192
#define NALLOC          16              /* command allocators in rotation */

#define MAX_SCALE       3
#define RAM_PAGES       (512u << 8)     /* 4 KiB pages of guest RAM */
#define HI_PT_BASE      0x08000000u     /* XE_PT_BASE in xenos_common.hlsl */
#define HI_POOL_BASE    (HI_PT_BASE + RAM_PAGES)
#define HI_PAGES        (24u << 10)     /* guest pages kept at scale */
#define HI_UPLOAD       (2u << 20)
#define HI_CHUNK        64              /* pages per chunk */
#define SCAN_WAIT_MS    5               /* for the picture, per refresh */

/* parameters of the base root signature (XE_BASE_RS) */
enum { RP_ARGS, RP_RAM, RP_EDRAM, RP_ST, RP_WRITES, RP_NWRITES, RP_VRAM };
/* parameters of the draw root signature (XE_DRAW_RS) */
enum { RD_DRAW, RD_RAM, RD_EDRAM, RD_ST, RD_PV, RD_IMM };
/* something to do once the GPU has passed a fence value */
typedef struct XeAfter {
    uint64_t fence;
    void (*fn)(void *opaque);       /* NULL: a guest memory write */
    void *opaque;
    uint32_t addr, val;
} XeAfter;

/* why a draw went to the software renderer */
enum { SW_PRIM, SW_MEMEXPORT, SW_SHADER, SW_SPACE };

static struct {
    bool up;                        /* device and guest RAM mapping ready */
    bool on;                        /* resolves through D3D12 */
    bool draw_on;                   /* draws through D3D12 */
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
    ID3D12Resource *edram;          /* the EDRAM the GPU works on */
    ID3D12Resource *edram_host;     /* over g->edram */
    ID3D12Resource *edram_vram;     /* NULL: edram is edram_host */
    bool edram_cpu;                 /* g->edram is newer than edram_vram */
    uint64_t n_edram_copies;
    /* the mirror of guest RAM; mir_epoch[page]: when copied, 0 = never */
    ID3D12Resource *ram_vram;
    uint32_t *mir_epoch;
    GArray *mir_copies;             /* uint32_t (page, count) pairs to copy */
    uint64_t mir_bytes;
    D3D12_RESOURCE_STATES ram_state, mir_state;     /* in the open list */
    /* work for the after thread: recorded, then queued by submit() */
    bool async;
    GArray *after;                  /* XeAfter, not submitted yet */
    QemuMutex aq_lock;
    QemuCond aq_cond;
    GQueue aq;                      /* XeAfter *, in order */
    bool aq_busy;
    /* compiled shaders on disk */
    char *cache_dir;                /* NULL: off */
    ID3D12Device1 *dev1;
    ID3D12PipelineLibrary *lib;
    void *lib_data;                 /* must outlive lib */
    bool lib_dirty;
    int64_t lib_stored;             /* when the last pipeline was added */
    Notifier exit;
    uint64_t sync_ns, pso_ns, n_cached;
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
    /* draws: one root signature (XE_DRAW_RS), rings, shader caches */
    ID3D12RootSignature *draw_rs;
    void *asm_blob;                 /* xe_asm_vs, in every draw pipeline */
    size_t asm_size;
    ID3D12Resource *vtx;            /* post-VS vertices (default heap) */
    ID3D12Resource *imm;            /* upload heap, persistently mapped */
    uint8_t *imm_map;
    uint32_t vtx_used, imm_used;
    GHashTable *vs_cache;           /* code hash -> compute pipeline */
    GHashTable *ps_cache;           /* code hash -> PsEntry */
    PendingDraw *pend;
    unsigned npend, cap;
    uint64_t n_resolves, n_syncs, n_draws, n_sw_draws, n_batches;
    uint64_t n_compiles, compile_ns;
    uint64_t sw_why[4];             /* software draws by SW_* */
    /* internal resolution scale, if scale > 1 */
    unsigned scale, ss;             /* sub-pixels per axis, per pixel */
    ID3D12Resource *edram_1x;       /* what the CPU last got or gave */
    ID3D12PipelineState *hi_fill, *ed_down, *ed_up, *scanout;
    uint32_t *hi_pt;                /* the page table as on the GPU */
    uint32_t *hi_epoch;             /* per page: its last resolve */
    uint8_t *hi_count;              /* per chunk: pages at scale */
    uint32_t *hi_seen;              /* per chunk: written epoch checked */
    uint32_t *hi_free, hi_nfree, hi_nslots;
    GArray *hi_maps, *hi_fills;     /* uint32_t (page, count) pairs due */
    ID3D12Resource *hi_up;          /* page table writes (upload heap) */
    uint8_t *hi_up_map;
    uint32_t hi_up_used;
    uint64_t n_hi_mapped, n_hi_dropped, n_hi_resets;
    struct {
        ID3D12CommandAllocator *alloc;
        ID3D12GraphicsCommandList *cl;
        ID3D12Fence *fence;
        HANDLE ev;
        uint64_t fence_val;
        ID3D12Resource *out, *rb;   /* the picture: in VRAM, for the CPU */
        uint8_t *map;
        uint64_t size;
        bool pending;
        struct XeScanKey {
            uint32_t base, pitch, epoch;
            int vx, vy, w, h, out_w, out_h;
        } key, shown;               /* in rb, in the display's surface */
        uint64_t n, wait_ns, copy_ns;
    } scan;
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
    d.ram_state = d.mir_state = D3D12_RESOURCE_STATE_COMMON;
    d.open = true;
    return true;
}

/*
 * Put a buffer in a state in the open list.  Buffers are back in COMMON at
 * the start of every list and are promoted by their first use in it.
 */
static void buffer_state(ID3D12Resource *r, D3D12_RESOURCE_STATES *cur,
                         D3D12_RESOURCE_STATES want)
{
    if (*cur != want && *cur != D3D12_RESOURCE_STATE_COMMON) {
        D3D12_RESOURCE_BARRIER b = {
            .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {
                .pResource = r,
                .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                .StateBefore = *cur, .StateAfter = want,
            },
        };
        ID3D12GraphicsCommandList_ResourceBarrier(d.cl, 1, &b);
    }
    *cur = want;
}

/*
 * What the guest may see of the GPU's progress: memory writes (fences, the
 * read pointer), interrupts and the end of cache flushes.  They are
 * recorded in order, get the fence value of the next submission, and a
 * thread carries them out when the GPU has passed it, so everything the
 * GPU wrote before is in guest RAM by then.
 */
static void after_run(XeAfter *a)
{
    if (a->fn) {
        a->fn(a->opaque);
    } else {
        stl_le_phys(&address_space_memory, a->addr, a->val);
        x360_cp_wake();
    }
    g_free(a);
}

static void *after_thread(void *arg)
{
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);

    rcu_register_thread();
    for (;;) {
        XeAfter *a;

        qemu_mutex_lock(&d.aq_lock);
        d.aq_busy = false;
        qemu_cond_broadcast(&d.aq_cond);
        while (g_queue_is_empty(&d.aq)) {
            qemu_cond_wait(&d.aq_cond, &d.aq_lock);
        }
        a = g_queue_pop_head(&d.aq);
        d.aq_busy = true;
        qemu_mutex_unlock(&d.aq_lock);
        if (ID3D12Fence_GetCompletedValue(d.fence) < a->fence) {
            ID3D12Fence_SetEventOnCompletion(d.fence, a->fence, ev);
            WaitForSingleObject(ev, INFINITE);
        }
        after_run(a);
    }
    return NULL;
}

/* everything queued has been carried out; not with the BQL held */
static void after_drain(void)
{
    if (!d.async || bql_locked()) {
        return;                     /* an interrupt would need the BQL */
    }
    qemu_mutex_lock(&d.aq_lock);
    while (d.aq_busy || !g_queue_is_empty(&d.aq)) {
        qemu_cond_wait(&d.aq_cond, &d.aq_lock);
    }
    qemu_mutex_unlock(&d.aq_lock);
}

/* hand what was recorded to the thread; the GPU will pass fence_val */
static void after_submit(void)
{
    if (!d.after || !d.after->len || d.npend) {
        return;                     /* (not before the draws it follows) */
    }
    qemu_mutex_lock(&d.aq_lock);
    for (unsigned i = 0; i < d.after->len; i++) {
        XeAfter *a = g_memdup2(&g_array_index(d.after, XeAfter, i), sizeof(*a));
        a->fence = d.fence_val;
        g_queue_push_tail(&d.aq, a);
    }
    qemu_cond_broadcast(&d.aq_cond);
    qemu_mutex_unlock(&d.aq_lock);
    g_array_set_size(d.after, 0);
}

/* submit what was recorded, without waiting */
static void submit(void)
{
    ID3D12CommandList *lists[] = { (ID3D12CommandList *)d.cl };
    unsigned i = (d.next_alloc + NALLOC - 1) % NALLOC;

    if (!d.open) {
        after_submit();             /* due when the last list is done */
        return;
    }
    d.open = false;
    if (D3D_FAIL(ID3D12GraphicsCommandList_Close(d.cl), "list Close")) {
        d.alloc_fence[i] = 0;
        after_submit();
        return;
    }
    ID3D12CommandQueue_ExecuteCommandLists(d.q, 1, lists);
    ID3D12CommandQueue_Signal(d.q, d.fence, ++d.fence_val);
    d.alloc_fence[i] = d.fence_val;
    d.pending = true;
    after_submit();
}

static void flush_draws(void);

/* everything recorded so far has run; the rings are free again */
static void wait_idle(void)
{
    flush_draws();
    submit();
    if (d.pending) {
        int64_t t0 = get_clock();
        wait_value(d.fence_val);
        d.pending = false;
        d.n_syncs++;
        d.sync_ns += get_clock() - t0;
    }
    d.st_used = 0;
    d.have_last_st = false;
    d.vtx_used = d.imm_used = 0;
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

static ID3D12Resource *new_vram_buffer(uint64_t size, const char *what)
{
    D3D12_HEAP_PROPERTIES hp = { .Type = D3D12_HEAP_TYPE_DEFAULT };
    D3D12_RESOURCE_DESC rd = {
        .Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
        .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1,
        .SampleDesc.Count = 1, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
    };
    ID3D12Resource *r = NULL;

    if (D3D_FAIL(ID3D12Device_CreateCommittedResource(
                     d.dev, &hp, D3D12_HEAP_FLAG_NONE, &rd,
                     D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource,
                     (void **)&r), what)) {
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

/* ------------------------------------------------------------------ */
/* the mirror of guest RAM in VRAM                                     */

static void mirror_init(void)
{
    const char *e = getenv("X360_D3D12_MIRROR");

    if ((e && !atoi(e)) || !x360_ram_tracks_cpu()) {
        return;
    }
    d.hi_nslots = d.scale > 1 ? HI_PAGES : 0;
    do {
        uint64_t size = d.ram_size;

        if (d.hi_nslots) {          /* + page table and pages at scale */
            size = ((uint64_t)HI_POOL_BASE + d.hi_nslots * 1024ull * d.ss) * 4;
        }
        d.ram_vram = new_vram_buffer(size, "guest RAM mirror");
        d.hi_nslots /= d.ram_vram ? 1 : 2;      /* less, if that is too much */
    } while (!d.ram_vram && d.hi_nslots >= HI_PAGES / 4);
    if (!d.ram_vram) {
        return;
    }
    d.mir_epoch = g_new0(uint32_t, d.ram_size >> 12);
    d.mir_copies = g_array_new(false, false, 2 * sizeof(uint32_t));
}

/* add a page to a list of (page, count) runs */
static void run_add(GArray *a, uint32_t p)
{
    uint32_t run[2] = { p, 1 };
    uint32_t *last = a->len ? &g_array_index(a, uint32_t, (a->len - 1) * 2)
                            : NULL;

    if (last && last[0] + last[1] == p) {
        last[1]++;
    } else {
        g_array_append_val(a, run);
    }
}

/*
 * Make [addr, addr + len) current in the mirror for the next batch: list
 * the pages written since they were last copied.  As with the texture
 * cache on Metal, what counts as written is what the GPU wrote, the ranges
 * the guest made coherent, and the CPU's writes as of the last frame.
 */
static bool mirror_range(uint32_t addr, uint64_t len)
{
    uint32_t now = x360_ram_epoch_now(), newest, p1;

    if (!len || len > 64u << 20 || addr + len > d.ram_size) {
        return false;
    }
    newest = x360_ram_written_epoch(addr, len);
    p1 = (addr + len - 1) >> 12;
    for (uint32_t p = addr >> 12; p <= p1; p++) {
        uint32_t have = d.mir_epoch[p];

        if (d.hi_pt && d.hi_pt[p]) {
            continue;               /* it is read at scale */
        }
        if (have && (have >= newest ||
                     x360_ram_written_epoch(p << 12, 4096) <= have)) {
            continue;
        }
        d.mir_epoch[p] = now;
        run_add(d.mir_copies, p);
    }
    return true;
}

/* bytes of guest memory a texture's base level covers (as xenos_metal.m) */
static uint64_t tex_src_bytes(const uint32_t *f)
{
    unsigned fmt = f[1] & 0x3f, dim = (f[5] >> 9) & 3, lb = 2;
    bool block = false;
    uint64_t w, h, n = 1, pitch = ((f[0] >> 22) & 0x1ff) * 32;

    if (dim == 2) {
        w = (f[2] & 0x7ff) + 1;
        h = ((f[2] >> 11) & 0x7ff) + 1;
        n = (((f[2] >> 22) & 0x3ff) + 1 + 3) & ~3ull;
    } else {
        w = (f[2] & 0x1fff) + 1;
        h = ((f[2] >> 13) & 0x1fff) + 1;
    }
    switch (fmt) {
    case 18: case 51: case 58: case 59: case 60: block = true; lb = 3; break;
    case 19: case 20: case 49: case 52: case 53: block = true; lb = 4; break;
    case 0: case 1: case 2: case 8: case 9: lb = 0; break;
    case 3: case 4: case 5: case 10: case 11: case 13: case 15: case 24:
    case 27: case 30: lb = 1; break;
    case 26: case 29: case 32: case 34: case 37: lb = 3; break;
    case 35: case 38: lb = 4; break;
    case 57: case 61: case 62: case 63: return 0;       /* not known */
    }
    w = MAX(w, pitch);
    if (block) {
        w = (w + 3) / 4;
        h = (h + 3) / 4;
    }
    w = (w + 31) & ~31ull;
    h = (h + 31) & ~31ull;
    if (dim == 3) {
        return ((((w * h) << lb) + 4095) & ~4095ull) * 6;
    }
    return (w * h * n) << lb;
}

static bool hi_range(uint32_t addr, uint64_t len);

/*
 * Can the pixel shader read everything it fetches from the mirror?  Then
 * hires gets a bit for each texture that has pages at scale.
 */
static bool mirror_textures(const uint32_t *R, const XenosShaderInfo *info,
                            uint32_t *hires)
{
    bool ok = d.ram_vram && !info->vfetch;

    *hires = 0;
    for (uint32_t m = info->tex_mask; m && ok; m &= m - 1) {
        const uint32_t *f = &R[0x4800 + ctz32(m) * 6];
        uint32_t addr = f[1] & 0x1ffff000;
        uint64_t len = tex_src_bytes(f);

        if (hi_range(addr, len)) {
            *hires |= m & -m;
        }
        ok = mirror_range(addr, len);
    }
    if (!ok) {
        *hires = 0;                 /* guest RAM has no pages at scale */
    }
    return ok;
}

/* record the copies; the list is open */
static void mirror_copy(void)
{
    if (!d.ram_vram || !d.mir_copies->len) {
        return;
    }
    uav_barrier();                  /* after the resolves that wrote them */
    buffer_state(d.ram, &d.ram_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    buffer_state(d.ram_vram, &d.mir_state, D3D12_RESOURCE_STATE_COPY_DEST);
    for (unsigned i = 0; i < d.mir_copies->len; i++) {
        uint32_t *r = &g_array_index(d.mir_copies, uint32_t, i * 2);
        uint64_t at = (uint64_t)r[0] << 12, n = (uint64_t)r[1] << 12;

        ID3D12GraphicsCommandList_CopyBufferRegion(d.cl, d.ram_vram, at,
                                                   d.ram, at, n);
        d.mir_bytes += n;
    }
    g_array_set_size(d.mir_copies, 0);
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
                          &d.edram_host)) {
        VirtualFree(p, 0, MEM_RELEASE);
        return false;
    }
    memcpy(p, g->edram, XENOS_EDRAM_SIZE);
    g_free(g->edram);
    g->edram = p;
    return true;
}

/* the EDRAM the GPU works on: in VRAM, or host memory if asked for */
static void gpu_edram(void)
{
    const char *e = getenv("X360_D3D12_EDRAM");

    d.edram = d.edram_host;
    if (!e || strcmp(e, "host")) {
        d.edram_vram = new_vram_buffer((uint64_t)XENOS_EDRAM_SIZE * d.ss,
                                       "EDRAM in VRAM");
    }
    if (d.edram_vram) {
        d.edram = d.edram_vram;
        d.edram_cpu = true;
    }
}

/*
 * The EDRAM has one owner at a time: the GPU's copy (edram_vram) or
 * g->edram.  Copies get a command list of their own, so the buffers start
 * in the COMMON state and are promoted.
 */
static bool edram_copy(ID3D12Resource *to, ID3D12Resource *from)
{
    submit();
    if (!list_open()) {
        return false;
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(d.cl, to, 0, from, 0,
                                               XENOS_EDRAM_SIZE);
    submit();
    d.n_edram_copies++;
    return true;
}

/* ------------------------------------------------------------------ */
/* internal resolution scale                                           */

/*
 * X360_D3D12_SCALE=n renders n x n sub-pixels for every pixel the guest
 * asks for.  The viewport and the scissor are that much larger, and the
 * EDRAM and the memory resolves write are kept as n * n interleaved planes
 * (see XE_SCALE in xenos_common.hlsl), so that all of the guest's own
 * address arithmetic stays as it is.
 *
 * Guest RAM keeps getting what the guest expects, one plane of every
 * resolve.  All planes go to a pool in VRAM, in units of guest pages, which
 * a page table leads to: shaders read a page from there if it has an entry
 * and from the mirror of guest RAM otherwise, so a surface may be in both.
 * A page leaves the pool when something other than a resolve changes it:
 * the write tracking in xbox360.c tells those writes from the coherency
 * requests that the guest makes after every resolve.
 *
 * The CPU (the software renderer, captures, snapshots) gets one plane of
 * the EDRAM too; of what comes back, only the samples it changed replace
 * the planes.
 */

/* bind what the base kernels (XE_BASE_RS) use */
static void base_bind(ID3D12GraphicsCommandList *cl, uint32_t st,
                      const XeResolveArgs *a, ID3D12Resource *u0,
                      ID3D12Resource *u1, ID3D12Resource *u2)
{
    D3D12_GPU_VIRTUAL_ADDRESS stva =
        ID3D12Resource_GetGPUVirtualAddress(d.st) + st;

    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, d.base_rs);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(cl, RP_ARGS, 8,
                                                           a, 0);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
        cl, RP_RAM, ID3D12Resource_GetGPUVirtualAddress(u0));
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
        cl, RP_EDRAM, ID3D12Resource_GetGPUVirtualAddress(u1));
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, RP_ST,
                                                               stva);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, RP_WRITES,
                                                               stva);
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstant(cl, RP_NWRITES, 0,
                                                          0);
    if (d.scale > 1) {
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(
            cl, RP_VRAM, ID3D12Resource_GetGPUVirtualAddress(u2));
    }
}

/* copy between the planes of the EDRAM and edram_1x / g->edram */
static void hi_edram(ID3D12PipelineState *pso)
{
    XeResolveArgs a = { 0 };

    submit();
    if (!list_open()) {
        return;
    }
    base_bind(d.cl, 0, &a, d.edram_1x, d.edram_vram, d.edram_host);
    ID3D12GraphicsCommandList_SetPipelineState(d.cl, pso);
    ID3D12GraphicsCommandList_Dispatch(d.cl, XENOS_EDRAM_SIZE / 4 / 64, 1, 1);
    submit();
}

/* take a page out of the pool: it is read at 1x from now on */
static void hi_drop(uint32_t p)
{
    uint32_t now = x360_ram_epoch_now();

    d.hi_free[d.hi_nfree++] = (d.hi_pt[p] - HI_POOL_BASE) / (1024 * d.ss);
    d.hi_pt[p] = 0;
    d.hi_count[p / HI_CHUNK]--;
    run_add(d.hi_maps, p);
    d.n_hi_dropped++;
    /* draws of this batch may have counted on it: the mirror takes over */
    if (!d.mir_epoch[p] ||
        x360_ram_written_epoch(p << 12, 4096) > d.mir_epoch[p]) {
        d.mir_epoch[p] = now;
        run_add(d.mir_copies, p);
    }
}

static void hi_reset(void)
{
    for (uint32_t p = 0; d.hi_pt && p < RAM_PAGES; p++) {
        if (d.hi_pt[p]) {
            hi_drop(p);
        }
    }
}

/*
 * Is any page of [addr, addr + len) at scale?  Pages that were changed
 * since their resolve are dropped first.
 */
static bool hi_range(uint32_t addr, uint64_t len)
{
    uint32_t p0 = addr >> 12, p1;
    bool any = false;

    if (!d.hi_pt || !len || addr + len > d.ram_size) {
        return false;
    }
    p1 = (addr + len - 1) >> 12;
    for (uint32_t c = p0 / HI_CHUNK; c <= p1 / HI_CHUNK; c++) {
        uint32_t a = c * HI_CHUNK, b = a + HI_CHUNK - 1, e;

        if (!d.hi_count[c]) {
            continue;
        }
        e = x360_ram_written_epoch(a << 12, HI_CHUNK << 12);
        if (e > d.hi_seen[c]) {
            for (uint32_t p = a; p <= b; p++) {
                uint32_t at = p << 12, have = d.hi_epoch[p];

                /*
                 * The CPU's writes are only folded into the epochs once per
                 * frame: after a coherency request, ask for them now.
                 */
                if (d.hi_pt[p] && (x360_ram_changed_epoch(at) > have ||
                                   (x360_ram_written_epoch(at, 4096) > have &&
                                    x360_ram_cpu_dirty(at)))) {
                    hi_drop(p);
                }
            }
            d.hi_seen[c] = e;
        }
        for (uint32_t p = MAX(a, p0); p <= MIN(b, p1) && !any; p++) {
            any = d.hi_pt[p] != 0;
        }
    }
    return any;
}

/* record the writes to the page table that are due; the list is open */
static void hi_table(void)
{
    uint32_t n = 0;

    if (!d.hi_maps || !d.hi_maps->len) {
        return;
    }
    for (unsigned i = 0; i < d.hi_maps->len; i++) {
        n += g_array_index(d.hi_maps, uint32_t, i * 2 + 1) * 4;
    }
    if (n > HI_UPLOAD) {            /* (listed over and over) */
        uint32_t all[2] = { 0, RAM_PAGES };
        g_array_set_size(d.hi_maps, 0);
        g_array_append_val(d.hi_maps, all);
        n = RAM_PAGES * 4;
    }
    if (d.hi_up_used + n > HI_UPLOAD) {
        submit();
        wait_value(d.fence_val);    /* the GPU has read it all */
        d.hi_up_used = 0;
        if (!list_open()) {
            return;
        }
    }
    uav_barrier();
    buffer_state(d.ram_vram, &d.mir_state, D3D12_RESOURCE_STATE_COPY_DEST);
    for (unsigned i = 0; i < d.hi_maps->len; i++) {
        uint32_t *r = &g_array_index(d.hi_maps, uint32_t, i * 2);

        memcpy(d.hi_up_map + d.hi_up_used, &d.hi_pt[r[0]], r[1] * 4);
        ID3D12GraphicsCommandList_CopyBufferRegion(
            d.cl, d.ram_vram, ((uint64_t)HI_PT_BASE + r[0]) * 4, d.hi_up,
            d.hi_up_used, r[1] * 4);
        d.hi_up_used += r[1] * 4;
    }
    g_array_set_size(d.hi_maps, 0);
}

/*
 * Give the pages a resolve is about to write a place in the pool.  Pages
 * it writes only in part get the rest from guest RAM first (hi_fills).
 * Tiled surfaces keep 32x32 pixels in (1 << (lb - 2)) pages, or several of
 * those tiles in one page if a pixel is less than 32 bits.
 */
static void hi_map_resolve(const uint32_t *R, int x0, int y0, int x1, int y1,
                           unsigned lb, uint64_t len)
{
    uint32_t base = R[0x2319] & 0x1fffffff, now;
    int pitch = R[0x231a] & 0x3fff, height = (R[0x231a] >> 16) & 0x3fff;
    int tiles_x = pitch ? (pitch + 31) / 32 : 1;
    int dx0 = x0 & 31, dx1 = x1 - (x0 & ~31);
    int dy0 = y0 & 31, dy1 = y1 - (y0 & ~31);
    uint32_t size = 1u << (10 + lb), need = 0;

    hi_range(base, len);            /* drop what the CPU changed */
    now = x360_ram_epoch_now();
    dx1 = pitch ? MIN(dx1, pitch) : dx1;
    dy1 = height ? MIN(dy1, height) : dy1;
    for (int pass = 0; pass < 2; pass++) {
        for (int ty = dy0 / 32; ty * 32 < dy1; ty++) {
            for (int tx = dx0 / 32; tx * 32 < dx1; tx++) {
                uint64_t off = (uint64_t)(ty * tiles_x + tx) * size;
                uint64_t a = base + (off & ~4095ull);
                uint64_t b = base + ((off + size - 1) | 4095);
                bool all = lb >= 2 && !(base & 4095) &&
                           tx * 32 >= dx0 && tx * 32 + 32 <= dx1 &&
                           ty * 32 >= dy0 && ty * 32 + 32 <= dy1;

                for (uint32_t p = a >> 12; p <= b >> 12 && p < RAM_PAGES;
                     p++) {
                    uint32_t slot;

                    if (!pass) {
                        need += !d.hi_pt[p];
                        continue;
                    }
                    d.hi_epoch[p] = now;
                    if (d.hi_pt[p]) {
                        continue;
                    }
                    slot = d.hi_free[--d.hi_nfree];
                    d.hi_pt[p] = HI_POOL_BASE + slot * 1024 * d.ss;
                    d.hi_count[p / HI_CHUNK]++;
                    run_add(d.hi_maps, p);
                    d.n_hi_mapped++;
                    if (!all) {
                        run_add(d.hi_fills, p);
                    }
                }
            }
        }
        if (!pass && need > d.hi_nfree) {
            hi_reset();             /* start over, at 1x */
            d.n_hi_resets++;
            need = (uint32_t)MIN(len >> 12, (uint64_t)RAM_PAGES) + 2;
            if (need * (lb < 2 ? 4 : 1) > d.hi_nfree) {
                return;             /* larger than the pool */
            }
        }
    }
}

/* bind, and carry out hi_fills; the list is open */
static void hi_fill(uint32_t st)
{
    for (unsigned i = 0; i < d.hi_fills->len; i++) {
        uint32_t *r = &g_array_index(d.hi_fills, uint32_t, i * 2);
        XeResolveArgs a = { .x0 = r[0] };

        base_bind(d.cl, st, &a, d.ram, d.edram, d.ram_vram);
        ID3D12GraphicsCommandList_SetPipelineState(d.cl, d.hi_fill);
        ID3D12GraphicsCommandList_Dispatch(d.cl, 1024 / 64, r[1], 1);
    }
    if (d.hi_fills->len) {
        uav_barrier();
        g_array_set_size(d.hi_fills, 0);
    }
}

/* everything a scale needs besides the larger mirror and EDRAM */
static bool hi_init(void)
{
    D3D12_RANGE none = { 0, 0 };

    if (d.scale == 1) {
        return true;
    }
    if (!d.ram_vram || !d.edram_vram ||
        d.ram_size != (uint64_t)RAM_PAGES << 12) {
        return false;
    }
    d.edram_1x = new_vram_buffer(XENOS_EDRAM_SIZE, "1x EDRAM");
    d.hi_up = new_buffer(D3D12_HEAP_TYPE_UPLOAD, HI_UPLOAD,
                         D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!d.edram_1x || !d.hi_up ||
        D3D_FAIL(ID3D12Resource_Map(d.hi_up, 0, &none, (void **)&d.hi_up_map),
                 "page table upload Map")) {
        return false;
    }
    d.hi_up_used = 0;
    d.hi_pt = g_new0(uint32_t, RAM_PAGES);      /* (VRAM starts as zeros) */
    d.hi_epoch = g_new0(uint32_t, RAM_PAGES);
    d.hi_count = g_new0(uint8_t, RAM_PAGES / HI_CHUNK);
    d.hi_seen = g_new0(uint32_t, RAM_PAGES / HI_CHUNK);
    d.hi_free = g_new(uint32_t, d.hi_nslots);
    d.hi_nfree = d.hi_nslots;
    for (uint32_t i = 0; i < d.hi_nslots; i++) {
        d.hi_free[i] = d.hi_nslots - 1 - i;
    }
    d.hi_maps = g_array_new(false, false, 2 * sizeof(uint32_t));
    d.hi_fills = g_array_new(false, false, 2 * sizeof(uint32_t));
    return true;
}

/* before recording GPU work that uses the EDRAM */
static void edram_to_gpu(void)
{
    if (d.edram_vram && d.edram_cpu) {
        if (d.scale > 1) {
            hi_edram(d.ed_up);
        } else {
            edram_copy(d.edram_vram, d.edram_host);
        }
        d.edram_cpu = false;
    }
}

/* make g->edram current; write: the CPU is going to change it */
static void edram_to_cpu(bool write)
{
    wait_idle();
    if (d.edram_vram && !d.edram_cpu) {
        if (d.scale > 1) {
            hi_edram(d.ed_down);
        }
        if (edram_copy(d.edram_host, d.scale > 1 ? d.edram_1x : d.edram_vram)) {
            wait_idle();
        }
        d.edram_cpu = write;
    }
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

/* ------------------------------------------------------------------ */
/* compiled shaders on disk                                            */

/* X360_SHADER_CACHE, or %LOCALAPPDATA%\Aurora360\shaders */
static void cache_init(void)
{
    const char *e = g_getenv("X360_SHADER_CACHE");
    const char *local = g_getenv("LOCALAPPDATA");
    char *dir = NULL;

    if (e && *e) {
        dir = strcmp(e, "0") ? g_strdup(e) : NULL;
    } else if (local && *local) {
        dir = g_build_filename(local, "Aurora360", "shaders", NULL);
    }
    if (dir && g_mkdir_with_parents(dir, 0700) < 0) {
        g_clear_pointer(&dir, g_free);
    }
    d.cache_dir = dir;
}

/*
 * xenos_dxc_compile through the disk cache: a DXIL container per source,
 * entry point, profile, defines and DXC, named after their hash.
 */
static void *cached_compile(const char *src, size_t len, const char *entry,
                            const char *profile, const char *const *defs,
                            unsigned ndefs, size_t *size, char **err)
{
    g_autofree char *path = NULL;
    gchar *data = NULL;
    gsize n = 0;
    void *blob;

    if (d.cache_dir) {
        GChecksum *c = g_checksum_new(G_CHECKSUM_SHA1);
        g_autofree char *name = NULL;

        g_checksum_update(c, (const guchar *)d.dxc_dir, strlen(d.dxc_dir) + 1);
        g_checksum_update(c, (const guchar *)entry, strlen(entry) + 1);
        g_checksum_update(c, (const guchar *)profile, strlen(profile) + 1);
        for (unsigned i = 0; i < ndefs; i++) {
            g_checksum_update(c, (const guchar *)defs[i], strlen(defs[i]) + 1);
        }
        g_checksum_update(c, (const guchar *)src, len);
        name = g_strconcat(g_checksum_get_string(c), ".dxil", NULL);
        path = g_build_filename(d.cache_dir, name, NULL);
        g_checksum_free(c);
        /* a DXBC container: its size is at offset 24 */
        if (g_file_get_contents(path, &data, &n, NULL)) {
            if (n > 32 && !memcmp(data, "DXBC", 4) && ldl_le_p(data + 24) == n) {
                blob = malloc(n);
                memcpy(blob, data, n);
                g_free(data);
                *size = n;
                d.n_cached++;
                return blob;
            }
            g_free(data);
        }
    }
    blob = xenos_dxc_compile(src, len, entry, profile, defs, ndefs, size, err);
    if (blob && path) {
        g_file_set_contents(path, blob, *size, NULL);
    }
    return blob;
}

/*
 * The driver's part of the work: a D3D12 pipeline library.  The runtime
 * refuses one made by another driver or GPU; then a new one is started.
 */
static void lib_init(void)
{
    g_autofree char *path = NULL;
    gchar *data = NULL;
    gsize n = 0;

    if (!d.cache_dir ||
        FAILED(ID3D12Device_QueryInterface(d.dev, &IID_ID3D12Device1,
                                           (void **)&d.dev1))) {
        return;
    }
    path = g_build_filename(d.cache_dir, "pipelines.bin", NULL);
    if (g_file_get_contents(path, &data, &n, NULL) &&
        SUCCEEDED(ID3D12Device1_CreatePipelineLibrary(
                      d.dev1, data, n, &IID_ID3D12PipelineLibrary,
                      (void **)&d.lib))) {
        d.lib_data = data;
        return;
    }
    g_free(data);
    d.lib = NULL;
    if (FAILED(ID3D12Device1_CreatePipelineLibrary(
                   d.dev1, NULL, 0, &IID_ID3D12PipelineLibrary,
                   (void **)&d.lib))) {
        d.lib = NULL;
    }
}

static void lib_save(void)
{
    g_autofree char *path = NULL;
    g_autofree void *buf = NULL;
    size_t n;

    if (!d.lib || !d.lib_dirty) {
        return;
    }
    d.lib_dirty = false;
    n = ID3D12PipelineLibrary_GetSerializedSize(d.lib);
    buf = g_malloc(n);
    if (SUCCEEDED(ID3D12PipelineLibrary_Serialize(d.lib, buf, n))) {
        path = g_build_filename(d.cache_dir, "pipelines.bin", NULL);
        g_file_set_contents(path, buf, n, NULL);
    }
}

static void lib_exit(Notifier *n, void *data)
{
    qemu_rec_mutex_lock(&d.lock);
    lib_save();
    qemu_rec_mutex_unlock(&d.lock);
}

/* a pipeline's name: the hash of its shaders, and what else varies */
static void lib_name(wchar_t out[48], const void *a, size_t alen,
                     const void *b, size_t blen, unsigned variant)
{
    GChecksum *c = g_checksum_new(G_CHECKSUM_SHA1);
    const char *s;
    int i;

    g_checksum_update(c, a, alen);
    g_checksum_update(c, b, blen);
    s = g_checksum_get_string(c);
    for (i = 0; s[i]; i++) {
        out[i] = s[i];
    }
    out[i++] = L'-';
    out[i++] = L'0' + variant;
    out[i] = 0;
    g_checksum_free(c);
}

static void lib_store(const wchar_t *name, ID3D12PipelineState *pso)
{
    if (d.lib &&
        SUCCEEDED(ID3D12PipelineLibrary_StorePipeline(d.lib, name, pso))) {
        d.lib_dirty = true;
        d.lib_stored = get_clock();
    }
}

/* the scale's define, if any, as defs[nd]; returns the new count */
static unsigned scale_def(const char **defs, unsigned nd)
{
    static const char *const s[MAX_SCALE + 1] = {
        NULL, NULL, "XE_SCALE=2", "XE_SCALE=3",
    };

    if (s[d.scale]) {
        defs[nd++] = s[d.scale];
    }
    return nd;
}

/* compile an entry point of the shared library; NULL on error (reported) */
static void *compile_hlsl(const char *entry, const char *profile,
                          const char *const *defs, unsigned ndefs,
                          size_t *size)
{
    char *err = NULL;
    void *blob = cached_compile(common_hlsl, sizeof(common_hlsl) - 1,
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
    int64_t t0 = get_clock();
    wchar_t name[48];

    lib_name(name, blob, size, "", 0, 0);
    if (!d.lib || FAILED(ID3D12PipelineLibrary_LoadComputePipeline(
                             d.lib, name, &pd, &IID_ID3D12PipelineState,
                             (void **)&pso))) {
        pso = NULL;
        if (D3D_FAIL(ID3D12Device_CreateComputePipelineState(
                         d.dev, &pd, &IID_ID3D12PipelineState, (void **)&pso),
                     what)) {
            return NULL;
        }
        lib_store(name, pso);
    }
    d.pso_ns += get_clock() - t0;
    return pso;
}

/*
 * The base kernels (resolve, clear, memory writes): compiled once at
 * start.  Their root signature is embedded in the library
 * ([RootSignature(XE_BASE_RS)]) and taken from the first blob.
 */
static bool base_pipelines(void)
{
    const char *defs[2] = { "XE_BASE" };
    unsigned nd = scale_def(defs, 1);
    static const char *const entries[] = {
        "xe_resolve", "xe_clear", "xe_memwrite",
        "xe_hi_fill", "xe_ed_down", "xe_ed_up", "xe_scanout",
    };
    ID3D12PipelineState **psos[] = {
        &d.resolve, &d.clear, &d.memwrite,
        &d.hi_fill, &d.ed_down, &d.ed_up, &d.scanout,
    };
    int64_t t0 = get_clock_realtime();
    char *err = NULL;
    bool ok = true;

    if (!xenos_dxc_init(d.dxc_dir, sizeof(d.dxc_dir), &err)) {
        error_report("xenos-d3d12: %s", err ? err : "no DXC");
        free(err);
        return false;
    }
    for (int i = 0; i < (d.scale > 1 ? ARRAY_SIZE(entries) : 3) && ok; i++) {
        size_t size;
        void *blob = compile_hlsl(entries[i], "cs_6_0", defs, nd, &size);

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
    ID3D12GraphicsCommandList *cl;
    unsigned lb = fmt_log_bpb((R[0x231b] >> 7) & 0x3f);

    if (copy) {
        uint32_t dp = R[0x231a];
        uint64_t dw = (dp & 0x3fff) ? (dp & 0x3fff) : (uint32_t)x1;
        uint64_t dh = ((dp >> 16) & 0x3fff) ? ((dp >> 16) & 0x3fff)
                                          : (uint32_t)(y1 - (y0 & ~31));

        /* the resolve writes guest RAM behind QEMU's back */
        dw = (dw + 31) & ~31ull;
        dh = (dh + 31) & ~31ull;
        dw = MIN((dw * dh) << lb, (uint64_t)64 << 20);      /* bytes */
        if (d.scale > 1) {
            x360_ram_gpu_resolved(R[0x2319] & 0x1fffffff, (uint32_t)dw);
            hi_map_resolve(R, x0, y0, x1, y1, lb, dw);
        } else {
            x360_ram_gpu_wrote(R[0x2319] & 0x1fffffff, (uint32_t)dw);
        }
    }
    edram_to_gpu();
    if (!list_open()) {
        return;
    }
    cl = d.cl;
    hi_table();
    buffer_state(d.ram, &d.ram_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (d.scale > 1) {
        buffer_state(d.ram_vram, &d.mir_state,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    uav_barrier();                      /* after earlier resolves/clears */
    if (d.scale > 1) {
        hi_fill(st);
    }
    base_bind(cl, st, &a, d.ram, d.edram, d.ram_vram);
    if (copy) {
        unsigned per = lb >= 2 ? 1 : 4 >> lb;      /* pixels per dword */
        unsigned w = (x1 - (x0 & ~(int)(per - 1)) + per - 1) / per;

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
 * The self-tests see the EDRAM as its planes: dword i * d.ss + k is dword
 * i of plane k.  At scale 1 that is all of g->edram, otherwise the first
 * TEST_TILES tiles of the EDRAM in VRAM.
 */
#define TEST_TILES      160
#define PLANE_1X        ((d.scale / 2) * (d.scale + 1))     /* XE_SUB */

static unsigned test_words(void)
{
    return d.scale > 1 ? TEST_TILES * 80 * 16 : XENOS_EDRAM_SIZE / 4;
}

/* copy between host memory and a buffer in VRAM, and wait for it */
static bool test_copy(ID3D12Resource *r, uint64_t at, void *p, size_t n,
                      bool put)
{
    ID3D12Resource *b =
        new_buffer(put ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK, n,
                   put ? D3D12_RESOURCE_STATE_GENERIC_READ
                       : D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RANGE none = { 0, 0 }, all = { 0, n };
    void *m;
    bool ok = b && !D3D_FAIL(ID3D12Resource_Map(b, 0, put ? &none : &all, &m),
                             "self-test Map");

    if (ok && put) {
        memcpy(m, p, n);
    }
    wait_idle();
    ok = ok && list_open();
    if (ok) {
        ID3D12GraphicsCommandList_CopyBufferRegion(d.cl, put ? r : b,
                                                   put ? at : 0, put ? b : r,
                                                   put ? 0 : at, n);
        wait_idle();
        if (!put) {
            memcpy(p, m, n);
        }
    }
    if (b) {
        ID3D12Resource_Release(b);
    }
    return ok;
}

static bool test_edram(XenosGPU *g, uint32_t *planes, bool put)
{
    if (d.scale > 1) {
        d.edram_cpu = false;
        return test_copy(d.edram_vram, 0, planes,
                         (size_t)test_words() * d.ss * 4, put);
    }
    edram_to_cpu(true);
    memcpy(put ? g->edram : planes, put ? planes : g->edram, XENOS_EDRAM_SIZE);
    return true;
}

/* guest memory as shaders see it, with a page's planes if it has them */
static bool test_ram(uint32_t addr, uint32_t len, uint32_t *planes)
{
    bool ok = true;

    wait_idle();
    for (uint32_t p = addr >> 12; p < (addr + len) >> 12 && ok; p++) {
        const uint32_t *ram = (uint32_t *)(d.ram_ptr + ((size_t)p << 12));

        if (d.hi_pt && d.hi_pt[p]) {
            ok = test_copy(d.ram_vram, (uint64_t)d.hi_pt[p] * 4, planes,
                           4096 * d.ss, false);
        } else {
            for (unsigned i = 0; i < 1024 * d.ss; i++) {
                planes[i] = ram[i / d.ss];
            }
        }
        planes += 1024 * d.ss;
    }
    return ok;
}

static void test_fill(uint32_t *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        p[i] = seed;
    }
}

/* leave the EDRAM as the tests found it: on the CPU, no planes of theirs */
static void test_edram_done(XenosGPU *g, const uint32_t *save)
{
    if (d.scale > 1) {
        uint32_t *zero = g_malloc0((size_t)test_words() * d.ss * 4);

        test_edram(g, zero, true);
        g_free(zero);
    }
    edram_to_cpu(true);
    memcpy(g->edram, save, XENOS_EDRAM_SIZE);
}

/*
 * The EDRAM's way to the software renderer and back at scale: the CPU gets
 * one plane, and only what it changes replaces all of them.
 */
static bool planes_selftest(XenosGPU *g, uint32_t *planes, uint32_t *got)
{
    unsigned words = test_words(), ss = d.ss;
    bool ok = test_edram(g, planes, true);

    edram_to_cpu(true);
    for (unsigned i = 0; i < words && ok; i++) {
        ok = g->edram[i] == planes[i * ss + PLANE_1X];
    }
    for (unsigned i = 0; i < words; i += 5) {
        g->edram[i] ^= 0x10;
    }
    edram_to_gpu();
    ok = ok && test_edram(g, got, false);
    for (unsigned i = 0; i < words * ss && ok; i++) {
        ok = got[i] == (i / ss % 5 ? planes[i] : g->edram[i / ss]);
    }
    if (!ok) {
        error_report("xenos-d3d12: the EDRAM at scale does not reach the "
                     "software renderer and back");
    }
    return ok;
}

/*
 * Compare GPU resolves with the software resolve (xenos_gpu.c) on a
 * synthetic EDRAM: colour 8888 -> 8_8_8_8, 2_10_10_10 -> 2_10_10_10,
 * depth -> 32_FLOAT, and a copy with a colour clear, over an unaligned
 * rectangle.  At scale every plane must be what the software makes of that
 * plane.  Registers, the EDRAM and the scratch RAM are restored.
 */
static unsigned selftest_words;         /* words compared that changed */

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
    enum { SCRATCH = 256 * 1024, RWORDS = SCRATCH / 4 };
    const int x0 = 8, y0 = 4, x1 = 56, y1 = 30;
    const unsigned ss = d.ss, words = test_words();
    const size_t size = (size_t)words * ss * 4;
    const char *brk = getenv("X360_D3D12_SELFTEST_BREAK");
    uint32_t *R = g->regs;
    uint32_t dst = d.ram_size - 2 * 1024 * 1024;
    uint32_t *ram = (uint32_t *)(d.ram_ptr + dst);
    uint32_t *save_regs = g_memdup2(&R[0x2000], 1024 * 4);
    uint32_t *save_ram = g_memdup2(ram, SCRATCH);
    uint32_t *save_edram = g_memdup2(g->edram, XENOS_EDRAM_SIZE);
    uint32_t *planes = g_malloc(size), *got = g_malloc(size);
    uint32_t *back = g_malloc(SCRATCH), *got_ram = g_malloc(SCRATCH);
    uint32_t *got_planes = g_malloc((size_t)SCRATCH * ss);
    bool ok = true;

    test_fill(planes, (size_t)words * ss, 0x12345678);
    test_fill(back, RWORDS, 0x87654321);
    for (int c = 0; c < ARRAY_SIZE(cases) && ok; c++) {
        int bad = 0;

        R[0x2000] = 64;                             /* pitch 64, no MSAA */
        R[0x2001] = cases[c].src_fmt << 16;         /* colour 0 at tile 0 */
        R[0x2002] = 128;                            /* depth at tile 128 */
        R[0x2318] = cases[c].src_sel | (cases[c].clear << 8);
        R[0x2319] = dst;
        R[0x231a] = 64 | (32 << 16);                /* dest pitch/height */
        R[0x231b] = 2 | (cases[c].dfmt << 7);       /* 8-in-32 swap */
        R[0x231c] = 0;
        R[0x231d] = 0x12345678;
        R[0x231e] = 0xdeadbeef;
        R[0x231f] = 0xcafef00d;

        /* the GPU */
        memcpy(ram, back, SCRATCH);
        hi_reset();
        ok = test_edram(g, planes, true);
        record_resolve(g, x0, y0, x1, y1, true, cases[c].clear, false);
        ok = ok && test_edram(g, got, false) &&
             test_ram(dst, SCRATCH, got_planes);
        if (!ok) {
            break;
        }
        /* =1: check that the test can fail (=draw: the draw test) */
        if (brk && strcmp(brk, "draw")) {
            got_planes[64 * ss] ^= 1;
        }
        memcpy(got_ram, ram, SCRATCH);

        /* reference: the software resolve, of one plane after the other */
        for (unsigned k = 0; k < ss; k++) {
            /* float results: the GPU's division may differ by an ulp */
            uint32_t tol = cases[c].dfmt == 36 ? 2 : 0;
            int changed = 0, cleared = 0, ed_bad = 0;

            memcpy(ram, back, SCRATCH);
            for (unsigned i = 0; i < words; i++) {
                g->edram[i] = planes[i * ss + k];
            }
            xenos_sw_resolve(g, x0, y0, x1, y1);
            for (int i = 0; i < RWORDS; i++) {
                uint32_t a = bswap32(got_planes[i * ss + k]);
                uint32_t b = bswap32(ram[i]);

                changed += ram[i] != back[i];
                if ((a > b ? a - b : b - a) > tol ||
                    (k == PLANE_1X && ss > 1 &&
                     got_ram[i] != got_planes[i * ss + k])) {
                    if (bad++ < 4) {
                        error_report("xenos-d3d12: resolve self-test %s: word "
                                     "%d (plane %u): GPU %08x, in guest RAM "
                                     "%08x, software %08x", cases[c].name, i,
                                     k, a, bswap32(got_ram[i]), b);
                    }
                }
            }
            /* a test that writes nothing would pass vacuously */
            if (changed < (x1 - x0) * (y1 - y0) / 2) {
                error_report("xenos-d3d12: resolve self-test %s: the software "
                             "resolve wrote only %d words", cases[c].name,
                             changed);
                bad++;
            }
            for (unsigned i = 0; i < words; i++) {
                cleared += g->edram[i] != planes[i * ss + k];
                ed_bad += g->edram[i] != got[i * ss + k];
            }
            if (cases[c].clear && !cleared) {
                error_report("xenos-d3d12: resolve self-test %s: the clear "
                             "changed nothing", cases[c].name);
                bad++;
            }
            if (ed_bad) {
                error_report("xenos-d3d12: resolve self-test %s: EDRAM differs "
                             "after the clear", cases[c].name);
                bad++;
            }
            selftest_words += changed;
        }
        if (bad) {
            error_report("xenos-d3d12: resolve self-test %s: %d "
                         "mismatches", cases[c].name, bad);
            ok = false;
        }
    }
    ok = ok && (ss == 1 || planes_selftest(g, planes, got));

    memcpy(&R[0x2000], save_regs, 1024 * 4);
    memcpy(ram, save_ram, SCRATCH);
    test_edram_done(g, save_edram);
    d.have_last_st = false;
    g_free(save_regs);
    g_free(save_ram);
    g_free(save_edram);
    g_free(planes);
    g_free(got);
    g_free(back);
    g_free(got_ram);
    g_free(got_planes);
    return ok;
}

/* ------------------------------------------------------------------ */
/* scan-out at scale                                                   */

/*
 * The display thread asks for the front buffer at every refresh.  If it
 * has pages at scale, a kernel makes the linear picture and a copy brings
 * it to host memory, on a command list of the display's own behind
 * everything submitted so far.
 */
static bool scan_buffers(uint64_t size)
{
    D3D12_RANGE all = { 0, size };

    if (!d.scan.cl) {
        if (D3D_FAIL(ID3D12Device_CreateCommandAllocator(
                         d.dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                         &IID_ID3D12CommandAllocator, (void **)&d.scan.alloc),
                     "scan-out allocator") ||
            D3D_FAIL(ID3D12Device_CreateFence(
                         d.dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence,
                         (void **)&d.scan.fence), "scan-out fence") ||
            D3D_FAIL(ID3D12Device_CreateCommandList(
                         d.dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                         d.scan.alloc, NULL, &IID_ID3D12GraphicsCommandList,
                         (void **)&d.scan.cl), "scan-out list")) {
            return false;
        }
        ID3D12GraphicsCommandList_Close(d.scan.cl);
        d.scan.ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    }
    if (d.scan.size == size) {
        return true;
    }
    if (d.scan.out) {
        ID3D12Resource_Release(d.scan.out);
    }
    if (d.scan.rb) {
        ID3D12Resource_Release(d.scan.rb);
    }
    d.scan.size = 0;
    d.scan.out = new_vram_buffer(size, "scan-out");
    d.scan.rb = new_buffer(D3D12_HEAP_TYPE_READBACK, size,
                           D3D12_RESOURCE_STATE_COPY_DEST);
    if (!d.scan.out || !d.scan.rb ||
        D3D_FAIL(ID3D12Resource_Map(d.scan.rb, 0, &all, (void **)&d.scan.map),
                 "scan-out Map")) {
        return false;
    }
    d.scan.size = size;
    return true;
}

static bool scan_record(const struct XeScanKey *k)
{
    uint64_t size = (uint64_t)k->out_w * k->out_h * 4;
    XeResolveArgs a = {
        .x0 = k->vx, .y0 = k->vy, .x1 = k->w, .y1 = k->h,
        .copy = k->base, .clear_color = k->pitch,
        .clear_depth = k->out_w | k->out_h << 16,
    };
    ID3D12GraphicsCommandList *cl;
    ID3D12CommandList *lists[1];
    D3D12_RESOURCE_BARRIER uav = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_UAV,
    };
    D3D12_RESOURCE_BARRIER b = {
        .Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
        .Transition = {
            .Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            .StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            .StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE,
        },
    };

    if (!scan_buffers(size) ||
        D3D_FAIL(ID3D12CommandAllocator_Reset(d.scan.alloc),
                 "scan-out allocator Reset") ||
        D3D_FAIL(ID3D12GraphicsCommandList_Reset(d.scan.cl, d.scan.alloc,
                                                 NULL), "scan-out Reset")) {
        return false;
    }
    cl = d.scan.cl;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &uav);
    base_bind(cl, 0, &a, d.ram, d.scan.out, d.ram_vram);
    ID3D12GraphicsCommandList_SetPipelineState(cl, d.scanout);
    ID3D12GraphicsCommandList_Dispatch(cl, DIV_ROUND_UP(k->out_w, 8),
                                       DIV_ROUND_UP(k->out_h, 8), 1);
    b.Transition.pResource = d.scan.out;
    ID3D12GraphicsCommandList_ResourceBarrier(cl, 1, &b);
    ID3D12GraphicsCommandList_CopyBufferRegion(cl, d.scan.rb, 0, d.scan.out,
                                               0, size);
    if (D3D_FAIL(ID3D12GraphicsCommandList_Close(cl), "scan-out Close")) {
        return false;
    }
    lists[0] = (ID3D12CommandList *)cl;
    ID3D12CommandQueue_ExecuteCommandLists(d.q, 1, lists);
    ID3D12CommandQueue_Signal(d.q, d.scan.fence, ++d.scan.fence_val);
    d.scan.key = *k;
    d.scan.pending = true;
    d.scan.n++;
    return true;
}

unsigned xenos_metal_scale(void)
{
    return d.on ? d.scale : 1;
}

XenosScanout xenos_metal_scanout(uint32_t base, unsigned pitch, int vx, int vy,
                                 int w, int h, int out_w, int out_h,
                                 uint8_t *dst, int stride)
{
    struct XeScanKey k = { .base = base, .pitch = pitch, .vx = vx, .vy = vy,
                           .w = w, .h = h, .out_w = out_w, .out_h = out_h };
    uint64_t len = (uint64_t)pitch * ((vy + h + 31) & ~31) * 4;
    size_t line = (size_t)out_w * 4;
    XenosScanout ret = XENOS_SCANOUT_SAME;

    if (!d.on || d.scale == 1) {
        return XENOS_SCANOUT_NONE;
    }
    for (;;) {
        bool ok = true;
        int64_t t0;

        qemu_rec_mutex_lock(&d.lock);
        if (!base || !hi_range(base, len)) {
            memset(&d.scan.shown, 0, sizeof(d.scan.shown));
            d.scan.key.w = 0;               /* one under way is stale */
            qemu_rec_mutex_unlock(&d.lock);
            return XENOS_SCANOUT_NONE;
        }
        if (!d.scan.pending) {
            k.epoch = x360_ram_written_epoch(base, len);
            if (!memcmp(&k, &d.scan.shown, sizeof(k))) {
                qemu_rec_mutex_unlock(&d.lock);
                return ret;
            }
            /* the resolves that made the picture go first */
            if (d.hi_maps->len && list_open()) {
                hi_table();
            }
            submit();
            ok = scan_record(&k);
        }
        qemu_rec_mutex_unlock(&d.lock);
        if (!ok) {
            return XENOS_SCANOUT_NONE;
        }
        /*
         * Not ready in a moment: the next refresh gets it.  With a picture
         * from the last refresh in hand, the new one is only started.
         */
        t0 = get_clock();
        if (ID3D12Fence_GetCompletedValue(d.scan.fence) < d.scan.fence_val) {
            if (ret == XENOS_SCANOUT_NEW) {
                return ret;
            }
            ID3D12Fence_SetEventOnCompletion(d.scan.fence, d.scan.fence_val,
                                             d.scan.ev);
            WaitForSingleObject(d.scan.ev, SCAN_WAIT_MS);
            if (ID3D12Fence_GetCompletedValue(d.scan.fence) <
                d.scan.fence_val) {
                return ret;
            }
        }
        d.scan.wait_ns += get_clock() - t0;
        d.scan.pending = false;
        if (d.scan.key.w != w || d.scan.key.h != h ||
            d.scan.key.out_w != out_w || d.scan.key.out_h != out_h) {
            continue;                       /* not what is shown now */
        }
        t0 = get_clock();
        for (int y = 0; y < out_h; y++) {
            memcpy(dst + (size_t)y * stride, d.scan.map + y * line, line);
        }
        d.scan.copy_ns += get_clock() - t0;
        d.scan.shown = d.scan.key;
        ret = XENOS_SCANOUT_NEW;
    }
}

/* ------------------------------------------------------------------ */
/* draws                                                               */

/*
 * The EDRAM path of xenos_metal.m.  The guest vertex shader runs as a
 * compute kernel (xe_vs) that writes post-transform vertices to the
 * vertex ring; primitive assembly is a vertex shader reading them back
 * (xe_asm_vs); the guest pixel shader does the render backend's work on
 * the EDRAM through a rasterizer ordered view (xe_ps).  No render targets
 * are bound: 2x and 4x MSAA use a forced sample count of 4 (target-
 * independent rasterization, see xe_cov).  Draws are batched as on Metal: the vertex kernels of a
 * batch, one barrier, then its draws, in order.
 *
 * Not here yet: memory export (those draws use the software renderer),
 * and Metal's host render targets and host textures, which are
 * optimisations.  Guest shaders compile on first use, on the command
 * processor thread.
 */

static uint64_t hash_code(const uint32_t *c, unsigned n, uint64_t seed)
{
    uint64_t h = 1469598103934665603ull ^ seed;

    for (unsigned i = 0; i < n; i++) {
        h = (h ^ c[i]) * 1099511628211ull;
    }
    return h ^ n;
}

/* xenos_common.hlsl + a translated guest shader -> DXIL (free() it) */
static void *compile_guest(const uint32_t *code, unsigned n, bool pixel,
                           XenosShaderInfo *info, size_t *size)
{
    int64_t t0 = get_clock();
    char *body = xenos_hlsl_translate(code, n, pixel, info);
    GString *src = g_string_new_len(common_hlsl, sizeof(common_hlsl) - 1);
    const char *defs[3];
    unsigned nd = scale_def(defs, 0);
    char *err = NULL;
    void *blob;

    defs[nd++] = pixel ? "XE_PS" : "XE_VS";
    if (pixel && strstr(body, "io.written |= 65536u")) {
        defs[nd++] = "XE_PS_ZEXPORT";          /* oDepth: no early reject */
    }
    g_string_append_c(src, '\n');
    g_string_append(src, body);
    if (getenv("X360_HLSLDUMP")) {             /* debugging: keep sources */
        g_autofree char *path = g_strdup_printf(
            "%s/%s_%08x.hlsl", getenv("X360_HLSLDUMP"), pixel ? "ps" : "vs",
            (uint32_t)hash_code(code, n, 0));
        g_file_set_contents(path, body, -1, NULL);
    }
    blob = cached_compile(src->str, src->len, pixel ? "xe_ps" : "xe_vs",
                          pixel ? "ps_6_0" : "cs_6_0", defs, nd, size, &err);
    if (!blob) {
        error_report("xenos-d3d12: %s shader %08x: %s",
                     pixel ? "pixel" : "vertex", (uint32_t)hash_code(code, n, 0),
                     err ? err : "compile failed");
    }
    free(err);
    g_string_free(src, true);
    g_free(body);
    d.n_compiles++;
    d.compile_ns += get_clock() - t0;
    return blob;
}

/* the vertex kernel of the current vertex shader; NULL if it won't build */
static ID3D12PipelineState *get_vs(XenosGPU *g)
{
    uint64_t key = hash_code(g->vs, g->vs_size, 0x5653);
    ID3D12PipelineState *pso = NULL;
    gpointer v;
    size_t size;
    void *blob;

    if (g_hash_table_lookup_extended(d.vs_cache, &key, NULL, &v)) {
        return v;
    }
    blob = compile_guest(g->vs, g->vs_size, false, NULL, &size);
    if (blob) {
        pso = compute_pso(d.draw_rs, blob, size, "vertex shader pipeline");
        free(blob);
    }
    g_hash_table_insert(d.vs_cache, g_memdup2(&key, sizeof(key)), pso);
    return pso;
}

/* the draw pipeline of the current pixel shader; NULL if it won't build */
static ID3D12PipelineState *get_ps(XenosGPU *g, unsigned nsamp, bool clamp,
                                   const XenosShaderInfo **info)
{
    uint64_t key = hash_code(g->ps, g->ps_size, 0x5053);
    PsEntry *e = g_hash_table_lookup(d.ps_cache, &key);
    ID3D12PipelineState **pso;

    if (!e) {
        e = g_new0(PsEntry, 1);
        e->blob = compile_guest(g->ps, g->ps_size, true, &e->info, &e->size);
        g_hash_table_insert(d.ps_cache, g_memdup2(&key, sizeof(key)), e);
    }
    *info = &e->info;
    if (!e->blob) {
        return NULL;
    }
    pso = &e->pso[nsamp > 1][clamp];
    if (!*pso) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {
            .pRootSignature = d.draw_rs,
            .VS = { d.asm_blob, d.asm_size },
            .PS = { e->blob, e->size },
            .SampleMask = UINT_MAX,
            .RasterizerState = {
                .FillMode = D3D12_FILL_MODE_SOLID,
                .CullMode = D3D12_CULL_MODE_NONE,  /* xe_asm_vs culls */
                .DepthClipEnable = !clamp,
                .ForcedSampleCount = nsamp > 1 ? 4 : 0, /* see xe_cov */
            },
            .PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
            .NumRenderTargets = 0,          /* the PS writes the EDRAM */
            .SampleDesc.Count = 1,
        };
        int64_t t0 = get_clock();
        wchar_t name[48];

        lib_name(name, e->blob, e->size, d.asm_blob, d.asm_size,
                 (nsamp > 1) | clamp << 1);
        if (!d.lib || FAILED(ID3D12PipelineLibrary_LoadGraphicsPipeline(
                                 d.lib, name, &pd, &IID_ID3D12PipelineState,
                                 (void **)pso))) {
            *pso = NULL;
            if (D3D_FAIL(ID3D12Device_CreateGraphicsPipelineState(
                             d.dev, &pd, &IID_ID3D12PipelineState,
                             (void **)pso), "pixel shader pipeline")) {
                *pso = NULL;
                free(e->blob);
                e->blob = NULL;             /* don't try again */
                return NULL;
            }
            lib_store(name, *pso);
        }
        d.pso_ns += get_clock() - t0;
    }
    return *pso;
}

/* xe_asm_vs (shared by every draw pipeline), the root signature, rings */
static bool draw_pipelines(void)
{
    const char *defs[2] = { "XE_ASM" };
    unsigned nd = scale_def(defs, 1);
    D3D12_RANGE none = { 0, 0 };

    d.asm_blob = compile_hlsl("xe_asm_vs", "vs_6_0", defs, nd, &d.asm_size);
    if (!d.asm_blob ||
        D3D_FAIL(ID3D12Device_CreateRootSignature(
                     d.dev, 0, d.asm_blob, d.asm_size,
                     &IID_ID3D12RootSignature, (void **)&d.draw_rs),
                 "draw root signature") ||
        !(d.vtx = new_vram_buffer(VTX_RING, "vertex ring"))) {
        return false;
    }
    d.imm = new_buffer(D3D12_HEAP_TYPE_UPLOAD, IMM_RING,
                       D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!d.imm || D3D_FAIL(ID3D12Resource_Map(d.imm, 0, &none,
                                              (void **)&d.imm_map),
                           "immediate ring Map")) {
        return false;
    }
    d.vs_cache = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                       NULL);
    d.ps_cache = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                       NULL);
    return true;
}

/* triangle corners a primitive type assembles from count vertices */
static unsigned vertices_for(unsigned prim, unsigned count)
{
    switch (prim) {
    case 4: return count / 3 * 3;
    case 5: case 6: return count >= 3 ? (count - 2) * 3 : 0;
    case 8: return count / 3 * 6;
    case 13: return count / 4 * 6;
    }
    return 0;
}

static inline uint32_t xe_gswap(uint32_t v, unsigned e)
{
    switch (e & 3) {
    case 1: return ((v & 0x00ff00ffu) << 8) | ((v >> 8) & 0x00ff00ffu);
    case 2: return bswap32(v);
    case 3: return (v << 16) | (v >> 16);
    }
    return v;
}

/* index number tid of a draw's index stream, as xe_vs reads it */
static uint32_t read_index(const XeDraw *dd, const uint32_t *imm, unsigned tid)
{
    const uint32_t *ram = (const uint32_t *)d.ram_ptr;
    uint32_t mask = (uint32_t)d.ram_size - 1;
    uint32_t a, raw;

    if (dd->index_mode == 1) {
        uint32_t w = imm[dd->index32 ? tid : tid >> 1];
        return dd->index32 ? w : (w >> ((tid & 1) * 16)) & 0xffff;
    }
    if (dd->index32) {
        return xe_gswap(ram[((dd->index_base + tid * 4) & mask) >> 2],
                        dd->index_endian);
    }
    a = dd->index_base + tid * 2;
    raw = ram[(a & mask) >> 2];
    if (dd->index_endian == 1 || dd->index_endian == 2) {
        uint32_t be = bswap32(raw);
        return ((a >> 1) & 1) ? (be & 0xffff) : (be >> 16);
    }
    return (xe_gswap(raw, dd->index_endian) >> (((a >> 1) & 1) * 16)) & 0xffff;
}

/*
 * Primitive restart (PA_SU_SC_MODE_CNTL.multi_prim_ib_ena): expand the
 * index stream into explicit triangle corners (as xenos_metal.m), so a
 * reset index neither bridges strips nor flips the winding after it.
 * Returns the triangle count; out gets 3 corners per triangle.
 */
static unsigned restart_corners(const XeDraw *dd, const uint32_t *imm,
                                uint32_t reset, uint32_t *out, unsigned cap)
{
    unsigned n = 0, run = 0;
    uint32_t c0 = 0, c1 = 0, prev2 = 0, prev1 = 0;
    uint32_t rmask = dd->index32 ? 0xffffffffu : 0xffff;

    for (unsigned tid = 0; tid < dd->count; tid++) {
        uint32_t idx = read_index(dd, imm, tid);
        if ((idx & rmask) == (reset & rmask)) {
            run = 0;
            continue;
        }
        switch (dd->prim) {
        case 4:                             /* list */
            if (run == 0) {
                c0 = tid;
            } else if (run == 1) {
                c1 = tid;
            } else if (n + 1 <= cap) {
                out[n * 3] = c0;
                out[n * 3 + 1] = c1;
                out[n * 3 + 2] = tid;
                n++;
            }
            run = run == 2 ? 0 : run + 1;
            continue;
        case 5:                             /* fan */
            if (run == 0) {
                c0 = tid;
            } else if (run >= 2 && n + 1 <= cap) {
                out[n * 3] = c0;
                out[n * 3 + 1] = prev1;
                out[n * 3 + 2] = tid;
                n++;
            }
            break;
        default:                            /* strip */
            if (run >= 2 && n + 1 <= cap) {
                bool odd = (run - 2) & 1;
                out[n * 3] = odd ? prev1 : prev2;
                out[n * 3 + 1] = odd ? prev2 : prev1;
                out[n * 3 + 2] = tid;
                n++;
            }
            break;
        }
        prev2 = prev1;
        prev1 = tid;
        run++;
    }
    return n;
}

/* run the recorded draws: vertex kernels, one barrier, then the draws */
static void flush_draws(void)
{
    ID3D12GraphicsCommandList *cl;
    D3D12_GPU_VIRTUAL_ADDRESS stva, ram, mirror, edram, vtx, imm;
    bool last = false;

    if (!d.npend) {
        return;
    }
    edram_to_gpu();
    if (!list_open()) {
        d.npend = 0;
        return;
    }
    cl = d.cl;
    stva = ID3D12Resource_GetGPUVirtualAddress(d.st);
    ram = ID3D12Resource_GetGPUVirtualAddress(d.ram);
    mirror = d.ram_vram ? ID3D12Resource_GetGPUVirtualAddress(d.ram_vram) : 0;
    edram = ID3D12Resource_GetGPUVirtualAddress(d.edram);
    vtx = ID3D12Resource_GetGPUVirtualAddress(d.vtx);
    imm = ID3D12Resource_GetGPUVirtualAddress(d.imm);

    hi_table();
    mirror_copy();
    buffer_state(d.ram, &d.ram_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (d.ram_vram) {
        buffer_state(d.ram_vram, &d.mir_state,
                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    uav_barrier();                      /* after earlier resolves and draws */
    ID3D12GraphicsCommandList_SetComputeRootSignature(cl, d.draw_rs);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(cl, RD_RAM, ram);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(cl, RD_EDRAM,
                                                                edram);
    ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(cl, RD_PV, vtx);
    ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(cl, RD_IMM, imm);
    for (unsigned i = 0; i < d.npend; i++) {
        PendingDraw *p = &d.pend[i];
        ID3D12GraphicsCommandList_SetPipelineState(cl, p->vs);
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(
            cl, RD_DRAW, sizeof(p->dd) / 4, &p->dd, 0);
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(
            cl, RD_ST, stva + p->st_off);
        ID3D12GraphicsCommandList_Dispatch(cl, DIV_ROUND_UP(p->dd.count, 64),
                                           1, 1);
    }
    uav_barrier();                      /* post-VS vertices are written */

    ID3D12GraphicsCommandList_SetGraphicsRootSignature(cl, d.draw_rs);
    ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView(cl, RD_RAM,
                                                                 ram);
    ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView(cl, RD_EDRAM,
                                                                 edram);
    ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView(cl, RD_PV,
                                                                 vtx);
    ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(cl, RD_IMM,
                                                                imm);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(
        cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (unsigned i = 0; i < d.npend; i++) {
        PendingDraw *p = &d.pend[i];
        D3D12_VIEWPORT vp = {
            0, 0, p->dd.rt_w * d.scale, p->dd.rt_h * d.scale, 0, 1
        };

        if (p->mirror != last) {
            ID3D12GraphicsCommandList_SetGraphicsRootUnorderedAccessView(
                cl, RD_RAM, p->mirror ? mirror : ram);
            last = p->mirror;
        }
        ID3D12GraphicsCommandList_SetPipelineState(cl, p->ps);
        ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(
            cl, RD_DRAW, sizeof(p->dd) / 4, &p->dd, 0);
        ID3D12GraphicsCommandList_SetGraphicsRootShaderResourceView(
            cl, RD_ST, stva + p->st_off);
        ID3D12GraphicsCommandList_RSSetViewports(cl, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(cl, 1, &p->sc);
        ID3D12GraphicsCommandList_DrawInstanced(cl, p->nverts, 1, 0, 0);
    }
    uav_barrier();                      /* EDRAM is written for what follows */
    d.npend = 0;
    d.n_batches++;
}

/* room in the rings for a draw (waits for the GPU if they are full) */
static bool ensure_space(uint32_t vtx, uint32_t imm)
{
    if (vtx > VTX_RING || imm > IMM_RING) {
        return false;
    }
    if (d.st_used + ST_STRIDE > ST_RING || d.vtx_used + vtx > VTX_RING ||
        d.imm_used + imm > IMM_RING) {
        wait_idle();
    }
    return true;
}

/* bytes per element of a memory export's format (as xenos_metal.m) */
static unsigned mx_elem_bytes(unsigned fmt)
{
    switch (fmt) {
    case 2: case 8: case 9:
        return 1;
    case 3: case 4: case 5: case 10: case 15: case 24: case 30:
        return 2;
    case 6: case 7: case 14: case 16: case 17: case 25: case 31: case 36:
    case 50: case 54: case 55: case 56:
        return 4;
    case 26: case 32: case 37:
        return 8;
    case 38:
        return 16;
    }
    return 0;
}

/*
 * The guest memory a draw's exports can write, from the stream constants
 * the shader builds eA from: what is in VRAM of it is stale afterwards.
 */
static void mx_mark(const uint32_t *R, const XenosMemExport *mx, bool pixel)
{
    unsigned base = R[pixel ? 0x2308 : 0x2307] & 0x1ff;

    for (unsigned i = 0; i < mx->nstreams; i++) {
        unsigned c = base + mx->stream[i];
        const uint32_t *s = &R[0x4000 + c * 4];
        uint64_t len;

        if (c >= 512 || (s[0] >> 30) != 1 || (s[2] >> 20) != 0x4b0 ||
            (s[3] >> 23) != 0x96) {
            continue;                       /* not set up as a stream */
        }
        len = (uint64_t)(s[3] & 0x7fffff) * mx_elem_bytes((s[2] >> 8) & 0x3f);
        x360_ram_gpu_wrote((s[0] << 2) & 0x1fffffff,
                           (uint32_t)MIN(len, 0x20000000ull));
    }
}

/* record a draw for the next batch; false: the software renderer draws it */
static bool record_draw(XenosGPU *g, uint32_t initiator, const uint32_t *imm,
                        unsigned nimm, uint32_t index_base, uint32_t index_info)
{
    uint32_t *R = g->regs;
    unsigned prim = initiator & 0x3f, srcsel = (initiator >> 6) & 3;
    unsigned count = initiator >> 16;
    unsigned mode = R[0x2208] & 7;
    unsigned nverts = vertices_for(prim, count);
    unsigned ms = (R[0x2000] >> 16) & 3;
    unsigned nsamp = ms == 0 ? 1 : ms == 1 ? 2 : 4;
    bool clamp = (R[0x2204] >> 16) & 1;     /* PA_CL_CLIP_CNTL.clip_disable */
    const XenosShaderInfo *info;
    ID3D12PipelineState *vs, *ps;
    XenosMemExport vmx, pmx;
    PendingDraw p = { 0 };

    if (mode != 4 && mode != 5) {
        d.sw_why[SW_PRIM]++;
        return false;                       /* copy and other modes */
    }
    if (prim == 1) {
        return true;                        /* points: not drawn (as Metal) */
    }
    if (!nverts) {
        if (prim == 4 || prim == 5 || prim == 6 || prim == 8 || prim == 13) {
            return true;
        }
        d.sw_why[SW_PRIM]++;
        return false;
    }
    xenos_memexport_scan(g->vs, g->vs_size, &vmx);
    xenos_memexport_scan(g->ps, g->ps_size, &pmx);
    if (vmx.em || pmx.em) {
        mx_mark(R, &vmx, false);
        mx_mark(R, &pmx, true);
        d.sw_why[SW_MEMEXPORT]++;
        return false;
    }
    vs = get_vs(g);
    ps = get_ps(g, nsamp, clamp, &info);
    if (!vs || !ps) {
        d.sw_why[SW_SHADER]++;
        return false;
    }

    unsigned ninterp = MIN(((R[0x2180] >> 20) & 0xf) + 1, 16u);
    unsigned stride = 1 + ninterp;
    uint32_t vbytes = (count * stride * 16 + 255) & ~255u;
    uint32_t ibytes = srcsel == 1 ? (nimm * 4 + 255) & ~255u : 0;
    bool restart = ((R[0x2205] >> 21) & 1) && srcsel != 2 &&
                   (prim == 4 || prim == 5 || prim == 6);
    uint32_t cbytes = restart ? (count * 3 * 4 + 255) & ~255u : 0;

    if (!ensure_space(vbytes, ibytes + cbytes)) {
        d.sw_why[SW_SPACE]++;
        return false;
    }
    p.vs = vs;
    p.ps = ps;
    p.nverts = nverts;
    p.st_off = snapshot(g);
    p.dd.count = count;
    p.dd.prim = prim;
    p.dd.index_mode = srcsel == 2 ? 2 : srcsel == 1 ? 1 : 0;
    p.dd.index32 = (initiator >> 11) & 1;
    p.dd.index_endian = (index_info >> 30) & 3;
    p.dd.index_base = index_base;
    if (srcsel == 1) {
        memcpy(d.imm_map + d.imm_used, imm, nimm * 4);
        p.dd.index_base = d.imm_used / 4;
        d.imm_used += ibytes;
    }
    p.dd.ninterp = ninterp;
    p.dd.stride = stride;
    if (restart) {
        uint32_t *out = (uint32_t *)(d.imm_map + d.imm_used);
        unsigned ntri = restart_corners(&p.dd, imm, R[0x2103], out, count);

        p.dd.corner_base = d.imm_used / 4;
        p.dd.prim = 0x40;
        p.nverts = ntri * 3;
        d.imm_used += cbytes;
        if (!ntri) {
            return true;
        }
    }
    p.dd.vtx_base = d.vtx_used / 16;
    d.vtx_used += vbytes;

    /* scissor: window scissor (+ window offset) within screen scissor */
    {
        uint32_t tl = R[0x2081], br = R[0x2082], woff = R[0x2080];
        int x0 = tl & 0x7fff, y0 = (tl >> 16) & 0x7fff;
        int x1 = br & 0x7fff, y1 = (br >> 16) & 0x7fff;
        int s = d.scale, lim = MIN(RT_SIZE, 16384 / s);
        uint32_t stl = R[0x200e], sbr = R[0x200f];
        unsigned pitch = R[0x2000] & 0x3fff;
        unsigned sxn = ms >= 2 ? 2 : 1, syn = ms >= 1 ? 2 : 1;
        unsigned tiles_x = MAX((pitch * sxn + 79) / 80, 1u);
        unsigned base = R[0x2002] & 0xfff, rows;

        if (!(tl >> 31)) {
            int ox = ((int32_t)(woff << 17)) >> 17;
            int oy = ((int32_t)(woff << 1)) >> 17;
            x0 += ox; x1 += ox; y0 += oy; y1 += oy;
        }
        x0 = MAX(x0, (int)(stl & 0x7fff));
        y0 = MAX(y0, (int)((stl >> 16) & 0x7fff));
        x1 = MIN(x1, (int)(sbr & 0x7fff));
        y1 = MIN(y1, (int)((sbr >> 16) & 0x7fff));
        x0 = MAX(x0, 0); y0 = MAX(y0, 0);
        x1 = MIN(x1, lim); y1 = MIN(y1, lim);
        /*
         * Nothing lands outside the surface pitch or past the end of the
         * EDRAM (rows from the lowest bound base tile).
         */
        for (int rt = 0; rt < 4; rt++) {
            uint32_t ci = R[rt == 0 ? 0x2001 : 0x2002 + rt];
            if (rt == 0 || ((R[0x2104] >> (rt * 4)) & 0xf)) {
                base = MIN(base, ci & 0xfff);
            }
        }
        rows = (2048 - MIN(base, 2047u)) / tiles_x * 16 / syn;
        if (pitch) {
            x1 = MIN(x1, (int)pitch);
        }
        y1 = MIN(y1, (int)MAX(rows, 16u));
        if (x1 <= x0 || y1 <= y0) {
            return true;                    /* fully scissored */
        }
        p.sc = (D3D12_RECT){ x0 * s, y0 * s, x1 * s, y1 * s };
        /* the viewport only needs to cover what the scissor allows */
        p.dd.rt_w = (MAX(x1, 64) + 63) & ~63;
        p.dd.rt_h = (MAX(y1, 64) + 63) & ~63;
    }
    if (!(R[0x2200] & 3) && (mode == 5 || !(R[0x2104] & 0xffff))) {
        return true;                        /* writes nothing */
    }
    p.mirror = mirror_textures(R, info, &p.dd.hires);
    if (d.npend == d.cap) {
        d.cap = d.cap ? d.cap * 2 : 256;
        d.pend = g_renew(PendingDraw, d.pend, d.cap);
    }
    d.pend[d.npend++] = p;
    d.n_draws++;
    return true;
}

/*
 * Draw self-test: a hand-assembled vertex shader (fetch a float4 position,
 * export it) and pixel shader (export a constant colour), two triangles
 * over a rectangle whose edges miss every pixel centre, drawn by the
 * software renderer and by D3D12 over a random EDRAM.  Covers the
 * translator's HLSL, xe_vs, primitive assembly, rasterisation and the ROV
 * output merger: 8888, 2_10_10_10, alpha blending, a depth test, MSAA
 * coverage, and texture fetches (bilinear linear, point tiled) with a
 * second vertex attribute as the coordinates.
 */
static const uint32_t st_vs[] = {
    0x00012001, 0x00002000, 0x00000000,     /* exec_end: fetch, alu */
    0x00001000, 0x00260688, 0x00000004,     /* vfetch r1, r0.x, 32_32_32_32_FLOAT */
    0xc80f803e, 0x00000000, 0xe2010101,     /* max oPos, r1, r1 */
};
static const uint32_t st_ps[] = {
    0x00001001, 0x00002000, 0x00000000,     /* exec_end: alu */
    0xc80f8000, 0x00000000, 0x22000000,     /* max oC0, c0, c0 */
};
static const uint32_t st_vs_tex[] = {
    0x00054001, 0x00002000, 0x00000000,     /* exec_end: 2 fetches, 2 alu */
    0x00001000, 0x00260688, 0x00000008,     /* vfetch r1, r0.x, stride 8 */
    0x00002000, 0x00260688, 0x00000408,     /* vfetch r2, r0.x, offset 4 */
    0xc80f803e, 0x00000000, 0xe2010101,     /* max oPos, r1, r1 */
    0xc80f8000, 0x00000000, 0xe2020202,     /* max o0, r2, r2 */
};
static const uint32_t st_ps_tex[2][9] = {
    {
        0x00012001, 0x00002000, 0x00000000, /* exec_end: fetch, alu */
        0x12101001, 0x00001688, 0x00000000, /* tfetch r1, r0.xy, tf1, texels,
                                               bilinear */
        0xc80f8000, 0x00000000, 0xe2010101, /* max oC0, r1, r1 */
    }, {
        0x00012001, 0x00002000, 0x00000000,
        0x12101001, 0x00000688, 0x00000000, /* ... point */
        0xc80f8000, 0x00000000, 0xe2010101,
    },
};

static unsigned draw_selftest_words;

/*
 * X360_D3D12_SHADER_FUZZ=n (debugging): translate n random vertex and
 * pixel shaders to HLSL and compile them with DXC, to check that the
 * translator's HLSL dialect covers every ALU, fetch and control-flow
 * pattern.  The first two slots hold four random control-flow
 * instructions (execs point past them); the rest are random words.
 * Shaders that export to memory are skipped, as draws skip them.
 */
static bool shader_fuzz(unsigned n)
{
    GRand *r = g_rand_new_with_seed(0x360);
    unsigned fails = 0, tried = 0;
    int64_t t0 = get_clock();

    for (unsigned i = 0; i < n; i++) {
        uint32_t code[32 * 3];
        unsigned nslots = g_rand_int_range(r, 4, 33);
        bool pixel = i & 1;
        XenosShaderInfo info;
        XenosMemExport mx;
        size_t size;
        void *blob;

        for (unsigned k = 0; k < nslots * 3; k++) {
            code[k] = g_rand_int(r);
        }
        for (unsigned c = 0; c < 4; c++) {
            unsigned opc = g_rand_int_range(r, 1, 15);
            uint32_t d0 = g_rand_int(r), d1;
            uint32_t *w = &code[(c >> 1) * 3];

            if (opc <= 6 || opc == 13 || opc == 14) {      /* exec */
                d0 = g_rand_int_range(r, 2, nslots) |
                     (g_rand_int_range(r, 1, 7) << 12) | (d0 & 0xffff0000u);
            }
            d1 = (opc << 12) | (g_rand_int(r) & 0x7ff);
            if (!(c & 1)) {
                w[0] = d0;
                w[1] = (w[1] & 0xffff0000u) | d1;
            } else {
                w[1] = (w[1] & 0xffff) | (d0 << 16);
                w[2] = (d0 >> 16) | (d1 << 16);
            }
        }
        xenos_memexport_scan(code, nslots * 3, &mx);
        if (mx.em) {
            continue;
        }
        tried++;
        blob = compile_guest(code, nslots * 3, pixel, &info, &size);
        if (!blob) {
            if (++fails >= 3) {
                break;                      /* the errors are reported */
            }
        }
        free(blob);
    }
    g_rand_free(r);
    info_report("xenos-d3d12: shader fuzz: %u of %u random shaders compiled "
                "(%" PRId64 " ms)", tried - fails, tried,
                (get_clock() - t0) / 1000000);
    return !fails;
}

/* dword of a 32bpp sample in the EDRAM (edram_addr, edram_daddr) */
static uint32_t test_addr(unsigned tile, unsigned pitch, unsigned x,
                          unsigned y, bool depth)
{
    if (depth) {                            /* tile halves are swapped */
        x = x % 80 < 40 ? x + 40 : x - 40;
    }
    return (tile + y / 16 * ((pitch + 79) / 80) + x / 80) * 80 * 16 +
           y % 16 * 80 + x % 80;
}

/*
 * The draw test's reference at scale is the software renderer drawing
 * everything that much larger, on surfaces of pitch 256 * d.scale.  Copy
 * the samples the test looks at between that layout (flat) and the planes:
 * colour at tile 0 and, without MSAA, depth at tile 128.
 */
static void test_map(uint32_t *planes, uint32_t *flat, unsigned ms,
                     bool to_planes)
{
    unsigned s = d.scale, sxn = ms == 2 ? 2 : 1, syn = ms ? 2 : 1;

    if (s == 1) {
        memcpy(to_planes ? planes : flat, to_planes ? flat : planes,
               XENOS_EDRAM_SIZE);
        return;
    }
    for (unsigned i = 0; i < 40 * s * 80 * s * sxn * syn * (ms ? 1 : 2); i++) {
        bool depth = i >= 40 * s * 80 * s * sxn * syn;
        unsigned xs = i % (80 * s * sxn), ys = i / (80 * s * sxn);
        unsigned x, y;
        uint32_t *p, *f;

        ys = depth ? ys - 40 * s * syn : ys;
        x = xs / sxn;
        y = ys / syn;
        p = &planes[test_addr(depth ? 128 : 0, 256 * sxn,
                              x / s * sxn + xs % sxn, y / s * syn + ys % syn,
                              depth) * d.ss + y % s * s + x % s];
        f = &flat[test_addr(depth ? 128 : 0, 256 * s * sxn, xs, ys, depth)];
        *(to_planes ? p : f) = *(to_planes ? f : p);
    }
}

/*
 * The EDRAM after drawing (8, 4)-(56, 30) in one colour over a pitch-256
 * MSAA surface at tile 0: pixel centres are on integers, and the guest's
 * sample offsets (1/16 pixel) are those of xe_pos2 / xe_pos4.  At scale
 * (test_map's layout) they are in the same places of every sub-pixel.
 */
static void selftest_msaa_ref(uint32_t *ed, uint32_t word, unsigned ms)
{
    static const int8_t pos[2][4][2] = {
        { { -4, 4 }, { 4, -4 } },
        { { -2, -2 }, { 2, 2 }, { -6, 6 }, { 6, -6 } },
    };
    unsigned sxn = ms == 2 ? 2 : 1;
    int sc = d.scale;
    /* an edge, in 1/16 sub-pixels */
#define EDGE(v) ((v) * 16 * sc + 8 * (sc - 1))

    for (int y = 0; y < 40 * sc; y++) {
        for (int x = 0; x < 70 * sc; x++) {
            for (int s = 0; s < (ms == 2 ? 4 : 2); s++) {
                int px = x * 16 + pos[ms - 1][s][0];
                int py = y * 16 + pos[ms - 1][s][1];
                unsigned xs = x * sxn + (ms == 2 ? s & 1 : 0);
                unsigned ys = y * 2 + (ms == 2 ? s >> 1 : s);

                if (px > EDGE(8) && px < EDGE(56) && py > EDGE(4) &&
                    py < EDGE(30)) {
                    ed[test_addr(0, 256 * sc * sxn, xs, ys, false)] = word;
                }
            }
        }
    }
#undef EDGE
}

/*
 * Resolve 64 x 32 pixels to dst, which puts them in the pool, and make
 * what shaders and the display should see there: a linear picture d.scale
 * times as large, from the software resolve of every plane.
 */
static bool hires_selftest(XenosGPU *g, uint32_t dst, uint32_t *planes,
                           uint32_t *ref)
{
    uint32_t *R = g->regs, *ram = (uint32_t *)(d.ram_ptr + dst);
    unsigned s = d.scale;
    struct XeScanKey k = { .base = dst, .pitch = 64, .vx = 5, .vy = 3,
                           .w = 50, .h = 20, .out_w = 50 * s,
                           .out_h = 20 * s };
    float step_x, step_y;

    R[0x2000] = 64;
    R[0x2001] = 0;
    R[0x2318] = 0;
    R[0x2319] = dst;
    R[0x231a] = 64 | (32 << 16);
    R[0x231b] = 2 | (6 << 7);
    R[0x231c] = 0;
    d.have_last_st = false;
    if (!test_edram(g, planes, true)) {
        return false;
    }
    record_resolve(g, 0, 0, 64, 32, true, false, false);
    wait_idle();
    for (unsigned p = 0; p < d.ss; p++) {
        for (unsigned i = 0; i < test_words(); i++) {
            g->edram[i] = planes[i * d.ss + p];
        }
        xenos_sw_resolve(g, 0, 0, 64, 32);
        for (unsigned i = 0; i < 64 * 32; i++) {
            ref[(i / 64 * s + p / s) * 64 * s + i % 64 * s + p % s] =
                ram[xenos_tiled_offset(i % 64, i / 64, 64, 2)];
        }
    }

    /* the display's kernel, on part of it */
    if (!scan_record(&k)) {
        return false;
    }
    ID3D12Fence_SetEventOnCompletion(d.scan.fence, d.scan.fence_val, d.scan.ev);
    WaitForSingleObject(d.scan.ev, INFINITE);
    d.scan.pending = false;
    for (unsigned i = 0; i < k.w * k.h * d.ss; i++) {
        unsigned x = i % (k.w * s) + k.vx * s, y = i / (k.w * s) + k.vy * s;
        uint32_t a = ((uint32_t *)d.scan.map)[i];
        uint32_t b = ref[y * 64 * s + x] & 0xffffff;

        if (a != b) {
            error_report("xenos-d3d12: scan-out self-test: (%u, %u): GPU "
                         "%08x, software %08x", x, y, a, b);
            return false;
        }
    }

    /* and made smaller, for a window: averages of what a pixel covers */
    k.out_w = 37 * s;
    k.out_h = 11 * s;
    step_x = 50.0f / 37;
    step_y = 20.0f / 11;
    if (!scan_record(&k)) {
        return false;
    }
    ID3D12Fence_SetEventOnCompletion(d.scan.fence, d.scan.fence_val, d.scan.ev);
    WaitForSingleObject(d.scan.ev, INFINITE);
    d.scan.pending = false;
    for (unsigned i = 0; i < k.out_w * k.out_h; i++) {
        float x0 = i % k.out_w * step_x, y0 = i / k.out_w * step_y;
        uint32_t a = ((uint32_t *)d.scan.map)[i];

        for (unsigned c = 0; c < 24; c += 8) {
            float sum = 0;

            for (int y = y0; y < y0 + step_y && y < k.h * s; y++) {
                for (int x = x0; x < x0 + step_x && x < k.w * s; x++) {
                    uint32_t v = ref[(y + k.vy * s) * 64 * s + x + k.vx * s];

                    sum += ((v >> c) & 0xff) *
                           (MIN(x0 + step_x, x + 1) - MAX(x0, x)) *
                           (MIN(y0 + step_y, y + 1) - MAX(y0, y));
                }
            }
            sum /= step_x * step_y;
            if (fabsf(sum - ((a >> c) & 0xff)) > 1.0f) {
                error_report("xenos-d3d12: scan-out self-test: smaller, pixel "
                             "%u: GPU %08x, software %.1f at bit %u", i, a,
                             sum, c);
                return false;
            }
        }
    }
    return true;
}

static bool draw_selftest(XenosGPU *g)
{
    static const struct {
        const char *name;
        uint32_t fmt, blend, depth;
        float color[4], z;
        unsigned tol;                       /* per byte (blending rounds) */
        unsigned ms;                        /* RB_SURFACE_INFO.msaa_samples */
        unsigned tex;                       /* 1 bilinear linear, 2 point tiled */
        enum { ANY, WHOLE, HIRES } at;      /* != ANY: for scales > 1 */
    } cases[] = {
        { "8888", 0, 0x00010001, 0, { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0 },
        { "2_10_10_10", 2, 0x00010001, 0,
          { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0 },
        { "8888 alpha blend", 0, 0x07060706, 0,
          { 0.123f, 0.456f, 0.789f, 0.6f }, 0.25f, 1 },
        { "8888 depth less + write", 0, 0x00010001, 0x16,
          { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0 },
        { "8888 2x MSAA", 0, 0x00010001, 0,
          { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0, 1 },
        { "8888 4x MSAA", 0, 0x00010001, 0,
          { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0, 2 },
        { "bilinear texture", 0, 0x00010001, 0, { 0 }, 0.25f, 1, 0, 1 },
        { "tiled texture", 0, 0x00010001, 0, { 0 }, 0.25f, 0, 0, 2 },
        /* edges through pixel centres: whole pixels (see xe_asm_vs) */
        { "whole pixels", 0, 0x00010001, 0,
          { 0.123f, 0.456f, 0.789f, 1.0f }, 0.25f, 0, 0, 0, WHOLE },
        /* a texture from a resolve at scale */
        { "bilinear texture at scale", 0, 0x00010001, 0, { 0 }, 0.25f, 1, 0, 1,
          HIRES },
        { "point texture at scale", 0, 0x00010001, 0, { 0 }, 0.25f, 0, 0, 2,
          HIRES },
    };
    /*
     * The rectangle (8, 4)-(56, 30), 48 x 26 pixels, moved by 1/8: its
     * edges miss the centres of pixels and, at every scale, of sub-pixels.
     */
    static const float xy[6][2] = {
        { 8.125f, 4.125f }, { 56.125f, 4.125f }, { 8.125f, 30.125f },
        { 56.125f, 4.125f }, { 56.125f, 30.125f }, { 8.125f, 30.125f },
    };
    /*
     * scratch RAM: vertices, a 64x32 8888 texture, one that is resolved,
     * and that one as the software renderer gets it
     */
    enum { TEX = 4096, HTEX = TEX + 64 * 32 * 4, RTEX = HTEX + 64 * 32 * 4,
           SCRATCH = RTEX + 64 * 32 * 4 * MAX_SCALE * MAX_SCALE,
           AREA = 48 * 26, WORDS = XENOS_EDRAM_SIZE / 4 };
    const unsigned s = d.scale;
    const size_t size = (size_t)test_words() * d.ss * 4;
    uint32_t *R = g->regs;
    uint32_t va = d.ram_size - 1024 * 1024;
    float *vtx = (float *)(d.ram_ptr + va);
    uint32_t *save_regs = g_memdup2(&R[0x2000], 1024 * 4);
    uint32_t *save_consts = g_memdup2(&R[0x4000], 0xa00 * 4);
    uint8_t *save_ram = g_memdup2(vtx, SCRATCH);
    uint32_t *save_edram = g_memdup2(g->edram, XENOS_EDRAM_SIZE);
    XenosGPU *save_g = g_memdup2(g, sizeof(*g));
    uint32_t *pattern = g_malloc(XENOS_EDRAM_SIZE);
    uint32_t *ref = g_malloc(XENOS_EDRAM_SIZE);
    uint32_t *got = g_malloc(XENOS_EDRAM_SIZE);
    uint32_t *planes = g_malloc(size), *got_planes = g_malloc(size);
    const char *brk = getenv("X360_D3D12_SELFTEST_BREAK");
    bool ok = true;

    test_fill(pattern, WORDS, 0x9e3779b9);
    test_fill(planes, size / 4, 0x7f4a7c15);
    memcpy((uint8_t *)vtx + TEX, pattern, HTEX - TEX);
    if (s > 1) {
        ok = hires_selftest(g, va + HTEX, planes,
                            (uint32_t *)((uint8_t *)vtx + RTEX));
    }

    for (int c = 0; c < ARRAY_SIZE(cases) && ok; c++) {
        uint32_t initiator = 4 | (2 << 6) | (6 << 16);  /* list, auto, 6 */
        int bad = 0, changed = 0, stride = cases[c].tex ? 8 : 4;
        bool whole = cases[c].at == WHOLE, hires = cases[c].at == HIRES;

        if (cases[c].at != ANY && s == 1) {
            continue;
        }
        if (cases[c].tex) {
            memcpy(g->vs, st_vs_tex, sizeof(st_vs_tex));
            g->vs_size = ARRAY_SIZE(st_vs_tex);
            memcpy(g->ps, st_ps_tex[cases[c].tex - 1], sizeof(st_ps_tex[0]));
            g->ps_size = ARRAY_SIZE(st_ps_tex[0]);
        } else {
            memcpy(g->vs, st_vs, sizeof(st_vs));
            g->vs_size = ARRAY_SIZE(st_vs);
            memcpy(g->ps, st_ps, sizeof(st_ps));
            g->ps_size = ARRAY_SIZE(st_ps);
        }

        /*
         * First the reference: the software renderer (d.on is still false),
         * with everything n times as large.  Then D3D12.
         */
        for (unsigned n = s, sw = 1; ; n = 1, sw = 0) {
            bool flat = sw && hires;        /* the texture, made linear */

            for (int v = 0; v < 6; v++) {
                float *p = &vtx[v * stride];

                for (int k = 0; k < 2; k++) {
                    /* MSAA: edges through pixel centres, between samples */
                    float f = xy[v][k] - (cases[c].ms || whole ? 0.125f : 0.0f);
                    /* pixel centres are on integers */
                    p[k] = whole && sw ? f * n - 0.5f : (f + 0.5f) * n - 0.5f;
                    if (cases[c].tex) {
                        /*
                         * Never near a texel edge at a (sub-)pixel centre;
                         * wraps in x.
                         */
                        float t = k ? f * 0.43f + 0.3f : f * 0.61f - 7.7f;
                        p[4 + k] = (t + (s > 1 ? 0.001f : 0.0f)) *
                                   (flat ? s : 1);
                    }
                }
                p[2] = cases[c].z;
                p[3] = 1.0f;
                if (cases[c].tex) {
                    p[6] = 0.0f;
                    p[7] = 1.0f;
                }
            }
            memset(&R[0x2000], 0, 1024 * 4);
            memset(&R[0x4000], 0, 0xa00 * 4);
            R[0x2000] = 256 * n;                    /* pitch 256, no MSAA */
            R[0x2001] = cases[c].fmt << 16;         /* colour 0 at tile 0 */
            R[0x2002] = 128;                        /* depth at tile 128 */
            R[0x2080] = 0;
            R[0x2081] = 0x80000000;                 /* no window offset */
            R[0x2082] = 256 * n | (64 * n << 16);
            R[0x200e] = 0;
            R[0x200f] = 8191 | (8191 << 16);
            R[0x2100] = 0xffffff;                   /* max index */
            R[0x2104] = 0xf;                        /* colour 0 RGBA */
            R[0x2180] = 0x0303;                     /* 4 VS / 4 PS regs */
            R[0x2200] = cases[c].depth;
            R[0x2201] = cases[c].blend;
            R[0x2206] = 0x700;                      /* screen space, W */
            R[0x2208] = 4;                          /* colour + depth */
            R[0x2308] = 256;                        /* PS constants at 256 */
            for (int k = 0; k < 4; k++) {
                memcpy(&R[0x4400 + k], &cases[c].color[k], 4);
            }
            R[0x4800] = va | 3;                     /* vertex fetch 0 */
            R[0x4801] = (6 * stride) << 2;          /* dwords, no swap */
            /* texture fetch 1: 64x32 8_8_8_8, 2D, wrap, pitch 64 */
            R[0x4806] = ((flat ? 2 * s : 2) << 22) |
                        ((cases[c].tex == 2 || hires) && !flat ? 1u << 31 : 0);
            R[0x4807] = (va + (flat ? RTEX : hires ? HTEX : TEX)) |
                        (2 << 6) | 6;
            R[0x4808] = flat ? (64 * s - 1) | ((32 * s - 1) << 13)
                             : 63 | (31 << 13);
            R[0x4809] = 0x688 << 1;                 /* xyzw */
            R[0x480b] = 1 << 9;
            if (!sw) {
                break;
            }
            memcpy(g->edram, pattern, XENOS_EDRAM_SIZE);
            xenos_draw(g, initiator, NULL, 0, 0, 0);
            memcpy(ref, g->edram, XENOS_EDRAM_SIZE);
        }
        if (cases[c].ms) {
            /*
             * The software renderer has no MSAA: take the colour from it
             * and work out which samples the rectangle covers.
             */
            uint32_t word = ref[test_addr(0, 256 * s, 20 * s, 10 * s, false)];
            memcpy(ref, pattern, XENOS_EDRAM_SIZE);
            selftest_msaa_ref(ref, word, cases[c].ms);
            R[0x2000] |= cases[c].ms << 16;
        }

        /* D3D12 */
        test_map(planes, pattern, cases[c].ms, true);
        ok = test_edram(g, planes, true);
        d.have_last_st = false;
        if (!ok || !record_draw(g, initiator, NULL, 0, 0, 0) || !d.npend ||
            (d.pend[0].dd.hires != 0) != hires) {
            error_report("xenos-d3d12: draw self-test %s: not recorded",
                         cases[c].name);
            ok = false;
            break;
        }
        ok = test_edram(g, got_planes, false);
        memcpy(got, pattern, XENOS_EDRAM_SIZE);
        test_map(got_planes, got, cases[c].ms, false);
        if (brk && !strcmp(brk, "draw")) {      /* check that it can fail */
            got[test_addr(0, 256 * s, 9 * s, 5 * s, false)] ^= 0x100;
        }

        for (int i = 0; i < WORDS; i++) {
            uint32_t a = got[i], b = ref[i];
            unsigned diff = 0;

            changed += b != pattern[i];
            for (int k = 0; k < 4; k++) {
                int da = (a >> (k * 8)) & 0xff, db = (b >> (k * 8)) & 0xff;
                diff = MAX(diff, (unsigned)abs(da - db));
            }
            if (diff > cases[c].tol) {
                if (bad++ < 4) {
                    error_report("xenos-d3d12: draw self-test %s: EDRAM word "
                                 "%d: GPU %08x, software %08x (was %08x)",
                                 cases[c].name, i, a, b, pattern[i]);
                }
            }
        }
        /* and nothing but the samples that were compared has changed */
        test_map(got_planes, pattern, cases[c].ms, true);
        if (memcmp(got_planes, planes, size)) {
            error_report("xenos-d3d12: draw self-test %s: the draw wrote "
                         "elsewhere too", cases[c].name);
            bad++;
        }
        /* a test that writes nothing would pass vacuously */
        if (changed < AREA * (int)d.ss / 2) {
            error_report("xenos-d3d12: draw self-test %s: the software "
                         "renderer changed only %d words", cases[c].name,
                         changed);
            bad++;
        }
        if (bad) {
            error_report("xenos-d3d12: draw self-test %s: %d mismatches",
                         cases[c].name, bad);
            ok = false;
        }
        draw_selftest_words += changed;
    }

    d.npend = 0;                            /* (if one was left over) */
    memcpy(&R[0x2000], save_regs, 1024 * 4);
    memcpy(&R[0x4000], save_consts, 0xa00 * 4);
    memcpy(vtx, save_ram, SCRATCH);
    test_edram_done(g, save_edram);
    memcpy(g->vs, save_g->vs, sizeof(g->vs));
    memcpy(g->ps, save_g->ps, sizeof(g->ps));
    g->vs_size = save_g->vs_size;
    g->ps_size = save_g->ps_size;
    g->draws = save_g->draws;
    g->pixels = save_g->pixels;
    g->colored = save_g->colored;
    g->killed = save_g->killed;
    g->draw_ns = save_g->draw_ns;
    d.have_last_st = false;
    d.n_draws = 0;
    g_free(save_regs);
    g_free(save_consts);
    g_free(save_ram);
    g_free(save_edram);
    g_free(save_g);
    g_free(pattern);
    g_free(ref);
    g_free(got);
    g_free(planes);
    g_free(got_planes);
    return ok;
}

/* ------------------------------------------------------------------ */
/* interface (xenos_metal.h)                                           */

/* X360_D3D12_SCALE, as far as this machine and the settings allow it */
static unsigned wanted_scale(void)
{
    const char *e = getenv("X360_D3D12_SCALE");
    int n = e && *e ? atoi(e) : 1;

    if (n < 1 || n > MAX_SCALE) {
        warn_report("xenos-d3d12: X360_D3D12_SCALE is 1 to %d: using %d",
                    MAX_SCALE, n < 1 ? 1 : MAX_SCALE);
        n = n < 1 ? 1 : MAX_SCALE;
    }
    return n;
}

/*
 * Everything that depends on the scale, up to the self-tests.  false:
 * nothing works; else d.draw_on tells whether draws do.
 */
static bool start(XenosGPU *g)
{
    const char *e;

    mirror_init();
    gpu_edram();
    if (!base_pipelines()) {
        error_report("xenos-d3d12: resolves stay in software");
        return false;
    }
    if (!hi_init()) {
        error_report("xenos-d3d12: a resolution scale needs the EDRAM and "
                     "the mirror of guest RAM in video memory");
        return false;
    }
    selftest_words = draw_selftest_words = 0;
    if (!resolve_selftest(g)) {
        error_report("xenos-d3d12: GPU resolves differ from the software "
                     "ones: resolves stay in software");
        return false;
    }
    e = getenv("X360_D3D12_RESOLVE");
    if (e && !atoi(e)) {
        info_report("xenos-d3d12: resolves and draws in software (by "
                    "request)");
        return false;
    }
    info_report("xenos-d3d12: resolve self-test passed (%u words match the "
                "software resolve)", selftest_words);

    /* draws: need ROVs, then must match the software renderer */
    e = getenv("X360_D3D12_DRAW");
    if (e && !atoi(e)) {
        info_report("xenos-d3d12: draws in software (by request)");
    } else if (!d.rov) {
        warn_report("xenos-d3d12: no rasterizer ordered views on this GPU: "
                    "draws in software");
    } else if (!draw_pipelines()) {
        error_report("xenos-d3d12: draw pipelines failed: draws in software");
    } else if ((e = getenv("X360_D3D12_SHADER_FUZZ")) && !shader_fuzz(atoi(e))) {
        error_report("xenos-d3d12: some translated shaders do not compile: "
                     "draws in software");
    } else if (!draw_selftest(g)) {
        error_report("xenos-d3d12: GPU draws differ from the software "
                     "renderer: draws in software");
    } else {
        d.draw_on = true;
        info_report("xenos-d3d12: draw self-test passed (%u EDRAM words "
                    "match the software renderer); draws on the GPU",
                    draw_selftest_words);
    }
    return true;
}

static void release(void *p)            /* address of an interface pointer */
{
    IUnknown **i = p;

    if (*i) {
        IUnknown_Release(*i);
        *i = NULL;
    }
}

/* undo start(): the scale did not work out, g->edram is current */
static void stop(void)
{
    void *const objects[] = {
        &d.ram_vram, &d.edram_vram, &d.edram_1x, &d.hi_up, &d.base_rs,
        &d.resolve, &d.clear, &d.memwrite, &d.hi_fill, &d.ed_down, &d.ed_up,
        &d.scanout, &d.draw_rs, &d.vtx, &d.imm,
    };

    wait_idle();
    for (int i = 0; i < ARRAY_SIZE(objects); i++) {
        release(objects[i]);
    }
    g_clear_pointer(&d.mir_epoch, g_free);
    g_clear_pointer(&d.mir_copies, g_array_unref);
    g_clear_pointer(&d.hi_pt, g_free);
    g_clear_pointer(&d.hi_epoch, g_free);
    g_clear_pointer(&d.hi_count, g_free);
    g_clear_pointer(&d.hi_seen, g_free);
    g_clear_pointer(&d.hi_free, g_free);
    g_clear_pointer(&d.hi_maps, g_array_unref);
    g_clear_pointer(&d.hi_fills, g_array_unref);
    /* (the self-tests' pipelines in there are not worth the code) */
    g_clear_pointer(&d.vs_cache, g_hash_table_destroy);
    g_clear_pointer(&d.ps_cache, g_hash_table_destroy);
    free(d.asm_blob);
    d.asm_blob = NULL;
    d.draw_on = false;
}

bool xenos_metal_init(XenosGPU *g, void *ram, size_t ram_size)
{
    const char *e = getenv("X360_GPU");
    bool ok;

    if (!e || strcmp(e, "d3d12")) {
        return false;               /* opt-in while the backend matures */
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
    cache_init();
    lib_init();
    if (!share_edram(g) || !snapshot_ring()) {
        error_report("xenos-d3d12: resolves stay in software");
        return false;
    }
    d.scale = wanted_scale();
    d.ss = d.scale * d.scale;
    ok = start(g);
    if (d.scale > 1 && !(ok && d.draw_on)) {
        warn_report("xenos-d3d12: a resolution scale of %u does not work "
                    "here: using 1", d.scale);
        stop();
        d.scale = d.ss = 1;
        ok = start(g);
    }
    if (!ok) {
        return false;
    }
    if (d.scale > 1) {
        info_report("xenos-d3d12: internal resolution %ux%u (%u MiB for "
                    "surfaces)", d.scale, d.scale,
                    (d.hi_nslots >> 8) * d.ss);
    }
    if (!d.draw_on) {
        edram_to_cpu(true);         /* every draw is on the CPU: share it */
        d.edram_vram = NULL;
        d.edram = d.edram_host;
    }
    hi_reset();
    if (d.ram_vram) {
        /* the self-tests wrote RAM behind the tracking */
        memset(d.mir_epoch, 0, (d.ram_size >> 12) * sizeof(uint32_t));
    }
    if (d.lib) {
        d.exit.notify = lib_exit;
        qemu_add_exit_notifier(&d.exit);
    }
    e = getenv("X360_D3D12_ASYNC");
    if (!(e && !atoi(e)) && !getenv("X360_GPU_MAINLOOP")) {
        static QemuThread thread;

        d.after = g_array_new(false, false, sizeof(XeAfter));
        g_queue_init(&d.aq);
        qemu_mutex_init(&d.aq_lock);
        qemu_cond_init(&d.aq_cond);
        d.async = true;
        qemu_thread_create(&thread, "xenos-fence", after_thread, NULL,
                           QEMU_THREAD_DETACHED);
    }
    d.on = true;
    return true;
}

bool xenos_metal_enabled(void)
{
    return d.on;
}

bool xenos_metal_draw(XenosGPU *g, uint32_t initiator, const uint32_t *imm,
                      unsigned nimm, uint32_t index_base, uint32_t index_info)
{
    bool ok;

    if (!d.draw_on) {
        return false;               /* software renderer (it syncs first) */
    }
    qemu_rec_mutex_lock(&d.lock);
    ok = record_draw(g, initiator, imm, nimm, index_base, index_info);
    if (!ok) {
        d.n_sw_draws++;
        edram_to_cpu(true);         /* the software renderer draws it */
    }
    qemu_rec_mutex_unlock(&d.lock);
    return ok;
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
    flush_draws();                  /* the resolve reads what they drew */
    record_resolve(g, x0, y0, x1, y1, copy, cl_color, cl_depth);
    if (!(d.n_resolves % 8)) {
        submit();                   /* keep the GPU busy meanwhile */
    }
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
    after_drain();                  /* fences land before what follows */
}

void xenos_metal_sync_edram(void)
{
    if (!d.on) {
        return;
    }
    qemu_rec_mutex_lock(&d.lock);
    edram_to_cpu(false);
    qemu_rec_mutex_unlock(&d.lock);
}

void xenos_metal_mig_pre_save(void)
{
    xenos_metal_sync_edram();
}

void xenos_metal_mig_post_load(void)
{
    xenos_metal_sync();
    d.edram_cpu = d.edram_vram != NULL;     /* just loaded into g->edram */
    hi_reset();
    if (d.ram_vram) {
        memset(d.mir_epoch, 0, (d.ram_size >> 12) * sizeof(uint32_t));
    }
}

void xenos_metal_new_frame(void)
{
    xenos_metal_flush();            /* keep the GPU busy */
    if (d.lib_dirty && get_clock() - d.lib_stored > 3 * NANOSECONDS_PER_SECOND) {
        lib_exit(NULL, NULL);       /* a quiet moment: save the pipelines */
    }
}

static void after_add(XeAfter a)
{
    qemu_rec_mutex_lock(&d.lock);
    g_array_append_val(d.after, a);
    if (!xenos_metal_on_cp_thread) {
        flush_draws();              /* no CP run follows to submit it */
        submit();
    }
    qemu_rec_mutex_unlock(&d.lock);
}

void xenos_metal_after(void (*fn)(void *), void *opaque)
{
    if (!d.on || !d.async) {
        xenos_metal_sync();
        fn(opaque);
        return;
    }
    after_add((XeAfter){ .fn = fn, .opaque = opaque });
}

void xenos_metal_flush(void)
{
    if (!d.on) {
        return;
    }
    qemu_rec_mutex_lock(&d.lock);
    flush_draws();
    submit();
    qemu_rec_mutex_unlock(&d.lock);
}

bool xenos_metal_mem_write(uint32_t addr, uint32_t le_value)
{
    if (!d.on || !d.async) {
        xenos_metal_sync();
        return false;               /* the caller writes it now */
    }
    x360_ram_gpu_wrote(addr & 0x1ffffffc, 4);
    after_add((XeAfter){ .addr = addr & 0x1ffffffc, .val = le_value });
    return true;
}

void xenos_metal_stats(char *buf, size_t len)
{
    if (!d.up) {
        buf[0] = 0;
        return;
    }
    snprintf(buf, len, "d3d12: %" PRIu64 " draws (%" PRIu64 " batches, %"
             PRIu64 " in software: prim %" PRIu64 " memexport %" PRIu64
             " shader %" PRIu64 " space %" PRIu64 "), %" PRIu64
             " resolves, %" PRIu64
             " syncs (%" PRIu64 " ms), %" PRIu64 " shaders compiled in %"
             PRIu64 " ms (%" PRIu64 " from disk), pipelines %" PRIu64
             " ms, mirror %" PRIu64 " MiB, edram copies %" PRIu64,
             d.n_draws, d.n_batches, d.n_sw_draws, d.sw_why[SW_PRIM],
             d.sw_why[SW_MEMEXPORT], d.sw_why[SW_SHADER], d.sw_why[SW_SPACE],
             d.n_resolves, d.n_syncs,
             d.sync_ns / 1000000, d.n_compiles, d.compile_ns / 1000000,
             d.n_cached, d.pso_ns / 1000000, d.mir_bytes >> 20,
             d.n_edram_copies);
    if (d.scale > 1) {
        size_t n = strlen(buf);

        snprintf(buf + n, len - n, ", scale %u: %u of %u pages (+%" PRIu64
                 " -%" PRIu64 ", %" PRIu64 " resets), scan-outs %" PRIu64
                 " (waited %" PRIu64 " ms, copied %" PRIu64 " ms)", d.scale,
                 d.hi_nslots - d.hi_nfree, d.hi_nslots, d.n_hi_mapped,
                 d.n_hi_dropped, d.n_hi_resets, d.scan.n,
                 d.scan.wait_ns / 1000000, d.scan.copy_ns / 1000000);
    }
}

void xenos_metal_counters(uint64_t c[5])
{
    memset(c, 0, 5 * sizeof(*c));
}
