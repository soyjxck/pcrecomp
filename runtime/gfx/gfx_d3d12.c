/*
 * gfx_d3d12.c - the gfx interface on Direct3D 12 (Windows).
 *
 * Shaders come as the GLSL 4.50 the Vulkan backend takes (caps.lang):
 * glslang makes them SPIR-V, SPIRV-Cross makes that HLSL (shader model 5.1)
 * and the d3dcompiler_47.dll every Windows has (loaded at run time from the
 * system folder) compiles it to DXBC. The DXBC is kept in memory by a hash of
 * the HLSL and, when the host names a folder (gfx_open_desc.cache_dir), on
 * disk there, a file each: a game makes its fixed-function programs as it
 * goes and FXC is slow, so the second run finds them made. GLSL set 0's
 * binding 0 (the vertex constants, u_vc) is b0, binding 1 (the pixel
 * constants, u_pc) b1, binding 2 + i (u_ti) t(i) with s(i).
 *
 * One root signature for Direct3D 9's layout: the two constant blocks as
 * root constant buffers (by address, in the frame's ring), a table of twenty
 * SRVs and one of twenty samplers, seen by every stage (slots 16..19 are the
 * vertex samplers). Each texture keeps an SRV in a CPU-only heap; a draw whose
 * textures changed copies those its program reads into the frame's part of
 * the shader-visible heap. Each different sampler is made once in a CPU heap;
 * sets of twenty are kept in the shader-visible sampler heap (it holds 2048 at
 * most) and found again by what they hold.
 *
 * Frames: two in flight, each with a command allocator, the fence value of its
 * last submission and rings of upload memory (vertices, indices, constants,
 * pixels on their way into textures) that go on in another buffer when one
 * fills; what is destroyed is released once its frame's fence has passed.
 * Resource states are tracked per texture, per subresource where it has
 * several, so that a level or a face is drawn into while the rest stays as it
 * was. A read-back submits and waits, as Direct3D 9's reads did.
 *
 * Clip space is Direct3D's and rows are stored top first: nothing for the
 * front end's shaders to fix (caps.flip_y and .z_minus1 are 0), and the
 * winding on screen is the guest's, so front faces are the clockwise ones.
 * Triangle fans, which Direct3D 12 does not draw, become lists at the draw.
 * Blits, mip levels and present draw a quad with a shader of this file's own.
 *
 * Built with GFX_WITH_D3D12 (and linked with d3d12, dxgi, dxguid, glslang and
 * spirv-cross-c); without it this file is empty. GFX_D3D12_DEBUG=1 turns the
 * debug layer on (where Windows' Graphics Tools are installed) and prints its
 * messages after each submission.
 */
#ifdef GFX_WITH_D3D12
#define COBJMACROS
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <spirv_cross_c.h>
#include "gfx.h"

#define FRAMES 2
#define SLOTS GFX_TEX_SLOTS                    /* texture slots (layout 0, Direct3D 9's) */
#define CONST_SLOT 16                          /* the vertex buffer slot of the inputs a layout leaves out */
#define SRV_STATE (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
#define BUF_STATE (D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER)
#define ALL_SUBS D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES

static char g_error[256];
static gfx_open_desc g_cfg;
static char g_cache_dir[MAX_PATH];
static HWND g_hwnd;                            /* the host's window */
static IDXGIFactory4 *g_factory;
static IDXGIAdapter1 *g_adapter;
static char g_adapter_name[128];
static ID3D12Device *g_dev;
static ID3D12CommandQueue *g_queue;
static ID3D12GraphicsCommandList *g_list;      /* one list, recorded by each frame's allocator in turn */
static ID3D12Fence *g_fence;
static HANDLE g_fence_event;
static uint64_t g_fence_next;                  /* the value the last submission signals */
static ID3D12InfoQueue *g_info;                /* the debug layer's messages (GFX_D3D12_DEBUG) */
static ID3D12RootSignature *g_root, *g_root_blit;
static pD3DCompile p_D3DCompile;
static int g_tearing;                          /* presenting without vertical sync may tear */
static uint64_t g_sampled, g_targets;          /* the formats the device samples and draws into, a bit each */
static uint32_t g_serial;                      /* the last texture's serial */
static int g_open;

static int failed(HRESULT hr, const char *what) {
    if (SUCCEEDED(hr)) return 0;
    snprintf(g_error, sizeof g_error, "%s (HRESULT 0x%08lX)", what, (unsigned long)hr);
    return 1;
}

/* ---- descriptor heaps ----
 * The CPU-only ones hand out single descriptors (0 is none: the first is
 * never handed out) and take them back; the shader-visible ones are cut up by
 * the frames (SRVs) and the sampler sets. */
#define CPU_SRVS 32768
#define CPU_RTVS 8192
#define CPU_DSVS 4096
#define CPU_SAMPLERS 1024
#define FRAME_SRVS 32768                       /* each frame's part of the shader-visible SRV heap */
#define SETS 100                               /* sampler sets of twenty: what 2048 descriptors hold */
typedef struct {
    ID3D12DescriptorHeap *heap;
    SIZE_T cpu;
    UINT64 gpu;
    UINT inc;
    uint32_t n, next;
    uint32_t *free, nfree;
} heap_t;
static heap_t g_srv, g_rtv, g_dsv, g_smp;      /* CPU-only: textures' SRVs, RTVs and DSVs; samplers */
static heap_t g_gsrv, g_gsmp;                  /* shader-visible: the frames' tables; the sampler sets */
static int heap_make(heap_t *h, D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t n, int visible) {
    D3D12_DESCRIPTOR_HEAP_DESC d = { type, n, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
    if (failed(ID3D12Device_CreateDescriptorHeap(g_dev, &d, &IID_ID3D12DescriptorHeap, (void **)&h->heap), "no descriptor heap")) return -1;
    D3D12_CPU_DESCRIPTOR_HANDLE c;
    ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h->heap, &c);       /* (the SDK's C form: the handle comes back through a pointer) */
    h->cpu = c.ptr;
    if (visible) {
        D3D12_GPU_DESCRIPTOR_HANDLE g;
        ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(h->heap, &g);
        h->gpu = g.ptr;
    }
    h->inc = ID3D12Device_GetDescriptorHandleIncrementSize(g_dev, type);
    h->n = n, h->next = 1, h->nfree = 0;
    if (!visible && !(h->free = malloc(n * sizeof *h->free))) { snprintf(g_error, sizeof g_error, "no memory"); return -1; }
    return 0;
}
static uint32_t heap_take(heap_t *h) {
    if (h->nfree) return h->free[--h->nfree];
    if (h->next < h->n) return h->next++;
    static int said;
    if (!said++) fprintf(stderr, "[d3d12] a descriptor heap is full\n");
    return 0;
}
static void heap_give(heap_t *h, uint32_t i) { if (i && h->free && h->nfree < h->n) h->free[h->nfree++] = i; }
static D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(const heap_t *h, uint32_t i) { D3D12_CPU_DESCRIPTOR_HANDLE c; c.ptr = h->cpu + (SIZE_T)i * h->inc; return c; }
static D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(const heap_t *h, uint32_t i) { D3D12_GPU_DESCRIPTOR_HANDLE g; g.ptr = h->gpu + (UINT64)i * h->inc; return g; }

/* ---- memory ---- */
static ID3D12Resource *make_buffer(D3D12_HEAP_TYPE heap, UINT64 size, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp = { heap, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    D3D12_RESOURCE_DESC rd = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, size ? size : 4, 1, 1, 1, DXGI_FORMAT_UNKNOWN, { 1, 0 },
                               D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE };
    ID3D12Resource *r = NULL;
    if (FAILED(ID3D12Device_CreateCommittedResource(g_dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL, &IID_ID3D12Resource, (void **)&r)))
        return NULL;
    return r;
}

/* ---- frames ---- */
enum { R_VERTEX, R_INDEX, R_UNIFORM, R_UPLOAD, R_KINDS };
/* (modest: upload memory is mapped into a 32-bit process's address space, twice) */
static const UINT64 g_ring_size[R_KINDS] = { 8u << 20, 2u << 20, 4u << 20, 16u << 20 };
#define UNIFORM_SLACK 65536                    /* past the last block: a shader may read a little beyond what was sent */
/* A ring is a chain of buffers: a frame that fills one goes on in the next
 * (made the first time, kept after, until frames need few again), so nothing
 * is ever submitted half way through a frame for want of room. */
#define CHUNKS 16
typedef struct { ID3D12Resource *res; uint8_t *map; D3D12_GPU_VIRTUAL_ADDRESS va; gfx_buffer h; } chunk_t;
typedef struct { chunk_t chunk[CHUNKS]; int nchunk, cur; UINT64 at; } ring_t;
typedef struct { IUnknown *obj; gfx_buffer h; } dead_t;
typedef struct {
    ID3D12CommandAllocator *alloc;
    uint64_t fence;                            /* what its last submission signals */
    ring_t ring[R_KINDS];
    dead_t *dead;
    int ndead, capdead;
    uint32_t srv_at;                           /* descriptors taken from its part of the shader-visible heap */
    int recording, submitted;
} frame_t;
static frame_t g_frame[FRAMES];
static int g_fi;                               /* the frame being recorded */
#define F (&g_frame[g_fi])
static int g_keep_rings;                       /* a list begun again in the middle of a draw: what it sent stays */

/* ---- handles ---- */
typedef struct {
    int used;
    ID3D12Resource *res;
    D3D12_RESOURCE_DESC rd;
    DXGI_FORMAT srv_fmt, rtv_fmt, dsv_fmt;
    uint32_t srv, rtv, dsv;                    /* its descriptors in the CPU heaps: the whole of it, level 0 (0: none) */
    int w, h, levels, layers;                  /* layers: an array's (a cube's six faces each), else 1 */
    int depth;                                 /* a 3D texture's slices */
    int type;                                  /* GFX_TEX_* */
    int nsub;                                  /* subresources tracked: levels x layers (a depth texture: one) */
    D3D12_RESOURCE_STATES state1, *state;      /* the state of each (state1 when there is one) */
    uint32_t serial;                           /* never the same for two textures: what a table is checked by */
    gfx_format gfmt;
    unsigned use;
} tex_t;
typedef struct {
    int used;
    ID3D12Resource *res;
    D3D12_GPU_VIRTUAL_ADDRESS va;
    UINT64 size;
    int stream;                                /* a ring's buffer (or a one-off for a frame): not the guest's */
    uint8_t *map;                              /* a ring's, mapped */
    uint8_t *shadow;                           /* a static index buffer's indices (fans are made from them) */
    D3D12_RESOURCE_STATES state;
} buf_t;
/* slot: what each texture slot of a shader is declared as (GFX_TEX_* + 1, 4 a shadow sampler; 0 unused) */
/* inputs, ints, uints: the vertex stage's input locations, a bit each, and which are integers */
typedef struct { int used; gfx_stage st; const void *code; SIZE_T size; uint8_t slot[SLOTS]; uint32_t inputs, ints, uints; } shd_t;
/* nslots: past the last slot the program reads; constants: it reads the stride-0 buffer of (0,0,0,1) */
typedef struct { int used; gfx_pipeline_desc d; uint64_t hash; ID3D12PipelineState *pso; uint8_t slot[SLOTS]; int nslots;
                 unsigned streams; int constants; } pipe_t;
typedef struct { int used; gfx_texture t; int level, layer, w, h, vtype; uint32_t rtv, dsv; } view_t;
#define MAX_TEX 16384
#define MAX_BUF 8192
#define MAX_SHD 4096
#define MAX_PIPE 4096
#define MAX_VIEWS 8192
static tex_t g_tex[MAX_TEX];
static buf_t g_buf[MAX_BUF];
static shd_t g_shd[MAX_SHD];
static pipe_t g_pipe[MAX_PIPE];
static view_t g_views[MAX_VIEWS];
static int g_ntex, g_nbuf, g_nshd, g_npipe, g_nviews;
#define SLOT(table, n, h) ((h) && (h) <= (uint32_t)(n) && table[(h) - 1].used ? &table[(h) - 1] : NULL)
static tex_t *T(gfx_texture h) { return SLOT(g_tex, g_ntex, h); }
static buf_t *B(gfx_buffer h) { return SLOT(g_buf, g_nbuf, h); }
static int new_slot(void *table, size_t elem, int *n, int max) {
    uint8_t *t = (uint8_t *)table;
    for (int i = 0; i < *n; i++) if (!*(int *)(t + (size_t)i * elem)) return i;
    if (*n >= max) return -1;
    return (*n)++;
}
/* Each ring buffer of vertices, indices or constants has a handle of its own,
 * so that a draw names the buffer its data went into. */
static gfx_buffer stream_handle(ID3D12Resource *r, uint8_t *map, UINT64 size) {
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    memset(&g_buf[i], 0, sizeof g_buf[i]);
    g_buf[i].used = 1, g_buf[i].stream = 1, g_buf[i].res = r, g_buf[i].map = map, g_buf[i].size = size;
    g_buf[i].va = ID3D12Resource_GetGPUVirtualAddress(r);
    g_buf[i].state = D3D12_RESOURCE_STATE_GENERIC_READ;
    return (gfx_buffer)(i + 1);
}

/* An object a command may still use is released once that command is done:
 * with the frame being recorded, when it is next begun (after its fence).
 * Between a frame's submission and the next one's first command, the frame
 * that may use it is the one just submitted, which may still be running. */
static void bury(IUnknown *obj, gfx_buffer h) {
    frame_t *f = F->recording ? F : &g_frame[(g_fi + FRAMES - 1) % FRAMES];
    if (f->ndead == f->capdead) {
        int cap = f->capdead ? f->capdead * 2 : 64;
        dead_t *d = realloc(f->dead, (size_t)cap * sizeof *d);
        if (!d) return;
        f->dead = d, f->capdead = cap;
    }
    f->dead[f->ndead].obj = obj, f->dead[f->ndead].h = h;
    f->ndead++;
}
static void bury_now(frame_t *f) {
    for (int i = 0; i < f->ndead; i++) {
        if (f->dead[i].obj) IUnknown_Release(f->dead[i].obj);
        buf_t *b = B(f->dead[i].h);
        if (b) memset(b, 0, sizeof *b);
    }
    f->ndead = 0;
}

/* ---- what the device has been asked for ---- */
static struct {
    gfx_texture color[GFX_MAX_TARGETS], depth;
    uint32_t crtv[GFX_MAX_TARGETS], ddsv;      /* targets as views: their own RTV and DSV (0: the texture's) */
    UINT csub[GFX_MAX_TARGETS];                /* the subresource each target is */
    int tw, th;                                /* their size (0: the first target's) */
    int ncolor;
    unsigned stencil_ref;
    int vx, vy, vw, vh;
    float zn, zf;
    int scissor, sx, sy, sw, sh;
    float bcolor[4];
    int pipe;
    struct { gfx_texture t; gfx_sampler s; } tex[SLOTS];
    float consts[GFX_CONST_STAGES][1024][4];
    int nconsts[GFX_CONST_STAGES];
    uint32_t version[GFX_CONST_STAGES];
} g_want;
/* what the command list has been told (all of it forgotten when a list begins) */
static struct {
    int root;                                  /* 1: Direct3D 9's root signature, 2: the blit's; 0: none yet */
    ID3D12PipelineState *pso;
    int topo;
    int targets_ok;
    UINT nrtv;
    SIZE_T rtv[GFX_MAX_TARGETS], dsv;
    int vp_ok, sc_ok, bf_ok, sref_ok;
    D3D12_VIEWPORT vp;
    D3D12_RECT sc;
    float bf[4];
    unsigned sref;
    uint32_t sent_version[GFX_CONST_STAGES];   /* + 1: 0 none in this list */
    D3D12_GPU_VIRTUAL_ADDRESS cbv[GFX_CONST_STAGES];
    int cbv_ok[GFX_CONST_STAGES];
    uint32_t tab_serial[SLOTS];                /* the textures the table holds, by serial (0: none) */
    int tab_n;                                 /* descriptors it has (0: no table in this list) */
    UINT64 tab;
    int tab_ok;
    int set, set_ok;                           /* the sampler set (-1: none) */
    uint32_t vb_ok;
    D3D12_VERTEX_BUFFER_VIEW vb[CONST_SLOT + 1];
    int ib_ok;
    D3D12_INDEX_BUFFER_VIEW ib;
} g_cur;
static void reset_state(void) {
    memset(&g_cur, 0, sizeof g_cur);
    g_cur.set = -1, g_cur.topo = -1;
}
/* 1x1 black, a 2D texture, a cube and a volume, and a depth texture (at 1:
 * lit) for a shadow sampler: what a shader's sampler reads when the draw
 * gives it nothing, or something of another kind. */
static gfx_texture g_dummy[4];
static gfx_buffer g_vertex_constants;          /* (0,0,0,1) as floats, then as integers: inputs a layout leaves out */
static uint32_t g_scratch_rtv;                 /* an RTV made for one command (read as the command is recorded) */
static uint32_t g_null_rtv[GFX_FMT_COUNT];     /* a missing target, of each format */
static int is_target(gfx_texture h) {
    for (int c = 0; c < g_want.ncolor; c++) if (g_want.color[c] == h) return 1;
    return h == g_want.depth;
}

