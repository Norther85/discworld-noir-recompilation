/*
 * Discworld Noir - static recompilation host.
 *
 * A 32-bit host on pcrecomp's runtime/native32 (the native bridge, callbacks
 * and machine lock; see its header), laid out like shogo-recomp's. Two guest
 * modules, both lifted: TIN3_DXD.EXE (Perfect Entertainment's Tinsel 3
 * engine, Borland C++ 5) and the Borland runtime it imports, CW3220.DLL.
 * Each is mapped at the base tools/rebase.py gave it, bound, and attached.
 *
 * The game's own process scheduler is in sched.c (host fibers). This file:
 *   - the registry: HKLM\SOFTWARE\Perfect Entertainment\Discworld Noir is
 *     served from discworld.reg beside the host (native32_registry), made on
 *     the first run with "Dev Path" = the game folder: the engine's own
 *     developer mode, which reads everything from that folder and asks for
 *     no CD;
 *   - the streaming read thread (0x00449020): it parks itself with
 *     SuspendThread and the main thread wakes it with ResumeThread, a lost
 *     wakeup on more than one core; here both are a semaphore;
 *   - the picture: the engine draws 16-bit (5-6-5 or 5-5-5, from the
 *     surface's masks) into a 640x480 back buffer and blits it to the
 *     primary (640x432 windowed: the picture's own size; fullscreen puts it
 *     in 640x480 with bars). On a 32-bit desktop DirectDraw gives it 32-bit surfaces it
 *     fills with 16-bit pixels (half the width, striped colours), so the
 *     host runs under Windows' 16-bit colour layer
 *     (native32_require_color_depth), and each blit to the primary is
 *     taken (native32_on_present_take) and shown by pcrecomp's presenter:
 *     square pixels in a resizable window, F11 fullscreen, F10 settings;
 *   - diagnostics: crash reports (discworld_crash.log), a watchdog, --shot.
 *
 * Linked at /BASE:0x60000000 (CMakeLists.txt) so 0x00400000 (the exe) and
 * 0x10000000 (cw3220.dll) are free.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <dbghelp.h>
#include <tlhelp32.h>

#include "native32.h"
#include "recomp_trace.h"
#include "present/present.h"

/* ---- the guest modules: same bases as tools/rebase.py ------------------ */
typedef struct {
    const char* name;
    uint32_t    base;
    int         attached;
} module_t;

static module_t g_modules[] = {
    { "tin3_dxd.exe", 0x00400000u },
    { "cw3220.dll",   0x10000000u },
};
#define NMODULES ((int)(sizeof g_modules / sizeof g_modules[0]))

static module_t* g_exe = &g_modules[0];
static char g_game_dir[MAX_PATH];
static char g_host_dir[MAX_PATH];
static char g_guest_cmdline[1024];
static DWORD g_watchdog_s;
static int g_classic;                /* --classic: the game's own blits, no presenter */
extern int g_sched_log;
void sched_report(void);

#define ARG(n) MEM32(g_esp + 4 + 4 * (n))

static IMAGE_NT_HEADERS32* nt_of(uint32_t base) {
    uint8_t* b = (uint8_t*)(uintptr_t)base;
    return (IMAGE_NT_HEADERS32*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
}

static module_t* module_by_base(uint32_t h) {
    for (int i = 0; i < NMODULES; i++)
        if (g_modules[i].base == h) return &g_modules[i];
    return NULL;
}

static module_t* module_by_name(const char* path) {
    const char* p = path;
    for (const char* s = path; *s; s++)
        if (*s == '\\' || *s == '/' || *s == ':') p = s + 1;
    for (int i = 0; i < NMODULES; i++)
        if (!_stricmp(p, g_modules[i].name)) return &g_modules[i];
    return NULL;
}

static int attach(module_t* m) {
    if (m->attached) return 1;
    m->attached = 1;
    uint8_t* b = (uint8_t*)(uintptr_t)m->base;
    IMAGE_NT_HEADERS32* nt = nt_of(m->base);
    IMAGE_DATA_DIRECTORY dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(b + dd.VirtualAddress);
         dd.VirtualAddress && d->Name; d++) {
        module_t* dep = module_by_name((const char*)(b + d->Name));
        if (dep && !attach(dep)) return 0;
    }
    if (nt->FileHeader.Characteristics & IMAGE_FILE_DLL && nt->OptionalHeader.AddressOfEntryPoint) {
        uint32_t args[3] = { m->base, DLL_PROCESS_ATTACH, 0 };
        fprintf(stderr, "[load] %s: DllMain\n", m->name);
        native32_call_guest(m->base + nt->OptionalHeader.AddressOfEntryPoint, 3, args);
        if (!g_eax) { fprintf(stderr, "[load] %s: DllMain failed\n", m->name); return 0; }
    }
    return 1;
}

/* ---- the loader's shims (stdcall, arguments from g_esp) ----------------- */

static void shim_LoadLibraryA(void) {
    const char* name = (const char*)(uintptr_t)ARG(0);
    module_t* m = module_by_name(name);
    if (m) {
        g_eax = attach(m) ? m->base : 0;
    } else {
        g_eax = (uint32_t)(uintptr_t)LoadLibraryA(name);
        fprintf(stderr, "[load] %s native -> %08X\n", name, g_eax);
    }
    g_esp += 4 + 1 * 4;
}

