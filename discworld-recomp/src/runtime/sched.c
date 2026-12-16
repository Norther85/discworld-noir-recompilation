/*
 * Tinsel's process scheduler on host fibers.
 *
 * Discworld Noir runs its game logic as cooperative "processes" (pc\winsched.c
 * in the original). Each one has a 0x858-byte slot in one pool: a header, and
 * a stack of about 2 KB that grows down toward a magic byte (0x77 at +0x58)
 * that ProcessSleep and friends check. Two hand-written routines switch
 * between them, like setjmp and longjmp across stacks:
 *
 *   0x0041ABD8 save(ctx = eax): ebx ecx edx esi edi ebp, the return address
 *              and esp into ctx[0..0x1C]; returns 0.
 *   0x0041ABF5 restore(ctx = eax, value = edx or 1): esp from ctx, registers
 *              back, and "returns" from that save a second time with eax =
 *              value. A new process's ctx is not from a save: ProcessCreate
 *              puts its start function and the top of its slot's stack in
 *              ctx[0x18] and ctx[0x1C], so restore enters it there.
 *
 * On Windows 10/11 the original dies on those 2 KB stacks: every Win32 call a
 * process makes (DirectDraw, DirectSound, the message loop) runs on the
 * process's stack too, and today's system DLLs need far more than 2 KB, so
 * the call tramples the next slot's header and the scheduler stops with
 * "ProcessSleep() error 2" (a slot that lost its magic byte). Recompiled, a
 * Win32 call runs on the host's stack (native32's bridge), so only the game's
 * own frames are on the 2 KB stacks, as they were on Windows 95.
 *
 * What remains is the switch. In lifted code a guest `ret` is a C return, so
 * a stack switch needs a host stack per process: each process runs on a host
 * fiber of its own, and the main loop (the scheduler's own ctx, 0x005C81C4)
 * on the thread's. A save records which fiber made it and where its caller
 * continues (g_sched_resume, set before the call by the generated code);
 * every body that calls save has an eh32 landing pad there (run_lift.py).
 * A restore switches to the fiber that saved ctx, which jumps to that pad
 * with the registers the restore put back; a ctx no save made is a new
 * process, started on a fiber of its own.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdint.h>

#include "native32.h"
#include "recomp_types.h"

#define PROC_POOL      0x005C8A18u   /* -> the process slots */
#define FIBER_RESERVE  (4u << 20)    /* host stack per process: lifted frames are big */

uint32_t g_sched_resume;             /* set by the generated code before each save */
int g_sched_log;                     /* --sched-log */

typedef struct fib {
    LPVOID fiber;
    struct recomp_ehframe* frames;   /* this fiber's eh32 landing pads */
    uint32_t start, start_esp;       /* a new process: where it begins */
    uint32_t ctx;                    /* the slot ctx it was started for (0: the thread's own) */
    int dead;                        /* its process's slot was reused: delete when not running */
} fib_t;

typedef struct {
    uint32_t ctx;
    fib_t* owner;                    /* the fiber whose save filled ctx */
    uint32_t ret, esp;               /* what that save wrote, to tell it from a new process */
} saved_t;

static saved_t g_saved[128];
static int g_nsaved;
static fib_t g_main;                 /* the thread that runs the main loop */
static fib_t* g_cur;
static fib_t* g_zombie;              /* a fiber to delete once off it */
static unsigned g_nfibers, g_switches;
/* The fiber last started for each ctx: a slot's next process replaces it.
 * Found through the saves alone, a process that ended without ever yielding
 * (never saved) kept its fiber, and 4 MB of address space with it, for good:
 * after about 800 such processes CreateFiberEx failed (an hour's play). */
static struct { uint32_t ctx; fib_t* fib; } g_byctx[256];
static int g_nbyctx;
static unsigned g_live;

static fib_t** fiber_slot(uint32_t ctx) {
    for (int i = 0; i < g_nbyctx; i++)
        if (g_byctx[i].ctx == ctx) return &g_byctx[i].fib;
    if (g_nbyctx == (int)(sizeof g_byctx / sizeof g_byctx[0])) {
        fprintf(stderr, "[sched] more than %d process contexts\n", g_nbyctx);
        TerminateProcess(GetCurrentProcess(), 5);
    }
    g_byctx[g_nbyctx].ctx = ctx;
    g_byctx[g_nbyctx].fib = NULL;
    return &g_byctx[g_nbyctx++].fib;
}

static saved_t* saved_of(uint32_t ctx, int make) {
    for (int i = 0; i < g_nsaved; i++)
        if (g_saved[i].ctx == ctx) return &g_saved[i];
    if (!make) return NULL;
    if (g_nsaved == (int)(sizeof g_saved / sizeof g_saved[0])) {
        fprintf(stderr, "[sched] more than %d contexts\n", g_nsaved);
        TerminateProcess(GetCurrentProcess(), 5);
    }
    g_saved[g_nsaved].ctx = ctx;
    return &g_saved[g_nsaved++];
}

static void ensure_main(void) {
    if (g_cur) return;
    g_main.fiber = ConvertThreadToFiberEx(&g_main, FIBER_FLAG_FLOAT_SWITCH);
    if (!g_main.fiber) {
        fprintf(stderr, "[sched] ConvertThreadToFiber failed (%lu)\n", GetLastError());
        TerminateProcess(GetCurrentProcess(), 5);
    }
    g_cur = &g_main;
}

/* Continue at the landing pad after the save that filled this fiber's ctx:
 * the registers are already the ctx's (set by whoever switched here). */