/* ---- submissions ---- */
static void drain_info(void) {
    static int said;
    UINT64 n = ID3D12InfoQueue_GetNumStoredMessages(g_info);
    for (UINT64 i = 0; i < n; i++) {
        SIZE_T len = 0;
        if (FAILED(ID3D12InfoQueue_GetMessage(g_info, i, NULL, &len)) || !len) continue;
        D3D12_MESSAGE *m = malloc(len);
        if (!m) break;
        if (SUCCEEDED(ID3D12InfoQueue_GetMessage(g_info, i, m, &len)) && m->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
            static const char *const sev[] = { "corruption", "error", "warning" };
            if (said < 4000) fprintf(stderr, "[d3d12] %s: %s\n", sev[m->Severity], m->pDescription);
            else if (said == 4000) fprintf(stderr, "[d3d12] (the debug layer's other messages are not shown)\n");
            said++;
        }
        free(m);
    }
    ID3D12InfoQueue_ClearStoredMessages(g_info);
}
static void device_lost(void) {
    static int said;
    if (!said++) fprintf(stderr, "[d3d12] the device was lost (HRESULT 0x%08lX)\n", (unsigned long)ID3D12Device_GetDeviceRemovedReason(g_dev));
}
static void wait_fence(uint64_t v) {
    UINT64 done = ID3D12Fence_GetCompletedValue(g_fence);
    if (done == UINT64_MAX) { device_lost(); return; }
    if (done >= v) return;
    if (SUCCEEDED(ID3D12Fence_SetEventOnCompletion(g_fence, v, g_fence_event))) WaitForSingleObject(g_fence_event, INFINITE);
}

#define MAX_BARRIERS 64
static D3D12_RESOURCE_BARRIER g_bar[MAX_BARRIERS];
static int g_nbar;
static void flush_barriers(void) {
    if (g_nbar) ID3D12GraphicsCommandList_ResourceBarrier(g_list, (UINT)g_nbar, g_bar), g_nbar = 0;
}

/* ---- occlusion queries ----
 * A query lives within one command list; a Direct3D 9 one may run across a
 * submission (a read-back in between). So a query counts in segments: a slot
 * of the heap for each list it is counting in, resolved into the read-back
 * buffer as it ends and summed when read. Slots are taken in turn. */
#define QSLOTS 4096
#define QSEGS 8
typedef struct { int used, counting, open, ended, nseg; uint32_t seg[QSEGS]; uint64_t fence; } qry_t;
#define MAX_QRY 1024
static qry_t g_qry[MAX_QRY];
static int g_nqry;
static ID3D12QueryHeap *g_qheap;
static ID3D12Resource *g_qbuf;
static const uint64_t *g_qmap;
static uint32_t g_qnext;
static gfx_query g_counting;
static void query_open(void) {                 /* the counting query's next segment begins */
    qry_t *q = g_counting ? &g_qry[g_counting - 1] : NULL;
    if (!q || q->open || q->nseg >= QSEGS) return;
    uint32_t s = g_qnext++ % QSLOTS;
    ID3D12GraphicsCommandList_BeginQuery(g_list, g_qheap, D3D12_QUERY_TYPE_OCCLUSION, s);
    q->seg[q->nseg++] = s, q->open = 1;
}
static void query_close(void) {                /* the list ends: so does the counting query's segment */
    qry_t *q = g_counting ? &g_qry[g_counting - 1] : NULL;
    if (!q || !q->open) return;
    uint32_t s = q->seg[q->nseg - 1];
    ID3D12GraphicsCommandList_EndQuery(g_list, g_qheap, D3D12_QUERY_TYPE_OCCLUSION, s);
    ID3D12GraphicsCommandList_ResolveQueryData(g_list, g_qheap, D3D12_QUERY_TYPE_OCCLUSION, s, 1, g_qbuf, (UINT64)s * 8);
    q->open = 0;
}

/* The command list of the frame, begun when it is not already (after the
 * frame's last submission has finished, whose rings and dead are then free). */
static ID3D12GraphicsCommandList *cmd(void) {
    frame_t *f = F;
    if (!f->recording) {
        if (f->submitted) wait_fence(f->fence), f->submitted = 0;
        if (!g_keep_rings) {
            bury_now(f);
            for (int k = 0; k < R_KINDS; k++) {
                ring_t *r = &f->ring[k];
                /* Buffers a burst chained on (a load's textures), given back once a
                 * frame needs no more than two again: upload memory is mapped into a
                 * 32-bit process's address space. (r->cur: the last buffer it used.) */
                if (r->nchunk > 4 && r->cur < 2) {
                    for (int i = 2; i < r->nchunk; i++) {
                        buf_t *b = B(r->chunk[i].h);
                        if (b) memset(b, 0, sizeof *b);
                        ID3D12Resource_Release(r->chunk[i].res);
                        memset(&r->chunk[i], 0, sizeof r->chunk[i]);
                    }
                    r->nchunk = 2;
                }
                r->at = 0, r->cur = 0;
            }
        }
        f->srv_at = 0;
        ID3D12CommandAllocator_Reset(f->alloc);
        ID3D12GraphicsCommandList_Reset(g_list, f->alloc, NULL);
        ID3D12DescriptorHeap *heaps[2] = { g_gsrv.heap, g_gsmp.heap };
        ID3D12GraphicsCommandList_SetDescriptorHeaps(g_list, 2, heaps);
        f->recording = 1;
        reset_state();
        query_open();
    }
    return g_list;
}
static void submit(void) {
    frame_t *f = F;
    if (!f->recording) return;
    query_close();
    flush_barriers();
    HRESULT hr = ID3D12GraphicsCommandList_Close(g_list);
    if (FAILED(hr)) fprintf(stderr, "[d3d12] a command list did not close (HRESULT 0x%08lX)\n", (unsigned long)hr);
    ID3D12CommandList *l = (ID3D12CommandList *)g_list;
    ID3D12CommandQueue_ExecuteCommandLists(g_queue, 1, &l);
    ID3D12CommandQueue_Signal(g_queue, g_fence, ++g_fence_next);
    f->fence = g_fence_next, f->recording = 0, f->submitted = 1;
    if (g_info) drain_info();
}
static void submit_and_wait(void) {
    submit();
    frame_t *f = F;
    if (f->submitted) wait_fence(f->fence), f->submitted = 0;
}
/* In the middle of a draw, when a heap has no room: what is recorded goes and
 * is waited for (everything in flight), and the list begins again with what
 * the rings already hold for this draw left where it is. */
static void flush_keep(void) {
    submit();
    wait_fence(g_fence_next);
    for (int i = 0; i < FRAMES; i++) g_frame[i].submitted = g_frame[i].recording ? g_frame[i].submitted : 0;
    g_keep_rings = 1;
    cmd();
    g_keep_rings = 0;
}

/* Barriers wait in a batch until the next command. One for a subresource
 * that already has one waiting is folded into it (A to B, then B to C: A to
 * C; back to A: none), so a batch never moves one part twice. */
static void barrier(ID3D12Resource *r, UINT sub, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
    cmd();
    for (int i = 0; i < g_nbar; i++) {
        D3D12_RESOURCE_TRANSITION_BARRIER *t = &g_bar[i].Transition;
        if (t->pResource != r || t->Subresource != sub || t->StateAfter != from) continue;
        if (t->StateBefore == to) memmove(&g_bar[i], &g_bar[i + 1], (size_t)(g_nbar - i - 1) * sizeof g_bar[0]), g_nbar--;
        else t->StateAfter = to;
        return;
    }
    if (g_nbar == MAX_BARRIERS) flush_barriers();
    D3D12_RESOURCE_BARRIER *b = &g_bar[g_nbar++];
    memset(b, 0, sizeof *b);
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, b->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b->Transition.pResource = r, b->Transition.Subresource = sub;
    b->Transition.StateBefore = from, b->Transition.StateAfter = to;
}
/* The whole texture into a state: one barrier when its parts are all in one. */
static void to_state(tex_t *t, D3D12_RESOURCE_STATES to) {
    if (t->nsub == 1) {
        if (t->state1 != to) barrier(t->res, ALL_SUBS, t->state1, to), t->state1 = to;
        return;
    }
    int same = 1;
    for (int i = 1; i < t->nsub && same; i++) same = t->state[i] == t->state[0];
    if (same) {
        if (t->state[0] == to) return;
        barrier(t->res, ALL_SUBS, t->state[0], to);
        for (int i = 0; i < t->nsub; i++) t->state[i] = to;
        return;
    }
    for (int i = 0; i < t->nsub; i++)
        if (t->state[i] != to) barrier(t->res, (UINT)i, t->state[i], to), t->state[i] = to;
}
/* One subresource (a level of a layer) into a state; the rest as they are. */
static void sub_to_state(tex_t *t, UINT sub, D3D12_RESOURCE_STATES to) {
    if (t->nsub == 1 || sub >= (UINT)t->nsub) { to_state(t, to); return; }
    if (t->state[sub] != to) barrier(t->res, sub, t->state[sub], to), t->state[sub] = to;
}
static UINT sub_of(const tex_t *t, int level, int layer) {
    return (UINT)level + (UINT)(t->type == GFX_TEX_3D ? 0 : layer) * (UINT)t->levels;
}

/* ---- rings ---- */
typedef struct { ID3D12Resource *res; UINT64 off; uint8_t *p; D3D12_GPU_VIRTUAL_ADDRESS va; gfx_buffer h; } slice_t;
static int chunk_make(int k, chunk_t *c, UINT64 size) {
    c->res = make_buffer(D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!c->res) return -1;
    D3D12_RANGE none = { 0, 0 };
    void *map = NULL;
    if (FAILED(ID3D12Resource_Map(c->res, 0, &none, &map))) { ID3D12Resource_Release(c->res); c->res = NULL; return -1; }
    c->map = (uint8_t *)map, c->va = ID3D12Resource_GetGPUVirtualAddress(c->res);
    c->h = k == R_VERTEX || k == R_INDEX || k == R_UNIFORM ? stream_handle(c->res, c->map, size) : 0;
    return 0;
}
/* More than a ring's buffer holds: a buffer of its own, released with the frame. */
static int big_put(int k, const void *src, UINT64 n, slice_t *s) {
    chunk_t c;
    if (chunk_make(k, &c, n + (k == R_UNIFORM ? UNIFORM_SLACK : 0)) != 0) { fprintf(stderr, "[d3d12] no memory for %llu bytes\n", (unsigned long long)n); return -1; }
    if (src) memcpy(c.map, src, (size_t)n);
    bury((IUnknown *)c.res, c.h);
    s->res = c.res, s->off = 0, s->p = c.map, s->va = c.va, s->h = c.h;
    return 0;
}
static int ring_put(int k, const void *src, UINT64 n, UINT64 align, slice_t *s) {
    cmd();
    ring_t *r = &F->ring[k];
    UINT64 room = g_ring_size[k] - (k == R_UNIFORM ? UNIFORM_SLACK : 0);
    if (!align) align = 1;
    if (n > room) return big_put(k, src, n, s);
    UINT64 at = (r->at + align - 1) / align * align;
    if (at + n > room) {
        if (r->cur + 1 >= CHUNKS) return big_put(k, src, n, s);
        if (r->cur + 1 >= r->nchunk) {
            if (chunk_make(k, &r->chunk[r->nchunk], g_ring_size[k]) != 0) { fprintf(stderr, "[d3d12] no memory for a ring\n"); return -1; }
            r->nchunk++;
        }
        r->cur++, at = 0;
    }
    chunk_t *c = &r->chunk[r->cur];
    if (src) memcpy(c->map + at, src, (size_t)n);
    r->at = at + n;
    s->res = c->res, s->off = at, s->p = c->map + at, s->va = c->va + at, s->h = c->h;
    return 0;
}

/* ---- formats ---- */
typedef struct { DXGI_FORMAT res, srv, rtv, dsv; } fmt_t;
static fmt_t fmt_of(gfx_format f) {
    fmt_t r = { DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN };
    DXGI_FORMAT c;
    switch (f) {
    /* depth: typeless, so that it can be read as well (as its depth alone) */
    case GFX_FMT_D16: r.res = DXGI_FORMAT_R16_TYPELESS, r.srv = DXGI_FORMAT_R16_UNORM, r.dsv = DXGI_FORMAT_D16_UNORM; return r;
    case GFX_FMT_D24S8: r.res = DXGI_FORMAT_R24G8_TYPELESS, r.srv = DXGI_FORMAT_R24_UNORM_X8_TYPELESS, r.dsv = DXGI_FORMAT_D24_UNORM_S8_UINT; return r;
    case GFX_FMT_D32F: r.res = DXGI_FORMAT_R32_TYPELESS, r.srv = DXGI_FORMAT_R32_FLOAT, r.dsv = DXGI_FORMAT_D32_FLOAT; return r;
    case GFX_FMT_D32FS8: r.res = DXGI_FORMAT_R32G8X24_TYPELESS, r.srv = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, r.dsv = DXGI_FORMAT_D32_FLOAT_S8X24_UINT; return r;
    case GFX_FMT_RGBA8: case GFX_FMT_RGBA4: c = DXGI_FORMAT_R8G8B8A8_UNORM; break;   /* (four bits a channel: widened on the way) */
    case GFX_FMT_BC1: c = DXGI_FORMAT_BC1_UNORM; break;
    case GFX_FMT_BC2: c = DXGI_FORMAT_BC2_UNORM; break;
    case GFX_FMT_BC3: c = DXGI_FORMAT_BC3_UNORM; break;
    case GFX_FMT_BC4: c = DXGI_FORMAT_BC4_UNORM; break;
    case GFX_FMT_BC5: c = DXGI_FORMAT_BC5_UNORM; break;
    case GFX_FMT_RGBA16F: c = DXGI_FORMAT_R16G16B16A16_FLOAT; break;
    case GFX_FMT_RG16F: c = DXGI_FORMAT_R16G16_FLOAT; break;
    case GFX_FMT_R16F: c = DXGI_FORMAT_R16_FLOAT; break;
    case GFX_FMT_RGBA32F: c = DXGI_FORMAT_R32G32B32A32_FLOAT; break;
    case GFX_FMT_RG32F: c = DXGI_FORMAT_R32G32_FLOAT; break;
    case GFX_FMT_R32F: c = DXGI_FORMAT_R32_FLOAT; break;
    case GFX_FMT_RGB10A2: c = DXGI_FORMAT_R10G10B10A2_UNORM; break;          /* R in the low bits */
    case GFX_FMT_RGBA16: c = DXGI_FORMAT_R16G16B16A16_UNORM; break;
    case GFX_FMT_RG16: c = DXGI_FORMAT_R16G16_UNORM; break;
    case GFX_FMT_R16: c = DXGI_FORMAT_R16_UNORM; break;
    case GFX_FMT_R8: c = DXGI_FORMAT_R8_UNORM; break;
    case GFX_FMT_RG8: c = DXGI_FORMAT_R8G8_UNORM; break;
    case GFX_FMT_BGRA8: c = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    case GFX_FMT_RGBA8_SRGB: c = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; break;
    case GFX_FMT_BGRA8_SRGB: c = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; break;
    case GFX_FMT_BC1_SRGB: c = DXGI_FORMAT_BC1_UNORM_SRGB; break;
    case GFX_FMT_BC2_SRGB: c = DXGI_FORMAT_BC2_UNORM_SRGB; break;
    case GFX_FMT_BC3_SRGB: c = DXGI_FORMAT_BC3_UNORM_SRGB; break;
    case GFX_FMT_BC6H: c = DXGI_FORMAT_BC6H_UF16; break;
    case GFX_FMT_BC7: c = DXGI_FORMAT_BC7_UNORM; break;
    case GFX_FMT_BC7_SRGB: c = DXGI_FORMAT_BC7_UNORM_SRGB; break;
    case GFX_FMT_R11G11B10F: c = DXGI_FORMAT_R11G11B10_FLOAT; break;        /* R in the low bits */
    case GFX_FMT_RGBA8_SNORM: c = DXGI_FORMAT_R8G8B8A8_SNORM; break;
    case GFX_FMT_RG8_SNORM: c = DXGI_FORMAT_R8G8_SNORM; break;
    case GFX_FMT_R8UI: c = DXGI_FORMAT_R8_UINT; break;
    case GFX_FMT_RGBA8UI: c = DXGI_FORMAT_R8G8B8A8_UINT; break;
    case GFX_FMT_R16UI: c = DXGI_FORMAT_R16_UINT; break;
    case GFX_FMT_RGBA16UI: c = DXGI_FORMAT_R16G16B16A16_UINT; break;
    case GFX_FMT_R32UI: c = DXGI_FORMAT_R32_UINT; break;
    case GFX_FMT_RG32UI: c = DXGI_FORMAT_R32G32_UINT; break;
    case GFX_FMT_RGBA32UI: c = DXGI_FORMAT_R32G32B32A32_UINT; break;
    case GFX_FMT_R32I: c = DXGI_FORMAT_R32_SINT; break;
    case GFX_FMT_RGBA32I: c = DXGI_FORMAT_R32G32B32A32_SINT; break;
    default: return r;
    }
    r.res = r.srv = r.rtv = c;
    return r;
}
/* The swizzle a sampled texture is read through, as the SRV's mapping. */
static UINT mapping_of(const uint8_t *swz) {
    static const UINT m[7] = { 0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1,
                               D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2, D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3,
                               D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 };
    UINT c[4];
    for (int i = 0; i < 4; i++) c[i] = swz && swz[i] && swz[i] < 7 ? m[swz[i]] : (UINT)i;
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(c[0], c[1], c[2], c[3]);
}

