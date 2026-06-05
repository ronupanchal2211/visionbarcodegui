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
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <gdiplus.h>

#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>

#include "VisionBarcodeC.h"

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

// Loads an image file into a tightly-packed top-down BGRA buffer (handles any
// GDI+ stride sign). Returns false on failure.
bool LoadImageBgra(const std::wstring& path, std::vector<uint8_t>& out, int& w, int& h) {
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

struct DecodeOutput {
    bool ok = false;
    std::string report;     // multi-line, UTF-8
    int symbolCount = 0;
};

DecodeOutput DecodeBuffer(const std::vector<uint8_t>& bgra, int w, int h,
                          int typeIndex, int presetIndex /*0 fast,1 robust,2 bulk*/) {
    DecodeOutput r;
    if (!g_api.ok) { r.report = g_api.loadError; return r; }

    vb_options opt{};
    g_api.optionsDefault(&opt);
    opt.type = (int32_t)ResolveType(typeIndex);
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

    const int32_t stride = w * 4; // packed BGRA
    std::vector<vb_barcode> res(bulk ? 16 : 1);
    const int n = g_api.decodeEx(bgra.data(), w, h, stride, VB_PIX_BGRA8,
                                 &opt, res.data(), (int32_t)res.size());
    if (n < 0)  { r.report = "vb_decode_ex returned -1 (invalid arguments)."; return r; }
    if (n == 0) { r.report = "No barcode decoded."; return r; }

    r.ok = true;
    r.symbolCount = n;
    for (int i = 0; i < n; ++i) {
        const vb_barcode& b = res[i];
        r.report += "[" + std::to_string(i + 1) + "] " + b.format + "\r\n";
        r.report += "    Text: " + std::string(b.text) + "\r\n";
        r.report += "    Center: (" + std::to_string((int)b.centerX) + ", " +
                    std::to_string((int)b.centerY) + ")  orient=" +
                    std::to_string(b.orientationDeg) + "deg  mirrored=" +
                    std::to_string(b.mirrored) + "\r\n";

        if (std::string(b.format) == "DataMatrix") {
            vb_grade g{};
            if (g_api.gradeEx(bgra.data(), w, h, stride, VB_PIX_BGRA8, &g) == 1 && g.valid) {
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
    IDC_OPEN = 1001, IDC_BATCH, IDC_TYPE, IDC_PRESET, IDC_RESULTS, IDC_PATH, IDC_PREVIEW
};

HWND g_hType = nullptr, g_hPreset = nullptr, g_hResults = nullptr, g_hPath = nullptr;
std::vector<uint8_t> g_curBgra; int g_curW = 0, g_curH = 0;
std::wstring g_curPath;

void SetResults(const std::string& utf8) {
    SetWindowTextW(g_hResults, Widen(utf8).c_str());
}

void DoDecodeCurrent() {
    if (g_curBgra.empty()) { SetResults("Open an image first."); return; }
    int ti = (int)SendMessageW(g_hType, CB_GETCURSEL, 0, 0);
    int pi = (int)SendMessageW(g_hPreset, CB_GETCURSEL, 0, 0);
    DecodeOutput o = DecodeBuffer(g_curBgra, g_curW, g_curH, ti, pi);
    std::string header = "File: " + Narrow(g_curPath) + "\r\n";
    header += "Size: " + std::to_string(g_curW) + " x " + std::to_string(g_curH) + "\r\n";
    header += std::string("Result: ") + (o.ok ? "DECODED " + std::to_string(o.symbolCount) : "NO READ") + "\r\n";
    header += "------------------------------------------------------------\r\n";
    SetResults(header + o.report);
}

void DoOpenImage(HWND hwnd) {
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
        return;
    }
    g_curPath = file;
    SetWindowTextW(g_hPath, file);
    InvalidateRect(hwnd, nullptr, TRUE);
    DoDecodeCurrent();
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

void DoBatch(HWND hwnd) {
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"Select a folder of images to batch-decode";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t dir[MAX_PATH] = L"";
    SHGetPathFromIDListW(pidl, dir);
    CoTaskMemFree(pidl);
    if (!dir[0]) return;

    std::vector<std::wstring> files;
    if (!ListImagesInFolder(dir, files)) { SetResults("No images found in folder."); return; }

    int ti = (int)SendMessageW(g_hType, CB_GETCURSEL, 0, 0);
    int pi = (int)SendMessageW(g_hPreset, CB_GETCURSEL, 0, 0);

    int decoded = 0;
    std::wstring outPath = std::wstring(dir) + L"\\vision_batch_results.txt";
    std::string full = "VisionBarcode batch results\r\n\r\n";

    for (const auto& f : files) {
        std::vector<uint8_t> bgra; int w = 0, hh = 0;
        std::string name = Narrow(f);
        if (!LoadImageBgra(f, bgra, w, hh)) { full += "[LOAD-FAIL] " + name + "\r\n"; continue; }
        DecodeOutput o = DecodeBuffer(bgra, w, hh, ti, pi);
        if (o.ok) {
            decoded++;
            // first symbol text only for the summary line
            size_t tpos = o.report.find("Text: ");
            std::string text = (tpos != std::string::npos)
                ? o.report.substr(tpos + 6, o.report.find("\r\n", tpos) - (tpos + 6)) : "";
            full += "[OK]   " + name + "  =>  " + text + "\r\n";
        } else {
            full += "[NO]   " + name + "\r\n";
        }
    }
    full += "\r\nDecoded " + std::to_string(decoded) + " / " + std::to_string((int)files.size()) + "\r\n";

    // write report
    HANDLE fh = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh != INVALID_HANDLE_VALUE) {
        DWORD wr = 0; WriteFile(fh, full.data(), (DWORD)full.size(), &wr, nullptr); CloseHandle(fh);
        full += "\r\nReport written to: " + Narrow(outPath) + "\r\n";
    }
    SetResults(full);
}

void PaintPreview(HWND hwnd) {
    PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc; GetClientRect(hwnd, &rc);
    // preview area: left column below controls
    RECT pv{ 10, 80, 410, rc.bottom - 10 };
    FrameRect(hdc, &pv, (HBRUSH)GetStockObject(GRAY_BRUSH));
    if (!g_curBgra.empty()) {
        Gdiplus::Graphics gfx(hdc);
        gfx.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        // wrap our packed BGRA buffer in a Bitmap for drawing
        Gdiplus::Bitmap bmp(g_curW, g_curH, g_curW * 4, PixelFormat32bppARGB, g_curBgra.data());
        int aw = pv.right - pv.left - 2, ah = pv.bottom - pv.top - 2;
        double sx = (double)aw / g_curW, sy = (double)ah / g_curH;
        double s = std::min(sx, sy); if (s > 1.0) s = 1.0;
        int dw = (int)(g_curW * s), dh = (int)(g_curH * s);
        int dx = pv.left + 1 + (aw - dw) / 2, dy = pv.top + 1 + (ah - dh) / 2;
        gfx.DrawImage(&bmp, dx, dy, dw, dh);
    }
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id) {
            HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                     x, y, w, h, hwnd, (HMENU)(intptr_t)id, nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
            return c;
        };
        mk(L"BUTTON", L"Open Image...", BS_PUSHBUTTON, 10, 10, 120, 28, IDC_OPEN);
        mk(L"BUTTON", L"Batch Folder...", BS_PUSHBUTTON, 140, 10, 120, 28, IDC_BATCH);

        mk(L"STATIC", L"Type:", SS_RIGHT, 270, 16, 40, 18, 0);
        g_hType = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 315, 12, 120, 200, IDC_TYPE);
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"Any");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"Data Matrix");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"QR Code");
        SendMessageW(g_hType, CB_ADDSTRING, 0, (LPARAM)L"1D");
        SendMessageW(g_hType, CB_SETCURSEL, 0, 0); // default Any

        mk(L"STATIC", L"Preset:", SS_RIGHT, 445, 16, 50, 18, 0);
        g_hPreset = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 500, 12, 110, 200, IDC_PRESET);
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Fast");
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Robust");
        SendMessageW(g_hPreset, CB_ADDSTRING, 0, (LPARAM)L"Bulk");
        SendMessageW(g_hPreset, CB_SETCURSEL, 1, 0); // default Robust

        g_hPath = mk(L"EDIT", L"", ES_AUTOHSCROLL | ES_READONLY | WS_BORDER, 10, 48, 600, 24, IDC_PATH);

        g_hResults = mk(L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_HSCROLL | WS_BORDER,
                        420, 80, 360, 400, IDC_RESULTS);

        std::string banner = g_api.ok
            ? ("VisionBarcode " + std::string(g_api.version()) + " loaded.\r\nOpen an image to decode (defaults to Any / Robust).")
            : g_api.loadError;
        SetResults(banner);
        return 0;
    }
    case WM_SIZE: {
        RECT rc; GetClientRect(hwnd, &rc);
        MoveWindow(g_hResults, 420, 80, rc.right - 430, rc.bottom - 90, TRUE);
        MoveWindow(g_hPath, 10, 48, rc.right - 20, 24, TRUE);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_OPEN:  DoOpenImage(hwnd); break;
        case IDC_BATCH: DoBatch(hwnd); break;
        case IDC_TYPE:
        case IDC_PRESET:
            if (HIWORD(wp) == CBN_SELCHANGE && !g_curBgra.empty()) DoDecodeCurrent();
            break;
        }
        return 0;
    case WM_PAINT: PaintPreview(hwnd); return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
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

    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"VisionBarcode GUI (reference)",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                820, 560, nullptr, nullptr, hInst, nullptr);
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
