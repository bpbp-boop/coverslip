// Time from starting a viewer until its picture is on screen, for comparing viewers fairly. A window title or an
// empty window doesn't count: this records the window's own pixels until they settle, then finds when they first
// looked like the final picture. A rough preview counts; a window still hidden by a cloak doesn't.
// Usage: bench RUNS IMAGE VIEWER.EXE [VIEWER.EXE ...]      Runs are interleaved, and the first round is discarded.
#include <windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

namespace {

constexpr int kGrid = 24;                   // samples a grid across the middle half of the window
constexpr double kSettleMs = 2500;
constexpr double kSimilar = 24;             // mean difference per channel, of 255

using Sample = std::vector<BYTE>;

struct Search {
    DWORD process;
    HWND window;
};

HWND shownWindow(DWORD process) {
    Search search{process, nullptr};
    EnumWindows(
        [](HWND h, LPARAM l) -> BOOL {
            auto& s = *reinterpret_cast<Search*>(l);
            DWORD owner = 0, cloaked = 0;
            RECT r{};
            GetWindowThreadProcessId(h, &owner);
            if (owner != s.process || !IsWindowVisible(h) || !GetClientRect(h, &r) || r.right < 200 || r.bottom < 200)
                return TRUE;
            DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
            if (cloaked) return TRUE;
            s.window = h;
            return FALSE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.window;
}

Sample sample(HWND window) {
    RECT r{};
    GetClientRect(window, &r);
    HDC from = GetDC(window), to = CreateCompatibleDC(from);
    BITMAPINFO info{{sizeof(BITMAPINFOHEADER), kGrid, -kGrid, 1, 32}};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(from, &info, 0, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(to, bitmap);
    SetStretchBltMode(to, COLORONCOLOR);
    StretchBlt(to, 0, 0, kGrid, kGrid, from, r.right / 4, r.bottom / 4, r.right / 2, r.bottom / 2, SRCCOPY);
    GdiFlush();
    const auto* bytes = static_cast<const BYTE*>(bits);
    Sample result(bytes, bytes + kGrid * kGrid * 4);
    SelectObject(to, old);
    DeleteObject(bitmap);
    DeleteDC(to);
    ReleaseDC(window, from);
    return result;
}

bool similar(const Sample& a, const Sample& b) {
    double total = 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (i % 4 != 3) total += std::abs(a[i] - b[i]);
    return total / (kGrid * kGrid * 3) < kSimilar;
}

double percentile(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v[size_t(p * (v.size() - 1))];
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return puts("usage: bench RUNS IMAGE VIEWER.EXE [VIEWER.EXE ...]"), 2;
    const int runs = _wtoi(argv[1]);
    std::vector<std::vector<double>> times(argc);
    std::vector<RECT> sizes(argc);
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    for (int run = 0; run <= runs; ++run) {
        for (int i = 3; i < argc; ++i) {
            std::wstring command = std::wstring(L"\"") + argv[i] + L"\" \"" + argv[2] + L"\"";
            STARTUPINFOW startup{sizeof startup};
            PROCESS_INFORMATION process{};
            LARGE_INTEGER start, now;
            QueryPerformanceCounter(&start);
            if (!CreateProcessW(argv[i], command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
                return printf("can't start %ls\n", argv[i]), 1;
            std::vector<std::pair<double, Sample>> history;
            HWND window = nullptr;
            for (double ms = 0; ms < kSettleMs; Sleep(0)) {
                if (!window) window = shownWindow(process.dwProcessId);
                Sample seen = window ? sample(window) : Sample{};
                QueryPerformanceCounter(&now);
                ms = (now.QuadPart - start.QuadPart) * 1000.0 / frequency.QuadPart;
                if (window && (history.empty() || history.back().second != seen)) history.emplace_back(ms, std::move(seen));
            }
            if (history.empty()) return printf("%ls showed no window\n", argv[i]), 1;
            // The start of the last unbroken stretch that looks like the end result.
            size_t first = history.size() - 1;
            while (first && similar(history[first - 1].second, history.back().second)) --first;
            GetClientRect(window, &sizes[i]);
            if (run) times[i].push_back(history[first].first);
            TerminateProcess(process.hProcess, 0);
            WaitForSingleObject(process.hProcess, 3000);
            CloseHandle(process.hProcess);
            CloseHandle(process.hThread);
            Sleep(200);
        }
    }
    for (int i = 3; i < argc; ++i)
        printf("%7.1f ms median  (%.1f to %.1f, %zu runs)  %ldx%ld window  %ls\n", percentile(times[i], .5),
               percentile(times[i], .1), percentile(times[i], .9), times[i].size(), sizes[i].right, sizes[i].bottom,
               argv[i]);
}