static void shim_FreeLibrary(void) {
    g_eax = module_by_base(ARG(0)) ? TRUE : FreeLibrary((HMODULE)(uintptr_t)ARG(0));
    g_esp += 4 + 1 * 4;
}

static void shim_GetProcAddress(void) {
    uint32_t h = ARG(0);
    const char* name = (const char*)(uintptr_t)ARG(1);
    g_eax = module_by_base(h) ? native32_export(h, name)
                              : (uint32_t)(uintptr_t)GetProcAddress((HMODULE)(uintptr_t)h, name);
    g_esp += 4 + 2 * 4;
}

static void shim_GetModuleHandleA(void) {
    const char* name = (const char*)(uintptr_t)ARG(0);
    module_t* m = name ? module_by_name(name) : g_exe;
    g_eax = m ? m->base : (uint32_t)(uintptr_t)GetModuleHandleA(name);
    g_esp += 4 + 1 * 4;
}

static void shim_GetModuleFileNameA(void) {
    char* out = (char*)(uintptr_t)ARG(1);
    uint32_t size = ARG(2);
    module_t* m = ARG(0) ? module_by_base(ARG(0)) : g_exe;
    if (m) {
        char path[MAX_PATH];
        _snprintf(path, sizeof path - 1, "%s\\%s", g_game_dir, m->name);
        path[MAX_PATH - 1] = 0;
        uint32_t len = (uint32_t)strlen(path);
        if (size) {
            uint32_t k = len < size ? len : size - 1;
            memcpy(out, path, k);
            out[k] = 0;
            len = k;
        }
        g_eax = len;
    } else {
        g_eax = GetModuleFileNameA((HMODULE)(uintptr_t)ARG(0), out, size);
    }
    g_esp += 4 + 3 * 4;
}

static void shim_MessageBoxA(void) {
    fprintf(stderr, "[messagebox] %s: %s\n", (char*)(uintptr_t)ARG(2), (char*)(uintptr_t)ARG(1));
    g_eax = IDOK;
    g_esp += 4 + 4 * 4;
}

/* ---- the streaming read thread (0x00449020) -----------------------------
 * It loops: serve the request flagged in 0x005BDFC0 (an fread), then
 * SuspendThread on its own handle. The main thread flags a request and calls
 * ResumeThread. If the resume lands between the thread's check and its
 * suspend it is lost (a resume of a running thread does nothing) and the
 * thread sleeps on the request forever, and the game with it. As a
 * semaphore the order no longer matters. Only the read thread's own handle
 * is treated this way; anything else is the real call. */
#define READ_THREAD_HANDLE 0x005BDFB8u
static HANDLE g_read_wake;
static volatile LONG g_spins, g_spin_us;   /* --fps: the main thread's waits on the read thread */
static int g_fps;

static void shim_SuspendThread(void) {
    uint32_t h = ARG(0);
    if (h && h == MEM32(READ_THREAD_HANDLE) && GetThreadId((HANDLE)(uintptr_t)h) == GetCurrentThreadId()) {
        native32_wait(g_read_wake, INFINITE);
        g_eax = 0;
    } else {
        g_eax = SuspendThread((HANDLE)(uintptr_t)h);
    }
    g_esp += 4 + 1 * 4;
}

static void shim_ResumeThread(void) {
    uint32_t h = ARG(0);
    if (h && h == MEM32(READ_THREAD_HANDLE) && GetThreadId((HANDLE)(uintptr_t)h) != GetCurrentThreadId()) {
        /* The game creates the thread suspended (0x00449142: CREATE_SUSPENDED)
         * and its first ResumeThread is what starts it: that one is passed
         * through (later it parks on the semaphore, not in a real suspend,
         * and this returns 0). Missing it, the thread never ran: the main
         * loop waited on its first movie forever, after the intro text. */
        ResumeThread((HANDLE)(uintptr_t)h);
        /* Already woken (the count stays 1): the main thread spins on
         * ResumeThread until the read is done, and the read thread needs
         * the machine to finish it. A real ResumeThread was a native call,
         * which gave the machine up; this answer is not, so give it up. */
        if (!ReleaseSemaphore(g_read_wake, 1, NULL)) {
            LARGE_INTEGER a, b, f;
            QueryPerformanceCounter(&a);
            int n = mach_release();
            Sleep(1);
            mach_reacquire(n);
            QueryPerformanceCounter(&b);
            QueryPerformanceFrequency(&f);
            g_spins++;
            g_spin_us += (LONG)((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart);
        }
        g_eax = 1;
    } else {
        g_eax = ResumeThread((HANDLE)(uintptr_t)h);
    }
    g_esp += 4 + 1 * 4;
}

/* The game draws its own pointer where GetCursorPos and ScreenToClient say
 * (0x0044xxxx, once a frame). Under the presenter its window is scaled, so a
 * client point is not a frame pixel: map it as the mouse messages are, held
 * to the 640x432 picture (the blitter does not clip a pointer far outside). */
static volatile LONG g_ptr_x = -1, g_ptr_y = -1;   /* --click: the pointer the game reads, frame pixels */
static void shim_ScreenToClient(void) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    POINT* p = (POINT*)(uintptr_t)ARG(1);
    g_eax = ScreenToClient(h, p);
    if (g_eax && !g_classic) {
        int x = p->x, y = p->y;
        if (present_client_to_frame(h, &x, &y)) p->x = x, p->y = y;
        if (g_ptr_x >= 0) p->x = g_ptr_x, p->y = g_ptr_y;   /* --click */
    }
    g_esp += 4 + 2 * 4;
}

