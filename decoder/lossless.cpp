#include "lossless.h"

#include <algorithm>
#include <cstring>
#include <new>
#include <vector>

#include "pic.h"

namespace {

uint16_t read16(const std::vector<uint8_t>& data, size_t at, bool little) {
    return little ? static_cast<uint16_t>(data[at] | (data[at + 1] << 8))
                  : static_cast<uint16_t>((data[at] << 8) | data[at + 1]);
}

uint32_t read32(const std::vector<uint8_t>& data, size_t at, bool little) {
    if (little)
        return uint32_t(data[at]) | (uint32_t(data[at + 1]) << 8) | (uint32_t(data[at + 2]) << 16) |
               (uint32_t(data[at + 3]) << 24);
    return (uint32_t(data[at]) << 24) | (uint32_t(data[at + 1]) << 16) | (uint32_t(data[at + 2]) << 8) |
           uint32_t(data[at + 3]);
}

void write16(std::vector<uint8_t>& data, size_t at, uint16_t value, bool little) {
    if (little) {
        data[at] = static_cast<uint8_t>(value);
        data[at + 1] = static_cast<uint8_t>(value >> 8);
    } else {
        data[at] = static_cast<uint8_t>(value >> 8);
        data[at + 1] = static_cast<uint8_t>(value);
    }
}

void write32(std::vector<uint8_t>& data, size_t at, uint32_t value, bool little) {
    if (little) {
        data[at] = static_cast<uint8_t>(value);
        data[at + 1] = static_cast<uint8_t>(value >> 8);
        data[at + 2] = static_cast<uint8_t>(value >> 16);
        data[at + 3] = static_cast<uint8_t>(value >> 24);
    } else {
        data[at] = static_cast<uint8_t>(value >> 24);
        data[at + 1] = static_cast<uint8_t>(value >> 16);
        data[at + 2] = static_cast<uint8_t>(value >> 8);
        data[at + 3] = static_cast<uint8_t>(value);
    }
}

size_t typeSize(uint16_t type) {
    switch (type) {
        case 1:
        case 2:
        case 6:
        case 7:
            return 1;
        case 3:
        case 8:
            return 2;
        case 4:
        case 9:
        case 11:
            return 4;
        case 5:
        case 10:
        case 12:
            return 8;
        default:
            return 0;
    }
}

struct ValueSlot {
    bool found = false;
    size_t at = 0;  // where the first value sits
    uint16_t type = 0;
    uint32_t count = 0;
};

// Reads one IFD entry's value location and type. Only scalar numeric values are used.
bool locateValue(const std::vector<uint8_t>& data, size_t tiff, size_t end, size_t entry, bool little, ValueSlot& slot) {
    const uint16_t type = read16(data, entry + 2, little);
    const uint32_t count = read32(data, entry + 4, little);
    const size_t unit = typeSize(type);
    if (!unit || count == 0 || count > (end - tiff) / unit) return false;
    const uint64_t total = uint64_t(unit) * count;
    size_t at = entry + 8;
    if (total > 4) {
        const uint32_t offset = read32(data, entry + 8, little);
        if (offset < 8 || offset > end - tiff) return false;
        at = tiff + offset;
    }
    if (at + total > end) return false;
    slot.found = true;
    slot.at = at;
    slot.type = type;
    slot.count = count;
    return true;
}

bool readSlot(const std::vector<uint8_t>& data, const ValueSlot& slot, bool little, uint32_t& value) {
    if (!slot.found) return false;
    if (slot.type == 3) {
        value = read16(data, slot.at, little);
        return true;
    }
    if (slot.type == 4) {
        value = read32(data, slot.at, little);
        return true;
    }
    if (slot.type == 1) {
        value = data[slot.at];
        return true;
    }
    return false;
}

void writeSlot(std::vector<uint8_t>& data, const ValueSlot& slot, bool little, uint32_t value) {
    if (slot.type == 3)
        write16(data, slot.at, static_cast<uint16_t>(value), little);
    else if (slot.type == 4)
        write32(data, slot.at, value, little);
    else if (slot.type == 1)
        data[slot.at] = static_cast<uint8_t>(value);
}

// Patches IFD0 and the EXIF sub-IFD in place: orientation to 1, next-IFD/thumbnail offset to zero, and, when
// `swapDims`, swaps PixelXDimension and PixelYDimension.
void patchExifSegment(std::vector<uint8_t>& data, size_t payload, size_t end, bool swapDims) {
    if (end < payload + 6 || memcmp(data.data() + payload, "Exif\0\0", 6) != 0) return;
    const size_t tiff = payload + 6;
    if (tiff + 8 > end) return;
    bool little = false;
    if (data[tiff] == 'I' && data[tiff + 1] == 'I')
        little = true;
    else if (data[tiff] == 'M' && data[tiff + 1] == 'M')
        little = false;
    else
        return;
    if (read16(data, tiff + 2, little) != 42) return;
    const uint32_t ifd0Offset = read32(data, tiff + 4, little);
    if (ifd0Offset < 8 || ifd0Offset > end - tiff) return;
    const size_t ifd0 = tiff + ifd0Offset;
    if (ifd0 + 2 > end) return;
    const uint16_t ifd0Count = read16(data, ifd0, little);
    if (size_t(ifd0Count) * 12 + 6 > end - ifd0) return;

    size_t exifIfd = 0;
    auto processIfd = [&](size_t ifd, bool zeroNext) {
        if (ifd + 2 > end) return;
        const uint16_t count = read16(data, ifd, little);
        if (size_t(count) * 12 + 6 > end - ifd) return;
        ValueSlot dimX, dimY;
        for (uint32_t i = 0; i < count; ++i) {
            const size_t entry = ifd + 2 + size_t(i) * 12;
            const uint16_t tag = read16(data, entry, little);
            if (tag == 0x0112) {
                ValueSlot slot;
                if (locateValue(data, tiff, end, entry, little, slot) && slot.count >= 1) writeSlot(data, slot, little, 1);
            } else if (tag == 0x8769 && ifd == ifd0) {
                ValueSlot slot;
                uint32_t offset = 0;
                if (locateValue(data, tiff, end, entry, little, slot) && readSlot(data, slot, little, offset) &&
                    offset >= 8 && offset < end - tiff)
                    exifIfd = tiff + offset;
            } else if (tag == 0xA002) {
                locateValue(data, tiff, end, entry, little, dimX);
            } else if (tag == 0xA003) {
                locateValue(data, tiff, end, entry, little, dimY);
            }
        }
        if (swapDims && dimX.found && dimY.found) {
            uint32_t x = 0, y = 0;
            if (readSlot(data, dimX, little, x) && readSlot(data, dimY, little, y)) {
                writeSlot(data, dimX, little, y);
                writeSlot(data, dimY, little, x);
            }
        }
        if (zeroNext) write32(data, ifd + 2 + size_t(count) * 12, 0, little);
    };

    processIfd(ifd0, true);
    if (exifIfd != 0 && exifIfd != ifd0) processIfd(exifIfd, false);
}

void patchExif(std::vector<uint8_t>& jpeg, bool swapDims) {
    if (jpeg.size() < 4) return;
    size_t at = 2;
    while (at + 4 <= jpeg.size()) {
        if (jpeg[at] != 0xFF) return;
        while (at < jpeg.size() && jpeg[at] == 0xFF) ++at;
        if (at >= jpeg.size()) return;
        const uint8_t marker = jpeg[at++];
        if (marker == 0xD9 || marker == 0xDA) return;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (at + 2 > jpeg.size()) return;
        const uint16_t len = static_cast<uint16_t>((jpeg[at] << 8) | jpeg[at + 1]);
        if (len < 2 || at + len > jpeg.size()) return;
        const size_t payload = at + 2;
        const size_t end = at + len;
        if (marker == 0xE1 && end >= payload + 6 && memcmp(jpeg.data() + payload, "Exif\0\0", 6) == 0)
            patchExifSegment(jpeg, payload, end, swapDims);
        at = end;
    }
}

bool validJpeg(const std::vector<uint8_t>& data) {
    if (data.size() < 4 || data[0] != 0xFF || data[1] != 0xD8) return false;
    size_t at = 2;
    bool sawSof = false;
    bool sawSos = false;
    bool sawEoi = false;
    while (at + 1 < data.size()) {
        if (data[at] != 0xFF) return false;
        while (at < data.size() && data[at] == 0xFF) ++at;
        if (at >= data.size()) return false;
        const uint8_t marker = data[at++];
        if (marker == 0) return false;
        if (marker == 0xD9) {
            sawEoi = true;
            break;
        }
        if (marker == 0xD8) continue;
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) return false;
        if (at + 2 > data.size()) return false;
        const uint16_t len = static_cast<uint16_t>((data[at] << 8) | data[at + 1]);
        if (len < 2 || at + len > data.size()) return false;
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) {
            if (at + 7 >= data.size()) return false;
            if (data[at + 2] != 8) return false;
            const uint8_t comps = data[at + 7];
            if (comps != 1 && comps != 3) return false;
            sawSof = true;
        }
        if (marker == 0xDA) {
            sawSos = true;
            size_t p = at + len;
            bool found = false;
            while (p + 1 < data.size()) {
                if (data[p] != 0xFF) {
                    ++p;
                    continue;
                }
                size_t q = p + 1;
                while (q < data.size() && data[q] == 0xFF) ++q;
                if (q >= data.size()) return false;
                const uint8_t code = data[q];
                if (code == 0x00 || (code >= 0xD0 && code <= 0xD7)) {
                    p = q + 1;
                    continue;
                }
                at = p;
                found = true;
                break;
            }
            if (!found) return false;
            continue;
        }
        at += len;
    }
    return sawEoi && sawSof && sawSos;
}

