/*
 * host_lite.c - the portable spine of a win32hle host (see win32hle.h).
 *
 * Owns the recomp32 register file, the machine lock, each thread's simulated
 * TIB (g_fs_base), the dispatch lookups, the shim registry, and the explicit
 * native -> guest call. No inline asm and no OS exception handling: every
 * import is a C shim, so the guest -> native and native -> guest paths are both
 * ordinary C calls. Builds under gcc/clang -m32 and MSVC x86 alike.
 *
 * "lite" because it is the spine without a PE loader: enough to drive lifted
 * code and the shim layer (the selftest does exactly that). A full game host
 * adds image mapping and IAT binding on top; those are separate.
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include "win32hle.h"

/* ------------------------------------------------------------ register file
 * recomp_types.h declares these extern; exactly one translation unit defines
 * them, and for a win32hle host that is here. (Mirrors native32.c.) */
uint32_t  g_eax, g_ecx, g_edx, g_esp, g_ebx, g_esi, g_edi, g_ebp;
double    g_st[8];
int       g_fp_top;
#ifdef RECOMP_X87_RING
/* the x87 stack, a pointer into a long buffer (recomp_types.h fp_push_ring) */
double   g_stbuf[X87_RING], *g_stp = g_stbuf + X87_RING / 2;
int64_t  g_sti64buf[X87_RING], *g_sti64p = g_sti64buf + X87_RING / 2;
void recomp_x87_recentre(void) {
    double v[8];
    int64_t w[8];
    memcpy(v, g_stp, sizeof v), memcpy(w, g_sti64p, sizeof w);
    g_stp = g_stbuf + X87_RING / 2, g_sti64p = g_sti64buf + X87_RING / 2;
    memcpy(g_stp, v, sizeof v), memcpy(g_sti64p, w, sizeof w);
}
#define X87_TOP g_stp                   /* st(0..7), saved and loaded with a thread */
#else
#define X87_TOP g_st
#endif
uint16_t  g_fpu_cw = 0x027F;
uint16_t  g_seg_cs, g_seg_ds, g_seg_es, g_seg_fs, g_seg_gs, g_seg_ss;
uint64_t  g_mm[8];
xmm_t     g_xmm[8];
uint32_t  g_mxcsr = 0x1F80;
uint32_t  g_fs_base, g_gs_base;
ptrdiff_t g_mem_base = 0;   /* flat: 0; based: set by hle_mem_init (guest_mem.c) */
uint32_t  g_cur_func;
const char *g_cur_import;
uint32_t  g_icall_trace[ICALL_TRACE_SIZE], g_icall_from[ICALL_TRACE_SIZE];
uint32_t  g_icall_trace_idx, g_icall_count;

int win32hle_trace;

void hle_fatal(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "[win32hle] FATAL: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    abort();
}

/* --------------------------------------------------------------- the lock
 * One mutex serialises the (global) register file. A thread holds it while it
 * runs lifted code; mach_enter/mach_leave nest per thread (a shim that calls
 * back into the guest nests the claim) and only the outermost pair takes and
 * gives the mutex, saving and loading the thread's registers as it does.
 *
 * A thread gives the machine to others mid-run only through hle_yield and the
 * hle_block_begin/end pair, which save its registers first. (Unlocking from a
 * nested depth without that is how another thread's registers end up in this
 * one's lifted code.) Every import is a yield point when another thread is
 * waiting (shim_entry), as every native call is under native32, and so is
 * every RECOMP_YIELD_EVERY-th loop back-edge (recomp_yield_hook). */
/* Letting a waiter in: sched_yield gives the CPU up on a real OS; in a
 * browser's worker it returns at once, so the thread took the lock straight
 * back and a timer thread never ran (the game then waited forever for a tick
 * it never got). There, a short sleep instead. */
#ifdef __EMSCRIPTEN__
#include <unistd.h>
#define HLE_SPIN()  usleep(50)
#define HLE_SPINS   200
#else
#define HLE_SPIN()  sched_yield()
#define HLE_SPINS   1000
#endif
static pthread_mutex_t g_mach = PTHREAD_MUTEX_INITIALIZER;
static volatile int      g_waiters;     /* threads blocked in mach_take */
static volatile unsigned g_owner_gen;   /* bumped on every take */

