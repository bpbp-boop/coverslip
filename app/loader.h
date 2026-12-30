#pragma once
#include <windows.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "decoder.h"

constexpr UINT WM_LOADER_RESULT = WM_APP + 1;  // lParam owns a LoaderResult

struct LoaderResult {
    uint64_t generation = 0;
    bool opened = false;  // the first result for a file
    bool edited = false;  // the first result after an edit
    Status status = Status::Ok;
    uint32_t width = 0, height = 0;
    Pixels overview;  // the whole image
    Pixels detail;    // `region` of it, sharper than the overview
    Region region{};
    uint32_t delayMs = 0;
};

// The largest size with the image's shape that fits in the box. Never enlarges.
SIZE fitSize(uint32_t width, uint32_t height, SIZE box);

// Runs the decoder off the UI thread. A newer request of a kind replaces one still waiting.
class Loader {
public:
    void start();                               // begins launching the decoder
    void attach(HWND target) { target_ = target; }  // call before the first load
    void stop();
    uint64_t load(std::wstring path, SIZE box);
    // Shows the current file with this edit instead. Results of earlier requests become out of date.
    uint64_t edit(const Edit& edit, SIZE box);
    // Runs `work` on the loader's thread, with the file open and edited, and waits. Returns its result.
    Status call(std::function<Status(Decoder&)> work);
    void overview(SIZE size);
    void detail(Region region, SIZE size);
    void nextFrame();

private:
    struct Detail {
        Region region;
        SIZE size;
    };
    struct Jobs {
        std::optional<std::wstring> path;
        std::optional<Edit> edit;
        std::function<Status(Decoder&)> work;
        std::optional<SIZE> overview;
        std::optional<Detail> detail;
        bool nextFrame = false;
        bool any() const { return path || edit || work || overview || detail || nextFrame; }
    };
    template <class Change>
    void post(Change change);
    void run();
    // Ends the decoding of a picture nobody waits for any more, but not a quick one: a new process takes a moment too.
    void hurry() { decoder_.interrupt(1000); }

    HWND target_ = nullptr;
    Decoder decoder_;  // for the thread, except to interrupt it
    std::thread thread_;
    std::mutex mutex_;
    std::condition_variable wake_;
    Jobs jobs_;
    uint64_t generation_ = 0;
    std::optional<Status> workDone_;
    bool quit_ = false;
};
