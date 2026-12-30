#include "batch_dialog.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cwchar>
#include <optional>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "batch.h"
#include "files.h"

#pragma comment(lib, "comctl32.lib")
#define kCommonControlsManifest \
    "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
    "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\""
#pragma comment(linker, kCommonControlsManifest)
#undef kCommonControlsManifest

using Microsoft::WRL::ComPtr;

namespace {

// Dialog template construction. Coordinates are kept as 96-DPI pixels and scaled for display.
constexpr WORD kButtonClass = 0x0080;
constexpr WORD kEditClass = 0x0081;
constexpr WORD kStaticClass = 0x0082;

constexpr int kClientWidth = 720;
constexpr int kClientHeight = 618;
constexpr int kColumnFileWidth = 400;
constexpr int kColumnNewWidth = 280;

constexpr int kModeConvertId = 1001;
constexpr int kModeRenameId = 1002;
constexpr int kListId = 1003;
constexpr int kAddId = 1004;
constexpr int kRemoveId = 1005;
constexpr int kClearId = 1006;
constexpr int kFolderId = 1007;
constexpr int kBrowseId = 1008;
constexpr int kFormatId = 1009;
constexpr int kQualityId = 1010;
constexpr int kSizeKeepId = 1011;
constexpr int kSizeLongestId = 1012;
constexpr int kPixelsId = 1013;
constexpr int kEnlargeId = 1014;
constexpr int kSizePercentId = 1015;
constexpr int kPercentId = 1016;
constexpr int kPatternId = 1017;
constexpr int kFirstNumberId = 1018;
constexpr int kClashId = 1019;
constexpr int kStartId = 1020;
constexpr int kOpenFolderId = 1022;
constexpr int kStatusId = 1023;
constexpr int kProgressId = 1024;
constexpr int kFormatLabelId = 1025;
constexpr int kQualityLabelId = 1026;
constexpr int kFolderLabelId = 1027;
constexpr int kPatternLabelId = 1028;
constexpr int kFirstNumberLabelId = 1029;
constexpr int kClashLabelId = 1030;
constexpr int kPixelsSuffixId = 1031;
constexpr int kPercentSuffixId = 1032;
constexpr int kHintId = 1033;
constexpr int kDropHintId = 1034;

constexpr UINT kMsgProgress = WM_APP + 20;
constexpr UINT kMsgWorkerDone = WM_APP + 21;

constexpr wchar_t kBatchKey[] = L"Software\\Coverslip\\Batch";
constexpr uint32_t kDefaultQuality = 100;
constexpr uint32_t kDefaultPixels = 1920;
constexpr uint32_t kDefaultPercent = 100;
constexpr uint32_t kMaxPixels = 65535;
constexpr uint32_t kMaxPercent = 10000;

struct ControlSpec {
    DWORD id;
    WORD cls;  // 0 when className names the window class
    const wchar_t* className;
    DWORD style;
    DWORD exStyle;
    const wchar_t* text;
    int x, y, w, h;
};

constexpr ControlSpec kControls[] = {
    {kModeConvertId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, 0,
     L"&Convert", 16, 12, 80, 22},
    {kModeRenameId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 0,
     L"Rename onl&y", 104, 12, 120, 22},
    {kListId, 0, WC_LISTVIEWW,
     WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
     WS_EX_CLIENTEDGE, L"", 16, 40, 688, 204},
    {kAddId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&Add...", 16, 250, 80, 28},
    {kRemoveId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"Remo&ve", 100, 250,
     80, 28},
    {kClearId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"Clea&r", 184, 250, 80,
     28},
    {kDropHintId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE, 0,
     L"Drop files or folders onto the list", 300, 254, 404, 20},
    {kFolderLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"O&utput folder:", 16, 292, 96, 20},
    {kFolderId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE,
     L"", 116, 289, 476, 26},
    {kBrowseId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&Browse...", 600,
     288, 104, 28},
    {kFormatLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"For&mat:", 16, 326, 96, 20},
    {kFormatId, 0, L"ComboBox", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0, L"", 116, 322,
     180, 150},
    {kQualityLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"&JPEG quality:", 312, 326, 96, 20},
    {kQualityId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 412, 322, 56, 26},
    {kSizeKeepId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, 0,
     L"&Keep original size", 16, 358, 180, 22},
    {kSizeLongestId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 0,
     L"Longest si&de:", 16, 388, 110, 22},
    {kPixelsId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 130, 384, 64, 26},
    {kPixelsSuffixId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"pixels", 200, 388, 44, 20},
    {kEnlargeId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 0,
     L"Enlar&ge smaller pictures", 254, 388, 190, 22},
    {kSizePercentId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 0,
     L"P&ercent:", 16, 418, 110, 22},
    {kPercentId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 130, 414, 64, 26},
    {kPercentSuffixId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"%", 200, 418, 20, 20},
    {kPatternLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | WS_GROUP | SS_LEFT, 0, L"&Pattern:", 16, 456, 96,
     20},
    {kPatternId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE,
     L"", 116, 452, 260, 26},
    {kHintId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0,
     L"{name} file name, {n} number, {n:3} padded to 3 digits, {date} date of the file", 116, 482, 580, 18},
    {kFirstNumberLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"First &number:", 16, 512, 96,
     20},
    {kFirstNumberId, kEditClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 116, 508, 70, 26},
    {kClashLabelId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"If a name is &taken:", 204, 512, 124,
     20},
    {kClashId, 0, L"ComboBox", WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, 0, L"", 332, 508,
     190, 120},
    {kStatusId, kStaticClass, nullptr, WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS, 0, L"", 16, 550, 688, 20},
    {kProgressId, 0, PROGRESS_CLASSW, WS_CHILD | PBS_SMOOTH, 0, L"", 16, 585, 364, 16},
    {kOpenFolderId, kButtonClass, nullptr, WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&Open folder", 404, 578, 104,
     28},
    {IDCANCEL, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"C&lose", 516, 578, 88,
     28},
    {kStartId, kButtonClass, nullptr, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, L"&Start", 616, 578, 88,
     28},
};

WORD dluX(int pixels) { return WORD((pixels * 4 + 3) / 7); }
WORD dluY(int pixels) { return WORD((pixels * 8 + 7) / 15); }

struct FontTemplate {
    WORD points;
    WORD weight;
    BYTE italic;
    BYTE charset;
    std::wstring face;
};

FontTemplate messageFont() {
    FontTemplate font{9, FW_NORMAL, 0, DEFAULT_CHARSET, L"Segoe UI"};
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
        const LOGFONTW& lf = metrics.lfMessageFont;
        const UINT dpi = GetDpiForSystem();
        const int height = lf.lfHeight < 0 ? -lf.lfHeight : lf.lfHeight;
        if (height > 0 && dpi) {
            const WORD points = WORD(MulDiv(height, 72, int(dpi)));
            if (points) font.points = points;
        }
        if (lf.lfWeight >= FW_NORMAL) font.weight = WORD(lf.lfWeight);
        font.italic = lf.lfItalic;
        font.charset = lf.lfCharSet;
        if (lf.lfFaceName[0]) font.face = lf.lfFaceName;
    }
    return font;
}

HFONT createMessageFont(UINT dpi) {
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    if (!SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, dpi)) {
        metrics.cbSize = sizeof(metrics);
        if (!SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) return nullptr;
        const UINT systemDpi = GetDpiForSystem();
        if (systemDpi && dpi)
            metrics.lfMessageFont.lfHeight = MulDiv(metrics.lfMessageFont.lfHeight, int(dpi), int(systemDpi));
    }
    return CreateFontIndirectW(&metrics.lfMessageFont);
}

