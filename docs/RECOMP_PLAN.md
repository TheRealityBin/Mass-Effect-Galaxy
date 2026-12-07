# Mass Effect Galaxy → Windows static recompilation: analysis and plan

Input: `Mass_Effect_Galaxy_1_1_ios_2_2_1.ipa` (bundle `com.ea.masseffectbvde`, v1.1, iPhoneOS SDK 2.2.1).
Target: native Windows executable, built from the ARMv6 binary by static recompilation, using the user's own game assets.

## 1. Facts about the binary

| Property | Value |
|---|---|
| Format | Mach-O, ARMv6, 32-bit, non-PIE, fixed load addresses |
| Encryption | `cryptid = 0`, so it can be analyzed directly |
| `__TEXT` | `0x1000`–`0x359000` (code in `__text`: 3.27 MB) |
| `__DATA` | `0x359000`–`0x3b8000`; file-backed 0x21000, the rest is bss |
| Static initializers | `__mod_init_func`: 242 entries, which must run in order at boot |
| Symbols | Not stripped. 10,459 function symbols and STABS debug entries with original source paths |
| Engine | Torque Game Builder (iTorque 2D): `t2d*`, `console/`, `gui/` and so on |
| Calling convention | Apple ARM softfp: floats/doubles are passed in r0–r3 and the stack. VFP is used only for computation (≈32k VFP instructions) |
| C++ exceptions | **SjLj-based** (`__Unwind_SjLj_*` imports), not table-based |
| Atomics, coprocessor | No `ldrex`/`strex`/`swp`, and no meaningful `mrc`/`mcr` |
| Thumb | 221 functions only. Everything else is ARM mode |

Real code is ≈757,500 instructions. A further ≈22,900 words inside `__text` are literal-pool data and must be excluded from decoding.

## 2. Where the code comes from (STABS source attribution)

Counts and sizes are from `data/function_manifest.csv`.

| Origin | Functions | Bytes | Recomp treatment |
|---|---:|---:|---|
| Stock Torque 2D engine | 7,770 | 2.35 MB | Lift it. Likely a lot of editor GUI code that is never reached, so a reachability pass can prune it |
| BioWare / EA game code (`bioware/`, `moregames_iphone/`) | 1,038 | 307 KB | Lift it. This is the game-specific code: conversations, command wheel, audio manager, save, plots |
| Third-party (libpng and others) | 447 | 367 KB | Lift it |
| Platform layer (`platform*`, iPhone glue) | 504 | 85 KB | Lift where it is plain C++, otherwise replace (ObjC, GL and AL glue) |
| libstdc++ / toolchain | 695 | 161 KB | Lift it. It is statically linked, so it sees the guest memory layout |

Because the original source paths are available, `function_manifest.csv` can drive per-file include/exclude and override decisions.

## 3. Import surface (what must be provided natively)

418 unique imports through 395 stubs. `data/imports.csv` lists every stub address and symbol.

