#include "clipboard.h"

#include <shellapi.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kPngFormat[] = L"PNG";
constexpr wchar_t kMimePngFormat[] = L"image/png";
constexpr wchar_t kJfifFormat[] = L"JFIF";

static_assert(sizeof(BITMAPFILEHEADER) == 14);

bool openClipboard(HWND owner) {
    for (int attempt = 0; attempt < 11; ++attempt) {
        if (OpenClipboard(owner)) return true;
        if (attempt < 10) Sleep(10);
    }
    return false;
}

struct ClipboardLock {
    const bool open;

    explicit ClipboardLock(HWND owner) : open(openClipboard(owner)) {}
    ~ClipboardLock() {
        if (open) CloseClipboard();
    }
    ClipboardLock(const ClipboardLock&) = delete;
    ClipboardLock& operator=(const ClipboardLock&) = delete;
};

uint16_t readU16(const unsigned char* data, size_t at) {
    uint16_t value;
    std::memcpy(&value, data + at, sizeof value);
    return value;
}

uint32_t readU32(const unsigned char* data, size_t at) {
    uint32_t value;
    std::memcpy(&value, data + at, sizeof value);
    return value;
}

int32_t readI32(const unsigned char* data, size_t at) {
    int32_t value;
    std::memcpy(&value, data + at, sizeof value);
    return value;
}

struct DibInfo {
    uint64_t size;
    uint32_t offset;
};

// Reads only the header fields that decide where the pixels start; the DIB itself is never decoded here.
bool parseDib(const unsigned char* data, uint64_t size, DibInfo& info) {
    if (size < 4) return false;
    const uint32_t headerSize = readU32(data, 0);
    uint32_t width = 0;
    int64_t height = 0;
    uint32_t bits = 0;
    uint32_t compression = 0;
    uint32_t maskBytes = 0;
    uint32_t paletteEntries = 0;
    uint64_t entrySize = 4;
    if (headerSize == 12) {
        if (size < 12) return false;
        const int16_t w = int16_t(readU16(data, 4));
        const int16_t h = int16_t(readU16(data, 6));
        const uint16_t planes = readU16(data, 8);
        bits = readU16(data, 10);
        if (w <= 0 || h == 0 || planes != 1) return false;
        if (bits != 1 && bits != 4 && bits != 8 && bits != 24) return false;
        width = uint32_t(w);
        height = h;
        entrySize = 3;
        if (bits <= 8) paletteEntries = 1u << bits;
    } else {
        if (headerSize != 40 && headerSize != 52 && headerSize != 56 && headerSize != 108 && headerSize != 124)
            return false;
        if (size < headerSize) return false;
        const int32_t w = readI32(data, 4);
        const int32_t h = readI32(data, 8);
        const uint16_t planes = readU16(data, 12);
        bits = readU16(data, 14);
        compression = readU32(data, 16);
        const uint32_t colorsUsed = readU32(data, 32);
        if (w <= 0 || h == 0 || planes != 1) return false;
        if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32) return false;
        if (compression > 6) return false;
        if (compression == 1 && bits != 8) return false;
        if (compression == 2 && bits != 4) return false;
        if ((compression == 3 || compression == 6) && bits != 16 && bits != 32) return false;
        if (headerSize == 40 && (compression == 3 || compression == 6))
            maskBytes = compression == 6 ? 16 : 12;
        width = uint32_t(w);
        height = h;
        if (bits <= 8) {
            const uint32_t maximum = 1u << bits;
            paletteEntries = colorsUsed == 0 ? maximum : colorsUsed;
            if (paletteEntries > maximum) return false;
        } else {
            paletteEntries = colorsUsed;
        }
    }

    const auto masksValid = [&](size_t at) {
        return at + 12 <= size && readU32(data, at) != 0 && readU32(data, at + 4) != 0 && readU32(data, at + 8) != 0;
    };
    if (compression == 3 || compression == 6) {
        if (headerSize == 40) {
            if (size < 40 + maskBytes || !masksValid(40)) return false;
        } else {
            if (compression == 6 && headerSize < 56) return false;
            if (!masksValid(40)) return false;
        }
    }

    const uint64_t rowBytes = (uint64_t(width) * bits + 31) / 32 * 4;
    const uint64_t rows = height < 0 ? uint64_t(-height) : uint64_t(height);
    const uint64_t paletteBytes = uint64_t(paletteEntries) * entrySize;
    uint64_t extraMasks = maskBytes;

    // Windows synthesises CF_DIBV5 from a 40-byte BI_BITFIELDS CF_DIB by leaving the mask bytes after the new
    // header. Recognise that layout only when the bytes repeat the header masks and the size is exact.
    if (headerSize >= 52 && (compression == 3 || compression == 6)) {
        if (compression == 6 && headerSize < 56) return false;
        const uint64_t repeated = compression == 6 ? 16 : 12;
        const uint64_t base = uint64_t(headerSize) + repeated;
        if (base <= size && paletteBytes <= size - base && size - base - paletteBytes == rowBytes * rows &&
            std::memcmp(data + headerSize, data + 40, size_t(repeated)) == 0)
            extraMasks = repeated;
    }

    uint64_t at = uint64_t(headerSize) + extraMasks;
    if (at > size) return false;
    if (paletteBytes > size - at) return false;
    at += paletteBytes;
    if (at >= size) return false;  // no pixel data at all
    if (compression == 0 || compression == 3 || compression == 6) {
        // A CF_DIBV5 may carry a profile after the pixels, so only require the pixels to fit.
        if (rowBytes == 0 || rows > (size - at) / rowBytes) return false;
    }
    if (size > UINT32_MAX - 14) return false;
    const uint64_t offBits = 14 + at;
    if (offBits > UINT32_MAX) return false;
    info.size = size;
    info.offset = uint32_t(offBits);
    return true;
}