static void land(uint32_t resume) {
    recomp_ehframe_t* f = recomp_eh_owner(g_esp);
    if (!f) {
        fprintf(stderr, "[sched] no landing pad above esp %08X for 0x%08X\n", g_esp, resume);
        TerminateProcess(GetCurrentProcess(), 5);
    }
    recomp_eh_resume(f, resume);
}

static uint32_t g_land_at;           /* where the fiber switched to lands */

static void switch_to(fib_t* to) {
    fib_t* me = g_cur;
    me->frames = (struct recomp_ehframe*)native32_eh_frames();
    g_cur = to;
    g_switches++;
    SwitchToFiber(to->fiber);
    /* Back on this fiber: someone restored a ctx this fiber saved. */
    native32_set_eh_frames(me->frames);
    if (g_zombie && g_zombie != g_cur) {
        DeleteFiber(g_zombie->fiber);
        free(g_zombie);
        g_zombie = NULL;
    }
    land(g_land_at);
}

static void WINAPI process_main(LPVOID p) {
    fib_t* me = (fib_t*)p;
    native32_set_eh_frames(NULL);
    if (g_zombie && g_zombie != g_cur) {
        DeleteFiber(g_zombie->fiber);
        free(g_zombie);
        g_zombie = NULL;
    }
    /* As restore leaves it: esp at the slot's top, the start function
     * "returned to". The lifted callee pops a return address, so one is
     * pushed (the original's own pushes went to the same words). */
    recomp_func_t fn = recomp_resolve(me->start);
    if (g_sched_log)
        fprintf(stderr, "[sched] process ctx %08X starts at 0x%08X, esp %08X\n", me->ctx, me->start, g_esp);
    if (!fn) {
        fprintf(stderr, "[sched] process start 0x%08X is not lifted\n", me->start);
        TerminateProcess(GetCurrentProcess(), 5);
    }
    g_esp -= 4;
    MEM32(g_esp) = 0;
    g_cur_func = me->start;
    fn();
    /* A process never returns on the original (its ret would leave the
     * slot); it ends by killing itself, which switches away for good. */
    fprintf(stderr, "[sched] process ctx %08X (start 0x%08X) returned\n", me->ctx, me->start);
    TerminateProcess(GetCurrentProcess(), 5);
}

/* 0x0041ABD8 */
void sub_0041ABD8(void) {
    uint32_t ctx = g_eax, esp = g_esp + 4;   /* esp as the caller has it after the call */
    ensure_main();
    MEM32(ctx + 0x00) = g_ebx;
    MEM32(ctx + 0x04) = g_ecx;
    MEM32(ctx + 0x08) = g_edx;
    MEM32(ctx + 0x0C) = g_esi;
    MEM32(ctx + 0x10) = g_edi;
    MEM32(ctx + 0x14) = g_ebp;
    MEM32(ctx + 0x18) = g_sched_resume;
    MEM32(ctx + 0x1C) = esp;
    saved_t* s = saved_of(ctx, 1);
    s->owner = g_cur;
    s->ret = g_sched_resume;
    s->esp = esp;
    g_esp = esp;                             /* ret */
    g_eax = 0;
}

/* 0x0041ABF5 */
void sub_0041ABF5(void) {
    uint32_t ctx = g_eax, value = g_edx ? g_edx : 1;
    uint32_t ret = MEM32(ctx + 0x18), esp = MEM32(ctx + 0x1C);
    ensure_main();
    saved_t* s = saved_of(ctx, 0);
    g_ebx = MEM32(ctx + 0x00);
    g_ecx = MEM32(ctx + 0x04);
    g_edx = MEM32(ctx + 0x08);
    g_esi = MEM32(ctx + 0x0C);
    g_edi = MEM32(ctx + 0x10);
    g_ebp = MEM32(ctx + 0x14);
    g_esp = esp;
    g_eax = value;
    if (s && s->owner && s->ret == ret && s->esp == esp) {
        g_land_at = ret;
        if (s->owner == g_cur) land(ret);    /* a longjmp on this stack */
        switch_to(s->owner);                 /* does not come back here */
    }
    /* A new process: its own fiber. The slot's earlier one (a process that
     * ended there) is never resumed again. */
    fib_t** slot = fiber_slot(ctx);
    fib_t* old = *slot;
    for (int i = 0; i < g_nsaved; i++)
        if (old && g_saved[i].owner == old) g_saved[i].owner = NULL;
    if (s) s->owner = NULL;
    fib_t* f = (fib_t*)calloc(1, sizeof *f);
    f->start = ret;
    f->start_esp = esp;
    f->ctx = ctx;
    f->fiber = CreateFiberEx(0x10000, FIBER_RESERVE, FIBER_FLAG_FLOAT_SWITCH, process_main, f);
    if (!f->fiber) {
        fprintf(stderr, "[sched] CreateFiberEx failed (%lu), %u fibers\n", GetLastError(), g_nfibers);
        TerminateProcess(GetCurrentProcess(), 5);
    }
    g_nfibers++;
    g_live++;
    *slot = f;
    if (old) {
        g_live--;
        if (old == g_cur) g_zombie = old;
        else { DeleteFiber(old->fiber); free(old); }
    }
    fib_t* me = g_cur;
    me->frames = (struct recomp_ehframe*)native32_eh_frames();
    g_cur = f;
    g_switches++;
    SwitchToFiber(f->fiber);
    native32_set_eh_frames(me->frames);
    if (g_zombie && g_zombie != g_cur) {
        DeleteFiber(g_zombie->fiber);
        free(g_zombie);
        g_zombie = NULL;
    }
    land(g_land_at);
}

void sched_report(void) {
    fprintf(stderr, "[sched] %u process fibers made, %u alive, %u switches, %d contexts\n", g_nfibers, g_live, g_switches, g_nsaved);
}