class DialogTemplate {
public:
    DialogTemplate(const wchar_t* title, WORD cx, WORD cy, DWORD style, DWORD exStyle, const FontTemplate& font) {
        word(1);
        word(0xFFFF);
        dword(0);
        dword(exStyle);
        dword(style | DS_SETFONT);
        countAt_ = bytes_.size();
        word(0);
        word(0);
        word(0);
        word(cx);
        word(cy);
        word(0);
        word(0);
        text(title);
        word(font.points);
        word(font.weight);
        bytes_.push_back(font.italic);
        bytes_.push_back(font.charset);
        text(font.face.c_str());
    }

    void add(const ControlSpec& spec) {
        if (spec.cls) addStandard(spec);
        else addClass(spec);
    }

    const std::vector<BYTE>& finish() {
        bytes_[countAt_] = BYTE(items_ & 0xFF);
        bytes_[countAt_ + 1] = BYTE(items_ >> 8);
        align();
        return bytes_;
    }

private:
    void header(const ControlSpec& spec) {
        align();
        dword(0);
        dword(spec.exStyle);
        dword(spec.style);
        word(dluX(spec.x));
        word(dluY(spec.y));
        word(dluX(spec.w));
        word(dluY(spec.h));
        dword(spec.id);
    }
    void addStandard(const ControlSpec& spec) {
        header(spec);
        word(0xFFFF);
        word(spec.cls);
        text(spec.text);
        word(0);
        ++items_;
    }
    void addClass(const ControlSpec& spec) {
        header(spec);
        text(spec.className);
        text(spec.text);
        word(0);
        ++items_;
    }
    void word(WORD value) {
        bytes_.push_back(BYTE(value & 0xFF));
        bytes_.push_back(BYTE(value >> 8));
    }
    void dword(DWORD value) {
        for (int i = 0; i < 4; ++i) bytes_.push_back(BYTE((value >> (i * 8)) & 0xFF));
    }
    void text(const wchar_t* value) {
        if (!value || !*value) {
            word(0);
            return;
        }
        const size_t length = wcslen(value);
        const BYTE* raw = reinterpret_cast<const BYTE*>(value);
        bytes_.insert(bytes_.end(), raw, raw + (length + 1) * sizeof(wchar_t));
    }
    void align() {
        while (bytes_.size() % 4) bytes_.push_back(0);
    }

    std::vector<BYTE> bytes_;
    size_t countAt_ = 0;
    WORD items_ = 0;
};

std::vector<BYTE> buildTemplate(const FontTemplate& font) {
    DialogTemplate dialog(L"Batch convert", dluX(kClientWidth), dluY(kClientHeight),
                          WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME,
                          WS_EX_DLGMODALFRAME | WS_EX_ACCEPTFILES, font);
    for (const ControlSpec& spec : kControls) dialog.add(spec);
    return dialog.finish();
}

UINT targetDpi(HWND owner, HWND fallback) {
    UINT dpi = 0;
    if (owner && IsWindow(owner)) dpi = GetDpiForWindow(owner);
    if (!dpi && fallback && IsWindow(fallback)) dpi = GetDpiForWindow(fallback);
    if (!dpi) dpi = GetDpiForSystem();
    return dpi ? dpi : 96;
}

BOOL CALLBACK setControlFont(HWND control, LPARAM font) {
    SendMessageW(control, WM_SETFONT, WPARAM(font), TRUE);
    return TRUE;
}

SIZE applyLayout(HWND hwnd, UINT dpi, HFONT font) {
    if (font) {
        SendMessageW(hwnd, WM_SETFONT, WPARAM(font), TRUE);
        EnumChildWindows(hwnd, setControlFont, LPARAM(font));
    }
    const int scale = int(dpi);
    for (const ControlSpec& spec : kControls) {
        HWND control = GetDlgItem(hwnd, int(spec.id));
        if (!control) continue;
        MoveWindow(control, MulDiv(spec.x, scale, 96), MulDiv(spec.y, scale, 96), MulDiv(spec.w, scale, 96),
                   MulDiv(spec.h, scale, 96), FALSE);
    }
    RECT rect{0, 0, MulDiv(kClientWidth, scale, 96), MulDiv(kClientHeight, scale, 96)};
    const DWORD style = DWORD(GetWindowLongPtrW(hwnd, GWL_STYLE));
    const DWORD exStyle = DWORD(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    AdjustWindowRectExForDpi(&rect, style, FALSE, exStyle, dpi);
    return SIZE{rect.right - rect.left, rect.bottom - rect.top};
}

void centerDialog(HWND hwnd, HWND owner, SIZE outer) {
    RECT anchor{};
    const bool anchored = owner && IsWindow(owner) && GetWindowRect(owner, &anchor);
    const HMONITOR monitor = anchored ? MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST)
                                      : MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    RECT work{};
    if (monitor) {
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (GetMonitorInfoW(monitor, &info)) work = info.rcWork;
    }
    if (IsRectEmpty(&work)) {
        if (anchored) {
            work = anchor;
        } else {
            work = RECT{0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
        }
    }
    const RECT base = anchored ? anchor : work;
    int x = base.left + int((base.right - base.left) - outer.cx) / 2;
    int y = base.top + int((base.bottom - base.top) - outer.cy) / 2;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;
    if (x + outer.cx > work.right) x = work.right - outer.cx;
    if (y + outer.cy > work.bottom) y = work.bottom - outer.cy;
    SetWindowPos(hwnd, nullptr, x, y, outer.cx, outer.cy, SWP_NOZORDER | SWP_NOACTIVATE);
}

struct ComScope {
    const HRESULT hr;

    ComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

constexpr const wchar_t* kImageExtensions[] = {
    L"jpg",  L"jpeg", L"jpe",  L"jfif", L"png", L"gif", L"webp", L"bmp",  L"dib", L"qoi",
    L"ppm",  L"tga",  L"tif",  L"tiff", L"jxl", L"heic", L"heif", L"avif", L"ico", L"dds",
    L"dng",  L"cr2",  L"cr3",  L"nef",  L"arw", L"orf",  L"rw2",  L"raf",  L"pef", L"srw",
};

std::wstring extensionLower(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) || dot + 1 == path.size()) return {};
    std::wstring extension = path.substr(dot);
    CharLowerBuffW(extension.data(), DWORD(extension.size()));
    return extension;
}

