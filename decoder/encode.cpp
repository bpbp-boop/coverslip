#include "encode.h"

#include "pic.h"
#include "transform.h"

#include <propidl.h>
#include <wincodecsdk.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <climits>
#include <iterator>
#include <new>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr uint32_t kMaxWebpSide = 16384;
constexpr uint64_t kMaxWebpPixels = 67'108'864;  // image.MAX_RASTER_PIXELS
constexpr uint64_t kMaxMetadataBytes = 64ull << 20;

// WIC expects a seekable stream. `file` stays owned by the caller and is never closed here.
class FileStream final : public IStream {
public:
    explicit FileStream(HANDLE file) : file_(file), refs_(1) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IStream)) {
            *object = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = InterlockedDecrement(&refs_);
        if (count == 0) delete this;
        return count;
    }

    HRESULT STDMETHODCALLTYPE Read(void* buffer, ULONG bytes, ULONG* read) override {
        if (read) *read = 0;
        if (bytes == 0) return S_OK;
        if (!buffer) return E_POINTER;
        if (!seekTo(pos_)) return remember(HRESULT_FROM_WIN32(GetLastError()));
        ULONG total = 0;
        while (total < bytes) {
            DWORD got = 0;
            if (!ReadFile(file_, static_cast<BYTE*>(buffer) + total, bytes - total, &got, nullptr))
                return remember(HRESULT_FROM_WIN32(GetLastError()));
            total += got;
            if (got == 0) break;
        }
        pos_.QuadPart += total;
        if (read) *read = total;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Write(const void* buffer, ULONG bytes, ULONG* written) override {
        if (written) *written = 0;
        if (bytes == 0) return S_OK;
        if (!buffer) return E_POINTER;
        if (!seekTo(pos_)) return remember(HRESULT_FROM_WIN32(GetLastError()));
        ULONG total = 0;
        while (total < bytes) {
            DWORD put = 0;
            if (!WriteFile(file_, static_cast<const BYTE*>(buffer) + total, bytes - total, &put, nullptr))
                return remember(HRESULT_FROM_WIN32(GetLastError()));
            if (put == 0) return remember(E_FAIL);
            total += put;
        }
        pos_.QuadPart += total;
        if (written) *written = total;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* newPosition) override {
        LARGE_INTEGER base{};
        switch (origin) {
            case STREAM_SEEK_SET:
                base.QuadPart = 0;
                break;
            case STREAM_SEEK_CUR:
                base.QuadPart = static_cast<LONGLONG>(pos_.QuadPart);
                break;
            case STREAM_SEEK_END:
                if (!GetFileSizeEx(file_, &base)) return HRESULT_FROM_WIN32(GetLastError());
                break;
            default:
                return STG_E_INVALIDFUNCTION;
        }
        ULONGLONG next = 0;
        if (move.QuadPart < 0) {
            const ULONGLONG back = static_cast<ULONGLONG>(-(move.QuadPart + 1)) + 1;
            if (static_cast<ULONGLONG>(base.QuadPart) < back) return STG_E_INVALIDFUNCTION;
            next = static_cast<ULONGLONG>(base.QuadPart) - back;
        } else {
            const ULONGLONG forward = static_cast<ULONGLONG>(move.QuadPart);
            if (static_cast<ULONGLONG>(base.QuadPart) > static_cast<ULONGLONG>(LLONG_MAX) - forward)
                return STG_E_INVALIDFUNCTION;
            next = static_cast<ULONGLONG>(base.QuadPart) + forward;
        }
        pos_.QuadPart = next;
        if (newPosition) newPosition->QuadPart = next;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER size) override {
        if (size.QuadPart > static_cast<ULONGLONG>(LLONG_MAX)) return STG_E_INVALIDFUNCTION;
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(size.QuadPart);
        if (!SetFilePointerEx(file_, at, nullptr, FILE_BEGIN)) return remember(HRESULT_FROM_WIN32(GetLastError()));
        if (!SetEndOfFile(file_)) return remember(HRESULT_FROM_WIN32(GetLastError()));
        if (pos_.QuadPart > size.QuadPart) pos_ = size;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CopyTo(IStream* target, ULARGE_INTEGER bytes, ULARGE_INTEGER* read,
                                     ULARGE_INTEGER* written) override {
        if (!target) return STG_E_INVALIDPOINTER;
        if (read) read->QuadPart = 0;
        if (written) written->QuadPart = 0;
        std::vector<BYTE> buffer(64 * 1024);
        ULONGLONG total = 0;
        while (total < bytes.QuadPart) {
            const ULONG want = static_cast<ULONG>(
                std::min<ULONGLONG>(buffer.size(), bytes.QuadPart - total));
            ULONG got = 0;
            HRESULT hr = Read(buffer.data(), want, &got);
            if (FAILED(hr)) return hr;
            if (got == 0) break;
            ULONG put = 0;
            hr = target->Write(buffer.data(), got, &put);
            if (FAILED(hr)) return hr;
            if (put != got) return E_FAIL;
            total += got;
            if (read) read->QuadPart += got;
            if (written) written->QuadPart += got;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* stat, DWORD flags) override {
        if (!stat) return STG_E_INVALIDPOINTER;
        *stat = STATSTG{};
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file_, &size)) return HRESULT_FROM_WIN32(GetLastError());
        stat->type = STGTY_STREAM;
        stat->cbSize.QuadPart = static_cast<ULONGLONG>(size.QuadPart);
        stat->grfMode = STGM_READWRITE;
        stat->clsid = CLSID_NULL;
        if (!(flags & STATFLAG_NONAME)) {
            wchar_t* name = static_cast<wchar_t*>(CoTaskMemAlloc(sizeof(wchar_t)));
            if (!name) return E_OUTOFMEMORY;
            name[0] = L'\0';
            stat->pwcsName = name;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }

    HRESULT Reset() {
        ULARGE_INTEGER zero{};
        HRESULT hr = SetSize(zero);
        if (FAILED(hr)) return hr;
        LARGE_INTEGER start{};
        hr = Seek(start, STREAM_SEEK_SET, nullptr);
        if (SUCCEEDED(hr)) error_ = S_OK;
        return hr;
    }

    HRESULT Error() const { return error_; }

private:
    HRESULT remember(HRESULT error) {
        if (SUCCEEDED(error_)) error_ = error;
        return error;
    }

    bool seekTo(ULARGE_INTEGER position) const {
        if (position.QuadPart > static_cast<ULONGLONG>(LLONG_MAX)) return false;
        LARGE_INTEGER at{};
        at.QuadPart = static_cast<LONGLONG>(position.QuadPart);
        return SetFilePointerEx(file_, at, nullptr, FILE_BEGIN) != FALSE;
    }

    HANDLE file_;
    ULONG refs_;
    ULARGE_INTEGER pos_{};
    HRESULT error_ = S_OK;
};

inline BYTE unpremultiply(BYTE value, BYTE alpha) {
    if (alpha == 0) return 0;
    if (alpha == 255) return value;
    const uint32_t result = (static_cast<uint32_t>(value) * 255u + alpha / 2u) / alpha;
    return static_cast<BYTE>(result > 255u ? 255u : result);
}

inline BYTE addWhite(BYTE value, BYTE white) {
    const uint32_t result = static_cast<uint32_t>(value) + white;
    return static_cast<BYTE>(result > 255u ? 255u : result);
}

void convertStraightBgra(const BYTE* src, BYTE* dst, UINT count) {
    for (UINT i = 0; i < count; ++i) {
        const BYTE b = src[0], g = src[1], r = src[2], a = src[3];
        dst[0] = unpremultiply(b, a);
        dst[1] = unpremultiply(g, a);
        dst[2] = unpremultiply(r, a);
        dst[3] = a;
        src += 4;
        dst += 4;
    }
}

void convertFlattenBgr(const BYTE* src, BYTE* dst, UINT count) {
    for (UINT i = 0; i < count; ++i) {
        const BYTE white = static_cast<BYTE>(255u - src[3]);
        dst[0] = addWhite(src[0], white);
        dst[1] = addWhite(src[1], white);
        dst[2] = addWhite(src[2], white);
        src += 4;
        dst += 3;
    }
}

void premultipliedBgraToStraightRgba(BYTE* pixels, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const BYTE b = pixels[0], g = pixels[1], r = pixels[2], a = pixels[3];
        pixels[0] = unpremultiply(r, a);
        pixels[1] = unpremultiply(g, a);
        pixels[2] = unpremultiply(b, a);
        pixels[3] = a;
        pixels += 4;
    }
}

