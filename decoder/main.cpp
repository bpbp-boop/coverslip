// Sandboxed decoder. Parses untrusted image files so the app process never has to.
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <memory>
#include <new>
#include <thread>
#include <vector>

#include "../shared/edit.h"
#include "../shared/protocol.h"
#include "encode.h"
#include "lossless.h"
#include "pic.h"
#include "transform.h"

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint64_t kMaxCachedPixels = 268'435'456 / 4;    // image.MAX_RASTER_PIXELS; larger images are streamed
constexpr uint64_t kStreamUncompressedPixels = 16'000'000;  // TIFF and BMP rows are cheap to read on demand
constexpr uint32_t kGifEnd = 5;

enum Format : uint8_t { Png = 1, Jpeg = 2, Gif = 3, Webp = 4, Bmp = 5, Tiff = 9, Jxl = 100 };  // the codec's ids

ComPtr<IWICImagingFactory> g_wic;

struct Source {
    std::unique_ptr<uint8_t[]> copy;
    const uint8_t* bytes = nullptr;
    size_t size = 0;

    bool blood = false;                  // decode with blood instead of WIC
    bool stream = false;                 // read pixels from the file for every view instead of keeping them
    uint8_t format = 0;                  // set when blood knows the format
    uint32_t rawWidth = 0, rawHeight = 0;  // as stored, before orientation
    uint32_t orientation = 1;              // the file's own
    Edit edit{};
    ComPtr<IWICColorContext> profile;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> view;  // as stored: not turned, in the file's own colour space
    uint32_t viewEighths = 8;       // the view's size in eighths; JPEGs can be decoded smaller
    ComPtr<IWICBitmap> raw;         // a JPEG already decoded for the first view
    uint32_t rawEighths = 0;

    uint64_t gif = 0;
    ComPtr<IWICBitmap> canvas;
    uint32_t delayMs = 0, framesShown = 0, plays = 0;

    uint32_t width() const { return orientation >= 5 ? rawHeight : rawWidth; }
    uint32_t height() const { return orientation >= 5 ? rawWidth : rawHeight; }
    uint64_t pixels() const { return uint64_t(rawWidth) * rawHeight; }

    void reset() {
        if (gif) pic_gif_close(gif);
        view.Reset();
        frame.Reset();
        decoder.Reset();
        if (bytes && !copy) UnmapViewOfFile(bytes);
        *this = Source{};
    }
};

bool readFile(HANDLE file, Source& s) {
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart > 0;
    if (ok && uint64_t(size.QuadPart) <= kCopyFileBytes) {
        DWORD n = 0;
        s.copy.reset(new (std::nothrow) uint8_t[size_t(size.QuadPart)]);
        ok = s.copy && ReadFile(file, s.copy.get(), DWORD(size.QuadPart), &n, nullptr) && n == size.QuadPart;
        s.bytes = s.copy.get();
    } else if (ok) {
        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (mapping) {
            s.bytes = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
            CloseHandle(mapping);
        }
        ok = s.bytes != nullptr;
    }
    s.size = size_t(size.QuadPart);
    CloseHandle(file);
    return ok;
}

HRESULT openFrame(const Source& s, ComPtr<IWICBitmapDecoder>& decoder, ComPtr<IWICBitmapFrameDecode>& frame) {
    if (s.size > MAXDWORD) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    ComPtr<IWICStream> stream;
    HRESULT hr = g_wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(const_cast<BYTE*>(s.bytes), DWORD(s.size));
    if (SUCCEEDED(hr))
        hr = g_wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    return hr;
}

HRESULT openWic(Source& s) {
    return s.frame ? S_OK : openFrame(s, s.decoder, s.frame);
}

void readMetadata(Source& s) {
    s.orientation = readOrientation(g_wic.Get(), s.decoder.Get(), s.frame.Get());
    s.profile = readProfile(g_wic.Get(), s.frame.Get());
}