bool isImagePath(const std::wstring& path) {
    const std::wstring extension = extensionLower(path);
    if (extension.size() < 2) return false;
    const wchar_t* bare = extension.c_str() + 1;
    for (const wchar_t* known : kImageExtensions)
        if (CompareStringOrdinal(bare, -1, known, -1, TRUE) == CSTR_EQUAL) return true;
    return false;
}

std::wstring imagePatterns() {
    std::wstring patterns;
    for (const wchar_t* extension : kImageExtensions) {
        if (!patterns.empty()) patterns += L";";
        patterns += L"*.";
        patterns += extension;
    }
    return patterns;
}

std::wstring folderWithSlash(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

std::wstring normalizeFolder(const std::wstring& path) {
    if (path.empty()) return {};
    std::wstring folder;
    const DWORD length = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (length) {
        folder.resize(length);
        const DWORD written = GetFullPathNameW(path.c_str(), length, folder.data(), nullptr);
        if (written && written < length) folder.resize(written);
        else folder = path;
    } else {
        folder = path;
    }
    for (wchar_t& ch : folder)
        if (ch == L'/') ch = L'\\';
    while (folder.size() > 1 && folder.back() == L'\\') {
        if (folder.size() == 3 && folder[1] == L':') break;
        folder.pop_back();
    }
    return folder;
}

std::wstring defaultFolder(const std::vector<std::wstring>& files) {
    if (files.empty()) return {};
    return folderWithSlash(files[0]) + L"converted";
}

bool sameFolder(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_EQUAL;
}

bool folderIsSource(const std::wstring& folder, const std::vector<std::wstring>& files) {
    const std::wstring target = normalizeFolder(folder);
    for (const std::wstring& file : files)
        if (sameFolder(target, normalizeFolder(folderWithSlash(file)))) return true;
    return false;
}

std::wstring trim(const std::wstring& text) {
    size_t first = 0, last = text.size();
    while (first < last && (text[first] == L' ' || text[first] == L'\t')) ++first;
    while (last > first && (text[last - 1] == L' ' || text[last - 1] == L'\t')) --last;
    return text.substr(first, last - first);
}

bool validNameChars(const std::wstring& text) {
    for (const wchar_t ch : text) {
        if (ch < 0x20 || ch == 0x7f) return false;
        switch (ch) {
        case L'<': case L'>': case L'"': case L'/':
        case L'\\': case L'|': case L'?': case L'*':
            return false;
        default:
            break;  // ':' and braces are pattern syntax; batchName checks the finished name
        }
    }
    return true;
}

bool validFolderChars(const std::wstring& text) {
    for (const wchar_t ch : text) {
        if (ch < 0x20 || ch == 0x7f) return false;
        switch (ch) {
        case L'<': case L'>': case L'"': case L'|': case L'?': case L'*':
            return false;
        default:
            break;
        }
    }
    return true;
}

std::wstring readText(HWND dialog, int id) {
    HWND control = GetDlgItem(dialog, id);
    if (!control) return {};
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(size_t(length) + 1, L'\0');
    const int written = GetWindowTextW(control, text.data(), length + 1);
    text.resize(size_t(written > 0 ? written : 0));
    return text;
}

std::optional<uint64_t> parseDigits(const std::wstring& text) {
    if (text.empty() || text.size() > 10) return std::nullopt;
    uint64_t value = 0;
    for (const wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') return std::nullopt;
        value = value * 10 + uint64_t(ch - L'0');
    }
    return value;
}

std::wstring lowerCase(std::wstring text) {
    if (!text.empty()) CharLowerBuffW(text.data(), DWORD(text.size()));
    return text;
}

struct BatchContext {
    HWND owner = nullptr;
    HWND hwnd = nullptr;
    HFONT font = nullptr;
    UINT dpi = 96;
    std::vector<std::wstring> files;
    BatchOptions options;
    std::vector<std::wstring> preview;
    std::vector<char> previewReady;
    std::vector<BatchResult> results;
    bool showResults = false;
    bool folderCustom = false;
    bool updating = false;
    bool running = false;
    bool closing = false;
    bool cancelRequested = false;
    bool wrote = false;
    bool firstNumberValid = true;
    bool qualityValid = true;
    bool pixelsValid = true;
    bool percentValid = true;
    std::wstring reason;
    std::wstring lastFolder;
    std::wstring runFolder;
    bool runRename = false;
    uint32_t pixelsDefault = kDefaultPixels;
    uint32_t percentDefault = kDefaultPercent;
    std::atomic<bool> cancel{false};
    std::thread worker;
    size_t progressCount = 0;
    size_t progressMax = 0;
};

struct RunOutcome {
    std::vector<BatchResult> results;
};

bool qualityApplies(const BatchContext& ctx) {
    if (ctx.options.renameOnly) return false;
    if (!ctx.options.keepFormat) return ctx.options.format == SaveFormat::Jpeg;
    for (const std::wstring& file : ctx.files) {
        const std::wstring extension = extensionLower(file);
        if (extension != L".png" && extension != L".webp" && extension != L".tif" && extension != L".tiff" &&
            extension != L".bmp")
            return true;
    }
    return false;
}

void setStatus(BatchContext& ctx, const std::wstring& text) {
    SetDlgItemTextW(ctx.hwnd, kStatusId, text.c_str());
}

void showQualityControls(BatchContext& ctx, bool visible) {
    ShowWindow(GetDlgItem(ctx.hwnd, kQualityId), visible ? SW_SHOW : SW_HIDE);
    ShowWindow(GetDlgItem(ctx.hwnd, kQualityLabelId), visible ? SW_SHOW : SW_HIDE);
}

void applyIdleControls(BatchContext& ctx) {
    const HWND hwnd = ctx.hwnd;
    const bool convert = !ctx.options.renameOnly;
    const bool qualityVisible = qualityApplies(ctx);
    const bool longest = convert && ctx.options.size == BatchSize::LongestSide;
    const bool percent = convert && ctx.options.size == BatchSize::Percent;

    EnableWindow(GetDlgItem(hwnd, kModeConvertId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kModeRenameId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kListId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kAddId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kRemoveId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kClearId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kFolderId), convert ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kBrowseId), convert ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kFormatId), convert ? TRUE : FALSE);
    showQualityControls(ctx, qualityVisible);
    EnableWindow(GetDlgItem(hwnd, kQualityId), convert && qualityVisible ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kSizeKeepId), convert ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kSizeLongestId), convert ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kSizePercentId), convert ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kPixelsId), longest ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kEnlargeId), longest ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kPercentId), percent ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, kPatternId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kFirstNumberId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kClashId), TRUE);
    EnableWindow(GetDlgItem(hwnd, kStartId), ctx.reason.empty() ? TRUE : FALSE);
    EnableWindow(GetDlgItem(hwnd, IDCANCEL), TRUE);
}