extern volatile unsigned hle_dbg_takes;
int hle_debug_waiters(void) { return g_waiters; }
/* A thread letting a waiter have the machine waits for it to be taken. It
 * spun on sched_yield until then, a system call a turn: on macOS a game that
 * hands over often (Theme Park World, at every import while its other threads
 * want a turn) spent a twentieth of its main thread there. Off the browser it
 * sleeps on a condition variable instead, which the taker signals, for at
 * most 2 ms (a missed signal costs no more than that). */
#ifndef __EMSCRIPTEN__
static pthread_mutex_t g_hand_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_hand_cv = PTHREAD_COND_INITIALIZER;
static volatile int    g_hand_watchers;
#endif
static void mach_take(void) {
    __sync_fetch_and_add(&g_waiters, 1);
    pthread_mutex_lock(&g_mach);
    __sync_fetch_and_sub(&g_waiters, 1);
    g_owner_gen++;
    hle_dbg_takes++;
#ifndef __EMSCRIPTEN__
    __sync_synchronize();                     /* the new owner, before reading the watchers */
    if (g_hand_watchers) {
        pthread_mutex_lock(&g_hand_mx);
        pthread_cond_broadcast(&g_hand_cv);
        pthread_mutex_unlock(&g_hand_mx);
    }
#endif
}
/* Until another thread has taken the machine since gen, nobody waits for it,
 * or the turn has been long enough. */
static void hand_wait(unsigned gen) {
#ifdef __EMSCRIPTEN__
    for (int spins = 0; g_waiters && g_owner_gen == gen && spins < HLE_SPINS; spins++) HLE_SPIN();
#else
    if (!g_waiters || g_owner_gen != gen) return;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 2000000;
    if (ts.tv_nsec >= 1000000000) ts.tv_sec++, ts.tv_nsec -= 1000000000;
    pthread_mutex_lock(&g_hand_mx);
    g_hand_watchers++;
    __sync_synchronize();                     /* watching, before reading the owner */
    while (g_waiters && g_owner_gen == gen)
        if (pthread_cond_timedwait(&g_hand_cv, &g_hand_mx, &ts)) break;
    g_hand_watchers--;
    pthread_mutex_unlock(&g_hand_mx);
#endif
}

typedef struct {
    uint32_t eax, ecx, edx, esp, ebx, esi, edi, ebp, fs, cur;
    double   st[8];
    int      fp_top;
    uint16_t fpu_cw;
    uint64_t mm[8];
    xmm_t    xmm[8];
} regs_t;

static void regs_save(regs_t *r) {
    r->eax=g_eax; r->ecx=g_ecx; r->edx=g_edx; r->esp=g_esp;
    r->ebx=g_ebx; r->esi=g_esi; r->edi=g_edi; r->ebp=g_ebp;
    r->fs=g_fs_base; r->cur=g_cur_func;
    memcpy(r->st, X87_TOP, sizeof r->st); r->fp_top=g_fp_top; r->fpu_cw=g_fpu_cw;
    memcpy(r->mm, g_mm, sizeof g_mm);
    memcpy(r->xmm, g_xmm, sizeof g_xmm);
}
static void regs_load(const regs_t *r) {
    g_eax=r->eax; g_ecx=r->ecx; g_edx=r->edx; g_esp=r->esp;
    g_ebx=r->ebx; g_esi=r->esi; g_edi=r->edi; g_ebp=r->ebp;
    g_fs_base=r->fs; g_cur_func=r->cur;
    memcpy(X87_TOP, r->st, sizeof r->st); g_fp_top=r->fp_top; g_fpu_cw=r->fpu_cw;
    memcpy(g_mm, r->mm, sizeof g_mm);
    memcpy(g_xmm, r->xmm, sizeof g_xmm);     /* a loop's running sum is in one when the machine changes hands at a back-edge */
}

/* A guest thread's stack and simulated TIB. Lifted code reads fs:[n] as
 * MEM32(g_fs_base + n); the host's own TLS stays separate, so a guest SEH frame
 * never lands on a chain the host walks. */
#define GUEST_STACK (4u << 20)

static uint32_t make_tib(uint32_t lo, uint32_t hi) {
    uint32_t *t = (uint32_t *)hle_alloc(0x1000);
    if (!t) hle_fatal("no guest memory for a thread block");
    t[0]        = 0xFFFFFFFFu;                 /* ExceptionList: end of chain */
    t[1]        = hi;                          /* StackBase                   */
    t[2]        = lo;                          /* StackLimit                  */
    t[0x18/4]   = hle_va(t);                   /* Self (fs:[0x18])            */
    return hle_va(t);
}

