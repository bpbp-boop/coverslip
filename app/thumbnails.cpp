#include "thumbnails.h"

#include <dwmapi.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cwctype>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../shared/protocol.h"
#include "decoder.h"
#include "files.h"
#include "loader.h"

namespace {

constexpr UINT WM_THUMBNAILS_RESULT = WM_APP + 3;
constexpr wchar_t kClassName[] = L"CoverslipThumbnails";
constexpr uint64_t kDraftPixels = 30'000'000;
constexpr auto kWorkerIdle = std::chrono::seconds(3);

constexpr int kCellPicture = 160;  // at 96 DPI
constexpr int kCellPad = 10;
constexpr int kCellMargin = 8;
constexpr int kTextGap = 4;
constexpr int kTextPad = 6;
constexpr int kTextInset = 4;

constexpr COLORREF kSelectedBackground = RGB(0x2f, 0x48, 0x62);
constexpr COLORREF kSelectedBorder = RGB(0x5a, 0x80, 0xa8);
constexpr COLORREF kPlaceholder = RGB(0x28, 0x28, 0x28);
constexpr COLORREF kPlaceholderBorder = RGB(0x3c, 0x3c, 0x3c);
constexpr uint32_t kText = 0xb0b0b0;

std::vector<DWORD> decoderChildren() {
    std::vector<DWORD> pids;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof entry;
    const DWORD self = GetCurrentProcessId();
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (entry.th32ParentProcessID == self &&
                CompareStringOrdinal(entry.szExeFile, -1, L"coverslip-decoder.exe", -1, TRUE) == CSTR_EQUAL)
                pids.push_back(entry.th32ProcessID);
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pids;
}

}  // namespace

struct Thumbnails::Impl {
    enum : uint8_t { Empty = 0, Queued = 1, Loading = 2, Ready = 3, Failed = 4 };

    struct Cell {
        std::atomic<uint8_t> state{Empty};
        Pixels pixels;
    };

    struct Task {
        uint64_t generation = 0;
        size_t index = 0;
        uint32_t box = 0;
    };

    struct Result {
        uint64_t generation = 0;
        size_t index = 0;
        bool ok = false;
        Pixels pixels;
    };