// Codec results are 0 for a trap, else 1 + Status.
Status codecStatus(int32_t rc) {
    return rc >= 1 && rc <= 4 ? Status(rc - 1) : Status::Crashed;
}

// Opening the file again with WIC takes a few milliseconds, so only do it when there's something to read.
bool mayHaveMetadata(const Source& s) {
    if (s.format == Jpeg || s.format == Png || s.format == Webp) return pic_has_metadata(s.bytes, s.size) != 2;
    return s.format == Tiff;
}

// The smallest size in eighths that needn't be enlarged to show w x h pixels as outW x outH.
uint32_t neededEighths(uint32_t w, uint32_t h, double outW, double outH) {
    uint32_t eighths = 8;
    while (eighths > 1 && double(w) * eighths / 16 >= outW && double(h) * eighths / 16 >= outH) eighths /= 2;
    return eighths;
}

Status decodeJpeg(const Source& s, uint32_t eighths, ComPtr<IWICBitmap>& out);

Status open(const Request& request, Source& s) {
    HANDLE file = reinterpret_cast<HANDLE>(request.handle);
    s.reset();
    if (!readFile(file, s)) return Status::Io;

    uint8_t header[16]{};
    constexpr uint32_t limit = uint32_t(kMaxCachedPixels);
    Status status = codecStatus(pic_probe(s.bytes, s.size, limit, header, sizeof header));
    if (status == Status::Unsupported) status = codecStatus(pic_jxl_probe(s.bytes, s.size, limit, header, sizeof header));
    if (status == Status::Ok) {
        s.format = header[8];
        memcpy(&s.rawWidth, header, 4);
        memcpy(&s.rawHeight, header + 4, 4);
        s.blood = true;
        s.stream = (s.format == Tiff || s.format == Bmp) && s.pixels() > kStreamUncompressedPixels;
        if (s.stream || mayHaveMetadata(s)) {
            auto inspect = [&s] {
                uint32_t w = 0, h = 0;
                if (SUCCEEDED(openWic(s)) && SUCCEEDED(s.frame->GetSize(&w, &h)) && w == s.rawWidth && h == s.rawHeight) {
                    readMetadata(s);
                    s.blood = !s.stream;
                }
            };
            if (s.format == Jpeg) {
                // Decode for the first view meanwhile. The photo may turn out to be sideways, so allow for both.
                std::thread inspector(inspect);
                const double w = s.rawWidth, h = s.rawHeight, boxW = request.width, boxH = request.height;
                const double scale = std::min(1.0, std::max(std::min(boxW / w, boxH / h), std::min(boxW / h, boxH / w)));
                const uint32_t eighths = neededEighths(s.rawWidth, s.rawHeight, w * scale, h * scale);
                if (decodeJpeg(s, eighths, s.raw) == Status::Ok) s.rawEighths = eighths;
                inspector.join();
            } else {
                inspect();
            }
        }
        if (s.format == Gif) {
            s.gif = pic_gif_open(s.bytes, s.size);
            s.plays = s.gif ? pic_gif_loops(s.gif) : 0;
        }
    } else {
        if (FAILED(openWic(s)) || FAILED(s.frame->GetSize(&s.rawWidth, &s.rawHeight))) return status;
        readMetadata(s);
        s.stream = s.pixels() > kMaxCachedPixels;
    }
    if (!s.rawWidth || !s.rawHeight) return Status::Malformed;
    s.edit = unedited(s.width(), s.height());
    return Status::Ok;
}

// Runs `write(data, size)` on a tightly packed premultiplied BGRA bitmap.
template <class Write>
Status fill(IWICBitmap* bitmap, uint32_t w, uint32_t h, Write write) {
    ComPtr<IWICBitmapLock> lock;
    WICRect all{0, 0, INT(w), INT(h)};
    UINT stride = 0, size = 0;
    BYTE* data = nullptr;
    if (FAILED(bitmap->Lock(&all, WICBitmapLockWrite, &lock)) || FAILED(lock->GetStride(&stride)) ||
        FAILED(lock->GetDataPointer(&size, &data)) || stride != w * 4 || size != uint64_t(w) * h * 4)
        return Status::TooLarge;
    return write(data, size_t(size));
}

