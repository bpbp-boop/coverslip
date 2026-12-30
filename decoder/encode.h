#pragma once
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include "../shared/protocol.h"

// Encodes `pixels` (32bppPBGRA, upright, in the colour space of `profile`, or sRGB if that is null) into `file`, an
// empty file open for writing. `original` is the frame the picture came from, or null; its metadata is kept where the
// format allows.
HRESULT encodeImage(IWICImagingFactory* wic, IWICBitmapSource* pixels, IWICColorContext* profile,
                    IWICBitmapFrameDecode* original, SaveFormat format, uint32_t quality, HANDLE file);