/* ---- samplers, by what they do ---- */
static struct { gfx_sampler s; uint32_t id; } g_samplers[CPU_SAMPLERS];
static int g_nsamplers;
static uint32_t g_default_sampler;             /* what a slot no program reads holds */
/* A sampler of the CPU heap for a gfx_sampler: one with no levels to choose
 * from reads its one level; a shadow slot's compares (the HLSL declares a
 * SamplerComparisonState there), any other slot's does not. */
static uint32_t sampler_for(const gfx_sampler *s, int levels, int shadow) {
    gfx_sampler k = *s;
    if (levels <= 1) k.mip = GFX_MIP_NONE;
    k.compare = (uint8_t)(shadow ? (k.compare ? k.compare : 1 + GFX_CMP_LEQUAL) : 0);
    for (int i = 0; i < g_nsamplers; i++) if (!memcmp(&g_samplers[i].s, &k, sizeof k)) return g_samplers[i].id;
    D3D12_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof sd);
    D3D12_FILTER_REDUCTION_TYPE red = k.compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    if (k.aniso > 1) sd.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(red), sd.MaxAnisotropy = k.aniso > 16 ? 16 : k.aniso;
    else {
        sd.Filter = D3D12_ENCODE_BASIC_FILTER(k.min == GFX_FILTER_LINEAR ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                              k.mag == GFX_FILTER_LINEAR ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                              k.mip == GFX_MIP_LINEAR ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT, red);
        sd.MaxAnisotropy = 1;
    }
    static const D3D12_TEXTURE_ADDRESS_MODE wrap[4] = { D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
                                                        D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_BORDER };
    sd.AddressU = wrap[k.u & 3], sd.AddressV = wrap[k.v & 3], sd.AddressW = wrap[k.w & 3];
    sd.MipLODBias = k.lod_bias > 15.99f ? 15.99f : k.lod_bias < -16.0f ? -16.0f : k.lod_bias;
    sd.ComparisonFunc = k.compare ? (D3D12_COMPARISON_FUNC)k.compare : D3D12_COMPARISON_FUNC_NEVER;   /* (1 + GFX_CMP_* is Direct3D's) */
    if (k.border == GFX_BORDER_BLACK) sd.BorderColor[3] = 1.0f;
    else if (k.border == GFX_BORDER_WHITE) sd.BorderColor[0] = sd.BorderColor[1] = sd.BorderColor[2] = sd.BorderColor[3] = 1.0f;
    sd.MinLOD = k.lod_limits && k.min_lod > 0.0f ? k.min_lod : 0.0f;
    /* (no mips: the one level from min_lod, as Vulkan's backend has it) */
    sd.MaxLOD = k.mip == GFX_MIP_NONE ? sd.MinLOD + 0.25f : k.lod_limits ? (k.max_lod > sd.MinLOD ? k.max_lod : sd.MinLOD) : D3D12_FLOAT32_MAX;
    uint32_t id = heap_take(&g_smp);
    if (!id) return g_default_sampler;
    ID3D12Device_CreateSampler(g_dev, &sd, cpu_at(&g_smp, id));
    if (g_nsamplers < CPU_SAMPLERS) g_samplers[g_nsamplers].s = k, g_samplers[g_nsamplers].id = id, g_nsamplers++;
    return id;
}
/* Sets of twenty in the shader-visible heap, by what they hold. One is
 * written again only once the submissions that read it have finished. */
static struct { uint16_t smp[SLOTS]; uint32_t hash; uint64_t last; int used; } g_sets[SETS];
static int sampler_set(const uint16_t *smp) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < SLOTS; i++) h = (h ^ smp[i]) * 16777619u;
    for (int i = 0; i < SETS; i++)
        if (g_sets[i].used && g_sets[i].hash == h && !memcmp(g_sets[i].smp, smp, sizeof g_sets[i].smp)) {
            g_sets[i].last = g_fence_next + 1;
            return i;
        }
    /* a set never made, else the one read longest ago */
    UINT64 done = ID3D12Fence_GetCompletedValue(g_fence);
    int pick = 0;
    for (int i = 0; i < SETS; i++) {
        if (!g_sets[i].used) { pick = i; break; }
        if (g_sets[i].last < g_sets[pick].last) pick = i;
    }
    if (g_sets[pick].used && g_sets[pick].last > done) {   /* every set may still be read: wait for them all */
        static int said;
        if (!said++) fprintf(stderr, "[d3d12] more than %d different sets of samplers in flight: waiting for the GPU\n", SETS);
        flush_keep();
    }
    for (int u = 0; u < SLOTS; u++)
        ID3D12Device_CopyDescriptorsSimple(g_dev, 1, cpu_at(&g_gsmp, (uint32_t)(pick * SLOTS + u)), cpu_at(&g_smp, smp[u]),
                                           D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    memcpy(g_sets[pick].smp, smp, sizeof g_sets[pick].smp);
    g_sets[pick].hash = h, g_sets[pick].used = 1, g_sets[pick].last = g_fence_next + 1;
    return pick;
}
/* n descriptors of the frame's part of the shader-visible heap. */
static uint32_t srv_take(uint32_t n) {
    if (F->srv_at + n > FRAME_SRVS) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d12] a frame used more than %d texture descriptors: waiting for the GPU\n", FRAME_SRVS);
        flush_keep();
    }
    uint32_t base = (uint32_t)g_fi * FRAME_SRVS + F->srv_at;
    F->srv_at += n;
    return base;
}

/* ---- opening ---- */
static gfx_texture d12_texture_create(const gfx_texture_desc *d);
static void d12_texture_upload(gfx_texture h, int level, int layer, int x, int y, int w, int hh, const void *px, int row_bytes);
static gfx_buffer d12_buffer_create(gfx_buffer_kind k, size_t size, const void *data);
static void d12_drawable_size(int *w, int *h);
static int compile_hlsl(const char *hlsl, gfx_stage st, const void **code, SIZE_T *size);

