#pragma once
#include <windows.h>

#include <functional>
#include <string>
#include <vector>

// Names of the images in a folder, in Explorer's order. `folder` ends with a backslash.
std::vector<std::wstring> imagesIn(const std::wstring& folder);
// The image `by` places after `path` in its folder, in Explorer's name order, wrapping around. Empty if there is none.
std::wstring neighbour(const std::wstring& path, int by);
// Shows the Open dialog. Empty if cancelled.
std::wstring pickImage(HWND owner);
// Moves a file to the Recycle Bin. False if it failed or the user cancelled.
bool recycle(HWND owner, const std::wstring& path);
// Creates or replaces a file with what `write` puts in the handle it's given. If anything fails, an existing file is
// left as it was.
bool replaceFile(const std::wstring& path, const std::function<bool(HANDLE)>& write);
// Adds or removes Coverslip as an app that can open images, for the current user only.
// Removing also forgets the settings and the sandbox. The installer registers for everyone by itself.
HRESULT registerApp();
HRESULT unregisterApp();