void disableInputsForRun(BatchContext& ctx) {
    const HWND hwnd = ctx.hwnd;
    const int ids[] = {kModeConvertId, kModeRenameId,  kAddId,    kRemoveId, kClearId,
                       kFolderId,     kBrowseId,      kFormatId, kQualityId, kSizeKeepId,
                       kSizeLongestId, kPixelsId,      kEnlargeId, kSizePercentId, kPercentId,
                       kPatternId,    kFirstNumberId, kClashId};
    for (const int id : ids) EnableWindow(GetDlgItem(hwnd, id), FALSE);
    EnableWindow(GetDlgItem(hwnd, kOpenFolderId), FALSE);
    EnableWindow(GetDlgItem(hwnd, IDCANCEL), TRUE);
}

void readOptionsFromUi(BatchContext& ctx) {
    const HWND hwnd = ctx.hwnd;
    BatchOptions& options = ctx.options;
    options.renameOnly = IsDlgButtonChecked(hwnd, kModeRenameId) == BST_CHECKED;
    options.folder = trim(readText(hwnd, kFolderId));
    options.pattern = readText(hwnd, kPatternId);
    const auto number = parseDigits(readText(hwnd, kFirstNumberId));
    ctx.firstNumberValid = number && *number >= 1 && *number <= 0xFFFFFFFFULL;
    options.firstNumber = ctx.firstNumberValid ? uint32_t(*number) : 0;

    const LRESULT formatSel = SendDlgItemMessageW(hwnd, kFormatId, CB_GETCURSEL, 0, 0);
    const int formatIndex = formatSel >= 0 && formatSel <= 5 ? int(formatSel) : 0;
    if (formatIndex == 0) {
        options.keepFormat = true;
        options.format = SaveFormat::Jpeg;
    } else {
        options.keepFormat = false;
        options.format = static_cast<SaveFormat>(formatIndex);
    }

    const auto quality = parseDigits(readText(hwnd, kQualityId));
    ctx.qualityValid = quality && *quality >= 1 && *quality <= 100;
    options.quality = ctx.qualityValid ? uint32_t(*quality) : kDefaultQuality;

    if (IsDlgButtonChecked(hwnd, kSizeLongestId) == BST_CHECKED) options.size = BatchSize::LongestSide;
    else if (IsDlgButtonChecked(hwnd, kSizePercentId) == BST_CHECKED) options.size = BatchSize::Percent;
    else options.size = BatchSize::Keep;

    const auto pixels = parseDigits(readText(hwnd, kPixelsId));
    ctx.pixelsValid = pixels && *pixels >= 1 && *pixels <= kMaxPixels;
    const auto percent = parseDigits(readText(hwnd, kPercentId));
    ctx.percentValid = percent && *percent >= 1 && *percent <= kMaxPercent;
    if (options.size == BatchSize::LongestSide) options.amount = ctx.pixelsValid ? uint32_t(*pixels) : 0;
    else if (options.size == BatchSize::Percent) options.amount = ctx.percentValid ? uint32_t(*percent) : 0;
    else options.amount = 0;

    options.enlarge = IsDlgButtonChecked(hwnd, kEnlargeId) == BST_CHECKED;
    const LRESULT clashSel = SendDlgItemMessageW(hwnd, kClashId, CB_GETCURSEL, 0, 0);
    options.clash = clashSel >= 0 && clashSel <= 2 ? static_cast<BatchClash>(int(clashSel)) : BatchClash::Number;
}

std::wstring validateOptions(BatchContext& ctx) {
    const BatchOptions& options = ctx.options;
    if (ctx.files.empty()) return L"Add some files first.";
    if (!ctx.firstNumberValid) return L"Enter a first number of 1 or more.";
    if (batchName(ctx.files[0], options, 0).empty()) return L"The pattern doesn't make a valid name.";
    if (options.renameOnly) return {};
    if (options.folder.empty()) return L"Choose an output folder.";
    if (folderIsSource(options.folder, ctx.files)) return L"The output folder can't be the source folder.";
    if (options.size == BatchSize::LongestSide && !ctx.pixelsValid)
        return L"Enter a longest side from 1 to 65535 pixels.";
    if (options.size == BatchSize::Percent && !ctx.percentValid) return L"Enter a percentage from 1 to 10000.";
    if (qualityApplies(ctx) && !ctx.qualityValid) return L"Enter a JPEG quality from 1 to 100.";
    return {};
}

void refresh(BatchContext& ctx) {
    if (ctx.updating || ctx.running) return;
    ctx.showResults = false;
    ctx.results.clear();
    readOptionsFromUi(ctx);
    ctx.previewReady.assign(ctx.files.size(), 0);
    ctx.preview.resize(ctx.files.size());
    ctx.reason = validateOptions(ctx);
    applyIdleControls(ctx);
    setStatus(ctx, ctx.reason);
    InvalidateRect(GetDlgItem(ctx.hwnd, kListId), nullptr, FALSE);
}

