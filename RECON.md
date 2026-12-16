# Discworld Noir: recon and first lift

Discworld Noir (Perfect Entertainment / GT Interactive, 1999), recompiled
statically with the pcrecomp toolchain the way Shogo was. This is the first
session: what the game is, why it fails on Windows 10/11, and where the
recompilation stands.

**Status: the recompiled game runs into the first scene.** The logos, the
intro movie, the main menu, RESUME GAME, the intro text and the movie after it
all play with correct colour, proportion and mouse. Played by hand: sound,
saving and loading (also after a restart) and F11 fullscreen work. Saves
from across the whole game, from the later CDs up to the final stage, load.
Later chapters have not been played through.

## Layout

```
discworld-noir\
  dvd\                 the game (DiscNoir.7z and the extracted DiscNoir\): never committed
  pcrecomp\            a copy of the toolchain from shogo-mad-recompile (one change, below)
  discworld-recomp\    the project, laid out like shogo-recomp
    game\              junction to dvd\DiscNoir\DiscNoir (gitignored)
    work\              rebased images, catalogs, run logs (gitignored)
    src\recomp\gen\    the lifted C (gitignored)
    src\runtime\       host.c, sched.c: the only hand-written game code
    tools\             rebase.py, catalog.py, disasm_at.py, cl32.bat, dbgrun.c, stacks.c
    run_lift.py, CMakeLists.txt, build.cmd
```

