#pragma once
#include <windows.h>
#include <wincodec.h>

#include <cstddef>
#include <cstdint>

// Writes a JPEG turned by an EXIF orientation (2 to 8) into `file`, an empty file open for writing, without decoding
// and recompressing the picture. S_FALSE, with nothing written, if this JPEG can't be turned without any loss.
HRESULT turnJpegLosslessly(IWICImagingFactory* wic, const uint8_t* bytes, size_t size, uint32_t orientation,
                           HANDLE file);