/* The game's own exit: logged with where it came from, then the real call. */
static void shim_ExitProcess(void) {
    fprintf(stderr, "[exit] ExitProcess(%u) in sub_%08X, last native call %s\n", ARG(0), g_cur_func, g_cur_import);
    fflush(stderr);
    ExitProcess(ARG(0));
}

static void shim_SetUnhandledExceptionFilter(void);
static native32_shim_t g_shims[] = {
    { "ExitProcess", shim_ExitProcess },
    { "ScreenToClient", shim_ScreenToClient },
    { "LoadLibraryA", shim_LoadLibraryA },
    { "FreeLibrary", shim_FreeLibrary },
    { "GetProcAddress", shim_GetProcAddress },
    { "GetModuleHandleA", shim_GetModuleHandleA },
    { "GetModuleFileNameA", shim_GetModuleFileNameA },
    { "MessageBoxA", shim_MessageBoxA },
    { "SuspendThread", shim_SuspendThread },
    { "ResumeThread", shim_ResumeThread },
    { "SetUnhandledExceptionFilter", shim_SetUnhandledExceptionFilter },
};

/* ---- the registry --------------------------------------------------------
 * discworld.reg beside the host; made on the first run. "Dev Path" is the
 * engine's developer mode (pc\windrive.c): everything is read from that
 * folder and no CD drive is looked for. */
static void reg_escape(char* out, size_t n, const char* in) {
    size_t k = 0;
    for (; *in && k + 2 < n; in++) {
        if (*in == '\\' || *in == '"') out[k++] = '\\';
        out[k++] = *in;
    }
    out[k] = 0;
}

static int registry_setup(void) {
    char file[MAX_PATH];
    _snprintf(file, sizeof file - 1, "%s\\discworld.reg", g_host_dir);
    file[sizeof file - 1] = 0;
    if (GetFileAttributesA(file) == INVALID_FILE_ATTRIBUTES) {
        char dir[2 * MAX_PATH];
        reg_escape(dir, sizeof dir, g_game_dir);
        FILE* f = fopen(file, "w");
        if (!f) { fprintf(stderr, "cannot write %s\n", file); return 0; }
        fprintf(f, "REGEDIT4\n\n[HKEY_LOCAL_MACHINE\\SOFTWARE\\Perfect Entertainment\\Discworld Noir]\n"
                   "\"Dev Path\"=\"%s\"\n\"HD Path\"=\"%s\"\n\"CD Path\"=\"%s\"\n"
                   "\"Start Windowed\"=\"Yes\"\n\n"
                   "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Perfect Entertainment\\Discworld Noir\\Stats]\n",
                dir, dir, dir);
        fclose(f);
        printf("  made %s\n", file);
    }
    return native32_registry(file);
}

/* ---- the picture: pcrecomp's presenter ----------------------------------- */
present_hooks present_title = {
    .name = "Discworld Noir", .ini = "discworld.ini", .section = "display",
    .shape_w = 40, .shape_h = 27,     /* the engine's picture: 640x432, square pixels */
};

static uint32_t* g_frame;            /* the last picture, 0x00RRGGBB */
static int g_frame_w, g_frame_h;
static HWND g_game_hwnd;
static unsigned g_frames;

static BOOL CALLBACK find_game_window(HWND w, LPARAM out) {
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w) && !GetParent(w)) { *(HWND*)out = w; return FALSE; }
    return TRUE;
}

static int mask_shift(uint32_t m) { int s = 0; while (m && !(m & 1)) m >>= 1, s++; return s; }
static int mask_bits(uint32_t m) { int b = 0; m >>= mask_shift(m); while (m & 1) m >>= 1, b++; return b; }
static uint32_t expand(uint32_t v, uint32_t m) {
    int b = mask_bits(m);
    v = (v & m) >> mask_shift(m);
    return b >= 8 ? v >> (b - 8) : (v << (8 - b)) | (v >> (2 * b - 8 > 0 ? 2 * b - 8 : 0));
}

/* The blit of the back buffer to the primary: copy what it covers into the
 * frame (a game may blit only a part), convert, and show the whole frame. */
