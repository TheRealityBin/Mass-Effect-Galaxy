# Status: the recompiled game is playable through its first room (mouse + emulated tilt)

## Lift coverage (data/lift_report.csv)
| | Functions | |
|---|---:|---|
| Lifted | **10,223 / 10,454** | 97.8% |
| Thumb (not lifted) | 221 | **All in EA's "More Games" module** (`EAGLView.m`, `MoreGames_*`, `Core_*`), 31 KB total. Not needed for the game proper; plan is to stub it |
| Other | 10 | Rare encodings (`ldrd`/`strd`, `ldrht`, `mrs`, `blx imm`, ...) and 4 "falls off function end" cases |

No-return calls (`__Unwind_SjLj_Resume`, `abort`, `__throw_*`, ...) are followed by literal-pool data, which the decoder used to read as code.
The lifter now takes `--imports data/imports.csv` and stops decoding after calls to known no-return callees. This fixed 42 functions and unblocked boot.

## Differential test results (original ARM code in Unicorn/ARM1176 vs lifted C++)
| Corpus | Functions | Vectors | Result |
|---|---:|---:|---|
| Real game functions (closed: no imports, no indirect calls), re-run after the no-return change | 1,772 | 10,125 | **all match** |
| ...of which use VFP | 113 | | included above |
| VFP fuzz: one instruction per function, random NZCV, all 25 form families | 3,885 | 38,775 | **all match** |

Compared after each run: r0-r12, sp, lr, CRC of scratch heap / stack / entire `__DATA`, s0-s31, FPSCR NZCV.
VFP inputs include signaling/quiet NaN, +-inf, +-0, denormals, FLT_MAX and int-conversion edge values.

### Honest limits
- Only 113 of 2,270 VFP-using game functions are "closed", so most real VFP code is covered by the fuzzer, not by real-function tests.
- Not modelled: FPSCR rounding mode / flush-to-zero / short-vector LEN / exception flags (game assumed to use the defaults).
- `FSTMX`/`FLDMX` format word is not written (implementation-defined; the game never reads it).
- ~2,000 lifted functions are untested because they call imports or make indirect calls. The indirect-call path (about 7,500 sites) has
  not been exercised yet; that needs the runtime milestone.
- Reference emulator must run with SCTLR.U=1 (iPhone's unaligned-access mode); Unicorn defaults to legacy ARMv5 behavior.

## Reproduce
```
cmake -S . -B build -G Ninja -DCAPSTONE_ROOT=<capstone dir>            # or omit to auto-download Capstone 5.0.3
cmake --build build --target megrecomp-lift
build/megrecomp-lift --macho MEGalaxy --manifest data/function_manifest.csv --out gen
cmake -S . -B build2 -G Ninja -DCAPSTONE_ROOT=... -DMEGRECOMP_GEN_DIR=$PWD/gen && cmake --build build2 --target megrecomp-difftest
python3 tests/difftest.py --macho MEGalaxy --report gen/lift_report.csv --harness build2/megrecomp-difftest --vectors 8

# VFP fuzz
python3 tests/fuzz_vfp.py --out fz --count 4000
build/megrecomp-lift --macho fz/fuzz.macho --manifest fz/manifest.csv --out fz/gen
# build a second harness with -DMEGRECOMP_GEN_DIR=$PWD/fz/gen, then:
python3 tests/difftest.py --macho fz/fuzz.macho --report fz/gen/lift_report.csv --harness <fz harness> --aligned
```
Requires `pip install unicorn numpy capstone`. Generated code is ~50 MB; the full harness takes ~4.5 min to compile on one core.


---

# Runtime milestone: boot to `UIApplicationMain`  (`megrecomp-run`)

```
build2/megrecomp-run --macho MEGalaxy --report gen/lift_report.csv --root <Payload/MEGalaxy.app>   [--trace] [--continue]
```
Strict mode (no stubbed return values) **runs clean to `UIApplicationMain`**: image loaded at its preferred base, 395 import stubs and
419 pointer slots bound, 428 relocations applied, **225 of 242 static initializers run** (17 skipped: Thumb "More Games" code), then `main()`.
~1,800 import calls are serviced by host code, and the game's own code produces real output (`MemManager: Initializing...`, and Torque's
command-line handling echoing `0 : /app/MEGalaxy`). 476 distinct imports are bound; 45 are exercised so far.

## What was built
- `runner/loader.cpp`: maps segments, binds stubs / lazy+non-lazy pointer slots / external relocations to fake thunk addresses (functions)
  or guest data blocks (data symbols and ObjC class objects), finds `_main` and the initializer list.
- `runner/hle_libc.cpp`: guest heap, string/memory, printf family (Apple ARM varargs layout), stdio on host files, `std::filesystem`
  directory/stat, time/mach, pthread (single-threaded stubs), math, wide-char (C locale), libgcc soft-float helpers.
- `runner/hle_objc.cpp`: `objc_msgSend` dispatcher (class -> selector -> host method, superclass walk, loud "UNIMPLEMENTED" report),
  NSObject/NSString/UIDevice basics, CoreFoundation path/URL/string functions for the bundle path.
- Hooks in `rt.h`: `g_import_hook` / `g_indirect_hook`, so the difftest harness keeps its strict behaviour.
- CMake builds the lifted code once as an object library shared by `megrecomp-difftest` and `megrecomp-run`; the lifter writes files only
  when content changes, so small lifter edits rebuild only the shards that changed (about 100 s instead of 280 s).

## Findings that change the plan
1. **The app delegate comes from `MainWindow.nib`**, not from `UIApplicationMain`'s arguments (the game passes nil for both).
   The nib is a 1.3 KB keyed archive that creates a `TGBAppDelegate` (game-defined class), a 320x480 `UIWindow`, and two outlet
   connections (`UIApplication.delegate`, `delegate.window`). No general nib loader is needed: our `UIApplicationMain` can do this directly.
2. `OptionsWindow.nib` is a small settings panel (Background music / Sound effects / Master volume sliders, custom class `BioSlider`). Replace with a native UI.
3. Only 45 distinct imports were exercised through boot, and the ObjC surface touched so far is tiny (alloc/init, `currentDevice`,
   `systemVersion`). The large UIKit/CoreAnimation surface starts after the delegate runs.
4. The 395 local relocations are the lazy-pointer slots (one per stub). They are no-ops because the image loads at its preferred base.