Status createBitmap(uint32_t w, uint32_t h, ComPtr<IWICBitmap>& out) {
    HRESULT hr = g_wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &out);
    return SUCCEEDED(hr) ? Status::Ok : Status::TooLarge;
}

Status decodeJpeg(const Source& s, uint32_t eighths, ComPtr<IWICBitmap>& out) {
    const uint32_t width = (s.rawWidth * eighths + 7) / 8, height = (s.rawHeight * eighths + 7) / 8;
    if (Status status = createBitmap(width, height, out); status != Status::Ok) return status;
    return fill(out.Get(), width, height, [&](uint8_t* data, size_t size) {
        Status status = codecStatus(pic_decode_jpeg(s.bytes, s.size, eighths, data, size));
        // The general decoder is slower, but shows what it can of a damaged file.
        if (status != Status::Ok && eighths == 8) status = codecStatus(pic_decode(s.bytes, s.size, data, size));
        return status;
    });
}

Status composeGifFrame(Source& s) {
    if (!s.canvas) {
        if (Status status = createBitmap(s.rawWidth, s.rawHeight, s.canvas); status != Status::Ok) return status;
        s.view = s.canvas;
    }
    uint32_t delay = 0;
    int32_t rc = 0;
    auto next = [&] {
        return fill(s.canvas.Get(), s.rawWidth, s.rawHeight, [&](uint8_t* data, size_t size) {
            rc = pic_gif_next(s.gif, s.bytes, s.size, &delay, data, size);
            return Status::Ok;
        });
    };
    Status status = next();
    if (status != Status::Ok) return status;
    if (rc == kGifEnd) {
        const bool again = s.framesShown > 1 && (s.plays == 0 || --s.plays > 0);
        s.delayMs = 0;
        if (!again) return Status::Ok;  // the last frame stays up
        pic_gif_close(s.gif);
        s.gif = pic_gif_open(s.bytes, s.size);
        s.framesShown = 0;
        if (status = next(); status != Status::Ok) return status;
    }
    if (rc != 1) {
        s.delayMs = 0;  // a damaged tail ends the animation
        return s.framesShown ? Status::Ok : codecStatus(rc);
    }
    ++s.framesShown;
    s.delayMs = delay < 20 ? 100 : delay;  // browsers slow down unset and tiny delays the same way
    return Status::Ok;
}

// Makes the frame scalable: premultiplied, unless it's opaque and will be read from the file for every view.
HRESULT prepare(const Source& s, IWICBitmapSource* raw, ComPtr<IWICBitmapSource>& out) {
    WICPixelFormatGUID format{};
    raw->GetPixelFormat(&format);
    if (s.stream && (format == GUID_WICPixelFormat24bppBGR || format == GUID_WICPixelFormat24bppRGB ||
                     format == GUID_WICPixelFormat8bppGray)) {
        out = raw;
        return S_OK;
    }
    return toDisplay(g_wic.Get(), raw, 1, nullptr, out);
}

Status display(Source& s, IWICBitmapSource* raw) {
    ComPtr<IWICBitmapSource> ready;
    HRESULT hr = prepare(s, raw, ready);
    if (SUCCEEDED(hr) && !s.stream && ready.Get() != raw) {
        ComPtr<IWICBitmap> cached;  // so panning and zooming don't decode again
        hr = g_wic->CreateBitmapFromSource(ready.Get(), WICBitmapCacheOnLoad, &cached);
        ready = cached;
    }
    if (SUCCEEDED(hr)) s.view = ready;
    return SUCCEEDED(hr) ? Status::Ok : Status::Malformed;
}