static int take_present(void* surface, int version, const void* src_rect) {
    typedef HRESULT (WINAPI *lock_t)(void*, RECT*, void*, DWORD, HANDLE);
    typedef HRESULT (WINAPI *unlock_t)(void*, RECT*);
    void** vt = *(void***)surface;
    uint8_t d[0x7C] = { 0 };
    *(DWORD*)d = version >= 4 ? 0x7C : 0x6C;
    if (((lock_t)vt[25])(surface, NULL, d, 1 /* DDLOCK_WAIT */ | 0x800 /* READONLY */, NULL) < 0) return 0;
    int h = *(int*)(d + 0x08), w = *(int*)(d + 0x0C), pitch = *(int*)(d + 0x10);
    const uint8_t* px = *(const uint8_t**)(d + 0x24);
    uint32_t bits = *(uint32_t*)(d + 0x54), rm = *(uint32_t*)(d + 0x58), gm = *(uint32_t*)(d + 0x5C),
             bm = *(uint32_t*)(d + 0x60);
    if (w != g_frame_w || h != g_frame_h) {
        free(g_frame);
        g_frame = (uint32_t*)calloc((size_t)w * h, 4);
        g_frame_w = w, g_frame_h = h;
    }
    RECT r = { 0, 0, w, h };
    if (src_rect) {
        r = *(const RECT*)src_rect;
        if (r.left < 0) r.left = 0;
        if (r.top < 0) r.top = 0;
        if (r.right > w) r.right = w;
        if (r.bottom > h) r.bottom = h;
    }
    if (g_frames++ == 0)
        fprintf(stderr, "[present] %dx%d %ubpp masks %08X %08X %08X\n", w, h, bits, rm, gm, bm);
    if (g_fps) {
        static DWORD t0;
        static unsigned f0;
        DWORD now = GetTickCount();
        if (!t0) t0 = now, f0 = g_frames;
        if (now - t0 >= 2000) {
            fprintf(stderr, "[fps] t=%lu %.1f fps, %ld waits on the read thread, %ld ms in them\n", now,
                    (g_frames - f0) * 1000.0 / (now - t0), g_spins, g_spin_us / 1000);
            t0 = now, f0 = g_frames, g_spins = 0, g_spin_us = 0;
        }
    }
    for (int y = r.top; y < r.bottom; y++) {
        const uint8_t* row = px + (size_t)y * pitch;
        uint32_t* o = g_frame + (size_t)y * w;
        for (int x = r.left; x < r.right; x++) {
            uint32_t v = bits == 16 ? ((const uint16_t*)row)[x] : bits == 32 ? ((const uint32_t*)row)[x] : 0;
            o[x] = bits == 32 ? v & 0xFFFFFFu : (expand(v, rm) << 16) | (expand(v, gm) << 8) | expand(v, bm);
        }
    }
    ((unlock_t)vt[32])(surface, NULL);
    if (!g_game_hwnd) EnumWindows(find_game_window, (LPARAM)&g_game_hwnd);
    if (!g_game_hwnd) return 0;
    present_frame f = { g_frame, w, h, 32, w * 4, NULL, 0, 0 };   /* square pixels */
    present_show(g_game_hwnd, &f);
    return 1;
}

/* ---- diagnostics ---------------------------------------------------------- */

void recomp_not_lifted(uint32_t va) {
    fprintf(stderr, "\n[not-lifted] sub_%08X  (called from 0x%08X)\n", va, g_cur_func);
    recomp_dump_trace("not-lifted");
    native32_dump_icalls(8);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 2);
}

static const char* module_of(uint32_t va) {
    for (int i = 0; i < NMODULES; i++) {
        if (va < g_modules[i].base || !native32_in_guest(g_modules[i].base)) continue;
        if (va < g_modules[i].base + nt_of(g_modules[i].base)->OptionalHeader.SizeOfImage)
            return g_modules[i].name;
    }
    return "";
}

