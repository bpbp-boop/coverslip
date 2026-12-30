#pragma once
#include <windows.h>

#include <memory>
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

// Owns the sandboxed decoder process. Use from one thread. Restarts the process if it dies.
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

private:
    Reply call(Request request, HANDLE local = nullptr, DWORD access = 0);
    void stop();

    UniqueHandle process_, job_, requests_, replies_;
};
