# WILD HEARTS - Stutter Fix

**Based on [Ishimura Patch](https://github.com/lukeman3000/ishimura-patch) by lukeman3000.**
This is a separate fork (its engine is called Glidepath), not Ishimura Patch and not an
official version of it. See [LICENSE](LICENSE) - Ishimura Patch's license, included
unchanged as it requires.

Unofficial fan-made fix. Not affiliated with or endorsed by Koei Tecmo, Omega Force or
Electronic Arts.

Removes the constant stutter in WILD HEARTS (PC, DirectX 12, Koei Tecmo's Katana engine):
the 30-40 ms hitches every second or two while you move around, and the shader compile
hitches.

## The short version

1. **Cap the game at 60 fps in its own settings.**
2. **Install the fix** (below). Among other things it switches Windows to the
   **High performance** power plan while the game runs and puts your plan back when it
   exits.

With both, the PC below had no hitch at all once the game had loaded.

## What causes the stutter

Found by measuring the game frame by frame (all of it is in `glidepath.log`):

- **The engine's frame pacing.** With the frame rate uncapped, the game holds a frame for
  about 33 ms (one frame at 30 fps) every second or two, while the GPU sits idle and no
  other thread is busy - it isn't shaders, loading from disk or the GPU. Capping the game
  at 60 fps in its own settings stops it. Players report the same for other Katana-engine
  games (Nioh 3, Wo Long).
- **Parked CPU cores.** On Windows' Balanced power plan, Windows - and on Ryzen X3D CPUs
  AMD's 3D V-Cache driver - switch half the cores off. The game's threads then wait up to
  30-80 ms for a core after a short sleep. The High performance plan keeps every core
  awake; the fix switches to it only while the game runs.
- **Shader compiles.** The game builds shaders while you play. The fix records them and
  builds them ahead from the second session, and gives new ones a stand-in so the frame
  doesn't stall.

## Results (RTX 4090, Ryzen 9 9950X3D, one PC)

| | Hitches of 30 ms or more after loading |
|---|---|
| Uncapped, Balanced power plan | about 6-8 every 10 seconds (median 35 ms) |
| 60 fps cap, Balanced, on the V-Cache cores only | still frequent |
| 60 fps cap + High performance (the fix) | none |

Tested on one PC so far. Reports from other hardware are welcome - attach `glidepath.log`.

## Install

1. In the game's settings, set the **frame rate limit to 60**.
2. Download the latest release.
3. Copy `dinput8.dll`, `dxgi.dll` and `glidepath.ini` into
   `WILD HEARTS\00_game\target_origin\ex\` (the folder with `WILD HEARTS.exe`).
4. Play. `glidepath.log` in the same folder shows what was applied.

**Why two DLLs:** the game's copy protection won't load the usual DLL names from its
folder. `dinput8.dll` and `dxgi.dll` are the same file; whichever the game loads first runs
the fix, the other only passes calls through to Windows. If you use another mod that is a
`dxgi.dll` (ReShade, Special K, OptiScaler), keep theirs and use only our `dinput8.dll`.

**Uninstall:** delete `dinput8.dll`, `dxgi.dll`, `glidepath.ini` and
`glidepath_pipelines.bin` from that folder. If the game crashed while the fix had switched
the power plan, `glidepath_powerplan.txt` is there too: delete it and pick your plan again in
Windows' power settings (or start the game once more with the fix and quit normally).

## The power plan switch

`[Fix] HighPerformancePower = 1` (on in this download):

- At launch the fix notes your power plan, writes it to `glidepath_powerplan.txt`, and
  switches Windows to High performance.
- When the game exits, the fix puts your plan back and deletes the note.
- If the game crashes, the note stays; the next launch puts your plan back at its exit (or
  at once, if you have set the option to 0 by then).
- The whole PC is on High performance while the game runs - that is how Windows power
  plans work. Set the option to 0 to leave your plan alone.

## Two options

- **`glidepath.ini` - Option B (the default): stand-in pipelines.** A shader that hasn't
  been built on your PC yet gets a stand-in at once and compiles in the background; what it
  draws appears a few frames late the first time, instead of the frame stalling.
- **`Option A\glidepath.ini` - Option A: no stand-ins.** If you see anything wrong on
  screen (objects missing for more than a moment, flicker), copy this one over
  `glidepath.ini`. Shaders are then recorded in the first session and preloaded from the
  second, with no pop-in.

## How it works

- **Shader recording and preloading**: every pipeline the game builds is recorded in
  `glidepath_pipelines.bin` (beside the DLL). At the next launch they are built in the
  background, and when the game asks for one that exists it gets it back at once. The file
  holds your PC's own compiled shaders and is never shared. Katana makes pipelines with
  `CreateGraphicsPipelineState`/`CreateComputePipelineState`; the fix turns each into the
  same pipeline in stream form (checked to give an identical driver result), so recording,
  preloading and stand-ins work for them (`[Shaders] ClassicCalls`).
- **GPU memory suballocation** (from Ishimura Patch): the game's GPU memory requests -
  render targets included - come from a few large blocks made ahead of time instead of
  each one being a slow round trip to Windows and the driver.
- **High performance power plan** while the game runs, see above.
- Logs every hitch to `glidepath.log` with what caused it, and saves a report if the GPU
  crashes.

Nothing in the game's files or code is modified.

## Known limits

- The 60 fps cap is the game's own setting; the fix doesn't set it.
- The game's loading screens still take a moment and can show a long frame.
- Tested on one PC (NVIDIA, AMD Ryzen X3D).

## Settings

Everything is in `glidepath.ini`. **F9** switches the memory fix on and off while playing
(rising chime = on), **F8** marks a stutter in the log. `[Shaders] Async = 0` turns the
stand-ins off; `[Fix] HighPerformancePower = 0` leaves the power plan alone;
`[Advanced] CacheCores` pins the game to one die of a Ryzen X3D (1 = V-Cache die,
2 = the other die; 0, the default, lets Windows choose).

Diagnostics (all off): `[Diagnostics] GpuProfile = 1` logs GPU timestamps around every
submission, `SleepLog = 1` every Sleep the game makes, `HitchRecorder = 1` with
`Threads = *` samples the busiest threads during hitches.

## Building

`build.bat` (Visual Studio or Build Tools 2022, "Desktop development with C++").
Output: `dist\winmm.dll` (the same file serves as `dinput8.dll`, `dxgi.dll`, `version.dll`
and `winmm.dll`).

## Changes from Ishimura Patch

Marked `GLIDEPATH` in the source.

- Loads as `winmm.dll`, `version.dll`, `dinput8.dll` or `dxgi.dll` (`proxy.cpp`; export list
  generated by `tools/gen_proxy.py` from Windows' own DLLs) and passes their functions
  through; only the first copy loaded in a process runs.
- `pso.cpp`: records the game's pipelines, preloads them at the next launch, hands back
  pipelines that already exist, stand-in pipelines; build-ahead from a recipe file (from the
  Khazan / Lies of P versions; off here).
- Extra memory pools for zero-filled requests, render targets in the pool, an automatic
  pool cap.
- `sampler.cpp`: a hitch recorder (off).
- Dead Space / Frostbite-only parts left out. Reflex is left to the game.
- This game's profiles: `profiles/WildHearts-OptionB.ini` (B) and `profiles/WildHearts.ini` (A).
- 0.6.0 (this game): `[Shaders] ClassicCalls`; `dinput8.dll` / `dxgi.dll` names;
  `[Fix] HighPerformancePower` (restored from an `NtTerminateProcess` hook at exit, or from
  the note at the next launch); `[Advanced] CacheCores = 2`; diagnostics `GpuProfile`,
  `SleepLog`, `Threads = *`.

## Credits

- Ishimura Patch by lukeman3000 - the D3D12 suballocation, logging and crash report
  this is built on: https://github.com/lukeman3000/ishimura-patch
- MinHook by Tsuda Kageyu (`third_party/minhook`, its own license).
