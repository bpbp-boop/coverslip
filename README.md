# Coverslip

A fast, lightweight image viewer for Windows 11 x64 with AVX2. The viewer, Win32 interface and sandboxed decoder are written in [Blood](https://github.com/anomalyco/blood).

- **28.7 ms to see a JPEG vs 95.1 ms in IrfanView.** Coverslip showed the picture sooner in [all 13 formats tested](#launch-speed-vs-irfanview), including the time to start its sandbox.
- **8.4 MiB idle, 3.75 MiB on disk.** Private memory with a 2048 × 1536 JPEG still visible; disk size includes both executables and the bundled runtime. After two seconds without work, the viewer releases the decoder and keeps the displayed pixels. It starts a fresh decoder on demand.
- **Zero AppContainer capabilities.** Image parsing runs in a separate process with no network or broad file access capabilities. The viewer supplies handles for the selected input, display buffer and requested saves.

## Viewing and editing

Open JPEG, PNG, WebP, GIF, TIFF, BMP, JPEG XL, QOI, PPM, TGA, HEIC, AVIF and camera RAW images. HEIC, AVIF and RAW have built-in Blood readers. RAW may show the camera's embedded JPEG rather than develop the sensor data. Available resolution and support vary by camera.

Windows Imaging Component (WIC) handles metadata, colour management, scaling, several export formats and fallback decoding for variants the built-in readers don't support. Some fallbacks require Windows codec extensions.

Crop, resize, rotate, flip, copy and paste. Save as JPEG, PNG, WebP, TIFF or BMP. At quality 100, compatible JPEG turns preserve the compressed image data without another lossy encode. Batch convert, resize or rename whole folders.

Choose **File → Default file associations…** to open Coverslip in **Windows Settings → Apps → Default apps** and pick which file types it should open. The menu registers the portable version for your account if Coverslip isn't already registered, but doesn't change your defaults. Portable registration is also available with `coverslip.exe --register`; `--unregister` removes it.
 
Explorer and the Desktop use Windows' thumbnail providers, with a standard Windows picture icon when no preview is available. Press `T` for Coverslip's own thumbnail browser.

## Keys

Use **File**, **Edit**, **Image**, **View** and **Browse** on the menu bar, or right-click the picture. Full screen hides the title and menu bars; press `F11` to bring them back.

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

### Launch speed vs IrfanView

**Time from starting the app to seeing the picture**, in milliseconds. Coverslip 0.1.0 and IrfanView displayed the same 960 × 720 photo at 100% in a **1184 × 759 client area**. Lower times are better. Speedup is IrfanView's median divided by Coverslip's.

| Format | Coverslip | IrfanView 4.67 x64 | Speedup |
|---|---:|---:|---:|
| JPEG | 28.7 ms | 95.1 ms | 3.31× |
| PNG | 29.9 ms | 104.2 ms | 3.48× |
| WebP | 34.8 ms | 100.8 ms | 2.90× |
| GIF (still) | 29.0 ms | 100.0 ms | 3.45× |
| TIFF | 30.9 ms | 91.3 ms | 2.95× |
| BMP | 26.5 ms | 91.7 ms | 3.46× |
| JPEG XL | 39.0 ms | 100.7 ms | 2.58× |
| QOI | 29.0 ms | 96.6 ms | 3.33× |
| PPM | 26.6 ms | 96.1 ms | 3.61× |
| TGA | 28.8 ms | 89.2 ms | 3.10× |
| HEIC | 52.2 ms | 221.9 ms | 4.25× |
| AVIF | 38.6 ms | 106.9 ms | 2.77× |
| RAW (synthetic Bayer DNG) | 33.0 ms | 146.7 ms | 4.45× |

**Why window size matters.** The client area is the inside of the window, excluding its frame and title bar. It's not the photo's resolution. An earlier test let each app choose its own size: Coverslip used a 1200 × 800 outer window, while IrfanView sized its window around a 2048 × 1536 JPEG and its controls. That left 1184 × 759 vs 2052 × 1625 inside. For the table above, we hid IrfanView's menu and tool/status bars, matched the windows, and checked the picture bounds in both viewers. We disabled IrfanView's half-size RAW and embedded-preview options in a temporary profile.

**Method.** Windows 11, Ryzen 7 7700X, release builds. One warm-up per viewer and format, then five interleaved launches of each viewer. `bench` samples a 24 × 24 grid across the middle half of the window and reports the median time to a visible image resembling the final frame. A preview can count. This measures warm launch, not cold disk access or decoding alone. One photo per format doesn't predict every file. The DNG was generated from the same photo, with no embedded preview; it isn't a camera benchmark.

### Memory

In a separate 2048 × 1536 JPEG test, the viewer and decoder together used 16.3 MiB of private memory at 700 ms. At three seconds the viewer alone used 8.4 MiB private and 14.2 MiB working set. A 15,275 × 11,109 TIFF also settled at 8.4 MiB private; its file mapping can occupy hundreds of MiB of working set during decoding.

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

**What the Blood build passed:**

- The [smoke test](eng/smoke.ps1) opened PNG, JPEG and TIFF files in the installed viewer. It read the live PNG decoder's Windows token and verified an AppContainer with **0 capabilities**. It then waited for the idle decoder to exit and rotated the still-visible picture in both directions.
- Regression tests cover the codecs, image transforms and viewer/decoder protocol. They include error handling for truncated GIF, JPEG and JPEG XL data, oversized JPEG XL dimensions, incorrect buffer sizes and invalid handles. These are not CVE tests.

**Security corpus status:** The IrfanView-related corpus was rerun against the Blood port on 2026-12-31:

- **3,355 public corpus files** from bmpsuite, PngSuite, Pillow, image-rs and go-fuzz: 1,837 accepted, 1,518 refused, no crashes or calls over 10 seconds.
- **23 reconstructed IrfanView CVE cases and 8 downloaded proof-of-concept files**: none crashed; 19 reconstructed cases and all 8 files were refused, and 4 cases were handled without crashing.
- **Generated mutations**: a 10-minute run found one contained decoder crash in a TIFF mutation at the PNG-save stage; a hostile 16,777,248 × 24 WIC raster drove the encoder near the 2 GiB job limit. Saves are now capped at 134,217,728 pixels (512 MiB at 32 bits). The post-fix 10-minute run processed 132,680 mutations across 14 formats with **0 crashes** (76,709 accepted, 55,971 refused).
- **Sandbox probes** denied file, registry, network, process, executable-memory and user-folder DLL access; the clipboard could be opened but exposed no data. **DLL planting** beside the executables or in the current directory did not load `USERENV`, `dwmapi`, `UxTheme` or `WS2_32`. A fake decoder returning out-of-range statuses or sizes, short replies, early exits or hanging did not crash the viewer; the 60-second call limit ended the hung call.

These checks establish specific behavior and containment, not immunity to IrfanView CVEs or other vulnerabilities.

## Building

Install Visual Studio 2022 or newer with the Desktop development with C++ workload for the Windows SDK, linker and redistributable runtime. Packaging also needs the .NET 10 SDK. There are no C++ application sources.

```powershell
./eng/get-tools.ps1            # downloads the Blood compiler and LLVM
./build.ps1
./eng/test.ps1
./eng/smoke.ps1
./eng/package.ps1
```

`build.ps1` runs the viewer's input tests before replacing the executable. They cover all 65,536 mouse-wheel encodings, partial wheel movements and scrolling past both ends of the thumbnail grid. This is a build-time check, not a proof by the type checker.

To measure your own files, use absolute paths. `bench` launches and closes the viewers; `compare` runs the codecs directly **outside the sandbox**, so use only trusted benchmark images.

```powershell
$env:BLOOD_CC = (Resolve-Path .tools/llvm/bin/clang.exe).Path
./.tools/blood/bin/blood.exe build bench.main --release --frozen -o build/bench.exe
./.tools/blood/bin/blood.exe build compare.main --release --frozen -o build/compare.exe
./build/bench.exe 5 C:\Photos\picture.jpg "$PWD\build\coverslip.exe" `
    "$env:ProgramFiles\IrfanView\i_view64.exe" /hide=7 '/display=(,,1200,800,100,0,0)' /ini=C:\Temp\iv-bench
./tools/measure.ps1 -Files C:\Photos\picture.jpg -Runs 1 -SampleMs 3000
./build/compare.exe C:\Photos\picture.heic C:\Photos\picture.avif
```

For the matched comparison, use a 960 × 720 still and a separate `C:\Temp\iv-bench\i_view64.ini` with `CRW_Preview=0` and `CRW_HALF=0` under `[Plugins]`. Switches apply to the viewer immediately before them. Adjust IrfanView's `/display` height until the reported client sizes match. The menu bar added after 0.1.0, Windows scaling and saved window sizes can affect them.

## License

[MIT](LICENSE). See [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) for the software it contains.