static char g_crash_buf[8192];
static int g_crash_len;
static void crash_emit(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(g_crash_buf + g_crash_len, sizeof g_crash_buf - 1 - g_crash_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_crash_len += n;
}

/* The report and the end of the process: a fault in lifted code (the host
 * image), an execute fault anywhere, or whatever no handler took. */
static LONG crash_report(EXCEPTION_POINTERS* ep) {
    static volatile LONG once;
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (InterlockedExchange(&once, 1)) {
        char buf[160];
        int n = _snprintf(buf, sizeof buf, "\n[crash] SECOND fault 0x%08lX at %p while reporting; terminating\n",
                          r->ExceptionCode, r->ExceptionAddress);
        DWORD w;
        WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, n > 0 ? (DWORD)n : 0, &w, NULL);
        Sleep(15000);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    crash_emit("\n=== fault 0x%08lX at 0x%p, thread %lu, t=%lu ===\n", r->ExceptionCode, r->ExceptionAddress,
               GetCurrentThreadId(), GetTickCount());
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
        ULONG_PTR op = r->ExceptionInformation[0];
        uint32_t at = (uint32_t)r->ExceptionInformation[1];
        crash_emit("  %s of 0x%08X %s\n", op == 0 ? "read" : op == 1 ? "write" : "execute", at, module_of(at));
    }
    crash_emit("  in lifted sub_%08X (%s), last native call %s\n", g_cur_func, module_of(g_cur_func),
               g_cur_import);
    if (r->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
        /* What is left of the stack is the guard page's: no dbghelp (it
         * overflowed inside the walk and the report was lost). The lifted
         * function and the trace ring say where. */
        crash_emit("  stack overflow: esp 0x%p\n", (void*)(uintptr_t)ep->ContextRecord->Esp);
    } else {
        HANDLE proc = GetCurrentProcess(), thr = GetCurrentThread();
        STACKFRAME64 sf;
        CONTEXT ctx = *ep->ContextRecord;
        memset(&sf, 0, sizeof sf);
        sf.AddrPC.Offset = ctx.Eip; sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = ctx.Ebp; sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = ctx.Esp; sf.AddrStack.Mode = AddrModeFlat;
        SymSetOptions(SymGetOptions() | SYMOPT_LOAD_LINES);
        SymInitialize(proc, NULL, TRUE);
        __try {
            char sym[256] = "";
            DWORD64 disp = 0;
            SYMBOL_INFO* si = (SYMBOL_INFO*)sym;
            si->SizeOfStruct = sizeof(SYMBOL_INFO);
            si->MaxNameLen = sizeof(sym) - sizeof(SYMBOL_INFO);
            if (SymFromAddr(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &disp, si))
                crash_emit("  faulting instruction in %s+0x%X\n", si->Name, (unsigned)disp);
            IMAGEHLP_LINE64 ln;
            DWORD ld = 0;
            memset(&ln, 0, sizeof ln);
            ln.SizeOfStruct = sizeof ln;
            if (SymGetLineFromAddr64(proc, (DWORD64)(uintptr_t)r->ExceptionAddress, &ld, &ln)) {
                crash_emit("  at %s:%lu\n", ln.FileName, ln.LineNumber);
                FILE* src = fopen(ln.FileName, "r");
                char line[512];
                for (DWORD k = 1; src && fgets(line, sizeof line, src); k++)
                    if (k + 2 >= ln.LineNumber && k <= ln.LineNumber + 1)
                        crash_emit("    %s%5lu: %s", k == ln.LineNumber ? ">" : " ", k, line);
                    else if (k > ln.LineNumber + 1) break;
                if (src) fclose(src);
            }
            crash_emit("  native stack:\n");
            for (int i = 0; i < 16; i++) {
                if (!StackWalk64(IMAGE_FILE_MACHINE_I386, proc, thr, &sf, &ctx, NULL,
                                 SymFunctionTableAccess64, SymGetModuleBase64, NULL) || !sf.AddrPC.Offset)
                    break;
                char sname[160] = "";
                DWORD64 sd = 0;
                SYMBOL_INFO* si2 = (SYMBOL_INFO*)sname;
                si2->SizeOfStruct = sizeof(SYMBOL_INFO);
                si2->MaxNameLen = sizeof(sname) - sizeof(SYMBOL_INFO);
                if (SymFromAddr(proc, sf.AddrPC.Offset, &sd, si2))
                    crash_emit("    %p  %s+0x%X\n", (void*)(uintptr_t)sf.AddrPC.Offset, si2->Name, (unsigned)sd);
                else
                    crash_emit("    %p\n", (void*)(uintptr_t)sf.AddrPC.Offset);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            crash_emit("  (native stack walk faulted; the rest of the report stands)\n");
        }
    }
    crash_emit("  eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
               g_eax, g_ecx, g_edx, g_ebx, g_esp, g_ebp, g_esi, g_edi);
    crash_emit("last indirect calls (newest first):\n");
    for (int i = 1; i <= 12 && i <= (int)g_icall_trace_idx; i++) {
        uint32_t k = (g_icall_trace_idx - i) & (ICALL_TRACE_SIZE - 1);
        const char* nm = native32_name(g_icall_trace[k]);
        if (!nm) nm = native32_shim_name_by_va(g_icall_trace[k]);
        crash_emit("  0x%08X  from 0x%08X  %s%s\n", g_icall_trace[k], g_icall_from[k], nm ? nm : "",
                   nm ? "" : module_of(g_icall_trace[k]));
    }
    DWORD w;
    WriteFile(GetStdHandle(STD_ERROR_HANDLE), g_crash_buf, (DWORD)g_crash_len, &w, NULL);
    char path[MAX_PATH];
    _snprintf(path, sizeof path - 1, "%s\\discworld_crash.log", g_host_dir);
    path[sizeof path - 1] = 0;
    HANDLE f = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) {
        WriteFile(f, g_crash_buf, (DWORD)g_crash_len, &w, NULL);
        CloseHandle(f);
    }
    recomp_trace_flush();
    TerminateProcess(GetCurrentProcess(), 3);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG CALLBACK crash(EXCEPTION_POINTERS* ep) {
    EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if ((r->ExceptionCode & 0xF0000000u) != 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    /* A fault inside a native DLL that is not an execute fault is first-chance:
     * leave it to the DLL's own __try; one nobody handles reaches
     * crash_unhandled. */
    if (!(r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2 &&
          r->ExceptionInformation[0] == 8)) {
        HMODULE fm = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)r->ExceptionAddress, &fm) && fm && fm != GetModuleHandleA(NULL))
            return EXCEPTION_CONTINUE_SEARCH;
    }
    return crash_report(ep);
}

static LONG WINAPI crash_unhandled(EXCEPTION_POINTERS* ep) { return crash_report(ep); }

/* The guest CRT installs its own unhandled-exception filter: a lifted
 * address native code cannot call, and it would replace the host's report. */
static void shim_SetUnhandledExceptionFilter(void) { g_eax = 0; g_esp += 4 + 4; }

/* ---- --shot S FILE: the game window, from the screen, as a .bmp ----------- */
static DWORD g_shot_s[8];
static char g_shot_file[8][MAX_PATH];
static int g_shots;

static BOOL CALLBACK find_window(HWND w, LPARAM out) {
    DWORD pid;
    GetWindowThreadProcessId(w, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(w)) { *(HWND*)out = w; return FALSE; }
    return TRUE;
}

/* The picture itself, from the presenter's copy: a copy of the screen also
 * catches whatever window is over the game's. */
static int shot_frame(const char* file) {
    int w = g_frame_w, h = g_frame_h;
    if (!g_frame || !w || !h) return 0;
    DWORD stride = (w * 3 + 3) & ~3u, size = stride * h;
    uint8_t* out = (uint8_t*)calloc(1, size);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = g_frame[(size_t)y * w + x];
            uint8_t* o = out + (size_t)(h - 1 - y) * stride + x * 3;
            o[0] = (uint8_t)p, o[1] = (uint8_t)(p >> 8), o[2] = (uint8_t)(p >> 16);
        }
    BITMAPINFOHEADER bh = { sizeof bh, w, h, 1, 24, BI_RGB };
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bh + size, 0, 0, sizeof fh + sizeof bh };
    FILE* f = fopen(file, "wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bh, sizeof bh, 1, f);
        fwrite(out, size, 1, f);
        fclose(f);
        printf("[shot] frame %dx%d -> %s\n", w, h, file);
    }
    free(out);
    return 1;
}

