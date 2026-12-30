#include "dialogs.h"

#include <commctrl.h>
#include <knownfolders.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#define kCommonControlsManifest \
    "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
    "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\""
#pragma comment(linker, kCommonControlsManifest)
#undef kCommonControlsManifest

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint64_t kMaxPixels = 268435456ULL;
constexpr uint64_t kDisplayCap = uint64_t(kMaxEditSide) + 1;
constexpr uint64_t kPercentDisplayCap = 9999999999ULL;
constexpr int kEditLimit = 10;

struct ComScope {
    const HRESULT hr;

    ComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

struct SaveExtension {
    const wchar_t* extension;
    SaveFormat format;
};

constexpr SaveExtension kSaveExtensions[] = {
    {L"jpg", SaveFormat::Jpeg},  {L"jpeg", SaveFormat::Jpeg}, {L"png", SaveFormat::Png},
    {L"webp", SaveFormat::Webp}, {L"tif", SaveFormat::Tiff},  {L"tiff", SaveFormat::Tiff},
    {L"bmp", SaveFormat::Bmp},
};

// Dialog template construction. Coordinates are kept as 96-DPI pixels and scaled for display.
constexpr WORD kButtonClass = 0x0080;
constexpr WORD kEditClass = 0x0081;
constexpr WORD kStaticClass = 0x0082;

constexpr int kSizeClientWidth = 400;
constexpr int kSizeClientHeight = 232;

constexpr int kWidthId = 1001;
constexpr int kHeightId = 1002;
constexpr int kKeepId = 1003;
constexpr int kPercentId = 1004;
constexpr int k25Id = 1005;
constexpr int k50Id = 1006;
constexpr int k200Id = 1007;
constexpr int kWidthLabelId = 1011;
constexpr int kHeightLabelId = 1012;
constexpr int kPercentLabelId = 1013;
constexpr int kPercentSuffixId = 1014;
constexpr int kSeparatorId = 1015;

struct ControlSpec {
    DWORD id;
    WORD cls;
    DWORD style;
    DWORD exStyle;
    const wchar_t* text;
    int x, y, w, h;
};

constexpr ControlSpec kSizeControls[] = {
    {kWidthLabelId, kStaticClass, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"&Width:", 16, 16, 60, 20},
    {kWidthId, kEditClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 80, 13, 100, 26},
    {kHeightLabelId, kStaticClass, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"&Height:", 16, 50, 60, 20},
    {kHeightId, kEditClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"", 80, 47, 100, 26},
    {kKeepId, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 0, L"&Keep proportions",
     16, 82, 160, 22},
    {kSeparatorId, kStaticClass, WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ, 0, L"", 16, 112, 368, 2},
    {kPercentLabelId, kStaticClass, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"&Percent:", 16, 132, 60, 20},
    {kPercentId, kEditClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL | ES_NUMBER,
     WS_EX_CLIENTEDGE, L"100", 80, 129, 60, 26},
    {kPercentSuffixId, kStaticClass, WS_CHILD | WS_VISIBLE | SS_LEFT, 0, L"%", 146, 132, 16, 20},
    {k25Id, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&25%", 200, 128, 54, 28},
    {k50Id, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&50%", 258, 128, 54, 28},
    {k200Id, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"&200%", 316, 128, 68, 28},
    {IDOK, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, L"OK", 216, 188, 80, 28},
    {IDCANCEL, kButtonClass, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, L"Cancel", 304, 188, 80, 28},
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

    void add(DWORD style, DWORD exStyle, WORD x, WORD y, WORD cx, WORD cy, DWORD id, WORD cls,
             const wchar_t* title) {
        align();
        dword(0);
        dword(exStyle);
        dword(style);
        word(x);
        word(y);
        word(cx);
        word(cy);
        dword(id);
        word(0xFFFF);
        word(cls);
        text(title);
        word(0);
        ++items_;
    }

    const std::vector<BYTE>& finish() {
        bytes_[countAt_] = BYTE(items_ & 0xFF);
        bytes_[countAt_ + 1] = BYTE(items_ >> 8);
        align();
        return bytes_;
    }

private:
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

std::vector<BYTE> buildSizeTemplate(const FontTemplate& font) {
    DialogTemplate dialog(L"Resize image", dluX(kSizeClientWidth), dluY(kSizeClientHeight),
                          WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME, WS_EX_DLGMODALFRAME, font);
    for (const ControlSpec& spec : kSizeControls) {
        dialog.add(spec.style, spec.exStyle, dluX(spec.x), dluY(spec.y), dluX(spec.w), dluY(spec.h), spec.id,
                   spec.cls, spec.text);
    }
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

SIZE applySizeLayout(HWND hwnd, UINT dpi, HFONT font) {
    if (font) {
        SendMessageW(hwnd, WM_SETFONT, WPARAM(font), TRUE);
        EnumChildWindows(hwnd, setControlFont, LPARAM(font));
    }

    const int scale = int(dpi);
    for (const ControlSpec& spec : kSizeControls) {
        HWND control = GetDlgItem(hwnd, int(spec.id));
        if (!control) continue;
        MoveWindow(control, MulDiv(spec.x, scale, 96), MulDiv(spec.y, scale, 96), MulDiv(spec.w, scale, 96),
                   MulDiv(spec.h, scale, 96), FALSE);
    }

    RECT rect{0, 0, MulDiv(kSizeClientWidth, scale, 96), MulDiv(kSizeClientHeight, scale, 96)};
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

struct SizeContext {
    SIZE original{};
    HWND owner = nullptr;
    HFONT font = nullptr;
    UINT dpi = 96;
    bool updating = false;
    bool accepted = false;
    SIZE result{};
};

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

std::optional<uint64_t> parseNumber(const std::wstring& text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    for (wchar_t ch : text) {
        if (ch < L'0' || ch > L'9') return std::nullopt;
        if (value > 100000000ULL) return 1000000000ULL;
        value = value * 10 + uint64_t(ch - L'0');
    }
    return value;
}

uint64_t scaleByRatio(uint64_t value, uint64_t from, uint64_t to) {
    if (from == 0 || to == 0) return 0;
    return (value * to + from / 2) / from;
}

std::wstring dimensionText(uint64_t value) {
    if (value > kDisplayCap) value = kDisplayCap;
    return std::to_wstring(value);
}

bool readSize(HWND dialog, SIZE& size) {
    const auto width = parseNumber(readText(dialog, kWidthId));
    const auto height = parseNumber(readText(dialog, kHeightId));
    if (!width || !height) return false;
    if (*width == 0 || *height == 0 || *width > uint64_t(kMaxEditSide) || *height > uint64_t(kMaxEditSide))
        return false;
    if (*width * *height > kMaxPixels) return false;
    size.cx = LONG(*width);
    size.cy = LONG(*height);
    return true;
}

void updateOK(HWND dialog) {
    SIZE size{};
    EnableWindow(GetDlgItem(dialog, IDOK), readSize(dialog, size) ? TRUE : FALSE);
}

void applyPercent(HWND dialog, SizeContext& ctx, uint64_t percent) {
    const auto scaled = [percent](LONG original) -> uint64_t {
        if (original <= 0) return 0;
        const uint64_t value = (uint64_t(original) * percent + 50) / 100;
        if (percent > 0 && value == 0) return 1;
        return value;
    };
    const std::wstring width = dimensionText(scaled(ctx.original.cx));
    const std::wstring height = dimensionText(scaled(ctx.original.cy));
    ctx.updating = true;
    SetDlgItemTextW(dialog, kWidthId, width.c_str());
    SetDlgItemTextW(dialog, kHeightId, height.c_str());
    ctx.updating = false;
}

void onWidthChanged(HWND dialog, SizeContext& ctx) {
    const auto width = parseNumber(readText(dialog, kWidthId));
    if (!width || *width == 0 || IsDlgButtonChecked(dialog, kKeepId) != BST_CHECKED ||
        ctx.original.cx <= 0 || ctx.original.cy <= 0) {
        updateOK(dialog);
        return;
    }
    uint64_t height = scaleByRatio(*width, uint64_t(ctx.original.cx), uint64_t(ctx.original.cy));
    if (height == 0) height = 1;
    uint64_t percent = (uint64_t(*width) * 100 + uint64_t(ctx.original.cx) / 2) / uint64_t(ctx.original.cx);
    if (percent > kPercentDisplayCap) percent = kPercentDisplayCap;
    ctx.updating = true;
    SetDlgItemTextW(dialog, kHeightId, dimensionText(height).c_str());
    SetDlgItemTextW(dialog, kPercentId, std::to_wstring(percent).c_str());
    ctx.updating = false;
    updateOK(dialog);
}

void onHeightChanged(HWND dialog, SizeContext& ctx) {
    const auto height = parseNumber(readText(dialog, kHeightId));
    if (!height || *height == 0 || IsDlgButtonChecked(dialog, kKeepId) != BST_CHECKED ||
        ctx.original.cx <= 0 || ctx.original.cy <= 0) {
        updateOK(dialog);
        return;
    }
    uint64_t width = scaleByRatio(*height, uint64_t(ctx.original.cy), uint64_t(ctx.original.cx));
    if (width == 0) width = 1;
    uint64_t percent = (uint64_t(*height) * 100 + uint64_t(ctx.original.cy) / 2) / uint64_t(ctx.original.cy);
    if (percent > kPercentDisplayCap) percent = kPercentDisplayCap;
    ctx.updating = true;
    SetDlgItemTextW(dialog, kWidthId, dimensionText(width).c_str());
    SetDlgItemTextW(dialog, kPercentId, std::to_wstring(percent).c_str());
    ctx.updating = false;
    updateOK(dialog);
}

void onPercentChanged(HWND dialog, SizeContext& ctx) {
    const auto percent = parseNumber(readText(dialog, kPercentId));
    if (percent) applyPercent(dialog, ctx, *percent);
    updateOK(dialog);
}

void pressPercent(HWND dialog, SizeContext& ctx, uint64_t percent) {
    ctx.updating = true;
    SetDlgItemTextW(dialog, kPercentId, std::to_wstring(percent).c_str());
    ctx.updating = false;
    applyPercent(dialog, ctx, percent);
    updateOK(dialog);
}

INT_PTR CALLBACK sizeDialogProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    SizeContext* ctx = reinterpret_cast<SizeContext*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    switch (message) {
    case WM_INITDIALOG: {
        ctx = reinterpret_cast<SizeContext*>(lParam);
        SetWindowLongPtrW(hwnd, DWLP_USER, LPARAM(ctx));
        ctx->dpi = targetDpi(ctx->owner, hwnd);
        ctx->font = createMessageFont(ctx->dpi);
        SendDlgItemMessageW(hwnd, kWidthId, EM_SETLIMITTEXT, kEditLimit, 0);
        SendDlgItemMessageW(hwnd, kHeightId, EM_SETLIMITTEXT, kEditLimit, 0);
        SendDlgItemMessageW(hwnd, kPercentId, EM_SETLIMITTEXT, kEditLimit, 0);
        ctx->updating = true;
        SetDlgItemTextW(hwnd, kWidthId, std::to_wstring(ctx->original.cx).c_str());
        SetDlgItemTextW(hwnd, kHeightId, std::to_wstring(ctx->original.cy).c_str());
        SetDlgItemTextW(hwnd, kPercentId, L"100");
        ctx->updating = false;
        CheckDlgButton(hwnd, kKeepId, BST_CHECKED);
        const SIZE outer = applySizeLayout(hwnd, ctx->dpi, ctx->font);
        centerDialog(hwnd, ctx->owner, outer);
        updateOK(hwnd);
        HWND width = GetDlgItem(hwnd, kWidthId);
        SetFocus(width);
        if (width) SendMessageW(width, EM_SETSEL, 0, -1);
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
        const SIZE outer = applySizeLayout(hwnd, dpi, ctx->font);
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
            if (!ctx->updating) {
                switch (id) {
                case kWidthId: onWidthChanged(hwnd, *ctx); break;
                case kHeightId: onHeightChanged(hwnd, *ctx); break;
                case kPercentId: onPercentChanged(hwnd, *ctx); break;
                default: break;
                }
            }
            return TRUE;
        }
        if (code == BN_CLICKED) {
            switch (id) {
            case IDOK: {
                SIZE size{};
                if (!readSize(hwnd, size)) return TRUE;
                if (size.cx != ctx->original.cx || size.cy != ctx->original.cy) {
                    ctx->accepted = true;
                    ctx->result = size;
                }
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            case IDCANCEL:
                EndDialog(hwnd, IDCANCEL);
                return TRUE;
            case k25Id: pressPercent(hwnd, *ctx, 25); return TRUE;
            case k50Id: pressPercent(hwnd, *ctx, 50); return TRUE;
            case k200Id: pressPercent(hwnd, *ctx, 200); return TRUE;
            default: break;
            }
        }
        break;
    }
    case WM_CLOSE:
        EndDialog(hwnd, IDCANCEL);
        return TRUE;
    case WM_NCDESTROY:
        if (ctx) {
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

struct SaveType {
    SaveFormat format;
    const wchar_t* name;
    const wchar_t* pattern;
    const wchar_t* extension;
};

constexpr SaveType kSaveTypes[] = {
    {SaveFormat::Jpeg, L"JPEG (*.jpg;*.jpeg)", L"*.jpg;*.jpeg", L"jpg"},
    {SaveFormat::Png, L"PNG (*.png)", L"*.png", L"png"},
    {SaveFormat::Webp, L"WebP (lossless) (*.webp)", L"*.webp", L"webp"},
    {SaveFormat::Tiff, L"TIFF (*.tif;*.tiff)", L"*.tif;*.tiff", L"tif"},
    {SaveFormat::Bmp, L"BMP (*.bmp)", L"*.bmp", L"bmp"},
};

UINT typeIndexForFormat(SaveFormat format) {
    switch (format) {
    case SaveFormat::Jpeg: return 1;
    case SaveFormat::Png: return 2;
    case SaveFormat::Webp: return 3;
    case SaveFormat::Tiff: return 4;
    case SaveFormat::Bmp: return 5;
    }
    return 2;
}

SaveFormat formatForTypeIndex(UINT index) {
    if (index >= 1 && index <= UINT(ARRAYSIZE(kSaveTypes))) return kSaveTypes[index - 1].format;
    return SaveFormat::Png;
}

const wchar_t* extensionForTypeIndex(UINT index) {
    if (index >= 1 && index <= UINT(ARRAYSIZE(kSaveTypes))) return kSaveTypes[index - 1].extension;
    return L"png";
}

uint32_t clampQuality(uint64_t value) {
    if (value < 1) return 1;
    if (value > 100) return 100;
    return uint32_t(value);
}

uint32_t qualityFromText(const wchar_t* text, uint32_t fallback) {
    if (!text) return clampQuality(fallback);
    const wchar_t* at = text;
    while (*at == L' ' || *at == L'\t') ++at;
    bool negative = false;
    if (*at == L'+' || *at == L'-') {
        negative = *at == L'-';
        ++at;
    }
    bool digits = false;
    uint64_t value = 0;
    while (*at >= L'0' && *at <= L'9') {
        digits = true;
        if (value <= 1000) value = value * 10 + uint64_t(*at - L'0');
        ++at;
    }
    while (*at == L' ' || *at == L'\t') ++at;
    if (!digits || *at != L'\0') return clampQuality(fallback);
    if (negative && value != 0) return 1;
    return clampQuality(value);
}

constexpr DWORD kQualityId = 101;
constexpr DWORD kQualityLabelId = 102;

void setQualityVisible(IFileDialogCustomize* customize, bool visible) {
    if (!customize) return;
    const CDCONTROLSTATEF state = visible ? CDCS_ENABLEDVISIBLE : CDCS_INACTIVE;
    customize->SetControlState(kQualityId, state);
    customize->SetControlState(kQualityLabelId, state);
}

class SaveEvents final : public IFileDialogEvents {
public:
    SaveEvents(IFileDialogCustomize* customize, uint32_t fallback, bool qualityVisible, uint32_t* chosen)
        : customize_(customize), fallback_(fallback), qualityVisible_(qualityVisible), chosen_(chosen) {}

    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override { return ULONG(InterlockedDecrement(&refs_)); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IFileDialogEvents)) {
            *object = static_cast<IFileDialogEvents*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnFileOk(IFileDialog*) override {
        if (customize_ && chosen_ && qualityVisible_) {
            PWSTR text = nullptr;
            if (SUCCEEDED(customize_->GetEditBoxText(kQualityId, &text)) && text)
                *chosen_ = qualityFromText(text, fallback_);
            if (text) CoTaskMemFree(text);
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnFolderChanging(IFileDialog*, IShellItem*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnFolderChange(IFileDialog*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnSelectionChange(IFileDialog*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnShareViolation(IFileDialog*, IShellItem*,
                                               FDE_SHAREVIOLATION_RESPONSE* response) override {
        if (response) *response = FDESVR_DEFAULT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnTypeChange(IFileDialog* dialog) override {
        if (dialog) {
            UINT index = 0;
            if (SUCCEEDED(dialog->GetFileTypeIndex(&index))) {
                dialog->SetDefaultExtension(extensionForTypeIndex(index));
                qualityVisible_ = formatForTypeIndex(index) == SaveFormat::Jpeg;
                setQualityVisible(customize_, qualityVisible_);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnOverwrite(IFileDialog*, IShellItem*,
                                          FDE_OVERWRITE_RESPONSE* response) override {
        if (response) *response = FDEOR_DEFAULT;
        return S_OK;
    }

private:
    LONG refs_ = 1;
    IFileDialogCustomize* customize_;
    uint32_t fallback_;
    bool qualityVisible_;
    uint32_t* chosen_;
};

struct SplitPath {
    std::wstring folder;
    std::wstring name;
};

SplitPath splitPath(const std::wstring& path) {
    SplitPath parts;
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        parts.name = path;
        return parts;
    }
    parts.folder = path.substr(0, slash + 1);
    parts.name = path.substr(slash + 1);
    if (parts.folder.size() > 3) {
        while (parts.folder.size() > 1 && (parts.folder.back() == L'\\' || parts.folder.back() == L'/'))
            parts.folder.pop_back();
    }
    return parts;
}

std::wstring picturesPath() {
    PWSTR raw = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &raw)) && raw) path = raw;
    if (raw) CoTaskMemFree(raw);
    return path;
}

void setFolder(IFileSaveDialog* dialog, const std::wstring& folder) {
    if (folder.empty()) return;
    ComPtr<IShellItem> item;
    if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(item.GetAddressOf()))))
        dialog->SetFolder(item.Get());
}

}  // namespace

std::optional<SaveFormat> saveFormat(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) || dot + 1 == path.size())
        return std::nullopt;
    const wchar_t* extension = path.c_str() + dot + 1;
    for (const SaveExtension& known : kSaveExtensions) {
        if (CompareStringOrdinal(extension, -1, known.extension, -1, TRUE) == CSTR_EQUAL)
            return known.format;
    }
    return std::nullopt;
}

std::optional<SIZE> askSize(HWND owner, SIZE size) {
    SizeContext ctx{};
    ctx.original = size;
    ctx.owner = owner;
    const FontTemplate font = messageFont();
    std::vector<BYTE> bytes = buildSizeTemplate(font);
    const INT_PTR result = DialogBoxIndirectParamW(GetModuleHandleW(nullptr),
        reinterpret_cast<LPCDLGTEMPLATEW>(bytes.data()), owner, sizeDialogProc, LPARAM(&ctx));
    if (result == -1 || !ctx.accepted) return std::nullopt;
    return ctx.result;
}

std::optional<SaveChoice> askSave(HWND owner, const std::wstring& path, uint32_t quality) {
    ComScope com;
    if (FAILED(com.hr)) return std::nullopt;

    ComPtr<IFileSaveDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dialog.GetAddressOf()))))
        return std::nullopt;

    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return std::nullopt;
    if (FAILED(dialog->SetOptions(options | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM))) return std::nullopt;

    COMDLG_FILTERSPEC filters[ARRAYSIZE(kSaveTypes)];
    for (size_t i = 0; i < ARRAYSIZE(kSaveTypes); ++i)
        filters[i] = COMDLG_FILTERSPEC{kSaveTypes[i].name, kSaveTypes[i].pattern};
    if (FAILED(dialog->SetFileTypes(UINT(ARRAYSIZE(kSaveTypes)), filters))) return std::nullopt;

    SaveFormat startFormat = SaveFormat::Png;
    if (!path.empty()) {
        if (const auto existing = saveFormat(path)) startFormat = *existing;
    }
    const UINT startType = typeIndexForFormat(startFormat);
    dialog->SetFileTypeIndex(startType);
    dialog->SetDefaultExtension(extensionForTypeIndex(startType));

    if (path.empty()) {
        setFolder(dialog.Get(), picturesPath());
    } else {
        const SplitPath parts = splitPath(path);
        setFolder(dialog.Get(), parts.folder);
        if (!parts.name.empty()) dialog->SetFileName(parts.name.c_str());
    }

    const uint32_t initialQuality = clampQuality(quality);
    uint32_t chosenQuality = initialQuality;
    ComPtr<IFileDialogCustomize> customize;
    if (FAILED(dialog->QueryInterface(IID_PPV_ARGS(customize.GetAddressOf())))) return std::nullopt;
    customize->AddText(kQualityLabelId, L"JPEG quality (1-100)");
    customize->AddEditBox(kQualityId, L"JPEG quality (1-100)");
    customize->SetEditBoxText(kQualityId, std::to_wstring(initialQuality).c_str());
    const bool showQuality = startFormat == SaveFormat::Jpeg;
    setQualityVisible(customize.Get(), showQuality);

    SaveEvents events(customize.Get(), initialQuality, showQuality, &chosenQuality);
    DWORD cookie = 0;
    const bool advised = SUCCEEDED(dialog->Advise(&events, &cookie));
    const HRESULT shown = dialog->Show(owner);
    if (advised) dialog->Unadvise(cookie);
    if (shown != S_OK) return std::nullopt;

    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.GetAddressOf()))) return std::nullopt;
    PWSTR rawPath = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &rawPath)) || !rawPath) return std::nullopt;
    std::wstring resultPath = rawPath;
    CoTaskMemFree(rawPath);

    UINT selectedType = startType;
    if (FAILED(dialog->GetFileTypeIndex(&selectedType))) selectedType = startType;

    SaveFormat format = SaveFormat::Png;
    const auto byExtension = saveFormat(resultPath);
    if (byExtension) {
        format = *byExtension;
    } else {
        format = formatForTypeIndex(selectedType);
        const wchar_t* extension = extensionForTypeIndex(selectedType);
        if (!resultPath.empty() && resultPath.back() == L'.') {
            resultPath += extension;
        } else {
            resultPath += L'.';
            resultPath += extension;
        }
        if (GetFileAttributesW(resultPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
            const std::wstring message = L"\"" + resultPath + L"\" already exists.\nDo you want to replace it?";
            if (MessageBoxW(owner, message.c_str(), L"Coverslip", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return std::nullopt;
        }
    }
    return SaveChoice{resultPath, format, chosenQuality};
}

Unsaved askUnsaved(HWND owner, const std::wstring& name) {
    const std::wstring question = L"Save changes to " + name + L"?";
    constexpr int kSaveId = 100;
    constexpr int kDiscardId = 101;
    const TASKDIALOG_BUTTON buttons[] = {
        {kSaveId, L"Save"},
        {kDiscardId, L"Don't save"},
        {IDCANCEL, L"Cancel"},
    };
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = owner;
    config.hInstance = GetModuleHandleW(nullptr);
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.pszWindowTitle = L"Coverslip";
    config.pszMainIcon = TD_WARNING_ICON;
    config.pszMainInstruction = question.c_str();
    config.cButtons = ARRAYSIZE(buttons);
    config.pButtons = buttons;
    config.nDefaultButton = kSaveId;

    int button = IDCANCEL;
    const HRESULT hr = TaskDialogIndirect(&config, &button, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        if (button == kSaveId) return Unsaved::Save;
        if (button == kDiscardId) return Unsaved::Discard;
        return Unsaved::Cancel;
    }

    const int fallback = MessageBoxW(owner, question.c_str(), L"Coverslip",
                                     MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
    if (fallback == IDYES) return Unsaved::Save;
    if (fallback == IDNO) return Unsaved::Discard;
    return Unsaved::Cancel;
}