static int pick_adapter(void) {
    IDXGIFactory6 *f6 = NULL;
    IDXGIAdapter1 *a = NULL;
    /* the highest-performance hardware adapter that makes a device */
    if (SUCCEEDED(IDXGIFactory4_QueryInterface(g_factory, &IID_IDXGIFactory6, (void **)&f6)) && f6) {
        for (UINT i = 0; !g_dev && SUCCEEDED(IDXGIFactory6_EnumAdapterByGpuPreference(f6, i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                                                                                         &IID_IDXGIAdapter1, (void **)&a)); i++) {
            DXGI_ADAPTER_DESC1 ad;
            if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &ad)) && !(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
                SUCCEEDED(D3D12CreateDevice((IUnknown *)a, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&g_dev))) {
                g_adapter = a;
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, g_adapter_name, sizeof g_adapter_name, NULL, NULL);
                break;
            }
            IDXGIAdapter1_Release(a);
        }
        IDXGIFactory6_Release(f6);
    }
    for (UINT i = 0; !g_dev && IDXGIFactory4_EnumAdapters1(g_factory, i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 ad;
        if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &ad)) && !(ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
            SUCCEEDED(D3D12CreateDevice((IUnknown *)a, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&g_dev))) {
            g_adapter = a;
            WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, g_adapter_name, sizeof g_adapter_name, NULL, NULL);
            break;
        }
        IDXGIAdapter1_Release(a);
    }
    if (!g_dev) { snprintf(g_error, sizeof g_error, "no Direct3D 12 adapter (feature level 11.0)"); return -1; }
    return 0;
}
static int make_root(const D3D12_ROOT_SIGNATURE_DESC *rd, ID3D12RootSignature **out) {
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3D12SerializeRootSignature(rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err);
    if (FAILED(hr)) {
        snprintf(g_error, sizeof g_error, "no root signature: %s", err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        return -1;
    }
    if (err) ID3D10Blob_Release(err);
    hr = ID3D12Device_CreateRootSignature(g_dev, 0, ID3D10Blob_GetBufferPointer(blob), ID3D10Blob_GetBufferSize(blob),
                                          &IID_ID3D12RootSignature, (void **)out);
    ID3D10Blob_Release(blob);
    return failed(hr, "no root signature") ? -1 : 0;
}
static int make_roots(void) {
    /* Direct3D 9's: b0 (vertex), b1 (pixel) by address; t0..t19 and s0..s19 as tables */
    D3D12_DESCRIPTOR_RANGE srvs = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, SLOTS, 0, 0, 0 };
    D3D12_DESCRIPTOR_RANGE smps = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, SLOTS, 0, 0, 0 };
    D3D12_ROOT_PARAMETER rp[4];
    memset(rp, 0, sizeof rp);
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, rp[0].Descriptor.ShaderRegister = 0;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV, rp[1].Descriptor.ShaderRegister = 1;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, rp[2].DescriptorTable.NumDescriptorRanges = 1;
    rp[2].DescriptorTable.pDescriptorRanges = &srvs, rp[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, rp[3].DescriptorTable.NumDescriptorRanges = 1;
    rp[3].DescriptorTable.pDescriptorRanges = &smps, rp[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rd = { 4, rp, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT };
    if (make_root(&rd, &g_root) != 0) return -1;
    /* the blit's: eight constants (b0), one SRV (t0), a nearest and a linear sampler (s0, s1) */
    D3D12_DESCRIPTOR_RANGE one = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
    D3D12_ROOT_PARAMETER bp[2];
    memset(bp, 0, sizeof bp);
    bp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, bp[0].Constants.Num32BitValues = 8;
    bp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    bp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, bp[1].DescriptorTable.NumDescriptorRanges = 1;
    bp[1].DescriptorTable.pDescriptorRanges = &one, bp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC ss[2];
    memset(ss, 0, sizeof ss);
    for (int i = 0; i < 2; i++) {
        ss[i].Filter = i ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
        ss[i].AddressU = ss[i].AddressV = ss[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss[i].MaxAnisotropy = 1, ss[i].ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        ss[i].BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK, ss[i].MaxLOD = D3D12_FLOAT32_MAX;
        ss[i].ShaderRegister = (UINT)i, ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC bd = { 2, bp, 2, ss, D3D12_ROOT_SIGNATURE_FLAG_NONE };
    return make_root(&bd, &g_root_blit);
}

/* The blit: a quad over the viewport (the target rectangle), reading a
 * rectangle of one level and layer of a texture (u_src: where, in 0..1). */
static const char g_blit_vs[] =
    "cbuffer B : register(b0) { float4 u_src; float4 u_misc; };\n"
    "void main(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {\n"
    "    float2 q = float2(id & 1, id >> 1);\n"
    "    pos = float4(q.x * 2.0 - 1.0, 1.0 - q.y * 2.0, 0.0, 1.0);\n"
    "    uv = u_src.xy + q * u_src.zw;\n"
    "}\n";
static const char g_blit_ps[] =
    "cbuffer B : register(b0) { float4 u_src; float4 u_misc; };\n"
    "Texture2DArray<float4> u_tex : register(t0);\n"
    "SamplerState u_nearest : register(s0);\n"
    "SamplerState u_linear : register(s1);\n"
    "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    "    if (u_misc.x != 0.0) return u_tex.SampleLevel(u_linear, float3(uv, 0.0), 0.0);\n"
    "    return u_tex.SampleLevel(u_nearest, float3(uv, 0.0), 0.0);\n"
    "}\n";
static const void *g_blit_code[2];
static SIZE_T g_blit_size[2];

static IDXGISwapChain3 *g_swap;
#define SWAP_BUFFERS 3
static ID3D12Resource *g_back[SWAP_BUFFERS];
static uint32_t g_back_rtv[SWAP_BUFFERS];
static int g_swap_w, g_swap_h;
static int swapchain_size(int w, int h);

static int d12_open(const gfx_open_desc *d) {
    g_cfg = *d;
    g_cache_dir[0] = 0;
    if (d->cache_dir && strlen(d->cache_dir) + 1 < sizeof g_cache_dir) strcpy(g_cache_dir, d->cache_dir);
    if (!d->headless) {
        if (!d->window || !IsWindow((HWND)d->window)) { snprintf(g_error, sizeof g_error, "no window to draw into"); goto fail; }
        g_hwnd = (HWND)d->window;
    }
    const char *want_debug = getenv("GFX_D3D12_DEBUG");
    int debug = want_debug && want_debug[0] == '1';
    if (debug) {
        ID3D12Debug *dbg = NULL;
        if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&dbg)) && dbg) {
            ID3D12Debug_EnableDebugLayer(dbg);
            ID3D12Debug_Release(dbg);
            fprintf(stderr, "[d3d12] the debug layer is on\n");
        } else {
            fprintf(stderr, "[d3d12] no debug layer here (Windows' Graphics Tools, for 32-bit programs too): going on without it\n");
            debug = 0;
        }
    }
    HRESULT hr = CreateDXGIFactory2(debug ? DXGI_CREATE_FACTORY_DEBUG : 0, &IID_IDXGIFactory4, (void **)&g_factory);
    if (FAILED(hr) && debug) hr = CreateDXGIFactory2(0, &IID_IDXGIFactory4, (void **)&g_factory);
    if (failed(hr, "no DXGI factory")) goto fail;
    {
        IDXGIFactory5 *f5 = NULL;
        BOOL allow = FALSE;
        if (SUCCEEDED(IDXGIFactory4_QueryInterface(g_factory, &IID_IDXGIFactory5, (void **)&f5)) && f5) {
            if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow))) allow = FALSE;
            IDXGIFactory5_Release(f5);
        }
        g_tearing = allow != FALSE;
    }
    if (pick_adapter() != 0) goto fail;
    if (debug && SUCCEEDED(ID3D12Device_QueryInterface(g_dev, &IID_ID3D12InfoQueue, (void **)&g_info)) && g_info) {
        D3D12_MESSAGE_SEVERITY deny[2] = { D3D12_MESSAGE_SEVERITY_INFO, D3D12_MESSAGE_SEVERITY_MESSAGE };
        /* (a clear of a colour no resource was made for: Direct3D 9 clears to anything) */
        D3D12_MESSAGE_ID ids[2] = { D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
                                    D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE };
        D3D12_INFO_QUEUE_FILTER filter;
        memset(&filter, 0, sizeof filter);
        filter.DenyList.NumSeverities = 2, filter.DenyList.pSeverityList = deny;
        filter.DenyList.NumIDs = 2, filter.DenyList.pIDList = ids;
        ID3D12InfoQueue_PushStorageFilter(g_info, &filter);
    }
    D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0 };
    if (failed(ID3D12Device_CreateCommandQueue(g_dev, &qd, &IID_ID3D12CommandQueue, (void **)&g_queue), "no command queue")) goto fail;
    if (failed(ID3D12Device_CreateFence(g_dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&g_fence), "no fence")) goto fail;
    if (!(g_fence_event = CreateEventA(NULL, FALSE, FALSE, NULL))) { snprintf(g_error, sizeof g_error, "no event"); goto fail; }
    if (heap_make(&g_srv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, CPU_SRVS, 0) != 0 ||
        heap_make(&g_rtv, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, CPU_RTVS, 0) != 0 ||
        heap_make(&g_dsv, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, CPU_DSVS, 0) != 0 ||
        heap_make(&g_smp, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, CPU_SAMPLERS, 0) != 0 ||
        heap_make(&g_gsrv, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, FRAMES * FRAME_SRVS + SLOTS, 1) != 0 ||
        heap_make(&g_gsmp, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, SETS * SLOTS, 1) != 0)
        goto fail;
    for (int i = 0; i < FRAMES; i++) {
        frame_t *f = &g_frame[i];
        if (failed(ID3D12Device_CreateCommandAllocator(g_dev, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator, (void **)&f->alloc),
                   "no command allocator"))
            goto fail;
        for (int k = 0; k < R_KINDS; k++) {
            if (chunk_make(k, &f->ring[k].chunk[0], g_ring_size[k]) != 0) { snprintf(g_error, sizeof g_error, "no memory for the rings"); goto fail; }
            f->ring[k].nchunk = 1;
        }
    }
    if (failed(ID3D12Device_CreateCommandList(g_dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_frame[0].alloc, NULL,
                                              &IID_ID3D12GraphicsCommandList, (void **)&g_list), "no command list"))
        goto fail;
    ID3D12GraphicsCommandList_Close(g_list);
    if (make_roots() != 0) goto fail;
    {   /* from the system folder only: never a d3dcompiler_47.dll beside a game */
        HMODULE lib = LoadLibraryExA("d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        p_D3DCompile = lib ? (pD3DCompile)(void *)GetProcAddress(lib, "D3DCompile") : NULL;
        if (!p_D3DCompile) { snprintf(g_error, sizeof g_error, "no d3dcompiler_47.dll in the system folder"); goto fail; }
    }
    if (compile_hlsl(g_blit_vs, GFX_STAGE_VERTEX, &g_blit_code[0], &g_blit_size[0]) != 0 ||
        compile_hlsl(g_blit_ps, GFX_STAGE_FRAGMENT, &g_blit_code[1], &g_blit_size[1]) != 0) {
        snprintf(g_error, sizeof g_error, "the blit's shaders did not compile");
        goto fail;
    }
    /* what each format does here */
    for (int f = GFX_FMT_RGBA8; f < GFX_FMT_COUNT; f++) {
        fmt_t m = fmt_of((gfx_format)f);
        if (!m.res) continue;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs;
        memset(&fs, 0, sizeof fs);
        fs.Format = gfx_format_is_depth((gfx_format)f) ? m.dsv : m.srv;
        if (FAILED(ID3D12Device_CheckFeatureSupport(g_dev, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof fs))) continue;
        if (gfx_format_is_depth((gfx_format)f)) {
            if (fs.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) g_targets |= 1ull << f;
            continue;
        }
        /* integer formats are loaded, not filtered, and never blended */
        int in = gfx_format_integer((gfx_format)f);
        if ((fs.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) &&
            (fs.Support1 & (in ? D3D12_FORMAT_SUPPORT1_SHADER_LOAD : D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)))
            g_sampled |= 1ull << f;
        if ((fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) && (in || (fs.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE)) &&
            (g_sampled >> f & 1))
            g_targets |= 1ull << f;
    }
    {   /* occlusion queries, resolved into a buffer that stays mapped */
        D3D12_QUERY_HEAP_DESC qh = { D3D12_QUERY_HEAP_TYPE_OCCLUSION, QSLOTS, 0 };
        void *map = NULL;
        if (failed(ID3D12Device_CreateQueryHeap(g_dev, &qh, &IID_ID3D12QueryHeap, (void **)&g_qheap), "no query heap")) goto fail;
        if (!(g_qbuf = make_buffer(D3D12_HEAP_TYPE_READBACK, QSLOTS * 8, D3D12_RESOURCE_STATE_COPY_DEST)) ||
            FAILED(ID3D12Resource_Map(g_qbuf, 0, NULL, &map))) { snprintf(g_error, sizeof g_error, "no buffer for queries"); goto fail; }
        g_qmap = (const uint64_t *)map;
    }
    glslang_initialize_process();
    g_scratch_rtv = heap_take(&g_rtv);
    {
        gfx_sampler s;
        memset(&s, 0, sizeof s);
        s.aniso = 1;
        g_default_sampler = sampler_for(&s, 1, 0);
    }
    {
        gfx_texture_desc dd = { 1, 1, 1, GFX_FMT_D16, GFX_USE_DEPTH | GFX_USE_SAMPLED };
        g_dummy[3] = d12_texture_create(&dd);
    }
    for (int k = 0; k < 3; k++) {
        static const uint8_t black[4] = { 0, 0, 0, 255 };
        gfx_texture_desc dd = { 1, 1, 1, GFX_FMT_RGBA8, GFX_USE_SAMPLED, k, 1 };
        if ((g_dummy[k] = d12_texture_create(&dd)) != 0)
            for (int l = 0; l < (k == GFX_TEX_CUBE ? 6 : 1); l++) d12_texture_upload(g_dummy[k], 0, l, 0, 0, 1, 1, black, 4);
    }
    {
        static const float k[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        static const int32_t one[4] = { 0, 0, 0, 1 };
        uint8_t data[32];
        memcpy(data, k, 16), memcpy(data + 16, one, 16);
        g_vertex_constants = d12_buffer_create(GFX_BUF_VERTEX, sizeof data, data);
    }
    if (g_hwnd) {
        int w, h;
        d12_drawable_size(&w, &h);
        if (w > 0 && h > 0 && swapchain_size(w, h) != 0) goto fail;
    }
    g_open = 1;
    fprintf(stderr, "[d3d9] Direct3D 12, %s (%s)\n", g_adapter_name, d->headless ? "no window" : "window");
    return 0;
fail:
    fprintf(stderr, "[d3d12] %s\n", g_error[0] ? g_error : "could not open");
    return -1;
}

static int swapchain_size(int w, int h) {
    UINT flags = g_tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    HRESULT hr;
    if (!g_swap) {
        DXGI_SWAP_CHAIN_DESC1 sd;
        memset(&sd, 0, sizeof sd);
        sd.Width = (UINT)w, sd.Height = (UINT)h, sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;   /* plain 8-bit, not sRGB: the game's numbers are what it shows */
        sd.SampleDesc.Count = 1, sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, sd.BufferCount = SWAP_BUFFERS;
        sd.Scaling = DXGI_SCALING_STRETCH, sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        sd.Flags = flags;
        IDXGISwapChain1 *sc1 = NULL;
        hr = IDXGIFactory4_CreateSwapChainForHwnd(g_factory, (IUnknown *)g_queue, g_hwnd, &sd, NULL, NULL, &sc1);
        if (failed(hr, "no swapchain for the window")) return -1;
        hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&g_swap);
        IDXGISwapChain1_Release(sc1);
        if (failed(hr, "no IDXGISwapChain3")) return -1;
        /* the game and the host handle the window: no Alt+Enter, no changes of DXGI's own */
        IDXGIFactory4_MakeWindowAssociation(g_factory, g_hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    } else {
        submit();
        wait_fence(g_fence_next);              /* (nothing may still use the old buffers) */
        for (int i = 0; i < SWAP_BUFFERS; i++) if (g_back[i]) ID3D12Resource_Release(g_back[i]), g_back[i] = NULL;
        hr = IDXGISwapChain3_ResizeBuffers(g_swap, 0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, flags);
        if (FAILED(hr)) {
            fprintf(stderr, "[d3d12] the swapchain was not resized to %dx%d (HRESULT 0x%08lX)\n", w, h, (unsigned long)hr);
            IDXGISwapChain3_Release(g_swap);
            g_swap = NULL, g_swap_w = g_swap_h = 0;
            return -1;
        }
    }
    for (int i = 0; i < SWAP_BUFFERS; i++) {
        if (FAILED(IDXGISwapChain3_GetBuffer(g_swap, (UINT)i, &IID_ID3D12Resource, (void **)&g_back[i]))) return -1;
        if (!g_back_rtv[i]) g_back_rtv[i] = heap_take(&g_rtv);
        ID3D12Device_CreateRenderTargetView(g_dev, g_back[i], NULL, cpu_at(&g_rtv, g_back_rtv[i]));
    }
    g_swap_w = w, g_swap_h = h;
    return 0;
}

static void d12_caps(gfx_caps *c) {
    c->name = "Direct3D 12";
    c->lang = GFX_LANG_GLSL_VK450;
    c->flip_y = 0;                                     /* Direct3D's clip space, rows top first */
    c->z_minus1 = 0;
    c->max_texture = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    c->rgba4 = 0;                                      /* (no R4G4B4A4 in DXGI: kept as RGBA8) */
    c->max_targets = GFX_MAX_TARGETS;
    c->write_mask_each = 1;
    c->queries = 1, c->query_exact = 1;
    c->sampled = g_sampled, c->target = g_targets;
    c->views = 1;
    c->geometry = c->compute = c->storage = 0;         /* (Direct3D 10/11's: not here) */
    c->wireframe = c->depth_clamp = c->blend_each = c->depth_bias_clamp = 1;
    c->texel_buffers = 0;
    c->uniform_align = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
    c->lang11 = (gfx_lang)0;
    memset(c->binding_base, 0, sizeof c->binding_base);
}
static void *d12_window(void) { return NULL; }         /* the host's own: it has it */
static void d12_drawable_size(int *w, int *h) {
    RECT r;
    *w = *h = 0;
    if (g_hwnd && GetClientRect(g_hwnd, &r)) *w = r.right - r.left, *h = r.bottom - r.top;
}
static const char *d12_last_error(void) { return g_error; }
static void d12_leave(int waiting) { (void)waiting; }  /* nothing belongs to a thread */

/* ---- textures ---- */
static void make_rtv(tex_t *t, int level, int layer, D3D12_CPU_DESCRIPTOR_HANDLE at) {
    D3D12_RENDER_TARGET_VIEW_DESC rv;
    memset(&rv, 0, sizeof rv);
    rv.Format = t->rtv_fmt;
    if (t->layers > 1) {
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rv.Texture2DArray.MipSlice = (UINT)level, rv.Texture2DArray.FirstArraySlice = (UINT)layer, rv.Texture2DArray.ArraySize = 1;
    } else rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D, rv.Texture2D.MipSlice = (UINT)level;
    ID3D12Device_CreateRenderTargetView(g_dev, t->res, &rv, at);
}
static void make_dsv(tex_t *t, int level, int layer, D3D12_CPU_DESCRIPTOR_HANDLE at) {
    D3D12_DEPTH_STENCIL_VIEW_DESC dv;
    memset(&dv, 0, sizeof dv);
    dv.Format = t->dsv_fmt;
    if (t->layers > 1) {
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dv.Texture2DArray.MipSlice = (UINT)level, dv.Texture2DArray.FirstArraySlice = (UINT)layer, dv.Texture2DArray.ArraySize = 1;
    } else dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D, dv.Texture2D.MipSlice = (UINT)level;
    ID3D12Device_CreateDepthStencilView(g_dev, t->res, &dv, at);
}
static gfx_texture d12_texture_create(const gfx_texture_desc *d) {
    int i = new_slot(g_tex, sizeof g_tex[0], &g_ntex, MAX_TEX);
    if (i < 0) { fprintf(stderr, "[d3d12] out of textures\n"); return 0; }
    tex_t *t = &g_tex[i];
    memset(t, 0, sizeof *t);
    fmt_t f = fmt_of(d->fmt);
    if (!f.res) { fprintf(stderr, "[d3d12] no format here for gfx format %d\n", (int)d->fmt); return 0; }
    int depth = (d->use & GFX_USE_DEPTH) != 0;
    t->w = d->w > 0 ? d->w : 1, t->h = d->h > 0 ? d->h : 1, t->levels = d->levels > 0 ? d->levels : 1, t->gfmt = d->fmt, t->use = d->use;
    t->type = d->type == GFX_TEX_CUBE || (!depth && d->type == GFX_TEX_3D) ? d->type : GFX_TEX_2D;   /* (a depth cube: a shadow cube's stand-in) */
    t->layers = t->type == GFX_TEX_3D ? 1 : d->layers > 0 ? d->layers : t->type == GFX_TEX_CUBE ? 6 : 1;
    t->depth = t->type == GFX_TEX_3D && d->depth > 0 ? d->depth : 1;
    t->srv_fmt = f.srv, t->rtv_fmt = f.rtv, t->dsv_fmt = f.dsv;
    int target = !depth && (d->use & GFX_USE_TARGET) && t->type != GFX_TEX_3D;
    /* levels that generate_mips draws, one from the one before, where the format can be drawn into */
    int drawn_mips = !depth && !target && t->levels > 1 && t->type != GFX_TEX_3D && !gfx_format_compressed(d->fmt) &&
                     !gfx_format_integer(d->fmt) && (g_targets >> d->fmt & 1);
    int sampled = !depth || (d->use & GFX_USE_SAMPLED);
    D3D12_RESOURCE_DESC *rd = &t->rd;
    rd->Dimension = t->type == GFX_TEX_3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd->Alignment = 0, rd->Width = (UINT64)t->w, rd->Height = (UINT)t->h;
    rd->DepthOrArraySize = (UINT16)(t->type == GFX_TEX_3D ? t->depth : t->layers);
    rd->MipLevels = (UINT16)t->levels, rd->Format = f.res, rd->SampleDesc.Count = 1, rd->SampleDesc.Quality = 0;
    rd->Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd->Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | (sampled ? 0 : D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)
                      : target || drawn_mips ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    D3D12_RESOURCE_STATES init = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : target ? D3D12_RESOURCE_STATE_RENDER_TARGET
                                                                                    : D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1 };
    HRESULT hr = ID3D12Device_CreateCommittedResource(g_dev, &hp, D3D12_HEAP_FLAG_NONE, rd, init, NULL, &IID_ID3D12Resource, (void **)&t->res);
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d12] no %dx%d texture of format %d (HRESULT 0x%08lX)\n", t->w, t->h, (int)d->fmt, (unsigned long)hr);
        if (g_info) drain_info();
        t->res = NULL;
        return 0;
    }
    t->nsub = depth ? 1 : t->levels * t->layers;
    if (t->nsub > 1) {
        if (!(t->state = malloc((size_t)t->nsub * sizeof *t->state))) { ID3D12Resource_Release(t->res); return 0; }
        for (int s = 0; s < t->nsub; s++) t->state[s] = init;
    }
    t->state1 = init;
    if (sampled && (t->srv = heap_take(&g_srv)) != 0) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv;
        memset(&sv, 0, sizeof sv);
        sv.Format = f.srv;
        /* the swizzle a sampled texture reads through (a depth texture's spreads its depth) */
        sv.Shader4ComponentMapping = target ? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING : mapping_of(d->swizzle);
        if (t->type == GFX_TEX_3D) sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D, sv.Texture3D.MipLevels = (UINT)t->levels;
        else if (t->type == GFX_TEX_CUBE && t->layers > 6) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
            sv.TextureCubeArray.MipLevels = (UINT)t->levels, sv.TextureCubeArray.NumCubes = (UINT)(t->layers / 6);
        } else if (t->type == GFX_TEX_CUBE) sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE, sv.TextureCube.MipLevels = (UINT)t->levels;
        else if (t->layers > 1) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray.MipLevels = (UINT)t->levels, sv.Texture2DArray.ArraySize = (UINT)t->layers;
        } else sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D, sv.Texture2D.MipLevels = (UINT)t->levels;
        ID3D12Device_CreateShaderResourceView(g_dev, t->res, &sv, cpu_at(&g_srv, t->srv));
    }
    t->used = 1, t->serial = ++g_serial;
    if (target && (t->rtv = heap_take(&g_rtv)) != 0) make_rtv(t, 0, 0, cpu_at(&g_rtv, t->rtv));
    if (depth && (t->dsv = heap_take(&g_dsv)) != 0) make_dsv(t, 0, 0, cpu_at(&g_dsv, t->dsv));
    /* a target starts opaque black, a depth buffer cleared */
    if (target) {
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        cmd();
        for (int l = 0; l < t->levels; l++)
            for (int a = 0; a < t->layers; a++) {
                D3D12_CPU_DESCRIPTOR_HANDLE at = cpu_at(&g_rtv, g_scratch_rtv);
                if (l == 0 && a == 0 && t->rtv) at = cpu_at(&g_rtv, t->rtv);
                else make_rtv(t, l, a, at);
                ID3D12GraphicsCommandList_ClearRenderTargetView(g_list, at, black, 0, NULL);
            }
    } else if (depth && t->dsv) {
        cmd();
        ID3D12GraphicsCommandList_ClearDepthStencilView(g_list, cpu_at(&g_dsv, t->dsv),
                                                        D3D12_CLEAR_FLAG_DEPTH | (gfx_format_has_stencil(d->fmt) ? D3D12_CLEAR_FLAG_STENCIL : 0),
                                                        1.0f, 0, 0, NULL);
    }
    return (gfx_texture)(i + 1);
}
static void d12_texture_upload(gfx_texture h, int level, int layer, int x, int y, int w, int hh, const void *px, int row_bytes) {
    tex_t *t = T(h);
    if (!t || !px || w <= 0 || hh <= 0 || level < 0 || level >= t->levels || layer < 0 ||
        layer >= (t->type == GFX_TEX_3D ? t->depth : t->layers) || (t->use & GFX_USE_DEPTH))
        return;
    int block, bpp = gfx_format_bytes(t->gfmt, &block);
    if (!bpp) return;
    int widen = t->gfmt == GFX_FMT_RGBA4;              /* kept at eight bits: widened on the way */
    int bw = (w + block - 1) / block, rows = (hh + block - 1) / block;
    UINT tight = (UINT)bw * (UINT)(widen ? 4 : bpp);
    UINT pitch = (tight + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(UINT)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    slice_t s;
    if (ring_put(R_UPLOAD, NULL, (UINT64)pitch * (UINT64)rows, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &s) != 0) return;
    if (!widen && pitch == tight && (UINT)row_bytes == tight) memcpy(s.p, px, (size_t)pitch * (size_t)rows);   /* (rows already as the copy wants them) */
    else for (int r = 0; r < rows; r++) {
        const uint8_t *in = (const uint8_t *)px + (size_t)r * (size_t)row_bytes;
        uint8_t *o = s.p + (size_t)r * pitch;
        if (!widen) { memcpy(o, in, (size_t)(tight < (UINT)row_bytes || row_bytes <= 0 ? tight : (UINT)row_bytes)); continue; }
        for (int c = 0; c < w; c++) {
            uint16_t v;
            memcpy(&v, in + (size_t)c * 2, 2);
            uint8_t *p = o + (size_t)c * 4;
            p[0] = (uint8_t)((v >> 12) * 17), p[1] = (uint8_t)((v >> 8 & 15) * 17), p[2] = (uint8_t)((v >> 4 & 15) * 17), p[3] = (uint8_t)((v & 15) * 17);
        }
    }
    UINT sub = sub_of(t, level, layer);
    sub_to_state(t, sub, D3D12_RESOURCE_STATE_COPY_DEST);
    flush_barriers();
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst), memset(&src, 0, sizeof src);
    dst.pResource = t->res, dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, dst.SubresourceIndex = sub;
    src.pResource = s.res, src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint.Offset = s.off;
    /* (a compressed format's footprint is whole blocks, at a small level's edge too) */
    src.PlacedFootprint.Footprint.Format = t->rd.Format, src.PlacedFootprint.Footprint.Width = (UINT)(bw * block);
    src.PlacedFootprint.Footprint.Height = (UINT)(rows * block), src.PlacedFootprint.Footprint.Depth = 1;
    src.PlacedFootprint.Footprint.RowPitch = pitch;
    ID3D12GraphicsCommandList_CopyTextureRegion(g_list, &dst, (UINT)x, (UINT)y, (UINT)(t->type == GFX_TEX_3D ? layer : 0), &src, NULL);
}
/* A box of a subresource into the read-back buffer, waited for: its rows at `pitch`. */
static ID3D12Resource *g_readback;
static UINT64 g_readback_size;
static uint8_t *g_readback_map;
static const uint8_t *read_box(tex_t *t, UINT sub, DXGI_FORMAT fmt, int x, int y, int z, int bw, int bh, UINT pitch, int rows) {
    UINT64 n = (UINT64)pitch * (UINT64)rows;
    if (n > g_readback_size) {
        if (g_readback) bury((IUnknown *)g_readback, 0);
        g_readback = make_buffer(D3D12_HEAP_TYPE_READBACK, n, D3D12_RESOURCE_STATE_COPY_DEST);
        void *map = NULL;
        if (!g_readback || FAILED(ID3D12Resource_Map(g_readback, 0, NULL, &map))) { g_readback = NULL, g_readback_size = 0; return NULL; }
        g_readback_map = (uint8_t *)map, g_readback_size = n;
    }
    sub_to_state(t, sub, D3D12_RESOURCE_STATE_COPY_SOURCE);
    flush_barriers();
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst), memset(&src, 0, sizeof src);
    dst.pResource = g_readback, dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format = fmt, dst.PlacedFootprint.Footprint.Width = (UINT)bw;
    dst.PlacedFootprint.Footprint.Height = (UINT)bh, dst.PlacedFootprint.Footprint.Depth = 1, dst.PlacedFootprint.Footprint.RowPitch = pitch;
    src.pResource = t->res, src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, src.SubresourceIndex = sub;
    D3D12_BOX box = { (UINT)x, (UINT)y, (UINT)z, (UINT)(x + bw), (UINT)(y + bh), (UINT)(z + 1) };
    ID3D12GraphicsCommandList_CopyTextureRegion(g_list, &dst, 0, 0, 0, &src, &box);
    submit_and_wait();
    return g_readback_map;
}
static int d12_texture_read(gfx_texture h, int x, int y, int w, int hh, uint8_t *rgba) {
    tex_t *t = T(h);
    if (!t || (t->use & GFX_USE_DEPTH) || t->type != GFX_TEX_2D || t->gfmt != GFX_FMT_RGBA8 || w <= 0 || hh <= 0) return -1;
    UINT pitch = ((UINT)w * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(UINT)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    cmd();
    const uint8_t *p = read_box(t, 0, DXGI_FORMAT_R8G8B8A8_UNORM, x, y, 0, w, hh, pitch, hh);
    if (!p) return -1;
    for (int r = 0; r < hh; r++) memcpy(rgba + (size_t)r * (size_t)w * 4, p + (size_t)r * pitch, (size_t)w * 4);
    return 0;
}
static int d12_texture_read_raw(gfx_texture h, int level, int layer, int x, int y, int w, int hh, void *out, int row_bytes) {
    tex_t *t = T(h);
    int block, bytes = t ? gfx_format_bytes(t->gfmt, &block) : 0;
    if (!t || !bytes || level < 0 || level >= t->levels || w <= 0 || hh <= 0 || t->gfmt == GFX_FMT_D32FS8) return -1;
    if (t->gfmt == GFX_FMT_D16) bytes = 2;
    UINT sub = sub_of(t, level, layer);
    DXGI_FORMAT fmt = t->rd.Format;
    if (t->use & GFX_USE_DEPTH) {              /* the depth plane's own format */
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
        UINT nrows;
        UINT64 rsize, total;
        ID3D12Device_GetCopyableFootprints(g_dev, &t->rd, sub, 1, 0, &fp, &nrows, &rsize, &total);
        fmt = fp.Footprint.Format;
    }
    int rows = (hh + block - 1) / block, tight = (w + block - 1) / block * bytes;
    UINT pitch = ((UINT)tight + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(UINT)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    cmd();
    const uint8_t *p = read_box(t, sub, fmt, x, y, t->type == GFX_TEX_3D ? layer : 0, (w + block - 1) / block * block, rows * block, pitch, rows);
    if (!p) return -1;
    for (int r = 0; r < rows; r++)
        memcpy((uint8_t *)out + (size_t)r * (size_t)row_bytes, p + (size_t)r * pitch, (size_t)(tight < row_bytes ? tight : row_bytes));
    return 0;
}
static void d12_texture_destroy(gfx_texture h) {
    tex_t *t = T(h);
    if (!t) return;
    bury((IUnknown *)t->res, 0);
    heap_give(&g_srv, t->srv), heap_give(&g_rtv, t->rtv), heap_give(&g_dsv, t->dsv);
    free(t->state);
    for (int u = 0; u < SLOTS; u++) if (g_want.tex[u].t == h) g_want.tex[u].t = 0;
    for (int c = 0; c < g_want.ncolor; c++) if (g_want.color[c] == h) g_want.color[c] = 0;
    if (g_want.depth == h) g_want.depth = 0;
    g_cur.targets_ok = 0;                      /* (its descriptors may be handed out again) */
    memset(t, 0, sizeof *t);
}

/* ---- buffers ---- */
static void copy_into(buf_t *b, UINT64 offset, UINT64 size, const void *data) {
    slice_t s;
    if (ring_put(R_UPLOAD, data, size, 4, &s) != 0) return;
    if (b->state != D3D12_RESOURCE_STATE_COPY_DEST) barrier(b->res, ALL_SUBS, b->state, D3D12_RESOURCE_STATE_COPY_DEST);
    flush_barriers();
    ID3D12GraphicsCommandList_CopyBufferRegion(g_list, b->res, offset, s.res, s.off, size);
    barrier(b->res, ALL_SUBS, D3D12_RESOURCE_STATE_COPY_DEST, BUF_STATE);
    b->state = BUF_STATE;
}
static gfx_buffer d12_buffer_create(gfx_buffer_kind k, size_t size, const void *data) {
    int i = new_slot(g_buf, sizeof g_buf[0], &g_nbuf, MAX_BUF);
    if (i < 0) return 0;
    buf_t *b = &g_buf[i];
    memset(b, 0, sizeof *b);
    if (!(b->res = make_buffer(D3D12_HEAP_TYPE_DEFAULT, size ? size : 4, D3D12_RESOURCE_STATE_COMMON))) return 0;
    b->used = 1, b->size = size, b->va = ID3D12Resource_GetGPUVirtualAddress(b->res), b->state = D3D12_RESOURCE_STATE_COMMON;
    if (k == GFX_BUF_INDEX && size) {          /* kept here as well: a fan's indices are made from them */
        b->shadow = calloc(1, size);
        if (b->shadow && data) memcpy(b->shadow, data, size);
    }
    if (data && size) copy_into(b, 0, size, data);
    else barrier(b->res, ALL_SUBS, b->state, BUF_STATE), b->state = BUF_STATE;
    return (gfx_buffer)(i + 1);
}
static void d12_buffer_update(gfx_buffer h, size_t offset, size_t size, const void *data) {
    buf_t *b = B(h);
    if (!b || b->stream || !data || !size || offset + size > b->size) return;
    if (b->shadow) memcpy(b->shadow + offset, data, size);
    copy_into(b, offset, size, data);
}
static void d12_buffer_destroy(gfx_buffer h) {
    buf_t *b = B(h);
    if (!b || b->stream) return;
    bury((IUnknown *)b->res, 0);
    free(b->shadow);
    memset(b, 0, sizeof *b);
}
static void d12_stream(gfx_buffer_kind k, const void *data, size_t size, size_t align, gfx_buffer *bh, size_t *offset) {
    int r = k == GFX_BUF_INDEX ? R_INDEX : k == GFX_BUF_UNIFORM ? R_UNIFORM : R_VERTEX;
    slice_t s;
    if (ring_put(r, data, size, align ? align : 4, &s) != 0) { *bh = 0, *offset = 0; return; }
    *bh = s.h, *offset = (size_t)s.off;
}

/* ---- shaders ----
 * GLSL to SPIR-V (glslang), to HLSL (SPIRV-Cross), to DXBC (FXC), the last
 * kept by a hash of what it was made from, in memory and in the cache folder. */
typedef struct { uint64_t k[2]; void *code; SIZE_T size; } dxbc_t;
static dxbc_t *g_dxbc;
static int g_ndxbc, g_capdxbc;
#define DXBC_FLAGS D3DCOMPILE_OPTIMIZATION_LEVEL1
static uint64_t mix64(uint64_t x) {
    x ^= x >> 33, x *= 0xFF51AFD7ED558CCDull, x ^= x >> 33, x *= 0xC4CEB9FE1A85EC53ull, x ^= x >> 33;
    return x;
}
static void key_of(const char *head, const char *text, uint64_t k[2]) {
    uint64_t a = 0xCBF29CE484222325ull, b = 0x9E3779B97F4A7C15ull;
    const char *part[2] = { head, text };
    for (int p = 0; p < 2; p++)
        for (const unsigned char *s = (const unsigned char *)part[p]; *s; s++) {
            a = (a ^ *s) * 0x100000001B3ull;
            b = (b + *s) * 0xFF51AFD7ED558CCDull, b ^= b >> 29;
        }
    k[0] = mix64(a ^ (b << 1)), k[1] = mix64(b + a);
}
static int dxbc_ok(const uint8_t *p, size_t n) {
    uint32_t total;
    if (n < 32 || memcmp(p, "DXBC", 4)) return 0;
    memcpy(&total, p + 24, 4);
    return total == n;
}
static int compile_hlsl(const char *hlsl, gfx_stage st, const void **code, SIZE_T *size) {
    const char *profile = st == GFX_STAGE_VERTEX ? "vs_5_1" : "ps_5_1";
    char head[64];
    snprintf(head, sizeof head, "pcrecomp d3d12 dxbc 1 %s %u\n", profile, (unsigned)DXBC_FLAGS);
    uint64_t k[2];
    key_of(head, hlsl, k);
    for (int i = 0; i < g_ndxbc; i++)
        if (g_dxbc[i].k[0] == k[0] && g_dxbc[i].k[1] == k[1]) { *code = g_dxbc[i].code, *size = g_dxbc[i].size; return 0; }
    void *out = NULL;
    SIZE_T n = 0;
    char path[MAX_PATH + 64];
    path[0] = 0;
    if (g_cache_dir[0]) {
        snprintf(path, sizeof path, "%s\\d3d12-%016llx%016llx.dxbc", g_cache_dir, (unsigned long long)k[0], (unsigned long long)k[1]);
        FILE *f = fopen(path, "rb");
        if (f) {
            long len = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
            if (len > 0 && fseek(f, 0, SEEK_SET) == 0 && (out = malloc((size_t)len)) != NULL) {
                if (fread(out, 1, (size_t)len, f) == (size_t)len && dxbc_ok(out, (size_t)len)) n = (SIZE_T)len;
                else free(out), out = NULL;
            }
            fclose(f);
        }
    }
    if (!out) {
        ID3DBlob *blob = NULL, *err = NULL;
        HRESULT hr = p_D3DCompile(hlsl, strlen(hlsl), NULL, NULL, NULL, "main", profile, DXBC_FLAGS, 0, &blob, &err);
        if (FAILED(hr) || !blob) {
            fprintf(stderr, "[d3d12] a %s program did not compile:\n%s\n%s\n", st == GFX_STAGE_VERTEX ? "vertex" : "pixel",
                    err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "?", hlsl);
            if (err) ID3D10Blob_Release(err);
            if (blob) ID3D10Blob_Release(blob);
            return -1;
        }
        if (err) ID3D10Blob_Release(err);
        n = ID3D10Blob_GetBufferSize(blob);
        if ((out = malloc(n)) != NULL) memcpy(out, ID3D10Blob_GetBufferPointer(blob), n);
        ID3D10Blob_Release(blob);
        if (!out) return -1;
        if (path[0]) {                         /* written whole under another name, then put in place */
            char tmp[MAX_PATH + 96];
            snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
            FILE *f = fopen(tmp, "wb");
            if (f) {
                int ok = fwrite(out, 1, n, f) == n;
                ok &= fclose(f) == 0;
                if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) DeleteFileA(tmp);
            }
        }
    }
    if (g_ndxbc == g_capdxbc) {
        int cap = g_capdxbc ? g_capdxbc * 2 : 256;
        dxbc_t *d = realloc(g_dxbc, (size_t)cap * sizeof *d);
        if (!d) { *code = out, *size = n; return 0; }   /* (not kept: made again next time) */
        g_dxbc = d, g_capdxbc = cap;
    }
    g_dxbc[g_ndxbc].k[0] = k[0], g_dxbc[g_ndxbc].k[1] = k[1], g_dxbc[g_ndxbc].code = out, g_dxbc[g_ndxbc].size = n;
    g_ndxbc++;
    *code = out, *size = n;
    return 0;
}
static uint32_t *to_spirv(gfx_stage stage, const char *src, size_t *words) {
    glslang_input_t in;
    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_GLSL;
    in.stage = stage == GFX_STAGE_VERTEX ? GLSLANG_STAGE_VERTEX : GLSLANG_STAGE_FRAGMENT;
    in.client = GLSLANG_CLIENT_VULKAN, in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV, in.target_language_version = GLSLANG_TARGET_SPV_1_6;
    in.code = src, in.default_version = 450, in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_DEFAULT_BIT, in.resource = glslang_default_resource();
    glslang_shader_t *sh = glslang_shader_create(&in);
    glslang_program_t *pr = NULL;
    uint32_t *spv = NULL;
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        fprintf(stderr, "[d3d12] a %s program did not compile:\n%s\n%s\n", stage == GFX_STAGE_VERTEX ? "vertex" : "pixel",
                glslang_shader_get_info_log(sh), src);
        goto done;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        fprintf(stderr, "[d3d12] a program did not link: %s\n", glslang_program_get_info_log(pr));
        goto done;
    }
    glslang_program_SPIRV_generate(pr, in.stage);
    *words = glslang_program_SPIRV_get_size(pr);
    if ((spv = malloc(*words * 4)) != NULL) glslang_program_SPIRV_get(pr, spv);
done:
    if (pr) glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return spv;
}
static char *to_hlsl(const uint32_t *spv, size_t words, gfx_stage st) {
    spvc_context ctx = NULL;
    spvc_parsed_ir ir = NULL;
    spvc_compiler comp = NULL;
    spvc_compiler_options opt = NULL;
    const char *out = NULL;
    char *r = NULL;
    if (spvc_context_create(&ctx) != SPVC_SUCCESS) return NULL;
    if (spvc_context_parse_spirv(ctx, (const SpvId *)spv, words, &ir) != SPVC_SUCCESS ||
        spvc_context_create_compiler(ctx, SPVC_BACKEND_HLSL, ir, SPVC_CAPTURE_MODE_TAKE_OWNERSHIP, &comp) != SPVC_SUCCESS ||
        spvc_compiler_create_compiler_options(comp, &opt) != SPVC_SUCCESS)
        goto done;
    spvc_compiler_options_set_uint(opt, SPVC_COMPILER_OPTION_HLSL_SHADER_MODEL, 51);
    spvc_compiler_install_compiler_options(comp, opt);
    /* set 0: binding 0 b0, 1 b1, 2 + i t(i) with s(i) */
    SpvExecutionModel model = st == GFX_STAGE_VERTEX ? SpvExecutionModelVertex : SpvExecutionModelFragment;
    for (unsigned b = 0; b < 2 + SLOTS; b++) {
        spvc_hlsl_resource_binding rb;
        spvc_hlsl_resource_binding_init(&rb);
        rb.stage = model, rb.desc_set = 0, rb.binding = b;
        rb.cbv.register_space = rb.srv.register_space = rb.sampler.register_space = rb.uav.register_space = 0;
        rb.cbv.register_binding = b < 2 ? b : 0;
        rb.srv.register_binding = rb.sampler.register_binding = rb.uav.register_binding = b >= 2 ? b - 2 : 0;
        spvc_compiler_hlsl_add_resource_binding(comp, &rb);
    }
    if (spvc_compiler_compile(comp, &out) == SPVC_SUCCESS && out) r = _strdup(out);
done:
    if (!r) fprintf(stderr, "[d3d12] SPIRV-Cross: %s\n", spvc_context_get_last_error_string(ctx));
    spvc_context_destroy(ctx);
    return r;
}
static gfx_shader d12_shader_create(gfx_stage stage, const char *src) {
    if (stage != GFX_STAGE_VERTEX && stage != GFX_STAGE_FRAGMENT) return 0;     /* (Direct3D 9's two) */
    size_t words = 0;
    uint32_t *spv = to_spirv(stage, src, &words);
    if (!spv) return 0;
    char *hlsl = to_hlsl(spv, words, stage);
    free(spv);
    if (!hlsl) return 0;
    const void *code = NULL;
    SIZE_T size = 0;
    int bad = compile_hlsl(hlsl, stage, &code, &size);
    free(hlsl);
    if (bad) return 0;
    int i = new_slot(g_shd, sizeof g_shd[0], &g_nshd, MAX_SHD);
    if (i < 0) return 0;
    shd_t *s = &g_shd[i];
    memset(s, 0, sizeof *s);
    s->used = 1, s->st = stage, s->code = code, s->size = size;
    /* What each texture slot is declared as ("uniform samplerCube u_t3"): a
     * draw puts a picture of that kind behind every one. */
    static const char *const kind[4] = { "sampler2D u_t", "samplerCube u_t", "sampler3D u_t", "sampler2DShadow u_t" };
    for (int k = 0; k < 4; k++)
        for (const char *p = src; (p = strstr(p, kind[k])) != NULL; p += strlen(kind[k])) {
            const char *d = p + strlen(kind[k]);
            int n = -1;
            if (*d >= '0' && *d <= '9') n = (int)strtol(d, NULL, 10);         /* (u_t10..u_t19: two digits) */
            if (n >= 0 && n < SLOTS) s->slot[n] = (uint8_t)(k + 1);
        }
    /* The vertex stage's inputs ("layout(location = 1) in vec3 a_normal"):
     * one the vertex layout does not give is read from vertex_constants. */
    for (const char *p = src; stage == GFX_STAGE_VERTEX && (p = strstr(p, "layout(location = ")) != NULL; ) {
        p += 18;
        int loc = (int)strtol(p, NULL, 10);
        const char *q = strchr(p, ')');
        if (!q) break;
        for (q++; *q == ' '; q++) {}
        if (strncmp(q, "in ", 3) || loc < 0 || loc >= 32) continue;
        s->inputs |= 1u << loc;
        if (q[3] == 'i') s->ints |= 1u << loc;
        if (q[3] == 'u') s->uints |= 1u << loc;
    }
    return (gfx_shader)(i + 1);
}
static void d12_shader_destroy(gfx_shader h) {
    shd_t *s = SLOT(g_shd, g_nshd, h);
    if (s) memset(s, 0, sizeof *s);            /* (its DXBC stays in the cache; a pipeline keeps its own copy) */
}

