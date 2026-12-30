#include "files.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <userenv.h>
#include <wrl/client.h>

#include <algorithm>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

constexpr const wchar_t* kExtensions[] = {
    L"jpg",  L"jpeg", L"jpe",  L"jfif", L"png", L"gif", L"webp", L"bmp",  L"dib", L"qoi",
    L"ppm",  L"tga",  L"tif",  L"tiff", L"jxl", L"heic", L"heif", L"avif", L"ico", L"dds",
    L"dng",  L"cr2",  L"cr3",  L"nef",  L"arw", L"orf",  L"rw2",  L"raf",  L"pef", L"srw",
};

constexpr wchar_t kProgId[] = L"Coverslip.Image";
constexpr wchar_t kCapabilities[] = L"Software\\Coverslip\\Capabilities";
constexpr wchar_t kRegisteredApplications[] = L"Software\\RegisteredApplications";

struct ComScope {
    const HRESULT hr;

    ComScope() : hr(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)) {}
    ~ComScope() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

bool isImageName(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    const wchar_t* extension = name.c_str() + dot + 1;
    for (const wchar_t* known : kExtensions)
        if (CompareStringOrdinal(extension, -1, known, -1, TRUE) == CSTR_EQUAL) return true;
    return false;
}

bool explorerOrder(const std::wstring& a, const std::wstring& b) {
    return StrCmpLogicalW(a.c_str(), b.c_str()) < 0;
}

std::wstring imagePatterns() {
    std::wstring patterns;
    for (const wchar_t* extension : kExtensions) {
        if (!patterns.empty()) patterns += L";";
        patterns += L"*.";
        patterns += extension;
    }
    return patterns;
}

std::wstring modulePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        if (!length) return {};
        if (length < DWORD(path.size())) {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

HRESULT setString(const wchar_t* subkey, const wchar_t* name, const wchar_t* value) {
    const DWORD bytes = DWORD((wcslen(value) + 1) * sizeof(wchar_t));
    return HRESULT_FROM_WIN32(RegSetKeyValueW(HKEY_CURRENT_USER, subkey, name, REG_SZ, value, bytes));
}

}  // namespace

std::vector<std::wstring> imagesIn(const std::wstring& folder) {
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileExW((folder + L"*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch,
                                           nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (search == INVALID_HANDLE_VALUE) return names;
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && isImageName(found.cFileName))
            names.emplace_back(found.cFileName);
    } while (FindNextFileW(search, &found));
    FindClose(search);
    std::sort(names.begin(), names.end(), explorerOrder);
    return names;
}

std::wstring neighbour(const std::wstring& path, int by) {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring folder = slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
    const std::wstring current = slash == std::wstring::npos ? path : path.substr(slash + 1);
    if (current.empty()) return {};
    const std::vector<std::wstring> names = imagesIn(folder);
    if (names.empty()) return {};

    // The current file may be gone or have another extension; lower_bound still finds its place.
    const auto at = std::lower_bound(names.begin(), names.end(), current, explorerOrder);
    const auto index = at - names.begin();
    const bool present = at != names.end() && !explorerOrder(current, *at);
    const ptrdiff_t count = ptrdiff_t(names.size());
    const ptrdiff_t step = by > 0 && !present ? 0 : ptrdiff_t(by);
    const ptrdiff_t chosen = ((index + step) % count + count) % count;
    if (present && chosen == index) return {};
    return folder + names[size_t(chosen)];
}

std::wstring pickImage(HWND owner) {
    ComScope com;
    if (FAILED(com.hr)) return {};

    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.GetAddressOf()))))
        return {};
    DWORD options = 0;
    if (FAILED(dialog->GetOptions(&options))) return {};
    if (FAILED(dialog->SetOptions(options | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM))) return {};
    const std::wstring patterns = imagePatterns();
    const COMDLG_FILTERSPEC filters[] = {{L"Images", patterns.c_str()}, {L"All files", L"*.*"}};
    if (FAILED(dialog->SetFileTypes(ARRAYSIZE(filters), filters))) return {};
    if (FAILED(dialog->Show(owner))) return {};

    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.GetAddressOf()))) return {};
    PWSTR name = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) return {};
    std::wstring path = name;
    CoTaskMemFree(name);
    return path;
}