// Makes `s.view` hold at least `eighths`/8 of the image's size.
Status ensureView(Source& s, uint32_t eighths) {
    if (s.view && s.viewEighths >= eighths) return Status::Ok;
    if (s.gif) return composeGifFrame(s);
    s.view.Reset();
    s.viewEighths = 8;
    if (s.blood) {
        ComPtr<IWICBitmap> raw;
        Status status = Status::Ok;
        if (s.format != Jpeg) {
            status = createBitmap(s.rawWidth, s.rawHeight, raw);
            if (status == Status::Ok)
                status = fill(raw.Get(), s.rawWidth, s.rawHeight, [&](uint8_t* data, size_t size) {
                    return codecStatus(s.format == Jxl ? pic_jxl_decode(s.bytes, s.size, data, size)
                                                       : pic_decode(s.bytes, s.size, data, size));
                });
        } else if (s.rawEighths >= eighths) {
            raw = std::move(s.raw);
            s.viewEighths = std::exchange(s.rawEighths, 0);
        } else {
            s.raw.Reset();
            s.rawEighths = 0;
            status = decodeJpeg(s, eighths, raw);
            if (status != Status::Ok && eighths < 8) {  // only the full-size decoder tolerates damage
                raw.Reset();
                status = decodeJpeg(s, eighths = 8, raw);
            }
            s.viewEighths = eighths;
        }
        if (status == Status::Ok) return display(s, raw.Get());
        // WIC can still show part of some damaged files.
        uint32_t w = 0, h = 0;
        if (FAILED(openWic(s)) || FAILED(s.frame->GetSize(&w, &h)) || w != s.rawWidth || h != s.rawHeight) return status;
        s.blood = false;
        s.viewEighths = 8;
    }
    return display(s, s.frame.Get());
}

// Puts premultiplied pixels on a grey background.
void flatten(uint32_t* pixels, size_t count, uint32_t grey) {
    for (size_t i = 0; i < count; ++i) {
        const uint32_t p = pixels[i], under = (255 - (p >> 24)) * grey;
        pixels[i] = (p + ((under + 127) / 255) * 0x010101) | 0xff000000;
    }
}

// A request in terms of the stored pixels. Everything is cropped and scaled as stored, and only the result is turned:
// it's small, and a file that is streamed can only be read in rows.
struct Plan {
    uint32_t orientation;        // turns the result upright
    Region crop;                 // of the stored image
    uint32_t width, height;      // the edit's size for that crop
    Region part;                 // of the edited image
    uint32_t outWidth, outHeight;  // for that part

    bool wholePart() const { return part == Region{0, 0, width, height}; }
};

Plan planFor(const Source& s, const Region& part, uint32_t outWidth, uint32_t outHeight) {
    const Edit& e = s.edit;
    Plan p{combineOrientations(s.orientation, e.orientation), {}, e.width, e.height, {}, outWidth, outHeight};
    const uint32_t back = p.orientation == 6 ? 8 : p.orientation == 8 ? 6 : p.orientation;  // the others undo themselves
    const bool sideways = p.orientation >= 5;
    p.crop = turnRegion(e.crop, sideways ? s.rawHeight : s.rawWidth, sideways ? s.rawWidth : s.rawHeight, back);
    p.part = turnRegion(part, e.width, e.height, back);
    if (sideways) {
        std::swap(p.width, p.height);
        std::swap(p.outWidth, p.outHeight);
    }
    return p;
}

HRESULT clip(ComPtr<IWICBitmapSource>& image, const Region& r) {
    ComPtr<IWICBitmapClipper> clipper;
    const WICRect rect{INT(r.x), INT(r.y), INT(r.w), INT(r.h)};
    HRESULT hr = g_wic->CreateBitmapClipper(&clipper);
    if (SUCCEEDED(hr)) hr = clipper->Initialize(image.Get(), &rect);
    image = clipper;
    return hr;
}

