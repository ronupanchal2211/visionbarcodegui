# VisionBarcodeGui — reference GUI for the VisionBarcode DLL

A small, self-contained Win32 application that demonstrates the **correct** way to
drive `VisionBarcodeC.dll`. It exists because the third-party `CameraConnect` GUI was
mis-configured (defaulted to "Data Matrix" and forced an ROI). This app is a clean,
known-good baseline you can run, compare against, and copy integration code from.

## What it does
- **Open Image...** — load a BMP/PNG/JPG/TIFF and decode the **full image**.
- **Batch Folder...** — decode every image in a folder; writes `vision_batch_results.txt`.
- **Type** dropdown — defaults to **Any** (decodes DataMatrix + QR + 1D). Also Data Matrix / QR Code / 1D.
- **Preset** dropdown — Fast / Robust (default) / Bulk.
- Shows decoded **text, format, center, orientation**, and the **ISO 15415 grade** for DataMatrix.
- Live image preview on the left.

## Why it works (the things that broke the other GUI)
1. Barcode type **defaults to "Any"**, not "Data Matrix".
2. Decodes the **whole frame** — no forced ROI.
3. Passes the GDI+ 32bpp buffer **directly** to `vb_decode_ex` as `VB_PIX_BGRA8`
   with the real `rowStride` (no manual grayscale, handles negative stride).
4. Loads `VisionBarcodeC.dll` next to the .exe, then falls back to `E:\Decoder`.

## Build
Requires CMake + Visual Studio (any 2019/2022/2026 toolset) and the VisionBarcode
dist package (defaults to `E:/Projects/VisionBarcodeLib/dist/VisionBarcode-1.2.0-x64`).

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
# or point at a different dist:
cmake -S . -B build -A x64 -DVB_DIST="C:/path/to/VisionBarcode-1.2.0-x64"
cmake --build build --config Release
```

Output: `build/Release/VisionBarcodeGui.exe` (the DLL is copied next to it automatically).

## Integration snippet (the core of `main.cpp`)
```cpp
vb_options opt; vb_options_default(&opt);
opt.type = VB_ANY;          // decode everything
opt.maxSymbols = 1;         // or N for bulk
opt.minSymbolPx = 30;

vb_barcode out[1];
int n = vb_decode_ex(bgraPixels, width, height, width*4, VB_PIX_BGRA8, &opt, out, 1);
// n>0 => out[0].format, out[0].text, out[0].corners
```