typedef struct { regs_t r; int depth, inited; } mstate;
static __thread mstate g_ms;

void mach_enter(void) {
    if (g_ms.depth++ == 0) {
        if (!g_ms.inited) {
            uint32_t lo = hle_vm_reserve(0, GUEST_STACK);
            if (!lo) hle_fatal("no guest memory for a thread's stack");
            g_ms.r.esp    = lo + GUEST_STACK - 64;
            g_ms.r.fs     = make_tib(lo, lo + GUEST_STACK);
            g_ms.r.fpu_cw = 0x027F;
            g_ms.inited   = 1;
        }
        mach_take();
        regs_load(&g_ms.r);
    }
}
void (*hle_leave_hook)(int waiting);
void mach_leave(void) {
    if (--g_ms.depth == 0) {
        if (hle_leave_hook) hle_leave_hook(1);      /* a thread that has finished is not coming back for what it holds */
        regs_save(&g_ms.r);
        pthread_mutex_unlock(&g_mach);
    }
}

/* Give the machine up around a wait (a Sleep, an event, a contended critical
 * section). The registers go with it; nothing between begin and end may touch
 * the register file or guest-shared host state. */
static __thread unsigned g_block_gen;
static void block_begin(int waiting) {
    if (!g_ms.depth) return;
    if (hle_leave_hook) hle_leave_hook(waiting);
    regs_save(&g_ms.r);
    g_block_gen = g_owner_gen;
    pthread_mutex_unlock(&g_mach);
}
void hle_block_begin(void) { block_begin(1); }
/* The mutex is not fair: a thread that gives the machine up for a moment
 * (a wait with no timeout, polled in a loop) took it straight back, and a
 * timer callback waiting for the machine while holding a game mutex never
 * ran, so the loop polling that mutex never ended. Coming back, a thread
 * first lets a waiter have its turn. */
void hle_block_end(void) {
    if (!g_ms.depth) return;
    hand_wait(g_block_gen);
    mach_take();
    regs_load(&g_ms.r);
}

/* Let a waiting thread have the machine, if there is one. The mutex is not
 * fair, so this waits until someone else has actually taken it. */
volatile unsigned hle_dbg_yields, hle_dbg_handed, hle_dbg_timeouts, hle_dbg_takes;
void hle_yield(void) {
    if (!g_waiters || !g_ms.depth) return;
    unsigned gen = g_owner_gen;
    hle_dbg_yields++;
    block_begin(0);                                  /* not waiting: a drawing thread keeps its context unless one is wanted */
    hand_wait(gen);
    if (g_owner_gen != gen) hle_dbg_handed++; else if (g_waiters) hle_dbg_timeouts++;
    hle_block_end();
}

/* On the Switch a thread stays on the core it was started on, and every
 * thread is started on the core of the program's first: a music thread's
 * decoder, the mixer and the timers all took their turns out of the game's
 * own time, with two cores idle beside it. A thread that is not the first
 * calls this as it starts, and is the other two cores' from then on. */
#ifdef __SWITCH__
uint32_t svcSetThreadCoreMask(uint32_t handle, int32_t preferred_core, uint32_t affinity_mask);
#define CUR_THREAD 0xFFFF8000u
int hle_threads_aside = 1;
void hle_thread_aside(void) { if (hle_threads_aside) svcSetThreadCoreMask(CUR_THREAD, 1, 1u << 1 | 1u << 2); }
#else
int hle_threads_aside = 1;
void hle_thread_aside(void) {}
#endif

/* ------------------------------------------------------------- dispatch
 * recomp_lookup searches the generated dispatch table (declared extern in
 * recomp_types.h; defined by the lifted program, or the selftest).
 *
 * The table is laid out again as one small number for every byte of the
 * lifted code's address range (a function's place in the table, plus one):
 * an indirect call is then two loads, where the search is thirteen probes for
 * 7,000 functions, and a game makes thousands of such calls a frame. It is
 * made at the first lookup; not at all when the range is too wide for it or
 * the functions too many, and then the search is used. */
