# LEADOFF: Mass Effect Galaxy (iOS) -> Windows PC static recompilation

> Development handoff notes, written to resume work between sessions. For building and running, start with the top-level README.md.

Resume guide for a fresh chat. Read this first, then `STATUS.md` (the full evidence log, with every verification and every correction) when you need detail.
`RECOMP_PLAN.md` is the *first* analysis and plan (written before the runtime existed); it is useful background but partly superseded: where it disagrees with this file or `STATUS.md`, they win.
**To resume:** attach/upload the `megrecomp/` folder and `Mass_Effect_Galaxy_1_1_ios_2_2_1.ipa`, then paste the "First message" at the bottom.

---

## 1. The project

Statically recompile the iOS game **Mass Effect Galaxy 1.1** (iPhone OS 2.2.1, ARMv6, 2009; engine = Torque Game Builder / iTorque 2D, game logic in compiled TorqueScript) into a
native **Windows PC** program, written in **C++**. The user chose *true static recompilation* (not an engine reimplementation). The user's own copy of the IPA is the input; no game
assets or generated code are to be distributed (ship tooling only).

Decisions made by the user (keep honoring them):
- **Target: Windows PC, C++.** Build with CMake. The Windows exe is **cross-built on Linux with MinGW-w64** (`tools/build_windows.sh`) and runs under Wine; not yet run on real Windows. MSVC/clang-cl untried.
- **Controls.** The game steers by tilting the device. Emulate the accelerometer: **WASD (and arrows) on keyboard, left analog stick on a gamepad**. Touch: **mouse, or right analog stick** (moves a pointer; A / right shoulder presses).
  (The 2009 phone has an accelerometer, not a gyroscope; the emulation is the same.)
- **English text** must be selectable. This IPA is the *German* build; `--language en` is implemented (section 6).
- Music works with FFmpeg as the decoder (the user ran it on Windows: "graphics, sound and controls work"). C++ exception unwinding works (2026-11-01). Windows build: cross-built, verified under Wine (2026-11-01) and **confirmed by the user on real Windows: graphics, sound and controls work** (2026-11-09). Cutscenes play (2026-11-09). User bug reports fixed (2026-11-11): Options screen crash, power-use crash, ME2 trailer. **Two game builds are supported** (German `com.ea.masseffectbvde`, English-region `com.ea.masseffectbven`, both v1.1). Movie audio interruption and engine alert dialogs added (2026-11-12); the user's conversation crash was not reproduced (all 25 conversations swept). Next: get the conversation-crash details from the user (section 7).

## 2. State of play (as of this file)

