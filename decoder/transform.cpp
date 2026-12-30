#include "transform.h"

#include <propidl.h>

#include <cstring>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kMaxProfileBytes = 64u << 20;

uint32_t readBE32(const BYTE* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

bool queryUint(IWICMetadataQueryReader* reader, const wchar_t* name, uint16_t& value) {
    PROPVARIANT var{};
    bool ok = false;
    if (SUCCEEDED(reader->GetMetadataByName(name, &var))) {
        if (var.vt == VT_UI2) {
            value = var.uiVal;
            ok = true;
        } else if (var.vt == VT_UI4 && var.ulVal <= 0xFFFF) {
            value = static_cast<uint16_t>(var.ulVal);
            ok = true;
        }
    }
    PropVariantClear(&var);
    return ok;
}

bool queryNested(IWICMetadataQueryReader* root, const wchar_t* path, const wchar_t* name, uint16_t& value) {
    PROPVARIANT var{};
    bool ok = false;
    if (SUCCEEDED(root->GetMetadataByName(path, &var)) && var.vt == VT_UNKNOWN && var.punkVal) {
        ComPtr<IWICMetadataQueryReader> nested;
        if (SUCCEEDED(var.punkVal->QueryInterface(IID_PPV_ARGS(&nested))))
            ok = queryUint(nested.Get(), name, value);
    }
    PropVariantClear(&var);
    if (ok) return true;
    const std::wstring full = std::wstring(path) + L"/" + name;
    return queryUint(root, full.c_str(), value);
}

bool readFrameUint16(IWICBitmapFrameDecode* frame, const wchar_t* policy, const wchar_t* item,
                     const wchar_t* const* blocks, size_t blockCount, uint16_t& value) {
    ComPtr<IWICMetadataQueryReader> root;
    if (FAILED(frame->GetMetadataQueryReader(&root))) return false;
    if (queryUint(root.Get(), policy, value)) return true;
    for (size_t i = 0; i < blockCount; ++i) {
        if (queryNested(root.Get(), blocks[i], item, value)) return true;
    }
    return false;
}

struct IccView {
    const BYTE* data = nullptr;
    uint32_t size = 0;
};

// Validates the ICC header and returns a bounded view of the declared profile bytes.
bool parseIcc(const std::vector<BYTE>& bytes, IccView& icc) {
    if (bytes.size() < 132) return false;
    const uint32_t declared = readBE32(bytes.data());
    if (declared < 132 || declared > bytes.size()) return false;
    if (memcmp(bytes.data() + 36, "acsp", 4) != 0) return false;
    if (readBE32(bytes.data() + 128) > (declared - 132) / 12) return false;
    icc.data = bytes.data();
    icc.size = declared;
    return true;
}

bool findTag(const IccView& icc, const char sig[4], const BYTE*& data, uint32_t& size) {
    if (icc.size < 132) return false;
    const uint32_t count = readBE32(icc.data + 128);
    if (count > (icc.size - 132) / 12) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const BYTE* entry = icc.data + 132 + size_t(i) * 12;
        if (memcmp(entry, sig, 4) != 0) continue;
        const uint32_t offset = readBE32(entry + 4);
        const uint32_t length = readBE32(entry + 8);
        if (offset < 132 || offset > icc.size || length > icc.size - offset) return false;
        data = icc.data + offset;
        size = length;
        return true;
    }
    return false;
}

std::string lowerAscii(const char* text, size_t length) {
    std::string out;
    for (size_t i = 0; i < length && text[i]; ++i) {
        char c = text[i];
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        out.push_back(c);
    }
    while (!out.empty() && (out.front() == ' ' || out.front() == '\t')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '\t')) out.pop_back();
    return out;
}

