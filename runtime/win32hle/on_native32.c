/*
 * on_native32.c - what win32hle's Direct3D 9 (d3d9*.c, d3dx9.c) needs from
 * the rest of win32hle, answered on a Windows host (runtime/native32), so
 * that a game there draws through pcrecomp's own Direct3D 9 and a gfx backend
 * (Vulkan, Direct3D 12) and not through Windows' d3d9.dll.
 *
 * On native32 the guest is a 32-bit Windows program in a 32-bit process:
 * guest addresses are host addresses (HLE_FLAT), the game's windows are real
 * windows and Windows does its input, sound and files. Only the shim
 * registry, the heap, COM's bookkeeping and the clock are needed, and they
 * are here:
 *
 *   - a shim (an import, a COM method) gets its VA from native32_add_shim, so
 *     lifted code calls it as it calls any of native32's shims, and Windows'
 *     own code (D3DX's, a host's settings menu drawn with Dear ImGui's
 *     Direct3D 9 backend) through native32's exception handler, as it calls
 *     back into the guest;
 *   - the heap is the process heap, 16-byte aligned (memory the guest is
 *     handed: buffers and pictures it locks).
 *
 * A host binds win32hle_d3d9 and win32hle_d3dx9 (their names: Direct3DCreate9,
 * D3DX*) in place of the DLLs' exports, and sets hle_d3d9_host_window.
 *
 * Built with HLE_ON_NATIVE32 and HLE_WITH_D3D9, MSVC x86 like native32.
 */
#if defined(HLE_ON_NATIVE32) && defined(HLE_WITH_D3D9)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <malloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win32hle.h"
uint32_t native32_add_shim(const char *name, recomp_func_t fn);    /* native32.h (whose own names clash with win32hle.h's) */

/* ---- the shim registry ---- */
#define MAX_NAMED 4096
static struct { const char *name; uint32_t va; } g_named[MAX_NAMED];
static int g_nnamed;
static CRITICAL_SECTION g_lock;
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK lock_init(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o, (void)p, (void)c; InitializeCriticalSection(&g_lock); return TRUE; }
static void locked(int on) {
    if (on) InitOnceExecuteOnce(&g_once, lock_init, NULL, NULL), EnterCriticalSection(&g_lock);
    else LeaveCriticalSection(&g_lock);
}

static uint32_t find(const char *name) {
    for (int i = 0; i < g_nnamed; i++)
        if (!strcmp(g_named[i].name, name)) return g_named[i].va;
    return 0;
}
static uint32_t add(const char *name, recomp_func_t fn) {
    if (g_nnamed >= MAX_NAMED) { fprintf(stderr, "[d3d9] too many shims (%s)\n", name); exit(3); }
    uint32_t va = native32_add_shim(name, fn);
    g_named[g_nnamed].name = name, g_named[g_nnamed++].va = va;
    return va;
}

int win32hle_register(const win32hle_shim *shims) {
    int n = 0;
    locked(1);
    for (; shims->name; shims++, n++)
        if (!find(shims->name)) add(shims->name, shims->fn);
    locked(0);
    return n;
}
uint32_t hle_resolve(const char *name) {
    locked(1);
    uint32_t va = find(name);
    locked(0);
    return va;
}
const char *hle_name(uint32_t va) {
    const char *nm = NULL;
    locked(1);
    for (int i = 0; i < g_nnamed && !nm; i++) if (g_named[i].va == va) nm = g_named[i].name;
    locked(0);
    return nm;
}
/* A method nobody wrote: it cannot know how many arguments to take off the
 * stack, so it stops the run and names itself (native32 put its name in
 * g_cur_import as it was looked up). */
static void unimplemented(void) {
    fprintf(stderr, "[d3d9] %s was called (from 0x%08X), which is not written yet\n",
            g_cur_import ? g_cur_import : "an unwritten method", g_cur_func);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 3);
}
uint32_t hle_resolve_or_stub(const char *name) {
    locked(1);
    uint32_t va = find(name);
    if (!va) va = add(name, unimplemented);
    locked(0);
    return va;
}

/* ---- the heap ---- */
void *hle_heap_alloc(uint32_t n, int zero) {
    void *p = _aligned_malloc(n ? n : 1, 16);
    if (p && zero) memset(p, 0, n ? n : 1);
    return p;
}
void *hle_heap_realloc(void *p, uint32_t n, int zero) {
    size_t old = p ? _aligned_msize(p, 16, 0) : 0;
    void *q = _aligned_realloc(p, n ? n : 1, 16);
    if (q && zero && n > old) memset((char *)q + old, 0, n - old);
    return q;
}
void hle_heap_free(void *p) { if (p) _aligned_free(p); }
uint32_t hle_heap_size(const void *p) { return p ? (uint32_t)_aligned_msize((void *)p, 16, 0) : 0; }

/* ---- COM objects of the host's own (ole32.c's, without the rest of OLE) ---- */
uint32_t hle_com_vtable(const win32hle_shim *methods) {
    int n = 0;
    while (methods[n].name) n++;
    uint32_t *vt = (uint32_t *)hle_heap_alloc(4u * (uint32_t)n + 4u, 1);
    win32hle_register(methods);
    for (int i = 0; i < n; i++) vt[i] = hle_resolve(methods[i].name);
    return hle_va(vt);
}
uint32_t hle_com_new(uint32_t vtable, uint32_t size) {
    uint32_t *o = (uint32_t *)hle_heap_alloc(size < 8 ? 8 : size, 1);
    o[0] = vtable, o[1] = 1;
    return hle_va(o);
}
void hle_com_free(uint32_t obj) { hle_heap_free(hle_ptr(obj)); }
void hle_com_QueryInterface(void) {                      /* (this, iid, &out) */
    uint32_t self = A32(0);
    if (A32(2)) MEM32(A32(2)) = self;
    MEM32(self + 4)++;
    RET(0, 3);
}
void hle_com_AddRef(void) { RET(++MEM32(A32(0) + 4), 1); }
void hle_com_Release(void) {
    uint32_t self = A32(0), n = --MEM32(self + 4);
    if (!n) hle_com_free(self);
    RET(n, 1);
}

/* ---- time, threads, files ---- */
hle_perf_t hle_perf;
int hle_perf_on, hle_perf_phases;
uint64_t hle_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
void hle_perf_take(hle_perf_t *out) {
    *out = hle_perf;
    memset(&hle_perf, 0, sizeof hle_perf);
}
/* Drawing happens with the machine held, on whichever guest thread calls: the
 * backend has nothing that belongs to a thread (Vulkan, Direct3D 12). */
void (*hle_leave_hook)(int waiting);
void hle_yield(void) {}
/* A guest's path is a Windows path already, and the working directory is the game's. */
int hle_host_path(const char *guest, char *out, size_t n) {
    if (!guest || !n || strlen(guest) >= n) return 0;
    strcpy(out, guest);
    return 1;
}
#endif /* HLE_ON_NATIVE32 && HLE_WITH_D3D9 */