/* ---- pipelines ---- */
static DXGI_FORMAT attrib_format(int f) {
    static const DXGI_FORMAT v[GFX_VF_COUNT] = {
        DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        /* UBYTE4, SHORT2, SHORT4 are Direct3D 9's unnormalised integers read as floats: DXGI has no such
         * (scaled) formats, so they are read as integers, which a float input does not take as numbers.
         * (Trails in the Sky does not seem to use them; said once in the log when one is.) */
        DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16B16A16_SINT,
        DXGI_FORMAT_R16G16_SNORM, DXGI_FORMAT_R16G16B16A16_SNORM, DXGI_FORMAT_R16G16_UNORM, DXGI_FORMAT_R16G16B16A16_UNORM,
        DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_SNORM, DXGI_FORMAT_R8G8_UNORM,
        DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT,
        DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT,
        DXGI_FORMAT_R8G8B8A8_UINT, DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16B16A16_UINT,
        DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16B16A16_SINT,
    };
    if (f == GFX_VF_UBYTE4 || f == GFX_VF_SHORT2 || f == GFX_VF_SHORT4) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d12] a vertex attribute is UBYTE4, SHORT2 or SHORT4: read as integers (no scaled formats here)\n");
    }
    return f >= 0 && f < GFX_VF_COUNT ? v[f] : DXGI_FORMAT_UNKNOWN;
}
static D3D12_BLEND blend_factor(int f, int alpha) {
    static const D3D12_BLEND v[] = { D3D12_BLEND_ZERO, D3D12_BLEND_ONE, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA,
                                     D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA, D3D12_BLEND_DEST_COLOR,
                                     D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR };
    D3D12_BLEND b = f >= 0 && f < (int)(sizeof v / sizeof v[0]) ? v[f] : D3D12_BLEND_ONE;
    if (alpha) {                               /* the alpha factors may not name a colour: its alpha is the same thing */
        if (b == D3D12_BLEND_SRC_COLOR) b = D3D12_BLEND_SRC_ALPHA;
        else if (b == D3D12_BLEND_INV_SRC_COLOR) b = D3D12_BLEND_INV_SRC_ALPHA;
        else if (b == D3D12_BLEND_DEST_COLOR) b = D3D12_BLEND_DEST_ALPHA;
        else if (b == D3D12_BLEND_INV_DEST_COLOR) b = D3D12_BLEND_INV_DEST_ALPHA;
    }
    return b;
}
static uint64_t desc_hash(const gfx_pipeline_desc *d) {
    const uint8_t *p = (const uint8_t *)d;
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < sizeof *d; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
static gfx_pipeline d12_pipeline_create(const gfx_pipeline_desc *d) {
    uint64_t hash = desc_hash(d);
    for (int i = 0; i < g_npipe; i++)
        if (g_pipe[i].used && g_pipe[i].hash == hash && !memcmp(&g_pipe[i].d, d, sizeof *d)) return (gfx_pipeline)(i + 1);
    shd_t *vs = SLOT(g_shd, g_nshd, d->vs), *fs = SLOT(g_shd, g_nshd, d->fs);
    if (!vs || !fs || d->gs || d->layout) return 0;
    /* the attributes, each read from its stream's slot at its rate */
    D3D12_INPUT_ELEMENT_DESC el[GFX_MAX_ATTRIBS + 32];
    UINT nel = 0;
    unsigned streams = 0;
    uint32_t given = 0;
    for (int a = 0; a < d->nattribs && a < GFX_MAX_ATTRIBS; a++) {
        unsigned s = d->attrib[a].stream & 15;
        int inst = (d->per_instance >> s) & 1;
        D3D12_INPUT_ELEMENT_DESC e = { "TEXCOORD", d->attrib[a].location, attrib_format(d->attrib[a].format), s, d->attrib[a].offset,
                                       inst ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,
                                       inst ? 1u : 0u };
        el[nel++] = e;
        streams |= 1u << s;
        if (d->attrib[a].location < 32) given |= 1u << d->attrib[a].location;
    }
    /* An input the shader declares and the layout does not give reads
     * (0,0,0,1), as a disabled attribute array does in OpenGL (Direct3D 9's
     * fixed function declares a normal and two colours whatever the vertex
     * holds); Direct3D 12 refuses a pipeline whose layout lacks one. A buffer
     * of stride 0 in a slot of its own serves them all. */
    uint32_t missing = vs->inputs & ~given;
    int constants = 0;
    for (UINT loc = 0; loc < 32; loc++) {
        if (!(missing >> loc & 1)) continue;
        int in = (vs->ints >> loc & 1) || (vs->uints >> loc & 1);
        D3D12_INPUT_ELEMENT_DESC e = { "TEXCOORD", loc, vs->ints >> loc & 1 ? DXGI_FORMAT_R32G32B32A32_SINT
                                                        : vs->uints >> loc & 1 ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT,
                                       CONST_SLOT, in ? 16u : 0u, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 };
        el[nel++] = e;
        constants = 1;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = g_root;
    pd.VS.pShaderBytecode = vs->code, pd.VS.BytecodeLength = vs->size;
    pd.PS.pShaderBytecode = fs->code, pd.PS.BytecodeLength = fs->size;
    static const D3D12_BLEND_OP ops[] = { D3D12_BLEND_OP_ADD, D3D12_BLEND_OP_SUBTRACT, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_OP_MIN, D3D12_BLEND_OP_MAX };
    int nt = d->ntargets > GFX_MAX_TARGETS ? GFX_MAX_TARGETS : d->ntargets;           /* (0: depth alone) */
    pd.BlendState.IndependentBlendEnable = TRUE;
    for (int c = 0; c < 8; c++) {
        D3D12_RENDER_TARGET_BLEND_DESC *b = &pd.BlendState.RenderTarget[c];
        b->SrcBlend = b->SrcBlendAlpha = D3D12_BLEND_ONE, b->DestBlend = b->DestBlendAlpha = D3D12_BLEND_ZERO;
        b->BlendOp = b->BlendOpAlpha = D3D12_BLEND_OP_ADD, b->LogicOp = D3D12_LOGIC_OP_NOOP;
        b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        if (c >= nt) continue;
        /* target 0's blend, or (blend_each) the target's own */
        int own = c && d->blend_each;
        uint8_t on = own ? d->more[c - 1].blend : d->blend, src = own ? d->more[c - 1].src : d->src, dst = own ? d->more[c - 1].dst : d->dst;
        uint8_t op = own ? d->more[c - 1].op : d->op, src_a = own ? d->more[c - 1].src_a : d->src_a;
        uint8_t dst_a = own ? d->more[c - 1].dst_a : d->dst_a, op_a = own ? d->more[c - 1].op_a : d->op_a;
        b->BlendEnable = on != 0;
        b->SrcBlend = blend_factor(src, 0), b->DestBlend = blend_factor(dst, 0), b->BlendOp = ops[op < 5 ? op : 0];
        b->SrcBlendAlpha = blend_factor(src_a, 1), b->DestBlendAlpha = blend_factor(dst_a, 1), b->BlendOpAlpha = ops[op_a < 5 ? op_a : 0];
        b->RenderTargetWriteMask = (UINT8)(d->write_mask[c] & 15);       /* R 1, G 2, B 4, A 8: Direct3D's bits */
        pd.RTVFormats[c] = fmt_of((gfx_format)(d->color_fmt[c] ? d->color_fmt[c] : GFX_FMT_RGBA8)).rtv;
    }
    pd.NumRenderTargets = (UINT)nt;
    pd.SampleMask = UINT_MAX;
    D3D12_RASTERIZER_DESC *rs = &pd.RasterizerState;
    rs->FillMode = d->fill == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    /* No y flip: the winding on screen is the guest's, and Direct3D's front is clockwise. */
    rs->CullMode = d->cull == GFX_CULL_CW ? D3D12_CULL_MODE_FRONT : d->cull == GFX_CULL_CCW ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    rs->FrontCounterClockwise = FALSE;
    float bias = d->depth_bias;
    rs->DepthBias = (INT)(bias >= 0.0f ? bias + 0.5f : bias - 0.5f);
    rs->DepthBiasClamp = d->depth_bias_clamp, rs->SlopeScaledDepthBias = d->depth_bias_slope;
    rs->DepthClipEnable = !d->depth_clamp;
    rs->ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
    D3D12_DEPTH_STENCIL_DESC *ds = &pd.DepthStencilState;
    ds->DepthEnable = d->depth_test && d->depth_fmt;
    ds->DepthWriteMask = ds->DepthEnable && d->depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds->DepthFunc = (D3D12_COMPARISON_FUNC)((d->depth_func <= GFX_CMP_ALWAYS ? d->depth_func : GFX_CMP_ALWAYS) + 1);
    /* The stencil test: Direct3D's operations and comparisons, one higher; front is the guest's clockwise. */
    ds->StencilEnable = d->stencil && gfx_format_has_stencil((gfx_format)d->depth_fmt);
    ds->StencilReadMask = d->stencil_read, ds->StencilWriteMask = d->stencil_write;
    const gfx_stencil_face *sf[2] = { &d->front, &d->back };
    D3D12_DEPTH_STENCILOP_DESC *so[2] = { &ds->FrontFace, &ds->BackFace };
    for (int s = 0; s < 2; s++) {
        so[s]->StencilFailOp = (D3D12_STENCIL_OP)((sf[s]->fail & 7) + 1);
        so[s]->StencilDepthFailOp = (D3D12_STENCIL_OP)((sf[s]->zfail & 7) + 1);
        so[s]->StencilPassOp = (D3D12_STENCIL_OP)((sf[s]->pass & 7) + 1);
        so[s]->StencilFunc = (D3D12_COMPARISON_FUNC)((sf[s]->func <= GFX_CMP_ALWAYS ? sf[s]->func : GFX_CMP_ALWAYS) + 1);
    }
    pd.InputLayout.pInputElementDescs = el, pd.InputLayout.NumElements = nel;
    pd.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    static const D3D12_PRIMITIVE_TOPOLOGY_TYPE topo[3] = { D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT, D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
                                                           D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE };
    pd.PrimitiveTopologyType = topo[d->topology < 3 ? d->topology : 2];
    pd.DSVFormat = d->depth_fmt ? fmt_of((gfx_format)d->depth_fmt).dsv : DXGI_FORMAT_UNKNOWN;
    pd.SampleDesc.Count = 1;
    int i = new_slot(g_pipe, sizeof g_pipe[0], &g_npipe, MAX_PIPE);
    if (i < 0) return 0;
    pipe_t *p = &g_pipe[i];
    memset(p, 0, sizeof *p);
    HRESULT hr = ID3D12Device_CreateGraphicsPipelineState(g_dev, &pd, &IID_ID3D12PipelineState, (void **)&p->pso);
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d12] a pipeline was refused (HRESULT 0x%08lX)\n", (unsigned long)hr);
        if (g_info) drain_info();
        return 0;
    }
    p->used = 1, p->d = *d, p->hash = hash, p->streams = streams, p->constants = constants;
    for (int s = 0; s < SLOTS; s++) {
        p->slot[s] = fs->slot[s] ? fs->slot[s] : vs->slot[s];
        if (p->slot[s]) p->nslots = s + 1;
    }
    return (gfx_pipeline)(i + 1);
}
static void d12_pipeline_destroy(gfx_pipeline h) {
    pipe_t *p = SLOT(g_pipe, g_npipe, h);
    if (!p) return;
    bury((IUnknown *)p->pso, 0);
    if (g_want.pipe == (int)h) g_want.pipe = 0;
    memset(p, 0, sizeof *p);
}