// Converts PBGRA rows on demand, so WIC encoders can stream large images through WriteSource.
class PixelSource final : public IWICBitmapSource {
public:
    PixelSource(IWICBitmapSource* inner, UINT width, UINT height, bool straight)
        : inner_(inner), straight_(straight), width_(width), height_(height) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IWICBitmapSource)) {
            *object = static_cast<IWICBitmapSource*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG count = InterlockedDecrement(&refs_);
        if (count == 0) delete this;
        return count;
    }

    HRESULT STDMETHODCALLTYPE GetSize(UINT* width, UINT* height) override {
        if (!width || !height) return E_POINTER;
        *width = width_;
        *height = height_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPixelFormat(WICPixelFormatGUID* format) override {
        if (!format) return E_POINTER;
        *format = straight_ ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetResolution(double* dpiX, double* dpiY) override {
        return inner_->GetResolution(dpiX, dpiY);
    }
    HRESULT STDMETHODCALLTYPE CopyPalette(IWICPalette*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE CopyPixels(const WICRect* rect, UINT stride, UINT bufferSize, BYTE* buffer) override {
        if (!buffer) return E_POINTER;
        WICRect area = rect ? *rect : WICRect{0, 0, static_cast<INT>(width_), static_cast<INT>(height_)};
        if (area.Width <= 0 || area.Height <= 0 || area.X < 0 || area.Y < 0 ||
            area.X > static_cast<INT>(width_) || area.Y > static_cast<INT>(height_) ||
            area.Width > static_cast<INT>(width_) - area.X || area.Height > static_cast<INT>(height_) - area.Y)
            return E_INVALIDARG;
        const uint64_t pixels = static_cast<uint64_t>(area.Width) * static_cast<uint64_t>(area.Height);
        const uint64_t outputRow = static_cast<uint64_t>(area.Width) * (straight_ ? 4u : 3u);
        if (pixels == 0 || outputRow > UINT_MAX || stride < outputRow) return E_INVALIDARG;
        if (static_cast<uint64_t>(stride) * static_cast<uint64_t>(area.Height - 1) + outputRow > bufferSize)
            return E_INVALIDARG;
        const uint64_t inputRow = static_cast<uint64_t>(area.Width) * 4u;
        if (inputRow > UINT_MAX) return E_INVALIDARG;
        try {
            input_.resize(static_cast<size_t>(inputRow));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        }
        for (int y = 0; y < area.Height; ++y) {
            WICRect row{area.X, area.Y + y, area.Width, 1};
            const HRESULT hr = inner_->CopyPixels(&row, static_cast<UINT>(inputRow), static_cast<UINT>(inputRow),
                                                  input_.data());
            if (FAILED(hr)) return hr;
            BYTE* output = buffer + static_cast<size_t>(y) * static_cast<size_t>(stride);
            if (straight_)
                convertStraightBgra(input_.data(), output, static_cast<UINT>(area.Width));
            else
                convertFlattenBgr(input_.data(), output, static_cast<UINT>(area.Width));
        }
        return S_OK;
    }

private:
    ComPtr<IWICBitmapSource> inner_;
    bool straight_;
    UINT width_;
    UINT height_;
    ULONG refs_ = 1;
    std::vector<BYTE> input_;
};

HRESULT sourceHasTransparency(IWICBitmapSource* source, bool& transparent) {
    transparent = false;
    UINT width = 0, height = 0;
    HRESULT hr = source->GetSize(&width, &height);
    if (FAILED(hr)) return hr;
    if (width == 0 || height == 0 || width > static_cast<UINT>(INT_MAX) ||
        height > static_cast<UINT>(INT_MAX) || width > UINT_MAX / 4)
        return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    const UINT rowBytes = width * 4;
    try {
        std::vector<BYTE> row(rowBytes);
        for (UINT y = 0; y < height; ++y) {
            WICRect rect{0, static_cast<INT>(y), static_cast<INT>(width), 1};
            hr = source->CopyPixels(&rect, rowBytes, rowBytes, row.data());
            if (FAILED(hr)) return hr;
            for (UINT x = 0; x < width; ++x) {
                if (row[static_cast<size_t>(x) * 4 + 3] != 255) {
                    transparent = true;
                    return S_OK;
                }
            }
        }
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    return S_OK;
}

void readDpi(IWICBitmapSource* original, IWICBitmapSource* pixels, double& dpiX, double& dpiY) {
    dpiX = 96.0;
    dpiY = 96.0;
    IWICBitmapSource* candidates[2] = {original, pixels};
    for (IWICBitmapSource* candidate : candidates) {
        if (!candidate) continue;
        double x = 0.0, y = 0.0;
        if (SUCCEEDED(candidate->GetResolution(&x, &y)) && std::isfinite(x) && std::isfinite(y) &&
            x > 0.0 && y > 0.0 && x <= 1.0e6 && y <= 1.0e6) {
            dpiX = x;
            dpiY = y;
            return;
        }
    }
}

HRESULT setOptionR4(IPropertyBag2* props, const wchar_t* name, float value) {
    if (!props) return E_POINTER;
    PROPBAG2 option{};
    option.pstrName = const_cast<LPOLESTR>(name);
    VARIANT variant;
    VariantInit(&variant);
    variant.vt = VT_R4;
    variant.fltVal = value;
    const HRESULT hr = props->Write(1, &option, &variant);
    VariantClear(&variant);
    return hr;
}

HRESULT setOptionByte(IPropertyBag2* props, const wchar_t* name, BYTE value) {
    if (!props) return E_POINTER;
    PROPBAG2 option{};
    option.pstrName = const_cast<LPOLESTR>(name);
    VARIANT variant;
    VariantInit(&variant);
    variant.vt = VT_UI1;
    variant.bVal = value;
    const HRESULT hr = props->Write(1, &option, &variant);
    VariantClear(&variant);
    return hr;
}

HRESULT originalContainer(IWICBitmapFrameDecode* original, GUID& container) {
    container = GUID_NULL;
    if (!original) return S_FALSE;
    ComPtr<IWICMetadataBlockReader> blocks;
    HRESULT hr = original->QueryInterface(IID_PPV_ARGS(&blocks));
    if (FAILED(hr)) return hr;
    return blocks->GetContainerFormat(&container);
}

bool parseIfdTag(const std::wstring& name, uint16_t& tag) {
    constexpr const wchar_t kPrefix[] = L"/{ushort=";
    if (name.rfind(kPrefix, 0) != 0) return false;
    uint32_t value = 0;
    size_t digits = 0;
    size_t at = (sizeof(kPrefix) / sizeof(kPrefix[0])) - 1;
    for (; at < name.size() && name[at] >= L'0' && name[at] <= L'9'; ++at) {
        value = value * 10u + static_cast<uint32_t>(name[at] - L'0');
        if (value > 65535u) return false;
        ++digits;
    }
    if (digits == 0 || at >= name.size() || name[at] != L'}') return false;
    tag = static_cast<uint16_t>(value);
    return true;
}

bool skipIfdTag(uint16_t tag) {
    switch (tag) {
        case 254: case 255: case 256: case 257: case 258: case 259: case 262: case 266:
        case 273: case 277: case 278: case 279: case 284: case 317: case 320: case 322:
        case 323: case 324: case 325: case 330: case 338: case 339: case 347: case 513:
        case 514: case 515: case 517: case 519: case 520: case 521: case 530: case 531:
        case 532: case 700: case 33723: case 34377: case 34675:
            return true;
        default:
            return false;
    }
}

const wchar_t* ifdSubPath(uint16_t tag) {
    switch (tag) {
        case 34665: return L"/exif";
        case 34853: return L"/gps";
        case 40965: return L"/interop";
        default: return nullptr;
    }
}

void copyIfd(IWICMetadataQueryReader* source, IWICMetadataQueryWriter* dest, const std::wstring& destBase, bool root) {
    if (!source || !dest) return;
    ComPtr<IEnumString> names;
    if (FAILED(source->GetEnumerator(&names))) return;
    LPOLESTR raw = nullptr;
    while (names->Next(1, &raw, nullptr) == S_OK) {
        std::wstring name = raw;
        CoTaskMemFree(raw);
        raw = nullptr;
        if (name.empty() || name[0] != L'/') name.insert(name.begin(), L'/');
        uint16_t tag = 0;
        const bool hasTag = parseIfdTag(name, tag);
        if (root && hasTag && skipIfdTag(tag)) continue;
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(source->GetMetadataByName(name.c_str(), &value))) {
            if (value.vt == VT_UNKNOWN && value.punkVal) {
                ComPtr<IWICMetadataQueryReader> nested;
                if (hasTag && SUCCEEDED(value.punkVal->QueryInterface(IID_PPV_ARGS(&nested)))) {
                    if (const wchar_t* sub = ifdSubPath(tag)) copyIfd(nested.Get(), dest, destBase + sub, false);
                }
            } else if (value.vt != VT_EMPTY) {
                const std::wstring path = destBase + name;
                (void)dest->SetMetadataByName(path.c_str(), &value);
            }
        }
        PropVariantClear(&value);
    }
}

void findNestedReader(IWICMetadataReader* reader, REFGUID format, ComPtr<IWICMetadataReader>& out, int depth) {
    if (!reader || out || depth > 4) return;
    GUID current{};
    if (FAILED(reader->GetMetadataFormat(&current))) return;
    if (IsEqualGUID(current, format)) {
        out = reader;
        return;
    }
    UINT count = 0;
    if (FAILED(reader->GetCount(&count))) return;
    for (UINT i = 0; i < count && !out; ++i) {
        PROPVARIANT id;
        PROPVARIANT value;
        PropVariantInit(&id);
        PropVariantInit(&value);
        if (SUCCEEDED(reader->GetValueByIndex(i, nullptr, &id, &value)) && value.vt == VT_UNKNOWN && value.punkVal) {
            ComPtr<IWICMetadataReader> nested;
            if (SUCCEEDED(value.punkVal->QueryInterface(IID_PPV_ARGS(&nested))))
                findNestedReader(nested.Get(), format, out, depth + 1);
        }
        PropVariantClear(&id);
        PropVariantClear(&value);
    }
}

void findFrameBlock(IWICBitmapFrameDecode* frame, REFGUID format, ComPtr<IWICMetadataReader>& out) {
    ComPtr<IWICMetadataBlockReader> blocks;
    if (FAILED(frame->QueryInterface(IID_PPV_ARGS(&blocks)))) return;
    UINT count = 0;
    if (FAILED(blocks->GetCount(&count))) return;
    for (UINT i = 0; i < count && !out; ++i) {
        ComPtr<IWICMetadataReader> reader;
        if (SUCCEEDED(blocks->GetReaderByIndex(i, &reader))) findNestedReader(reader.Get(), format, out, 0);
    }
}

HRESULT readMetadataBlock(IWICMetadataReader* reader, std::vector<BYTE>& bytes) {
    ComPtr<IWICPersistStream> persist;
    HRESULT hr = reader->QueryInterface(IID_PPV_ARGS(&persist));
    if (FAILED(hr)) return hr;
    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    hr = persist->SaveEx(stream.Get(), 0, 0);
    if (FAILED(hr)) return hr;
    STATSTG stat{};
    hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr)) return hr;
    if (stat.cbSize.QuadPart == 0 || stat.cbSize.QuadPart > kMaxMetadataBytes) return E_FAIL;
    bytes.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    hr = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    ULONG got = 0;
    hr = stream->Read(bytes.data(), static_cast<ULONG>(bytes.size()), &got);
    if (FAILED(hr)) return hr;
    return got == bytes.size() ? S_OK : E_FAIL;
}

