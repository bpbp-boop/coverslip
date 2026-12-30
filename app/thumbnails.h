#pragma once
#include <windows.h>

#include <memory>
#include <string>

// Sent to the parent when the user picks an image (wParam 1) or closes the view without picking (wParam 0).
constexpr UINT WM_THUMBNAILS_DONE = WM_APP + 2;

// A grid of a folder's images that covers its parent window. It starts nothing until it's opened.
class Thumbnails {
public:
    Thumbnails();
    ~Thumbnails();
    // `folder` ends with a backslash; `current` is the file name to select and scroll to. False if there are no images.
    bool open(HWND parent, const std::wstring& folder, const std::wstring& current);
    void close();  // stops the workers and frees everything
    bool isOpen() const;
    void resize();  // call when the parent's size changes
    std::wstring selected() const;  // full path

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