/* ---- views: of a texture's level and layer, for drawing into ---- */
static gfx_view d12_view_create(const gfx_view_desc *d) {
    if (d->type == GFX_VIEW_BUFFER) return 0;  /* (Direct3D 10/11's texel buffers: not here) */
    tex_t *t = T(d->texture);
    if (!t) return 0;
    int i = new_slot(g_views, sizeof g_views[0], &g_nviews, MAX_VIEWS);
    if (i < 0) return 0;
    view_t *v = &g_views[i];
    memset(v, 0, sizeof *v);
    v->used = 1, v->t = d->texture, v->vtype = d->type;
    v->level = d->first_level < t->levels ? d->first_level : t->levels - 1;
    v->layer = d->first_layer < t->layers ? d->first_layer : t->layers - 1;
    if (v->level < 0) v->level = 0;
    if (v->layer < 0) v->layer = 0;
    v->w = t->w >> v->level ? t->w >> v->level : 1, v->h = t->h >> v->level ? t->h >> v->level : 1;
    return (gfx_view)(i + 1);
}
static void d12_view_destroy(gfx_view h) {
    view_t *v = SLOT(g_views, g_nviews, h);
    if (!v) return;
    heap_give(&g_rtv, v->rtv), heap_give(&g_dsv, v->dsv);
    g_cur.targets_ok = 0;
    memset(v, 0, sizeof *v);
}

/* ---- state ---- */
static void d12_set_targets(const gfx_texture *color, int n, gfx_texture depth) {
    if (n < 0) n = 0;
    if (n > GFX_MAX_TARGETS) n = GFX_MAX_TARGETS;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.crtv, 0, sizeof g_want.crtv), memset(g_want.csub, 0, sizeof g_want.csub);
    if (n) memcpy(g_want.color, color, (size_t)n * sizeof *color);
    g_want.ncolor = n, g_want.depth = depth, g_want.ddsv = 0, g_want.tw = g_want.th = 0;
}
/* Targets as views: a level and a layer each, through an RTV or a DSV of
 * that part (made the first time). */