bool readDibInfo(HGLOBAL global, DibInfo& info) {
    const size_t size = GlobalSize(global);
    if (size == 0) return false;
    void* locked = GlobalLock(global);
    if (!locked) return false;
    const bool ok = parseDib(static_cast<const unsigned char*>(locked), uint64_t(size), info);
    GlobalUnlock(global);
    return ok;
}

enum class SourceKind { None, File, Png, Jpeg, Dib };

struct Source {
    SourceKind kind = SourceKind::None;
    std::wstring path;
    HGLOBAL global = nullptr;
    DibInfo dib{};
};

std::wstring oneFile(HGLOBAL drop) {
    const HDROP files = HDROP(drop);
    std::wstring path;
    if (DragQueryFileW(files, 0xFFFFFFFFu, nullptr, 0) != 1) return {};
    const UINT length = DragQueryFileW(files, 0, nullptr, 0);
    if (length == 0) return {};
    std::vector<wchar_t> buffer(size_t(length) + 1);
    if (DragQueryFileW(files, 0, buffer.data(), length + 1) != length) return {};
    path.assign(buffer.data(), length);
    return path;
}

Source locate() {
    if (HGLOBAL drop = HGLOBAL(GetClipboardData(CF_HDROP))) {
        std::wstring path = oneFile(drop);
        if (!path.empty()) {
            Source source;
            source.kind = SourceKind::File;
            source.path = std::move(path);
            return source;
        }
    }
    const wchar_t* const formats[] = {kPngFormat, kMimePngFormat, kJfifFormat};
    for (int i = 0; i < 3; ++i) {
        const UINT format = RegisterClipboardFormatW(formats[i]);
        if (!format) continue;
        HGLOBAL global = HGLOBAL(GetClipboardData(format));
        if (!global || GlobalSize(global) == 0) continue;
        Source source;
        source.kind = i == 2 ? SourceKind::Jpeg : SourceKind::Png;
        source.global = global;
        return source;
    }
    const UINT dibFormats[] = {CF_DIBV5, CF_DIB};
    for (UINT format : dibFormats) {
        HGLOBAL global = HGLOBAL(GetClipboardData(format));
        if (!global) continue;
        DibInfo info{};
        if (!readDibInfo(global, info)) continue;
        Source source;
        source.kind = SourceKind::Dib;
        source.global = global;
        source.dib = info;
        return source;
    }
    return {};
}