HRESULT scale(ComPtr<IWICBitmapSource>& image, uint32_t w, uint32_t h, WICBitmapInterpolationMode enlarge, bool draft) {
    uint32_t width = 0, height = 0;
    HRESULT hr = image->GetSize(&width, &height);
    if (FAILED(hr) || (width == w && height == h)) return hr;
    const auto mode = draft                      ? WICBitmapInterpolationModeNearestNeighbor
                      : w > width || h > height ? enlarge
                                                : WICBitmapInterpolationModeFant;
    ComPtr<IWICBitmapScaler> scaler;
    hr = g_wic->CreateBitmapScaler(&scaler);
    if (SUCCEEDED(hr)) hr = scaler->Initialize(image.Get(), w, h, mode);
    image = scaler;
    return hr;
}

// The planned pixels, before turning. Each call builds its own pipeline, so several threads can read from theirs.
HRESULT shape(const Source& s, const Plan& p, bool draft, ComPtr<IWICBitmapSource>& image) {
    image = s.view;
    HRESULT hr = S_OK;
    if (s.stream) {  // a WIC reader serves one caller at a time
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        hr = openFrame(s, decoder, frame);
        if (SUCCEEDED(hr)) hr = prepare(s, frame.Get(), image);
    }
    Region crop = p.crop;
    const bool resized = p.width != crop.w || p.height != crop.h;
    if (!resized) crop = {crop.x + p.part.x, crop.y + p.part.y, p.part.w, p.part.h};
    // A view decoded at reduced size is only ever used whole.
    if (SUCCEEDED(hr) && crop != Region{0, 0, s.rawWidth, s.rawHeight}) hr = clip(image, crop);
    if (SUCCEEDED(hr) && resized && !p.wholePart()) {
        hr = scale(image, p.width, p.height, WICBitmapInterpolationModeHighQualityCubic, draft);
        if (SUCCEEDED(hr)) hr = clip(image, p.part);
    }
    const bool enlarged = resized && p.wholePart();
    if (SUCCEEDED(hr))
        hr = scale(image, p.outWidth, p.outHeight,
                   enlarged ? WICBitmapInterpolationModeHighQualityCubic : WICBitmapInterpolationModeLinear, draft);
    return hr;
}

HRESULT renderRows(const Source& s, const Plan& p, bool draft, uint32_t grey, uint32_t top, uint32_t bottom,
                   uint32_t* out) {
    ComPtr<IWICBitmapSource> image, shown;
    HRESULT hr = shape(s, p, draft, image);
    if (SUCCEEDED(hr)) hr = toDisplay(g_wic.Get(), image.Get(), 1, s.profile.Get(), shown);
    const WICRect rows{0, INT(top), INT(p.outWidth), INT(bottom - top)};
    const uint32_t stride = p.outWidth * 4;
    out += size_t(top) * p.outWidth;
    if (SUCCEEDED(hr)) hr = shown->CopyPixels(&rows, stride, (bottom - top) * stride, reinterpret_cast<BYTE*>(out));
    if (SUCCEEDED(hr)) flatten(out, size_t(bottom - top) * p.outWidth, grey);
    return hr;
}

