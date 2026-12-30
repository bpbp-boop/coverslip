#pragma once
#include <windows.h>

#include <string>
#include <vector>

// Shows the batch window for these files (full paths) until it's closed. True if any file was written or renamed.
bool showBatch(HWND owner, std::vector<std::wstring> files);