void loadOptions(BatchContext& ctx) {
    ctx.options = BatchOptions{};
    ctx.options.quality = kDefaultQuality;
    ctx.folderCustom = false;
    uint32_t pixels = kDefaultPixels;
    uint32_t percent = kDefaultPercent;

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kBatchKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        ctx.pixelsDefault = pixels;
        ctx.percentDefault = percent;
        return;
    }
    const auto readDword = [key](const wchar_t* name) -> std::optional<DWORD> {
        DWORD type = 0, value = 0, size = sizeof(value);
        if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(&value), &size) != ERROR_SUCCESS)
            return std::nullopt;
        if (type != REG_DWORD || size != sizeof(value)) return std::nullopt;
        return value;
    };
    const auto readString = [key](const wchar_t* name) -> std::optional<std::wstring> {
        DWORD type = 0, size = 0;
        if (RegQueryValueExW(key, name, nullptr, &type, nullptr, &size) != ERROR_SUCCESS) return std::nullopt;
        if (type != REG_SZ || size == 0 || size % sizeof(wchar_t) != 0 || size > 65536 * sizeof(wchar_t))
            return std::nullopt;
        std::wstring value(size / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(value.data()), &size) !=
            ERROR_SUCCESS)
            return std::nullopt;
        value.resize(wcsnlen(value.c_str(), value.size()));
        return value;
    };

    if (const auto value = readDword(L"renameOnly"); value && *value <= 1) ctx.options.renameOnly = *value == 1;
    if (const auto value = readString(L"pattern");
        value && !value->empty() && value->size() <= 255 && validNameChars(*value))
        ctx.options.pattern = *value;
    if (const auto value = readDword(L"firstNumber"); value && *value >= 1) ctx.options.firstNumber = *value;
    if (const auto value = readDword(L"format"); value && *value <= 5) {
        if (*value == 0) {
            ctx.options.keepFormat = true;
            ctx.options.format = SaveFormat::Jpeg;
        } else {
            ctx.options.keepFormat = false;
            ctx.options.format = static_cast<SaveFormat>(*value);
        }
    }
    if (const auto value = readDword(L"quality"); value && *value >= 1 && *value <= 100)
        ctx.options.quality = *value;
    if (const auto value = readDword(L"size"); value && *value <= 2)
        ctx.options.size = static_cast<BatchSize>(*value);
    if (const auto value = readDword(L"pixels"); value && *value >= 1 && *value <= kMaxPixels) pixels = *value;
    if (const auto value = readDword(L"percent"); value && *value >= 1 && *value <= kMaxPercent) percent = *value;
    if (const auto value = readDword(L"enlarge"); value && *value <= 1) ctx.options.enlarge = *value == 1;
    if (const auto value = readDword(L"clash"); value && *value <= 2)
        ctx.options.clash = static_cast<BatchClash>(*value);
    if (const auto custom = readDword(L"customFolder"); custom && *custom == 1) {
        if (const auto folder = readString(L"folder");
            folder && !folder->empty() && folder->size() <= 32767 && validFolderChars(*folder)) {
            ctx.folderCustom = true;
            ctx.options.folder = trim(*folder);
        }
    }
    RegCloseKey(key);
    ctx.pixelsDefault = pixels;
    ctx.percentDefault = percent;
}

void saveOptions(BatchContext& ctx) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kBatchKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
        return;
    const auto putDword = [key](const wchar_t* name, DWORD value) {
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    };
    const auto putString = [key](const wchar_t* name, const std::wstring& value) {
        const DWORD bytes = DWORD((value.size() + 1) * sizeof(wchar_t));
        RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()), bytes);
    };

    const BatchOptions& options = ctx.options;
    putDword(L"renameOnly", options.renameOnly ? 1 : 0);
    putDword(L"format", options.keepFormat ? 0 : DWORD(options.format));
    putDword(L"size", DWORD(options.size));
    putDword(L"enlarge", options.enlarge ? 1 : 0);
    putDword(L"clash", DWORD(options.clash));
    putDword(L"firstNumber", options.firstNumber >= 1 ? options.firstNumber : 1);
    putString(L"pattern", !options.pattern.empty() && options.pattern.size() <= 255 && validNameChars(options.pattern)
                              ? options.pattern
                              : L"{name}");

    const auto quality = parseDigits(readText(ctx.hwnd, kQualityId));
    putDword(L"quality", quality && *quality >= 1 && *quality <= 100 ? DWORD(*quality) : kDefaultQuality);
    const auto pixels = parseDigits(readText(ctx.hwnd, kPixelsId));
    putDword(L"pixels", pixels && *pixels >= 1 && *pixels <= kMaxPixels ? DWORD(*pixels) : kDefaultPixels);
    const auto percent = parseDigits(readText(ctx.hwnd, kPercentId));
    putDword(L"percent", percent && *percent >= 1 && *percent <= kMaxPercent ? DWORD(*percent) : kDefaultPercent);

    const std::wstring folder = trim(readText(ctx.hwnd, kFolderId));
    if (ctx.folderCustom && !folder.empty() && validFolderChars(folder)) {
        putDword(L"customFolder", 1);
        putString(L"folder", folder);
    } else {
        putDword(L"customFolder", 0);
        putString(L"folder", L"");
    }
    RegCloseKey(key);
}

std::wstring selectedResultText(const BatchResult& result) {
    if (!result.error.empty()) return result.error;
    if (result.skipped) return L"Skipped";
    const size_t slash = result.to.find_last_of(L"\\/");
    return slash == std::wstring::npos ? result.to : result.to.substr(slash + 1);
}

void filesChanged(BatchContext& ctx) {
    ctx.showResults = false;
    ctx.results.clear();
    ctx.previewReady.assign(ctx.files.size(), 0);
    ctx.preview.resize(ctx.files.size());
    ListView_SetItemCountEx(GetDlgItem(ctx.hwnd, kListId), int(ctx.files.size()), LVSICF_NOSCROLL);
    if (!ctx.folderCustom) {
        const std::wstring folder = defaultFolder(ctx.files);
        ctx.updating = true;
        SetDlgItemTextW(ctx.hwnd, kFolderId, folder.c_str());
        ctx.updating = false;
    }
    refresh(ctx);
}

void addPaths(BatchContext& ctx, const std::vector<std::wstring>& paths) {
    if (ctx.running || paths.empty()) return;
    std::unordered_set<std::wstring> seen;
    seen.reserve(ctx.files.size() + paths.size());
    for (const std::wstring& file : ctx.files) seen.insert(lowerCase(file));
    bool added = false;
    for (const std::wstring& path : paths) {
        if (path.empty()) continue;
        if (seen.insert(lowerCase(path)).second) {
            ctx.files.push_back(path);
            added = true;
        }
    }
    if (added) filesChanged(ctx);
}

void addViaPicker(BatchContext& ctx) {
    if (ctx.running) return;
    ComScope com;
    if (FAILED(com.hr)) return;
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
        return;
    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return;
    if (FAILED(dialog->SetOptions(options | FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM)))
        return;
    const std::wstring patterns = imagePatterns();
    const COMDLG_FILTERSPEC filters[] = {{L"Images", patterns.c_str()}, {L"All files", L"*.*"}};
    if (FAILED(dialog->SetFileTypes(UINT(ARRAYSIZE(filters)), filters))) return;
    if (FAILED(dialog->Show(ctx.hwnd))) return;
    ComPtr<IShellItemArray> results;
    if (FAILED(dialog->GetResults(results.GetAddressOf()))) return;
    DWORD count = 0;
    if (FAILED(results->GetCount(&count))) return;
    std::vector<std::wstring> paths;
    paths.reserve(count);
    for (DWORD i = 0; i < count; ++i) {
        ComPtr<IShellItem> item;
        if (FAILED(results->GetItemAt(i, item.GetAddressOf()))) continue;
        PWSTR raw = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) continue;
        paths.emplace_back(raw);
        CoTaskMemFree(raw);
    }
    addPaths(ctx, paths);
}