HRESULT setBlobMetadata(IWICMetadataQueryWriter* writer, const wchar_t* path, const std::vector<BYTE>& bytes) {
    if (!writer || bytes.empty() || bytes.size() > MAXDWORD) return E_INVALIDARG;
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_BLOB;
    value.blob.cbSize = static_cast<ULONG>(bytes.size());
    value.blob.pBlobData = static_cast<BYTE*>(CoTaskMemAlloc(bytes.size()));
    if (!value.blob.pBlobData) return E_OUTOFMEMORY;
    memcpy(value.blob.pBlobData, bytes.data(), bytes.size());
    const HRESULT hr = writer->SetMetadataByName(path, &value);
    PropVariantClear(&value);
    return hr;
}

std::vector<BYTE> wrapIptcInApp13(const std::vector<BYTE>& iptc) {
    static constexpr BYTE kPhotoshop[] = {'P', 'h', 'o', 't', 'o', 's', 'h', 'o', 'p',
                                          ' ', '3', '.', '0', 0};
    static constexpr BYTE k8bim[] = {'8', 'B', 'I', 'M'};
    std::vector<BYTE> out;
    out.insert(out.end(), kPhotoshop, kPhotoshop + sizeof(kPhotoshop));
    out.insert(out.end(), k8bim, k8bim + sizeof(k8bim));
    out.push_back(0x04);
    out.push_back(0x04);
    out.push_back(0);
    out.push_back(0);
    const uint32_t size = static_cast<uint32_t>(iptc.size());
    out.push_back(static_cast<BYTE>(size >> 24));
    out.push_back(static_cast<BYTE>(size >> 16));
    out.push_back(static_cast<BYTE>(size >> 8));
    out.push_back(static_cast<BYTE>(size));
    out.insert(out.end(), iptc.begin(), iptc.end());
    if (iptc.size() & 1u) out.push_back(0);
    return out;
}

