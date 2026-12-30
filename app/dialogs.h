#pragma once
#include <windows.h>

#include <optional>
#include <string>

#include "../shared/protocol.h"

struct SaveChoice {
    std::wstring path;
    SaveFormat format;
    uint32_t quality;  // 1 to 100, for JPEG
};

// The format a file name's extension asks for, if it's one that can be saved.
std::optional<SaveFormat> saveFormat(const std::wstring& path);
// Asks for a new size. `size` is the current one.
std::optional<SIZE> askSize(HWND owner, SIZE size);
// Asks where to save. Suggests the folder, name and format of `path`, or a PNG in Pictures if it is empty.
std::optional<SaveChoice> askSave(HWND owner, const std::wstring& path, uint32_t quality);
enum class Unsaved { Save, Discard, Cancel };
Unsaved askUnsaved(HWND owner, const std::wstring& name);