void browseFolder(BatchContext& ctx) {
    if (ctx.running) return;
    ComScope com;
    if (FAILED(com.hr)) return;
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
        return;
    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return;
    if (FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST))) return;
    const std::wstring current = trim(readText(ctx.hwnd, kFolderId));
    if (!current.empty()) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(current.c_str(), nullptr, IID_PPV_ARGS(item.GetAddressOf()))))
            dialog->SetFolder(item.Get());
    }
    if (FAILED(dialog->Show(ctx.hwnd))) return;
    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.GetAddressOf()))) return;
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw) return;
    const std::wstring path = raw;
    CoTaskMemFree(raw);
    ctx.updating = true;
    SetDlgItemTextW(ctx.hwnd, kFolderId, path.c_str());
    ctx.updating = false;
    ctx.folderCustom = true;
    refresh(ctx);
}

void removeSelected(BatchContext& ctx) {
    if (ctx.running) return;
    HWND list = GetDlgItem(ctx.hwnd, kListId);
    std::vector<size_t> selected;
    int index = -1;
    while ((index = ListView_GetNextItem(list, index, LVNI_SELECTED)) != -1) selected.push_back(size_t(index));
    if (selected.empty()) return;
    for (auto at = selected.rbegin(); at != selected.rend(); ++at)
        if (*at < ctx.files.size()) ctx.files.erase(ctx.files.begin() + ptrdiff_t(*at));
    filesChanged(ctx);
}

void clearFiles(BatchContext& ctx) {
    if (ctx.running) return;
    ctx.files.clear();
    filesChanged(ctx);
}

void dropFiles(BatchContext& ctx, HDROP drop) {
    std::vector<std::wstring> paths;
    if (!ctx.running) {
        const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i) {
            const UINT length = DragQueryFileW(drop, i, nullptr, 0);
            if (!length) continue;
            std::wstring path(size_t(length) + 1, L'\0');
            const UINT written = DragQueryFileW(drop, i, path.data(), length + 1);
            if (!written) continue;
            path.resize(written);
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
                std::wstring folder = path;
                if (folder.back() != L'\\' && folder.back() != L'/') folder.push_back(L'\\');
                for (const std::wstring& name : imagesIn(folder)) paths.push_back(folder + name);
            } else if (isImagePath(path)) {
                paths.push_back(path);
            }
        }
    }
    DragFinish(drop);
    addPaths(ctx, paths);
}

void requestCancel(BatchContext& ctx, bool close) {
    if (!ctx.running) return;
    ctx.cancel = true;
    if (close) {
        ctx.closing = true;
        ctx.cancelRequested = true;
        ShowWindow(GetDlgItem(ctx.hwnd, kProgressId), SW_SHOW);
        EnableWindow(GetDlgItem(ctx.hwnd, kStartId), FALSE);
        EnableWindow(GetDlgItem(ctx.hwnd, IDCANCEL), FALSE);
        setStatus(ctx, L"Cancelling...");
    } else if (!ctx.cancelRequested) {
        ctx.cancelRequested = true;
        SetDlgItemTextW(ctx.hwnd, kStartId, L"Cancelling...");
        EnableWindow(GetDlgItem(ctx.hwnd, kStartId), FALSE);
        setStatus(ctx, L"Cancelling...");
    }
}

void finishRun(BatchContext& ctx, RunOutcome* outcome);