static void shot(const char* file) {
    HWND w = NULL;
    if (shot_frame(file)) return;
    RECT rc;
    EnumWindows(find_window, (LPARAM)&w);
    if (!w || !GetClientRect(w, &rc) || !rc.right || !rc.bottom) { printf("[shot] no window\n"); return; }
    POINT o = { 0, 0 };
    ClientToScreen(w, &o);
    int cw = rc.right, ch = rc.bottom;
    HDC scr = GetDC(NULL), mem = CreateCompatibleDC(scr);
    BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), cw, ch, 1, 24, BI_RGB } };
    void* bits;
    HBITMAP bmp = CreateDIBSection(scr, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mem, bmp);
    SetForegroundWindow(w);
    BringWindowToTop(w);
    Sleep(300);
    BitBlt(mem, 0, 0, cw, ch, scr, o.x, o.y, SRCCOPY);
    GdiFlush();
    DWORD stride = (cw * 3 + 3) & ~3u, size = stride * ch;
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bi.bmiHeader + size, 0, 0, sizeof fh + sizeof bi.bmiHeader };
    FILE* f = fopen(file, "wb");
    if (f) {
        fwrite(&fh, sizeof fh, 1, f);
        fwrite(&bi.bmiHeader, sizeof bi.bmiHeader, 1, f);
        fwrite(bits, size, 1, f);
        fclose(f);
        printf("[shot] %dx%d -> %s\n", cw, ch, file);
    }
    DeleteObject(bmp);
    DeleteDC(mem);
    ReleaseDC(NULL, scr);
}

static DWORD WINAPI shot_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_shots; i++) {
        DWORD at = t0 + g_shot_s[i] * 1000, now = GetTickCount();
        if (at > now) Sleep(at - now);
        shot(g_shot_file[i]);
    }
    return 0;
}

/* --key VK@S: a key press posted to the game window at S seconds. */
static struct { WORD vk; DWORD at; int x, y; } g_keys[64];   /* vk 0: a click at x,y */
static int g_nkeys;

static DWORD WINAPI key_thread(LPVOID unused) {
    (void)unused;
    DWORD t0 = GetTickCount();
    for (int i = 0; i < g_nkeys; i++) {
        DWORD at = t0 + g_keys[i].at, now = GetTickCount();
        if (at > now) Sleep(at - now);
        HWND w = NULL;
        EnumWindows(find_window, (LPARAM)&w);
        if (!w) continue;
        if (!g_keys[i].vk) {
            /* The game reads the pointer itself (ScreenToClient, held here);
             * the button messages are posted in client pixels, which the
             * presenter maps back to frame pixels. */
            RECT rc; GetClientRect(w, &rc);
            double k = min((double)rc.right / 640, (double)rc.bottom / 432);
            int cx = (int)((rc.right - 640 * k) / 2 + (g_keys[i].x + 0.5) * k), cy = (int)((rc.bottom - 432 * k) / 2 + (g_keys[i].y + 0.5) * k);
            InterlockedExchange(&g_ptr_x, g_keys[i].x); InterlockedExchange(&g_ptr_y, g_keys[i].y);
            Sleep(300);
            PostMessageA(w, WM_MOUSEMOVE, 0, MAKELPARAM(cx, cy));
            PostMessageA(w, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(cx, cy));
            Sleep(150);
            PostMessageA(w, WM_LBUTTONUP, 0, MAKELPARAM(cx, cy));
            printf("[click] %d,%d (client %d,%d)\n", g_keys[i].x, g_keys[i].y, cx, cy);
            continue;
        }
        UINT sc = MapVirtualKeyA(g_keys[i].vk, MAPVK_VK_TO_VSC);
        PostMessageA(w, WM_KEYDOWN, g_keys[i].vk, 1 | (sc << 16));
        Sleep(100);
        PostMessageA(w, WM_KEYUP, g_keys[i].vk, 1 | (sc << 16) | 0xC0000000u);
        printf("[key] 0x%02X\n", g_keys[i].vk);
    }
    return 0;
}

/* Reports the streaming read thread's end: it should never end. */
static DWORD WINAPI read_monitor(LPVOID unused) {
    (void)unused;
    HANDLE t = NULL;
    while (!t) {
        Sleep(100);
        uint32_t h = MEM32(READ_THREAD_HANDLE);
        if (h) DuplicateHandle(GetCurrentProcess(), (HANDLE)(uintptr_t)h, GetCurrentProcess(), &t, SYNCHRONIZE | THREAD_QUERY_INFORMATION, FALSE, 0);
    }
    fprintf(stderr, "[read thread] %lu started\n", GetThreadId(t));
    WaitForSingleObject(t, INFINITE);
    DWORD code = 0;
    GetExitCodeThread(t, &code);
    fprintf(stderr, "[read thread] ENDED at t=%lu, exit code %08lX, flags %08X, last lifted sub_%08X, last native %s\n",
            GetTickCount(), code, MEM32(0x005BDFC0u), g_cur_func, g_cur_import);
    return 0;
}

