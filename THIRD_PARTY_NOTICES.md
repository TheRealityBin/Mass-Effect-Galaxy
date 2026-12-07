# Third-party components

## Included in this repository

| Component | Files | Licence |
|---|---|---|
| stb_image, stb_truetype (Sean Barrett) | `runner/third_party/stb_image.h`, `runner/third_party/stb_truetype.h` | MIT or public domain (Unlicense), at your choice; text at the end of each file |
| Liberation Sans 2.x, Regular and Bold | `runner/third_party/liberation_sans.h` (the font files as C arrays) | SIL Open Font License 1.1; `runner/third_party/LICENSE-LiberationSans.txt` |

## Downloaded or linked at build time (not in this repository)

| Component | Used for | Licence |
|---|---|---|
| Capstone 5.0.3 | instruction text in the lifter's output | BSD 3-Clause |
| SDL2 (2.30.9 for Windows) | window, OpenGL context, input | zlib |
| zlib | the game's compressed data | zlib |
| FFmpeg (libavformat, libavcodec, libavutil; 8.1 LGPL build for Windows) | AAC music, H.264 cutscenes | LGPL 2.1 or later (the LGPL build; not GPL) |
| OpenAL Soft (1.24.3 for Windows) | audio output, loaded at run time | LGPL 2.0 or later |

The Windows package made by `tools/build_windows.sh` ships the SDL2, FFmpeg and OpenAL Soft DLLs unmodified, with their licences in its
`licenses` folder.
