# Discworld Noir: static recompilation

Discworld Noir (Perfect Entertainment / GT Interactive, 1999), **statically
recompiled to C** so it runs on Windows 10 and 11. The original crashes there
a few seconds in.

It uses the [pcrecomp](https://github.com/sp00nznet/pcrecomp) toolkit (MIT),
the same way as [shogo-mad-recompile](https://github.com/Norther85/shogo-mad-recompile).
The copy of pcrecomp in `pcrecomp/` is the one from that repository, with two
small additions (listed below). Its `LICENSE` and `NOTICE` are kept.

> **No game files are included, and none are downloaded for you.** You need
> your own copy of Discworld Noir. The recompiled C is generated on your machine
> from your copy and stays there: it is gitignored, like the game itself.

| Intro | In game |
|---|---|
| ![The GT Interactive logo in the recompiled game](screenshots/1.png) | ![The docks scene in the recompiled game](screenshots/2.png) |

## Status

Playable. Tested by hand:

| | Status |
|---|---|
| Logos, intro movie, main menu | Work, with correct colour and proportions |
| RESUME GAME, intro text, the movie after it | Work, movies at a steady 24 fps |
| Mouse | Works in the scaled window, hotspots included |
| Sound | Works: speech, music and movie sound |
| Saving and loading | Work, also after quitting and starting the game again |
| Fullscreen | Works (F11) |
| Later chapters | Saves from across the whole game load, from the later CDs up to the final stage |
| Play | The first scenes played; later chapters not played through yet |

## Why the original crashes

Discworld Noir runs its game logic as cooperative "processes", each on a 2 KB
stack. Every Windows call a process makes ran on that stack too. Windows 95's
DLLs fit in 2 KB; today's need far more. They overwrite the next process's
header, and the scheduler stops with `ProcessSleep() error 2`.

In the recompiled game, Windows calls run on the host's own stack, so only the
game's own frames use the small stacks, as on Windows 95. The full analysis is
in [RECON.md](RECON.md).

## What was done

- **The lift:** `tin3_dxd.exe` (Borland C++ 5) and its runtime `cw3220.dll` are
  lifted to C: 8,094 functions, 0 lift errors. There is no copy protection.
  The game's developer mode (`Dev Path` in its registry) reads everything from
  one folder, so no CD is needed.
- **Process switching** (`src/runtime/sched.c`): the game's hand-written stack
  switch can't be expressed in C, so each game process runs on a Windows fiber.
  Each process slot keeps one fiber, and it's freed when the slot is reused.
- **Borland `switch` tables** are lifted inside the function that uses them.
  Without this, the script interpreter recursed once per opcode and overflowed
  its stack in 30 to 40 seconds.
- **The sprite blitter's fill table** is lifted in its body. Otherwise a
  full-screen sprite nested thousands of calls deep.
- **Memory layout:** the game's image is reserved before Windows places the
  main thread's stack. Before this, the stack sat directly below the game's
  data and overflowed into it silently. The game now runs on a thread with a
  64 MB stack.
- **The file-reading thread** starts paused, and the game's first resume
  starts it. Its suspend and resume calls become a semaphore, so a wake-up is
  never lost.
- **The movie (BMV) decoder:** one return address it reaches only through a
  register is lifted. Its code snippets that it rewrites in its data at run
  time run as original machine code. Calls into them no longer make a system
  call each (one per pixel), so movies play at their full 24 fps instead of
  under 1 fps.
- **Display:** the game is relaunched under Windows' 16-bit colour mode, and
  each frame is shown by pcrecomp's presenter. It keeps square pixels in a
  resizable window: F11 fullscreen, F12 scaling, F10 settings.
- **Mouse:** the game reads `GetCursorPos` and `ScreenToClient`, which are
  mapped back to game pixels in the scaled window.

Changes to pcrecomp (both could go upstream):

- `native32_eh_frames()` and `native32_set_eh_frames()` (`eh32.c`,
  `native32.h`): each fiber needs its own exception-frame chain.
- `present_client_to_frame()` (`present_win.c`, `present.h`, a stub in
  `present_sdl.c`): maps window points to frame pixels.
- `native32.c`: data sections already made executable are cached, so a call
  into code there skips `VirtualQuery`.

## What you need

- Windows 10 or 11 (x64; the game builds as a 32-bit program).
- Your own copy of Discworld Noir, installed or copied out of the CDs. The
  folder needs `tin3_dxd.exe`, `cw3220.dll` and the game data.
- Visual Studio 2022 or its Build Tools, with the C++ x86 tools. CMake and
  Ninja (both ship with Visual Studio).
- Python 3 with `pefile` and `capstone`:

  ```powershell
  py -3 -m pip install pefile capstone
  ```

- About 2 GB of free disk space for the generated C and the build.

## How to build and run

All commands run from `discworld-recomp\`.

1. Make `game` point at your game folder: a copy of it, or a junction.

   ```powershell
   cmd /c mklink /J game "D:\path\to\Discworld Noir"
   ```

2. Rebase the DLL, catalog the functions, and lift them to C:

   ```powershell
   py -3 tools\rebase.py
   ```

   ```powershell
   py -3 tools\catalog.py
   ```

   ```powershell
   py -3 run_lift.py
   ```

   Cataloging takes about 6 minutes, and the lift about 2 to 3.

3. Build (MSVC, CMake and Ninja; output is `build\discworld.exe`):

   ```powershell
   .\build.cmd
   ```

4. Check that every import binds (expect `0 unresolved`), then play:

   ```powershell
   build\discworld.exe
   ```

   ```powershell
   build\discworld.exe --run
   ```

On its first run the host writes `build\discworld.reg`. It holds the game's
registry settings (the game folder, windowed mode) in place of the real
registry.

### Options

| Option | What |
|---|---|
| `--run` | Run the game (without it: map, bind and exit) |
| `--game DIR` | The game folder (default `game`) |
| `--classic` | Keep the game's own drawing instead of the presenter |
| `--watchdog S` | Stop after S seconds and report what is running |
| `--shot S FILE.bmp` | Save the game's frame at S seconds |
| `--key VK@S`, `--click X,Y@S` | Scripted key press, or click at frame coordinates |
| `--msglog`, `--sched-log` | Log window messages, or process switches |
| `--fps` | Log the frame rate every 2 seconds |

A crash writes `build\discworld_crash.log`, with the faulting function and its
stack. `tools\stacks.exe <pid>` snapshots the threads of a hung game from
outside. Build it with `tools\cl32.bat tools\stacks.c /Fe:tools\stacks.exe psapi.lib`.

In the game, Esc on the main menu quits; that is the original's behaviour.
Only one copy of the game runs at a time.

## Known problems

- **Later chapters** load from saves but have not been played through, and
  **long sessions** have not
  been tested since the fix for the game quitting after about 20 minutes
  (process fibers were not freed).
- **The game's own fullscreen setting** (`Start Windowed` = `No`) asks for a
  640x480 DirectDraw mode and is untested. Use F11, which works.
- **The fatal-error path** (after a game assert) suspends the file-reading
  thread from another thread. That is untested with the semaphore.
- **The build is large** (about 220 MB): the generated C is built without
  optimisation and with debug info.
- This was made with one copy of the game, which may have a patched exe. The
  addresses in `run_lift.py` and `host.c` are for that exe. A different
  version of `tin3_dxd.exe` needs them checked.

## Layout

```
README.md, RECON.md   this file, and the analysis and full list of fixes
screenshots/          the images above
pcrecomp/             the recompiler toolkit and runtimes
discworld-recomp/     the project
  run_lift.py         lifting, with Discworld Noir's extra tables and entries
  src/runtime/        host.c (the host and its shims), sched.c (process fibers)
  tools/              rebase.py, catalog.py, disasm_at.py, stacks.c, cl32.bat
  CMakeLists.txt, build.cmd
```

Generated and local folders, all gitignored: `game/`, `work/`,
`src/recomp/gen/`, `build/`.