static DWORD WINAPI watchdog(LPVOID unused) {
    (void)unused;
    Sleep(g_watchdog_s * 1000);
    fprintf(stderr, "\n[watchdog] %lu s: in sub_%08X (%s), last native call %s, %u indirect calls\n",
            g_watchdog_s, g_cur_func, module_of(g_cur_func), g_cur_import, g_icall_count);
    native32_dump_icalls(8);
    sched_report();
    fprintf(stderr, "[read thread] flags %08X request status %08X\n", MEM32(0x005BDFC0u),
            MEM32(0x005BDFBCu) ? MEM32(MEM32(0x005BDFBCu)) : 0);
    recomp_trace_flush();
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 4);
    return 0;
}

/* --msglog: window messages the game's WndProc gets, without the noisy ones. */
static int g_msglog;
static void msglog_in(uint32_t* a) {
    uint32_t m = a[1];
    if (m == WM_TIMER || m == WM_SETCURSOR || m == WM_NCHITTEST || m == WM_MOUSEMOVE || m == WM_PAINT ||
        m == WM_NCMOUSEMOVE || m == WM_GETICON || m == 0x0119 /* WM_GESTURE */) return;
    printf("[msg] t=%lu hwnd=%08X msg=%04X w=%08X l=%08X\n", GetTickCount(), a[0], m, a[2], a[3]);
}

recomp_func_t recomp_lookup_manual(uint32_t va) {
    (void)va;
    return NULL;
}

#define GAME_STACK (64u << 20)          /* the game thread's stack reserve */
#define MODULE_SPAN_MAX 0x00040000u     /* cw3220.dll's span (0x3C000), rounded up */
static const char* g_run_rebased;
static int g_run;
static DWORD WINAPI game_thread(LPVOID unused);

int main(int argc, char** argv) {
    const char* game = "game";
    char rebased[MAX_PATH] = "work\\rebased";
    int run = 0;
    setvbuf(stderr, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
    present_load_settings();   /* the ini beside the program; the command line wins */
    {
        DWORD ppid = 0;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        PROCESSENTRY32 pe = { sizeof pe };
        for (BOOL ok = Process32First(snap, &pe); ok; ok = Process32Next(snap, &pe))
            if (pe.th32ProcessID == GetCurrentProcessId()) ppid = pe.th32ParentProcessID;
        CloseHandle(snap);
        fprintf(stderr, "[host] pid %lu parent %lu%s%s t=%lu\n", GetCurrentProcessId(), ppid,
                getenv("PCRECOMP_COLOR_CHILD") ? " color-child" : "", getenv("NATIVE32_HELD") ? " held" : "", GetTickCount());
    }
    for (int i = 1; i < argc; i++) {
        int n = recomp_trace_arg(argc, argv, i);
        if (n) { i += n - 1; continue; }
        if (present_arg(argc, argv, &i)) continue;   /* --fullscreen, --windowed, --vsync 0|1, ... */
        if (!strcmp(argv[i], "--run")) run = 1;
        else if (!strcmp(argv[i], "--classic")) g_classic = 1;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) game = argv[++i];
        else if (!strcmp(argv[i], "--rebased") && i + 1 < argc) strcpy_s(rebased, sizeof rebased, argv[++i]);
        else if (!strcmp(argv[i], "--watchdog") && i + 1 < argc) g_watchdog_s = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--sched-log")) g_sched_log = 1;
        else if (!strcmp(argv[i], "--msglog")) g_msglog = 1;
        else if (!strcmp(argv[i], "--fps")) g_fps = 1;
        else if (!strcmp(argv[i], "--shot") && i + 2 < argc && g_shots < 8) {
            g_shot_s[g_shots] = strtoul(argv[++i], NULL, 0);
            GetFullPathNameA(argv[++i], MAX_PATH, g_shot_file[g_shots++], NULL);
        }
        else if (!strcmp(argv[i], "--key") && i + 1 < argc && g_nkeys < 64) {
            char* at = strchr(argv[++i], '@');
            if (!at) { fprintf(stderr, "--key wants VK@seconds\n"); return 1; }
            g_keys[g_nkeys].vk = (WORD)strtoul(argv[i], NULL, 0);
            g_keys[g_nkeys++].at = (DWORD)(atof(at + 1) * 1000);
        }
        else if (!strcmp(argv[i], "--click") && i + 1 < argc && g_nkeys < 64) {
            int x, y; double at;
            if (sscanf(argv[++i], "%d,%d@%lf", &x, &y, &at) != 3) { fprintf(stderr, "--click wants X,Y@seconds\n"); return 1; }
            g_keys[g_nkeys].vk = 0, g_keys[g_nkeys].x = x, g_keys[g_nkeys].y = y;
            g_keys[g_nkeys++].at = (DWORD)(at * 1000);
        }
        else if (!strcmp(argv[i], "--native-trace")) native32_trace_native = 1;
        else if (!strcmp(argv[i], "--callbacks")) native32_trace_callbacks = 1;
        else {
            printf("usage: discworld [--run] [--classic] [--game game] [--rebased work\\rebased] [--watchdog S]\n"
                   "                 [--shot S FILE.bmp] [--key VK@S] [--click X,Y@S] [--sched-log]\n"
                   "                 [--native-trace] [--callbacks]\n");
            recomp_trace_help();
            return argv[i][1] == 'h' || argv[i][2] == 'h' ? 0 : 1;
        }
    }
    GetFullPathNameA(game, MAX_PATH, g_game_dir, NULL);
    GetModuleFileNameA(NULL, g_host_dir, MAX_PATH);
    { char* s = strrchr(g_host_dir, '\\'); if (s) *s = 0; }
    _snprintf(g_guest_cmdline, sizeof g_guest_cmdline - 1, "\"%s\\tin3_dxd.exe\"", g_game_dir);

    if (run) {
        /* 16-bit DirectDraw surfaces on a 32-bit desktop: the host again,
         * under Windows' 16-bit colour layer (returns its exit code). */
        int rc = native32_require_color_depth(16);
        if (rc >= 0) return rc;
    }
    {
        /* And again with the game's spans reserved before the loader runs.
         * Otherwise the main thread's stack is placed at 0x00400000 and the
         * image is committed inside its reservation: a deep host stack then
         * runs on into the game's DATA with no guard page to stop it. The
         * layer has to be named again for that child: Windows strips it
         * from the environment this process sees. */
        char layer[64];
        if (GetEnvironmentVariableA("PCRECOMP_COLOR_CHILD", layer, sizeof layer))
            SetEnvironmentVariableA("__COMPAT_LAYER", layer);
        char exe[MAX_PATH];
        _snprintf(exe, sizeof exe - 1, "%s\\%s", rebased, g_modules[0].name);
        for (int i = 1; i < NMODULES; i++) native32_hold_range(g_modules[i].base, MODULE_SPAN_MAX);
        if (!native32_hold_image(exe, g_modules[0].base))
            fprintf(stderr, "warning: could not reserve the game's address range; running without\n");
    }
    /* The lifted code runs on a thread with a large stack (the host links a
     * small /STACK, so that its main stack fits below 0x00400000). */
    g_run_rebased = rebased;
    g_run = run;
    HANDLE t = CreateThread(NULL, GAME_STACK, game_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t) { fprintf(stderr, "cannot start the game thread (%lu)\n", GetLastError()); return 1; }
    WaitForSingleObject(t, INFINITE);
    DWORD code = 1;
    GetExitCodeThread(t, &code);
    fprintf(stderr, "[host] pid %lu: the game thread ended, %lu\n", GetCurrentProcessId(), code);
    return (int)code;
}