    struct Worker {
        std::thread thread;
        std::atomic<bool> finished{false};
    };

    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* self = static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            self->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return DefWindowProcW(hwnd, msg, wp, lp);
        }
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        return self ? self->handle(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    bool isOpen() const { return hwnd_ != nullptr && ready_; }

    std::wstring selected() const {
        if (!isOpen() || !cells_ || selection_ >= count_) return {};
        return folder_ + names_[selection_];
    }

    bool open(HWND parent, const std::wstring& folder, const std::wstring& current) {
        close();
        std::vector<std::wstring> names = imagesIn(folder);
        if (names.empty()) return false;

        parent_ = parent;
        folder_ = folder;
        names_ = std::move(names);
        selection_ = 0;
        for (size_t i = 0; i < names_.size(); ++i) {
            if (names_[i] == current) {
                selection_ = i;
                break;
            }
        }
        if (selection_ == 0 && names_.front() != current) {
            const auto at = std::lower_bound(names_.begin(), names_.end(), current,
                                             [](const std::wstring& a, const std::wstring& b) {
                                                 return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
                                             });
            selection_ = at == names_.end() ? names_.size() - 1 : size_t(at - names_.begin());
        }
        ++generation_;
        baselinePids_ = decoderChildren();
        donePending_ = false;
        typed_.clear();
        suppressChar_ = 0;

        bgBrush_ = CreateSolidBrush(kBackground);
        selBrush_ = CreateSolidBrush(kSelectedBackground);
        selBorderBrush_ = CreateSolidBrush(kSelectedBorder);
        placeholderBrush_ = CreateSolidBrush(kPlaceholder);
        placeholderBorderBrush_ = CreateSolidBrush(kPlaceholderBorder);

        RECT client{};
        GetClientRect(parent_, &client);
        viewW_ = std::max(0, int(client.right));
        viewH_ = std::max(0, int(client.bottom));

        WNDCLASSEXW wc{sizeof wc};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &Impl::proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kClassName;
        RegisterClassExW(&wc);  // already registered is fine

        const int initialW = std::max(1, viewW_), initialH = std::max(1, viewH_);
        const HWND view = CreateWindowExW(0, kClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, initialW,
                                          initialH, parent_, nullptr, GetModuleHandleW(nullptr), this);
        if (!view) {
            close();
            return false;
        }
        hwnd_ = view;
        scrollbar_ = CreateWindowExW(0, L"SCROLLBAR", nullptr, WS_CHILD | WS_VISIBLE | SBS_VERT, 0, 0, 1, 1, hwnd_,
                                     reinterpret_cast<HMENU>(1), GetModuleHandleW(nullptr), nullptr);
        if (!scrollbar_) {
            close();
            return false;
        }
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(scrollbar_, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
        // The classic scroll bar only turns dark with the Explorer theme.
        using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
        static const SetWindowThemeFn setWindowTheme = [] {
            HMODULE uxtheme = LoadLibraryW(L"uxtheme.dll");
            return uxtheme ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(uxtheme, "SetWindowTheme")) : nullptr;
        }();
        if (setWindowTheme) setWindowTheme(scrollbar_, L"DarkMode_Explorer", nullptr);

        dpi_ = GetDpiForWindow(hwnd_);
        if (!dpi_) dpi_ = 96;
        updateMetrics();

        count_ = names_.size();
        cells_ = std::make_unique<Cell[]>(count_);
        cachedBytes_ = 0;
        unsigned cores = std::thread::hardware_concurrency();
        if (!cores) cores = 2;
        workerCount_ = std::clamp(cores, 2u, 4u);
        workers_.clear();
        for (unsigned i = 0; i < workerCount_; ++i) workers_.push_back(std::make_unique<Worker>());

        ready_ = true;
        computeLayout();
        const int row = int(selection_ / size_t(cols_));
        scrollY_ = clampScroll(margin_ + row * cellH_ + cellH_ / 2 - viewH_ / 2);
        syncScrollbar();
        SetFocus(hwnd_);
        evict();
        updateTasks();
        InvalidateRect(hwnd_, nullptr, FALSE);
        UpdateWindow(hwnd_);
        return true;
    }

    void resize() {
        if (!hwnd_ || !parent_ || !ready_) return;
        RECT client{};
        if (!GetClientRect(parent_, &client)) return;
        const int w = std::max(0, int(client.right)), h = std::max(0, int(client.bottom));
        RECT cur{};
        GetClientRect(hwnd_, &cur);
        if (int(cur.right) != w || int(cur.bottom) != h) {
            SetWindowPos(hwnd_, nullptr, 0, 0, std::max(0, w), std::max(0, h),
                         SWP_NOZORDER | SWP_NOACTIVATE);
            // WM_SIZE runs relayout synchronously when the size changes.
        } else {
            relayout();
        }
    }

    void close() {
        if (!parent_ && !hwnd_ && workers_.empty()) return;
        const HWND view = hwnd_;
        const HWND parent = parent_;
        HWND focus = nullptr;
        bool hadFocus = false;
        if (view) {
            focus = GetFocus();
            hadFocus = focus == view || (focus && IsChild(view, focus));
        }
        stopWorkers();
        waitForWorkerDecoders();
        {
            std::lock_guard lock(mutex_);
            queue_.clear();
            results_.clear();
            notifyPending_ = false;
        }
        ready_ = false;
        if (view) DestroyWindow(view);
        hwnd_ = nullptr;
        scrollbar_ = nullptr;
        parent_ = nullptr;
        if (hadFocus && parent && IsWindow(parent)) SetFocus(parent);

        if (font_) {
            DeleteObject(font_);
            font_ = nullptr;
        }
        if (bgBrush_) DeleteObject(bgBrush_);
        if (selBrush_) DeleteObject(selBrush_);
        if (selBorderBrush_) DeleteObject(selBorderBrush_);
        if (placeholderBrush_) DeleteObject(placeholderBrush_);
        if (placeholderBorderBrush_) DeleteObject(placeholderBorderBrush_);
        bgBrush_ = selBrush_ = selBorderBrush_ = placeholderBrush_ = placeholderBorderBrush_ = nullptr;

        names_.clear();
        names_.shrink_to_fit();
        folder_.clear();
        folder_.shrink_to_fit();
        cells_.reset();
        count_ = 0;
        cachedBytes_ = 0;
        rows_ = 0;
        contentH_ = 0;
        scrollY_ = 0;
        wheelAccum_ = 0;
        typed_.clear();
        suppressChar_ = 0;
        donePending_ = false;
        baselinePids_.clear();
        baselinePids_.shrink_to_fit();
        workers_.clear();
    }

private:
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp) {
        switch (msg) {
            case WM_PAINT: {
                PAINTSTRUCT ps;
                HDC dc = BeginPaint(hwnd_, &ps);
                if (ready_) paintTo(dc);
                EndPaint(hwnd_, &ps);
                return 0;
            }
            case WM_PRINTCLIENT:
                if (ready_) paintTo(reinterpret_cast<HDC>(wp));
                return 0;
            case WM_PRINT:
                if ((lp & PRF_CLIENT) && ready_) paintTo(reinterpret_cast<HDC>(wp));
                return 0;
            case WM_ERASEBKGND:
                return 1;
            case WM_SIZE:
                if (ready_) relayout();
                return 0;
            case WM_DPICHANGED_AFTERPARENT:
                if (ready_) relayout();
                return 0;
            case WM_GETDLGCODE:
                return DLGC_WANTALLKEYS;
            case WM_THUMBNAILS_RESULT:
                onResults();
                return 0;
            case WM_KEYDOWN:
                onKey(wp);
                return 0;
            case WM_CHAR:
                onChar(wp);
                return 0;
            case WM_LBUTTONDOWN: {
                SetFocus(hwnd_);
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                size_t index = 0;
                if (hitTest(p, index) && index != selection_) {
                    selection_ = index;
                    InvalidateRect(hwnd_, nullptr, FALSE);
                }
                return 0;
            }
            case WM_LBUTTONDBLCLK: {
                SetFocus(hwnd_);
                POINT p{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
                size_t index = 0;
                if (hitTest(p, index)) {
                    if (index != selection_) {
                        selection_ = index;
                        InvalidateRect(hwnd_, nullptr, FALSE);
                    }
                    pick();
                }
                return 0;
            }
            case WM_MOUSEWHEEL:
                onWheel(GET_WHEEL_DELTA_WPARAM(wp));
                return 0;
            case WM_VSCROLL:
                onScroll(wp);
                return 0;
            default:
                return DefWindowProcW(hwnd_, msg, wp, lp);
        }
    }

    int maxScroll() const { return viewH_ > 0 ? std::max(0, contentH_ - viewH_) : 0; }
    int clampScroll(int y) const { return std::clamp(y, 0, maxScroll()); }

    void updateMetrics() {
        scale_ = double(dpi_) / 96.0;
        const auto px = [this](int value) { return std::max(1, int(std::lround(value * scale_))); };
        thumbPx_ = std::max(16, px(kCellPicture));
        cellW_ = thumbPx_ + 2 * px(kCellPad);
        margin_ = px(kCellMargin);
        gap_ = px(kTextGap);
        bottomPad_ = px(kTextPad);
        inset_ = px(kTextInset);
        scrollW_ = GetSystemMetricsForDpi(SM_CXVSCROLL, dpi_);
        if (scrollW_ <= 0) scrollW_ = 17;

        if (font_) {
            DeleteObject(font_);
            font_ = nullptr;
        }
        LOGFONTW lf{};
        NONCLIENTMETRICSW metrics{};
        metrics.cbSize = sizeof metrics;
        if (SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof metrics, &metrics, 0, dpi_)) {
            lf = metrics.lfMessageFont;
        } else {
            lf.lfHeight = -MulDiv(10, int(dpi_), 72);
            lf.lfWeight = FW_NORMAL;
            wcscpy_s(lf.lfFaceName, L"Segoe UI");
        }
        font_ = CreateFontIndirectW(&lf);
        int lineHeight = int(std::lround(16 * scale_));
        if (font_ && hwnd_) {
            HDC dc = GetDC(hwnd_);
            if (dc) {
                HGDIOBJ old = SelectObject(dc, font_);
                TEXTMETRICW tm{};
                if (GetTextMetricsW(dc, &tm)) lineHeight = std::max(lineHeight, int(tm.tmHeight));
                SelectObject(dc, old);
                ReleaseDC(hwnd_, dc);
            }
        }
        textH_ = lineHeight;
        cellH_ = thumbPx_ + gap_ + textH_ + bottomPad_;
    }

    void computeLayout() {
        if (!hwnd_) return;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        viewW_ = std::max(0, int(rc.right));
        viewH_ = std::max(0, int(rc.bottom));
        const int gridW = viewW_ - scrollW_ - 2 * margin_;
        cols_ = std::max(1, gridW / std::max(1, cellW_));
        rows_ = count_ ? (count_ + size_t(cols_) - 1) / size_t(cols_) : 0;
        contentH_ = count_ ? margin_ + int(rows_) * cellH_ + margin_ : 0;
        const int used = cols_ * cellW_;
        offsetX_ = std::max(0, margin_ + std::max(0, (gridW - used) / 2));
        scrollY_ = clampScroll(scrollY_);
        if (scrollbar_) {
            SetWindowPos(scrollbar_, nullptr, std::max(0, viewW_ - scrollW_), 0, scrollW_,
                         std::max(0, viewH_), SWP_NOZORDER | SWP_NOACTIVATE);
        }
        syncScrollbar();
    }

    void syncScrollbar() {
        if (!scrollbar_) return;
        SCROLLINFO si{};
        si.cbSize = sizeof si;
        si.fMask = SIF_RANGE | SIF_PAGE | SIF_POS;
        si.nMin = 0;
        si.nMax = std::max(0, contentH_ - 1);
        si.nPage = static_cast<UINT>(std::max(0, viewH_));
        si.nPos = scrollY_;
        SetScrollInfo(scrollbar_, SB_CTL, &si, TRUE);
    }

    void relayout() {
        if (!hwnd_ || !ready_) return;
        UINT dpi = GetDpiForWindow(hwnd_);
        if (!dpi) dpi = 96;
        if (dpi != dpi_) {
            stopWorkers();
            waitForWorkerDecoders();
            dpi_ = dpi;
            updateMetrics();
            {
                std::lock_guard lock(mutex_);
                queue_.clear();
                results_.clear();
                notifyPending_ = false;
            }
            for (size_t i = 0; i < count_; ++i) {
                cells_[i].pixels = Pixels{};
                cells_[i].state.store(Empty, std::memory_order_release);
            }
            cachedBytes_ = 0;
            ++generation_;
            wheelAccum_ = 0;
        }
        computeLayout();
        evict();
        updateTasks();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    int rowsPerScreen() const { return std::max(1, viewH_ / std::max(1, cellH_)); }

    void visibleRows(int& first, int& last) const {
        first = 0;
        last = -1;
        if (!rows_ || viewH_ <= 0) return;
        const int top = scrollY_;
        const int bottom = scrollY_ + viewH_;
        if (top > margin_) first = std::min(int(rows_) - 1, (top - margin_) / cellH_);
        if (bottom > margin_) last = std::min(int(rows_) - 1, (bottom - 1 - margin_) / cellH_);
        if (last < first) last = -1;
    }

    void cacheRows(int& first, int& last) const {
        first = 1;
        last = 0;
        if (!rows_ || viewH_ <= 0) return;
        int vf = 0, vl = 0;
        visibleRows(vf, vl);
        if (vl < vf) {
            vf = vl = std::clamp(scrollY_ / std::max(1, cellH_), 0, int(rows_) - 1);
        }
        const int radius = 2 * rowsPerScreen();
        first = std::max(0, vf - radius);
        last = std::min(int(rows_) - 1, vl + radius);
    }

    void workRows(int& first, int& last) const {
        first = 1;
        last = 0;
        if (!rows_ || viewH_ <= 0) return;
        int vf = 0, vl = 0;
        visibleRows(vf, vl);
        if (vl < vf) {
            vf = vl = std::clamp(scrollY_ / std::max(1, cellH_), 0, int(rows_) - 1);
        }
        const int radius = rowsPerScreen();
        first = std::max(0, vf - radius);
        last = std::min(int(rows_) - 1, vl + radius);
    }

    void evict() {
        if (!cells_ || !rows_) return;
        int cf = 0, cl = 0;
        cacheRows(cf, cl);
        const auto evictRow = [this](int row) {
            if (row < 0 || row >= int(rows_)) return;
            const size_t begin = size_t(row) * size_t(cols_);
            const size_t end = std::min(count_, begin + size_t(cols_));
            for (size_t i = begin; i < end; ++i) {
                Cell& c = cells_[i];
                if (c.state.load(std::memory_order_acquire) == Ready) {
                    const uint64_t bytes = uint64_t(c.pixels.width) * c.pixels.height * 4;
                    cachedBytes_ = bytes <= cachedBytes_ ? cachedBytes_ - bytes : 0;
                    c.pixels = Pixels{};
                    c.state.store(Empty, std::memory_order_release);
                }
            }
        };
        if (cl < cf) {
            for (int row = 0; row < int(rows_); ++row) evictRow(row);
            cachedBytes_ = 0;
            return;
        }
        for (int row = 0; row < cf; ++row) evictRow(row);
        for (int row = cl + 1; row < int(rows_); ++row) evictRow(row);

        const uint64_t cap =
            std::max<uint64_t>(16ULL << 20, 5ULL * uint64_t(std::max(1, viewW_ - scrollW_)) *
                                                uint64_t(std::max(1, viewH_)) * 4ULL);
        if (cachedBytes_ <= cap) return;
        int vf = 0, vl = 0;
        visibleRows(vf, vl);
        struct Candidate {
            int distance;
            size_t index;
        };
        std::vector<Candidate> candidates;
        for (int row = cf; row <= cl; ++row) {
            const int distance = row < vf ? vf - row : row > vl ? row - vl : 0;
            const size_t begin = size_t(row) * size_t(cols_);
            const size_t end = std::min(count_, begin + size_t(cols_));
            for (size_t i = begin; i < end; ++i)
                if (cells_[i].state.load(std::memory_order_acquire) == Ready) candidates.push_back({distance, i});
        }
        std::sort(candidates.begin(), candidates.end(),
                  [](const Candidate& a, const Candidate& b) { return a.distance > b.distance; });
        for (const Candidate& candidate : candidates) {
            if (cachedBytes_ <= cap) break;
            Cell& c = cells_[candidate.index];
            if (c.state.load(std::memory_order_acquire) != Ready) continue;
            const uint64_t bytes = uint64_t(c.pixels.width) * c.pixels.height * 4;
            cachedBytes_ = bytes <= cachedBytes_ ? cachedBytes_ - bytes : 0;
            c.pixels = Pixels{};
            c.state.store(Empty, std::memory_order_release);
        }
    }

    void updateTasks() {
        if (!hwnd_ || !ready_ || !cells_ || !rows_) {
            std::lock_guard lock(mutex_);
            queue_.clear();
            return;
        }
        int wf = 0, wl = 0;
        workRows(wf, wl);
        bool hasTasks = false;
        {
            std::lock_guard lock(mutex_);
            for (const Task& t : queue_) {
                uint8_t expected = Queued;
                cells_[t.index].state.compare_exchange_strong(expected, Empty, std::memory_order_acq_rel);
            }
            queue_.clear();
            if (wl >= wf) {
                const auto addRow = [this](int row) {
                    const size_t begin = size_t(row) * size_t(cols_);
                    const size_t end = std::min(count_, begin + size_t(cols_));
                    for (size_t i = begin; i < end; ++i) {
                        uint8_t expected = Empty;
                        if (cells_[i].state.compare_exchange_strong(expected, Queued, std::memory_order_acq_rel))
                            queue_.push_back(Task{generation_, i, uint32_t(thumbPx_)});
                    }
                };
                int vf = 0, vl = 0;
                visibleRows(vf, vl);
                if (vl < vf) vf = vl = wf;
                for (int row = vf; row <= vl; ++row) addRow(row);
                const int radius = rowsPerScreen();
                for (int d = 1; d <= radius; ++d) {
                    if (vf - d >= wf) addRow(vf - d);
                    if (vl + d <= wl) addRow(vl + d);
                }
            }
            hasTasks = !queue_.empty();
        }
        if (hasTasks) ensureWorkers();
    }

    void workerMain(Worker& worker) {
        Decoder decoder;
        for (;;) {
            Task task{};
            bool exit = false;
            {
                std::unique_lock lock(mutex_);
                for (;;) {
                    if (quit_) {
                        exit = true;
                        break;
                    }
                    if (!queue_.empty()) {
                        task = queue_.front();
                        queue_.pop_front();
                        cells_[task.index].state.store(Loading, std::memory_order_release);
                        break;
                    }
                    if (!wake_.wait_for(lock, kWorkerIdle, [this] { return quit_ || !queue_.empty(); })) {
                        if (queue_.empty() && !quit_) {
                            exit = true;
                            break;
                        }
                    }
                }
                if (exit) {
                    worker.finished.store(true, std::memory_order_release);
                    done_.notify_all();
                }
            }
            if (exit) return;  // the decoder object, and with it its process, goes away

            Result result{};
            result.generation = task.generation;
            result.index = task.index;
            const std::wstring path = folder_ + names_[task.index];
            const SIZE box{static_cast<LONG>(task.box), static_cast<LONG>(task.box)};
            const Reply opened = decoder.open(path, box);
            if (opened.status == Status::Ok) {
                const SIZE fit = fitSize(opened.width, opened.height, box);
                const bool draft = uint64_t(opened.width) * opened.height > kDraftPixels;
                Pixels pixels;
                const Reply rendered = decoder.render(uint32_t(fit.cx), uint32_t(fit.cy),
                                                      Region{0, 0, opened.width, opened.height}, draft, pixels);
                if (rendered.status == Status::Ok && pixels.data) {
                    result.ok = true;
                    result.pixels = std::move(pixels);
                }
            }
            decoder.close();

            bool post = false;
            {
                std::lock_guard lock(mutex_);
                if (quit_) {
                    worker.finished.store(true, std::memory_order_release);
                    done_.notify_all();
                    return;
                }
                results_.push_back(std::move(result));
                if (!notifyPending_) {
                    notifyPending_ = true;
                    post = true;
                }
            }
            if (post && hwnd_) PostMessageW(hwnd_, WM_THUMBNAILS_RESULT, 0, 0);
        }
    }

    void ensureWorkers() {
        if (!hwnd_ || !ready_) return;
        for (auto& slot : workers_) {
            Worker& worker = *slot;
            if (worker.finished.load(std::memory_order_acquire)) {
                if (worker.thread.joinable()) worker.thread.join();
                worker.finished.store(false, std::memory_order_release);
            }
            if (!worker.thread.joinable()) {
                worker.finished.store(false, std::memory_order_release);
                Worker* target = &worker;
                worker.thread = std::thread([this, target] { workerMain(*target); });
            }
        }
    }

    void stopWorkers() {
        if (workers_.empty()) return;
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        wake_.notify_all();
        for (;;) {
            bool allFinished = true;
            for (auto& slot : workers_) {
                if (slot->thread.joinable() && !slot->finished.load(std::memory_order_acquire)) {
                    allFinished = false;
                    break;
                }
            }
            if (allFinished) break;
            killWorkerDecoders();
            std::unique_lock lock(mutex_);
            if (allFinishedLocked()) break;
            done_.wait_for(lock, std::chrono::milliseconds(5));
        }
        for (auto& slot : workers_)
            if (slot->thread.joinable()) slot->thread.join();
        {
            std::lock_guard lock(mutex_);
            quit_ = false;
            queue_.clear();
            results_.clear();
            notifyPending_ = false;
            for (auto& slot : workers_) slot->finished.store(false, std::memory_order_release);
        }
    }

    bool allFinishedLocked() const {
        for (auto& slot : workers_)
            if (slot->thread.joinable() && !slot->finished.load(std::memory_order_acquire)) return false;
        return true;
    }

    std::vector<DWORD> workerDecoderPids() const {
        std::vector<DWORD> pids;
        for (DWORD pid : decoderChildren()) {
            if (std::find(baselinePids_.begin(), baselinePids_.end(), pid) == baselinePids_.end())
                pids.push_back(pid);
        }
        return pids;
    }

    void killWorkerDecoders() {
        for (DWORD pid : workerDecoderPids()) {
            HANDLE process = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
            if (!process) continue;
            TerminateProcess(process, 1);
            CloseHandle(process);
        }
    }

    void waitForWorkerDecoders() {
        const ULONGLONG end = GetTickCount64() + 200;
        while (!workerDecoderPids().empty() && GetTickCount64() < end) Sleep(1);
    }

    void onResults() {
        std::deque<Result> batch;
        {
            std::lock_guard lock(mutex_);
            notifyPending_ = false;
            batch.swap(results_);
        }
        if (!hwnd_ || !cells_) return;
        int vf = 0, vl = 0;
        visibleRows(vf, vl);
        int cf = 0, cl = 0;
        cacheRows(cf, cl);
        bool visibleChanged = false;
        for (Result& result : batch) {
            if (result.generation != generation_) continue;
            if (result.index >= count_) continue;
            Cell& cell = cells_[result.index];
            if (cell.state.load(std::memory_order_acquire) != Loading) continue;
            const int row = int(result.index / size_t(cols_));
            const bool inCache = cl >= cf && row >= cf && row <= cl;
            const bool visible = vl >= vf && row >= vf && row <= vl;
            if (result.ok && result.pixels.data && inCache) {
                cell.pixels = std::move(result.pixels);
                cell.state.store(Ready, std::memory_order_release);
                cachedBytes_ += uint64_t(cell.pixels.width) * cell.pixels.height * 4;
                if (visible) visibleChanged = true;
            } else if (!result.ok) {
                if (inCache) {
                    cell.state.store(Failed, std::memory_order_release);
                    if (visible) visibleChanged = true;
                } else {
                    cell.state.store(Empty, std::memory_order_release);
                }
            } else {
                cell.state.store(Empty, std::memory_order_release);
            }
        }
        if (visibleChanged) InvalidateRect(hwnd_, nullptr, FALSE);
    }

    bool hitTest(POINT p, size_t& index) const {
        if (!cells_ || !rows_) return false;
        const int x = p.x - offsetX_;
        const int y = p.y + scrollY_ - margin_;
        if (x < 0 || y < 0) return false;
        const int col = x / std::max(1, cellW_);
        const int row = y / std::max(1, cellH_);
        if (col >= cols_ || row >= int(rows_)) return false;
        const size_t i = size_t(row) * size_t(cols_) + size_t(col);
        if (i >= count_) return false;
        index = i;
        return true;
    }

    void scrollTo(int y) {
        if (!hwnd_ || !ready_) return;
        y = clampScroll(y);
        if (y == scrollY_) return;
        scrollY_ = y;
        syncScrollbar();
        evict();
        updateTasks();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }

    void onWheel(int delta) {
        wheelAccum_ += delta;
        const int notches = wheelAccum_ / WHEEL_DELTA;
        if (!notches) return;
        wheelAccum_ -= notches * WHEEL_DELTA;
        scrollTo(scrollY_ - notches * 3 * cellH_);
    }

    void onScroll(WPARAM wp) {
        if (!ready_) return;
        switch (LOWORD(wp)) {
            case SB_LINEUP: scrollTo(scrollY_ - cellH_); break;
            case SB_LINEDOWN: scrollTo(scrollY_ + cellH_); break;
            case SB_PAGEUP: scrollTo(scrollY_ - std::max(1, viewH_ - cellH_)); break;
            case SB_PAGEDOWN: scrollTo(scrollY_ + std::max(1, viewH_ - cellH_)); break;
            case SB_THUMBPOSITION:
            case SB_THUMBTRACK: {
                SCROLLINFO si{};
                si.cbSize = sizeof si;
                si.fMask = SIF_TRACKPOS;
                if (GetScrollInfo(scrollbar_, SB_CTL, &si)) scrollTo(si.nTrackPos);
                break;
            }
            case SB_TOP: scrollTo(0); break;
            case SB_BOTTOM: scrollTo(maxScroll()); break;
            default: break;
        }
    }

    void ensureVisible(size_t index) {
        if (!rows_ || viewH_ <= 0) return;
        const int row = int(index / size_t(cols_));
        const int top = margin_ + row * cellH_;
        const int bottom = top + cellH_;
        if (top - margin_ < scrollY_)
            scrollTo(top - margin_);
        else if (bottom + margin_ > scrollY_ + viewH_)
            scrollTo(bottom + margin_ - viewH_);
    }

    void moveSelection(ptrdiff_t target) {
        if (!count_) return;
        const ptrdiff_t clamped = std::clamp(target, ptrdiff_t(0), ptrdiff_t(count_) - 1);
        const size_t index = size_t(clamped);
        if (index != selection_) {
            selection_ = index;
            ensureVisible(index);
            InvalidateRect(hwnd_, nullptr, FALSE);
        } else {
            ensureVisible(index);
        }
    }

    void moveVertical(int direction) {
        if (!count_) return;
        const size_t row = selection_ / size_t(cols_);
        const size_t col = selection_ % size_t(cols_);
        size_t targetRow = row;
        if (direction < 0) {
            if (row > 0) targetRow = row - 1;
        } else if (row + 1 < rows_) {
            if ((row + 1) * size_t(cols_) + col < count_) targetRow = row + 1;
        }
        moveSelection(ptrdiff_t(targetRow * size_t(cols_) + col));
    }

    void moveRows(ptrdiff_t deltaRows) {
        if (!count_) return;
        const ptrdiff_t row = ptrdiff_t(selection_ / size_t(cols_));
        const size_t col = selection_ % size_t(cols_);
        const ptrdiff_t targetRow = std::clamp(row + deltaRows, ptrdiff_t(0), ptrdiff_t(rows_) - 1);
        size_t target = size_t(targetRow) * size_t(cols_) + col;
        if (target >= count_) target = count_ - 1;
        moveSelection(ptrdiff_t(target));
    }

    void onKey(WPARAM key) {
        if (!count_) return;
        ptrdiff_t pageRows = ptrdiff_t(std::max(1, viewH_ - 2 * margin_)) / std::max(1, cellH_);
        if (pageRows < 1) pageRows = 1;
        switch (key) {
            case VK_LEFT: moveSelection(ptrdiff_t(selection_) - 1); break;
            case VK_RIGHT: moveSelection(ptrdiff_t(selection_) + 1); break;
            case VK_UP: moveVertical(-1); break;
            case VK_DOWN: moveVertical(1); break;
            case VK_PRIOR: moveRows(-pageRows); break;
            case VK_NEXT: moveRows(pageRows); break;
            case VK_HOME: moveSelection(0); break;
            case VK_END: moveSelection(ptrdiff_t(count_) - 1); break;
            case VK_RETURN: pick(); break;
            case VK_ESCAPE: cancel(); break;
            case 'T': cancel(); break;
            default:
                if (key >= 'A' && key <= 'Z') {
                    const wchar_t ch = static_cast<wchar_t>(towlower(static_cast<wint_t>(key)));
                    suppressChar_ = static_cast<wchar_t>(key);
                    suppressAt_ = GetTickCount64();
                    typeLetter(ch);
                }
                break;
        }
    }

    bool startsWith(const std::wstring& name, const std::wstring& prefix) const {
        return name.size() >= prefix.size() &&
               CompareStringOrdinal(name.c_str(), int(prefix.size()), prefix.c_str(), int(prefix.size()), TRUE) ==
                   CSTR_EQUAL;
    }

    bool jumpToPrefix(const std::wstring& prefix, bool keepMatchingCurrent) {
        if (!count_ || prefix.empty()) return false;
        if (keepMatchingCurrent && startsWith(names_[selection_], prefix)) return true;
        for (size_t k = 1; k <= count_; ++k) {
            const size_t i = (selection_ + k) % count_;
            if (startsWith(names_[i], prefix)) {
                moveSelection(ptrdiff_t(i));
                return true;
            }
        }
        return false;
    }

    void typeLetter(wchar_t ch) {
        const ULONGLONG now = GetTickCount64();
        if (now - typedAt_ > 1200) typed_.clear();
        typedAt_ = now;
        if (typed_.size() >= 32) typed_.clear();
        typed_.push_back(ch);
        std::wstring prefix = typed_;
        bool same = true;
        for (wchar_t c : prefix) {
            if (std::towlower(c) != std::towlower(prefix.front())) {
                same = false;
                break;
            }
        }
        if (same) {
            prefix.assign(1, prefix.back());
            jumpToPrefix(prefix, false);
            return;
        }
        if (jumpToPrefix(prefix, typed_.size() > 1)) return;
        prefix.assign(1, ch);
        typed_.assign(1, ch);
        jumpToPrefix(prefix, false);
    }

    void onChar(WPARAM wp) {
        if (wp < 32 || wp == 127) return;
        const wchar_t ch = static_cast<wchar_t>(wp);
        const ULONGLONG now = GetTickCount64();
        if (suppressChar_ && now - suppressAt_ < 300 &&
            std::towlower(static_cast<wint_t>(ch)) == std::towlower(static_cast<wint_t>(suppressChar_))) {
            suppressChar_ = 0;  // the character this key already handled
            return;
        }
        suppressChar_ = 0;
        if (ch == L't' || ch == L'T') return;  // T closes the view
        if (!std::iswprint(static_cast<wint_t>(ch))) return;
        typeLetter(ch);
    }

    void pick() {
        if (donePending_ || !parent_) return;
        donePending_ = true;
        PostMessageW(parent_, WM_THUMBNAILS_DONE, 1, 0);
    }

    void cancel() {
        if (donePending_ || !parent_) return;
        donePending_ = true;
        PostMessageW(parent_, WM_THUMBNAILS_DONE, 0, 0);
    }

    void paintTo(HDC dc) {
        if (!bgBrush_ || !cells_ || !rows_) return;
        RECT client{};
        GetClientRect(hwnd_, &client);
        int first = 0, last = -1;
        visibleRows(first, last);

        const int saved = SaveDC(dc);
        if (last >= first) {
            for (int row = first; row <= last; ++row) {
                const size_t begin = size_t(row) * size_t(cols_);
                const size_t end = std::min(count_, begin + size_t(cols_));
                const int y = margin_ + row * cellH_ - scrollY_;
                for (size_t i = begin; i < end; ++i) {
                    const int col = int(i - begin);
                    const int x = offsetX_ + col * cellW_;
                    ExcludeClipRect(dc, x, y, x + cellW_, y + cellH_);
                }
            }
        }
        FillRect(dc, &client, bgBrush_);
        RestoreDC(dc, saved);
        if (last < first) return;

        HGDIOBJ oldFont = font_ ? SelectObject(dc, font_) : nullptr;
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kText);
        SetStretchBltMode(dc, COLORONCOLOR);
        for (int row = first; row <= last; ++row) {
            const size_t begin = size_t(row) * size_t(cols_);
            const size_t end = std::min(count_, begin + size_t(cols_));
            const int y = margin_ + row * cellH_ - scrollY_;
            for (size_t i = begin; i < end; ++i) {
                const int col = int(i - begin);
                const int x = offsetX_ + col * cellW_;
                const RECT cell{x, y, x + cellW_, y + cellH_};
                const bool chosen = i == selection_;
                FillRect(dc, &cell, chosen ? selBrush_ : bgBrush_);
                if (chosen) FrameRect(dc, &cell, selBorderBrush_);

                const RECT box{x + (cellW_ - thumbPx_) / 2, y, x + (cellW_ - thumbPx_) / 2 + thumbPx_,
                               y + thumbPx_};
                const Cell& c = cells_[i];
                const uint8_t state = c.state.load(std::memory_order_acquire);
                if (state == Ready && c.pixels.data) {
                    const int w = int(c.pixels.width), h = int(c.pixels.height);
                    const int ix = box.left + (thumbPx_ - w) / 2;
                    const int iy = box.top + (thumbPx_ - h) / 2;
                    BITMAPINFO info{};
                    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    info.bmiHeader.biWidth = LONG(w);
                    info.bmiHeader.biHeight = -LONG(h);
                    info.bmiHeader.biPlanes = 1;
                    info.bmiHeader.biBitCount = 32;
                    info.bmiHeader.biCompression = BI_RGB;
                    StretchDIBits(dc, ix, iy, w, h, 0, 0, w, h, c.pixels.data.get(), &info, DIB_RGB_COLORS, SRCCOPY);
                } else {
                    RECT inner{box.left + 1, box.top + 1, box.right - 1, box.bottom - 1};
                    FillRect(dc, &inner, placeholderBrush_);
                    FrameRect(dc, &box, placeholderBorderBrush_);
                }

                RECT text{x + inset_, y + thumbPx_ + gap_, x + cellW_ - inset_,
                          y + thumbPx_ + gap_ + textH_};
                DrawTextW(dc, names_[i].c_str(), -1, &text,
                          DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        }
        if (oldFont) SelectObject(dc, oldFont);
    }

    HWND parent_ = nullptr;
    HWND hwnd_ = nullptr;
    HWND scrollbar_ = nullptr;
    std::wstring folder_;
    std::vector<std::wstring> names_;
    std::unique_ptr<Cell[]> cells_;
    size_t count_ = 0;
    size_t selection_ = 0;
    uint64_t generation_ = 0;
    bool ready_ = false;
    bool donePending_ = false;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;
    std::deque<Task> queue_;
    std::deque<Result> results_;
    bool quit_ = false;
    bool notifyPending_ = false;
    unsigned workerCount_ = 0;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::vector<DWORD> baselinePids_;

    UINT dpi_ = 96;
    double scale_ = 1.0;
    int thumbPx_ = kCellPicture;
    int cellW_ = 180;
    int cellH_ = 198;
    int margin_ = kCellMargin;
    int gap_ = kTextGap;
    int bottomPad_ = kTextPad;
    int inset_ = kTextInset;
    int textH_ = 16;
    int scrollW_ = 17;
    int cols_ = 1;
    size_t rows_ = 0;
    int offsetX_ = 0;
    int contentH_ = 0;
    int viewW_ = 0;
    int viewH_ = 0;
    int scrollY_ = 0;
    int wheelAccum_ = 0;
    uint64_t cachedBytes_ = 0;
    std::wstring typed_;
    ULONGLONG typedAt_ = 0;
    wchar_t suppressChar_ = 0;
    ULONGLONG suppressAt_ = 0;

    HFONT font_ = nullptr;
    HBRUSH bgBrush_ = nullptr;
    HBRUSH selBrush_ = nullptr;
    HBRUSH selBorderBrush_ = nullptr;
    HBRUSH placeholderBrush_ = nullptr;
    HBRUSH placeholderBorderBrush_ = nullptr;
};

Thumbnails::Thumbnails() = default;

Thumbnails::~Thumbnails() {
    if (impl_) impl_->close();
}

bool Thumbnails::open(HWND parent, const std::wstring& folder, const std::wstring& current) {
    if (!impl_) impl_ = std::make_unique<Impl>();
    if (!impl_->open(parent, folder, current)) {
        impl_.reset();
        return false;
    }
    return true;
}

void Thumbnails::close() {
    if (impl_) {
        impl_->close();
        impl_.reset();
    }
}

bool Thumbnails::isOpen() const { return impl_ && impl_->isOpen(); }

void Thumbnails::resize() {
    if (impl_) impl_->resize();
}

std::wstring Thumbnails::selected() const { return impl_ ? impl_->selected() : std::wstring(); }
