#pragma once
#include <windows.h>

#include <string>

// Puts an image on the clipboard: `pixels` is opaque top-down BGRA, width * height * 4 bytes. `png`, a whole PNG file
// with any transparency, may be empty.
bool copyImage(HWND owner, const void* pixels, uint32_t width, uint32_t height, const void* png, size_t pngBytes);
// Whether pasteImage could find something.
bool canPasteImage();
// Finds an image on the clipboard. If it's a copied file, returns its path and sets `temporary` to false. Otherwise
// writes the image to a new file in the temporary folder, sets `temporary` to true, and the caller deletes it.
// Empty if there is no image.
std::wstring pasteImage(HWND owner, bool& temporary);
