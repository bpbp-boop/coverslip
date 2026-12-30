#pragma once
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>

// EXIF orientation of a frame, 1 to 8. 1 when absent, invalid or already applied by the codec.
uint32_t readOrientation(IWICImagingFactory* wic, IWICBitmapDecoder* decoder, IWICBitmapFrameDecode* frame);
// The colour profile to convert from. Null when there is none or it is already sRGB.
Microsoft::WRL::ComPtr<IWICColorContext> readProfile(IWICImagingFactory* wic, IWICBitmapFrameDecode* frame);
// Wraps `source` so it yields upright sRGB pixels in 32bppPBGRA. Lazy: copies no pixels itself.
HRESULT toDisplay(IWICImagingFactory* wic, IWICBitmapSource* source, uint32_t orientation, IWICColorContext* profile,
                  Microsoft::WRL::ComPtr<IWICBitmapSource>& out);