HRESULT writeAll(HANDLE file, const std::vector<uint8_t>& bytes) {
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) return HRESULT_FROM_WIN32(GetLastError());
    size_t total = 0;
    while (total < bytes.size()) {
        const size_t left = bytes.size() - total;
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1u << 30));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + total, chunk, &written, nullptr))
            return HRESULT_FROM_WIN32(GetLastError());
        if (written == 0) return E_FAIL;
        total += written;
    }
    return S_OK;
}

}  // namespace

HRESULT turnJpegLosslessly(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, uint32_t orientation,
                           HANDLE file) {
    (void)wic;
    if (!bytes || size == 0 || !file || file == INVALID_HANDLE_VALUE) return E_INVALIDARG;
    if (orientation < 1 || orientation > 8) return S_FALSE;
    if (size < 2 || bytes[0] != 0xFF || bytes[1] != 0xD8) return S_FALSE;

    if (orientation == 1) {
        std::vector<uint8_t> copy;
        try {
            copy.assign(bytes, bytes + size);
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        if (!validJpeg(copy)) return S_FALSE;
        patchExif(copy, false);
        return writeAll(file, copy);
    }

    const uint64_t handle = pic_jpeg_turn(bytes, size, orientation);
    if (handle == 0) return E_FAIL;
    const int32_t status = pic_jpeg_turn_status(handle);
    if (status != 1) {
        pic_jpeg_turn_close(handle);
        if (status == 2) return S_FALSE;
        if (status == 4) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
        return WINCODEC_ERR_BADIMAGE;
    }
    const uint64_t outputSize = pic_jpeg_turn_size(handle);
    if (outputSize == 0 || outputSize > static_cast<uint64_t>(SIZE_MAX)) {
        pic_jpeg_turn_close(handle);
        return E_FAIL;
    }
    std::vector<uint8_t> output;
    try {
        output.resize(static_cast<size_t>(outputSize));
    } catch (const std::bad_alloc&) {
        pic_jpeg_turn_close(handle);
        return E_OUTOFMEMORY;
    }
    const int32_t copied = pic_jpeg_turn_copy(handle, output.data(), output.size());
    pic_jpeg_turn_close(handle);
    if (copied != 1) return E_FAIL;
    patchExif(output, orientation >= 5);
    return writeAll(file, output);
}