static void d12_set_target_views(const gfx_view *color, int n, gfx_view depth) {
    if (n < 0) n = 0;
    if (n > GFX_MAX_TARGETS) n = GFX_MAX_TARGETS;
    memset(g_want.color, 0, sizeof g_want.color), memset(g_want.crtv, 0, sizeof g_want.crtv), memset(g_want.csub, 0, sizeof g_want.csub);
    g_want.tw = g_want.th = 0;
    for (int i = 0; i < n; i++) {
        view_t *v = SLOT(g_views, g_nviews, color[i]);
        tex_t *t = v ? T(v->t) : NULL;
        if (!t || (t->use & GFX_USE_DEPTH) || !(t->rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) continue;
        if (!v->rtv && (v->rtv = heap_take(&g_rtv)) != 0) make_rtv(t, v->level, v->layer, cpu_at(&g_rtv, v->rtv));
        if (!v->rtv) continue;
        g_want.color[i] = v->t, g_want.crtv[i] = v->rtv, g_want.csub[i] = sub_of(t, v->level, v->layer);
        if (!g_want.tw) g_want.tw = v->w, g_want.th = v->h;
    }
    g_want.ncolor = n, g_want.depth = 0, g_want.ddsv = 0;
    view_t *z = SLOT(g_views, g_nviews, depth);
    tex_t *zt = z ? T(z->t) : NULL;
    if (zt && (zt->use & GFX_USE_DEPTH)) {
        if (!z->dsv && (z->dsv = heap_take(&g_dsv)) != 0) make_dsv(zt, z->level, z->layer, cpu_at(&g_dsv, z->dsv));
        if (z->dsv) {
            g_want.depth = z->t, g_want.ddsv = z->dsv;
            if (!g_want.tw) g_want.tw = z->w, g_want.th = z->h;
        }
    }
}
/* The size drawn into: the views', else the first target's, else the depth buffer's. */
static void target_size(const tex_t *c, int *w, int *h) {
    tex_t *z = c ? NULL : T(g_want.depth);
    if (g_want.tw) *w = g_want.tw, *h = g_want.th;
    else if (c) *w = c->w, *h = c->h;
    else *w = z ? z->w : 1, *h = z ? z->h : 1;
}
static void d12_set_stencil_ref(unsigned ref) { g_want.stencil_ref = ref & 255; }
static void d12_set_viewport(int x, int y, int w, int h, float zn, float zf) {
    g_want.vx = x, g_want.vy = y, g_want.vw = w, g_want.vh = h, g_want.zn = zn, g_want.zf = zf;
}
static void d12_set_scissor(int on, int x, int y, int w, int h) { g_want.scissor = on, g_want.sx = x, g_want.sy = y, g_want.sw = w, g_want.sh = h; }
static void d12_set_blend_color(const float rgba[4]) { memcpy(g_want.bcolor, rgba, 16); }
static void d12_set_pipeline(gfx_pipeline p) { g_want.pipe = p && p <= (uint32_t)g_npipe && g_pipe[p - 1].used ? (int)p : 0; }
static void d12_set_constants(gfx_stage st, const float *v, int n, uint32_t version) {
    if ((unsigned)st >= GFX_CONST_STAGES) return;
    if (n > 1024) n = 1024;
    if (n < 0) n = 0;
    if (g_want.version[st] == version && g_want.nconsts[st] == n) return;
    memcpy(g_want.consts[st], v, (size_t)n * 16);
    g_want.nconsts[st] = n, g_want.version[st] = version;
}
static void d12_set_texture(int slot, gfx_texture t, const gfx_sampler *s) {
    if (slot < 0 || slot >= SLOTS) return;
    g_want.tex[slot].t = t;
    if (s) g_want.tex[slot].s = *s;
}

/* A missing target (Direct3D's NULL past the first, or one not the size of
 * the first): a null RTV of the format the pipeline expects there. */
static D3D12_CPU_DESCRIPTOR_HANDLE null_rtv(int f) {
    if (f <= 0 || f >= GFX_FMT_COUNT || gfx_format_is_depth((gfx_format)f)) f = GFX_FMT_RGBA8;
    if (!g_null_rtv[f] && (g_null_rtv[f] = heap_take(&g_rtv)) != 0) {
        D3D12_RENDER_TARGET_VIEW_DESC rv;
        memset(&rv, 0, sizeof rv);
        rv.Format = fmt_of((gfx_format)f).rtv, rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        ID3D12Device_CreateRenderTargetView(g_dev, NULL, &rv, cpu_at(&g_rtv, g_null_rtv[f]));
    }
    return cpu_at(&g_rtv, g_null_rtv[f]);
}
/* The targets asked for, in their states and set (when they are not already). */
static int bind_targets(const pipe_t *p) {
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL, *z = T(g_want.depth);
    if (!c && !z) return 0;
    int pw, ph;
    target_size(c, &pw, &ph);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[GFX_MAX_TARGETS], dsv;
    UINT n = (UINT)g_want.ncolor;
    for (UINT i = 0; i < n; i++) {
        tex_t *ci = T(g_want.color[i]);
        uint32_t id = 0;
        if (ci) {
            id = g_want.crtv[i] ? g_want.crtv[i] : ci->rtv;
            if (!g_want.crtv[i] && (ci->w != pw || ci->h != ph || ci->type != GFX_TEX_2D)) id = 0;   /* all one size, as Direct3D 9 asks */
        }
        if (id) sub_to_state(ci, g_want.csub[i], D3D12_RESOURCE_STATE_RENDER_TARGET), rtv[i] = cpu_at(&g_rtv, id);
        else rtv[i] = null_rtv(p ? p->d.color_fmt[i] : GFX_FMT_RGBA8);
    }
    uint32_t zid = z ? (g_want.ddsv ? g_want.ddsv : z->dsv) : 0;
    dsv.ptr = 0;
    if (zid) to_state(z, D3D12_RESOURCE_STATE_DEPTH_WRITE), dsv = cpu_at(&g_dsv, zid);
    int same = g_cur.targets_ok && g_cur.nrtv == n && g_cur.dsv == dsv.ptr;
    for (UINT i = 0; i < n && same; i++) same = g_cur.rtv[i] == rtv[i].ptr;
    if (same) return 1;
    ID3D12GraphicsCommandList_OMSetRenderTargets(g_list, n, n ? rtv : NULL, FALSE, zid ? &dsv : NULL);
    g_cur.targets_ok = 1, g_cur.nrtv = n, g_cur.dsv = dsv.ptr;
    for (UINT i = 0; i < n; i++) g_cur.rtv[i] = rtv[i].ptr;
    return 1;
}

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }
static uint32_t index_at(const uint8_t *src, int size, int k) {
    if (size == 2) { uint16_t v; memcpy(&v, src + 2 * (size_t)k, 2); return v; }
    uint32_t v;
    memcpy(&v, src + 4 * (size_t)k, 4);
    return v;
}
static void root_d3d9(void) {
    if (g_cur.root == 1) return;
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(g_list, g_root);
    g_cur.root = 1, g_cur.cbv_ok[0] = g_cur.cbv_ok[1] = 0, g_cur.tab_ok = g_cur.set_ok = 0;
}
static void d12_draw(const gfx_draw_desc *dd) {
    static const D3D_PRIMITIVE_TOPOLOGY prim[] = { D3D_PRIMITIVE_TOPOLOGY_POINTLIST, D3D_PRIMITIVE_TOPOLOGY_LINELIST, D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,
                                                   D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP,
                                                   D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST };
    pipe_t *p = g_want.pipe ? &g_pipe[g_want.pipe - 1] : NULL;
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL;
    if (!p || !p->used || (!c && !T(g_want.depth)) || dd->prim > GFX_PRIM_TRIANGLE_FAN || dd->count <= 0) return;     /* (depth alone: a shadow map) */
    if (g_want.vw <= 0 || g_want.vh <= 0) return;
    for (int s = 0; s < GFX_MAX_STREAMS; s++) if ((p->streams >> s & 1) && !B(dd->vb[s])) return;
    if (dd->index_size && !B(dd->ib)) return;
    int fan = dd->prim == GFX_PRIM_TRIANGLE_FAN;
    if (fan && dd->count < 3) return;
    cmd();
    /* Textures to be read: every slot the program declares has a picture of
     * its kind behind it, the draw's or a black one (a slot with nothing, with
     * another kind, or with a target being drawn into). */
    tex_t *bound[SLOTS];
    uint16_t smp[SLOTS];
    static struct { gfx_sampler s; int levels, shadow; uint16_t id; } memo[SLOTS];
    for (int u = 0; u < SLOTS; u++) bound[u] = NULL, smp[u] = (uint16_t)g_default_sampler;
    for (int u = 0; u < p->nslots; u++) {
        if (!p->slot[u]) continue;
        int kind = p->slot[u] - 1;                 /* 3: a shadow sampler, which wants a depth texture */
        tex_t *t = g_want.tex[u].t ? T(g_want.tex[u].t) : NULL;
        if (!t || !t->srv || is_target(g_want.tex[u].t) ||
            (kind == 3 ? !(t->use & GFX_USE_DEPTH) : t->type != kind))
            t = T(g_dummy[kind]);
        if (!t) continue;
        bound[u] = t;
        int shadow = kind == 3;
        if (memo[u].id && memo[u].levels == t->levels && memo[u].shadow == shadow && !memcmp(&memo[u].s, &g_want.tex[u].s, sizeof memo[u].s))
            smp[u] = memo[u].id;
        else {
            smp[u] = (uint16_t)sampler_for(&g_want.tex[u].s, t->levels, shadow);
            memo[u].s = g_want.tex[u].s, memo[u].levels = t->levels, memo[u].shadow = shadow, memo[u].id = smp[u];
        }
    }
    /* The sampler set, then the table: either may have to wait for the GPU and
     * begin the list again, so they come before anything is recorded for the draw. */
    int set = g_cur.set;
    int keep = set >= 0;
    for (int u = 0; u < p->nslots && keep; u++) if (bound[u] && g_sets[set].smp[u] != smp[u]) keep = 0;
    if (!keep) set = sampler_set(smp);
    g_sets[set].last = g_fence_next + 1;
    int need = p->nslots ? p->nslots : 1;
    int same = g_cur.tab_n >= need;
    for (int u = 0; u < p->nslots && same; u++) if (bound[u] && g_cur.tab_serial[u] != bound[u]->serial) same = 0;
    if (!same) {
        uint32_t base = srv_take((uint32_t)need);
        for (int u = 0; u < SLOTS; u++) {
            g_cur.tab_serial[u] = 0;
            if (u >= need || !bound[u]) continue;
            ID3D12Device_CopyDescriptorsSimple(g_dev, 1, cpu_at(&g_gsrv, base + (uint32_t)u), cpu_at(&g_srv, bound[u]->srv),
                                               D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            g_cur.tab_serial[u] = bound[u]->serial;
        }
        g_cur.tab_n = need, g_cur.tab = gpu_at(&g_gsrv, base).ptr, g_cur.tab_ok = 0;
    }
    if (g_cur.set != set) g_cur.set = set, g_cur.set_ok = 0;
    for (int u = 0; u < p->nslots; u++) if (bound[u]) to_state(bound[u], SRV_STATE);
    /* constants: into the ring when the list does not have this version */
    for (int st = 0; st < GFX_CONST_STAGES; st++)
        if (g_cur.sent_version[st] != g_want.version[st] + 1) {
            slice_t s;
            UINT64 n = (UINT64)(g_want.nconsts[st] ? g_want.nconsts[st] : 1) * 16;
            if (ring_put(R_UNIFORM, g_want.consts[st], n, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, &s) != 0) return;
            g_cur.cbv[st] = s.va, g_cur.cbv_ok[st] = 0;
            g_cur.sent_version[st] = g_want.version[st] + 1;
        }
    if (!bind_targets(p)) return;
    flush_barriers();
    ID3D12GraphicsCommandList *l = g_list;
    root_d3d9();
    if (g_cur.pso != p->pso) ID3D12GraphicsCommandList_SetPipelineState(l, p->pso), g_cur.pso = p->pso;
    int topo = (int)prim[dd->prim];
    if (g_cur.topo != topo) ID3D12GraphicsCommandList_IASetPrimitiveTopology(l, (D3D_PRIMITIVE_TOPOLOGY)topo), g_cur.topo = topo;
    for (int st = 0; st < GFX_CONST_STAGES; st++)
        if (!g_cur.cbv_ok[st]) ID3D12GraphicsCommandList_SetGraphicsRootConstantBufferView(l, (UINT)st, g_cur.cbv[st]), g_cur.cbv_ok[st] = 1;
    if (!g_cur.tab_ok) {
        D3D12_GPU_DESCRIPTOR_HANDLE g;
        g.ptr = g_cur.tab;
        ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, 2, g), g_cur.tab_ok = 1;
    }
    if (!g_cur.set_ok) ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, 3, gpu_at(&g_gsmp, (uint32_t)(set * SLOTS))), g_cur.set_ok = 1;
    /* the dynamic state */
    int pw, ph;
    target_size(c, &pw, &ph);
    D3D12_VIEWPORT v = { (FLOAT)g_want.vx, (FLOAT)g_want.vy, (FLOAT)g_want.vw, (FLOAT)g_want.vh, clamp01(g_want.zn), clamp01(g_want.zf) };
    if (!g_cur.vp_ok || memcmp(&v, &g_cur.vp, sizeof v)) ID3D12GraphicsCommandList_RSSetViewports(l, 1, &v), g_cur.vp = v, g_cur.vp_ok = 1;
    D3D12_RECT sc = { 0, 0, pw, ph };
    if (g_want.scissor) {
        int x0 = g_want.sx < 0 ? 0 : g_want.sx, y0 = g_want.sy < 0 ? 0 : g_want.sy;
        int x1 = g_want.sx + g_want.sw, y1 = g_want.sy + g_want.sh;
        if (x1 > pw) x1 = pw;
        if (y1 > ph) y1 = ph;
        sc.left = x0, sc.top = y0, sc.right = x1 > x0 ? x1 : x0, sc.bottom = y1 > y0 ? y1 : y0;
    }
    if (!g_cur.sc_ok || memcmp(&sc, &g_cur.sc, sizeof sc)) ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc), g_cur.sc = sc, g_cur.sc_ok = 1;
    if (!g_cur.bf_ok || memcmp(g_cur.bf, g_want.bcolor, 16))
        ID3D12GraphicsCommandList_OMSetBlendFactor(l, g_want.bcolor), memcpy(g_cur.bf, g_want.bcolor, 16), g_cur.bf_ok = 1;
    if (!g_cur.sref_ok || g_cur.sref != g_want.stencil_ref)
        ID3D12GraphicsCommandList_OMSetStencilRef(l, g_want.stencil_ref), g_cur.sref = g_want.stencil_ref, g_cur.sref_ok = 1;
    /* vertices */
    for (int s = 0; s < GFX_MAX_STREAMS; s++) {
        if (!(p->streams >> s & 1)) continue;
        buf_t *b = B(dd->vb[s]);
        UINT64 off = dd->vb_offset[s];
        D3D12_VERTEX_BUFFER_VIEW vb = { b->va + off, (UINT)(b->size > off ? b->size - off : 0), p->d.stride[s] };
        if (!(g_cur.vb_ok >> s & 1) || memcmp(&vb, &g_cur.vb[s], sizeof vb))
            ID3D12GraphicsCommandList_IASetVertexBuffers(l, (UINT)s, 1, &vb), g_cur.vb[s] = vb, g_cur.vb_ok |= 1u << s;
    }
    if (p->constants) {
        buf_t *b = B(g_vertex_constants);
        D3D12_VERTEX_BUFFER_VIEW vb = { b ? b->va : 0, b ? (UINT)b->size : 0, 0 };
        if (b && (!(g_cur.vb_ok >> CONST_SLOT & 1) || memcmp(&vb, &g_cur.vb[CONST_SLOT], sizeof vb)))
            ID3D12GraphicsCommandList_IASetVertexBuffers(l, CONST_SLOT, 1, &vb), g_cur.vb[CONST_SLOT] = vb, g_cur.vb_ok |= 1u << CONST_SLOT;
    }
    UINT inst = dd->instances > 1 ? (UINT)dd->instances : 1;
    if (fan) {
        /* Direct3D 12 draws no fans: the same triangles as a list (v0, vk, vk+1) */
        UINT tris = (UINT)dd->count - 2;
        slice_t s;
        if (ring_put(R_INDEX, NULL, (UINT64)tris * 12, 4, &s) != 0) return;
        uint32_t *o = (uint32_t *)(void *)s.p;
        if (!dd->index_size) {
            for (UINT k = 0; k < tris; k++) o[3 * k] = (uint32_t)dd->first, o[3 * k + 1] = (uint32_t)dd->first + k + 1, o[3 * k + 2] = (uint32_t)dd->first + k + 2;
        } else {                               /* (from the indices kept here, or the ring's mapped copy) */
            buf_t *ib = B(dd->ib);
            const uint8_t *src = ib->shadow ? ib->shadow : ib->map;
            if (!src || dd->ib_offset + (size_t)dd->count * dd->index_size > ib->size) return;
            src += dd->ib_offset;
            uint32_t i0 = index_at(src, dd->index_size, 0), prev = index_at(src, dd->index_size, 1);
            for (UINT k = 0; k < tris; k++) {
                uint32_t next = index_at(src, dd->index_size, (int)k + 2);
                o[3 * k] = i0, o[3 * k + 1] = prev, o[3 * k + 2] = next;
                prev = next;
            }
        }
        D3D12_INDEX_BUFFER_VIEW iv = { s.va, (UINT)(tris * 12), DXGI_FORMAT_R32_UINT };
        ID3D12GraphicsCommandList_IASetIndexBuffer(l, &iv), g_cur.ib = iv, g_cur.ib_ok = 1;
        ID3D12GraphicsCommandList_DrawIndexedInstanced(l, tris * 3, inst, 0, 0, 0);
    } else if (!dd->index_size) {
        ID3D12GraphicsCommandList_DrawInstanced(l, (UINT)dd->count, inst, (UINT)dd->first, 0);
    } else {
        buf_t *ib = B(dd->ib);
        D3D12_INDEX_BUFFER_VIEW iv = { ib->va, (UINT)ib->size, dd->index_size == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT };
        if (!g_cur.ib_ok || memcmp(&iv, &g_cur.ib, sizeof iv)) ID3D12GraphicsCommandList_IASetIndexBuffer(l, &iv), g_cur.ib = iv, g_cur.ib_ok = 1;
        ID3D12GraphicsCommandList_DrawIndexedInstanced(l, (UINT)dd->count, inst, (UINT)(dd->ib_offset / dd->index_size), 0, 0);
    }
}

