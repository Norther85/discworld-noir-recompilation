/* dbgrun: run a 32-bit program under a tiny debugger with a watchdog.
 *
 *   tools\dbgrun.exe <seconds> <workdir> <exe> [args...]
 *
 * Logs OutputDebugString text, thread starts/exits, DLL loads and every
 * exception (first and second chance) with registers, the module+offset of
 * the faulting address and the top of the stack. When the time is up, or on a
 * second-chance exception, it saves a screenshot (dbgrun_shot.bmp in the
 * current folder) and kills the process. Exit code: 0 the program exited by
 * itself, 1 it crashed, 2 the watchdog fired (hang or still running).
 *
 * Build: tools\cl32.bat tools\dbgrun.c /Fe:tools\dbgrun.exe user32.lib gdi32.lib
 */
#include <windows.h>
#include <stdio.h>

typedef struct { DWORD base, size; char name[MAX_PATH]; } Mod;
static Mod mods[256];
static int nmods;
static HANDLE hproc;
static struct { DWORD id; HANDLE h; } threads[512];
static int nthreads;

static void mod_add(DWORD base, HANDLE file)
{
    char path[MAX_PATH] = "?";
    if (file) GetFinalPathNameByHandleA(file, path, sizeof path, 0);
    const char *n = strrchr(path, '\\');
    n = n ? n + 1 : path;
    IMAGE_DOS_HEADER dos; IMAGE_NT_HEADERS32 nt; SIZE_T got;
    DWORD size = 0;
    if (ReadProcessMemory(hproc, (void *)(UINT_PTR)base, &dos, sizeof dos, &got) &&
        ReadProcessMemory(hproc, (void *)(UINT_PTR)(base + dos.e_lfanew), &nt, sizeof nt, &got))
        size = nt.OptionalHeader.SizeOfImage;
    if (nmods < 256) {
        mods[nmods].base = base; mods[nmods].size = size;
        lstrcpynA(mods[nmods].name, n, MAX_PATH); nmods++;
    }
    printf("[dll] %08lX %08lX %s\n", base, size, n);
}

static const char *where(DWORD a, char *buf)
{
    for (int i = 0; i < nmods; i++)
        if (a >= mods[i].base && a < mods[i].base + mods[i].size) {
            sprintf(buf, "%s+%lX", mods[i].name, a - mods[i].base);
            return buf;
        }
    sprintf(buf, "?");
    return buf;
}

static HANDLE thread_handle(DWORD id)
{
    for (int i = 0; i < nthreads; i++) if (threads[i].id == id) return threads[i].h;
    return NULL;
}

static void dump(DWORD tid, EXCEPTION_RECORD *er)
{
    char b1[300], b2[300];
    HANDLE th = thread_handle(tid);
    WOW64_CONTEXT c; c.ContextFlags = WOW64_CONTEXT_FULL;
    CONTEXT c64; c64.ContextFlags = CONTEXT_FULL;
    DWORD eip = 0, esp = 0;
#ifdef _WIN64
    if (th && Wow64GetThreadContext(th, &c)) {
        eip = c.Eip; esp = c.Esp;
        printf("  eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX eip=%08lX\n",
               c.Eax, c.Ebx, c.Ecx, c.Edx, c.Esi, c.Edi, c.Ebp, c.Esp, c.Eip);
    }
#else
    (void)c;
    if (th && GetThreadContext(th, &c64)) {
        eip = c64.Eip; esp = c64.Esp;
        printf("  eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX esi=%08lX edi=%08lX ebp=%08lX esp=%08lX eip=%08lX\n",
               c64.Eax, c64.Ebx, c64.Ecx, c64.Edx, c64.Esi, c64.Edi, c64.Ebp, c64.Esp, c64.Eip);
    }
#endif
    printf("  at %s", where((DWORD)(UINT_PTR)er->ExceptionAddress, b1));
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        printf("  (%s %08lX)", er->ExceptionInformation[0] ? (er->ExceptionInformation[0] == 8 ? "exec" : "write") : "read",
               (DWORD)er->ExceptionInformation[1]);
    printf("\n");
    if (esp) {
        DWORD st[48]; SIZE_T got = 0;
        ReadProcessMemory(hproc, (void *)(UINT_PTR)esp, st, sizeof st, &got);
        printf("  stack code refs:");
        for (int i = 0; i < (int)(got / 4); i++)
            if (where(st[i], b2)[0] != '?') printf(" [esp+%X]=%s", i * 4, b2);
        printf("\n");
    }
    (void)eip;
}

static void screenshot(const char *path)
{
    int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), h = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    int x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
    HDC sdc = GetDC(NULL), mdc = CreateCompatibleDC(sdc);
    BITMAPINFOHEADER bi = { sizeof bi, w, h, 1, 24, BI_RGB };
    void *bits; HBITMAP bm = CreateDIBSection(sdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    SelectObject(mdc, bm);
    BitBlt(mdc, 0, 0, w, h, sdc, x, y, SRCCOPY);
    GdiFlush();
    DWORD stride = ((w * 3 + 3) & ~3), sz = stride * h;
    BITMAPFILEHEADER fh = { 0x4D42, sizeof fh + sizeof bi + sz, 0, 0, sizeof fh + sizeof bi };
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(&fh, sizeof fh, 1, f); fwrite(&bi, sizeof bi, 1, f); fwrite(bits, sz, 1, f); fclose(f); }
    DeleteObject(bm); DeleteDC(mdc); ReleaseDC(NULL, sdc);
    printf("[shot] %s\n", path);
}