#define FLAT_MAX_SPAN (32u << 20)
static uint16_t *g_flat;
static uint32_t g_flat_lo, g_flat_span;
static int g_flat_tried;
static void dispatch_flatten(void) {
    g_flat_tried = 1;
    if (!recomp_dispatch_count || recomp_dispatch_count >= 0xFFFFu) return;
    uint32_t lo = recomp_dispatch_table[0].address;
    uint32_t span = recomp_dispatch_table[recomp_dispatch_count - 1].address - lo + 1;
    if (span > FLAT_MAX_SPAN) return;
    uint16_t *t = calloc(span, sizeof *t);
    if (!t) return;
    for (uint32_t i = 0; i < recomp_dispatch_count; i++)
        if (recomp_dispatch_table[i].address - lo < span) t[recomp_dispatch_table[i].address - lo] = (uint16_t)(i + 1);
    g_flat_lo = lo, g_flat_span = span, g_flat = t;
}
recomp_func_t recomp_lookup(uint32_t va) {
    if (!g_flat_tried) dispatch_flatten();
    if (g_flat) {
        uint32_t at = va - g_flat_lo, i = at < g_flat_span ? g_flat[at] : 0;
        return i ? recomp_dispatch_table[i - 1].func : NULL;
    }
    uint32_t lo = 0, hi = recomp_dispatch_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2, m = recomp_dispatch_table[mid].address;
        if (m == va) return recomp_dispatch_table[mid].func;
        if (m < va) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

/* --------------------------------------------------------- shim registry
 * Each shim gets a synthetic VA in a reserved range that no real image uses. */
#define SHIM_BASE  0x7F000000u
#define SHIM_STEP  16u
#define MAX_SHIMS  2048
static struct { const char *name; recomp_func_t fn; uint32_t va; } g_shim[MAX_SHIMS];
static int g_shim_n;

int win32hle_register(const win32hle_shim *shims) {
    int added = 0;
    for (; shims->name; shims++) {
        if (g_shim_n >= MAX_SHIMS) hle_fatal("too many shims");
        g_shim[g_shim_n].name = shims->name;
        g_shim[g_shim_n].fn   = shims->fn;
        g_shim[g_shim_n].va   = SHIM_BASE + SHIM_STEP * (uint32_t)g_shim_n;
        g_shim_n++; added++;
    }
    return added;
}
uint32_t hle_resolve(const char *name) {
    for (int i = 0; i < g_shim_n; i++)
        if (!strcmp(g_shim[i].name, name)) return g_shim[i].va;
    return 0;
}
const char *hle_name(uint32_t va) {
    for (int i = 0; i < g_shim_n; i++) if (g_shim[i].va == va) return g_shim[i].name;
    return NULL;
}

/* The shim VA last dispatched, so the unimplemented-import stub can name itself
 * (its fn is shared, so it learns which import it is from here). */
static uint32_t g_last_import_va;

/* An import VA that is one of our synthetic shim VAs resolves to its shim,
 * entered through shim_entry: the lookup and the call are back to back on the
 * thread that holds the machine, so the index passes through a global. */
static volatile uint32_t g_pending_shim;
hle_thread_seen hle_threads[HLE_THREADS_SEEN];
int hle_threads_watched;
/* Per-import time (inclusive: a shim that runs guest callbacks counts them)
 * on the thread that called hle_mark_main_thread (the game's main loop, so a
 * worker blocked in a wait does not hide what the loop does), and the import
 * that thread runs now (-1: guest code), for a host's performance log. Off
 * until hle_shim_timing is set: the clock (hle_ticks) is read twice a call. */
int hle_shim_timing;
uint64_t hle_shim_ns_main[MAX_SHIMS];
volatile int hle_in_shim_main = -1;
static __thread int t_is_main;
void hle_mark_main_thread(void) { t_is_main = 1; }
int hle_shim_total(void) { return g_shim_n; }
const char *hle_shim_name_at(int i) { return i >= 0 && i < g_shim_n ? g_shim[i].name : NULL; }
uint64_t hle_mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec; }
/* A cheaper clock for short spans: the CPU's time-stamp counter, a few cycles
 * to read where CLOCK_MONOTONIC takes tens of ns, scaled to ns by
 * hle_tsc_calibrate. Until that finds a constant-rate counter, ticks are ns
 * from CLOCK_MONOTONIC. */