static void d12_clear(unsigned flags, const float rgba[4], float z, unsigned stencil, int x, int y, int w, int h) {
    tex_t *c = g_want.ncolor ? T(g_want.color[0]) : NULL, *d = T(g_want.depth);
    if (!c && !d) return;
    if (x < 0) w += x, x = 0;
    if (y < 0) h += y, y = 0;
    int pw, ph;
    target_size(c, &pw, &ph);
    if (x + w > pw) w = pw - x;
    if (y + h > ph) h = ph - y;
    if (w <= 0 || h <= 0) return;
    cmd();
    D3D12_RECT r = { x, y, x + w, y + h };
    if (flags & GFX_CLEAR_COLOR)                       /* Direct3D 9 clears every target */
        for (int i = 0; i < g_want.ncolor; i++) {
            tex_t *ci = T(g_want.color[i]);
            uint32_t id = ci ? (g_want.crtv[i] ? g_want.crtv[i] : ci->rtv) : 0;
            if (!id || (!g_want.crtv[i] && (ci->w != pw || ci->h != ph || ci->type != GFX_TEX_2D))) continue;
            sub_to_state(ci, g_want.csub[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
            flush_barriers();
            ID3D12GraphicsCommandList_ClearRenderTargetView(g_list, cpu_at(&g_rtv, id), rgba, 1, &r);
        }
    uint32_t zid = d ? (g_want.ddsv ? g_want.ddsv : d->dsv) : 0;
    D3D12_CLEAR_FLAGS cf = (D3D12_CLEAR_FLAGS)0;
    if (zid && (flags & GFX_CLEAR_DEPTH)) cf |= D3D12_CLEAR_FLAG_DEPTH;
    if (zid && (flags & GFX_CLEAR_STENCIL) && gfx_format_has_stencil(d->gfmt)) cf |= D3D12_CLEAR_FLAG_STENCIL;
    if (cf) {
        to_state(d, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        flush_barriers();
        ID3D12GraphicsCommandList_ClearDepthStencilView(g_list, cpu_at(&g_dsv, zid), cf, clamp01(z), (UINT8)stencil, 1, &r);
    }
}

/* ---- blits: a quad drawn with the blit's shaders ---- */
static struct { DXGI_FORMAT f; ID3D12PipelineState *pso; } g_blit_pso[16];
static int g_nblit_pso;
static ID3D12PipelineState *blit_pso(DXGI_FORMAT f) {
    for (int i = 0; i < g_nblit_pso; i++) if (g_blit_pso[i].f == f) return g_blit_pso[i].pso;
    if (g_nblit_pso >= 16) return NULL;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
    memset(&pd, 0, sizeof pd);
    pd.pRootSignature = g_root_blit;
    pd.VS.pShaderBytecode = g_blit_code[0], pd.VS.BytecodeLength = g_blit_size[0];
    pd.PS.pShaderBytecode = g_blit_code[1], pd.PS.BytecodeLength = g_blit_size[1];
    for (int c = 0; c < 8; c++) {
        D3D12_RENDER_TARGET_BLEND_DESC *b = &pd.BlendState.RenderTarget[c];
        b->SrcBlend = b->SrcBlendAlpha = D3D12_BLEND_ONE, b->DestBlend = b->DestBlendAlpha = D3D12_BLEND_ZERO;
        b->BlendOp = b->BlendOpAlpha = D3D12_BLEND_OP_ADD, b->LogicOp = D3D12_LOGIC_OP_NOOP, b->RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID, pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pd.DepthStencilState.FrontFace.StencilFailOp = pd.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
    pd.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_KEEP, pd.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pd.DepthStencilState.BackFace = pd.DepthStencilState.FrontFace;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1, pd.RTVFormats[0] = f, pd.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = NULL;
    if (FAILED(ID3D12Device_CreateGraphicsPipelineState(g_dev, &pd, &IID_ID3D12PipelineState, (void **)&pso))) {
        fprintf(stderr, "[d3d12] no blit pipeline for format %d\n", (int)f);
        return NULL;
    }
    g_blit_pso[g_nblit_pso].f = f, g_blit_pso[g_nblit_pso].pso = pso, g_nblit_pso++;
    return pso;
}
/* A rectangle (fr: left, top, right, bottom) of a level and layer of a
 * texture, drawn scaled into a rectangle (tr) of a target already in its
 * render-target state (rtv, of format fmt, tw x th). */
static void blit_quad(tex_t *from, int level, int layer, const int *fr, D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, int tw, int th,
                      const int *tr, int linear) {
    ID3D12PipelineState *pso = blit_pso(fmt);
    float sx0 = (float)fr[0], sy0 = (float)fr[1], sx1 = (float)fr[2], sy1 = (float)fr[3];
    float dx0 = (float)tr[0], dy0 = (float)tr[1], dx1 = (float)tr[2], dy1 = (float)tr[3];
    if (dx1 < dx0) { float t = dx0; dx0 = dx1, dx1 = t; t = sx0; sx0 = sx1, sx1 = t; }      /* (a mirrored rectangle: the source's mirrored) */
    if (dy1 < dy0) { float t = dy0; dy0 = dy1, dy1 = t; t = sy0; sy0 = sy1, sy1 = t; }
    if (!pso || dx1 <= dx0 || dy1 <= dy0 || from->type == GFX_TEX_3D || !from->srv_fmt) return;
    uint32_t base = srv_take(1);
    cmd();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv;
    memset(&sv, 0, sizeof sv);
    sv.Format = from->srv_fmt, sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2DArray.MostDetailedMip = (UINT)level, sv.Texture2DArray.MipLevels = 1;
    sv.Texture2DArray.FirstArraySlice = (UINT)layer, sv.Texture2DArray.ArraySize = 1;
    ID3D12Device_CreateShaderResourceView(g_dev, from->res, &sv, cpu_at(&g_gsrv, base));
    sub_to_state(from, sub_of(from, level, layer), SRV_STATE);
    flush_barriers();
    int lw = from->w >> level ? from->w >> level : 1, lh = from->h >> level ? from->h >> level : 1;
    float k[8] = { sx0 / (float)lw, sy0 / (float)lh, (sx1 - sx0) / (float)lw, (sy1 - sy0) / (float)lh, linear ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
    ID3D12GraphicsCommandList *l = g_list;
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(l, g_root_blit);
    ID3D12GraphicsCommandList_SetPipelineState(l, pso);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(l, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(l, 0, 8, k, 0);
    ID3D12GraphicsCommandList_SetGraphicsRootDescriptorTable(l, 1, gpu_at(&g_gsrv, base));
    ID3D12GraphicsCommandList_OMSetRenderTargets(l, 1, &rtv, FALSE, NULL);
    D3D12_VIEWPORT v = { dx0, dy0, dx1 - dx0, dy1 - dy0, 0.0f, 1.0f };
    ID3D12GraphicsCommandList_RSSetViewports(l, 1, &v);
    D3D12_RECT sc = { (LONG)(dx0 > 0 ? dx0 : 0), (LONG)(dy0 > 0 ? dy0 : 0), (LONG)(dx1 < (float)tw ? dx1 : (float)tw), (LONG)(dy1 < (float)th ? dy1 : (float)th) };
    if (sc.right < sc.left) sc.right = sc.left;
    if (sc.bottom < sc.top) sc.bottom = sc.top;
    ID3D12GraphicsCommandList_RSSetScissorRects(l, 1, &sc);
    ID3D12GraphicsCommandList_DrawInstanced(l, 4, 1, 0, 0);
    /* what the next draw finds set: none of its own */
    g_cur.root = 2, g_cur.pso = pso, g_cur.topo = -1, g_cur.targets_ok = 0, g_cur.vp_ok = g_cur.sc_ok = 0;
    g_cur.cbv_ok[0] = g_cur.cbv_ok[1] = 0, g_cur.tab_ok = g_cur.set_ok = 0;
}
static void d12_texture_copy(gfx_texture fh, int level, int layer, int x, int y, gfx_texture th, int tlevel, int tlayer,
                             int tx, int ty, int w, int h);
static void d12_blit(gfx_texture fh, const int *fr, gfx_texture th, const int *tr, int linear) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || from == to || from->type != GFX_TEX_2D || to->type != GFX_TEX_2D) return;
    if ((from->use & GFX_USE_DEPTH) || (to->use & GFX_USE_DEPTH) || gfx_format_integer(from->gfmt)) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d12] not done: a blit of depth or integer pixels\n");
        return;
    }
    if (!to->rtv) {                            /* not a target: copied, where nothing is scaled */
        if (fr[2] - fr[0] == tr[2] - tr[0] && fr[3] - fr[1] == tr[3] - tr[1] && fr[2] > fr[0] && fr[3] > fr[1])
            d12_texture_copy(fh, 0, 0, fr[0], fr[1], th, 0, 0, tr[0], tr[1], fr[2] - fr[0], fr[3] - fr[1]);
        return;
    }
    sub_to_state(to, 0, D3D12_RESOURCE_STATE_RENDER_TARGET);
    blit_quad(from, 0, 0, fr, cpu_at(&g_rtv, to->rtv), to->rtv_fmt, to->w, to->h, tr, linear);
}
static void d12_texture_copy(gfx_texture fh, int level, int layer, int x, int y, gfx_texture th, int tlevel, int tlayer,
                             int tx, int ty, int w, int h) {
    tex_t *from = T(fh), *to = T(th);
    if (!from || !to || from == to || w <= 0 || h <= 0 || level >= from->levels || tlevel >= to->levels) return;
    UINT fs = sub_of(from, level, layer), ts = sub_of(to, tlevel, tlayer);
    sub_to_state(from, fs, D3D12_RESOURCE_STATE_COPY_SOURCE);
    sub_to_state(to, ts, D3D12_RESOURCE_STATE_COPY_DEST);
    flush_barriers();
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    memset(&dst, 0, sizeof dst), memset(&src, 0, sizeof src);
    dst.pResource = to->res, dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, dst.SubresourceIndex = ts;
    src.pResource = from->res, src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, src.SubresourceIndex = fs;
    int fz = from->type == GFX_TEX_3D ? layer : 0, tz = to->type == GFX_TEX_3D ? tlayer : 0;
    D3D12_BOX box = { (UINT)x, (UINT)y, (UINT)fz, (UINT)(x + w), (UINT)(y + h), (UINT)(fz + 1) };
    ID3D12GraphicsCommandList_CopyTextureRegion(g_list, &dst, (UINT)tx, (UINT)ty, (UINT)tz, &src, &box);
}
/* Each level drawn from the one before, linear, layer by layer. */
static void d12_generate_mips(gfx_texture h) {
    tex_t *t = T(h);
    if (!t || t->levels < 2 || (t->use & GFX_USE_DEPTH) || gfx_format_compressed(t->gfmt)) return;
    if (t->type == GFX_TEX_3D || !(t->rd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
        static int said;
        if (!said++) fprintf(stderr, "[d3d12] not done: levels made for a volume or a format not drawn into\n");
        return;
    }
    for (int a = 0; a < t->layers; a++)
        for (int lv = 1; lv < t->levels; lv++) {
            int sw = t->w >> (lv - 1), sh = t->h >> (lv - 1), dw = t->w >> lv, dh = t->h >> lv;
            int fr[4] = { 0, 0, sw ? sw : 1, sh ? sh : 1 }, tr[4] = { 0, 0, dw ? dw : 1, dh ? dh : 1 };
            sub_to_state(t, sub_of(t, lv, a), D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE at = cpu_at(&g_rtv, g_scratch_rtv);
            make_rtv(t, lv, a, at);
            blit_quad(t, lv - 1, a, fr, at, t->rtv_fmt, tr[2], tr[3], tr, 1);
        }
}

/* ---- present ---- */
static void d12_present(gfx_texture h, int w, int hh, int vsync) {
    tex_t *t = T(h);
    int cw = 0, ch = 0;
    if (g_hwnd) {
        /* the host sizes the window (full screen, borderless, dragged): asked each time (minimised: 0 by 0) */
        d12_drawable_size(&cw, &ch);
        if (cw > 0 && ch > 0 && (!g_swap || cw != g_swap_w || ch != g_swap_h)) swapchain_size(cw, ch);
    }
    if (!g_swap || !t || cw <= 0 || ch <= 0 || w <= 0 || hh <= 0) {        /* nowhere to show it: the frame is done all the same */
        submit();
        g_fi = (g_fi + 1) % FRAMES;
        return;
    }
    cmd();
    UINT idx = IDXGISwapChain3_GetCurrentBackBufferIndex(g_swap);
    if (idx >= SWAP_BUFFERS || !g_back[idx]) { submit(); g_fi = (g_fi + 1) % FRAMES; return; }
    barrier(g_back[idx], ALL_SUBS, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    flush_barriers();
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = cpu_at(&g_rtv, g_back_rtv[idx]);
    int ww = g_swap_w, wh = g_swap_h;
    int pw = ww, ph = ww * hh / w;                     /* as large as fits, its shape kept */
    if (ph > wh) ph = wh, pw = wh * w / hh;
    int x = (ww - pw) / 2, y = (wh - ph) / 2;
    if (pw < ww || ph < wh) {                          /* black around it (a flip-model buffer starts as anything) */
        static const float black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        ID3D12GraphicsCommandList_ClearRenderTargetView(g_list, rtv, black, 0, NULL);
    }
    int fr[4] = { 0, 0, w, hh }, tr[4] = { x, y, x + pw, y + ph };
    blit_quad(t, 0, 0, fr, rtv, DXGI_FORMAT_B8G8R8A8_UNORM, ww, wh, tr, 1);
    barrier(g_back[idx], ALL_SUBS, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    submit();
    HRESULT hr = IDXGISwapChain3_Present(g_swap, vsync > 0 ? 1 : 0, vsync > 0 ? 0 : g_tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) device_lost();
    g_fi = (g_fi + 1) % FRAMES;
}

/* ---- occlusion queries ---- */
static gfx_query d12_query_create(void) {
    int i = new_slot(g_qry, sizeof g_qry[0], &g_nqry, MAX_QRY);
    if (i < 0) return 0;
    memset(&g_qry[i], 0, sizeof g_qry[i]);
    g_qry[i].used = 1;
    return (gfx_query)(i + 1);
}
static void d12_query_end(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q || !q->counting) return;
    if (g_counting == h) query_close();
    q->counting = 0, q->ended = 1;
    q->fence = F->recording ? g_fence_next + 1 : g_fence_next;   /* the submission its last segment is in */
    if (g_counting == h) g_counting = 0;
}
static void d12_query_begin(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q) return;
    if (g_counting) d12_query_end(g_counting); /* one counts at a time */
    cmd();
    q->counting = 1, q->ended = 0, q->open = 0, q->nseg = 0, g_counting = h;
    query_open();
}
static int d12_query_result(gfx_query h, uint64_t *samples, int flush) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    *samples = 0;
    if (!q || !q->ended) return 1;             /* never counted: nothing passed */
    UINT64 done = ID3D12Fence_GetCompletedValue(g_fence);
    if (done < q->fence) {
        if (!flush) return 0;
        if (F->recording && q->fence > g_fence_next) submit_and_wait();   /* still being recorded */
        else wait_fence(q->fence);
    }
    for (int i = 0; i < q->nseg; i++) *samples += g_qmap[q->seg[i]];
    return 1;
}
static void d12_query_destroy(gfx_query h) {
    qry_t *q = SLOT(g_qry, g_nqry, h);
    if (!q) return;
    if (q->counting) d12_query_end(h);
    memset(q, 0, sizeof *q);                   /* its slots come round again in the ring */
}

/* ---- Direct3D 10/11's resource model: not on this backend (caps say so) ---- */
static gfx_buffer d12_buffer_create_use(unsigned use, size_t size, const void *data) {
    return d12_buffer_create(use & GFX_BUFUSE_INDEX ? GFX_BUF_INDEX : GFX_BUF_VERTEX, size, data);
}
static gfx_layout d12_layout_create(const gfx_layout_desc *d) { (void)d; return 0; }
static void d12_bind_uniform(int i, gfx_buffer b, size_t off, size_t size) { (void)i, (void)b, (void)off, (void)size; }
static void d12_bind_sampled(int i, gfx_view v, const gfx_sampler *s) { (void)i, (void)v, (void)s; }
static void d12_bind_storage(int i, gfx_buffer b, size_t off, size_t size) { (void)i, (void)b, (void)off, (void)size; }
static void d12_bind_image(int i, gfx_view v) { (void)i, (void)v; }
static gfx_pipeline d12_compute_create(gfx_shader cs, gfx_layout layout) { (void)cs, (void)layout; return 0; }
static void d12_dispatch(gfx_pipeline p, uint32_t x, uint32_t y, uint32_t z) { (void)p, (void)x, (void)y, (void)z; }
static void d12_buffer_copy(gfx_buffer f, size_t fo, gfx_buffer t, size_t to, size_t size) { (void)f, (void)fo, (void)t, (void)to, (void)size; }
static int d12_buffer_read(gfx_buffer b, size_t off, size_t size, void *out) { (void)b, (void)off, (void)size, (void)out; return -1; }
static void d12_clear_image(gfx_view v, const uint32_t bits[4]) { (void)v, (void)bits; }
static void d12_fill_buffer(gfx_buffer b, size_t off, size_t size, uint32_t word) { (void)b, (void)off, (void)size, (void)word; }

const gfx_backend gfx_d3d12 = {
    d12_open, d12_caps, d12_window, d12_drawable_size,
    d12_texture_create, d12_texture_upload, d12_texture_read, d12_texture_destroy,
    d12_buffer_create, d12_buffer_update, d12_buffer_destroy, d12_stream,
    d12_shader_create, d12_shader_destroy, d12_pipeline_create, d12_pipeline_destroy,
    d12_set_targets, d12_set_stencil_ref, d12_set_viewport, d12_set_scissor, d12_set_blend_color, d12_set_pipeline, d12_set_constants,
    d12_set_texture,
    d12_draw, d12_clear, d12_blit, d12_present,
    d12_query_create, d12_query_begin, d12_query_end, d12_query_result, d12_query_destroy,
    d12_leave, d12_last_error,
    d12_buffer_create_use, d12_layout_create, d12_view_create, d12_view_destroy, d12_bind_uniform, d12_bind_sampled, d12_bind_storage,
    d12_bind_image, d12_compute_create, d12_dispatch, d12_set_target_views, d12_texture_copy, d12_buffer_copy, d12_generate_mips,
    d12_texture_read_raw, d12_buffer_read, d12_clear_image, d12_fill_buffer,
};
#endif /* GFX_WITH_D3D12 */
