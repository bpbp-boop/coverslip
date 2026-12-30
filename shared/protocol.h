#pragma once
#include <cstdint>

// Fixed-size messages over two anonymous pipes between the app and the sandboxed decoder.
// The app treats every Reply as untrusted. It creates all shared memory itself.

constexpr uint32_t kBackground = 0x1c1c1c;  // shown around images and through their transparent parts

// Files up to this size are copied into the decoder. Larger ones are mapped, so nobody may write to them meanwhile.
constexpr uint64_t kCopyFileBytes = 64 << 20;

enum class Op : uint32_t {
    Open = 1,       // handle = read-only file; replies with the upright image's size
    Render = 2,     // handle = writable section of width * height * 4 bytes; filled with BGRA over kBackground
    NextFrame = 3,  // moves an animation on by one frame
    Close = 4,      // releases the file and its pixels
    Edit = 5,       // replaces the edit; replies with the edited image's size
    Save = 6,       // handle = writable empty file; `source` of the edited image is encoded into it
};

enum class SaveFormat : uint32_t { Jpeg = 1, Png = 2, Webp = 3, Tiff = 4, Bmp = 5 };

enum class Status : uint32_t { Ok = 0, Unsupported = 1, Malformed = 2, TooLarge = 3, Io = 4, Crashed = 5 };

struct Region {
    uint32_t x, y, w, h;
    bool operator==(const Region&) const = default;
};

constexpr uint32_t kMaxSide = 1 << 28;  // of a picture that can be shown
constexpr uint32_t kMaxEditSide = 65535;

// See edit.h.
struct Edit {
    uint32_t orientation;    // as in EXIF, 1 to 8, on top of the file's own
    Region crop;             // of the turned image
    uint32_t width, height;  // what the crop is resized to
    bool operator==(const Edit&) const = default;
};

struct Request {
    Op op;
    uint32_t width, height;  // Render: output size. Open: the box the image will be shown in
    uint32_t draft;  // Render: nonzero trades quality for speed
    uint64_t handle;  // already duplicated into the decoder, which closes it
    Region source;    // Render, Save: which pixels of the edited image
    uint32_t background;  // Render: grey level behind transparent parts
    SaveFormat format;    // Save
    uint32_t quality;     // Save: 1 to 100, for JPEG
    Edit edit;            // Edit
};

struct Reply {
    Status status;
    uint32_t width, height;
    uint32_t delayMs;  // Render, NextFrame: how long to show this frame; 0 when nothing follows
};
