#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

#include "../shared/edit.h"
#include "batch_dialog.h"
#include "clipboard.h"
#include "dialogs.h"
#include "files.h"
#include "loader.h"
#include "thumbnails.h"

namespace {

constexpr UINT_PTR kShowTimer = 1, kFrameTimer = 2, kSlideTimer = 3;
constexpr UINT kSlideMs = 5000;
constexpr float kMaxZoom = 32.0f;
constexpr float kPixelatedZoom = 2.0f;  // from here on, enlarged pixels show as squares
constexpr uint32_t kText = 0xb0b0b0;  // like kBackground a grey, so RGB and BGR order agree
constexpr wchar_t kSettings[] = L"Software\\Coverslip";

// Commands, shared by the keyboard and the menu.
enum Command : UINT {
    kOpen = 1, kSave, kSaveAs, kCopy, kPaste, kUndo, kRedo, kCrop, kResize, kSelectAll,
    kTurnLeft, kTurnRight, kFlipAcross, kFlipDown, kPrevious, kNext, kActualSize, kFit, kFullscreen, kDelete, kReload, kExit,
    kThumbnails, kBatch, kSlideshow,
};

const wchar_t* describe(Status s) {
    switch (s) {
        case Status::Io: return L"Can't read this file";
        case Status::Malformed: return L"This image is damaged";
        case Status::TooLarge: return L"This image is too large";
        case Status::Crashed: return L"The decoder stopped on this file";
        default: return L"This format isn't supported";
    }
}

class Viewer {
public:
    bool create(HINSTANCE instance, const std::wstring& path) {
        loader_.start();
        WNDCLASSEXW wc{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = proc;
        wc.hInstance = instance;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
        wc.lpszClassName = L"Coverslip";
        RegisterClassExW(&wc);
        if (!CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, L"Coverslip", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                             CW_USEDEFAULT, 1200, 800, nullptr, nullptr, instance, this))
            return false;
        BOOL dark = TRUE;
        DwmSetWindowAttribute(hwnd_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
        restorePlacement();
        loader_.attach(hwnd_);
        if (path.empty()) {
            ShowWindow(hwnd_, maximized_ ? SW_SHOWMAXIMIZED : SW_SHOWDEFAULT);
            return true;
        }
        // Do the slow window work while the image decodes, but keep it off the screen until there's a picture.
        cloak(true);
        SetTimer(hwnd_, kShowTimer, 150, nullptr);  // or until decoding turns out to be slow
        open(path);
        // Activating loads the keyboard and text services, which takes longer than decoding many images.
        if (maximized_) ShowWindow(hwnd_, SW_SHOWMAXIMIZED);
        else SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                          SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
        return true;
    }

private:
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* self = static_cast<Viewer*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        auto* self = reinterpret_cast<Viewer*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        return self ? self->handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_LOADER_RESULT: onResult(std::unique_ptr<LoaderResult>(reinterpret_cast<LoaderResult*>(lp))); return 0;
            case WM_TIMER:
                KillTimer(hwnd_, wp);
                if (wp == kShowTimer) reveal();
                if (wp == kFrameTimer) loader_.nextFrame();
                if (wp == kSlideTimer && slideshow_) step(1);
                return 0;
            case WM_PAINT: paint(); return 0;
            case WM_ERASEBKGND: return 1;
            case WM_SIZE:
                if (wp == SIZE_MINIMIZED) return 0;
                viewChanged();
                thumbnails_.resize();
                return 0;
            case WM_THUMBNAILS_DONE: {
                const std::wstring picked = wp ? thumbnails_.selected() : std::wstring();
                thumbnails_.close();
                if (!picked.empty() && picked != path_ && mayLeave()) open(picked);
                return 0;
            }
            case WM_DPICHANGED: {
                auto* r = reinterpret_cast<RECT*>(lp);
                SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                return 0;
            }
            case WM_KEYDOWN: onKey(wp); return 0;
            case WM_MOUSEWHEEL: {
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                ScreenToClient(hwnd_, &p);
                zoomAt(zoom() * std::pow(1.25f, GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA)), float(p.x), float(p.y));
                return 0;
            }
            case WM_LBUTTONDOWN:
                SetCapture(hwnd_);
                drag_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                selecting_ = width_ && (fit_ || (wp & MK_SHIFT));  // a fitted image has nowhere to move
                if (selecting_) select({});
                return 0;
            case WM_MOUSEMOVE:
                if (GetCapture() == hwnd_ && selecting_) {
                    selectBetween(drag_, {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)});
                    return 0;
                }
                if (GetCapture() == hwnd_ && !fit_) {
                    panX_ += GET_X_LPARAM(lp) - drag_.x;
                    panY_ += GET_Y_LPARAM(lp) - drag_.y;
                    drag_ = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                    viewChanged();
                }
                return 0;
            case WM_LBUTTONUP: ReleaseCapture(); return 0;
            case WM_CONTEXTMENU: showMenu({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}); return 0;
            case WM_CLOSE:
                if (mayLeave()) DestroyWindow(hwnd_);
                return 0;
            case WM_QUERYENDSESSION: return mayLeave();
            case WM_ENDSESSION:  // also how an installer asks to replace us
                if (wp) DestroyWindow(hwnd_);
                return 0;
            case WM_LBUTTONDBLCLK: toggleFullscreen(); return 0;
            case WM_DROPFILES: {
                auto drop = reinterpret_cast<HDROP>(wp);
                std::wstring path(DragQueryFileW(drop, 0, nullptr, 0), L'\0');
                DragQueryFileW(drop, 0, path.data(), UINT(path.size() + 1));
                DragFinish(drop);
                if (!path.empty() && mayLeave()) open(path);
                return 0;
            }
            case WM_DESTROY:
                savePlacement();
                thumbnails_.close();
                loader_.stop();
                forgetTemporary();
                PostQuitMessage(0);
                return 0;
        }
        return DefWindowProcW(hwnd_, msg, wp, lp);
    }

    SIZE client() const {
        RECT c;
        GetClientRect(hwnd_, &c);
        return {c.right, c.bottom};
    }

    // `temporary` files come from the clipboard, and are deleted when done with.
    void open(const std::wstring& path, bool temporary = false) {
        if (path != path_) forgetTemporary();
        temporary_ = temporary || (temporary_ && path == path_);
        path_ = path;
        KillTimer(hwnd_, kFrameTimer);
        generation_ = loader_.load(path, client());
    }

    void forgetTemporary() {
        if (temporary_) DeleteFileW(path_.c_str());
        temporary_ = false;
    }

    void clear() {
        forgetTemporary();
        history_.clear();
        path_.clear();
        generation_ = 0;
        width_ = height_ = 0;
        overview_ = {};
        detail_ = {};
        KillTimer(hwnd_, kFrameTimer);
        SetWindowTextW(hwnd_, L"Coverslip");
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void cloak(BOOL on) {
        DwmSetWindowAttribute(hwnd_, DWMWA_CLOAK, &on, sizeof on);
        cloaked_ = on;
    }

    void reveal() {
        KillTimer(hwnd_, kShowTimer);
        if (!cloaked_) return;
        cloak(false);
        SetForegroundWindow(hwnd_);
    }

    void onResult(std::unique_ptr<LoaderResult> r) {
        if (r->generation != generation_) return;
        if (r->status != Status::Ok && !r->opened && overview_.has()) return;  // keep showing what we have
        status_ = r->status;
        if (r->opened || r->edited || r->status != Status::Ok) {
            if (r->opened) {
                history_.assign(1, unedited(r->width, r->height));
                current_ = 0;
                fileWidth_ = r->width;
                fileHeight_ = r->height;
            }
            selection_ = {};
            width_ = r->status == Status::Ok ? r->width : 0;
            height_ = r->status == Status::Ok ? r->height : 0;
            overview_ = {};
            detail_ = {};
            asked_ = {};
            fit_ = true;
            panX_ = panY_ = 0;
        }
        if (r->overview.data) overview_ = Layer{std::move(r->overview), {0, 0, width_, height_}};
        if (r->detail.data && !fit_) detail_ = Layer{std::move(r->detail), r->region};
        if (r->delayMs) SetTimer(hwnd_, kFrameTimer, r->delayMs, nullptr);
        const bool opened = r->opened, edited = r->edited;
        r.reset();
        viewChanged();  // the window may have changed size since the request
        if (opened) {
            UpdateWindow(hwnd_);
            reveal();
        }
        if (opened && slideshow_) SetTimer(hwnd_, kSlideTimer, kSlideMs, nullptr);  // each picture gets its full time
        if (opened || edited) showTitle();  // after painting, so the title means the image is on screen
    }

    std::wstring name() const { return temporary_ ? L"Clipboard" : PathFindFileNameW(path_.c_str()); }

    void showTitle() {
        const auto size = [](uint32_t w, uint32_t h) { return std::to_wstring(w) + L" x " + std::to_wstring(h); };
        std::wstring title = (unsaved() ? L"*" : L"") + name();
        if (width_) title += L" - " + size(width_, height_);
        if (selection_.w) title += L" - selected " + size(selection_.w, selection_.h);
        SetWindowTextW(hwnd_, (title + L" - Coverslip").c_str());
    }

    // `region` of the image, as pixels from the decoder.
    struct Layer {
        Pixels pixels;
        Region region{};
        uint32_t width = pixels.width, height = pixels.height;

        bool has() const { return pixels.data != nullptr; }
    };

    // The decoder makes the pixels this view needs, so painting only copies them to the window. That is faster than
    // Direct2D, which also keeps over 100 MB for a 4K window.
    void paint() {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd_, &ps);
        if (overview_.has()) {
            // Front to back, each clipping what follows: every pixel is painted once, so nothing flickers.
            drawSelection(dc);
            if (!fit_) draw(dc, detail_);
            draw(dc, overview_);
            fillBackground(dc);
        } else {
            paintMessage(dc);
        }
        EndPaint(hwnd_, &ps);
    }

    void fillBackground(HDC dc) {
        RECT c;
        GetClientRect(hwnd_, &c);
        HBRUSH brush = CreateSolidBrush(kBackground);
        FillRect(dc, &c, brush);
        DeleteObject(brush);
    }

    // One axis of a layer: which of its pixels are visible, and where they go in the window.
    struct Span {
        int from, count, at, length;
    };
    static Span visible(double start, double length, uint32_t pixels, LONG window) {
        double scale = length / pixels;
        if (std::abs(length - pixels) < 1) scale = 1;  // made for this view, up to rounding
        const int from = int(std::clamp(std::floor(-start / scale), 0.0, double(pixels)));
        const int to = int(std::clamp(std::ceil((window - start) / scale), 0.0, double(pixels)));
        const int at = int(std::lround(start + from * scale));
        return {from, to - from, at, int(std::lround(start + to * scale)) - at};
    }

    void draw(HDC dc, const Layer& layer) {
        if (!layer.has()) return;
        const double z = zoom();
        const POINT o = origin();
        const SIZE c = client();
        const Region& r = layer.region;
        const Span x = visible(o.x + r.x * z, r.w * z, layer.width, c.cx);
        const Span y = visible(o.y + r.y * z, r.h * z, layer.height, c.cy);
        if (x.count <= 0 || y.count <= 0) return;
        // Start at the first visible row instead of passing one, which GDI counts from the bottom.
        const auto* rows = static_cast<const uint32_t*>(layer.pixels.data.get()) + size_t(y.from) * layer.width;
        const BITMAPINFO info{{sizeof(BITMAPINFOHEADER), LONG(layer.width), -y.count, 1, 32}};
        SetStretchBltMode(dc, COLORONCOLOR);  // squares when zoomed in; otherwise the sizes only differ briefly
        StretchDIBits(dc, x.at, y.at, x.length, y.length, x.from, 0, x.count, y.count, rows, &info, DIB_RGB_COLORS,
                      SRCCOPY);
        ExcludeClipRect(dc, x.at, y.at, x.at + x.length, y.at + y.length);
    }

    // A white outline inside a black one shows up on any picture.
    void drawSelection(HDC dc) {
        if (!selection_.w) return;
        const float z = zoom();
        const POINT o = origin();
        const Region& s = selection_;
        RECT r{o.x + std::lround(s.x * z), o.y + std::lround(s.y * z), o.x + std::lround((s.x + s.w) * z),
               o.y + std::lround((s.y + s.h) * z)};
        for (const int colour : {BLACK_BRUSH, WHITE_BRUSH}) {
            const RECT sides[] = {{r.left, r.top, r.right, r.top + 1}, {r.left, r.bottom - 1, r.right, r.bottom},
                                  {r.left, r.top, r.left + 1, r.bottom}, {r.right - 1, r.top, r.right, r.bottom}};
            for (const RECT& side : sides) {
                FillRect(dc, &side, HBRUSH(GetStockObject(colour)));
                ExcludeClipRect(dc, side.left, side.top, side.right, side.bottom);
            }
            InflateRect(&r, -1, -1);
        }
    }

    void select(const Region& region) {
        if (region == selection_) return;
        selection_ = region;
        InvalidateRect(hwnd_, nullptr, FALSE);
        showTitle();
    }

    void selectBetween(POINT a, POINT b) {
        const float z = zoom();
        const POINT o = origin();
        const auto pixel = [z](LONG at, LONG start, uint32_t limit) {
            return uint32_t(std::clamp(std::lround((at - start) / z), 0L, long(limit)));
        };
        const uint32_t x1 = pixel(std::min(a.x, b.x), o.x, width_), x2 = pixel(std::max(a.x, b.x), o.x, width_);
        const uint32_t y1 = pixel(std::min(a.y, b.y), o.y, height_), y2 = pixel(std::max(a.y, b.y), o.y, height_);
        select(x1 < x2 && y1 < y2 ? Region{x1, y1, x2 - x1, y2 - y1} : Region{});
    }

    void paintMessage(HDC dc) {
        fillBackground(dc);
        if (!path_.empty() && status_ == Status::Ok) return;  // still loading
        RECT c;
        GetClientRect(hwnd_, &c);
        NONCLIENTMETRICSW metrics{sizeof metrics};
        SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof metrics, &metrics, 0, GetDpiForWindow(hwnd_));
        HFONT font = CreateFontIndirectW(&metrics.lfMessageFont);
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kText);
        DrawTextW(dc, path_.empty() ? L"Drop an image here, or press Ctrl+O" : describe(status_), -1, &c,
                  DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        DeleteObject(font);
    }

    float fitZoom() const {
        if (!width_) return 1;
        const SIZE c = client();
        return std::min({1.0f, float(c.cx) / width_, float(c.cy) / height_});
    }
    float zoom() const { return fit_ ? fitZoom() : zoom_; }

    // Where the image's top left corner is drawn.
    POINT origin() const {
        const SIZE c = client();
        const float z = zoom();
        return {std::lround((c.cx - width_ * z) / 2 + panX_), std::lround((c.cy - height_ * z) / 2 + panY_)};
    }

    void zoomAt(float z, float x, float y) {
        if (!width_) return;
        const float before = zoom(), smallest = fitZoom();
        z = std::clamp(z, smallest, kMaxZoom);
        fit_ = z <= smallest;
        const SIZE c = client();
        const float cx = x - c.cx / 2.0f, cy = y - c.cy / 2.0f;
        panX_ = cx - (cx - panX_) * z / before;
        panY_ = cy - (cy - panY_) * z / before;
        zoom_ = z;
        viewChanged();
    }

    // Keeps the pan in range, then asks for any pixels this view lacks. Until they arrive, the overview shows.
    void viewChanged() {
        InvalidateRect(hwnd_, nullptr, FALSE);
        const SIZE c = client();
        if (!width_ || !c.cx || !c.cy) return;
        if (!fit_ && zoom_ < fitZoom()) fit_ = true;
        const float z = zoom();
        const float limitX = std::max(0.0f, (width_ * z - c.cx) / 2), limitY = std::max(0.0f, (height_ * z - c.cy) / 2);
        panX_ = std::clamp(panX_, -limitX, limitX);
        panY_ = std::clamp(panY_, -limitY, limitY);

        if (fit_) {
            detail_ = {};
            const SIZE size = fitSize(width_, height_, c);
            const Region all{0, 0, width_, height_};
            if ((uint32_t(size.cx) != overview_.width || uint32_t(size.cy) != overview_.height) && ask(all, size))
                loader_.overview(c);
            return;
        }
        const bool pixelated = z >= kPixelatedZoom;
        if (pixelated && overview_.width == width_ && overview_.height == height_) {  // already every pixel
            detail_ = {};
            asked_ = {};
            return;
        }
        const POINT o = origin();
        const auto edge = [z](LONG at, uint32_t limit) { return uint32_t(std::clamp(at / z, 0.0f, float(limit))); };
        const uint32_t left = edge(-o.x, width_ - 1), top = edge(-o.y, height_ - 1);
        const uint32_t right = std::max(left + 1, std::min(width_, edge(c.cx - o.x, width_) + 1));
        const uint32_t bottom = std::max(top + 1, std::min(height_, edge(c.cy - o.y, height_) + 1));
        const Region region{left, top, right - left, bottom - top};
        const float scale = pixelated ? 1.0f : z;
        const SIZE size{std::max(1L, std::lround(region.w * scale)), std::max(1L, std::lround(region.h * scale))};
        if (ask(region, size)) loader_.detail(region, size);
    }

    bool ask(const Region& region, SIZE size) {
        if (region == asked_.region && size.cx == asked_.size.cx && size.cy == asked_.size.cy) return false;
        asked_ = {region, size};
        return true;
    }

    void onKey(WPARAM key) {
        const SIZE c = client();
        const float cx = c.cx / 2.0f, cy = c.cy / 2.0f;
        const bool shift = GetKeyState(VK_SHIFT) < 0;
        if (GetKeyState(VK_CONTROL) < 0) {
            switch (key) {
                case 'O': run(kOpen); break;
                case 'S': run(shift ? kSaveAs : kSave); break;
                case 'C': run(kCopy); break;
                case 'V': run(kPaste); break;
                case 'Z': run(shift ? kRedo : kUndo); break;
                case 'J': run(kRedo); break;
                case 'H': run(kActualSize); break;
                case 'Y': run(kCrop); break;
                case 'R': run(kResize); break;
                case 'A': run(kSelectAll); break;
            }
            return;
        }
        switch (key) {
            case VK_LEFT: case VK_PRIOR: case VK_BACK: run(kPrevious); break;
            case VK_RIGHT: case VK_NEXT: case VK_SPACE: run(kNext); break;
            case VK_ADD: case VK_OEM_PLUS: zoomAt(zoom() * 1.25f, cx, cy); break;
            case VK_SUBTRACT: case VK_OEM_MINUS: zoomAt(zoom() / 1.25f, cx, cy); break;
            case '1': run(kActualSize); break;
            case '0': run(kFit); break;
            case 'L': run(kTurnLeft); break;
            case 'R': run(kTurnRight); break;
            case 'H': run(kFlipAcross); break;
            case 'V': run(kFlipDown); break;
            case 'S': run(kSaveAs); break;
            case 'T': run(kThumbnails); break;
            case 'B': run(kBatch); break;
            case 'W': run(kSlideshow); break;
            case VK_DELETE: run(kDelete); break;
            case VK_F5: run(kReload); break;
            case VK_F11: case VK_RETURN: run(kFullscreen); break;
            case VK_ESCAPE:
                if (slideshow_) run(kSlideshow);
                else if (selection_.w) select({});
                else run(fullscreen_ ? kFullscreen : kExit);
                break;
        }
    }

    bool enabled(UINT command) const {
        switch (command) {
            case kOpen: case kFullscreen: case kExit: case kBatch: return true;
            case kPaste: return canPasteImage();
            case kUndo: return width_ && current_ > 0;
            case kRedo: return width_ && current_ + 1 < history_.size();
            case kCrop: return selection_.w != 0;
            case kSave: return width_ && unsaved();
            case kPrevious: case kNext: case kDelete: case kThumbnails: case kSlideshow: return !path_.empty() && !temporary_;
            case kReload: return !path_.empty();
            default: return width_ != 0;
        }
    }

    void run(UINT command) {
        if (!enabled(command)) return;
        const SIZE c = client();
        const float cx = c.cx / 2.0f, cy = c.cy / 2.0f;
        const Edit now = width_ ? history_[current_] : Edit{};
        const auto turn = [&](uint32_t orientation) { apply(turned(now, fileWidth_, fileHeight_, orientation)); };
        switch (command) {
            case kOpen:
                if (std::wstring path = pickImage(hwnd_); !path.empty() && mayLeave()) open(path);
                break;
            case kSave: save(false); break;
            case kSaveAs: save(true); break;
            case kCopy: copy(); break;
            case kPaste: paste(); break;
            case kUndo: show(current_ - 1); break;
            case kRedo: show(current_ + 1); break;
            case kCrop: apply(cropped(now, selection_)); break;
            case kResize:
                if (auto size = askSize(hwnd_, {LONG(width_), LONG(height_)}))
                    apply(resized(now, uint32_t(size->cx), uint32_t(size->cy)));
                break;
            case kSelectAll: select({0, 0, width_, height_}); break;
            case kTurnLeft: turn(8); break;
            case kTurnRight: turn(6); break;
            case kFlipAcross: turn(2); break;
            case kFlipDown: turn(4); break;
            case kPrevious: step(-1); break;
            case kNext: step(1); break;
            case kActualSize: zoomAt(1, cx, cy); break;
            case kFit: zoomAt(0, cx, cy); break;
            case kFullscreen: toggleFullscreen(); break;
            case kDelete: removeCurrent(); break;
            case kReload:
                if (mayLeave()) open(path_);
                break;
            case kThumbnails: {
                if (slideshow_) toggleSlideshow();
                const size_t name = path_.find_last_of(L'\\') + 1;
                thumbnails_.open(hwnd_, path_.substr(0, name), path_.substr(name));
                break;
            }
            case kBatch: batch(); break;
            case kSlideshow: toggleSlideshow(); break;
            case kExit: PostMessageW(hwnd_, WM_CLOSE, 0, 0); break;
        }
    }

    void showMenu(POINT at) {
        if (at.x == -1 && at.y == -1) {  // from the keyboard
            const SIZE c = client();
            at = {c.cx / 2, c.cy / 2};
            ClientToScreen(hwnd_, &at);
        } else {
            RECT inside;
            POINT p = at;
            GetClientRect(hwnd_, &inside);
            ScreenToClient(hwnd_, &p);
            if (!PtInRect(&inside, p)) {  // the title bar has its own menu
                DefWindowProcW(hwnd_, WM_CONTEXTMENU, WPARAM(hwnd_), MAKELPARAM(at.x, at.y));
                return;
            }
        }
        struct Item {
            UINT command;
            const wchar_t* text;
        };
        static constexpr Item items[] = {
            {kOpen, L"&Open...\tCtrl+O"}, {kSave, L"&Save\tCtrl+S"}, {kSaveAs, L"Save &as...\tS"}, {},
            {kCopy, L"&Copy\tCtrl+C"}, {kPaste, L"&Paste\tCtrl+V"}, {kSelectAll, L"Select a&ll\tCtrl+A"}, {},
            {kUndo, L"&Undo\tCtrl+Z"}, {kRedo, L"Re&do\tCtrl+Shift+Z"}, {},
            {kCrop, L"Crop to selectio&n\tCtrl+Y"}, {kResize, L"Resi&ze...\tCtrl+R"},
            {kTurnLeft, L"Rotate left\tL"}, {kTurnRight, L"&Rotate right\tR"},
            {kFlipAcross, L"Flip &horizontally\tH"}, {kFlipDown, L"Flip &vertically\tV"}, {},
            {kActualSize, L"Actual size\t1"}, {kFit, L"&Fit to window\t0"}, {kFullscreen, L"Full screen\tF11"}, {},
            {kThumbnails, L"&Thumbnails\tT"}, {kSlideshow, L"Slidesho&w\tW"},
            {kBatch, L"&Batch convert or rename...\tB"}, {},
            {kDelete, L"Move to Recycle &Bin\tDel"}, {kExit, L"E&xit\tEsc"}};
        HMENU menu = CreatePopupMenu();
        for (const Item& item : items)
            AppendMenuW(menu, !item.command ? MF_SEPARATOR : enabled(item.command) ? MF_STRING : MF_GRAYED, item.command,
                        item.text);
        const UINT chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, hwnd_, nullptr);
        DestroyMenu(menu);
        if (chosen) run(chosen);
    }

    void toggleSlideshow() {
        slideshow_ = !slideshow_;
        if (slideshow_ != fullscreen_) toggleFullscreen();
        SetThreadExecutionState(ES_CONTINUOUS | (slideshow_ ? ES_DISPLAY_REQUIRED : 0));  // no screen saver meanwhile
        if (slideshow_) SetTimer(hwnd_, kSlideTimer, kSlideMs, nullptr);
        else KillTimer(hwnd_, kSlideTimer);
    }

    void batch() {
        if (!mayLeave()) return;
        std::vector<std::wstring> files;
        if (!path_.empty() && !temporary_) {
            const std::wstring folder = path_.substr(0, path_.find_last_of(L'\\') + 1);
            for (const std::wstring& name : imagesIn(folder)) files.push_back(folder + name);
        }
        if (!showBatch(hwnd_, std::move(files)) || path_.empty()) return;
        // This picture may have been renamed.
        if (GetFileAttributesW(path_.c_str()) != INVALID_FILE_ATTRIBUTES) return;
        if (const std::wstring next = neighbour(path_, 1); !next.empty()) open(next);
        else clear();
    }

    // A pasted picture exists nowhere else, so it counts as unsaved from the start.
    bool unsaved() const { return width_ && (temporary_ || !(history_[current_] == history_[0])); }

    void apply(const Edit& edit) {
        if (edit == history_[current_]) return;
        if (!validEdit(edit, fileWidth_, fileHeight_)) {
            MessageBeep(MB_ICONWARNING);
            return;
        }
        history_.resize(current_ + 1);
        history_.push_back(edit);
        show(current_ + 1);
    }

    void show(size_t index) {
        current_ = index;
        KillTimer(hwnd_, kFrameTimer);
        // Known now, so another edit can follow before the picture arrives.
        select({});
        generation_ = loader_.edit(history_[current_], client());
    }

    // Offers to save changes. False if the user would rather stay.
    bool mayLeave() {
        if (!unsaved()) return true;
        switch (askUnsaved(hwnd_, name())) {
            case Unsaved::Save: return save(false);
            case Unsaved::Discard: return true;
            default: return false;
        }
    }

    bool save(bool ask) {
        SaveChoice choice{path_, SaveFormat::Png, quality()};
        const auto format = saveFormat(path_);
        // TIFF and WebP files may hold more pictures than the one shown, so never replace those without asking.
        if (ask || temporary_ || !format || *format == SaveFormat::Tiff || *format == SaveFormat::Webp) {
            auto chosen = askSave(hwnd_, temporary_ ? std::wstring() : path_, choice.quality);
            if (!chosen) return false;
            choice = std::move(*chosen);
            if (choice.format == SaveFormat::Jpeg)
                RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, L"Quality", REG_DWORD, &choice.quality, sizeof(DWORD));
        } else {
            choice.format = *format;
            const Edit& e = history_[current_];
            if (e == turned(unedited(fileWidth_, fileHeight_), fileWidth_, fileHeight_, e.orientation))
                choice.quality = 100;  // only turned, which the decoder can often do without any loss
        }
        const HCURSOR before = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        const Region all{0, 0, history_[current_].width, history_[current_].height};
        const bool saved = replaceFile(choice.path, [&](HANDLE file) {
            return loader_.call([&](Decoder& decoder) {
                return decoder.save(file, all, choice.format, choice.quality).status;
            }) == Status::Ok;
        });
        SetCursor(before);
        if (!saved) {
            MessageBoxW(hwnd_, (L"Couldn't save " + choice.path).c_str(), L"Coverslip", MB_ICONERROR);
            return false;
        }
        open(choice.path);  // shows what was really written
        return true;
    }

    uint32_t quality() const {
        DWORD value = 0, size = sizeof value;
        if (RegGetValueW(HKEY_CURRENT_USER, kSettings, L"Quality", RRF_RT_REG_DWORD, nullptr, &value, &size)) return 100;
        return std::clamp<uint32_t>(value, 1, 100);
    }

    // Copies the selection, or everything.
    void copy() {
        const Edit& e = history_[current_];
        const Region part = selection_.w ? selection_ : Region{0, 0, e.width, e.height};
        const HCURSOR before = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        Pixels onWhite;
        std::vector<uint8_t> png;
        Status status = loader_.call([&](Decoder& decoder) {
            Pixels onBlack;
            Reply reply = decoder.render(part.w, part.h, part, false, onWhite, 255);
            if (reply.status == Status::Ok) reply = decoder.render(part.w, part.h, part, false, onBlack, 0);
            if (reply.status != Status::Ok) return reply.status;
            // Only a picture with transparency looks different on another background. It needs a PNG to keep that.
            if (memcmp(onWhite.data.get(), onBlack.data.get(), size_t(part.w) * part.h * 4) != 0)
                png = encodeToMemory(decoder, part);
            return Status::Ok;
        });
        if (status != Status::Ok || !copyImage(hwnd_, onWhite.data.get(), part.w, part.h, png.data(), png.size()))
            MessageBeep(MB_ICONWARNING);
        SetCursor(before);
    }

    static std::vector<uint8_t> encodeToMemory(Decoder& decoder, const Region& part) {
        std::vector<uint8_t> bytes;
        wchar_t folder[MAX_PATH + 1], path[MAX_PATH];
        if (!GetTempPath2W(MAX_PATH + 1, folder) || !GetTempFileNameW(folder, L"pic", 0, path)) return bytes;
        UniqueHandle file(CreateFileW(path, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr));
        LARGE_INTEGER size{};
        if (file.get() == INVALID_HANDLE_VALUE ||
            decoder.save(file.get(), part, SaveFormat::Png, 100).status != Status::Ok ||
            !GetFileSizeEx(file.get(), &size) || size.QuadPart > MAXDWORD ||
            !SetFilePointerEx(file.get(), {}, nullptr, FILE_BEGIN))
            return bytes;
        DWORD read = 0;
        bytes.resize(size_t(size.QuadPart));
        if (!ReadFile(file.get(), bytes.data(), DWORD(bytes.size()), &read, nullptr) || read != bytes.size()) bytes.clear();
        return bytes;
    }

    void paste() {
        if (!mayLeave()) return;
        bool temporary = false;
        if (std::wstring path = pasteImage(hwnd_, temporary); !path.empty()) open(path, temporary);
        else MessageBeep(MB_ICONWARNING);
    }

    void step(int by) {
        if (std::wstring next = neighbour(path_, by); !next.empty() && mayLeave()) open(next);
    }

    void removeCurrent() {
        const std::wstring next = neighbour(path_, 1);
        if (!recycle(hwnd_, path_)) return;
        if (next.empty()) clear();
        else open(next);
    }

    void toggleFullscreen() {
        const LONG style = GetWindowLongW(hwnd_, GWL_STYLE);
        fullscreen_ = !fullscreen_;
        if (fullscreen_) {
            MONITORINFO monitor{sizeof monitor};
            placement_.length = sizeof placement_;
            GetWindowPlacement(hwnd_, &placement_);
            GetMonitorInfoW(MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST), &monitor);
            const RECT& m = monitor.rcMonitor;
            SetWindowLongW(hwnd_, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
            SetWindowPos(hwnd_, HWND_TOP, m.left, m.top, m.right - m.left, m.bottom - m.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        } else {
            SetWindowLongW(hwnd_, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
            SetWindowPlacement(hwnd_, &placement_);
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        }
    }

    void restorePlacement() {
        WINDOWPLACEMENT saved{};
        DWORD size = sizeof saved;
        if (RegGetValueW(HKEY_CURRENT_USER, kSettings, L"Placement", RRF_RT_REG_BINARY, nullptr, &saved, &size) ||
            size != sizeof saved || saved.length != sizeof saved)
            return;
        maximized_ = saved.showCmd == SW_SHOWMAXIMIZED;
        saved.showCmd = SW_HIDE;
        SetWindowPlacement(hwnd_, &saved);  // moves windows from a missing monitor back into view
    }

    void savePlacement() {
        if (!fullscreen_) {
            placement_.length = sizeof placement_;
            GetWindowPlacement(hwnd_, &placement_);
        }
        RegSetKeyValueW(HKEY_CURRENT_USER, kSettings, L"Placement", REG_BINARY, &placement_, sizeof placement_);
    }

    HWND hwnd_ = nullptr;
    Loader loader_;
    std::wstring path_;
    uint64_t generation_ = 0;
    Status status_ = Status::Ok;
    uint32_t width_ = 0, height_ = 0;
    uint32_t fileWidth_ = 0, fileHeight_ = 0;  // before any edit
    std::vector<Edit> history_;                // the first is unedited
    size_t current_ = 0;
    Region selection_{};  // of the edited image; empty when there is none
    Thumbnails thumbnails_;
    bool slideshow_ = false;
    bool selecting_ = false, temporary_ = false;
    Layer overview_, detail_;
    struct {
        Region region{};
        SIZE size{};
    } asked_;
    bool fit_ = true, fullscreen_ = false, maximized_ = false, cloaked_ = false;
    float zoom_ = 1, panX_ = 0, panY_ = 0;
    POINT drag_{};
    WINDOWPLACEMENT placement_{};
};

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    // A portable copy may lie in a folder of downloads, which could hold a DLL named like one of Windows.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    std::wstring path;
    if (__argc > 1) {
        const std::wstring argument = __wargv[1];
        if (argument == L"--register") return FAILED(registerApp());
        if (argument == L"--unregister") return FAILED(unregisterApp());
        path.resize(32768);
        path.resize(GetFullPathNameW(argument.c_str(), DWORD(path.size()), path.data(), nullptr));
    }
    if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE)) {  // the codecs are built for it
        MessageBoxW(nullptr, L"Coverslip needs a processor with AVX2.", L"Coverslip", MB_ICONERROR);
        return 1;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    Viewer viewer;
    if (!viewer.create(instance, path)) return 1;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return int(msg.wParam);
}