// Writes rows [top, bottom) of the upright picture. `from` is w x h pixels as stored.
void turnRows(const uint32_t* from, uint32_t w, uint32_t h, uint32_t orientation, uint32_t top, uint32_t bottom,
              uint32_t* out) {
    const uint32_t width = orientation >= 5 ? h : w;
    // Where the output's first pixel comes from, and how far apart its neighbours are, across and down.
    const ptrdiff_t W = w, last = ptrdiff_t(w) - 1, below = (ptrdiff_t(h) - 1) * W;
    const ptrdiff_t start[] = {0, last, below + last, below, 0, below, below + last, last};
    const ptrdiff_t across[] = {1, -1, -1, 1, W, -W, -W, W}, down[] = {W, W, -W, -W, 1, 1, -1, -1};
    const uint32_t i = orientation - 1;
    // In narrow columns: going down the source a whole row at a time would miss the cache on every pixel.
    constexpr uint32_t kColumn = 32;
    for (uint32_t left = 0; left < width; left += kColumn) {
        const uint32_t right = std::min(width, left + kColumn);
        for (uint32_t y = top; y < bottom; ++y) {
            const uint32_t* source = from + start[i] + ptrdiff_t(y) * down[i] + ptrdiff_t(left) * across[i];
            uint32_t* row = out + size_t(y) * width;
            for (uint32_t x = left; x < right; ++x, source += across[i]) row[x] = *source;
        }
    }
}

// Runs work(top, bottom) for all rows, split between the processor's cores.
template <class Work>
bool parallelRows(uint32_t height, uint64_t bytes, Work work) {
    const uint32_t cores = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t bands = std::min(height, uint32_t(std::clamp<uint64_t>(bytes / (256 * 1024), 1, std::min(cores, 8u))));
    std::atomic<bool> failed = false;
    auto band = [&](uint32_t i) {
        if (!work(uint32_t(uint64_t(height) * i / bands), uint32_t(uint64_t(height) * (i + 1) / bands))) failed = true;
    };
    std::vector<std::thread> helpers;
    for (uint32_t i = 1; i < bands; ++i) helpers.emplace_back(band, i);
    band(0);
    for (std::thread& helper : helpers) helper.join();
    return !failed;
}

struct Unmap {
    void operator()(void* p) const { UnmapViewOfFile(p); }
};
struct Free {
    void operator()(void* p) const { VirtualFree(p, 0, MEM_RELEASE); }
};

bool insideEdit(const Region& r, const Edit& e) {
    return r.w && r.h && r.x < e.width && r.y < e.height && r.w <= e.width - r.x && r.h <= e.height - r.y;
}

Status render(const Request& r, Source& s) {
    HANDLE section = reinterpret_cast<HANDLE>(r.handle);
    const uint64_t bytes = uint64_t(r.width) * r.height * 4;
    std::unique_ptr<void, Unmap> mapped(
        bytes && bytes <= MAXDWORD ? MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, size_t(bytes)) : nullptr);
    CloseHandle(section);
    if (!mapped || !s.bytes || !insideEdit(r.source, s.edit)) return Status::Io;
    auto* out = static_cast<uint32_t*>(mapped.get());

    const Plan p = planFor(s, r.source, r.width, r.height);
    // The whole image can come from a smaller decode, as long as it's never enlarged.
    const bool whole = p.crop == Region{0, 0, s.rawWidth, s.rawHeight} && p.wholePart();
    const uint32_t eighths = whole ? neededEighths(s.rawWidth, s.rawHeight, p.outWidth, p.outHeight) : 8;
    if (Status status = ensureView(s, eighths); status != Status::Ok) return status;

    std::unique_ptr<void, Free> scratch;
    uint32_t* stored = out;
    if (p.orientation != 1) {
        scratch.reset(VirtualAlloc(nullptr, size_t(bytes), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!scratch) return Status::TooLarge;
        stored = static_cast<uint32_t*>(scratch.get());
    }
    if (!parallelRows(p.outHeight, bytes, [&](uint32_t top, uint32_t bottom) {
            return SUCCEEDED(renderRows(s, p, r.draft != 0, r.background & 0xff, top, bottom, stored));
        }))
        return Status::Malformed;
    if (p.orientation != 1)
        parallelRows(r.height, bytes, [&](uint32_t top, uint32_t bottom) {
            turnRows(stored, p.outWidth, p.outHeight, p.orientation, top, bottom, out);
            return true;
        });
    return Status::Ok;
}

