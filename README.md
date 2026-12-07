# megrecomp

A static recompilation of the iOS game **Mass Effect Galaxy** (2009, iPhone OS 2.2.1, ARMv6) into a native C++ program for **Windows** and Linux.

The game's ARM machine code is translated ahead of time into C++ by a lifter, then compiled and linked with a runtime that reimplements
the parts of iPhone OS the game uses (UIKit, Core Audio, OpenGL ES 1.1, Objective-C, libc, …) on top of SDL2, desktop OpenGL, OpenAL and
FFmpeg. It is not an emulator and not an engine rewrite: the game's own code runs, recompiled.

**This repository contains no game files and nothing taken from the game.** To build or play you need your own copy of the game's
`.ipa`. The lifter's inputs (function list, import list) are read from your copy at build time, and the build produces the recompiled
code locally. Do not commit or distribute the generated code, the game's files, or packages that include them.

## Status

Playable. Tested so far: title, menus, Options, cutscenes, conversations, combat and saving, in the early and middle missions.

| Area | State |
|---|---|
| Code | 10,231 of 10,454 functions recompiled; the 223 that are not are the Thumb-mode "More EA Games" store module and 2 functions with rare encodings |
| Graphics | OpenGL ES 1.1 on desktop OpenGL; the game's UIKit overlays (command wheel, Options screen) composited on top |
| Audio | Sound effects (IMA4), music (AAC via FFmpeg), cutscene soundtracks; iPhone-style audio interruption during movies |
| Cutscenes | All `.m4v` videos (H.264 via FFmpeg); story cutscenes skippable |
| Input | Mouse = touch; keyboard or gamepad emulate tilting the device |
| Languages | English, French, German, Italian (`--language`) |
| Windows | Cross-built with MinGW-w64; played on real Windows |

Known gaps: the "More EA Games" store, real threads, PVRTC textures. Details, evidence and history are in [`docs/`](docs/).

## Supported copies of the game

Mass Effect Galaxy **1.1**. One build of the recompiler plays both of these; the runner names the copy it finds at startup and refuses
any other (`--any-build` overrides).

| Build | Bundle identifier | SHA-256 of `Payload/MEGalaxy.app/MEGalaxy` |
|---|---|---|
| German | `com.ea.masseffectbvde` | `3d8e61b2ec5934dde284cd49ee25ca4b52496a58fafaca162b264cffc3cc86fb` |
| English (region) | `com.ea.masseffectbven` | `ab43e14b7d8d701a0a43a3f03e239b88fa71a8128c4569d1fb3d3603449d5949` |

Both contain all four languages; `--language en` shows English on either.

## Building (Linux)

Tested on Ubuntu 24.04. Missing packages are installed by the script when `apt-get` is available.

Requirements: `g++`, `cmake` ≥ 3.20, `ninja-build`, `git`, `unzip`, `python3`, `libsdl2-dev`, `zlib1g-dev`, `libavformat-dev`,
`libavcodec-dev`, `libavutil-dev`; at run time `libopenal1` (and `xvfb` for headless runs). Capstone 5.0.3 is downloaded and built by the script.

```sh
sh tools/rebuild.sh /path/to/German.ipa ~/megwork /path/to/English.ipa
```

The first `.ipa` is the build the code is lifted from; any further ones are other builds of the same version, whose differences are
resolved at run time. The German build first is the tested order; building from one `.ipa` alone should work but has not been tested.
The script extracts the game into `~/megwork/app`, generates the lifter inputs into `~/megwork/data`, lifts the code into `~/megwork/gen`
and builds `~/megwork/build2/megrecomp-run`. The final compile is about 10 minutes on one core.

Run it in a window:

```sh
MEG_DISPLAY=1 sh tools/run.sh ~/megwork --language en --realtime
```

Without `MEG_DISPLAY=1` it runs headless under Xvfb; without `--realtime` it fast-forwards on a virtual clock (for tests).

## Building for Windows

The Windows program is cross-compiled on Linux after `rebuild.sh` has run:

```sh
sudo apt-get install g++-mingw-w64-x86-64-posix curl unzip
sh tools/build_windows.sh ~/megwork
```