std::wstring tempFolder() {
    wchar_t buffer[MAX_PATH + 1];
    DWORD length = GetTempPath2W(ARRAYSIZE(buffer), buffer);
    if (length == 0) return {};
    std::wstring folder;
    if (length < ARRAYSIZE(buffer)) {
        folder.assign(buffer, length);
    } else {
        folder.resize(length);
        length = GetTempPath2W(DWORD(folder.size()), folder.data());
        if (length == 0 || length >= folder.size()) return {};
        folder.resize(length);
    }
    if (folder.empty()) return {};
    if (folder.back() != L'\\' && folder.back() != L'/') folder += L'\\';
    return folder;
}

HANDLE createTempFile(const wchar_t* extension, std::wstring& path) {
    const std::wstring folder = tempFolder();
    if (folder.empty()) return INVALID_HANDLE_VALUE;
    const DWORD pid = GetCurrentProcessId();
    const ULONGLONG tick = GetTickCount64();
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        wchar_t name[96];
        int length;
        if (attempt == 0)
            length = swprintf_s(name, _countof(name), L"coverslip-%lu-%llu.%ls", pid, tick, extension);
        else
            length = swprintf_s(name, _countof(name), L"coverslip-%lu-%llu-%u.%ls", pid, tick, attempt, extension);
        if (length <= 0) return INVALID_HANDLE_VALUE;
        const std::wstring candidate = folder + name;
        const HANDLE file =
            CreateFileW(candidate.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            path = candidate;
            return file;
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return INVALID_HANDLE_VALUE;
    }
    return INVALID_HANDLE_VALUE;
}

bool writeAll(HANDLE file, const void* data, size_t bytes) {
    const auto* next = static_cast<const unsigned char*>(data);
    while (bytes > 0) {
        const DWORD chunk = bytes > 0x40000000u ? 0x40000000u : DWORD(bytes);
        DWORD written = 0;
        if (!WriteFile(file, next, chunk, &written, nullptr) || written != chunk) return false;
        next += chunk;
        bytes -= chunk;
    }
    return true;
}

bool writeGlobal(HANDLE file, HGLOBAL global) {
    const size_t size = GlobalSize(global);
    void* locked = GlobalLock(global);
    if (!locked) return false;
    const bool ok = writeAll(file, locked, size);
    GlobalUnlock(global);
    return ok;
}

std::wstring saveGlobal(const wchar_t* extension, HGLOBAL global, bool& temporary) {
    std::wstring path;
    HANDLE file = createTempFile(extension, path);
    if (file == INVALID_HANDLE_VALUE) return {};
    const bool ok = writeGlobal(file, global);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
        return {};
    }
    temporary = true;
    return path;
}

std::wstring saveDib(HGLOBAL global, const DibInfo& info, bool& temporary) {
    std::wstring path;
    HANDLE file = createTempFile(L"bmp", path);
    if (file == INVALID_HANDLE_VALUE) return {};
    BITMAPFILEHEADER header{};
    header.bfType = 0x4D42;
    header.bfSize = DWORD(14 + info.size);
    header.bfOffBits = info.offset;
    const bool ok = writeAll(file, &header, sizeof header) && writeGlobal(file, global);
    CloseHandle(file);
    if (!ok) {
        DeleteFileW(path.c_str());
        return {};
    }
    temporary = true;
    return path;
}

}  // namespace