std::string profileDescription(const IccView& icc) {
    const BYTE* tag = nullptr;
    uint32_t size = 0;
    if (!findTag(icc, "desc", tag, size) || size < 12) return {};
    if (memcmp(tag, "desc", 4) == 0) {
        uint32_t length = readBE32(tag + 8);
        if (length > size - 12) length = size - 12;
        return lowerAscii(reinterpret_cast<const char*>(tag + 12), length);
    }
    if (memcmp(tag, "mluc", 4) == 0) {
        if (size < 16) return {};
        const uint32_t records = readBE32(tag + 8);
        const uint32_t recordSize = readBE32(tag + 12);
        if (recordSize < 12 || records > (size - 16) / recordSize) return {};
        // Use the first record; Windows writes en-US first.
        const BYTE* record = tag + 16;
        const uint32_t length = readBE32(record + 4);
        const uint32_t offset = readBE32(record + 8);
        if (offset > size || length > size - offset) return {};
        std::string text;
        for (uint32_t i = 0; i + 1 < length; i += 2) {
            const uint16_t ch = static_cast<uint16_t>((tag[offset + i] << 8) | tag[offset + i + 1]);
            if (!ch) break;
            if (ch >= 0x80) continue;
            char c = char(ch);
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
            text.push_back(c);
        }
        while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.erase(text.begin());
        while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
        return text;
    }
    return {};
}

bool isRgbSpace(const IccView& icc) {
    return icc.size >= 20 && memcmp(icc.data + 16, "RGB ", 4) == 0;
}

HRESULT contextProfileBytes(IWICColorContext* context, std::vector<BYTE>& bytes) {
    UINT size = 0;
    HRESULT hr = context->GetProfileBytes(0, nullptr, &size);
    if (size == 0 || size > kMaxProfileBytes) return FAILED(hr) ? hr : E_FAIL;
    if (FAILED(hr) && hr != WINCODEC_ERR_INSUFFICIENTBUFFER) return hr;
    bytes.resize(size);
    UINT actual = 0;
    hr = context->GetProfileBytes(size, bytes.data(), &actual);
    if (FAILED(hr) || actual > size) {
        bytes.clear();
        return FAILED(hr) ? hr : E_FAIL;
    }
    bytes.resize(actual);
    return S_OK;
}

bool exifColorSpace(IWICBitmapFrameDecode* frame, uint16_t& value) {
    static const wchar_t* const blocks[] = {L"/app1/ifd/exif", L"/ifd/exif"};
    return readFrameUint16(frame, L"System.Photo.ColorSpace", L"{ushort=40961}", blocks, std::size(blocks), value);
}

}  // namespace

uint32_t readOrientation(IWICImagingFactory* wic, IWICBitmapDecoder* decoder, IWICBitmapFrameDecode* frame) {
    (void)wic;
    if (!frame) return 1;
    if (decoder) {
        GUID container{};
        if (SUCCEEDED(decoder->GetContainerFormat(&container)) && IsEqualGUID(container, GUID_ContainerFormatHeif))
            return 1;  // the HEIF decoder already applies the rotation
    }
    uint16_t value = 0;
    static const wchar_t* const blocks[] = {L"/app1/ifd", L"/ifd"};
    if (!readFrameUint16(frame, L"System.Photo.Orientation", L"{ushort=274}", blocks, std::size(blocks), value))
        return 1;
    return value >= 1 && value <= 8 ? value : 1;
}

Microsoft::WRL::ComPtr<IWICColorContext> readProfile(IWICImagingFactory* wic, IWICBitmapFrameDecode* frame) {
    ComPtr<IWICColorContext> result;
    if (!wic || !frame) return result;

    UINT count = 0;
    if (SUCCEEDED(frame->GetColorContexts(0, nullptr, &count)) && count > 0) {
        // WIC fills an array of pre-created color context objects rather than allocating them.
        std::vector<IWICColorContext*> raw(count, nullptr);
        bool created = true;
        for (UINT i = 0; i < count; ++i) {
            if (FAILED(wic->CreateColorContext(&raw[i]))) {
                created = false;
                break;
            }
        }
        ComPtr<IWICColorContext> selected;
        bool alreadySrgb = false;
        UINT actual = 0;
        if (created && SUCCEEDED(frame->GetColorContexts(count, raw.data(), &actual))) {
            if (actual < count) count = actual;
            for (UINT i = 0; i < count && !selected && !alreadySrgb; ++i) {
                ComPtr<IWICColorContext> context;
                context.Attach(raw[i]);
                raw[i] = nullptr;
                WICColorContextType type = WICColorContextProfile;
                if (FAILED(context->GetType(&type)) || type != WICColorContextProfile) continue;
                std::vector<BYTE> bytes;
                if (FAILED(contextProfileBytes(context.Get(), bytes))) continue;
                IccView icc;
                if (!parseIcc(bytes, icc)) continue;
                if (!isRgbSpace(icc)) continue;  // profiles are applied to pixels already converted to RGB
                if (profileDescription(icc) == "srgb iec61966-2.1") {
                    alreadySrgb = true;
                } else {
                    selected = context;
                }
            }
        }
        for (IWICColorContext* p : raw) {
            if (p) p->Release();
        }
        if (alreadySrgb) return nullptr;
        if (selected) return selected;
    }

    uint16_t space = 0;
    if (exifColorSpace(frame, space) && space == 2) {
        ComPtr<IWICColorContext> context;
        if (SUCCEEDED(wic->CreateColorContext(&context)) && SUCCEEDED(context->InitializeFromExifColorSpace(2)))
            return context;
    }
    return result;
}