This downloads SDL2 2.30.9, OpenAL Soft 1.24.3 and an LGPL FFmpeg 8.1 build, and writes `~/megwork/dist-win/`: `megrecomp-run.exe`, the
DLLs, licences, `run.bat` and a README. Copy `Payload\MEGalaxy.app` from the `.ipa` into its `game\` folder and start `run.bat`.
No game files are put in the package. MSVC builds have not been tried.

## Controls

| Action | Keyboard / mouse | Gamepad |
|---|---|---|
| Touch | Left mouse button | Right stick moves a cursor, A or RB touches |
| Tilt the device (move Jacob) | WASD or arrow keys | Left stick |
| Skip a story cutscene | Click, Esc, Enter or Space | A, B or Start |

The logo movie at startup cannot be skipped, as on the iPhone (`--skip-movies` allows it).

## Runner options

| Option | Effect |
|---|---|
| `--language en\|fr\|de\|it` | Language of all game text |
| `--realtime` | Run at real speed (interactive play); without it, time is virtual and runs as fast as possible |
| `--skip-movies` | Make every movie skippable |
| `--no-audio` | No sound |
| `--docs DIR` | Where saves and settings go (default `./docs`) |
| `--any-build` | Run a copy of the game that is not a known build |
| `--max-frames N` | Stop after N frames |
| `--dump-frames DIR --dump-every N --dump-max M` | Write frames as PPM images |
| `--inject "F:click:X,Y;…"` | Scripted input at given frames (also `down`, `move`, `up`, `keydown`, `keyup`, `lstick`, `rstick`, `padbtn`) |
| `--eval "F:statement"` | Run a game console (TorqueScript) statement at frame F, e.g. `cnvStartConversation("mej_porter");` |
| `--eh-selftest [caught\|cleanup\|uncaught]` | Test C++ exception handling and exit |
| `--trace-fn ADDR,…`, `--trace-all`, `--trace-after F`, `--trace-touch`, `--trace-fs`, `--trace-objc`, `--watch ADDR`, `--break-on TEXT` | Debugging |

Debug environment variables: `MEG_TRACE_EH=1` (exception unwinding), `MEG_OBJ_STATS=1` (object and memory counts at exit),
`MEG_GL_CHECK=1` (name the OpenGL call behind each GL error), `MEG_AQ_DUMP=DIR` (dump decoded music), `MEG_TRACE_UI=1` (UIKit layout).

## How it works

```
.ipa -> Mach-O (ARMv6) -> tools/gen_manifest.py -> function + import lists
                       -> lifter (lifter/main.cpp, Capstone) -> gen/lifted_NNN.cpp -> compiled with runtime/ + runner/ -> megrecomp-run
```

* **Lifter** (`lifter/`): decodes each ARM instruction from its encoding and emits equivalent C++, one C++ function per game function, with
  registers as locals and memory in a 4 GiB guest address space. Handles VFP, switch tables, `setjmp`, SjLj C++ exception landing pads, and
  several builds of the game at once (`--variant`).
* **Runner** (`runner/`): the program around the recompiled code — Mach-O loader, the high-level reimplementations of the imported
  libraries (`hle_*.cpp`, `*_backend.cpp`), cutscene player, nib loader, UIKit controls and compositor, input mapping.
* **Tests** (`tests/`): differential tests that run each recompiled function against the original ARM code in Unicorn
  (`difftest.py`), and checks of the audio and video decoders against FFmpeg. Most need the game files and a build.

## Repository layout

```
lifter/      ARM -> C++ lifter (megrecomp-lift)
runtime/     guest memory, CPU state and helpers shared by the generated code
runner/      the executable: loader, iPhone OS reimplementation, backends
tests/       differential and decoder tests
tools/       build, run and packaging scripts; gen_manifest.py; symbolize.py
docs/        development notes: STATUS.md (evidence log), LEADOFF.md (handoff notes), RECOMP_PLAN.md (original analysis)
```

## Legal

Mass Effect is a trademark of Electronic Arts Inc. This project is not affiliated with or endorsed by Electronic Arts or BioWare.
It contains no code, art, audio, text or data from the game; you need your own legally obtained copy to use it.

The project's own code is under the MIT licence ([`LICENSE`](LICENSE)). Third-party components are listed in
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).