HRESULT attachRawMetadata(IWICImagingFactory* wic, IWICBitmapFrameEncode* frame, const std::vector<BYTE>& bytes,
                          REFGUID format, const wchar_t* path, std::vector<ComPtr<IUnknown>>& keep) {
    if (bytes.empty() || bytes.size() > MAXDWORD) return E_INVALIDARG;
    HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
    if (!block) return E_OUTOFMEMORY;
    void* data = GlobalLock(block);
    if (!data) {
        GlobalFree(block);
        return E_OUTOFMEMORY;
    }
    memcpy(data, bytes.data(), bytes.size());
    GlobalUnlock(block);
    ComPtr<IStream> stream;
    HRESULT hr = CreateStreamOnHGlobal(block, TRUE, &stream);
    if (FAILED(hr)) {
        GlobalFree(block);
        return hr;
    }
    ComPtr<IWICComponentFactory> factory;
    hr = wic->QueryInterface(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    GUID metadataFormat = format;
    ComPtr<IWICMetadataReader> reader;
    hr = factory->CreateMetadataReader(metadataFormat, nullptr, 0, stream.Get(), &reader);
    if (FAILED(hr)) return hr;
    ComPtr<IWICMetadataWriter> writer;
    hr = factory->CreateMetadataWriterFromReader(reader.Get(), nullptr, &writer);
    if (FAILED(hr)) return hr;
    keep.push_back(stream);
    keep.push_back(reader);
    keep.push_back(writer);

    if (path) {
        ComPtr<IWICMetadataQueryWriter> queryWriter;
        if (SUCCEEDED(frame->GetMetadataQueryWriter(&queryWriter))) {
            PROPVARIANT value;
            PropVariantInit(&value);
            value.vt = VT_UNKNOWN;
            value.punkVal = writer.Get();
            writer->AddRef();
            hr = queryWriter->SetMetadataByName(path, &value);
            PropVariantClear(&value);
            if (SUCCEEDED(hr)) return S_OK;
        }
    }
    ComPtr<IWICMetadataBlockWriter> blockWriter;
    hr = frame->QueryInterface(IID_PPV_ARGS(&blockWriter));
    if (FAILED(hr)) return hr;
    return blockWriter->AddWriter(writer.Get());
}

void copyRawXmp(IWICImagingFactory* wic, IWICBitmapFrameDecode* original, IWICBitmapFrameEncode* frame,
                SaveFormat format, std::vector<ComPtr<IUnknown>>& keep) {
    ComPtr<IWICMetadataReader> reader;
    findFrameBlock(original, GUID_MetadataFormatXMP, reader);
    if (!reader) return;
    std::vector<BYTE> bytes;
    if (FAILED(readMetadataBlock(reader.Get(), bytes))) return;
    if (format == SaveFormat::Tiff) {
        ComPtr<IWICMetadataQueryWriter> writer;
        if (SUCCEEDED(frame->GetMetadataQueryWriter(&writer)))
            (void)setBlobMetadata(writer.Get(), L"/ifd/{ushort=700}", bytes);
    } else {
        (void)attachRawMetadata(wic, frame, bytes, GUID_MetadataFormatXMP, L"/xmp", keep);
    }
}

void copyRawIptc(IWICImagingFactory* wic, IWICBitmapFrameDecode* original, IWICBitmapFrameEncode* frame,
                 SaveFormat format, std::vector<ComPtr<IUnknown>>& keep) {
    if (format != SaveFormat::Jpeg && format != SaveFormat::Tiff) return;
    ComPtr<IWICMetadataReader> reader;
    findFrameBlock(original, GUID_MetadataFormatIPTC, reader);
    if (!reader) return;
    std::vector<BYTE> bytes;
    if (FAILED(readMetadataBlock(reader.Get(), bytes))) return;
    if (format == SaveFormat::Tiff) {
        ComPtr<IWICMetadataQueryWriter> writer;
        if (SUCCEEDED(frame->GetMetadataQueryWriter(&writer)))
            (void)setBlobMetadata(writer.Get(), L"/ifd/{ushort=33723}", bytes);
    } else {
        const std::vector<BYTE> app13 = wrapIptcInApp13(bytes);
        (void)attachRawMetadata(wic, frame, app13, GUID_MetadataFormatApp13, nullptr, keep);
    }
}

bool metadataPresent(IWICMetadataQueryWriter* writer, const wchar_t* path) {
    PROPVARIANT value;
    PropVariantInit(&value);
    const HRESULT hr = writer->GetMetadataByName(path, &value);
    const bool present = SUCCEEDED(hr) && value.vt != VT_EMPTY;
    PropVariantClear(&value);
    return present;
}

void fixExifMetadata(IWICBitmapFrameEncode* frame, SaveFormat format, uint32_t width, uint32_t height) {
    ComPtr<IWICMetadataQueryWriter> writer;
    if (FAILED(frame->GetMetadataQueryWriter(&writer))) return;
    const std::wstring base = format == SaveFormat::Jpeg ? L"/app1/ifd" : L"/ifd";

    const std::wstring orientation = base + L"/{ushort=274}";
    PROPVARIANT value;
    PropVariantInit(&value);
    value.vt = VT_UI2;
    value.uiVal = 1;
    (void)writer->SetMetadataByName(orientation.c_str(), &value);

    const std::wstring dimX = base + L"/exif/{ushort=40962}";
    const std::wstring dimY = base + L"/exif/{ushort=40963}";
    PropVariantInit(&value);
    value.vt = VT_UI4;
    value.ulVal = width;
    if (metadataPresent(writer.Get(), dimX.c_str())) (void)writer->SetMetadataByName(dimX.c_str(), &value);
    PropVariantInit(&value);
    value.vt = VT_UI4;
    value.ulVal = height;
    if (metadataPresent(writer.Get(), dimY.c_str())) (void)writer->SetMetadataByName(dimY.c_str(), &value);

    static const wchar_t* const kJpegThumbnails[] = {
        L"/app1/{ushort=1}",       L"/app1/thumbnail",       L"/app1/ifd/thumbnail",
        L"/app1/ifd/{ushort=1}",   L"/app1/ifd/{ushort=513}", L"/app1/ifd/{ushort=514}",
    };
    static const wchar_t* const kTiffThumbnails[] = {
        L"/ifd/thumb", L"/ifd/thumbnail", L"/ifd/{ushort=330}", L"/ifd/{ushort=513}", L"/ifd/{ushort=514}",
    };
    const wchar_t* const* paths = format == SaveFormat::Jpeg ? kJpegThumbnails : kTiffThumbnails;
    const size_t count = format == SaveFormat::Jpeg ? std::size(kJpegThumbnails) : std::size(kTiffThumbnails);
    for (size_t i = 0; i < count; ++i) (void)writer->RemoveMetadataByName(paths[i]);
}

void copySameContainer(IWICBitmapFrameDecode* original, IWICBitmapFrameEncode* frame) {
    ComPtr<IWICMetadataBlockReader> reader;
    ComPtr<IWICMetadataBlockWriter> writer;
    if (SUCCEEDED(original->QueryInterface(IID_PPV_ARGS(&reader))) &&
        SUCCEEDED(frame->QueryInterface(IID_PPV_ARGS(&writer)))) {
        (void)writer->InitializeFromBlockReader(reader.Get());
    }
}

void copyExifIfd(IWICBitmapFrameDecode* original, IWICBitmapFrameEncode* frame, const wchar_t* sourcePath,
                 const wchar_t* destBase) {
    ComPtr<IWICMetadataQueryReader> root;
    if (FAILED(original->GetMetadataQueryReader(&root))) return;
    ComPtr<IWICMetadataQueryReader> source;
    PROPVARIANT value;
    PropVariantInit(&value);
    if (SUCCEEDED(root->GetMetadataByName(sourcePath, &value)) && value.vt == VT_UNKNOWN && value.punkVal)
        (void)value.punkVal->QueryInterface(IID_PPV_ARGS(&source));
    PropVariantClear(&value);
    if (!source) return;
    ComPtr<IWICMetadataQueryWriter> writer;
    if (FAILED(frame->GetMetadataQueryWriter(&writer))) return;
    copyIfd(source.Get(), writer.Get(), destBase, true);
}

void applyMetadata(IWICImagingFactory* wic, IWICBitmapFrameEncode* frame, IWICBitmapFrameDecode* original,
                   REFGUID sourceContainer, SaveFormat format, uint32_t width, uint32_t height,
                   std::vector<ComPtr<IUnknown>>& keep) {
    const bool sourceJpeg = IsEqualGUID(sourceContainer, GUID_ContainerFormatJpeg) != FALSE;
    const bool sourceTiff = IsEqualGUID(sourceContainer, GUID_ContainerFormatTiff) != FALSE;
    if (format == SaveFormat::Jpeg) {
        if (sourceJpeg) {
            copySameContainer(original, frame);
            fixExifMetadata(frame, format, width, height);
        } else if (sourceTiff) {
            copyExifIfd(original, frame, L"/ifd", L"/app1/ifd");
            copyRawXmp(wic, original, frame, format, keep);
            copyRawIptc(wic, original, frame, format, keep);
            fixExifMetadata(frame, format, width, height);
        }
    } else if (format == SaveFormat::Tiff) {
        if (sourceTiff) {
            copySameContainer(original, frame);
            fixExifMetadata(frame, format, width, height);
        } else if (sourceJpeg) {
            copyExifIfd(original, frame, L"/app1/ifd", L"/ifd");
            copyRawXmp(wic, original, frame, format, keep);
            copyRawIptc(wic, original, frame, format, keep);
            fixExifMetadata(frame, format, width, height);
        }
    } else if (format == SaveFormat::Png) {
        if (sourceJpeg || sourceTiff) copyRawXmp(wic, original, frame, format, keep);
    }
}

HRESULT encodeWebp(IWICImagingFactory* wic, IWICBitmapSource* pixels, IWICColorContext* profile, HANDLE file) {
    ComPtr<IWICBitmapSource> converted;
    HRESULT hr = toDisplay(wic, pixels, 1, profile, converted);
    if (FAILED(hr)) return hr;
    UINT width = 0, height = 0;
    hr = converted->GetSize(&width, &height);
    if (FAILED(hr)) return hr;
    if (width == 0 || height == 0 || width > kMaxWebpSide || height > kMaxWebpSide)
        return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    const uint64_t count = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (count > kMaxWebpPixels || count * 4 > MAXDWORD) return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;
    const UINT stride = width * 4;
    std::vector<BYTE> rgba(static_cast<size_t>(count * 4));
    hr = converted->CopyPixels(nullptr, stride, static_cast<UINT>(rgba.size()), rgba.data());
    if (FAILED(hr)) return hr;
    premultipliedBgraToStraightRgba(rgba.data(), static_cast<size_t>(count));

    const uint64_t handle = pic_webp_encode(width, height, rgba.data(), rgba.size());
    if (handle == 0) return E_FAIL;
    const uint64_t size = pic_webp_size(handle);
    if (size == 0) {
        pic_webp_close(handle);
        return E_FAIL;
    }
    std::vector<BYTE>().swap(rgba);
    std::vector<BYTE> encoded(static_cast<size_t>(size));
    const int32_t copied = pic_webp_copy(handle, encoded.data(), encoded.size());
    pic_webp_close(handle);
    if (copied != 1) return E_FAIL;

    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(file, zero, nullptr, FILE_BEGIN)) return HRESULT_FROM_WIN32(GetLastError());
    size_t total = 0;
    while (total < encoded.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(encoded.size() - total, MAXDWORD));
        DWORD written = 0;
        if (!WriteFile(file, encoded.data() + total, chunk, &written, nullptr))
            return HRESULT_FROM_WIN32(GetLastError());
        if (written == 0) return E_FAIL;
        total += written;
    }
    return S_OK;
}

