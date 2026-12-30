# Coverslip

A fast, lightweight image viewer for Windows 11 x64 with AVX2. The viewer, Win32 interface and sandboxed decoder are written in [Blood](https://github.com/anomalyco/blood).

- **48 ms to see a photo.** Median launch to visible pixels for a 2048 × 1536 JPEG, including the time to start the sandbox.
- **8.4 MiB idle, 3.75 MiB on disk.** Private memory with that photo still visible; disk size includes both executables and the bundled runtime. After two seconds without work, the viewer releases the decoder and keeps the displayed pixels. It starts a fresh decoder on demand.
- **Zero AppContainer capabilities.** Image parsing runs in a separate process with no network or broad file access capabilities. The viewer supplies handles for the selected input, display buffer and requested saves.

## Viewing and editing

Open JPEG, PNG, WebP, GIF, TIFF, BMP, JPEG XL, QOI, PPM, TGA, HEIC, AVIF and camera RAW images. HEIC, AVIF and RAW have built-in Blood readers. RAW may show the camera's embedded JPEG rather than develop the sensor data. Available resolution and support vary by camera.

Windows Imaging Component (WIC) handles metadata, colour management, scaling, several export formats and fallback decoding for variants the built-in readers don't support. Some fallbacks require Windows codec extensions.

Crop, resize, rotate, flip, copy and paste. Save as JPEG, PNG, WebP, TIFF or BMP. At quality 100, compatible JPEG turns preserve the compressed image data without another lossy encode. Batch convert, resize or rename whole folders.

To open images with Coverslip by default, choose it in **Settings → Apps → Default apps**. For the portable version, run `coverslip.exe --register` first; `--unregister` undoes that. Explorer and the Desktop use Windows' thumbnail providers, with a standard Windows picture icon when no preview is available. Press `T` for Coverslip's own thumbnail browser.

## Keys

Right-click for a menu of everything.

| Keys | Action |
|---|---|
| `←` `→` | Previous, next image |
| Wheel, `+` `-`, `1`, `0` | Zoom, actual size, fit |
| `F11`, `W`, `T` | Full screen, slideshow, thumbnails |
| Drag, then `Ctrl+Y` | Select (hold `Shift` when zoomed in), crop |
| `L` `R` `H` `V` | Rotate left, right, flip |
| `Ctrl+R` | Resize |
| `Ctrl+Z` `Ctrl+J` | Undo, redo |
| `Ctrl+C` `Ctrl+V` | Copy, paste |
| `Ctrl+S`, `S` | Save, save as |
| `B` | Batch convert or rename |
| `Del` | Move to the Recycle Bin |

## Measurements

Windows 11, Ryzen 7 7700X, release build. The launch test interleaved five runs per viewer after a warm-up. It sampled the centre of the window until the picture resembled the final frame. This measures a visible preview, not necessarily a full-resolution decode.

| Viewer | Client area | Median JPEG launch |
|---|---:|---:|
| Coverslip | 1184 × 759 | 48.1 ms |
| IrfanView 4.67 x64 | 2052 × 1625 | 188.2 ms |

These were the viewers' existing window sizes, not equal workloads. While opening that JPEG the viewer and decoder together used 16.3 MiB of private memory at the 700 ms sample. At three seconds the viewer alone used 8.4 MiB private and 14.2 MiB working set. A 15,275 × 11,109 TIFF also settled at 8.4 MiB private; its file mapping can occupy hundreds of MiB of working set during decoding.

### Built-in photo decoders vs Windows

Blood was faster on **13 of 17** inputs that both readers opened: 3 of 4 HEICs, 9 of 12 AVIFs and one synthetic Bayer DNG. This is a small sample, not a format-wide speed guarantee. The table includes all four cases where Windows won.

| Input | Encoded bytes | Output | Blood | Windows (WIC) |
|---|---:|---:|---:|---:|
| HEIC, tiled | 1,474,454 | 3024 × 4032 | 60.2 ms | 174.9 ms |
| HEIC, tiled | 1,122,310 | 4032 × 3024 | 46.5 ms | 152.3 ms |
| HEIC | 718,114 | 1280 × 854 | 30.6 ms | 28.1 ms |
| HEIC | 18,241 | 300 × 200 | 2.0 ms | 6.1 ms |
| AVIF | 85,537 | 722 × 1024 | 13.5 ms | 13.0 ms |
| AVIF, four tiles | 95,953 | 1920 × 1008 | 15.1 ms | 30.8 ms |
| AVIF, single tile | 219,216 | 1920 × 1080 | 39.0 ms | 29.7 ms |
| AVIF, single tile | 158,840 | 960 × 540 | 20.7 ms | 18.2 ms |
| DNG, 16-bit sensor, no preview | 614,758 | 640 × 480 | 2.4 ms | 6.8 ms |

`compare` measures in-memory decoding to full-size RGBA8, not disk access, window creation or sandbox startup. Each time is the median of three interleaved runs after warming both readers. A CR3 took 4.6 ms to display its embedded JPEG, **not** to develop the sensor. WIC couldn't open that CR3 or one additional AVIF; neither counts toward the comparison.

The readers don't always return identical pixels. On the four-tile AVIF, Blood and WIC differed by an average of 9.88 per RGB channel on a 0–255 scale. Against Pillow/libavif, Blood's average difference was 0.67 on that image and ranged from 0 to 2.74 across all 13 AVIFs, with identical alpha after matching orientation and visible crop.

## Isolation

Each decoder is limited to **one process and 2 GiB** in a Windows job. The viewer terminates a stuck decoder after about **60 seconds** per request. Closing the viewer kills its decoder jobs. Animated images keep their decoder while playing.

The smoke test reads the running decoder's Windows token to check that it is in an AppContainer with **0 capabilities**, then checks that editing works after the idle decoder exits. These are containment checks, not proof that a codec is free of vulnerabilities.

## Building

Install Visual Studio 2022 or newer with the Desktop development with C++ workload for the Windows SDK, linker and redistributable runtime. Packaging also needs the .NET 10 SDK. There are no C++ application sources.

```powershell
./eng/get-tools.ps1            # downloads the Blood compiler and LLVM
./build.ps1
./eng/test.ps1
./eng/smoke.ps1
./eng/package.ps1
```

To measure your own files, use absolute paths. `bench` launches and closes the viewers; `compare` runs the codecs directly **outside the sandbox**, so use only trusted benchmark images.

```powershell
$env:BLOOD_CC = (Resolve-Path .tools/llvm/bin/clang.exe).Path
./.tools/blood/bin/blood.exe build bench.main --release --frozen -o build/bench.exe
./.tools/blood/bin/blood.exe build compare.main --release --frozen -o build/compare.exe
./build/bench.exe 5 C:\Photos\picture.jpg "$PWD\build\coverslip.exe"
./tools/measure.ps1 -Files C:\Photos\picture.jpg -Runs 1 -SampleMs 3000
./build/compare.exe C:\Photos\picture.heic C:\Photos\picture.avif
```

## License

[MIT](LICENSE). See [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) for the software it contains.