static volatile uint64_t g_tsc_mul;              /* ns per tick, 32.32 fixed point; 0: no counter */
#if (defined(__x86_64__) || defined(__i386__)) && !defined(__EMSCRIPTEN__)
#include <x86intrin.h>
uint64_t hle_ticks(void) { return g_tsc_mul ? __rdtsc() : hle_mono_ns(); }
void hle_tsc_calibrate(void) {
    static uint64_t tsc0, ns0;
    static int ok = -1;
    if (ok < 0) {
        char line[4096]; ok = 0;
        FILE *f = fopen("/proc/cpuinfo", "r");
        while (f && fgets(line, sizeof line, f))
            if (!strncmp(line, "flags", 5)) { ok = strstr(line, " constant_tsc") && strstr(line, " nonstop_tsc"); break; }
        if (f) fclose(f);
        if (!ok) return;
        tsc0 = __rdtsc(), ns0 = hle_mono_ns();
        struct timespec d = { 0, 20000000 };    /* 20 ms: 1e-4 at worst; later calls refine it */
        nanosleep(&d, NULL);
    }
    if (!ok) return;
    uint64_t t = __rdtsc(), n = hle_mono_ns();
    if (t > tsc0 && n > ns0) g_tsc_mul = (uint64_t)((double)(n - ns0) / (double)(t - tsc0) * 4294967296.0);
}
#else
uint64_t hle_ticks(void) { return hle_mono_ns(); }
void hle_tsc_calibrate(void) {}
#endif
uint64_t hle_ticks_ns(uint64_t d) {
    uint64_t m = g_tsc_mul;
#if defined(__SIZEOF_INT128__)
    return m ? (uint64_t)(((unsigned __int128)d * m) >> 32) : d;
#else
    return m ? (d >> 32) * m + (((d & 0xFFFFFFFFu) * m) >> 32) : d;
#endif
}
static void shim_entry(void) {
    uint32_t i = g_pending_shim;
    int seat = HLE_THREADS_SEEN;
    if (hle_threads_watched) {                 /* a thread's own variable is a call to find, where there is no register for it */
        static __thread int mine = -1;
        static int seats;
        if (mine < 0) mine = __sync_fetch_and_add(&seats, 1);
        seat = mine;
    }
    if (seat < HLE_THREADS_SEEN) {
        hle_thread_seen *t = &hle_threads[seat];
        t->shim = g_shim[i].name, t->from = g_cur_func, t->calls++, t->inside = 1;
    }
    /* HLE_SHIMTRACE=prefix: every call of a shim whose name starts so, with
     * its first four argument words (HLE_SHIMTRACE= alone: every shim). */
    static const char *trace;
    static int tracing = -1;
    if (tracing < 0) trace = getenv("HLE_SHIMTRACE"), tracing = trace != NULL;
    if (tracing && !strncmp(g_shim[i].name, trace, strlen(trace)))
        fprintf(stderr, "[shim] thread %04X: %s(%08X, %08X, %08X, %08X, ...) under sub_%08X\n",
                (unsigned)((uintptr_t)pthread_self() >> 4) & 0xFFFFu, g_shim[i].name, A32(0), A32(1), A32(2), A32(3), g_cur_func);
    if (g_waiters) hle_yield();
    g_last_import_va = g_shim[i].va;                     /* again: the thread that ran meanwhile set its own */
    g_cur_import = g_shim[i].name;
    if (!(hle_shim_timing && t_is_main)) { g_shim[i].fn(); return; }
    int outer = hle_in_shim_main;
    hle_in_shim_main = (int)i;
    uint64_t t0 = hle_ticks();
    g_shim[i].fn();
    if (seat < HLE_THREADS_SEEN) hle_threads[seat].inside = 0;
    hle_shim_ns_main[i] += hle_ticks_ns(hle_ticks() - t0);
    hle_in_shim_main = outer;
}
/* recomp_types.h's recomp_is_import: imports first, never cached */
static int is_import_va(uint32_t va) { return va >= SHIM_BASE && va < SHIM_BASE + SHIM_STEP * (uint32_t)g_shim_n; }
__attribute__((constructor)) static void install_import_test(void) { recomp_is_import = is_import_va; }
recomp_func_t recomp_lookup_import(uint32_t va) {
    if (va < SHIM_BASE || va >= SHIM_BASE + SHIM_STEP * (uint32_t)g_shim_n) return NULL;
    uint32_t i = (va - SHIM_BASE) / SHIM_STEP;
    if (i < (uint32_t)g_shim_n && g_shim[i].va == va) {
        g_last_import_va = va;
        g_cur_import = g_shim[i].name;
        if (win32hle_trace) fprintf(stderr, "[hle] %s\n", g_shim[i].name);
        g_pending_shim = i;
        return shim_entry;
    }
    return NULL;
}
/* An indirect call asks this first, and here it is the whole answer: a
 * shim's address is told by its range alone, and anything below it is lifted
 * code or nothing. (What it does not know, the call asks the two above for
 * again, and reports.) */