bool recycle(HWND owner, const std::wstring& path) {
    ComScope com;
    if (FAILED(com.hr)) return false;

    ComPtr<IFileOperation> operation;
    if (FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(operation.GetAddressOf()))))
        return false;
    if (FAILED(operation->SetOwnerWindow(owner))) return false;
    if (FAILED(operation->SetOperationFlags(FOFX_RECYCLEONDELETE | FOF_ALLOWUNDO | FOF_NOCONFIRMATION |
                                            FOF_WANTNUKEWARNING)))
        return false;
    ComPtr<IShellItem> item;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.GetAddressOf())))) return false;
    if (FAILED(operation->DeleteItem(item.Get(), nullptr))) return false;
    if (FAILED(operation->PerformOperations())) return false;
    BOOL aborted = FALSE;
    if (FAILED(operation->GetAnyOperationsAborted(&aborted))) return false;
    return !aborted;
}

bool replaceFile(const std::wstring& path, const std::function<bool(HANDLE)>& write) {
    // Beside the target, because only a rename on the same drive is all or nothing.
    const std::wstring draft = path + L".coverslip-" + std::to_wstring(GetCurrentProcessId()) + L".tmp";
    const HANDLE file = CreateFileW(draft.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    bool ok = write(file) && FlushFileBuffers(file);
    CloseHandle(file);
    if (ok) {
        ok = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES
                 ? MoveFileExW(draft.c_str(), path.c_str(), 0)
                 : ReplaceFileW(path.c_str(), draft.c_str(), nullptr, 0, nullptr, nullptr);
    }
    if (!ok) DeleteFileW(draft.c_str());
    return ok;
}

HRESULT registerApp() {
    ComScope com;
    const std::wstring exe = modulePath();
    if (exe.empty()) return E_FAIL;

    const std::wstring progIdKey = std::wstring(L"Software\\Classes\\") + kProgId;
    const std::wstring command = L"\"" + exe + L"\" \"%1\"";

    HRESULT hr = setString(progIdKey.c_str(), L"", L"Image");
    if (FAILED(hr)) return hr;
    // The plain picture icon of Windows, for files it has no thumbnail for.
    wchar_t system[MAX_PATH];
    const std::wstring icon = std::wstring(system, GetSystemDirectoryW(system, MAX_PATH)) + L"\\imageres.dll,-72";
    hr = setString((progIdKey + L"\\DefaultIcon").c_str(), L"", icon.c_str());
    if (FAILED(hr)) return hr;
    hr = setString((progIdKey + L"\\shell\\open\\command").c_str(), L"", command.c_str());
    if (FAILED(hr)) return hr;

    for (const wchar_t* extension : kExtensions) {
        const std::wstring key = std::wstring(L"Software\\Classes\\.") + extension + L"\\OpenWithProgids";
        const LSTATUS status = RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), kProgId, REG_NONE, nullptr, 0);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
    }

    hr = setString(kCapabilities, L"ApplicationName", L"Coverslip");
    if (FAILED(hr)) return hr;
    hr = setString(kCapabilities, L"ApplicationDescription", L"Lightweight image viewer");
    if (FAILED(hr)) return hr;
    const std::wstring associations = std::wstring(kCapabilities) + L"\\FileAssociations";
    for (const wchar_t* extension : kExtensions) {
        const std::wstring name = std::wstring(L".") + extension;
        hr = setString(associations.c_str(), name.c_str(), kProgId);
        if (FAILED(hr)) return hr;
    }
    hr = setString(kRegisteredApplications, L"Coverslip", kCapabilities);
    if (FAILED(hr)) return hr;

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return S_OK;
}

HRESULT unregisterApp() {
    ComScope com;
    HRESULT result = S_OK;

    for (const wchar_t* extension : kExtensions) {
        const std::wstring key = std::wstring(L"Software\\Classes\\.") + extension + L"\\OpenWithProgids";
        const LSTATUS status = RegDeleteKeyValueW(HKEY_CURRENT_USER, key.c_str(), kProgId);
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) result = HRESULT_FROM_WIN32(status);
    }

    const std::wstring progIdKey = std::wstring(L"Software\\Classes\\") + kProgId;
    LSTATUS status = RegDeleteTreeW(HKEY_CURRENT_USER, progIdKey.c_str());
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) result = HRESULT_FROM_WIN32(status);
    status = RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Coverslip");  // with the settings
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) result = HRESULT_FROM_WIN32(status);
    status = RegDeleteKeyValueW(HKEY_CURRENT_USER, kRegisteredApplications, L"Coverslip");
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) result = HRESULT_FROM_WIN32(status);

    DeleteAppContainerProfile(L"coverslip.decoder");
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return result;
}
