#pragma once
#include <windows.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

#include "../shared/protocol.h"

struct HandleCloser {
    void operator()(HANDLE h) const {
        if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

struct ViewCloser {
    void operator()(const void* p) const { UnmapViewOfFile(p); }
};

// Opaque BGRA pixels in shared memory, width * height * 4 bytes.
struct Pixels {
    std::unique_ptr<const void, ViewCloser> data;
    uint32_t width = 0, height = 0;
};

struct TimerCloser {
    void operator()(PTP_TIMER timer) const;
};

// Owns the sandboxed decoder process. Use from one thread, but for interrupt and abandon. Restarts the process if it
// dies. A file may hold it up forever, so every call ends after a minute, with Status::Crashed.
class Decoder {
public:
    Decoder() = default;
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    bool start();
    Reply open(const std::wstring& path, SIZE box);
    Reply render(uint32_t width, uint32_t height, Region source, bool draft, Pixels& out,
                 uint32_t background = kBackground & 0xff);
    Reply edit(const Edit& edit);
    // Encodes part of the edited image into `file`, which must be empty and open for writing.
    Reply save(HANDLE file, Region source, SaveFormat format, uint32_t quality);
    Reply nextFrame() { return call({Op::NextFrame}); }
    void close() {
        if (process_) call({Op::Close});
    }

    // Any thread: ends a call that has been running for this long, by ending the process.
    void interrupt(ULONGLONG milliseconds);
    // Any thread: ends a running call, and makes all later ones fail.
    void abandon();

private:
    Reply call(Request request, HANDLE local = nullptr, DWORD access = 0);
    void stop();

    UniqueHandle process_, job_, requests_, replies_;
    std::mutex mutex_;  // for job_ and what follows
    ULONGLONG callSince_ = 0;  // 0 between calls
    std::atomic<bool> interrupted_ = false;  // the last call
    bool abandoned_ = false;
    std::unique_ptr<TP_TIMER, TimerCloser> limit_;  // last, because it uses the others until it's gone
};