Status setEdit(const Request& r, Source& s) {
    if (!s.bytes) return Status::Io;
    if (!validEdit(r.edit, s.width(), s.height())) return Status::TooLarge;
    s.edit = r.edit;
    return Status::Ok;
}

// A JPEG that was only turned can be saved without recompressing it, unless a smaller file is wanted.
bool saveLosslessly(const Request& r, const Source& s, HANDLE file) {
    if (!s.bytes || s.format != Jpeg || r.format != SaveFormat::Jpeg || r.quality < 100) return false;
    const Edit& e = s.edit;
    if (e != turned(unedited(s.width(), s.height()), s.width(), s.height(), e.orientation) ||
        r.source != Region{0, 0, e.width, e.height})
        return false;
    if (turnJpegLosslessly(g_wic.Get(), s.bytes, s.size, combineOrientations(s.orientation, e.orientation), file) == S_OK)
        return true;
    SetFilePointerEx(file, {}, nullptr, FILE_BEGIN);  // start again the ordinary way
    SetEndOfFile(file);
    return false;
}

Status save(const Request& r, Source& s) {
    HANDLE file = reinterpret_cast<HANDLE>(r.handle);
    if (saveLosslessly(r, s, file)) {
        CloseHandle(file);
        return Status::Ok;
    }
    Status status = s.bytes && insideEdit(r.source, s.edit) ? ensureView(s, 8) : Status::Io;
    if (status == Status::Ok) {
        openWic(s);  // for the metadata; formats WIC can't read have none we keep
        const Plan p = planFor(s, r.source, r.source.w, r.source.h);
        ComPtr<IWICBitmapSource> image, upright;
        HRESULT hr = shape(s, p, false, image);
        if (SUCCEEDED(hr) && p.orientation != 1) {  // turning reads pixels out of order, so finish them first
            ComPtr<IWICBitmap> finished;
            hr = g_wic->CreateBitmapFromSource(image.Get(), WICBitmapCacheOnLoad, &finished);
            image = finished;
        }
        if (SUCCEEDED(hr)) hr = toDisplay(g_wic.Get(), image.Get(), p.orientation, nullptr, upright);
        if (SUCCEEDED(hr))
            hr = encodeImage(g_wic.Get(), upright.Get(), s.profile.Get(), s.frame.Get(), r.format, r.quality, file);
        status = SUCCEEDED(hr) ? Status::Ok : hr == E_OUTOFMEMORY ? Status::TooLarge : Status::Io;
    }
    CloseHandle(file);
    return status;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    // Handles arrive as decimal values of inherited pipe ends: <requests> <replies>.
    if (__argc != 3) return 2;
    // Windows slows down processes without a window. Someone is waiting for this one.
    PROCESS_POWER_THROTTLING_STATE fullSpeed{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                             PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &fullSpeed, sizeof fullSpeed);
    HANDLE in = reinterpret_cast<HANDLE>(_wcstoui64(__wargv[1], nullptr, 10));
    HANDLE out = reinterpret_cast<HANDLE>(_wcstoui64(__wargv[2], nullptr, 10));
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) ||
        FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic))))
        return 3;

    Source source;
    Request request;
    DWORD n = 0;
    while (ReadFile(in, &request, sizeof request, &n, nullptr) && n == sizeof request) {
        Status status = Status::Unsupported;
        switch (request.op) {
            case Op::Open: status = open(request, source); break;
            case Op::Render: status = render(request, source); break;
            case Op::NextFrame: status = source.gif ? composeGifFrame(source) : Status::Io; break;
            case Op::Close: source.reset(); status = Status::Ok; break;
            case Op::Edit: status = setEdit(request, source); break;
            case Op::Save: status = save(request, source); break;
        }
        Reply reply{status, source.edit.width, source.edit.height, source.delayMs};
        if (!WriteFile(out, &reply, sizeof reply, &n, nullptr)) break;
    }
    // The app closed its pipe. Skip teardown: the process owns nothing that outlives it.
    ExitProcess(0);
}