## Known gaps / honest caveats
- **C++ exceptions are not implemented.** `__Unwind_SjLj_Register/Unregister` are counted no-ops (412 frames registered at boot);
  `__Unwind_SjLj_Resume/RaiseException` abort with a clear message. The first thrown exception or cleanup-resume will stop the game.
- Reaching `UIApplicationMain` means static init and `main`'s pre-UI code ran. Nothing has rendered, played audio, or run the app delegate yet.
- The HLE layer is host code, not differentially tested against real iOS behaviour. Unverified assumption: doubles in `printf` varargs are not 8-byte aligned (Apple ARM ABI).
- `pthread` is single-threaded stubs; `pthread_create` returns EAGAIN. If the game needs real threads (audio streaming, loading), this must change.
- 17 Thumb static initializers (EA "More Games") are skipped.


---

# Milestone: the title screen renders  (docs/title_screen.png)

The recompiled game boots, runs its whole TorqueScript startup, loads the German-build title level, and presents a correct **480x320** frame
(logo, characters, "NEUES SPIEL / FORTFAHREN / EXTRAS") through the GL backend, verified under Xvfb + Mesa software GL.
1,500 frames run in ~9 s of wall time with no missing imports.

```
xvfb-run -a megrecomp-run --macho MEGalaxy --report gen/lift_report.csv --root Payload/MEGalaxy.app --max-frames 1500 --dump-frames frames --dump-every 250
```

## New backends (runner/)
| File | What it does |
|---|---|
| `gl_backend.cpp` | All 68 GLES1 calls -> desktop GL compat on SDL2; EAGL (`renderbufferStorage:fromDrawable:`, `presentRenderbuffer:`); presents the game's viewport; `--dump-frames` |
| `al_backend.cpp` | 34 OpenAL calls -> OpenAL Soft, loaded at run time; auto-selects the null backend when no audio device exists |
| `zlib_backend.cpp` | 12 zlib calls with the 32-bit `z_stream` marshalled to the host's |
| `coreaudio_backend.cpp` + `caf.h` | `ExtAudioFile*`: CAF parser + IMA4 decoder. **Bit-exact with FFmpeg on all 110 IMA4 assets** (`tests/caf_test.py`) |
| `hle_cf.cpp` | remaining CoreFoundation string/URL/bundle functions; HTTP streams fail to open (the servers are gone) |
| `hle_uikit.cpp` (extended) | view/layer hierarchy, layout pass, NSDictionary, NSString/NSData, UIColor/UIFont, NSTimer + virtual-time loop, notifications, animations |

## Bugs found by looking at data (all in my runtime, not the recompiled code)
1. `struct dirent` and `struct stat` use the iOS 64-bit-inode layouts (name at +21, size at +60).
2. `getcwd(NULL)` must allocate; relative paths resolve against `/app`.
3. ES-only GL capabilities (`GL_POINT_SIZE_ARRAY_OES`) made desktop GL raise `GL_INVALID_ENUM`.
4. **`_DefaultRuneLocale` was a zero table.** iOS `isalpha()` & co. are inline macros reading it, so TinyXML treated `<TorqueGameConfiguration>` as an
   unknown node, the config XML never loaded, and the game fell back to 800x600 and a non-existent default level. Populating the table fixed all of it.
5. UIKit semantics: `-layoutSubviews` must run when a view first appears (the game creates its framebuffer there); a layer's size comes from its view.
6. IMA4 predictor state must carry across packets (header holds only the top 9 bits).
7. `setjmp` must be lifted inline (it returns twice); `longjmp` is a host `longjmp`.

## Debugging tools
`--trace-fn ADDR[,ADDR]` / `--trace-all` (calls with args and returns, symbolized by `tools/symbolize.py`), `--break-on TEXT` (stack when the game prints),
`--watch ADDR`, `--peek ADDR`, `--trace-fs`, `--trace-objc`, `--trace` (every import), `--dump-frames DIR`, `--max-frames N`, `--no-gl`, `--no-audio`.

## Known gaps
- **No AAC decoder**: the 14 `MUS_*` tracks (all menu/combat music) are CAF/AAC; `AudioFileOpenURL` fails with a log line and the game continues silently. `AudioQueue*` is unimplemented.
- **Cutscenes are skipped** (the movie player completes instantly); no H.264 playback.
- **Text widths are estimated** (0.5 em/char); UI animations complete instantly; no accelerometer data; no touch input yet.
- **C++ exception unwinding is unimplemented** (SjLj raise/resume abort with a stack).
- `pthread_create` returns EAGAIN (single-threaded); PVRTC textures are not decoded (a warning is logged if used).
- Language: this IPA is the German build (`CFBundleLocalizations: ['de']`, loads `strings_de-de.tlk`), so German is the default. Use `--language en|fr|it|de` (see below).
- Windows: SDL2/zlib/OpenAL fallbacks exist in CMake but only the Linux system-package path has been exercised.
- The differential tests were last run after the `setjmp` change (8,401/8,401); not re-run after the call-trace guard was added to every function.


## Language selection: `--language en|fr|it|de`  (docs/title_screen_en.png)
The game asks for translation tables by the **hash of a file name**, and this build only knows the German name. `game/data/erf/talktables.hERF` holds
11 entries `{hash, size, offset}` (sorted by hash; the game binary-searches them): French, German, English, Italian, Spanish and one more. `--language X`
writes an **overlay copy** of that index (under `<docs>/overlay/`) in which the requested language's `(size, offset)` is exchanged with the German entry's,
leaving every hash in place. No game code or original file is modified; `--overlay DIR` makes any directory shadow the bundle's files.
Verified by rendering the title screen: default and `de` are pixel-identical to the reference; `en` shows NEW GAME / CONTINUE / EXTRAS;
`fr` shows NOUVELLE PARTIE / CONTINUER / SUPPLEMENTS; `it` runs and differs. Spanish has no marker phrase in my detector, so it is not offered yet.
My first attempt swapped the *hashes*, which broke the binary search and crashed the table fetch; exchanging payloads is the correct approach.
Not checked: whether text baked into *images* (as opposed to the translation tables) or the 332 KB `conversations.hERF` also needs switching.


---

# Input: mouse/touch, emulated accelerometer, keyboard and gamepad  (runner/input.cpp)
`docs/gameplay_combat.png`, `docs/gameplay_dialogue.png`. A scripted run (`--inject` clicks + `--move`) goes: title -> NEW GAME -> YES -> loading ->
tutorial level -> dismiss the tutorial -> steer Jacob with emulated tilt while he auto-fires -> room cleared -> "Game Saved. Loading..." -> dialogue tutorial.

