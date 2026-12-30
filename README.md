# Coverslip

A light and safe image viewer for Windows 11, named after the thin square of glass laid over a sample under a microscope.

- **Light:** a few megabytes on disk. It keeps only the pixels on screen, even for a 500 MB scan.
- **Safe:** images are decoded in a separate process that has no access to your files or the network.
- **Formats:** JPEG, PNG, WebP, GIF, TIFF, BMP, JPEG XL, QOI, PPM and TGA are built in. HEIC, AVIF and camera RAW use Windows' own codecs, some of which are free downloads from the Microsoft Store.
- **Editing:** crop, resize, rotate, copy, paste and save. JPEGs are rotated without loss where their size allows it.
- **Batches:** convert, resize and rename whole folders.

It needs a 64-bit processor with AVX2.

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

To open images with Coverslip by default, choose it in Windows Settings under Apps > Default apps. For the portable version, run `coverslip.exe --register` first; `--unregister` undoes that.

## Building

You need Visual Studio 2022 or newer with C++, and the .NET SDK for the installer.

```powershell
./eng/get-tools.ps1            # downloads the Blood compiler and LLVM
./build.ps1
./eng/test.ps1
./eng/smoke.ps1
./eng/package.ps1
```

The image codecs in `codec/` are written in [Blood](https://github.com/anomalyco/blood). The rest is C++.

## License

[MIT](LICENSE). See [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) for the software it contains.