HRESULT encodeWic(IWICImagingFactory* wic, IWICBitmapSource* pixels, IWICColorContext* profile,
                  IWICBitmapFrameDecode* original, REFGUID sourceContainer, SaveFormat format, uint32_t quality,
                  double dpiX, double dpiY, bool straight, bool withMetadata, IStream* stream) {
    GUID container{};
    switch (format) {
        case SaveFormat::Jpeg: container = GUID_ContainerFormatJpeg; break;
        case SaveFormat::Png: container = GUID_ContainerFormatPng; break;
        case SaveFormat::Tiff: container = GUID_ContainerFormatTiff; break;
        case SaveFormat::Bmp: container = GUID_ContainerFormatBmp; break;
        default: return E_INVALIDARG;
    }
    UINT width = 0, height = 0;
    HRESULT hr = pixels->GetSize(&width, &height);
    if (FAILED(hr)) return hr;
    if (width == 0 || height == 0 || width > static_cast<UINT>(INT_MAX) || height > static_cast<UINT>(INT_MAX))
        return WINCODEC_ERR_IMAGESIZEOUTOFRANGE;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = wic->CreateEncoder(container, nullptr, &encoder);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream, WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    hr = encoder->CreateNewFrame(&frame, &props);
    if (FAILED(hr)) return hr;
    if (format == SaveFormat::Jpeg) {
        const uint32_t q = std::clamp(quality, 1u, 100u);
        hr = setOptionR4(props.Get(), L"ImageQuality", static_cast<float>(q) / 100.0f);
        if (FAILED(hr)) return hr;
        hr = setOptionByte(props.Get(), L"JpegYCrCbSubsampling",
                           static_cast<BYTE>(q >= 90 ? WICJpegYCrCbSubsampling444
                                                     : WICJpegYCrCbSubsampling420));
        if (FAILED(hr)) return hr;
    } else if (format == SaveFormat::Tiff) {
        hr = setOptionByte(props.Get(), L"TiffCompressionMethod", static_cast<BYTE>(WICTiffCompressionLZW));
        if (FAILED(hr)) return hr;
    }
    hr = frame->Initialize(props.Get());
    if (FAILED(hr)) return hr;
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return hr;
    hr = frame->SetResolution(dpiX, dpiY);
    if (FAILED(hr)) return hr;
    WICPixelFormatGUID pixelFormat = straight ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    hr = frame->SetPixelFormat(&pixelFormat);
    if (FAILED(hr)) return hr;
    if (!IsEqualGUID(pixelFormat, straight ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR))
        return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;

    if (profile && format != SaveFormat::Bmp) {
        IWICColorContext* contexts[1] = {profile};
        (void)frame->SetColorContexts(1, contexts);
    }

    std::vector<ComPtr<IUnknown>> keep;
    if (withMetadata && original) applyMetadata(wic, frame.Get(), original, sourceContainer, format, width, height, keep);

    ComPtr<PixelSource> source;
    source.Attach(new (std::nothrow) PixelSource(pixels, width, height, straight));
    if (!source) return E_OUTOFMEMORY;
    hr = frame->WriteSource(source.Get(), nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->Commit();
    if (FAILED(hr)) return hr;
    return encoder->Commit();
}

}  // namespace