| Control | Emulates | Notes |
|---|---|---|
| Mouse, left button | a single touch: Began / Moved / Ended, `tapCount` for double clicks | delivered to the OpenGL view from the run loop, like UIKit |
| **W A S D / arrow keys** | tilt (accelerometer) | screen-right/up in -1..1 |
| **Gamepad left stick** | tilt | dead zone 0.15, rescaled |
| **Gamepad right stick** | a virtual pointer (600 px/s); **A or right shoulder** presses it | starts at the window centre |
| Esc | quit | |

The device is an iPhone OS 2.2.1 phone: it has an **accelerometer, not a gyroscope**; the emulation is the same either way (a synthetic gravity vector).

## What the game actually does with tilt (found by tracing, not assumed)
- `-[iPhoneOGLVideo accelerometer:didAccelerate:]` -> `createAccelMoveEvent(double*)` (iPhoneInput.mm) posts a 24-byte Torque `InputEvent` (joystick device 3,
  axis objInst 0/1/2, action = move) **only for an axis whose value changed since the previous sample**.
- `MEJ_PlayerCharacter` binds `joystick0` x/y/z axes on `moveMap` and **calibrates its neutral posture from the first event after the level loads**
  (`$bAxisXNeedsCalibrated`), with per-creature dead zones and sensitivity. Real sensors are never perfectly still, so events flow constantly; a perfectly constant
  emulated reading never triggers calibration. The emulator therefore adds ~+-0.002 g of deterministic noise. (My first test failed for exactly this reason.)
- Axis mapping, calibrated against the running game: landscape with the home button on the right, so **screen-up = device +x, screen-right = device -y**
  (`TiltModel` in input.cpp; `--tilt-model deg=,swap=,sx=,sy=` for experiments). Before fixing the horizontal sign, "left" moved Jacob right.
- The scripts also bind the keyboard to `moveUp/Down/Left/Right`, so a digital keyboard path exists in the game itself; I use the accelerometer path because it keeps analog magnitude for sticks.

## Verification status
- **Verified in the running game:** mouse clicks drive menus and dialogs; tilt steers Jacob in all four directions (after the sign fix); combat, level completion, save and the next scene run.
- **Verified at the input-state level (real SDL events, logged values):** WASD, arrow keys, left-stick dead zone/scaling, right-stick pointer speed, pad button press/release.
- **NOT verified:** a physical gamepad (only synthetic SDL controller events were used), `SDL_CONTROLLERDEVICEADDED` hot-plug, a real keyboard/mouse on a real display
  (the container is headless; events were pushed with `SDL_PushEvent`), and `--realtime` pacing with a human at the keyboard.
- Not implemented: multi-touch, hit-testing of UIKit overlay views (all touches go to the GL view; the command wheel and other UIKit overlays will need this),
  and user-facing tuning (sensitivity, axis inversion, a recalibrate key) beyond the `--tilt-model` experiment flag.

## New debugging options
`--inject "F:click:X,Y;F:down|move|up:X,Y;F:keydown|keyup:K;F:lstick|rstick:X,Y;F:padbtn:down|up"` (frame-timed synthetic input; X,Y in 480x320 screen coordinates),
`--move "F:mx,my"`, `--tilt "F:x,y,z"`, `--realtime`, `--trace-touch`, `--trace-after N` (start call tracing at timer firing N; the tracer now also prints the first two stack arguments).
Also: `--language`, `--overlay`.

## Other fixes this round
CoreAnimation layer API (`addAnimation:forKey:` etc.), `host_page_size`/`host_statistics` (the level-load memory check), `NSLog`, `NSTemporaryDirectory`, `strftime`, `putwc`,
`inet_*`. Only **16 of 395 imports remain unimplemented**: 8 `AudioQueue*` (music) and 8 `_Unwind_*` helpers (C++ exceptions).


---

# UIKit compositor (runner/gl_backend.cpp)  -  `docs/ui_wheel_revealed.png`
The game builds part of its UI from UIViews and `CALayer`s (the command wheel: a 640x640 rotating ring carrying ~8 icon groups whose images are sprite strips;
the loading ring; the fade overlay). A device composites those over the OpenGL view; we have no Core Animation, so after the game finishes each GL frame the runner
draws the visible layer tree into the same framebuffer (immediate-mode textured quads, so it needs no shader support). `--no-ui` turns it off; `--dump-layers` prints the
view and layer trees; `--ui-reveal F` (debug) un-hides every window subview at timer firing F so the output can be inspected without reaching a particular game state.

- Geometry follows UIKit: view = `center + transform*(p - size/2)`, layer = `position + transform*(p - anchor*size)`, sublayers live in the parent's *bounds* space.
- Everything is mapped into the GL view's buffer space by **inverting the GL view's own transform**, so overlays line up however the game rotated the scene for landscape.
- `masksToBounds` is honoured by clipping each quad against its ancestors' rotated rectangles (the buffer has no stencil), with UVs interpolated; this is what makes the
  sprite-strip icons show one frame instead of the whole strip.
- Bugs found on the way: `[view transform]` is a struct return and my generic getter returned one word, so the game's `rotateByAngle:` started from uninitialised memory;
  `[view bounds]` returned the frame (with its origin). Both now have proper getters (identity default; bounds = (0,0,w,h)).

