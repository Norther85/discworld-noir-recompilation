/* stacks: every thread of a running 32-bit process, from outside: where it
 * is and the module return addresses on its stack (name+offset). For a hang
 * (who waits on whom) without touching the hung process's own locks.
 *
 *   tools\stacks.exe <pid> [words]
 *
 * Build: tools\cl32.bat tools\stacks.c /Fe:tools\stacks.exe psapi.lib
 */
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HMODULE g_mods[1024];
static MODULEINFO g_info[1024];
static char g_names[1024][64];
static int g_n;

static const char* name_of(HANDLE p, DWORD a, DWORD* off) {
    for (int i = 0; i < g_n; i++) {
        DWORD b = (DWORD)(uintptr_t)g_info[i].lpBaseOfDll;
        if (a >= b && a < b + g_info[i].SizeOfImage) { *off = a - b; return g_names[i]; }
    }
    (void)p;
    return NULL;
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: stacks <pid> [words]\n"); return 2; }
    DWORD pid = strtoul(argv[1], NULL, 0), words = argc > 2 ? strtoul(argv[2], NULL, 0) : 0x1000;
    HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!p) { fprintf(stderr, "cannot open %lu (%lu)\n", pid, GetLastError()); return 1; }
    DWORD need = 0;
    EnumProcessModulesEx(p, g_mods, sizeof g_mods, &need, LIST_MODULES_ALL);
    g_n = (int)(need / sizeof(HMODULE));
    for (int i = 0; i < g_n; i++) {
        GetModuleInformation(p, g_mods[i], &g_info[i], sizeof g_info[i]);
        GetModuleBaseNameA(p, g_mods[i], g_names[i], sizeof g_names[i]);
    }
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = { sizeof te };
    DWORD* buf = (DWORD*)malloc(words * 4);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, te.th32ThreadID);
        if (!t) continue;
        CONTEXT c;
        memset(&c, 0, sizeof c);
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        SIZE_T got = 0;
        SuspendThread(t);
        BOOL have = GetThreadContext(t, &c);
        if (have) ReadProcessMemory(p, (void*)(uintptr_t)c.Esp, buf, words * 4, &got);
        ResumeThread(t);
        CloseHandle(t);
        if (!have) continue;
        DWORD off = 0;
        const char* m = name_of(p, c.Eip, &off);
        printf("thread %lu: eip %08lX %s+%lX  esp %08lX  eax %08lX ebx %08lX ecx %08lX edx %08lX\n  ",
               te.th32ThreadID, c.Eip, m ? m : "?", off, c.Esp, c.Eax, c.Ebx, c.Ecx, c.Edx);
        int shown = 0;
        for (SIZE_T k = 0; k < got / 4 && shown < 40; k++) {
            m = name_of(p, buf[k], &off);
            if (!m) continue;
            printf("%s+%lX ", m, off);
            if (++shown % 6 == 0) printf("\n  ");
        }
        printf("\n");
    }
    return 0;
}