HRESULT toDisplay(IWICImagingFactory* wic, IWICBitmapSource* source, uint32_t orientation, IWICColorContext* profile,
                  Microsoft::WRL::ComPtr<IWICBitmapSource>& out) {
    out.Reset();
    if (!wic || !source) return E_INVALIDARG;
    if (orientation < 1 || orientation > 8) orientation = 1;

    WICPixelFormatGUID format{};
    HRESULT hr = source->GetPixelFormat(&format);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapSource> image = source;

    if (profile) {
        if (!IsEqualGUID(format, GUID_WICPixelFormat32bppBGRA)) {
            ComPtr<IWICFormatConverter> convert;
            hr = wic->CreateFormatConverter(&convert);
            if (FAILED(hr)) return hr;
            hr = convert->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom);
            if (FAILED(hr)) return hr;
            image = convert;
        }
        ComPtr<IWICColorContext> srgb;
        ComPtr<IWICColorTransform> transform;
        hr = wic->CreateColorContext(&srgb);
        if (SUCCEEDED(hr)) hr = srgb->InitializeFromExifColorSpace(1);
        if (SUCCEEDED(hr)) hr = wic->CreateColorTransformer(&transform);
        if (SUCCEEDED(hr))
            hr = transform->Initialize(image.Get(), profile, srgb.Get(), GUID_WICPixelFormat32bppBGRA);
        if (SUCCEEDED(hr)) {
            image = transform;
            format = GUID_WICPixelFormat32bppBGRA;
        } else {
            // Show the image untransformed rather than failing the whole load.
            image = source;
            hr = source->GetPixelFormat(&format);
            if (FAILED(hr)) return hr;
        }
    }

    if (!IsEqualGUID(format, GUID_WICPixelFormat32bppPBGRA)) {
        ComPtr<IWICFormatConverter> convert;
        hr = wic->CreateFormatConverter(&convert);
        if (FAILED(hr)) return hr;
        hr = convert->Initialize(image.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                 WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) return hr;
        image = convert;
    }

    WICBitmapTransformOptions options = WICBitmapTransformRotate0;
    switch (orientation) {
        case 2: options = WICBitmapTransformFlipHorizontal; break;
        case 3: options = WICBitmapTransformRotate180; break;
        case 4: options = WICBitmapTransformFlipVertical; break;
        // WIC applies the flip before the rotation, so the flip axes are swapped for 5 and 7.
        case 5:
            options = static_cast<WICBitmapTransformOptions>(
                WICBitmapTransformRotate90 | WICBitmapTransformFlipVertical);
            break;
        case 6: options = WICBitmapTransformRotate90; break;
        case 7:
            options = static_cast<WICBitmapTransformOptions>(
                WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
            break;
        case 8: options = WICBitmapTransformRotate270; break;
        default: break;
    }
    if (orientation != 1) {
        ComPtr<IWICBitmapFlipRotator> rotator;
        hr = wic->CreateBitmapFlipRotator(&rotator);
        if (FAILED(hr)) return hr;
        hr = rotator->Initialize(image.Get(), options);
        if (FAILED(hr)) return hr;
        image = rotator;
    }
    out = image;
    return S_OK;
}