## Verified / not verified  (CORRECTED)
**Correction:** the first version of this section, and the first `ui_wheel_revealed.png`, were wrong. The compositor shared a geometry helper that guessed a matrix's type from
how many words were stored; the generic property setter always stores 16 words, so a view's 6-float `CGAffineTransform` was read as a 16-float `CATransform3D`, producing a
degenerate matrix. The wheel then appeared along the bottom of the screen and I called it "coherent" without a reference. After the fix it is a radial menu on the **right edge**,
which fits a landscape-right layout. The type now comes from context (views: 2D affine; layers: 3D transform) in `uikit_geom.h`.
- Verified: A/B against `--no-ui` shows the compositor changes only the loading-transition frames (the game's fade overlay); the revealed wheel renders on the right edge with each
  icon showing one frame of its sprite strip (the clipping works); the mapping of a click through the GL view's rotation to window space was checked against a hand calculation
  ((352,368) in GL-view space -> (112,352) in window space).
- NOT verified against a device: exact wheel placement/orientation (no reference frame), or the wheel appearing through the game's own logic (only force-revealed).
- Animation is instant, so rotations and fades show only end states. Not modelled: 3D perspective, `sublayerTransform`, `cornerRadius`, shadows, `backgroundColor`, `CATextLayer`.
- Z-order is respected: only views *above* the opaque GL view are composited (a view below it would be hidden on a device).

## Regression check
Differential tests re-run after the call-trace guard and runtime changes: **2,248/2,248 vectors, 783 functions** (random 900 of the 2,000 testable functions, 3 vectors each).
The VFP fuzz suite was not re-run this round.


---

# Touch hit-testing and the responder chain  (runner/input.cpp)
Touches are now delivered by UIKit's rules instead of always going to the OpenGL view:
- At touch-down the click is mapped to **window space** (through the GL view's rotation) and `[window hitTest:withEvent:]` is sent. The host default walks subviews topmost-first,
  skips hidden / alpha < 0.01 / `userInteractionEnabled == NO` views, and asks each candidate with real `pointInside:withEvent:` / `hitTest:withEvent:` messages, so the game's own
  overrides (`BioSlider`) run. The touch then goes to that view for its whole sequence (began/moved/ended), as in UIKit.
- A host `UIView` that does not handle a touch forwards it to its superview (the responder chain). The OpenGL view is the fallback target if nothing is hit.
- `UITouch` keeps its location in window space; `locationInView:v` converts into `v`'s coordinates (nil = window space).
- `bringSubviewToFront:` / `sendSubviewToBack:` are real now (they were no-ops); the game raises the wheel with `bringSubviewToFront:`.
- Fixed a leak of mine: each touch event used to allocate a new `NSSet` and `UIEvent` from the 2 MB guest-visible area; one of each is reused.
- Added `send3()` (a message send with one stack argument) for 3-argument selectors such as `hitTest:withEvent:`.

Verified (with `--ui-reveal`, which un-hides and raises the window's views): a click on a wheel icon is delivered to the wheel view (`0x107403e0`), a click on empty space to the GL view,
and a menu click (NEW GAME) still reaches the GL view and opens the dialog. The wheel's icons shift after the touch, so its `touchesBegan` ran and changed state.
NOT verified: what the wheel's reaction means in game terms (which item is selected), `BioSlider`'s overridden hit-testing (the options screen has not been opened), `ResponseSensor`,
multi-touch, or hit-testing through a view with a non-trivial `transform` other than the GL view's rotation.


---

# Handoff verification  (see LEADOFF.md)
`tools/rebuild.sh` was run from scratch in an empty directory with only this folder and the IPA (no cached objects, no earlier generated code). The container state from earlier
sessions had already been reset, so this was a genuine clean start.
- Extraction, Capstone 5.0.3, the lifter, lifting and the 52-step build all completed ("REBUILD DONE"). The lifter reported **10,454 functions, 10,223 lifted, 231 unsupported**, identical to every earlier run.
- `tools/demo_session.sh` then ran 5,500 frames with no missing imports or crashes (exit 0). Measured on the frames: title screen (mean brightness 97, 153k non-black pixels), the loading transition
  (dark starfield), the first tutorial level and later tutorial steps (frames 2200, 3000, 5500 all full of content). Viewed by eye: title screen in English, loading screen, tutorial level with HUD and tooltips.
- Not checked in this pass: the differential tests and the VFP fuzz suite (they were last run in earlier sessions; re-run `tests/difftest.py` against the fresh build before relying on a changed lifter),
  Windows, a real display, a real gamepad.
- Gotchas found while writing the scripts: the output folder does not keep the executable bit (use `sh tools/NAME.sh`); `setsid nohup` is needed for detached builds; `/bin/sh` has no `time`.

---

# Music: AAC streaming through AudioFile* + AudioQueue*  (2026-10-26)
**Result:** all 14 `MUS_*.caf` tracks decode; the game's own streaming code (`OutputCallback` 0x2d82fc, Platform audio module 0x2d8200-0x2d8900) now runs end to end:
open -> properties -> queue -> prime 3 buffers -> start -> refill on every consumed buffer -> loop at end of track -> stop/dispose on scene change.

**Session restart notes.** The folder arrived flattened (one directory) and without `runner/hle_cf.cpp`, `runner/third_party/stb_image.h`, `tests/fuzz_vfp.py` and the `tools/*.py` analysis scripts.
Layout was restored from `CMakeLists.txt` and the `#include`s; `stb_image.h` re-downloaded (nothings/stb master). `hle_cf.cpp` was first reconstructed, then the user supplied the
**original**, which is what the folder now contains (demo session re-run with it: clean). Same 24 functions as the reconstruction. Differences worth knowing if a CF bug ever appears: the original's
`CFStringGetLength` returns UTF-8 *bytes* (CF counts UTF-16 units; identical for ASCII), `CFStringCreateWithBytes` ignores the encoding (fine for UTF-8/ASCII, wrong for UTF-16 input),
`CFStringInsert` indexes bytes, and `CFReadStreamCopyError` returns NULL.
Clean rebuild: lifter again **10,454 -> 10,223 OK / 231 unsupported**.

**Decoder: FFmpeg libavcodec** (user was given FFmpeg / FAAD2+openh264 / Media Foundation; FFmpeg recommended because one library covers AAC + H.264 + MP4 and matches the PyAV reference).
Behind `runner/audio_decoder.h` so another backend can replace it. Linked through pkg-config (`libavcodec-dev libavutil-dev`); `-DFFMPEG_ROOT=` for Windows (untested); without FFmpeg the build
still works and music keeps time silently. NOT done: loading FFmpeg dynamically like OpenAL (it is a normal link dependency today).

**Facts found (from the lifted code, not assumed)**
- The game queries exactly `dfmt`, `pkub`, `mgic` (GetPropertyInfo + GetProperty), `pnfo`, `pcnt`, and passes the cookie to the queue with `aqmc`. Volume = `AudioQueueSetParameter(q, 1, f)`.
- `AudioQueueBuffer` as used: 28 bytes (`+0x18` = packet description count is written by the game), so the 7-field layout.
- The game primes its 3 buffers by calling `OutputCallback` itself before `AudioQueueStart`. Trims: `trimFramesAtStart` = priming (2112) when reading from packet 0, `trimFramesAtEnd` = remainder on the
  buffer that reaches the last packet. At end of file it loops (flag at +0x61) or calls `SetParameter(vol 0)`, `Stop(async)`, `Dispose(immediate)` **from inside the callback**.
- All tracks: AAC-LC, 32 kHz stereo, ASC `12 90`, 2112 priming frames. Cutscenes (sampled CIN_SC02_CS01): H.264 Constrained Baseline 480x320 + AAC-LC 44.1 kHz.

**Implementation** (`runner/coreaudio_backend.cpp`, `caf.h`, `audio_decoder*.{h,cpp}`, `al_backend.cpp`): CAF `kuki`/`pakt` parsing + packet table; `AudioFile*` (cached per path; the game never closes);
`AudioQueue*` decodes on enqueue, trims, pushes int16 PCM (clamped) to an OpenAL streaming source at the listener. A buffer is consumed by OpenAL's processed count with `--realtime`, otherwise by the
run loop's virtual clock; `aq_tick` (called after each timer firing, next to `input_accel_tick`) invokes the guest callback. Dispose inside a callback is deferred until the callback returns.
Debug: `MEG_AQ_DUMP=dir` appends each queue's exact output PCM (float32) to `dir/queue_N.f32`.

**Verification**
- `tests/caf_packets.py`: packet sizes + AudioSpecificConfig == FFmpeg's CAF demuxer, **14/14**.
- `tests/aac_test.py`: decoded, trimmed PCM == PyAV (FFmpeg 7.1) decode, **14/14 bit-identical**; kept frames == `pakt` valid frames on every track.
- `tests/caf_test.py` (IMA4 regression after the caf.h change): **110/110 identical**, worst difference 0.
- In game, 80 s of virtual time with `MEG_AQ_DUMP` (`tests/aq_dump_check.py`): the queue's real output for MUS_MAIN_MENU_02 is **identical to the reference for the whole 61.5 s pass**, and the
  loop pass is identical from its first frame. Output leads game time by ~1.9 s = the 3 primed buffers.
- `--trace-fn 0x002d82fc`: 37 callbacks in 24 s virtual (3 priming + refills every ~0.67 s); with `--realtime` (OpenAL Soft null backend) 51 callbacks over ~33 s wall clock.
- `tools/demo_session.sh`: main-menu track, then NEW GAME disposes that queue and the tutorial starts MUS_CMBT_02; frames show title, English tutorial, combat; no missing imports in any run.

**Not verified:** anything audible (headless container; null OpenAL backend), Apple's decoder output (FFmpeg is the only reference; Apple's AAC decoder is not bit-identical to FFmpeg's),
volume/fade behaviour by ear, music in later levels, Windows. Differential tests not re-run (lifter unchanged).

**Also fixed:** `tools/demo_session.sh` failed when given a relative WORKDIR (it cd'd before resolving its own path).

---

# C++ exceptions: SjLj unwinding  (2026-11-01)
**Result:** throw/catch, cleanup landing pads + `_Unwind_SjLj_Resume`, rethrow and uncaught -> `std::terminate` all work, through the game's own statically
linked libstdc++ (`__cxa_throw`, `__gxx_personality_sj0`, `__cxa_begin/end_catch`, `__verbose_terminate_handler`). All 395 imports are now implemented.

**How it works**
- *Lifter.* `bl __Unwind_SjLj_Register(fc)` is emitted as: register, then `if (setjmp(megrt::jmp_slot(fc)->env))` { r7 = jbuf[0]; sp = jbuf[2]; goto the label in jbuf[1] }.
  The resume label is found in the prologue (`ldr rX,[pc,#lit]` ... `add rY,pc,rX`, or `add/sub rY,pc,#imm`, target inside the function) and lifted as an extra
  entry point. Before this, landing-pad code was never lifted at all (nothing branches to it). An unknown label at run time -> `megrt::sjlj_bad_resume` (fatal, named).
- *Runner.* `runner/hle_unwind.cpp` ports libgcc's `unwind-sjlj.c`: chain head, two-phase raise calling the guest personality (6 args: r0-r3 incl. the u64 class in r2:r3,
  two stack words), `Resume`, `Resume_or_Rethrow`, the context accessors (context = guest word holding fc). "Install" = make fc the head and host-`longjmp` to its receiver.
- Layouts confirmed from the code: function context `prev, call_site, data[4], personality, lsda, jbuf[fp, label, sp]`; `_Unwind_Exception` 0x14 bytes before the
  thrown object (`class` u64, `cleanup`, `private_1`, `private_2`), from `__cxa_throw`.

**Lifter fixes found on the way**
- `__Unwind_SjLj_Resume_or_Rethrow` was in the no-return list; it returns when nobody catches (then `__cxa_rethrow` calls `std::terminate`). Removed.
- The statically linked `___cxa_throw`, `___cxa_rethrow`, `___cxa_call_unexpected` were not known to be no-return, so the lifter decoded the literal pools behind calls
  to them. Fixing that rescued 11 functions that had been "unsupported" in every session: **10,223 -> 10,231 lifted**, 223 unsupported (221 Thumb + 2).

**Verification**
- `tests/sjlj_pads_check.py`: independent Capstone simulation of each prologue (sp tracking, sp/frame-register stores, `stm`/`stmib`, register offsets) reads what is
  stored into fc+0x24: **1,485 / 1,485 registering functions: the stored label == the pad the lifter dispatches to** (1 pad each; some register more than once).
- `megrecomp-run --eh-selftest` (after the static initializers, before main; addresses are for this binary):
  - *caught*: a fake ostream whose streambuf `sync()` is `std::__throw_runtime_error` -> the game's `std::basic_ostream<char>::flush()` catches (`catch (...)`) and
    returns with badbit: **1000/1000**, chain head restored, the exception allocation reused each time (freed by `__cxa_end_catch`).
  - *cleanup*: `sync()` = `std::numpunct<char>::~numpunct()` whose `_M_data` virtual dtor throws -> its cleanup pad runs `locale::facet::~facet()` and Resumes -> `flush()`
    catches: **1000/1000**, 2 installs per throw. Trace (MEG_TRACE_EH=1): search ~numpunct -> CONTINUE, flush -> HANDLER_FOUND; cleanup ~numpunct -> INSTALL (pad 0x31335c),
    flush -> INSTALL (pad 0x3037a8).
  - *uncaught*: no handler -> END_OF_STACK -> `std::terminate` -> the game's verbose handler rethrows and catches by type, printing
    `terminate called after throwing an instance of 'std::runtime_error'` / `what(): ...`, then abort (exit 134).
  Run: `<workdir>/build2/megrecomp-run --macho <workdir>/app/Payload/MEGalaxy.app/MEGalaxy --report <workdir>/gen/lift_report.csv --root <workdir>/app/Payload/MEGalaxy.app --eh-selftest`
  (under `xvfb-run -a` when headless).
- Differential tests (closed functions vs Unicorn): **10,132 / 10,132 vectors, 1,767 / 1,767 functions** (corpus now 2,000 closed functions; 233 never run cleanly in the reference).
- Demo session: unchanged behaviour (music, scene change, tutorial, no missing imports); ~305k frame registrations, each arming a setjmp, with no measurable slowdown (87 s
  both builds). No exception is thrown in normal play. Frame-by-frame comparison is not usable as an oracle: the new build matches *itself* on only 22/55 frames
  (real-clock enemy timing, as already noted), old vs new 25/55.

**Not verified / limits:** an exception crossing an HLE frame that calls back into the game (objc dispatch, `qsort`, the AudioQueue tick) would skip that frame's host
destructors and leave e.g. `g_aqInTick` set; no such throw has been seen. Forced unwinding (`_Unwind_ForcedUnwind`, `pthread_cancel`) is not supported (not imported).
Thumb functions (EA "More Games") are not lifted at all, so their frames never register. MSVC build untried (see LEADOFF).

---

# Windows build: MinGW-w64 cross build, verified under Wine  (2026-11-01)
**Result:** `sh tools/build_windows.sh <workdir>` produces `<workdir>/dist-win/`: `megrecomp-run.exe` (20 MB stripped; libgcc/libstdc++/winpthread static, imports only
KERNEL32 + msvcrt + the shipped DLLs), `SDL2.dll` 2.30.9, FFmpeg 8.1 LGPL shared (`avcodec-62`, `avutil-60`, `swresample-6`), OpenAL Soft 1.24.3 `soft_oal.dll`,
licences, `lift_report.csv`, `run.bat` (CRLF; checks for the game files, then `--language en --realtime --docs saves`), `README.txt`, empty `game\` and `saves\`.
No game files are packaged; the user copies `Payload\MEGalaxy.app` from their IPA into `game\`.

**Changes:** `runner/platform_win.cpp` (SEH unhandled-exception filter + `signal()` for abort; replaces `sigaction` on Windows; keeps `<windows.h>` out of the other
files); CMake: `MEGRECOMP_BUILD_LIFTER` (default OFF when cross-compiling, so no Capstone), `FFMPEG_ROOT` takes precedence over pkg-config (a cross build would
otherwise find the Linux FFmpeg), no `ENABLE_EXPORTS` on Windows; `tools/mingw-w64.cmake` toolchain; OpenAL loader prefers `soft_oal.dll` over `OpenAL32.dll` on
Windows (a system-wide router DLL may be old). Everything else compiled for Windows unchanged on the first try (the existing `_WIN32` guards held).

**Verified under Wine 9.0 (Xvfb + Mesa through Wine's opengl32), with the EH-enabled lift:**
- `--eh-selftest`: caught 1000/1000, cleanup 1000/1000, uncaught prints libstdc++'s terminate message. (MinGW x64 `longjmp` unwinds the host frames via SEH;
  that works with the lifted frames.)
- Scripted demo session (same inputs as `tools/demo_session.sh`): GL context, title, NEW GAME, English tutorial, combat, 55 frames, music via FFmpeg 8.1 with
  the scene change, saves written to `saves\`; 60 s (native Linux run: 87 s). Title frames 300 and 600 are **pixel-identical** to the native build.
- `--realtime`: music refill callbacks follow the wall clock (26 in ~15 s). `run.bat` itself boots the game through Wine's `cmd`; its missing-game message works.
- Native Linux build re-checked after the CMake/main.cpp changes: builds (lifter included), FFmpeg via pkg-config, `--eh-selftest` passes.

**Not verified:** real Windows at all: GPU vendor GL drivers, window/fullscreen behaviour, real mouse/keyboard/gamepad, a real audio device (Wine and the
container used OpenAL Soft's null backend), DPI scaling, paths with non-ASCII characters, Windows Defender/SmartScreen reaction to an unsigned exe.
MSVC/clang-cl builds untried. FFmpeg comes from BtbN's rolling `latest` tag (pin a copy if reproducibility matters).

---

# Cutscenes: MPMoviePlayerController via FFmpeg  (2026-11-09)
The user confirmed the Windows package on real Windows ("graphics, sound and controls work") and has bug reports, deferred until after this pass.

**Result:** cutscenes play. `runner/video_player.cpp` demuxes + decodes the `.m4v` (libavformat + libavcodec), converts yuv420p BT.601 limited range to RGB
(integer 16.16), draws each frame straight to the window (`gl_movie_frame` in gl_backend.cpp: aspect fit, the game's GL state saved/restored with
push/pop attrib, client attrib, matrices and the framebuffer binding), and streams the AAC soundtrack to OpenAL. `MPMoviePlayerPlaybackDidFinishNotification`
is posted (through g_pending, from the run loop) at the end, on a skip, or on `-stop`. Without FFmpeg, or if a file cannot be opened, the movie completes
at once as before.

**Facts found**
- All 14 videos: H.264 Constrained Baseline 480x320, 30 fps (time base 1/30), yuv420p, colour range MPEG (limited), SMPTE 170M (BT.601); AAC-LC 44.1 kHz stereo.
  `CinematicsNaming.txt` maps CIN_SCnn_CSnn to scenes (Intro, Citadel Docks, ...). The game's wrapper is `BWMoviePlayer` (`playCutscene:ofType:`,
  `setEnableUserControls:`, end-of-movie callback), started from Torque script (`runCutscene`/`runCutsceneEx`).
- **The game stops presenting while a movie plays** (its timer keeps firing): the logo movie took 3,750 firings with no presents. So the player is driven
  from the run loop (`movie_tick`, next to `aq_tick`), not from the game's frames, and it pumps window events itself (otherwise the window would not
  respond during the logo movie).
- `setMovieControlMode:` is 2 (Hidden) for `ProductionTags.m4v` (BioWare/EA logos) and not Hidden for the intro: skipping is offered exactly where the device
  allowed it. `--skip-movies` makes every movie skippable. Skip = click (only one that *began* during the movie), Esc, Enter, Space, gamepad A/B/Start;
  during a movie no mouse/pad input reaches the game.
- The logo movie plays before the game creates its OpenAL context: OpenAL stream handles are now opaque {context, source} pairs; with no current context a
  private device + context is created, and every stream call switches to the stream's context and back (al_backend.cpp).
- The intro starts by itself ~2 s after YES (after a fade timed from the real clock), and that start drifts by ~1 s between runs.

**Verification**
- `tests/video_check.py`: 16 dumped frames (15 logo-movie samples + the intro's first) **bit-identical** to the same conversion applied to PyAV's decoded YUV,
  matched by timestamp; within 3 levels of FFmpeg swscale rgb24.
- Logo movie: 450/450 frames shown, 15.0 s of audio; `--realtime`: boot + movie in 16.2 s wall clock.
- Intro to its natural end: 2,872 frames, 95.7 s of audio; the game then fades into the tutorial and keeps running (6,000+ further frames).
- Skips: click and Space skip the intro; a click during the logo movie is swallowed (no skip, nothing reaches the game). Demo session (re-timed: logo movie,
  title, NEW GAME, YES, intro skipped by a click on the Continue position, tutorial, combat music) passed twice in a row.
- The combat music starts only after the tutorial's Continue clicks (firing ~7475), so a run without them has no music there: expected.

**Not verified:** the other 12 cutscenes (same format), the ME2 trailer (Extras), gamepad skip buttons, A/V sync by eye/ear (video follows the run loop's
clock, audio is queued ~0.5 s ahead; no drift correction), real Windows playback.

---

# User bug reports, the Options screen, and two game builds  (2026-11-11)
The user reported: Extras > Options crashes; Extras > Mass Effect 2 does nothing; tapping a power (ready or not) crashes. They also supplied a second IPA
(`Mass_Effect_Galaxy_v1_1.ipa`, the English-region build) and asked for it to be supported too.

**Mass Effect 2 button:** plays `ME2_Trailer_FullScreen.m4v`; it "did nothing" only because the package the user had predated cutscene playback.

**Power crash:** `+[NSDate timeIntervalSinceReferenceDate]` was unimplemented (every power use reads it). Added NSDate (`+date`, `+dateWithTimeIntervalSinceNow:`,
`±timeIntervalSinceReferenceDate`, `-timeIntervalSinceNow`, `-timeIntervalSinceDate:`; wall clock, reference date 2001-01-01) and NSRunLoop
(`+currentRunLoop`, `+mainRunLoop`, `-runMode:beforeDate:` returning at once like CFRunLoopRunInMode). Verified: 8 taps on the command wheel (incl. re-taps
during cool-down), no crash, a power visibly hits.

**Options crash:** `-[NSBundle loadNibNamed:owner:options:]` was unimplemented; `OptionsWindow.nib` is the only nib besides MainWindow.nib.
- `runner/nib_loader.cpp`: binary plist + NSKeyedArchiver decoding; objects built through messages (alloc + initWithFrame:, setters, addSubview:) so game
  subclasses (UIClassSwapper: OptionsWindow, BioSlider) take part; outlets via KVC (`set_outlet`: setter, else ivar), actions via addTarget:action:forControlEvents:,
  awakeFromNib; returns the top-level objects. Result: 10 objects, 10 outlets, 4 actions, as in the file.
- `runner/ui_controls.cpp`: UIControl (targets/actions, enabled default YES), UISlider (min/max defaults 0/1, clamped setValue:, touch tracking, value-changed
  while dragging), UISwitch (toggle on touch-up inside), and drawing for UILabel (stb_truetype + embedded Liberation Sans, SIL OFL; licence in
  runner/third_party/), UISlider and UISwitch (simple iPhone OS 2-style graphics unless the game supplies images). New: `sendv`, `host_class_of`.
- Facts: `showWindow:` blanks every UILabel (`setText:@""`) and hides the switch: the visible "Background Music / Sound Effects / Master Volume" text and
  BACK are the game's own GL drawing (Torque OptionsScreen.t2d); only the three BioSliders are UIKit.
- **Compositor bug fixed (affects every UIKit overlay):** composite_uikit drew with a full-drawable ortho (480x480) under the game's 480x320 viewport, squashing
  overlays to 2/3 height. The command wheel's round icons were drawn 42x28 (now 42x43); touch hit-testing never used the viewport, so the drawn wheel did not
  match where taps landed. Now the sliders line up with the GL labels to within ~2 px.
- **BACK sat under the transparent OptionsWindow view** (screen y 70-268; BACK ~250-275), so taps on it were swallowed (UIKit drops a touch nobody handles).
  Deliberate deviation (input.cpp `touch_has_taker`): a touch whose hit view is visually empty (no background colour, no layer image) and whose responder chain has
  no touch handler (no game touches… method, no UIControl) goes to the game's GL view. Opaque overlays still block.
- Verified: open Options, drag Sound Effects (game pushes 0.497 -> 0.317 -> 0.128 to its audio categories), tap Background Music near the end (music volume 0.49),
  BACK returns to Extras, reopening shows the changed values.

**Two builds, one runner.** The English-region build (`com.ea.masseffectbven`) and the German one (`…bvde`) are both v1.1 with identical size and layout:
every function at the same address; differences are strings (~30 KB __cstring), 606 literal-pool words pointing at moved strings, the language index in
`TlkTable::InitializeStrings` (`mov r3,#2` German vs `#0` English) and data words inside the (unlifted) Thumb More-Games module. Also: the **title layout differs**
by build (German: right-hand column; English: a row at the bottom) and the English build starts NEW GAME without a confirmation when there is no save.
- Lifter `--variant BIN` (repeatable): read-only segments (minus __LINKEDIT) are compared; a differing literal word is loaded at run time instead of folded
  (606 loads), a differing instruction is lifted per build and selected by the code word (`megrt::build_mismatch` otherwise; 1 instruction).
- Build fingerprint in lifted_table.cpp (FNV-1a over __TEXT with variable words masked + each build's words); the runner names the build at startup and refuses an
  unknown one (exit 4; `--any-build` overrides). `tools/rebuild.sh IPA WORK [VARIANT_IPA ...]`.
- `--language` overlay made build-agnostic: every language table now resolves to the chosen one (before, it assumed the German table was the requested one and
  would have turned the English build German).
- Verified: German build = build 0, English = build 1, a corrupted copy refused; English build: logo movie, intro skip, tutorial, combat music, 4 power taps;
  `--language de` on the English build and `--language en` on the German build both work. Differential tests: 10,132/10,132 vectors on BOTH binaries.

Options also verified on the English build (open, drag a slider). **Not verified:** a real Windows run of this package, whether the original iPhone let BACK through.

---

# Movie audio interruption, alerts, and the conversation sweep  (2026-11-12)
User reports: the main-menu music keeps playing under the Extras ME2 trailer (inaudible trailer); a crash during a conversation.

**Trailer audio: fixed.** On iPhone OS 2 a playing movie interrupted the app's audio session, and the game handles that itself:
`AudioSessionInitialize(…, BWAudioSession::AudioSessionILCallback (0x2e0624), …)`. Begin (1): `AudioSessionSetActive(0)`, `alcMakeContextCurrent(NULL)`,
`alcSuspendContext`; end (0): session category restored, context current again, `alcProcessContext`. Now: AudioSessionInitialize stores the listener; when a movie
starts/ends the run loop calls `audio_interruption()` (coreaudio_backend.cpp) which pauses/resumes every AudioQueue (OpenAL stream paused, no queue time passes) and
calls the listener. `alcSuspendContext`/`alcProcessContext` (called only from that listener) now mute/unmute the context (listener gain; OpenAL Soft keeps mixing
a merely suspended context). Movie soundtracks always use a private OpenAL context (`al_stream_new(true)`), so muting the game never mutes a movie.
Verified: ME2 trailer, music refill callbacks 9 before / 0 during / 2 after (skip); listener traced for begin/end; also under Wine (English build).

**Alerts: implemented.** The engine's `Platform::messageBox` / `AlertOK` / `AlertOKCancel` / `AlertRetry` (iPhoneButtonBox) add buttons with
`addButtonWithTitle:` (was missing: any engine alert would have stopped the game), `-show`, then spin `runMode:beforeDate:` while `-isVisible`. ui_controls.cpp
now has a full UIAlertView (button list incl. nil-terminated otherButtonTitles, cancel index, isVisible, dismissWithClickedButtonIndex:animated:); `-show` opens a
native dialog (SDL_ShowMessageBox) when `--realtime` (interactive) and answers with the cancel button otherwise; the delegate (iPhoneAlertDelegate) gets
`alertView:clickedButtonAtIndex:`. Verified headless with `messageBox("Test title", "Hello", "OkCancel", "Information")`. The native dialog itself is untested.

**Conversation crash: not reproduced.** New runner option `--eval FIRING:statement` runs a Torque console statement via `Con::evaluate` (0x281e90).
- Conversations are the scripted GL system (conversationSystem.cs: CnvGUI, wheel in conversation mode, `cnvStartConversation(name)`); names are in
  `game/data/2DA/Conversations.GDA` (25: mej_porter … mej_jathamondefeated). The UIKit `BWConversationController` (UINavigationController + UITableView) is only
  reachable through the console function `runConversation`, which no script calls; its missing UIKit pieces were therefore not built.
- Sweep (all 25, started from the title screen, ~50 taps each on the wheel's default reply plus other reply icons): no crash, no missing method, no fatal error;
  22 reached their end, the rest were still progressing (long conversations). mej_porter also run with `--realtime`, and under Wine: fine.
- Not covered: conversations with real plot state (reached by playing), the journal button in every state, keyboard/gamepad input during conversations.
- Selector audit (objc_surface.json vs the runner's method table, `MEG_DUMP_METHODS=file`): remaining gaps are the unused UIKit conversation controller, the
  StatusWindow buttons (Nucleus account registration screen only), NSFileManager `movePath:toPath:handler:`/`fileExistsAtPath:` (only ZipArchive::rebuildZip),
  `openURL:` (Nucleus), status-bar setters and a few unreferenced selectors.

---

# Long-session crash and fast in-game cutscenes  (2026-11-13)
User reports: two crashes, both "import data area exhausted" (one mid-conversation, one as CIN_SC06_CS01 started), and in-game cutscenes playing far
too fast.

**Crash: a per-frame leak.** The game schedules a new one-shot NSTimer every frame (`-[runMainLoop]`), and the runner kept every one: a host object
(16 bytes in the 2 MB import-data area) plus an entry in `g_timers`, which `run_timers` scans each frame. A long session (the user's: 143M and 212M import
calls) used the area up; the loop also slowed steadily. Conversations were incidental (the soak test with `MEG_OBJ_STATS=1` showed 40,001 NSTimers in
40,000 frames vs ~1,000 NSStrings).
- Fixed: finished timers (fired one-shot or invalidated) are removed after each firing, the run loop's retain on the target is released (as NSTimer does),
  and the timer object is freed (`free_host_obj`) unless the game retained it. Soak (40,000 frames, 4 conversations spaced out, all finished, no crash): 41,383 objects created, 1,383 alive at the end (before: all alive).
- Also: host objects and `-UTF8String` copies now come from the guest heap (1.25 GB) instead of the import-data area, with a clear fatal message if it
  ever runs out.
- `tools/conv_soak.sh WORKDIR [FRAMES]`: several conversations in one run, then object counts. Don't start a conversation over an active one: the game
  itself crashes (`cnvSetContinueState` reads reply line 0 of the new conversation unchecked), which normal play never does.

**Fast cutscenes: run-loop catch-up.** `--realtime` paced firings to an absolute schedule; after a long frame (a scene load, which precedes in-game
cutscenes) the loop fired back to back until caught up, and everything timed by run-loop time, cutscenes included, ran fast-forward. NSTimer skips
missed firings instead, so the schedule's origin now moves forward when more than 0.1 s behind. Measured with `MEG_STALL_AT=4801:5000` (a 5 s stall just
before the ME2 trailer): old behaviour (`MEG_NO_REBASE=1`) showed 10.0 s of video in 2.1 s wall clock; fixed: 10.0 s in 10.2 s. The movie log line now
reports video time and wall-clock time.
- 2026-11-14: three more user logs (crash_3, 4, crash_5): all "import data area exhausted" after long sessions, all from the pre-fix package (their
  movie log lines lack the wall-clock field). Growth measured with the fixed runner (`MEG_OBJ_STATS=1` now also prints import-data use): 6,000 frames
  -> 23,864 bytes, 16,000 frames (with a conversation) -> 23,948 bytes, i.e. flat (was +16 bytes per frame). Live host objects grow ~19 per 1,000
  frames, now on the 1.25 GB heap.
- "GLError before creating texImage: 1280" (GL_INVALID_ENUM), printed often in user logs: the game's own call `glDisableClientState(GL_CLIP_PLANE0/1)`,
  an invalid enum that ES 1.1 also rejects; harmless (a no-op either way), left as is. Found with the new debug switch `MEG_GL_CHECK=1`, which names
  each GL call that raises an error while keeping the error for the game's own glGetError.