bool copyImage(HWND owner, const void* pixels, uint32_t width, uint32_t height, const void* png, size_t pngBytes) {
    if (!pixels || width == 0 || height == 0) return false;
    if (pngBytes != 0 && !png) return false;
    if (width > uint32_t(INT32_MAX) || height > uint32_t(INT32_MAX)) return false;

    const uint64_t rowBytes = uint64_t(width) * 3;
    const uint64_t stride = (rowBytes + 3) & ~uint64_t(3);
    const uint64_t pixelBytes = stride * height;
    const uint64_t headerBytes = sizeof(BITMAPINFOHEADER);
    if (pixelBytes > UINT32_MAX - headerBytes) return false;
    const size_t dibBytes = size_t(headerBytes + pixelBytes);

    const bool hasPng = pngBytes != 0;
    const UINT pngFormat = hasPng ? RegisterClipboardFormatW(kPngFormat) : 0;
    if (hasPng && !pngFormat) return false;

    HGLOBAL dib = GlobalAlloc(GMEM_MOVEABLE, dibBytes);
    if (!dib) return false;
    HGLOBAL pngData = nullptr;
    if (hasPng) {
        pngData = GlobalAlloc(GMEM_MOVEABLE, pngBytes);
        if (!pngData) {
            GlobalFree(dib);
            return false;
        }
    }

    void* dibMemory = GlobalLock(dib);
    if (!dibMemory) {
        GlobalFree(dib);
        GlobalFree(pngData);
        return false;
    }
    BITMAPINFOHEADER header{};
    header.biSize = sizeof(BITMAPINFOHEADER);
    header.biWidth = LONG(width);
    header.biHeight = LONG(height);
    header.biPlanes = 1;
    header.biBitCount = 24;
    header.biCompression = BI_RGB;
    header.biSizeImage = DWORD(pixelBytes);
    std::memcpy(dibMemory, &header, sizeof header);

    const auto* source = static_cast<const unsigned char*>(pixels);
    auto* target = static_cast<unsigned char*>(dibMemory) + sizeof header;
    const size_t sourceStride = size_t(width) * 4;
    const size_t outStride = size_t(stride);
    const size_t padding = outStride - size_t(rowBytes);
    for (uint32_t y = 0; y < height; ++y) {
        const unsigned char* src = source + size_t(height - 1 - y) * sourceStride;
        unsigned char* dst = target + size_t(y) * outStride;
        for (uint32_t x = 0; x < width; ++x) {
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
            src += 4;
            dst += 3;
        }
        if (padding != 0) std::memset(dst, 0, padding);
    }
    GlobalUnlock(dib);

    if (pngData) {
        void* pngMemory = GlobalLock(pngData);
        if (!pngMemory) {
            GlobalFree(dib);
            GlobalFree(pngData);
            return false;
        }
        std::memcpy(pngMemory, png, pngBytes);
        GlobalUnlock(pngData);
    }

    if (!openClipboard(owner)) {
        GlobalFree(dib);
        GlobalFree(pngData);
        return false;
    }
    bool ok = false;
    if (EmptyClipboard() && SetClipboardData(CF_DIB, dib)) {
        dib = nullptr;
        ok = true;
        if (pngData && SetClipboardData(pngFormat, pngData)) pngData = nullptr;
    }
    CloseClipboard();
    GlobalFree(dib);
    GlobalFree(pngData);
    return ok;
}

bool canPasteImage() {
    ClipboardLock lock(nullptr);
    if (!lock.open) return false;
    return locate().kind != SourceKind::None;
}

std::wstring pasteImage(HWND owner, bool& temporary) {
    temporary = false;
    ClipboardLock lock(owner);
    if (!lock.open) return {};
    const Source source = locate();
    switch (source.kind) {
        case SourceKind::File:
            return source.path;
        case SourceKind::Png:
            return saveGlobal(L"png", source.global, temporary);
        case SourceKind::Jpeg:
            return saveGlobal(L"jpg", source.global, temporary);
        case SourceKind::Dib:
            return saveDib(source.global, source.dib, temporary);
        case SourceKind::None:
            break;
    }
    return {};
}