recomp_func_t recomp_lookup_manual(uint32_t va) {
    return va >= SHIM_BASE ? recomp_lookup_import(va) : recomp_lookup(va);
}

/* Permissive bind: unresolved imports bind here instead of failing. A stdcall
 * import can't be a silent no-op (it would not pop its args and the stack would
 * drift), so this names itself from the last-dispatched VA and stops — giving
 * the exact import the running program reached and who called it. Implement
 * that import, rerun, get the next. */
static void hle_unimplemented(void) {
    const char *nm = hle_name(g_last_import_va);
    hle_fatal("unimplemented import %s (0x%08X) called from guest 0x%08X",
              nm ? nm : "?", g_last_import_va, g_cur_func);
}

/* Resolve a name to a shim VA, or register a self-naming stub for it and return
 * that. Used as the resolver for a permissive bind. */
uint32_t hle_resolve_or_stub(const char *name) {
    uint32_t va = hle_resolve(name);
    if (va) return va;
    if (g_shim_n >= MAX_SHIMS) hle_fatal("too many shims");
    /* names from the IAT outlive the bind; the loader's image is mapped for the
     * whole run, so keeping the pointer is safe. */
    g_shim[g_shim_n].name = name;
    g_shim[g_shim_n].fn   = hle_unimplemented;
    g_shim[g_shim_n].va   = SHIM_BASE + SHIM_STEP * (uint32_t)g_shim_n;
    return g_shim[g_shim_n++].va;
}

/* ------------------------------------------------------- native -> guest */
uint32_t hle_call_guest(uint32_t va, int nargs, const uint32_t *args) {
    mach_enter();
    recomp_func_t f = recomp_lookup(va);       /* under the machine: shim_entry's index is shared */
    if (!f) f = recomp_lookup_import(va);
    if (!f) hle_fatal("no lifted function at 0x%08X", va);
    regs_t saved; regs_save(&saved);
    for (int i = nargs - 1; i >= 0; i--) PUSH32(g_esp, args[i]);
    PUSH32(g_esp, RECOMP_RETADDR);
    f();
    uint32_t eax = g_eax;
    regs_load(&saved);
    mach_leave();
    return eax;
}

/* Loops in lifted code hand the machine over too (RECOMP_BACKEDGE). */
static void yield_hook(void) { hle_yield(); }
__attribute__((constructor)) static void install_yield_hook(void) { recomp_yield_hook = yield_hook; }

/* ---------------------------------------------------------- handles
 * Kernel objects the guest holds by HANDLE: files, find searches, events,
 * mutexes... A handle is 0x100 + 4*slot (never 0, never INVALID_HANDLE_VALUE),
 * typed so a file call given an event's handle fails as on Windows. Each type
 * may register a closer for CloseHandle. Guest code calls these under the
 * machine; a host thread that touches the table must hold it too. */
#define MAX_HANDLES 4096
static struct { int type; void *obj; } g_handle[MAX_HANDLES];
static void (*g_closer[32])(void *);

uint32_t hle_handle_alloc(int type, void *obj) {
    for (int i = 1; i < MAX_HANDLES; i++)
        if (!g_handle[i].type) { g_handle[i].type = type; g_handle[i].obj = obj; return 0x100u + 4u * (uint32_t)i; }
    return 0;
}
static int handle_slot(uint32_t h) {
    if (h < 0x100u || (h & 3u)) return -1;
    uint32_t i = (h - 0x100u) / 4u;
    return i < MAX_HANDLES && g_handle[i].type ? (int)i : -1;
}
void *hle_handle_obj(uint32_t h, int type) {
    int i = handle_slot(h);
    return i >= 0 && (type == 0 || g_handle[i].type == type) ? g_handle[i].obj : NULL;
}
int hle_handle_type(uint32_t h) { int i = handle_slot(h); return i >= 0 ? g_handle[i].type : 0; }
void hle_handle_set_closer(int type, void (*fn)(void *)) { if (type > 0 && type < 32) g_closer[type] = fn; }
int hle_handle_close(uint32_t h) {
    int i = handle_slot(h);
    if (i < 0) return 0;
    int type = g_handle[i].type;
    void *obj = g_handle[i].obj;
    g_handle[i].type = 0, g_handle[i].obj = NULL;
    if (type > 0 && type < 32 && g_closer[type]) g_closer[type](obj);
    return 1;
}