static DWORD WINAPI game_thread(LPVOID unused) {
    (void)unused;
    const char* rebased = g_run_rebased;
    int run = g_run;
    present_dpi_aware();
    native32_init();
    if (g_msglog) native32_cb_in = msglog_in;
    if (!g_classic) native32_on_present_take(take_present);
    native32_set_command_line(g_guest_cmdline);
    if (!registry_setup()) { fprintf(stderr, "no registry file\n"); return 1; }
    g_read_wake = CreateSemaphoreA(NULL, 0, 1, NULL);
    AddVectoredExceptionHandler(0, crash);
    SetUnhandledExceptionFilter(crash_unhandled);
    printf("Discworld Noir recomp host\n  lifted functions in dispatch: %u\n", recomp_dispatch_count);

    for (int i = 0; i < NMODULES; i++) {
        char path[MAX_PATH];
        module_t* m = &g_modules[i];
        _snprintf(path, sizeof path - 1, "%s\\%s", rebased, m->name);
        uint32_t span = native32_map(path, m->base);
        if (!span) { fprintf(stderr, "cannot map %s at 0x%08X\n", path, m->base); return 1; }
        printf("  mapped %-12s 0x%08X-0x%08X\n", m->name, m->base, m->base + span);
    }
    int missing = 0;
    for (int i = 0; i < NMODULES; i++)
        missing += native32_bind(g_modules[i].base, g_shims, (int)(sizeof g_shims / sizeof g_shims[0]));
    if (missing) fprintf(stderr, "warning: %d imports unresolved\n", missing);

    /* The BMV decoder's stubs in DATA (0x00473D64: 248 of `inc esi; mov edx,
     * imm; ret`, and more after it, up to the fill table at 0x00477110):
     * rewritten at each movie's start, so not liftable. They run natively,
     * entered with the whole register file (esi in, edx out), as code a game
     * generates is: native32's plain bridge is for API calls and lost both. */
    native32_add_generated(0x00473D64u, 0x00477110u - 0x00473D64u);
    uint32_t entry = g_exe->base + nt_of(g_exe->base)->OptionalHeader.AddressOfEntryPoint;
    if (!run) {
        printf("\n(dry run: mapped and bound; --run enters 0x%08X)\n", entry);
        return 0;
    }
    if (!SetCurrentDirectoryA(g_game_dir)) { fprintf(stderr, "cannot enter %s\n", g_game_dir); return 1; }
    if (g_watchdog_s) CloseHandle(CreateThread(NULL, 0, watchdog, NULL, 0, NULL));
    CloseHandle(CreateThread(NULL, 0, read_monitor, NULL, 0, NULL));
    if (g_shots) CloseHandle(CreateThread(NULL, 0, shot_thread, NULL, 0, NULL));
    if (g_nkeys) CloseHandle(CreateThread(NULL, 0, key_thread, NULL, 0, NULL));
    if (!attach(g_exe)) return 1;
    printf("  entering 0x%08X\n\n", entry);
    native32_call_guest(entry, 0, NULL);
    printf("\nentry returned eax=%08X\n", g_eax);
    sched_report();
    return (DWORD)g_eax;
}
