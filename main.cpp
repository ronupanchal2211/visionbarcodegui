// VisionBarcodeGui — a clean, self-contained reference GUI for the VisionBarcode DLL.
//
// Purpose: a known-good Win32 application that demonstrates correct integration of
// VisionBarcodeC.dll. It loads an image (BMP/PNG/JPG/TIFF via GDI+), passes the
// pixel buffer DIRECTLY to vb_decode_ex (no manual grayscale), and shows the
// decoded text, format, corners and (for DataMatrix) the ISO 15415 grade.
//
// It also supports batch decoding a whole folder and writing a summary report.
//
// Key correctness points (the things that broke other GUIs):
//   * Barcode type defaults to "Any" -> decodes DataMatrix + QR + 1D out of the box.
//   * Decodes the FULL image (no forced ROI).
//   * Passes the GDI+ 32bpp buffer as VB_PIX_BGRA8 with the real rowStride.
//   * Loads VisionBarcodeC.dll next to the exe, then falls back to E:\Decoder.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <gdiplus.h>

#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>

#include "VisionBarcodeC.h"

#include <cstdio>
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

// which loader the last LoadImageBgra used — surfaced in the report for diagnosis
static const char* g_lastLoader = "?";

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

// ------------------------------ DLL binding ------------------------------
namespace {

using VbOptionsDefaultFn   = void    (VB_CALL*)(vb_options*);
using VbDecodeExFn         = int32_t (VB_CALL*)(const uint8_t*, int32_t, int32_t, int32_t, int32_t, const vb_options*, vb_barcode*, int32_t);
using VbGradeDatamatrixExFn= int32_t (VB_CALL*)(const uint8_t*, int32_t, int32_t, int32_t, int32_t, vb_grade*);
using VbVersionFn          = const char* (VB_CALL*)();

struct VisionApi {
    HMODULE module = nullptr;
    VbOptionsDefaultFn    optionsDefault = nullptr;
    VbDecodeExFn          decodeEx = nullptr;
    VbGradeDatamatrixExFn gradeEx = nullptr;
    VbVersionFn           version = nullptr;
    std::wstring          path;
    std::string           loadError;
    bool ok = false;
};

VisionApi g_api;

void LoadVisionApi() {
    const wchar_t* candidates[] = {
        L"VisionBarcodeC.dll",
        L"E:\\Decoder\\VisionBarcodeC.dll",
    };
    for (const wchar_t* c : candidates) {
        g_api.module = LoadLibraryW(c);
        if (g_api.module) { g_api.path = c; break; }
    }
    if (!g_api.module) {
        g_api.loadError = "Could not load VisionBarcodeC.dll (looked next to the .exe and in E:\\Decoder).";
        return;
    }
    g_api.optionsDefault = reinterpret_cast<VbOptionsDefaultFn>(GetProcAddress(g_api.module, "vb_options_default"));
    g_api.decodeEx       = reinterpret_cast<VbDecodeExFn>(GetProcAddress(g_api.module, "vb_decode_ex"));
    g_api.gradeEx        = reinterpret_cast<VbGradeDatamatrixExFn>(GetProcAddress(g_api.module, "vb_grade_datamatrix_ex"));
    g_api.version        = reinterpret_cast<VbVersionFn>(GetProcAddress(g_api.module, "vb_version"));
    if (!g_api.optionsDefault || !g_api.decodeEx || !g_api.gradeEx || !g_api.version) {
        g_api.loadError = "VisionBarcodeC.dll is missing required exports (need v1.2.0+: vb_decode_ex, vb_grade_datamatrix_ex).";
        return;
    }
    g_api.ok = true;
}

// ------------------------------ helpers ------------------------------

std::string GradeLetter(int overall) {
    switch (overall) { case 4: return "A"; case 3: return "B"; case 2: return "C";
                       case 1: return "D"; case 0: return "F"; default: return "?"; }
}

std::string Narrow(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

// Loads an image into a tightly-packed top-down BGRA buffer.
//
// PRIMARY path: stb_image, 1-channel grayscale — the SAME loader the CLI / library
// examples use (vb_cli: stbi_load(..., 1)). This guarantees the GUI feeds the
// decoder byte-for-byte the same pixels as the command line. (GDI+ applies its own
// color management / palette handling, which produced slightly different grayscale
// on some 8-bit BMPs and made the GUI reject codes the command decoded.)
// We build BGRA with R=G=B=gray so the rest of the GUI pipeline is unchanged;
// vb_decode_ex's BGRA->luma then reproduces exactly that gray.
// FALLBACK: GDI+ for anything stb can't read (e.g. some TIFF variants).
bool LoadImageBgra(const std::wstring& path, std::vector<uint8_t>& out, int& w, int& h) {
    // read the whole file (wide path) then decode from memory
    if (FILE* fp = _wfopen(path.c_str(), L"rb")) {
        fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
        if (sz > 0) {
            std::vector<uint8_t> raw((size_t)sz);
            size_t rd = fread(raw.data(), 1, (size_t)sz, fp);
            fclose(fp);
            if (rd == (size_t)sz) {
                int ch = 0;
                uint8_t* g = stbi_load_from_memory(raw.data(), (int)sz, &w, &h, &ch, 1);
                if (g && w > 0 && h > 0) {
                    out.resize((size_t)w * h * 4);
                    for (size_t i = 0, n = (size_t)w * h; i < n; ++i) {
                        uint8_t v = g[i];
                        out[i*4+0] = v; out[i*4+1] = v; out[i*4+2] = v; out[i*4+3] = 255;
                    }
                    stbi_image_free(g);
                    g_lastLoader = "stb";
                    return true;
                }
                if (g) stbi_image_free(g);
            }
        } else fclose(fp);
    }
    // ---- fallback: GDI+ ----
    Gdiplus::Bitmap bmp(path.c_str());
    if (bmp.GetLastStatus() != Gdiplus::Ok) return false;
    w = (int)bmp.GetWidth();
    h = (int)bmp.GetHeight();
    if (w <= 0 || h <= 0) return false;

    Gdiplus::Rect rect(0, 0, w, h);
    Gdiplus::BitmapData bd{};
    if (bmp.LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bd) != Gdiplus::Ok)
        return false;

    out.resize((size_t)w * h * 4);
    const uint8_t* scan0 = reinterpret_cast<const uint8_t*>(bd.Scan0);
    for (int y = 0; y < h; ++y) {
        const uint8_t* src = scan0 + (intptr_t)y * bd.Stride; // Stride may be negative
        memcpy(out.data() + (size_t)y * w * 4, src, (size_t)w * 4);
    }
    bmp.UnlockBits(&bd);
    g_lastLoader = "gdi";
    return true;
}

vb_symbol_type ResolveType(int comboIndex) {
    switch (comboIndex) {
        case 1: return VB_DATAMATRIX;
        case 2: return VB_QRCODE;
        case 3: return VB_LINEAR1D;
        default: return VB_ANY; // index 0
    }
}

// Returns true if a decoded barcode's format string belongs to the requested symbol type.
// Used to filter VB_ANY results when the timeout workaround is active.
bool FormatMatchesType(const char* fmt, vb_symbol_type t) {
    if (t == VB_ANY) return true;
    std::string f(fmt);
    if (t == VB_DATAMATRIX) return f == "DataMatrix";
    if (t == VB_QRCODE)     return f == "QRCode" || f == "MicroQRCode" || f == "RMQRCode";
    if (t == VB_LINEAR1D)   return f != "DataMatrix" && f != "QRCode" &&
                                   f != "MicroQRCode" && f != "RMQRCode";
    return true;
}

// One decoded symbol's outline (4 corners) + short label, for the preview
// overlay. Coordinates are in DECODE-BUFFER space; the caller offsets them to
// full-image space when an ROI crop was used.
struct SymBox {
    float x[4] = {0,0,0,0};
    float y[4] = {0,0,0,0};
    std::string label;        // e.g. "1", "2" (draw order matches the report)
    bool isDataMatrix = false;
};

struct DecodeOutput {
    bool ok = false;
    std::string report;              // multi-line, UTF-8
    int symbolCount = 0;
    double timeMs = 0.0;             // decode wall time
    std::string firstText;           // text of the first symbol
    std::string firstFormat;         // format of the first symbol
    int gradeOverall = -1;           // 0..4 for DataMatrix, -1 = n/a
    std::vector<SymBox> boxes;       // per-symbol outlines (buffer space)
    bool timeoutWorkaroundActive = false; // true when VB_ANY+filter was used
};

// Crop a packed BGRA buffer to an image-space rectangle (clamped). Returns false
// if the rectangle does not overlap the image.
bool CropBgra(const std::vector<uint8_t>& src, int w, int h, RECT roi,
              std::vector<uint8_t>& out, int& ow, int& oh) {
    int x0 = std::max(0, (int)std::min(roi.left, roi.right));
    int y0 = std::max(0, (int)std::min(roi.top, roi.bottom));
    int x1 = std::min(w, (int)std::max(roi.left, roi.right));
    int y1 = std::min(h, (int)std::max(roi.top, roi.bottom));
    ow = x1 - x0; oh = y1 - y0;
    if (ow < 4 || oh < 4) return false;
    out.resize((size_t)ow * oh * 4);
    for (int y = 0; y < oh; ++y) {
        const uint8_t* s = src.data() + ((size_t)(y0 + y) * w + x0) * 4;
        memcpy(out.data() + (size_t)y * ow * 4, s, (size_t)ow * 4);
    }
    return true;
}

// Decode time budget (ms) read from the GUI's "Timeout (ms)" box before each
// decode; 0 = no limit. Declared here so DecodeBuffer (above the GUI globals)
// can apply it.
int g_decodeTimeoutMs = 0;

DecodeOutput DecodeBuffer(const std::vector<uint8_t>& bgra, int w, int h,
                          int typeIndex, int presetIndex /*0 fast,1 robust,2 bulk*/) {
    DecodeOutput r;
    if (!g_api.ok) { r.report = g_api.loadError; return r; }

    vb_options opt{};
    g_api.optionsDefault(&opt);
    const vb_symbol_type requestedType = ResolveType(typeIndex);
    const bool fast = (presetIndex == 0);
    const bool bulk = (presetIndex == 2);
    opt.maxSymbols      = bulk ? 16 : 1;
    opt.tryRotate       = 1;
    opt.tryInvert       = 1;
    opt.tryDownscale    = 1;
    opt.tryHarder       = fast ? 0 : 1;
    opt.upscaleFallback = fast ? 0 : 1;
    opt.qrRectify       = fast ? 0 : 1;
    opt.erasureRecovery = (!fast && !bulk) ? 1 : 0;
    opt.exhaustiveBulk  = bulk ? 1 : 0;
    opt.threads         = 0;
    opt.minSymbolPx     = 30;
    opt.timeoutMs       = g_decodeTimeoutMs;   // 0 = no limit

    // NOTE (2026-06-11): the old "timeout workaround" decoded single-type requests
    // as VB_ANY whenever a timeout was set, then filtered. That is now REMOVED: the
    // DLL honours opt.timeoutMs for single-type searches too (BarcodeReader sets the
    // decode deadline regardless of type), and — critically — the VB_ANY path BYPASSES
    // the type-specific fast path + region recovery (e.g. the QR-only region recovery
    // that decodes borderline F-grade QR). Forcing VB_ANY made the GUI run the slow
    // multi-type ladder to the timeout and reject QR that `vb_cli --type qr` decodes
    // in ~20 ms. Decoding with the actual requested type makes the GUI match the CLI.
    const bool timeoutWorkaround = false;
    opt.type = (int32_t)requestedType;
    // NOTE: do NOT raise maxSymbols in workaround mode. Keeping maxSymbols=1 makes
    // the DLL stop as soon as it finds the first barcode (any type). We then filter
    // to the requested type. Raising it to e.g. 4 would make the DLL keep scanning
    // for more barcodes until the timeout expires — the exact slowness we are fixing.

    const int32_t stride = w * 4; // packed BGRA
    std::vector<vb_barcode> res(bulk ? 16 : 1);

    LARGE_INTEGER freq, t0, t1;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    const int n = g_api.decodeEx(bgra.data(), w, h, stride, VB_PIX_BGRA8,
                                 &opt, res.data(), (int32_t)res.size());
    QueryPerformanceCounter(&t1);
    r.timeMs = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;

    if (n < 0)  { r.report = "vb_decode_ex returned -1 (invalid arguments)."; return r; }

    // When the workaround fired, compact the result array to only the requested type.
    int effectiveN = n;
    if (timeoutWorkaround && n > 0) {
        int kept = 0;
        for (int i = 0; i < n; ++i)
            if (FormatMatchesType(res[i].format, requestedType))
                res[kept++] = res[i];
        effectiveN = kept;
        r.timeoutWorkaroundActive = true;
    }

    if (effectiveN == 0) {
        r.report = "No barcode decoded.";
        if (timeoutWorkaround && n > 0)
            r.report += " (other symbol types found but filtered out by type selection)";
        return r;
    }

    r.ok = true;
    r.symbolCount = effectiveN;
    r.firstText = res[0].text;
    r.firstFormat = res[0].format;
    for (int i = 0; i < effectiveN; ++i) {
        const vb_barcode& b = res[i];
        SymBox box;
        for (int k = 0; k < 4; ++k) { box.x[k] = b.corners[k*2]; box.y[k] = b.corners[k*2+1]; }
        box.label = std::to_string(i + 1);
        box.isDataMatrix = (std::string(b.format) == "DataMatrix");
        r.boxes.push_back(box);

        r.report += "[" + std::to_string(i + 1) + "] " + b.format + "\r\n";
        r.report += "    Text: " + std::string(b.text) + "\r\n";
        r.report += "    Center: (" + std::to_string((int)b.centerX) + ", " +
                    std::to_string((int)b.centerY) + ")  orient=" +
                    std::to_string(b.orientationDeg) + "deg  mirrored=" +
                    std::to_string(b.mirrored) + "\r\n";

        // Grading is skipped in Bulk mode (decode-only: many codes, fast).
        if (!bulk && std::string(b.format) == "DataMatrix") {
            // Grade ONLY this symbol's region. Grading the full frame re-locates
            // the most-prominent DM across all pixels on every call — seconds each
            // on a 20 MP frame, x N symbols = the GUI hangs ~1 min. Cropping to the
            // symbol's bbox (+ quiet-zone margin) makes each grade fast AND grades
            // the correct per-symbol code (the full-frame call graded the same
            // dominant symbol every time).
            float minx=b.corners[0],miny=b.corners[1],maxx=b.corners[0],maxy=b.corners[1];
            for (int k = 1; k < 4; ++k) {
                minx = std::min(minx, (float)b.corners[k*2]);   maxx = std::max(maxx, (float)b.corners[k*2]);
                miny = std::min(miny, (float)b.corners[k*2+1]); maxy = std::max(maxy, (float)b.corners[k*2+1]);
            }
            const int sym = (int)std::max(maxx-minx, maxy-miny);
            const int mg  = std::max(40, sym/3);
            RECT gb{ (LONG)minx-mg, (LONG)miny-mg, (LONG)maxx+mg, (LONG)maxy+mg };
            std::vector<uint8_t> gcrop; int gcw=0, gch=0;
            vb_grade g{};
            int gr = CropBgra(bgra, w, h, gb, gcrop, gcw, gch)
                       ? g_api.gradeEx(gcrop.data(), gcw, gch, gcw*4, VB_PIX_BGRA8, &g)
                       : g_api.gradeEx(bgra.data(), w, h, stride, VB_PIX_BGRA8, &g);
            if (gr == 1 && g.valid) {
                if (i == 0) r.gradeOverall = g.overall;
                r.report += "    Grade: " + GradeLetter(g.overall) + " (" +
                            std::to_string(g.overall) + "/4)  " +
                            std::to_string(g.rows) + "x" + std::to_string(g.cols) +
                            "  SC=" + std::to_string(g.symbolContrast) +
                            " MOD=" + std::to_string(g.modulation) +
                            " FPD=" + std::to_string(g.fixedPatternDamage) +
                            " UEC=" + std::to_string(g.unusedErrorCorrection) + "\r\n";
            }
        }
    }
    return r;
}

// ------------------------------ GUI ------------------------------

enum {
    IDC_OPEN = 1001, IDC_LOADFOLDER, IDC_INSPECT, IDC_TYPE, IDC_PRESET, IDC_RESULTS,
    IDC_PATH, IDC_PREVIEW, IDC_CLEARROI, IDC_ROISTATUS, IDC_TIMEOUT,
    IDC_PREV = 1012, IDC_NEXT = 1013, IDC_DECODE = 1014
};

HWND g_hType = nullptr, g_hPreset = nullptr, g_hResults = nullptr, g_hPath = nullptr;
HWND g_hRoiStatus = nullptr, g_hInspect = nullptr, g_hTimeout = nullptr;
HWND g_hPrev = nullptr, g_hNext = nullptr, g_hDecode = nullptr;
HWND g_hMain = nullptr;   // top-level window (for preview invalidation after decode)

// Read the "Timeout (ms)" box (0/blank/invalid => no limit) into g_decodeTimeoutMs.
inline void RefreshTimeout() {
    if (!g_hTimeout) { g_decodeTimeoutMs = 0; return; }
    wchar_t buf[32] = {0};
    GetWindowTextW(g_hTimeout, buf, 31);
    int v = _wtoi(buf);
    g_decodeTimeoutMs = v > 0 ? v : 0;
}

// Preview rectangle and a flicker-free (no-erase) invalidate of just that area.
inline RECT PreviewRect(HWND hwnd) { RECT rc; GetClientRect(hwnd, &rc); return RECT{ 10, 110, 410, rc.bottom - 10 }; }
inline void InvalidatePreview(HWND hwnd) { RECT r = PreviewRect(hwnd); InvalidateRect(hwnd, &r, FALSE); }
std::vector<uint8_t> g_curBgra; int g_curW = 0, g_curH = 0;
std::wstring g_curPath;

// Downscaled preview cache. Drawing the full 20 MP bitmap with HighQualityBicubic
// on every WM_PAINT costs ~1-2 s; a decode triggers two repaints, adding several
// seconds. We downscale ONCE per image load into a small buffer and blit that.
std::vector<uint8_t> g_pvBgra; int g_pvCW = 0, g_pvCH = 0;
void BuildPreviewCache() {
    g_pvBgra.clear(); g_pvCW = g_pvCH = 0;
    if (g_curBgra.empty()) return;
    const int MAXD = 1200;                 // cache no larger than this on either side
    int s = 1;
    while (g_curW / s > MAXD || g_curH / s > MAXD) ++s;   // integer downsample factor
    const int cw = std::max(1, g_curW / s), ch = std::max(1, g_curH / s);
    g_pvBgra.resize((size_t)cw * ch * 4);
    for (int y = 0; y < ch; ++y) {
        const uint8_t* srow = g_curBgra.data() + (size_t)(y * s) * g_curW * 4;
        uint8_t* d = g_pvBgra.data() + (size_t)y * cw * 4;
        for (int x = 0; x < cw; ++x) {
            const uint8_t* sp = srow + (size_t)(x * s) * 4;
            d[x*4] = sp[0]; d[x*4+1] = sp[1]; d[x*4+2] = sp[2]; d[x*4+3] = sp[3];
        }
    }
    g_pvCW = cw; g_pvCH = ch;
}

// Folder inspection queue: images loaded from a folder, stepped one-by-one.
std::vector<std::wstring> g_files;
int g_idx = -1;   // index of the currently displayed image (-1 = none)

// Timer-paced inspection run state (so each image is visibly shown one by one).
bool        g_running = false;
int         g_runIdx = 0;
int         g_runTi = 0, g_runPi = 0;
int         g_accepted = 0, g_rejected = 0;
double      g_totalMs = 0.0;
int         g_gradeCount[5] = { 0, 0, 0, 0, 0 };  // F,D,C,B,A
int         g_gradeGraded = 0;
std::string g_rows;
std::string g_roiHdr;
const UINT  INSPECT_TIMER = 1;
const UINT  INSPECT_INTERVAL_MS = 400;   // visible pace per image

void UpdateInspectButton();   // forward declaration
void UpdateNavButtons();      // forward declaration
bool ShowFolderImage(HWND);   // forward declaration

// ROI in IMAGE pixel coordinates; applied to single + batch decode when valid.
RECT g_roiImg{ 0, 0, 0, 0 };
bool g_roiValid = false;

// Preview transform (image -> client) computed in PaintPreview, used for mouse mapping.
double g_pvScale = 1.0;
int    g_pvDx = 0, g_pvDy = 0;       // top-left of drawn image in client coords
RECT   g_pvArea{ 0, 0, 0, 0 };       // preview frame in client coords

// Active mouse drag (client coords).
bool   g_dragging = false;
POINT  g_dragStart{ 0, 0 }, g_dragCur{ 0, 0 };

// Decoded-symbol outlines in FULL-IMAGE space, drawn over the preview so each
// decoded DataMatrix is boxed and numbered (bulk DataMatrix view).
std::vector<SymBox> g_overlays;

void UpdateRoiStatus() {
    wchar_t buf[160];
    if (g_roiValid)
        swprintf(buf, 160, L"ROI: %ld,%ld  %ldx%ld px  (decodes ROI only)",
                 g_roiImg.left, g_roiImg.top,
                 g_roiImg.right - g_roiImg.left, g_roiImg.bottom - g_roiImg.top);
    else
        swprintf(buf, 160, L"ROI: none (decodes full image). Drag on the preview to set one.");
    if (g_hRoiStatus) SetWindowTextW(g_hRoiStatus, buf);
}

void SetResults(const std::string& utf8) {
    SetWindowTextW(g_hResults, Widen(utf8).c_str());
}

std::string FormatMs(double ms) {
    char b[32]; snprintf(b, sizeof(b), "%.2f ms", ms); return b;
}

// Decode the currently loaded image, cropping to the ROI if one is set.
DecodeOutput DecodeCurrentWithRoi(int ti, int pi, std::string& roiLine) {
    const std::vector<uint8_t>* buf = &g_curBgra;
    int useW = g_curW, useH = g_curH;
    int cropOx = 0, cropOy = 0;        // crop origin in full-image space
    std::vector<uint8_t> cropped;
    roiLine = "ROI: full image\r\n";
    if (g_roiValid) {
        // Expand the ROI by a margin of surrounding pixels so the symbol keeps
        // its QUIET ZONE. A tight crop cuts the clear border the finder pattern
        // needs -> the detector can't localize -> it escalates the whole ladder
        // (~200 ms). With a margin it decodes natively in ~10 ms.
        const int rw = g_roiImg.right - g_roiImg.left, rh = g_roiImg.bottom - g_roiImg.top;
        const int mx = std::max(60, rw / 3), my = std::max(60, rh / 3);
        RECT roiPad{ g_roiImg.left - mx, g_roiImg.top - my,
                     g_roiImg.right + mx, g_roiImg.bottom + my };
        if (CropBgra(g_curBgra, g_curW, g_curH, roiPad, cropped, useW, useH)) {
            buf = &cropped;
            cropOx = std::max(0, (int)roiPad.left);   // matches CropBgra's clamp origin
            cropOy = std::max(0, (int)roiPad.top);
            roiLine = "ROI: " + std::to_string(g_roiImg.left) + "," + std::to_string(g_roiImg.top) +
                      "  " + std::to_string(rw) + "x" + std::to_string(rh) +
                      " px (+quiet-zone margin)\r\n";
        } else {
            roiLine = "ROI: invalid (too small / off image) — decoded full image\r\n";
        }
    }
    DecodeOutput o = DecodeBuffer(*buf, useW, useH, ti, pi);  // cropped outlives the decode call

    // Publish symbol outlines in full-image space for the preview overlay.
    g_overlays.clear();
    for (SymBox b : o.boxes) {
        for (int k = 0; k < 4; ++k) { b.x[k] += cropOx; b.y[k] += cropOy; }
        g_overlays.push_back(b);
    }
    return o;
}

void DoDecodeCurrent(const std::string& prefix = "") {
    if (g_curBgra.empty()) { SetResults("Open an image or load a folder first."); return; }
    RefreshTimeout();
    int ti = (int)SendMessageW(g_hType, CB_GETCURSEL, 0, 0);
    int pi = (int)SendMessageW(g_hPreset, CB_GETCURSEL, 0, 0);

    std::string roiLine;
    DecodeOutput o = DecodeCurrentWithRoi(ti, pi, roiLine);
    // Build timeout status line
    std::string tmoLine;
    if (g_decodeTimeoutMs > 0) {
        tmoLine = "Timeout: " + std::to_string(g_decodeTimeoutMs) + " ms";
        if (o.timeoutWorkaroundActive)
            tmoLine += "  [workaround: decoded as Any, filtered by type]";
        if (o.timeMs > (double)g_decodeTimeoutMs + 100.0)
            tmoLine += "  ⚠ actual time " + FormatMs(o.timeMs) +
                       " exceeded budget — DLL soft limit may not apply here";
        tmoLine += "\r\n";
    } else {
        tmoLine = "Timeout: none (unlimited)\r\n";
    }

    std::string header = prefix;
    header += "File: " + Narrow(g_curPath) + "\r\n";
    header += "Size: " + std::to_string(g_curW) + " x " + std::to_string(g_curH) + "\r\n";
    header += roiLine;
    header += tmoLine;
    header += "Time: " + FormatMs(o.timeMs) + "\r\n";
    header += std::string("Result: ") + (o.ok ? "DECODED " + std::to_string(o.symbolCount) : "NO READ") + "\r\n";
    header += "------------------------------------------------------------\r\n";
    SetResults(header + o.report);
    if (g_hMain) InvalidatePreview(g_hMain);   // redraw decoded-symbol overlays
}

void DoOpenImage(HWND hwnd) {
    if (g_running) { KillTimer(hwnd, INSPECT_TIMER); g_running = false; }
    wchar_t file[MAX_PATH] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"Images\0*.bmp;*.png;*.jpg;*.jpeg;*.tif;*.tiff\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return;

    if (!LoadImageBgra(file, g_curBgra, g_curW, g_curH)) {
        SetResults("Failed to load image (unsupported or corrupt file).");
        g_curBgra.clear();
        g_overlays.clear();
        return;
    }
    g_curPath = file;
    BuildPreviewCache();
    g_files.clear();          // leave folder-stepping mode
    g_idx = -1;
    UpdateInspectButton();
    UpdateNavButtons();
    SetWindowTextW(g_hPath, file);
    g_overlays.clear();
    InvalidatePreview(hwnd);
    SetResults("Image loaded. Click \"Decode\" to decode it, or draw an ROI first.\r\n"
               "File: " + Narrow(file));
}

bool ListImagesInFolder(const std::wstring& dir, std::vector<std::wstring>& out) {
    const wchar_t* exts[] = { L"\\*.bmp", L"\\*.png", L"\\*.jpg", L"\\*.jpeg", L"\\*.tif", L"\\*.tiff" };
    for (const wchar_t* e : exts) {
        WIN32_FIND_DATAW fd{};
        std::wstring pat = dir + e;
        HANDLE h = FindFirstFileW(pat.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                out.push_back(dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return !out.empty();
}

void UpdateInspectButton() {
    if (!g_hInspect) return;
    wchar_t buf[64];
    if (g_running)
        swprintf(buf, 64, L"Stop  (%d/%d)", g_runIdx + 1, (int)g_files.size());
    else if (!g_files.empty())
        swprintf(buf, 64, L"Inspect  (%d)", (int)g_files.size());
    else
        swprintf(buf, 64, L"Inspect");
    SetWindowTextW(g_hInspect, buf);
    // Inspect is for folder-batch mode only; Decode handles single images.
    EnableWindow(g_hInspect, (g_running || !g_files.empty()) ? TRUE : FALSE);
}

void UpdateNavButtons() {
    if (!g_hPrev || !g_hNext || !g_hDecode) return;
    const bool hasFolderImgs = !g_files.empty();
    EnableWindow(g_hPrev,   (!g_running && hasFolderImgs && g_idx > 0)                          ? TRUE : FALSE);
    EnableWindow(g_hNext,   (!g_running && hasFolderImgs && g_idx + 1 < (int)g_files.size())    ? TRUE : FALSE);
    EnableWindow(g_hDecode, (!g_running && !g_curBgra.empty())                                   ? TRUE : FALSE);
}

// Navigate to the previous / next image in the folder and decode it immediately.
void DoPrev(HWND hwnd) {
    if (g_files.empty() || g_idx <= 0) return;
    --g_idx;
    if (ShowFolderImage(hwnd)) {
        UpdateNavButtons();
        DoDecodeCurrent();
    }
}

void DoNext(HWND hwnd) {
    if (g_files.empty() || g_idx + 1 >= (int)g_files.size()) return;
    ++g_idx;
    if (ShowFolderImage(hwnd)) {
        UpdateNavButtons();
        DoDecodeCurrent();
    }
}

// Load image g_files[g_idx] into the preview (no decode yet).
bool ShowFolderImage(HWND hwnd) {
    if (g_idx < 0 || g_idx >= (int)g_files.size()) return false;
    if (!LoadImageBgra(g_files[g_idx], g_curBgra, g_curW, g_curH)) {
        g_curBgra.clear();
        g_overlays.clear();
        SetResults("Failed to load image: " + Narrow(g_files[g_idx]));
        return false;
    }
    g_curPath = g_files[g_idx];
    BuildPreviewCache();
    wchar_t title[MAX_PATH + 32];
    swprintf(title, MAX_PATH + 32, L"[%d/%d] %s", g_idx + 1, (int)g_files.size(), g_curPath.c_str());
    SetWindowTextW(g_hPath, title);
    UpdateInspectButton();
    UpdateNavButtons();
    InvalidatePreview(hwnd);
    return true;
}

void DoLoadFolder(HWND hwnd) {
    if (g_running) { KillTimer(hwnd, INSPECT_TIMER); g_running = false; }
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"Select a folder of images to inspect";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t dir[MAX_PATH] = L"";
    SHGetPathFromIDListW(pidl, dir);
    CoTaskMemFree(pidl);
    if (!dir[0]) return;

    g_files.clear();
    g_idx = -1;
    if (!ListImagesInFolder(dir, g_files)) {
        UpdateInspectButton();
        SetResults("No images found in folder:\r\n" + Narrow(dir));
        return;
    }
    g_idx = 0;
    ShowFolderImage(hwnd);
    SetResults("Loaded " + std::to_string((int)g_files.size()) +
               " images from:\r\n" + Narrow(dir) +
               "\r\n\r\nNavigation:\r\n"
               "  ← Prev / Next →  : step through images (auto-decodes each).\r\n"
               "  Decode           : decode the current image on demand.\r\n"
               "  Inspect          : run a timed batch pass over all images.\r\n"
               "  Draw on preview  : set an ROI (decoded region only).");
}

std::wstring DirOf(const std::wstring& path) {
    size_t p = path.find_last_of(L"\\/");
    return (p == std::wstring::npos) ? L"." : path.substr(0, p);
}

// Local timestamp "YYYYMMDD_HHMMSS" for unique, non-overwriting report filenames.
std::wstring TimeStamp() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t b[32];
    swprintf(b, 32, L"%04d%02d%02d_%02d%02d%02d",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}

void FinishInspect(HWND hwnd, bool stopped) {
    KillTimer(hwnd, INSPECT_TIMER);
    g_running = false;

    const int total = (int)g_files.size();
    const int processed = g_runIdx;            // images actually inspected
    const double avgMs = processed ? g_totalMs / processed : 0.0;

    std::string summary;
    summary += "================ VisionBarcode inspection report ================\r\n";
    summary += "Folder      : " + (g_files.empty() ? "" : Narrow(DirOf(g_files[0]))) + "\r\n";
    summary += g_roiHdr + "\r\n";
    summary += "Type        : " +
        std::string(g_runTi == 1 ? "Data Matrix" : g_runTi == 2 ? "QR Code" : g_runTi == 3 ? "1D" : "Any") + "\r\n";
    if (stopped) summary += "(stopped early by user)\r\n";
    { const char* v = vb_version(); summary += std::string("DLL         : ") + (v ? v : "?") +
        "   Loader: " + g_lastLoader + "\r\n"; }
    summary += "----------------------------------------------------------------\r\n";
    summary += "Total images: " + std::to_string(total) + "\r\n";
    summary += "Inspected   : " + std::to_string(processed) + "\r\n";
    summary += "Accepted    : " + std::to_string(g_accepted) + "\r\n";
    summary += "Rejected    : " + std::to_string(g_rejected) + "\r\n";
    summary += "Total time  : " + FormatMs(g_totalMs) + "\r\n";
    summary += "Average time: " + FormatMs(avgMs) + "\r\n";
    if (g_gradeGraded > 0) {
        summary += "Grades      : A=" + std::to_string(g_gradeCount[4]) +
                   "  B=" + std::to_string(g_gradeCount[3]) +
                   "  C=" + std::to_string(g_gradeCount[2]) +
                   "  D=" + std::to_string(g_gradeCount[1]) +
                   "  F=" + std::to_string(g_gradeCount[0]) +
                   "   (graded " + std::to_string(g_gradeGraded) + ")\r\n";
    }
    summary += "================================================================\r\n\r\n";

    std::string full = summary + g_rows;
    if (!g_files.empty()) {
        // Timestamped filename so each run is saved separately (never overwritten).
        std::wstring outPath = DirOf(g_files[0]) + L"\\vision_inspect_results_" + TimeStamp() + L".txt";
        HANDLE fh = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            DWORD wr = 0; WriteFile(fh, full.data(), (DWORD)full.size(), &wr, nullptr); CloseHandle(fh);
            full = summary + "Report written to:\r\n" + Narrow(outPath) + "\r\n\r\n" + g_rows;
        }
    }
    SetResults(full);
    UpdateInspectButton();
    UpdateNavButtons();
}

// Process exactly one image (the current g_runIdx) and advance. Called per timer
// tick so the user sees each image appear one by one.
void InspectTick(HWND hwnd) {
    if (!g_running) return;
    const int total = (int)g_files.size();
    if (g_runIdx >= total) { FinishInspect(hwnd, false); return; }

    g_idx = g_runIdx;
    std::string name = Narrow(g_files[g_runIdx]);

    if (!ShowFolderImage(hwnd)) {        // loads + repaints the preview
        g_rejected++;
        g_rows += "[LOAD-FAIL] " + name + "\r\n";
    } else {
        UpdateWindow(hwnd);              // make sure this image is painted now

        std::string roiLine;
        DecodeOutput o = DecodeCurrentWithRoi(g_runTi, g_runPi, roiLine);  // decodes ROI crop
        g_totalMs += o.timeMs;

        std::string gradeStr;
        if (o.gradeOverall >= 0 && o.gradeOverall <= 4) {
            g_gradeCount[o.gradeOverall]++; g_gradeGraded++;
            gradeStr = "  grade=" + GradeLetter(o.gradeOverall);
        }
        if (o.ok) {
            g_accepted++;
            g_rows += "[OK]  " + name + "  (" + FormatMs(o.timeMs) + ")  " +
                      o.firstFormat + gradeStr + "  =>  " + o.firstText + "\r\n";
        } else {
            g_rejected++;
            g_rows += "[NO]  " + name + "  (" + FormatMs(o.timeMs) + ")\r\n";
        }

        // live, current-image-first view
        std::string head = "Inspecting " + std::to_string(g_runIdx + 1) + " / " +
                           std::to_string(total) + "\r\n";
        head += name + "\r\n" + roiLine;
        head += "Time: " + FormatMs(o.timeMs) + "    " +
                (o.ok ? "DECODED" + gradeStr : std::string("NO READ")) + "\r\n";
        head += "Accepted: " + std::to_string(g_accepted) +
                "   Rejected: " + std::to_string(g_rejected) + "\r\n";
        head += "------------------------------------------------------------\r\n";
        SetResults(head + g_rows);
    }

    g_runIdx++;
    UpdateInspectButton();
    if (g_runIdx >= total) FinishInspect(hwnd, false);
}

void StartInspect(HWND hwnd) {
    g_running = true;
    g_runIdx = 0;
    RefreshTimeout();
    g_runTi = (int)SendMessageW(g_hType, CB_GETCURSEL, 0, 0);
    g_runPi = (int)SendMessageW(g_hPreset, CB_GETCURSEL, 0, 0);
    g_accepted = g_rejected = g_gradeGraded = 0;
    g_totalMs = 0.0;
    for (int& c : g_gradeCount) c = 0;
    g_rows.clear();
    g_roiHdr = g_roiValid
        ? ("ROI applied to every image: " + std::to_string(g_roiImg.left) + "," +
           std::to_string(g_roiImg.top) + "  " +
           std::to_string(g_roiImg.right - g_roiImg.left) + "x" +
           std::to_string(g_roiImg.bottom - g_roiImg.top) + " px")
        : "ROI: full image";

    UpdateInspectButton();
    SetTimer(hwnd, INSPECT_TIMER, INSPECT_INTERVAL_MS, nullptr);
    InspectTick(hwnd);   // show/process the first image immediately
}

// Inspect button: starts a paced run over the folder (or toggles Stop). For a
// single open image it just decodes that one.
void DoInspect(HWND hwnd) {
    if (g_running) { FinishInspect(hwnd, true); return; }   // acts as Stop

    if (g_files.empty()) {
        SetResults("Inspect runs a timed batch pass over a folder.\r\n"
                   "Use \"Load Folder...\" to load a folder first.\r\n"
                   "To decode the current single image use the \"Decode\" button.");
        return;
    }
    StartInspect(hwnd);
}

void PaintPreview(HWND hwnd) {
    PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc; GetClientRect(hwnd, &rc);
    const int W = rc.right - rc.left, H = rc.bottom - rc.top;

    // Double-buffer: draw everything into a memory DC, then blit only the
    // invalidated region. Eliminates flicker on each decode / ROI update.
    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP buf = CreateCompatibleBitmap(hdc, W, H);
    HGDIOBJ oldBmp = SelectObject(mem, buf);
    FillRect(mem, &rc, GetSysColorBrush(COLOR_BTNFACE));

    // preview area: left column below controls
    RECT pv{ 10, 110, 410, rc.bottom - 10 };
    g_pvArea = pv;
    FrameRect(mem, &pv, (HBRUSH)GetStockObject(GRAY_BRUSH));

    if (!g_curBgra.empty()) {
        if (g_pvBgra.empty()) BuildPreviewCache();      // safety: ensure cache exists
        Gdiplus::Graphics gfx(mem);
        gfx.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
        // Source from the small cached preview, not the full 20 MP frame.
        Gdiplus::Bitmap bmp(g_pvCW, g_pvCH, g_pvCW * 4, PixelFormat32bppARGB, g_pvBgra.data());
        int aw = pv.right - pv.left - 2, ah = pv.bottom - pv.top - 2;
        double sx = (double)aw / g_curW, sy = (double)ah / g_curH;
        double s = std::min(sx, sy); if (s > 1.0) s = 1.0;
        int dw = (int)(g_curW * s), dh = (int)(g_curH * s);
        int dx = pv.left + 1 + (aw - dw) / 2, dy = pv.top + 1 + (ah - dh) / 2;
        gfx.DrawImage(&bmp, dx, dy, dw, dh);

        // store transform for mouse<->image mapping
        g_pvScale = s; g_pvDx = dx; g_pvDy = dy;

        // draw committed ROI (image coords -> client)
        if (g_roiValid) {
            int rx = dx + (int)(g_roiImg.left   * s);
            int ry = dy + (int)(g_roiImg.top    * s);
            int rr = dx + (int)(g_roiImg.right  * s);
            int rb = dy + (int)(g_roiImg.bottom * s);
            HPEN pen = CreatePen(PS_SOLID, 2, RGB(0, 170, 0));
            HGDIOBJ oldP = SelectObject(mem, pen);
            HGDIOBJ oldB = SelectObject(mem, GetStockObject(NULL_BRUSH));
            Rectangle(mem, rx, ry, rr, rb);
            SelectObject(mem, oldP); SelectObject(mem, oldB); DeleteObject(pen);
        }

        // draw decoded-symbol outlines + numbers (bulk DataMatrix overlay)
        if (!g_overlays.empty()) {
            HPEN pen = CreatePen(PS_SOLID, 2, RGB(255, 40, 40));
            HGDIOBJ oldP = SelectObject(mem, pen);
            HGDIOBJ oldB = SelectObject(mem, GetStockObject(NULL_BRUSH));
            int oldBk = SetBkMode(mem, TRANSPARENT);
            COLORREF oldTx = SetTextColor(mem, RGB(255, 255, 0));
            for (const SymBox& b : g_overlays) {
                POINT pts[4];
                for (int k = 0; k < 4; ++k) {
                    pts[k].x = dx + (int)(b.x[k] * s);
                    pts[k].y = dy + (int)(b.y[k] * s);
                }
                Polygon(mem, pts, 4);
                if (!b.label.empty()) {
                    std::wstring w = Widen(b.label);
                    TextOutW(mem, pts[0].x + 2, pts[0].y - 16, w.c_str(), (int)w.size());
                }
            }
            SetTextColor(mem, oldTx); SetBkMode(mem, oldBk);
            SelectObject(mem, oldP); SelectObject(mem, oldB); DeleteObject(pen);
        }
    }
    // draw live drag rectangle (client coords)
    if (g_dragging) {
        HPEN pen = CreatePen(PS_DOT, 1, RGB(220, 0, 0));
        HGDIOBJ oldP = SelectObject(mem, pen);
        HGDIOBJ oldB = SelectObject(mem, GetStockObject(NULL_BRUSH));
        Rectangle(mem, g_dragStart.x, g_dragStart.y, g_dragCur.x, g_dragCur.y);
        SelectObject(mem, oldP); SelectObject(mem, oldB); DeleteObject(pen);
    }

    // blit only the region that was invalidated
    BitBlt(hdc, ps.rcPaint.left, ps.rcPaint.top,
           ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
           mem, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);

    SelectObject(mem, oldBmp); DeleteObject(buf); DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

// Map a client point to image pixel coords using the stored preview transform.
bool ClientToImage(POINT p, int& ix, int& iy) {
    if (g_curBgra.empty() || g_pvScale <= 0) return false;
    ix = (int)((p.x - g_pvDx) / g_pvScale);
    iy = (int)((p.y - g_pvDy) / g_pvScale);
    ix = std::max(0, std::min(g_curW, ix));
    iy = std::max(0, std::min(g_curH, iy));
    return true;
}

bool PointInPreviewImage(POINT p) {
    if (g_curBgra.empty()) return false;
    int iw = (int)(g_curW * g_pvScale), ih = (int)(g_curH * g_pvScale);
    return p.x >= g_pvDx && p.x <= g_pvDx + iw && p.y >= g_pvDy && p.y <= g_pvDy + ih;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;   // PaintPreview fully repaints (double-buffered) -> no erase flicker
    case WM_CREATE: {
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) {
            HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                     x, y, w, h, hwnd, (HMENU)(intptr_t)id, nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
            return c;
        };
        // Row 1: file / folder buttons, inspect, type, preset, timeout
        mk(L"BUTTON", L"Open Image...", BS_PUSHBUTTON, 10, 10, 100, 28, IDC_OPEN);
        mk(L"BUTTON", L"Load Folder...", BS_PUSHBUTTON, 115, 10, 100, 28, IDC_LOADFOLDER);
        g_hInspect = mk(L"BUTTON", L"Inspect", BS_PUSHBUTTON, 220, 10, 90, 28, IDC_INSPECT);

        mk(L"STATIC", L"Type:", SS_RIGHT, 318, 16, 38, 18, 0);
        g_hType = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 358, 12, 110, 200, IDC_TYPE);
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"Any");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"Data Matrix");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"QR Code");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"1D");
        SendMessageW(g_hType, CB_SETCURSEL, 0, 0); // default Any

        mk(L"STATIC", L"Preset:", SS_RIGHT, 478, 16, 46, 18, 0);
        g_hPreset = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 526, 12, 100, 200, IDC_PRESET);
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Fast");
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Robust");
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Bulk");
        SendMessageW(g_hPreset, CB_SETCURSEL, 1, 0); // default Robust

        mk(L"STATIC", L"Timeout ms:", SS_RIGHT, 636, 16, 74, 18, 0);
        g_hTimeout = mk(L"EDIT", L"0", ES_NUMBER | ES_AUTOHSCROLL | WS_BORDER, 714, 12, 76, 24, IDC_TIMEOUT);

        // Row 2: path
        g_hPath = mk(L"EDIT", L"", ES_AUTOHSCROLL | ES_READONLY | WS_BORDER, 10, 48, 780, 24, IDC_PATH);

        // Row 3: navigation (prev/next), decode, clear ROI, ROI status
        g_hPrev   = mk(L"BUTTON", L"← Prev",  BS_PUSHBUTTON, 10,  80, 60, 24, IDC_PREV);
        g_hNext   = mk(L"BUTTON", L"Next →",  BS_PUSHBUTTON, 74,  80, 60, 24, IDC_NEXT);
        g_hDecode = mk(L"BUTTON", L"Decode",        BS_PUSHBUTTON | BS_DEFPUSHBUTTON, 138, 80, 72, 24, IDC_DECODE);
        mk(L"BUTTON", L"Clear ROI", BS_PUSHBUTTON, 218, 80, 80, 24, IDC_CLEARROI);
        g_hRoiStatus = mk(L"STATIC", L"", SS_LEFT, 304, 84, 490, 20, IDC_ROISTATUS);

        g_hResults = mk(L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_HSCROLL | WS_BORDER,
                        420, 110, 360, 380, IDC_RESULTS);

        UpdateRoiStatus();
        UpdateInspectButton();
        UpdateNavButtons();
        std::string banner = g_api.ok
            ? ("VisionBarcode " + std::string(g_api.version()) +
               " loaded.\r\n\r\n"
               "1) \"Open Image...\"  — load a single image (use Decode to decode it).\r\n"
               "   \"Load Folder...\" — load a folder; first image appears in preview.\r\n"
               "2) ← Prev / Next → — step through folder images; each is auto-decoded.\r\n"
               "3) Decode  — decode the currently displayed image (respects ROI if set).\r\n"
               "4) Inspect — run a timed batch pass over all loaded folder images.\r\n"
               "   Drag on the preview to set an ROI (decoded region only).\r\n"
               "Type defaults to Any; results show timing and DataMatrix grading.")
            : g_api.loadError;
        SetResults(banner);
        return 0;
    }
    case WM_SIZE: {
        RECT rc; GetClientRect(hwnd, &rc);
        MoveWindow(g_hResults, 420, 110, rc.right - 430, rc.bottom - 120, TRUE);
        MoveWindow(g_hPath, 10, 48, rc.right - 20, 24, TRUE);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (PointInPreviewImage(p)) {
            g_dragging = true;
            g_dragStart = g_dragCur = p;
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_dragging) {
            g_dragCur.x = GET_X_LPARAM(lp); g_dragCur.y = GET_Y_LPARAM(lp);
            InvalidateRect(hwnd, &g_pvArea, FALSE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (g_dragging) {
            g_dragging = false;
            ReleaseCapture();
            int ix0, iy0, ix1, iy1;
            ClientToImage(g_dragStart, ix0, iy0);
            ClientToImage(g_dragCur,   ix1, iy1);
            RECT r{ std::min(ix0, ix1), std::min(iy0, iy1), std::max(ix0, ix1), std::max(iy0, iy1) };
            if (r.right - r.left >= 4 && r.bottom - r.top >= 4) {
                g_roiImg = r; g_roiValid = true;
            }
            UpdateRoiStatus();
            InvalidatePreview(hwnd);
            // ROI is now set; user clicks Decode (or Prev/Next) to decode with it.
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_OPEN:       DoOpenImage(hwnd); break;
        case IDC_LOADFOLDER: DoLoadFolder(hwnd); break;
        case IDC_INSPECT:    DoInspect(hwnd); break;
        case IDC_PREV:       DoPrev(hwnd); break;
        case IDC_NEXT:       DoNext(hwnd); break;
        case IDC_DECODE:     DoDecodeCurrent(); break;
        case IDC_CLEARROI:
            g_roiValid = false;
            UpdateRoiStatus();
            InvalidatePreview(hwnd);
            // ROI cleared; user clicks Decode to re-decode with full image.
            break;
        case IDC_TYPE:
        case IDC_PRESET:
            // Combo changes no longer auto-decode; click Decode to apply the new setting.
            break;
        }
        return 0;
    case WM_TIMER:
        if (wp == INSPECT_TIMER) InspectTick(hwnd);
        return 0;
    case WM_PAINT: PaintPreview(hwnd); return 0;
    case WM_DESTROY: KillTimer(hwnd, INSPECT_TIMER); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nShow) {
    Gdiplus::GdiplusStartupInput gpsi;
    ULONG_PTR gpToken = 0;
    Gdiplus::GdiplusStartup(&gpToken, &gpsi, nullptr);

    LoadVisionApi();

    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"VisionBarcodeGuiWnd";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"VisionBarcode GUI  v1.4.0  build 2026-06-11  [prev/next/decode]",
                                // CLIPCHILDREN/SIBLINGS keep the back-buffer blit from
                                // painting over the child controls -> no flicker.
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                CW_USEDEFAULT, CW_USEDEFAULT,
                                820, 560, nullptr, nullptr, hInst, nullptr);
    g_hMain = hwnd;
    ShowWindow(hwnd, nShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Gdiplus::GdiplusShutdown(gpToken);
    return 0;
}