| | |
|---|---|
| Functions in the ARM binary (from debug info) | 10,454 |
| Lifted to C++ | **10,231** (97.9%). 221 are Thumb (all in EA's "More Games" module, deliberately skipped); 2 others use rare encodings |
| Differential tests (lifted code vs original ARM in Unicorn) | all passing at every run: 13,465/13,465 vectors (1,778 functions, full run); 2,248/2,248 (783 functions, latest random subset); VFP fuzz 38,775/38,775 (3,885 one-instruction functions; not re-run since the latest changes) |
| Boots | static initializers (225 run, 17 Thumb skipped) -> `main` -> `UIApplicationMain` -> `applicationDidFinishLaunching:` -> frame timer |
| Renders | title screen, menus, dialogs, loading screens, the first tutorial level, combat, death screen, the dialogue tutorial |
| Input | mouse -> touch (menus, dialogs, wheel); WASD/left stick -> emulated tilt (Jacob steered in all four directions); right stick -> pointer; touch hit-testing through the UIKit view tree |
| UIKit overlays | a layer compositor draws the game's CALayer UI (command wheel, loading ring, fades) over the GL frame |
| Audio | effects/voice (IMA4, ExtAudioFile + OpenAL) and **music** (14 AAC tracks via AudioFile + AudioQueue + FFmpeg; output verified sample-identical to the reference, loops seamlessly) |
| C++ exceptions | SjLj unwinding: throw/catch, cleanup + resume, rethrow, uncaught -> terminate, all through the game's own libstdc++ (`--eh-selftest`) |
| Windows | `tools/build_windows.sh` -> `dist-win/` (exe + SDL2/FFmpeg/OpenAL Soft DLLs + run.bat). Under Wine 9: demo session, music, saves, `--eh-selftest` all pass; title frames pixel-identical to native |
| Cutscenes | `runner/video_player.cpp`: FFmpeg (libavformat + libavcodec) decode, drawn over the game, soundtrack via OpenAL; story cutscenes skippable, the logo movie not (as on the device) |
| Builds | German (`…bvde`, the primary; code is lifted from it) and English-region (`…bven`) v1.1: one runner plays both (lifter `--variant`); unknown builds are refused at startup |
| UIKit screens | nib loading (`OptionsWindow.nib`), UISlider/UISwitch/UILabel (`ui_controls.cpp`); overlays drawn unsquashed (viewport fix) |
| Not working | real threads, PVRTC textures |

Imports: 395 stubs; **all implemented**.

## 3. Rebuild and run (verified from scratch in a clean directory; see section 9)

```
sh tools/rebuild.sh /path/to/Mass_Effect_Galaxy_1_1_ios_2_2_1.ipa  ~/megwork  /path/to/Mass_Effect_Galaxy_v1_1.ipa   # German IPA first (primary), then variant IPAs
sh tools/run.sh ~/megwork --language en --max-frames 2000 --dump-frames ~/megwork/frames --dump-every 250
sh tools/demo_session.sh ~/megwork                                                # scripted: logo movie (15 s) -> title -> NEW GAME -> YES -> intro movie (skipped by click) -> tutorial (add `steer` to also tilt)
sh tools/build_windows.sh ~/megwork                                               # after rebuild.sh (variants included automatically): MinGW cross build -> ~/megwork/dist-win (takes ~8 min; run detached)
```
- Windows build needs `g++-mingw-w64-x86-64-posix` (and optionally `wine64` for a smoke test: the package installs only `/usr/lib/wine/wine64`, use it directly, e.g. `/usr/lib/wine/wine64 megrecomp-run.exe ...` under `xvfb-run -a`).
  The script downloads pinned dependencies into `<workdir>/windeps`: SDL2 2.30.9 (MinGW devel), OpenAL Soft 1.24.3, FFmpeg n8.1 LGPL shared (BtbN's rolling `latest` tag; if that file name 404s, look for the current `ffmpeg-n8.x-latest-win64-lgpl-shared-*.zip`).
- **Environment limits that bit me:** the final compile is **~6 minutes on one core** (38 generated shards, ~50 MB of C++), and the tool/sandbox caps a single command at **300 s**.
  Run the rebuild detached: `setsid nohup sh tools/rebuild.sh IPA WORK > WORK.log 2>&1 < /dev/null &` and poll the log for `REBUILD DONE` (plain `nohup ... &` was killed when the call ended; `setsid` fixes it).
- The output folder **does not keep the executable bit**: always invoke scripts as `sh tools/NAME.sh`.
- `/bin/sh` has no brace expansion and no `time`; use `date +%s` for timing.
- Only touch `rt.h` (or anything it includes) when you must: it is included by all 38 shards, so editing it can mean a full 6-minute rebuild. Runner-only edits (`runner/*.cpp`) rebuild in seconds.
- Headless runs use `xvfb-run` + Mesa software GL; with a display set `MEG_DISPLAY=1` for `tools/run.sh`. Runs are **not deterministic**: Torque takes time from the real clock (`mach_absolute_time`), so enemy timing varies.
- Pip packages for the tests: `capstone unicorn numpy pillow av` (PyAV bundles FFmpeg and is the reference decoder for audio checks).
- Build dependency: `libavformat-dev libavcodec-dev libavutil-dev` (FFmpeg; `rebuild.sh` installs them). Without them the build warns, music is silent and cutscenes complete instantly.
- `--inject` frame numbers are **timer firings**, not presented frames. The game presents nothing while a movie plays, and the intro's start time drifts by ~1 s between runs (real-clock fade), so scripted clicks near a movie must tolerate that (see `tools/demo_session.sh`).
- **Upload the folder as a zip that keeps its subdirectories** (runner/, lifter/, runtime/, tests/, tools/, data/). One handoff arrived flattened and missing files.

## 4. Architecture

```
IPA -> Mach-O (ARMv6) -> lifter (lifter/main.cpp, C++/Capstone) -> gen/lifted_NNN.cpp (38 shards) -> object library `lifted`
                                                                      |-> megrecomp-run      (the game; links runner/ + runtime/)
                                                                      |-> megrecomp-difftest (tests/harness.cpp; vs Unicorn via tests/difftest.py)
```
- **Guest model:** one 4 GiB host reservation, guest address A at `g_mem + A` (`runtime/`). Each lifted function is `void fn_XXXXXXXX(Cpu*)`; registers are C locals synced to `Cpu` around calls (`SAVE()/LOADALL()`);
  flags are locals; VFP registers live in `Cpu` (`s[32]`/`d[16]`). Indirect calls look up `g_fn_table`; imports go through `call_import` hooks into the **HLE** (host reimplementations, `runner/`).
- **Runner layout (`runner/`):** `loader.cpp` (maps the image, binds imports/relocations, language overlay), `hle_libc.cpp` (libc, stdio on host files, printf, math, pthread stubs), `hle_objc.cpp`
  (Objective-C runtime: game classes, `objc_msgSend*`, `UIApplicationMain`, layer/view dumps), `hle_uikit.cpp` (host UIKit/Foundation: views, layers, animations, timers + virtual-time loop, NSString/Array/Dictionary...),
  `hle_cf.cpp`, `input.cpp` (mouse/keys/gamepad -> touches + accelerometer, hit-testing), `gl_backend.cpp` (GLES1 -> desktop GL, EAGL, **UIKit compositor**), `al_backend.cpp` (OpenAL Soft), `zlib_backend.cpp`,
  `coreaudio_backend.cpp` + `caf.h` (ExtAudioFile, AudioFile, AudioQueue; CAF incl. kuki/pakt, IMA4), `audio_decoder.h` + `audio_decoder_ffmpeg.cpp` (AAC via FFmpeg), `hle_unwind.cpp` (SjLj C++ exception unwinder), `video_player.cpp` (cutscenes), `nib_loader.cpp` (compiled nibs), `ui_controls.cpp` (UIControl/UISlider/UISwitch/UILabel + text via stb_truetype/Liberation Sans), `platform_win.cpp` (Windows fault handler), `uikit_geom.h` (shared affine geometry), `main.cpp` (CLI, crash handler, tracers).
- **Lifter inputs (`<workdir>/data/`, generated, never committed):** `tools/gen_manifest.py` reads them from the user's own MEGalaxy binary at build time (`tools/rebuild.sh` step 5): `function_manifest.csv` (addr, size, thumb, category, source file, symbol, demangled; from the binary's STABS debug info) and `imports.csv` (stub address -> symbol). Verified identical, on every column the lifter reads, to the hand-made files used until 2026-12-06, for both supported builds. `lift_report.csv` is written by the lifter into `gen/`.
  `objc_surface.json` (classes/selectors the game uses), `lift_report.csv` (snapshot of the lifter's per-function result).
- **Lifter rules worth knowing:** hand-decodes ARM encodings (Capstone only for comments); literal pools folded to constants; switch tables recovered (`addls pc,pc,rN,lsl#2` + cmp bound); `mov lr,pc; ldr pc/bx` = indirect call;
  calls to known **no-return** callees (`abort`, `_Unwind_SjLj_Resume`, `__throw_*`, and the statically linked `__cxa_throw`/`__cxa_rethrow`/`__cxa_call_unexpected`...) end a block (the bytes after them are literal pools); **`bl _setjmp` is lifted inline** as a host `setjmp`; **`bl __Unwind_SjLj_Register` arms a landing-pad receiver** (host `setjmp` keyed by the frame context; on return restores fp/sp from `jbuf` and jumps to the resume label, which the lifter finds from the prologue and lifts as an extra entry)
  (it returns twice) with callee-saved registers restored on the second return; every function starts with a `CallTrace` guard (one branch when tracing is off).

## 5. Hard-won facts (each cost real time; do not re-learn them)

**ABI / data layouts of this SDK**
- Apple ARM calling convention: args in r0-r3 then stack; **floats and doubles travel in core registers** (softfp), VFP only computes. 64-bit args are NOT 8-byte aligned (verified for an `NSTimeInterval` in r2:r3; the `printf` varargs double case is assumed, unverified).
- Structs > 4 bytes are returned through a hidden pointer: `objc_msgSend_stret` = r0 out, r1 self, r2 _cmd, r3 arg0. By-value structs are consecutive words (r1..r3, then the stack).
- The generic property setter stores **16 words for every by-value struct** (2 regs + 14 stack words), so the stored length says nothing about type: `UIView.transform` = `CGAffineTransform` (6), `CALayer.transform` = `CATransform3D` (16). Reading a CGAffineTransform as a 16-word matrix produced a degenerate matrix and a wrongly placed wheel for a whole session.
- Getters that return structs must be struct getters (identity default for transforms), not the generic one-word getter, or the game's `rotateByAngle:` starts from garbage.
- **`struct dirent` and `struct stat` use the 64-bit-inode layouts** (`d_name` at offset 21; `st_mode` at 4, `st_size` at 60). The game scans its bundle with them; wrong offsets silently garble every filename.
- iOS `isalpha()`/`isdigit()`... are **inline macros reading `_DefaultRuneLocale`** (`__runetype[256]` at +52, `__maplower` +1076, `__mapupper` +2100). A zero table made TinyXML see no letters, so the config XML never loaded and the game fell back to 800x600 and a non-existent start level.
- C++ exceptions are **SjLj** (`__Unwind_SjLj_Register/Unregister` around every function with cleanups; ~300k registrations in the 5,500-frame demo session). The unwinder is `runner/hle_unwind.cpp`, a port of libgcc's `unwind-sjlj.c`; the personality routine and `__cxa_*` are the game's own (guest) libstdc++. `MEG_TRACE_EH=1` logs every raise, personality call and install.
- `getcwd(NULL, 0)` must allocate. cwd is `/app` (= the bundle); `/docs` = saves; relative paths resolve against `/app`.
- GLES1-only capabilities (`GL_POINT_SIZE_ARRAY_OES` 0x8B9C ...) raise `GL_INVALID_ENUM` on desktop GL, which the engine treats as fatal: treat them as absent. The game renders into a **480x480** buffer rotated for landscape; only the region of its `glViewport` (480x320) is the screen.
- The game's guest-visible allocation area (`gdata`, 2 MB) never frees: never allocate per event/frame there.

**UIKit semantics the game depends on**
- The app delegate comes from `MainWindow.nib` (TGBAppDelegate + UIWindow, `delegate.window` outlet); `UIApplicationMain` gets nil/nil. `OptionsWindow.nib` is the options panel (3 `BioSlider`s).
- `-layoutSubviews` must run when a view first appears in a window (the game creates its GL framebuffer there); a layer's size comes from its owning view.
- Frames are driven by a one-shot `NSTimer` (~4 ms) rescheduled every frame; time is virtual (fast-forward) unless `--realtime`. Nested run-loop slices must not deliver queued events (a movie "finished" notification delivered early crashed init).
- **Tilt:** `createAccelMoveEvent` posts an input event only for an axis whose value *changed*; `MEJ_PlayerCharacter` calibrates its neutral from the first event after a level loads. A perfectly constant emulated reading never calibrates, so the emulator adds ~+-0.002 g of noise. Calibrated mapping (landscape, home button right): screen-up = device +x, screen-right = device -y.
- Language: the binary hard-codes `strings_de-de.tlk`; `talktables.hERF` holds fr/de/en/it/es + 1 more under *hashes* of names, index sorted by hash (binary-searched). `--language` exchanges the (size, offset) payloads in an overlay copy, never the hashes.
- Script messages like `Unable to find function initDisplayDeviceInfo` / `enableJoystick` / `DefaultCursor is not a valid cursor` also occur on a device (the names exist nowhere in the shipped game). `bioEvent_StartMainMenuStream` triggers the AAC main-menu music.

## 6. Debugging toolkit (all runner options)

`--max-frames N` `--realtime` `--language en|fr|it|de` `--overlay DIR` `--no-gl` `--no-audio` `--no-ui` `--continue` (missing imports return 0 and are listed)
`--dump-frames DIR --dump-every N --dump-max M` (PPM, 480x320, UIKit overlays included) `--dump-layers` (view + layer trees at exit) `--ui-reveal F` (un-hide and raise window views at frame F)
`--inject "F:click:X,Y;F:down|move|up:X,Y;F:keydown|keyup:K;F:lstick|rstick:X,Y;F:padbtn:down|up"` (frame-timed synthetic SDL events; X,Y in 480x320 screen coords) `--move "F:mx,my"` `--tilt "F:x,y,z"` `--tilt-model deg=,swap=,sx=,sy=` `--trace-touch`
`--trace-fn ADDR[,ADDR]` (call trace with args, stack args and returns inside those functions) `--trace-all` `--trace-limit N` `--trace-after FRAME` `--break-on "text"` (stack when the game prints) `--watch ADDR` `--peek ADDR` `--trace-fs` `--trace-objc` `--trace`
Pipe traces/crash stacks through `python3 tools/symbolize.py <workdir>/data/function_manifest.csv` to get original C++/ObjC names. Typical loop: find the function in `data/function_manifest.csv`, `--trace-fn <addr> --trace-after N`, read the shallow calls and return values.
Known coordinates (screen 480x320): NEW GAME (352,208), dialog YES (150,242), tutorial "Continue" (95,30).
Video test: `tests/video_check.py` (dumped `movie_*.ppm` frames vs a PyAV decode, bit-exact).
Audio tests: `tests/caf_packets.py` (packet table vs FFmpeg), `tests/aac_test.py` (decode vs PyAV), `tests/aq_dump_check.py` (with `MEG_AQ_DUMP=dir`: what the queue really output vs the reference).
EH tests: `tests/sjlj_pads_check.py` (independent check of every landing pad the lifter found), runner `--eh-selftest [caught|cleanup|uncaught]`.
Tests: `tests/difftest.py` (needs `megrecomp-difftest`; `--only ADDR`, `--limit N`, `--vectors N`), `tests/fuzz_vfp.py` (generates a one-VFP-instruction-per-function corpus; lift and build it with its own `MEGRECOMP_GEN_DIR`, run difftest with `--aligned`), `tests/caf_test.py` (IMA4 vs FFmpeg).
`tools/symbolize.py` maps `fn_XXXXXXXX` names in crash stacks back to the game's symbols; `tools/gen_manifest.py` makes the lifter inputs.

## 7. Music: DONE (2026-10-26) - and what comes next

Details and evidence: STATUS.md, "Music". In short: the game's own streaming code runs end to end (prime 3 buffers, refill per consumed buffer, loop, stop/dispose on scene change);
packet tables, decode and the queue's actual output were checked sample for sample against FFmpeg. Buffer completion follows OpenAL with `--realtime`, the virtual clock otherwise.
Open ends: nothing has been *heard* yet (headless); FFmpeg is linked, not loaded dynamically; the cutscenes will reuse FFmpeg (add libavformat for MP4 + H.264; the videos are Constrained Baseline 480x320).

Windows build: DONE as a MinGW cross build (2026-11-01), see STATUS.md "Windows build".
C++ exceptions: DONE (2026-11-01), see STATUS.md "C++ exceptions". MSVC note (only if an MSVC build is ever wanted): the landing-pad receiver relies on host `setjmp`/`longjmp`
across lifted frames; MSVC's `longjmp` runs C++ destructors of skipped frames (fine), but check that `/EHsc` does not reject the inline `setjmp` in lifted functions with destructors (`CallTrace`).

**Next, in rough priority**
1. **The user's conversation crash** (not reproduced; ask which conversation, what was tapped, the console's last lines). Test tool: `--eval '4300:cnvStartConversation("mej_porter");'` (names: game/data/2DA/Conversations.GDA).
2. **User feedback on the 2026-11-11/12 packages** (Options screen, powers, the corrected command-wheel drawing, the English build). The German and English builds have different title layouts (German: buttons in a right-hand column; English: a row along the bottom); `tools/demo_session.sh` uses the German layout.
2. **Real threads** (`pthread_create` currently returns EAGAIN), **PVRTC** textures (a warning prints if one is uploaded).
3. More of the game: only the title, menus, first room, death screen and dialogue tutorial have been seen. Untested: options screen (`BioSlider` hit-testing), conversations/`ResponseSensor`, save/load beyond "Game Saved", galaxy map, the rest of the levels, `--realtime` interactive play, real gamepad hardware, multi-touch.
4. UIKit gaps (not modelled): 3D perspective, `sublayerTransform`, `cornerRadius`, shadows, `backgroundColor`, `CATextLayer`; animations are instant (no Core Animation); text widths are estimated at 0.5 em per character (no text renderer).
5. Packaging: the program should read the user's IPA/extracted assets itself and never ship them.

## 8. Verified vs unverified (be honest in the next session)

Verified by observation: menus/dialogs respond to clicks; Jacob moves in all four directions with emulated tilt; combat, level clear, "Game Saved", and the next scene run; the wheel renders on the right edge and a click on it reaches the wheel view; `--language en|fr` show the right menu text.
Verified by tests: lifted code == original ARM on every closed function sampled (integer + VFP, incl. NaN/inf/denormal inputs); IMA4 decoder == FFmpeg on all 110 assets.
Not verified: exact wheel placement vs a real device (no reference frame); that `printf` varargs doubles are unaligned; anything on a physical keyboard/mouse/gamepad or a real display (all input tests used synthetic SDL events in a headless container); Windows; Italian text content (it runs but was not read).
Previously wrong and corrected (so you know where mistakes happened): I once misread a death screen as the dialogue scene; I once blamed video code for an *audio* init message; I once showed a wheel in the wrong place (transform type bug, section 5). When a result "looks plausible", find a reference or a hand calculation.

## 9. How this file was checked
`tools/rebuild.sh` was run from scratch in an empty directory using only this folder and the IPA (the earlier container state had been reset, so nothing was cached): it extracted the game, built Capstone and the lifter, lifted **10,454 functions -> 10,223 OK / 231 unsupported** (same as every earlier run) and built the runner in **359 s** on one core. `tools/demo_session.sh` then ran 5,500 frames cleanly and the frames showed the title screen, the loading transition and the tutorial level. Details and what was *not* re-checked (differential tests, Windows, real hardware) are in `STATUS.md`, section "Handoff verification".

---

## First message to paste into the new chat

> We're continuing the Mass Effect Galaxy (iOS) -> Windows PC static recompilation in C++. I've attached the `megrecomp/` folder (zipped with its subfolders) and the IPA. Please read `LEADOFF.md` and `STATUS.md`, rebuild with `sh tools/rebuild.sh <ipa> <workdir>` (run it detached with `setsid nohup`; the compile takes ~6 min and commands are capped at 300 s), confirm the title screen renders and the music queue starts with `tools/demo_session.sh`, confirm `--eh-selftest` passes (run the binary directly; see STATUS.md), then ask me how the latest package plays (section 7). To lift with the second build: `sh tools/rebuild.sh <German ipa> <workdir> <English ipa>`. The Windows package is built with `sh tools/build_windows.sh <workdir>`. Keep verifying against references, and correct me if anything in the notes turns out to be wrong.