Build and run (from `discworld-recomp\`):

```
py -3 tools\rebase.py
py -3 tools\catalog.py          (about 6 minutes)
py -3 run_lift.py               (about 3 minutes)
build.cmd                       (MSVC amd64_x86 + CMake + Ninja -> build\discworld.exe)
build\discworld.exe             (dry run: map and bind, expect 0 unresolved)
build\discworld.exe --run       (play; --watchdog S, --shot S file.bmp, --classic)
```

Nothing from the game is in `discworld-recomp\`. `discworld.reg`, which the
host writes beside itself on its first run, holds the local game path, so it
is gitignored too.

## 1. Inventory and protection

| File | What | Format |
|---|---|---|
| `tin3_dxd.exe` (560,160 bytes) | the engine: Tinsel 3 (`winsched.c`, `windrive.c`, `dxsound.c` in its asserts) | PE32 i386, GUI, Borland C++ 5 (TLINK32 2.25), base 0x00400000, **has relocations**, sections `CODE DATA .idata .edata .reloc .rsrc` |
| `cw3220.dll` (229,376 bytes) | Borland C++ 5 runtime (1,299 exports, 48 used) | PE32 i386, also linked at 0x00400000, has relocations |
| `ins_.exe` | the installer (MSVC 6 / MFC) | not needed: the game runs without installing |

**No copy protection.** No SafeDisc or SecuROM sections, no packer, and the
code entropy is normal (`CODE` 6.56 bits/byte). The exe has a CD check
(`GetDriveTypeA == DRIVE_CDROM` over the CD path, then over C: to Z:), but it
also has a developer mode. With registry value `Dev Path` set to a folder that
has a drive letter, it reads everything from that folder and never looks for
a CD (`windrive.c`, 0x004405E5). The host uses that, so no unprotected
build or no-CD patch is needed. This copy has all four CDs merged into `cd1\`
and `cd2\` (a full install), and its `tin3_dxd.exe` is dated 2023 by the
archive. It has not been compared with a retail exe.

The Borland code uses register argument passing (eax, edx, ecx, then the
stack) and epilogues written as `pop ecx; add esp, 0; push ecx; ret`. The
lifter works on machine state, so neither matters.

## 2. Imports and data

`tin3_dxd.exe` imports:

- **DDRAW**: `DirectDrawCreate`, `DirectDrawEnumerateA`. 2D DirectDraw through
  `IDirectDraw2`. The picture is **16-bit** (5-6-5 here). Windowed, the back
  buffer is a hardcoded 640x432 (0x004467C8). Fullscreen asks for a 640x480
  mode.
- **DSOUND**: `DirectSoundCreate`, `DirectSoundEnumerateA`. Streamed music and
  speech buffers.
- **WINMM**: only `timeGetTime`. No MCI, no MIDI, no CD audio.
- **KERNEL32**: `CreateThread`, `SuspendThread`, `ResumeThread`,
  `SetThreadPriority` (one streaming read thread), `GetDriveTypeA`,
  `SetErrorMode`, `GlobalMemoryStatus`.
- **USER32** (window, menu, dialog box for About), **ADVAPI32** (`RegCreateKeyExA`,
  `RegQueryValueExA`, `RegSetValueExA` on
  `HKLM\SOFTWARE\Perfect Entertainment\Discworld Noir`), **COMDLG32**
  (`GetOpenFileNameA`: a leftover BMV player).
- **No DirectInput**: keyboard and mouse come from window messages. **No
  video codec DLL**: the movies use the engine's own format.

The engine's data (`cd1\`, `cd2\`, 1.25 GB):

| Files | What |
|---|---|
| `*.scn` (80) | Tinsel scenes: chunked, with the bytecode the interpreter runs (`english.scn`, `french.scn`... the text scenes) |
| `*.bmv` (83) | Perfect Entertainment's own movie format ("BMVi" header), 16-bit, with its own sound |
| `*.mus` (60) | per-scene music streams |
| `english.smp` + `english.idx` | all speech (305 MB) and its index |
| `english.txt` and the others | the string table |
| `lewton*.rbh` ("PIFF"), `.vmc`, `.gbl`, `.h`, `.pal` | Lewton's 3D model, meshes and animations: Noir draws its hero as a software-3D model. The `.h`/`.gbl` files are C headers left on the disc |
| `index`, `hopper`, `gdata`, `volume` | file index, scene hopper, global data, CD number |

ScummVM's Tinsel engine reads the same family of formats (Discworld 1 and 2),
and newer ScummVM source trees have a `tinsel/noir/` directory. ScummVM did
not list Noir as supported when last checked. This project does not use it.

## 3. How it fails on Windows 11

Run once, as a copy outside the game folder, under `tools\dbgrun` (a small
debugger with a watchdog, written for this):

1. **No install, no registry**: `Cannot change directory to C:\Discworld Noir`.
   The game reads its paths from HKLM, which an unelevated process cannot
   write. Registry virtualization did not apply either. To get further, a
   diagnostic copy was patched to read HKCU (three bytes, in `work\` only,
   never published).
2. **Fullscreen**: the assert `Requested video mode is not supported`.
   It asks DirectDraw for a 640x480 16-bit mode, which Windows 10/11 no
   longer lists on a 32-bit desktop.
3. **Windowed** (`Start Windowed` = `Yes`): it starts. About 5 seconds in, the
   scheduler asserts **`ProcessSleep() error 2`**, and then the fatal-error
   path itself faults: a stack overflow inside ntdll's exception dispatch
   (`ntdll+5EDD7`, a write just below `esp`). The exit code is 0xC0000005.

**Root cause of 3, the main Windows 10/11 crash.** Tinsel runs the game as up
to 72 cooperative "processes" (`winsched.c`). Each one gets a slot of 0x858
bytes in one pool: a 0x5C-byte header, then **about 2 KB of stack** growing
down toward a magic byte `0x77` at slot+0x58. A pair of hand-written routines
switches between them like setjmp and longjmp across stacks: 0x0041ABD8 saves
the context and 0x0041ABF5 restores one. Every Win32 call a process makes
(DirectDraw blits, DirectSound, the message pump) runs on that 2 KB stack. On
Windows 95/98 those calls were thin. On Windows 10/11 DirectDraw is layered
over Direct3D and DXGI, the GPU driver and the audio stack. That needs far
more than 2 KB, so the call overwrites the slot below, its magic byte goes,
and the next `ProcessSleep` stops the game ("error 2" is "not a process").
When it doesn't hit the magic byte, it corrupts another process's saved
registers instead: a timing-dependent crash. The read thread is a second,
smaller problem. It parks itself with `SuspendThread` and is woken with
`ResumeThread`. If the wake comes between its check and its suspend, it is
lost, and that only shows up on multi-core machines.

**Community fixes.** The usual one is "Loma's fix", a replacement
`TIN3_DXD.EXE`, recommended on GOG's forum, VOGONS and PCGamingWiki. Users
report that it works on Windows 10/11 when run as administrator, which is
what the HKLM keys need. Its known issues are a stretched picture on
widescreen, the mouse not held to the window, and crashes after the intro
in some reports. Wrappers (dgVoodoo 2, DDrawCompat) are also suggested, for
the 16-bit DirectDraw modes. What exactly Loma's exe changes was not
found: PCGamingWiki and VOGONS refused automated reads, and the L-Space page
only covers a Windows 95 install workaround. ScummVM had no released Noir
support.

## 4. The recompilation

Same pipeline as Shogo: `tools\rebase.py` (moves `cw3220.dll` to 0x10000000)
→ `tools\catalog.py` (6,318 functions in the exe at 99% code coverage, 1,775
in the DLL) → `run_lift.py` (8,093 functions, 0 lift errors, 7 instructions
left as no-ops in rarely used corners of the RTL: `insd` 5, `bound`, `into`)
→ `build.cmd` (one 32-bit `build\discworld.exe` on native32). The dry run
binds every import of both modules (0 unresolved).

What was needed beyond Shogo's setup:

| Problem | Fix |
|---|---|
| Process stacks of 2 KB | Win32 calls already run on the host's stack in a recompile (native32's bridge), so only the game's own frames are on the 2 KB stacks, as on Windows 95 |
| The coroutine switch: a guest `ret` into another stack is not expressible as a C return | `src\runtime\sched.c`: the host writes 0x0041ABD8 and 0x0041ABF5 (the lifter skips them). Each process runs on a **host fiber**, and the main loop on the thread. A save records which fiber made it. `run_lift.py` stores the caller's continuation in `g_sched_resume` before each save call, and gives every body that calls save an eh32 landing pad there. A restore switches to the fiber that saved, which longjmps to that pad. A context no save made is a new process: started on a fresh fiber at its start function and slot stack |
| Each fiber needs its own eh32 frame chain | `native32_eh_frames()` and `native32_set_eh_frames()` added to pcrecomp (`eh32.c`, `native32.h`). That, `present_client_to_frame()` (`present_win.c`, `present.h`, a stub in `present_sdl.c`) and a cache of executable data sections (`native32.c`) are the only changes to the toolchain. Both are small and could go upstream |
| Borland `switch`: `cmp r,N; ja; mov r,[r*4+T]; jmp r`, plus a biased form `lea r,[i-K]; cmp r,N` | `run_lift.py` finds these tables (23 of them, 451 arms) and walks their arms as part of the body that jumps. Without this, the bytecode interpreter (0x004579E4) lifted as one function per opcode, recursed once per opcode it ran, and overflowed a 4 MB fiber stack in 30-40 seconds |
| HKLM | `native32_registry`: `build\discworld.reg`, made on the first run with `Dev Path`, `HD Path` and `CD Path` = the game folder, and `Start Windowed` = `Yes` |
| The read thread's lost wakeup | `SuspendThread` and `ResumeThread` on that thread's own handle become a semaphore, and a repeat wake gives the machine lock up briefly (the main thread spins on `ResumeThread` until the read is done). Its reads and its movie decoding must stay on that one thread: moving the reads to the main thread let a read overwrite a buffer mid-decode |
| The read thread is created suspended (`CREATE_SUSPENDED`), and the game's first `ResumeThread` starts it | That first call goes through to Windows. Missing it, the thread never ran, and the game froze on the first movie it handed over (after the intro text, past RESUME GAME) |
| The BMV fill (0x0041723B) returns from its unrolled stores with `jmp ebp`, `ebp` loaded with `mov ebp, 0x41725C`. Nothing else names that address | `run_lift.py` `EXTRA_ENTRIES` lifts it. Before this the jump went nowhere, the fill's pops never ran, and the next fill cleared memory up to the end of the image |
| The BMV decoder runs stubs it patches in DATA (0x00473D64..0x00477110: `inc esi; mov edx, imm; ret` and others) | Registered with `native32_add_generated`, so they run natively with the whole register file. native32's plain bridge for data-section code is for API calls and lost esi, edx and the return |
| The movie after the intro text dropped to 0.2-0.7 fps (sound kept playing over a still picture). That movie's decoder calls a DATA stub per pixel (`call [eax*4 + 0x473564]`, 0x0041A7AF), and native32's lookup of each call ran `data_section_code()`, which called `VirtualQuery` every time | `native32.c` caches the data sections it has made executable. The movie plays at a steady 24 fps (`--fps` logs the rate) |
| A Tinsel process that ends without ever yielding kept its host fiber (4 MB reserved) | `sched.c` keeps one fiber per process slot and frees the old one when the slot is reused. Before, about 800 such processes (about 20 minutes of play) exhausted the address space and `CreateFiberEx` failed |
| 16-bit surfaces on a 32-bit desktop (half-width picture, green and magenta stripes) | `native32_require_color_depth(16)`: the host relaunches itself under Windows' 16-bit colour layer |
| The sprite blitter (0x00415B74, 0x00415BE4: hand-written assembly) jumps into an unrolled fill for each RLE run (`jmp [n*4 + 0x47EFD8]`, no bound check) and comes back through a pointer (`jmp [0x473110]`) | `run_lift.py` `FILL_TABLES` lists that table (entries 1..128), so the fills are lifted inside the blitter's body and both jumps are local gotos. Before this, each run was a nested host call until the end of the sprite. The full-screen RLE zoom in the intro, about 35 s in, went thousands deep |
| The host's main stack: 16 MB reserved at 0x00400000, with the game image committed inside that reservation, so an overflow ran silently into the game's DATA. The deep blitter overwrote the front-buffer pointer (0x005BDAAC), and the game stopped with `InitScreenUpdate() with no front buffer` and then crashed in the blitter | `native32_hold_image` (plus `native32_hold_range` for `cw3220.dll`) relaunches the host with both spans reserved before its loader runs. The host links `/STACK:0x40000`, and the game runs on a thread with a 64 MB stack. The 16-bit colour layer is named again for that relaunch |
| The game draws its own pointer where `GetCursorPos` and `ScreenToClient` say. In the presenter's scaled window that is window pixels, not frame pixels | A `ScreenToClient` shim maps the point through the presenter (`present_client_to_frame`, new in pcrecomp), as the window's mouse messages already were |
| Proportion: the 640x432 picture in a fixed 640x480 window with a menu bar | Each blit to the primary is taken (`native32_on_present_take`), converted from the surface's masks, and shown by pcrecomp's presenter: square pixels in a resizable 40:27 window, letterboxed, with F11 fullscreen, F10 settings, F12 scaling. `--classic` keeps the game's own blits |

Diagnostics, as in Shogo: a crash report (`build\discworld_crash.log`; on a
stack overflow it skips dbghelp, which overflowed in its own walk),
`--watchdog S`, `--shot S file.bmp` (the game's frame, not the screen),
`--key VK@S`, `--sched-log`, `--msglog` (the window messages the game gets), and a `/MAP` file to name host addresses.

### Test runs

| Run | Result |
|---|---|
| Original exe, no registry | exit 21, `Cannot change directory to C:\Discworld Noir` |
| Original, HKCU copy, fullscreen | exit 27, `Requested video mode is not supported` |
| Original, HKCU copy, windowed | `ProcessSleep() error 2` at 5 s, then 0xC0000005 in ntdll |
| Recompiled, first build | TWG logo and copyright screen, wrong colours; at 38 s a stack overflow in the interpreter |
| With the jump tables | PERFECT logo, intro movie and subtitles; colours and proportion still wrong; at 36 s a stack overflow in the second-level opcode table |
| 16-bit layer, presenter, both table levels | logos, intro and **main menu** right; 150 s, no crash |
| Blitter fix, stack hold, 64 MB game thread | four runs of 60-70 s and one of 100 s, no crash (the 35 s crash is gone) |
| Read thread started, BMV fixes | the movie after the intro text plays; a scripted run of 150 s, no crash |
| Played by hand | about 20 minutes, no crash in game code; then the host quit with `CreateFiberEx failed (8), 801 fibers` |
| Fiber reuse fix | about 5 minutes played, quit from the game's menu (exit 0). A long session is still to do |

## What is left

1. **Play further.** The opening scene and about 20 minutes of play have
   run. A long session after the fiber fix, saving and loading, and the later
   chapters have not. `--key` and `--click X,Y@S` (frame coordinates) script
   input, and `tools\stacks.exe <pid>` snapshots the threads of a hung
   process from outside.
2. **The mouse** is mapped (see above), and the player reports that the
   pointer now sits right. Hotspots in a scene are not tested yet.
3. **Sound.** DirectSound is created and the movie played, but no run has
   checked that audio is heard (Shogo's lesson: per-app volumes stuck at 0).
   Speech, music and movie sound all need checking.
4. **Fullscreen in the game's own options** (`Start Windowed` = `No`) still
   asks DirectDraw for 640x480. Under the 16-bit layer it may work, but it
   hasn't been tried. The presenter's F11 is the intended fullscreen.
5. **The fatal-error path**: 0x00449208 suspends the read thread from the
   main thread. That is untested with the semaphore, and it only runs after
   an assert.
6. **Process fibers** are 4 MB reserved each, now one per slot (see the
   fixes). The count alive is printed at exit (`[sched] ... alive`); measure
   it over a long session.
7. `Setup.cmd`, a launcher, and the dry-run check as a test, as in Shogo. The host exe is 220 MB, because the generated C is built with `/Od`
   and debug info.
8. Compare this exe with the retail and GOG builds: this copy's exe may be a
   patched one.

Sources for the community fixes:
[gamepressure: Windows 10 fix](https://www.gamepressure.com/download.asp?ID=85563),
[GOG forum: how to run Discworld Noir](https://gog.com/forum/general/how_to_run_discworld_noir),
[L-Space: Noir install workaround](https://www.lspace.org/games/discworld/noirfix.html),
[myabandonware comments](https://www.myabandonware.com/game/--48j),
[ScummVM Tinsel wiki](https://wiki.scummvm.org/index.php/Tinsel),
[tinselnoir (SourceForge)](https://sourceforge.net/projects/tinselnoir/),
[ScummVM forum: Noir reimplementation](https://forums.scummvm.org/viewtopic.php?p=93649).