HRESULT encodeImage(IWICImagingFactory* wic, IWICBitmapSource* pixels, IWICColorContext* profile,
                    IWICBitmapFrameDecode* original, SaveFormat format, uint32_t quality, HANDLE file) {
    try {
        if (!wic || !pixels || !file || file == INVALID_HANDLE_VALUE) return E_INVALIDARG;
        switch (format) {
            case SaveFormat::Jpeg:
            case SaveFormat::Png:
            case SaveFormat::Webp:
            case SaveFormat::Tiff:
            case SaveFormat::Bmp:
                break;
            default:
                return E_INVALIDARG;
        }
        if (format == SaveFormat::Webp) return encodeWebp(wic, pixels, profile, file);

        ComPtr<IWICBitmapSource> working;
        if (format == SaveFormat::Bmp) {
            const HRESULT hr = toDisplay(wic, pixels, 1, profile, working);
            if (FAILED(hr)) return hr;
        } else {
            working = pixels;
        }

        bool straight = false;
        if (format == SaveFormat::Png || format == SaveFormat::Tiff) {
            bool transparent = false;
            const HRESULT hr = sourceHasTransparency(working.Get(), transparent);
            if (FAILED(hr)) return hr;
            straight = transparent;
        }

        GUID sourceContainer{};
        const bool sourceCarryable = SUCCEEDED(originalContainer(original, sourceContainer)) &&
                                     (IsEqualGUID(sourceContainer, GUID_ContainerFormatJpeg) ||
                                      IsEqualGUID(sourceContainer, GUID_ContainerFormatTiff));
        const bool withMetadata = original && sourceCarryable &&
                                  (format == SaveFormat::Jpeg || format == SaveFormat::Tiff ||
                                   format == SaveFormat::Png);
        double dpiX = 96.0, dpiY = 96.0;
        readDpi(original, pixels, dpiX, dpiY);

        ComPtr<FileStream> stream;
        stream.Attach(new (std::nothrow) FileStream(file));
        if (!stream) return E_OUTOFMEMORY;
        HRESULT hr = encodeWic(wic, working.Get(), profile, original, sourceContainer, format, quality, dpiX, dpiY,
                               straight, withMetadata, stream.Get());
        if (SUCCEEDED(hr)) hr = stream->Error();
        if (FAILED(hr) && withMetadata && SUCCEEDED(stream->Reset())) {
            hr = encodeWic(wic, working.Get(), profile, original, sourceContainer, format, quality, dpiX, dpiY,
                           straight, false, stream.Get());
            if (SUCCEEDED(hr)) hr = stream->Error();
        }
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