- **OpenGL ES 1.1 + EAGL**: 68 functions. GLES1 is close to a subset of desktop GL compatibility. The gaps are `glOrthof`/`glFrustumf` (use the double versions), the OES framebuffer functions (use ARB/EXT FBO), and `glCompressedTexImage2D` (PVRTC, which must be software-decoded).
- **OpenAL**: 34 functions. Maps nearly 1:1 to OpenAL Soft.
- **AudioToolbox / CoreAudio**: 20 functions (`ExtAudioFile*`, `AudioQueue*`, `AudioSession*`). These need a real HLE: a CAF container parser and **IMA4 ADPCM decoding** (the code calls `configureIMA4DecodingFor`). A software audio-queue pump is also needed.
- **libc, libm, pthread, mach, stdio, sockets**: ≈200 functions. This includes `pthread_*` (threads, mutexes, conditions, TLS keys), `setjmp`/`longjmp`, `mach_absolute_time`, `gettimeofday`, `opendir`/`readdir`, `stat`, `sscanf`/`vsnprintf`/`strftime`, wide-char functions and BSD sockets (`bind`/`accept`/`connect`, which come from Torque's network layer and can be stubbed).
- **zlib**: imported dynamically from `libz.1.dylib` (`inflate*`, `deflate*`, `compress2`, `uncompress`, `crc32`). Wrap the host zlib and marshal the 32-bit guest `z_stream`.
- **libgcc helpers**: `___divsi3`, `___udivdi3`, `___adddf3vfp` and similar. Trivial.
- **Unwinder**: 12 `__Unwind_*` entries (SjLj).
- **CoreFoundation / CFNetwork**: 41 functions. Most are string/URL helpers. The HTTP stream functions serve the EA "More Games" feature and can be no-ops.
- **CoreGraphics / UIKit C functions**: about 20. Tiny.

### Objective-C / UIKit shim (the largest non-code item)

Source: `data/objc_surface.json`

- 28 ObjC classes are defined **in the game itself** (`BWConversationController`, `BWCommandWheel`, `OptionsWindow`, `CombatGauge`, `StatusWindow`, `TouchWindow`, `TextEntryWidgetController`, `MoreGames_*` and others). These are recompiled like any other code.
- They message **49 external classes**: `NSString`, `NSArray`, `NSDictionary`, `NSNumber`, `NSMutableData`, `NSDate`, `NSTimer`, `NSRunLoop`, `NSFileManager`, `NSBundle`, `NSUserDefaults`, `NSURL*`, `UIView`, `UIButton`, `UILabel`, `UITableView`, `UITextField`, `UISlider`, `UIAlertView`, `UIImage`, `UIColor`, `UIFont`, `CALayer`, `CABasicAnimation`, `CAKeyframeAnimation`, `CATransaction`, `MPMoviePlayerController`, `UIAccelerometer` and others.
- 446 distinct selectors are used. 164 are implemented by the game's own classes. **282 must be supplied by the shim.** Most are trivial property setters. The ones with real behavior are the Foundation collections/strings, `CALayer` + `CAAnimation` (the command wheel animates with them), `UITableView`, `UITextField`/keyboard, `UIAlertView`, `UISlider`, and the movie player.

## 4. Control-flow facts that shape the lifter

| Feature | Count | How to handle it |
|---|---:|---|
| Direct `bl` | ≈47,400 | Straight function calls |
| Indirect calls: `mov lr,pc` + `ldr pc,[rN,#n]` / `bx rN`, and `blx rN` | ≈7,500 | Mostly C++ vtable dispatch. Needs a guest-address → native-function lookup table. Bit 0 selects Thumb |
| Switch via `addls pc,pc,rI,lsl #2` followed by inline `b` table | ≈120–130 | The tables are fully resolvable. Example: `CodeBlock::exec` has an 82-entry opcode switch at `0x27a5ac` |
| `bx rN` not classified | 299 | **Needs manual triage.** They are probably tail calls or thunks, but I have not verified this |
| `__Unwind_SjLj_*` frames | n/a | Each frame has its own context chain. Plan below |
| Literal pools (`ldr rX,[pc,#n]`, `add rX,pc,#n`) | ≈22.9k words | Mark them as data, resolve them to constants at lift time |
| VFP (`vldr`, `vstr`, `vmov`, `vmul`, `vadd`, `vcvt`, `vmrs`, `fstmdbx`/`fldmiax`) | ≈32k | VFP regs become C locals. `fstmdbx`/`fldmiax` are VFPv2 push/pop in prologues/epilogues. Check rounding mode and flush-to-zero |
| ARMv6 extras (`uxtb`, `sxth`, `rev`, `smull`, `umull`) | few hundred | Easy |

## 5. Design decisions

1. **Guest memory.** Reserve a contiguous region (a 4 GB reservation is simplest), map `__TEXT`/`__DATA` at their original addresses, and implement loads and stores as `*(T*)(mem + addr)`. Pointers stay 32-bit. Build for **x64** so the host has the headroom.
2. **Register model.** Each lifted function keeps r0–r12, sp, lr and the NZCV flags as C locals. Flags are computed lazily where possible. Each guest thread has its own stack inside guest memory.
3. **Indirect calls.** Build a table that maps original function address to native function pointer, and dispatch through it. Every one of the 10,459 function starts goes in the table.
4. **setjmp/longjmp and SjLj exceptions.** Because lifted functions are real C functions on a real stack, the plan is to lift calls to `setjmp` inline with a host `setjmp` and keep the matching guest `sp`, and to implement the `__Unwind_SjLj_*` family against the guest function-context chain. This is the most intricate runtime piece and should be proven early.
5. **Static initializers.** Run the 242 `__mod_init_func` entries before `UIApplicationMain`.
6. **ObjC.** Write a minimal ObjC runtime: parse the `__objc_*` sections for the 28 local classes, register host-implemented classes for the 49 external ones, and dispatch `objc_msgSend` by (class, selector). Guest-defined objects live in guest memory. Host-native objects (NSString and so on) are exposed to the guest as opaque handles.
7. **Rendering.** Map GLES1 to desktop OpenGL compatibility with a loader such as glad, plus a software PVRTC decode if any textures use it (`glCompressedTexImage2D` is imported, but I have not confirmed whether the shipped assets exercise it).
8. **Audio.** OpenAL Soft for OpenAL; own CAF + IMA4 decode for `ExtAudioFile`; a small audio-queue pump for `AudioQueue`.
9. **Video.** The 16 cutscene `.m4v` files are played by `MPMoviePlayerController`. Replace that with a native player (Media Foundation or ffmpeg).
10. **Input.** Mouse maps to touch. Keyboard or gamepad can feed the accelerometer path if the game uses it.
11. **Networking.** The EA "More Games" HTTP code talks to servers that no longer exist. Stub it.

## 6. Phases and milestones

| Phase | Deliverable | Done when |
|---|---|---|
| 0 | Analysis and manifests (**complete**) | `data/` and `tools/` in this folder |
| 1 | Loader and ARM decode/lift of leaf functions | A handful of leaf functions (string and math helpers) lift, compile and match the original behavior in a differential test |
| 2 | Full lift of `__text` with the address map, literal pools and switch tables | The whole binary compiles and links on MSVC or clang-cl |
| 3 | libc, pthread, mach, zlib and unwinder HLE | `__mod_init_func` run to completion and `main` is reached |
| 4 | Minimal ObjC runtime, stub UIKit | `UIApplicationMain` runs and the Torque VM executes `main.cs` |
| 5 | GLES1 → GL, input, filesystem | First frame of the main menu |
| 6 | Audio (OpenAL, CAF/IMA4, AudioQueue) | Menu music plays |
| 7 | Conversations, command wheel, UIKit widgets, save games | The first mission is playable |
| 8 | Video, options UI, polish, packaging | The full game plays through |

## 7. Risks

- **UIKit/CoreAnimation shim size.** Phase 7 is the one that can grow. If it does, the fallback is to reimplement the BioWare UI classes natively instead of lifting them.
- **SjLj unwinding.** Subtle, and a wrong implementation shows up as rare crashes.
- **The 299 unclassified `bx` sites.** Some may be computed jumps that need table recovery.
- **Self-modifying or hidden code.** I have not seen any, but I have not ruled it out.
- **Generated C size.** ≈757k instructions will produce a very large amount of C. Split it into many translation units, and consider a reachability pass to drop dead editor code.

## 8. Legal note

Ship only the tooling and configuration. Do not distribute the IPA, the extracted binary, the assets, or generated C derived from the binary.

## 9. Contents of this folder

- `data/function_manifest.csv`: 10,454 functions with address, size, Thumb flag, category, original source file, mangled and demangled name.
- `data/imports.csv`: all 395 import stubs with group and action.
- `data/objc_surface.json`: ObjC classes, selectors, and the 282 shim selectors.
- `tools/`: the Python scripts that produced the above. They parse the Mach-O directly and need only the standard library, plus Capstone for the instruction census.