int main(int argc, char **argv)
{
    if (argc < 4) { fprintf(stderr, "usage: dbgrun <seconds> <workdir> <exe> [args]\n"); return 3; }
    setvbuf(stdout, NULL, _IONBF, 0);
    DWORD secs = atoi(argv[1]);
    char cmd[4096];
    sprintf(cmd, "\"%s\"", argv[3]);
    for (int i = 4; i < argc; i++) { strcat(cmd, " "); strcat(cmd, argv[i]); }
    STARTUPINFOA si = { sizeof si }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(argv[3], cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, argv[2], &si, &pi)) {
        printf("CreateProcess failed %lu\n", GetLastError()); return 3;
    }
    hproc = pi.hProcess;
    DWORD t0 = GetTickCount(), result = 2, nfirst = 0;
    for (;;) {
        DEBUG_EVENT ev;
        if (!WaitForDebugEvent(&ev, 250)) {
            if (GetTickCount() - t0 > secs * 1000) {
                printf("[watchdog] %lus elapsed, threads:\n", secs);
                for (int i = 0; i < nthreads; i++) {
                    SuspendThread(threads[i].h);
                    printf(" thread %lu\n", threads[i].id);
                    EXCEPTION_RECORD er = { 0 };
#ifdef _WIN64
                    WOW64_CONTEXT c; c.ContextFlags = WOW64_CONTEXT_CONTROL;
                    if (Wow64GetThreadContext(threads[i].h, &c)) er.ExceptionAddress = (void *)(UINT_PTR)c.Eip;
#else
                    CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(threads[i].h, &c)) er.ExceptionAddress = (void *)(UINT_PTR)c.Eip;
#endif
                    dump(threads[i].id, &er);
                }
                screenshot("dbgrun_shot.bmp");
                TerminateProcess(hproc, 0xDEAD);
                return 2;
            }
            continue;
        }
        DWORD cont = DBG_CONTINUE;
        double t = (GetTickCount() - t0) / 1000.0;
        switch (ev.dwDebugEventCode) {
        case CREATE_PROCESS_DEBUG_EVENT:
            threads[nthreads].id = ev.dwThreadId; threads[nthreads++].h = ev.u.CreateProcessInfo.hThread;
            mod_add((DWORD)(UINT_PTR)ev.u.CreateProcessInfo.lpBaseOfImage, ev.u.CreateProcessInfo.hFile);
            break;
        case LOAD_DLL_DEBUG_EVENT:
            mod_add((DWORD)(UINT_PTR)ev.u.LoadDll.lpBaseOfDll, ev.u.LoadDll.hFile);
            break;
        case CREATE_THREAD_DEBUG_EVENT: {
            char b[300];
            if (nthreads < 512) { threads[nthreads].id = ev.dwThreadId; threads[nthreads++].h = ev.u.CreateThread.hThread; }
            printf("[%7.3f] thread %lu start %s\n", t, ev.dwThreadId,
                   where((DWORD)(UINT_PTR)ev.u.CreateThread.lpStartAddress, b));
            break;
        }
        case EXIT_THREAD_DEBUG_EVENT:
            printf("[%7.3f] thread %lu exit %lu\n", t, ev.dwThreadId, ev.u.ExitThread.dwExitCode);
            break;
        case OUTPUT_DEBUG_STRING_EVENT: {
            char s[1024] = { 0 }; SIZE_T got;
            DWORD n = ev.u.DebugString.nDebugStringLength;
            if (n > sizeof s - 1) n = sizeof s - 1;
            ReadProcessMemory(hproc, ev.u.DebugString.lpDebugStringData, s, n, &got);
            printf("[%7.3f] ods: %s%s", t, s, (n && s[strlen(s) - 1] == '\n') ? "" : "\n");
            break;
        }
        case EXCEPTION_DEBUG_EVENT: {
            EXCEPTION_RECORD *er = &ev.u.Exception.ExceptionRecord;
            DWORD code = er->ExceptionCode;
            if (code == EXCEPTION_BREAKPOINT || code == 0x4000001F /* wow64 bp */) break;
            cont = DBG_EXCEPTION_NOT_HANDLED;
            if (code == 0x406D1388) break; /* thread naming */
            printf("[%7.3f] exception %08lX %s-chance thread %lu\n", t, code,
                   ev.u.Exception.dwFirstChance ? "first" : "SECOND", ev.dwThreadId);
            if (ev.u.Exception.dwFirstChance && ++nfirst > 50) break;
            dump(ev.dwThreadId, er);
            if (!ev.u.Exception.dwFirstChance) {
                screenshot("dbgrun_shot.bmp");
                TerminateProcess(hproc, code);
                result = 1;
            }
            break;
        }
        case EXIT_PROCESS_DEBUG_EVENT:
            printf("[%7.3f] process exit %08lX\n", t, ev.u.ExitProcess.dwExitCode);
            ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
            return result == 1 ? 1 : 0;
        }
        ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
    }
}
