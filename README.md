# VisionBarcodeGui — reference GUI for the VisionBarcode DLL

A small, self-contained Win32 application that demonstrates the **correct** way to
drive `VisionBarcodeC.dll`. It exists because the third-party `CameraConnect` GUI was
mis-configured (defaulted to "Data Matrix" and forced an ROI). This app is a clean,
known-good baseline you can run, compare against, and copy integration code from.

## What it does
- **Open Image...** — load a single BMP/PNG/JPG/TIFF and decode it.
- **Load Folder...** — load every image in a folder and show the first one.
- **Inspect** — **automatically runs through every loaded image**, decoding each one
  (only the ROI crop if one is drawn), updating the preview live, and at the end
  **writes `vision_inspect_results.txt`** into the folder with per-image results plus
  totals (total / accepted / rejected / average time / grade distribution).
- **ROI** — drag a rectangle on the preview; only that crop is sent to the library.
  **Clear ROI** reverts to full-image. The ROI persists across images so you can
  step a whole bank decoding the same region.
- **Type** dropdown — defaults to **Any** (DataMatrix + QR + 1D). Also Data Matrix / QR Code / 1D.
- **Preset** dropdown — Fast / Robust (default) / Bulk.
- Each inspect shows decoded **text, format, center, orientation**, **decode time (ms)**,
  and the **ISO 15415 grade** for DataMatrix.
- Live image preview on the left with the ROI drawn.

## Inspect workflow
1. **Load Folder...** → first image appears in the preview.
2. (optional) drag an ROI on the preview (applied to every image).
3. Click **Inspect** → it auto-steps through all images, decoding each (ROI only if set),
   updating the preview live, and writes `vision_inspect_results.txt` in the folder.
4. The results pane shows the summary (total / accepted / rejected / average time /
   grade counts) followed by the per-image lines.

### Report format (`vision_inspect_results.txt`)
```
================ VisionBarcode inspection report ================
Folder      : E:\ImageBank\...
ROI: full image
Type        : Any
----------------------------------------------------------------
Total images: 102
Accepted    : 95
Rejected    : 7
Total time  : 412.83 ms
Average time: 4.05 ms
Grades      : A=80  B=10  C=4  D=1  F=0   (graded 95)
================================================================

[OK]  ...\img001.bmp  (3.91 ms)  DataMatrix  grade=A  =>  <decoded text>
[NO]  ...\img002.bmp  (6.10 ms)
...
```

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