void startRun(BatchContext& ctx) {
    if (ctx.running || !ctx.reason.empty()) return;
    if (ctx.options.clash == BatchClash::Replace) {
        const wchar_t* message = L"Files that already have the results' names will be replaced. Continue?";
        if (MessageBoxW(ctx.hwnd, message, L"Batch convert", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            return;
    }
    saveOptions(ctx);
    ctx.showResults = false;
    ctx.results.clear();
    ctx.running = true;
    ctx.closing = false;
    ctx.cancelRequested = false;
    ctx.cancel = false;
    ctx.runRename = ctx.options.renameOnly;
    ctx.runFolder = ctx.options.folder;
    ctx.progressCount = 0;
    ctx.progressMax = ctx.files.size();

    disableInputsForRun(ctx);
    ShowWindow(GetDlgItem(ctx.hwnd, kOpenFolderId), SW_HIDE);
    SetDlgItemTextW(ctx.hwnd, kStartId, L"Cancel");
    EnableWindow(GetDlgItem(ctx.hwnd, kStartId), TRUE);
    HWND progress = GetDlgItem(ctx.hwnd, kProgressId);
    ShowWindow(progress, SW_SHOW);
    SendMessageW(progress, PBM_SETRANGE32, 0, LPARAM(ctx.progressMax));
    SendMessageW(progress, PBM_SETPOS, 0, 0);
    setStatus(ctx, L"0 of " + std::to_wstring(ctx.progressMax));
    InvalidateRect(GetDlgItem(ctx.hwnd, kListId), nullptr, FALSE);

    const HWND hwnd = ctx.hwnd;
    ctx.worker = std::thread([&cancel = ctx.cancel, hwnd, files = ctx.files, options = ctx.options]() {
        auto* outcome = new RunOutcome();
        outcome->results = runBatch(files, options, cancel, [hwnd](size_t finished) {
            PostMessageW(hwnd, kMsgProgress, 0, LPARAM(finished));
        });
        if (!PostMessageW(hwnd, kMsgWorkerDone, 0, LPARAM(outcome))) delete outcome;
    });
}

void finishRun(BatchContext& ctx, RunOutcome* outcome) {
    if (ctx.worker.joinable()) ctx.worker.join();
    std::vector<BatchResult> results;
    if (outcome) {
        results = std::move(outcome->results);
        delete outcome;
    }
    if (results.size() < ctx.files.size()) {
        const size_t oldSize = results.size();
        results.resize(ctx.files.size());
        for (size_t i = oldSize; i < results.size(); ++i) {
            results[i].from = ctx.files[i];
            results[i].error = L"No result";
        }
    } else if (results.size() > ctx.files.size()) {
        results.resize(ctx.files.size());
    }
    ctx.results = std::move(results);
    ctx.running = false;
    ctx.cancelRequested = false;

    size_t converted = 0, skipped = 0, failed = 0;
    for (size_t i = 0; i < ctx.results.size(); ++i) {
        const BatchResult& result = ctx.results[i];
        if (result.error.empty() && !result.skipped && !result.to.empty()) {
            ++converted;
            ctx.wrote = true;
            if (ctx.runRename) ctx.files[i] = result.to;
        } else if (result.skipped) {
            ++skipped;
        } else {
            ++failed;
        }
    }

    ctx.lastFolder.clear();
    if (ctx.runRename) {
        for (const BatchResult& result : ctx.results) {
            if (result.error.empty() && !result.skipped && !result.to.empty()) {
                ctx.lastFolder = normalizeFolder(folderWithSlash(result.to));
                break;
            }
        }
        if (ctx.lastFolder.empty() && !ctx.files.empty())
            ctx.lastFolder = normalizeFolder(folderWithSlash(ctx.files[0]));
    } else {
        ctx.lastFolder = normalizeFolder(ctx.runFolder);
    }

    ctx.previewReady.assign(ctx.files.size(), 0);
    ctx.preview.resize(ctx.files.size());
    ctx.showResults = true;
    SetDlgItemTextW(ctx.hwnd, kStartId, L"&Start");
    ShowWindow(GetDlgItem(ctx.hwnd, kProgressId), SW_HIDE);
    applyIdleControls(ctx);
    const std::wstring action = ctx.runRename ? L" renamed, " : L" converted, ";
    setStatus(ctx, std::to_wstring(converted) + action + std::to_wstring(skipped) + L" skipped, " +
                       std::to_wstring(failed) + L" failed");
    ShowWindow(GetDlgItem(ctx.hwnd, kOpenFolderId), SW_SHOW);
    EnableWindow(GetDlgItem(ctx.hwnd, kOpenFolderId), ctx.lastFolder.empty() ? FALSE : TRUE);
    InvalidateRect(GetDlgItem(ctx.hwnd, kListId), nullptr, FALSE);
    if (ctx.closing) {
        ctx.closing = false;
        EndDialog(ctx.hwnd, 0);
    }
}

void openFolder(BatchContext& ctx) {
    if (ctx.lastFolder.empty()) return;
    ShellExecuteW(ctx.hwnd, L"open", ctx.lastFolder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void resizeColumns(HWND list, UINT dpi) {
    ListView_SetColumnWidth(list, 0, MulDiv(kColumnFileWidth, int(dpi), 96));
    ListView_SetColumnWidth(list, 1, MulDiv(kColumnNewWidth, int(dpi), 96));
}

void initList(HWND hwnd, BatchContext& ctx) {
    HWND list = GetDlgItem(hwnd, kListId);
    ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    const auto addColumn = [list](int index, const wchar_t* title, int width) {
        LVCOLUMNW column{};
        column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        column.iSubItem = index;
        column.pszText = const_cast<wchar_t*>(title);
        column.cx = width;
        ListView_InsertColumn(list, index, &column);
    };
    addColumn(0, L"File", MulDiv(kColumnFileWidth, int(ctx.dpi), 96));
    addColumn(1, L"New name", MulDiv(kColumnNewWidth, int(ctx.dpi), 96));
    ListView_SetItemCountEx(list, int(ctx.files.size()), LVSICF_NOSCROLL);
}

void fillControls(HWND hwnd, BatchContext& ctx) {
    const std::wstring folder = ctx.folderCustom ? ctx.options.folder : defaultFolder(ctx.files);
    SetDlgItemTextW(hwnd, kFolderId, folder.c_str());
    SetDlgItemTextW(hwnd, kPatternId, ctx.options.pattern.c_str());
    SetDlgItemTextW(hwnd, kFirstNumberId, std::to_wstring(ctx.options.firstNumber).c_str());
    SetDlgItemTextW(hwnd, kQualityId, std::to_wstring(ctx.options.quality).c_str());
    SetDlgItemTextW(hwnd, kPixelsId, std::to_wstring(ctx.pixelsDefault).c_str());
    SetDlgItemTextW(hwnd, kPercentId, std::to_wstring(ctx.percentDefault).c_str());

    int formatIndex = 0;
    if (!ctx.options.keepFormat) formatIndex = int(ctx.options.format);
    if (formatIndex < 0 || formatIndex > 5) formatIndex = 0;
    SendDlgItemMessageW(hwnd, kFormatId, CB_SETCURSEL, WPARAM(formatIndex), 0);
    SendDlgItemMessageW(hwnd, kClashId, CB_SETCURSEL, WPARAM(int(ctx.options.clash)), 0);

    CheckDlgButton(hwnd, kModeConvertId, ctx.options.renameOnly ? BST_UNCHECKED : BST_CHECKED);
    CheckDlgButton(hwnd, kModeRenameId, ctx.options.renameOnly ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, kSizeKeepId, ctx.options.size == BatchSize::Keep ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, kSizeLongestId, ctx.options.size == BatchSize::LongestSide ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, kSizePercentId, ctx.options.size == BatchSize::Percent ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwnd, kEnlargeId, ctx.options.enlarge ? BST_CHECKED : BST_UNCHECKED);
}

INT_PTR CALLBACK batchDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    BatchContext* ctx = reinterpret_cast<BatchContext*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    switch (message) {
    case WM_INITDIALOG: {
        ctx = reinterpret_cast<BatchContext*>(lParam);
        SetWindowLongPtrW(hwnd, DWLP_USER, LPARAM(ctx));
        ctx->hwnd = hwnd;
        ctx->dpi = targetDpi(ctx->owner, hwnd);
        ctx->font = createMessageFont(ctx->dpi);

        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"Keep original"));
        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"JPEG"));
        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"PNG"));
        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"WebP"));
        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"TIFF"));
        SendDlgItemMessageW(hwnd, kFormatId, CB_ADDSTRING, 0, LPARAM(L"BMP"));
        SendDlgItemMessageW(hwnd, kClashId, CB_ADDSTRING, 0, LPARAM(L"Add a number"));
        SendDlgItemMessageW(hwnd, kClashId, CB_ADDSTRING, 0, LPARAM(L"Skip"));
        SendDlgItemMessageW(hwnd, kClashId, CB_ADDSTRING, 0, LPARAM(L"Replace"));

        SendDlgItemMessageW(hwnd, kPatternId, EM_SETLIMITTEXT, 255, 0);
        SendDlgItemMessageW(hwnd, kFirstNumberId, EM_SETLIMITTEXT, 10, 0);
        SendDlgItemMessageW(hwnd, kQualityId, EM_SETLIMITTEXT, 3, 0);
        SendDlgItemMessageW(hwnd, kPixelsId, EM_SETLIMITTEXT, 5, 0);
        SendDlgItemMessageW(hwnd, kPercentId, EM_SETLIMITTEXT, 5, 0);

        loadOptions(*ctx);
        ctx->updating = true;
        fillControls(hwnd, *ctx);
        ctx->updating = false;

        const SIZE outer = applyLayout(hwnd, ctx->dpi, ctx->font);
        initList(hwnd, *ctx);
        centerDialog(hwnd, ctx->owner, outer);
        ShowWindow(GetDlgItem(hwnd, kProgressId), SW_HIDE);
        ShowWindow(GetDlgItem(hwnd, kOpenFolderId), SW_HIDE);
        DragAcceptFiles(hwnd, TRUE);
        refresh(*ctx);
        HWND list = GetDlgItem(hwnd, kListId);
        if (list) SetFocus(list);
        return FALSE;
    }
    case WM_DPICHANGED: {
        if (!ctx) break;
        const UINT dpi = HIWORD(wParam);
        ctx->dpi = dpi;
        HFONT font = createMessageFont(dpi);
        HFONT old = nullptr;
        if (font) {
            old = ctx->font;
            ctx->font = font;
        }
        const SIZE outer = applyLayout(hwnd, dpi, ctx->font);
        resizeColumns(GetDlgItem(hwnd, kListId), dpi);
        if (old) DeleteObject(old);
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested)
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top, outer.cx, outer.cy,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        return TRUE;
    }
    case WM_COMMAND: {
        if (!ctx) break;
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (code == EN_CHANGE) {
            if (!ctx->updating && !ctx->running) {
                if (id == kFolderId) ctx->folderCustom = true;
                if (id == kFolderId || id == kPatternId || id == kFirstNumberId || id == kQualityId ||
                    id == kPixelsId || id == kPercentId)
                    refresh(*ctx);
            }
            return TRUE;
        }
        if (code == CBN_SELCHANGE) {
            if (id == kFormatId || id == kClashId) refresh(*ctx);
            return TRUE;
        }
        if (code == BN_CLICKED) {
            switch (id) {
            case kModeConvertId:
            case kModeRenameId:
            case kSizeKeepId:
            case kSizeLongestId:
            case kSizePercentId:
            case kEnlargeId:
                refresh(*ctx);
                return TRUE;
            case kAddId:
                addViaPicker(*ctx);
                return TRUE;
            case kRemoveId:
                removeSelected(*ctx);
                return TRUE;
            case kClearId:
                clearFiles(*ctx);
                return TRUE;
            case kBrowseId:
                browseFolder(*ctx);
                return TRUE;
            case kStartId:
                if (ctx->running) requestCancel(*ctx, false);
                else startRun(*ctx);
                return TRUE;
            case kOpenFolderId:
                openFolder(*ctx);
                return TRUE;
            default:
                break;
            }
        }
        if (id == IDCANCEL) {
            if (ctx->running) {
                requestCancel(*ctx, true);
            } else {
                saveOptions(*ctx);
                EndDialog(hwnd, 0);
            }
            return TRUE;
        }
        break;
    }
    case WM_NOTIFY: {
        if (!ctx) break;
        const NMHDR* header = reinterpret_cast<const NMHDR*>(lParam);
        if (!header || header->hwndFrom != GetDlgItem(hwnd, kListId)) break;
        if (header->code == LVN_GETDISPINFOW) {
            auto* info = const_cast<NMLVDISPINFOW*>(reinterpret_cast<const NMLVDISPINFOW*>(lParam));
            const size_t index = size_t(info->item.iItem);
            if (index >= ctx->files.size() || !(info->item.mask & LVIF_TEXT)) break;
            std::wstring text;
            if (info->item.iSubItem == 0) {
                text = ctx->files[index];
            } else if (info->item.iSubItem == 1) {
                if (ctx->showResults && index < ctx->results.size()) {
                    text = selectedResultText(ctx->results[index]);
                } else {
                    if (ctx->previewReady.size() != ctx->files.size()) {
                        ctx->previewReady.assign(ctx->files.size(), 0);
                        ctx->preview.resize(ctx->files.size());
                    }
                    if (!ctx->previewReady[index]) {
                        ctx->preview[index] = batchName(ctx->files[index], ctx->options, uint32_t(index));
                        ctx->previewReady[index] = 1;
                    }
                    text = ctx->preview[index];
                }
            }
            if (info->item.pszText && info->item.cchTextMax > 0)
                wcsncpy_s(info->item.pszText, size_t(info->item.cchTextMax), text.c_str(), _TRUNCATE);
            SetWindowLongPtrW(hwnd, DWLP_MSGRESULT, 0);
            return TRUE;
        }
        break;
    }
    case WM_DROPFILES: {
        if (ctx) dropFiles(*ctx, reinterpret_cast<HDROP>(wParam));
        return TRUE;
    }
    case kMsgProgress: {
        if (!ctx || !ctx->running) return TRUE;
        const size_t finished = size_t(lParam);
        if (finished > ctx->progressCount) {
            ctx->progressCount = std::min(finished, ctx->progressMax);
            HWND progress = GetDlgItem(hwnd, kProgressId);
            SendMessageW(progress, PBM_SETPOS, WPARAM(ctx->progressCount), 0);
            if (!ctx->cancelRequested)
                setStatus(*ctx, std::to_wstring(ctx->progressCount) + L" of " + std::to_wstring(ctx->progressMax));
        }
        return TRUE;
    }
    case kMsgWorkerDone: {
        if (!ctx) return TRUE;
        RunOutcome* outcome = reinterpret_cast<RunOutcome*>(lParam);
        finishRun(*ctx, outcome);
        return TRUE;
    }
    case WM_CLOSE: {
        if (!ctx) break;
        if (ctx->running) requestCancel(*ctx, true);
        else {
            saveOptions(*ctx);
            EndDialog(hwnd, 0);
        }
        return TRUE;
    }
    case WM_DESTROY:
        DragAcceptFiles(hwnd, FALSE);
        break;
    case WM_NCDESTROY:
        if (ctx) {
            if (ctx->worker.joinable()) {
                ctx->cancel = true;
                ctx->worker.join();
            }
            if (ctx->font) {
                DeleteObject(ctx->font);
                ctx->font = nullptr;
            }
            SetWindowLongPtrW(hwnd, DWLP_USER, 0);
        }
        break;
    default:
        break;
    }
    return FALSE;
}

}  // namespace

bool showBatch(HWND owner, std::vector<std::wstring> files) {
    BatchContext ctx;
    ctx.owner = owner;
    files.erase(std::remove_if(files.begin(), files.end(), [](const std::wstring& path) { return path.empty(); }),
                files.end());
    ctx.files = std::move(files);
    const FontTemplate font = messageFont();
    std::vector<BYTE> bytes = buildTemplate(font);
    const INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr),
                                                   reinterpret_cast<LPCDLGTEMPLATEW>(bytes.data()), owner,
                                                   batchDialogProc, LPARAM(&ctx));
    if (result == -1 && ctx.worker.joinable()) {
        ctx.cancel = true;
        ctx.worker.join();
    }
    return ctx.wrote;
}
