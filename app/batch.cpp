#include "batch.h"

#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "../shared/edit.h"
#include "decoder.h"
#include "files.h"

namespace {

constexpr const wchar_t* kInvalidName = L"The name pattern doesn't make a valid file name";
constexpr const wchar_t* kNoFreeName = L"Couldn't find a free file name";
constexpr const wchar_t* kCantMakeFolder = L"Can't create the output folder";
constexpr const wchar_t* kCantWrite = L"Can't write this file";
constexpr const wchar_t* kCantRename = L"Can't rename this file";
constexpr const wchar_t* kCantFinishRename = L"Couldn't finish renaming this file";
constexpr const wchar_t* kCantPutBack = L"Couldn't put this file back";
constexpr const wchar_t* kCancelled = L"Cancelled";
constexpr const wchar_t* kBadSize = L"The new size must be more than zero";
constexpr const wchar_t* kSizeTooLarge = L"The new size is too large";

struct CiLess {
    bool operator()(const std::wstring& a, const std::wstring& b) const {
        return CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_LESS_THAN;
    }
};

bool samePath(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_EQUAL;
}

bool sameText(const std::wstring& a, const wchar_t* b) {
    return CompareStringOrdinal(a.c_str(), int(a.size()), b, -1, TRUE) == CSTR_EQUAL;
}

std::wstring fullPath(const std::wstring& path) {
    if (path.empty()) return {};
    const DWORD length = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (!length) return path;
    std::wstring result(length, L'\0');
    const DWORD written = GetFullPathNameW(path.c_str(), length, result.data(), nullptr);
    if (!written || written >= length) return path;
    result.resize(written);
    return result;
}

bool pathExists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool pathIsDirectory(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring joinFolder(const std::wstring& folder, const std::wstring& name) {
    if (folder.empty()) return name;
    if (folder.back() == L'\\' || folder.back() == L'/') return folder + name;
    return folder + L"\\" + name;
}

std::wstring folderOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
}

void splitFileName(const std::wstring& path, std::wstring& stem, std::wstring& extension) {
    const size_t slash = path.find_last_of(L"\\/");
    const std::wstring filename = slash == std::wstring::npos ? path : path.substr(slash + 1);
    const size_t dot = filename.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        stem = filename.substr(0, dot);
        extension = filename.substr(dot);
    } else {
        stem = filename;
        extension.clear();
    }
}

std::wstring padNumber(uint64_t value, size_t width) {
    std::wstring text = std::to_wstring(value);
    if (text.size() < width) text.insert(0, width - text.size(), L'0');
    return text;
}

std::wstring fileDate(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) return {};
    FILETIME local{};
    if (!FileTimeToLocalFileTime(&info.ftLastWriteTime, &local)) return {};
    SYSTEMTIME time{};
    if (!FileTimeToSystemTime(&local, &time)) return {};
    return padNumber(time.wYear, 4) + L"-" + padNumber(time.wMonth, 2) + L"-" + padNumber(time.wDay, 2);
}

bool reservedName(const std::wstring& name) {
    const size_t dot = name.find(L'.');
    std::wstring first = dot == std::wstring::npos ? name : name.substr(0, dot);
    while (!first.empty() && first.back() == L' ') first.pop_back();
    static constexpr const wchar_t* kReserved[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};
    for (const wchar_t* reserved : kReserved)
        if (CompareStringOrdinal(first.c_str(), int(first.size()), reserved, -1, TRUE) == CSTR_EQUAL) return true;
    if (first.size() == 4 &&
        (CompareStringOrdinal(first.c_str(), 3, L"COM", -1, TRUE) == CSTR_EQUAL ||
         CompareStringOrdinal(first.c_str(), 3, L"LPT", -1, TRUE) == CSTR_EQUAL)) {
        return first[3] >= L'1' && first[3] <= L'9';
    }
    return false;
}

bool invalidCharacters(const std::wstring& name) {
    for (const wchar_t c : name) {
        if (c < 0x20 || c == 0x7f) return true;
        switch (c) {
            case L'<': case L'>': case L':': case L'"': case L'/':
            case L'\\': case L'|': case L'?': case L'*':
                return true;
        }
    }
    return false;
}

std::optional<SaveFormat> saveableFormat(const std::wstring& extension) {
    if (sameText(extension, L".jpg") || sameText(extension, L".jpeg")) return SaveFormat::Jpeg;
    if (sameText(extension, L".png")) return SaveFormat::Png;
    if (sameText(extension, L".webp")) return SaveFormat::Webp;
    if (sameText(extension, L".tif") || sameText(extension, L".tiff")) return SaveFormat::Tiff;
    if (sameText(extension, L".bmp")) return SaveFormat::Bmp;
    return std::nullopt;
}

std::wstring defaultExtension(SaveFormat format) {
    switch (format) {
        case SaveFormat::Jpeg: return L".jpg";
        case SaveFormat::Png: return L".png";
        case SaveFormat::Webp: return L".webp";
        case SaveFormat::Tiff: return L".tif";
        case SaveFormat::Bmp: return L".bmp";
    }
    return L".jpg";
}

struct TargetFormat {
    SaveFormat format;
    std::wstring extension;
};

TargetFormat targetFormat(const std::wstring& path, const BatchOptions& options) {
    std::wstring stem, extension;
    splitFileName(path, stem, extension);
    if (options.keepFormat && !extension.empty()) {
        if (const std::optional<SaveFormat> known = saveableFormat(extension)) return {*known, extension};
    }
    return {options.format, defaultExtension(options.format)};
}

const wchar_t* describe(Status status) {
    switch (status) {
        case Status::Io: return L"Can't read this file";
        case Status::Malformed: return L"This image is damaged";
        case Status::TooLarge: return L"This image is too large";
        case Status::Crashed: return L"The decoder stopped on this file";
        default: return L"This format isn't supported";
    }
}

const wchar_t* describeSave(Status status) {
    if (status == Status::Io) return kCantWrite;
    return describe(status);
}

bool ensureFolder(const std::wstring& folder) {
    if (folder.empty()) return true;
    if (pathExists(folder)) return pathIsDirectory(folder);
    const int result = SHCreateDirectoryExW(nullptr, folder.c_str(), nullptr);
    return result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS;
}

void copyModifiedTime(const std::wstring& path, const FILETIME& modified) {
    UniqueHandle file(CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() != INVALID_HANDLE_VALUE) SetFileTime(file.get(), nullptr, nullptr, &modified);
}

bool resizeTarget(const BatchOptions& options, uint32_t width, uint32_t height, uint32_t& outWidth,
                  uint32_t& outHeight, bool& edit, std::wstring& error) {
    outWidth = width;
    outHeight = height;
    edit = false;
    if (options.size == BatchSize::Keep) return true;
    if (options.amount == 0) {
        error = kBadSize;
        return false;
    }
    if (options.size == BatchSize::LongestSide) {
        const uint32_t longest = std::max(width, height);
        if (options.amount > longest && !options.enlarge) return true;
        if (options.amount == longest) return true;
        if (options.amount > kMaxEditSide) {
            error = kSizeTooLarge;
            return false;
        }
        if (width >= height) {
            outWidth = options.amount;
            outHeight = std::max(1u, uint32_t((uint64_t(height) * options.amount + longest / 2) / longest));
        } else {
            outHeight = options.amount;
            outWidth = std::max(1u, uint32_t((uint64_t(width) * options.amount + longest / 2) / longest));
        }
    } else {
        const uint64_t scaledWidth = (uint64_t(width) * options.amount + 50) / 100;
        const uint64_t scaledHeight = (uint64_t(height) * options.amount + 50) / 100;
        if (scaledWidth > kMaxEditSide || scaledHeight > kMaxEditSide) {
            error = kSizeTooLarge;
            return false;
        }
        outWidth = uint32_t(std::max<uint64_t>(1, scaledWidth));
        outHeight = uint32_t(std::max<uint64_t>(1, scaledHeight));
    }
    if (outWidth > kMaxEditSide || outHeight > kMaxEditSide) {
        error = kSizeTooLarge;
        return false;
    }
    edit = outWidth != width || outHeight != height;
    return true;
}

void convertFile(Decoder& decoder, const std::wstring& path, BatchResult& result, const BatchOptions& options,
                 std::atomic<bool>& cancel) {
    if (cancel.load()) {
        result.to.clear();
        result.error = kCancelled;
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA sourceInfo{};
    const bool haveInfo = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &sourceInfo) != 0;

    // A small box is enough: saving decodes the full picture regardless.
    const Reply opened = decoder.open(path, SIZE{1, 1});
    if (opened.status != Status::Ok) {
        result.to.clear();
        result.error = describe(opened.status);
        return;
    }
    uint32_t outWidth = opened.width, outHeight = opened.height;
    bool edit = false;
    std::wstring sizeError;
    if (!resizeTarget(options, opened.width, opened.height, outWidth, outHeight, edit, sizeError)) {
        result.to.clear();
        result.error = sizeError;
        return;
    }
    Region source{0, 0, opened.width, opened.height};
    if (edit) {
        if (cancel.load()) {
            result.to.clear();
            result.error = kCancelled;
            return;
        }
        const Reply edited = decoder.edit(resized(unedited(opened.width, opened.height), outWidth, outHeight));
        if (edited.status != Status::Ok) {
            result.to.clear();
            result.error = describe(edited.status);
            return;
        }
        source = Region{0, 0, outWidth, outHeight};
    }
    if (cancel.load()) {
        result.to.clear();
        result.error = kCancelled;
        return;
    }

    const TargetFormat format = targetFormat(path, options);
    const uint32_t quality = std::clamp(options.quality, 1u, 100u);
    Reply saved{Status::Ok};
    const bool written = replaceFile(result.to, [&](HANDLE file) {
        saved = decoder.save(file, source, format.format, quality);
        return saved.status == Status::Ok;
    });
    if (!written) {
        result.to.clear();
        result.error = saved.status == Status::Ok ? kCantWrite : describeSave(saved.status);
        return;
    }
    if (haveInfo) copyModifiedTime(result.to, sourceInfo.ftLastWriteTime);
}

bool numberedName(const std::wstring& base, const std::function<bool(const std::wstring&)>& taken,
                  std::wstring& out) {
    std::wstring stem, extension;
    splitFileName(base, stem, extension);
    for (uint32_t number = 2; number < 100000; ++number) {
        const std::wstring candidate = stem + L" (" + std::to_wstring(number) + L")" + extension;
        if (candidate.size() > 255) return false;
        if (!taken(candidate)) {
            out = candidate;
            return true;
        }
    }
    return false;
}

}  // namespace

std::wstring batchName(const std::wstring& path, const BatchOptions& options, uint32_t index) {
    std::wstring sourceStem, sourceExtension;
    splitFileName(path, sourceStem, sourceExtension);

    std::wstring base;
    std::wstring date;
    bool haveDate = false;
    const std::wstring& pattern = options.pattern;
    for (size_t at = 0; at < pattern.size();) {
        const wchar_t c = pattern[at];
        if (c == L'}') return {};
        if (c != L'{') {
            base.push_back(c);
            ++at;
            continue;
        }
        const size_t close = pattern.find(L'}', at + 1);
        if (close == std::wstring::npos) return {};
        const std::wstring token = pattern.substr(at + 1, close - at - 1);
        if (token == L"name") {
            base += sourceStem;
        } else if (token == L"n") {
            base += std::to_wstring(uint64_t(options.firstNumber) + index);
        } else if (token == L"date") {
            if (!haveDate) {
                date = fileDate(path);
                haveDate = true;
            }
            if (date.empty()) return {};
            base += date;
        } else if (token.size() >= 3 && token.compare(0, 2, L"n:") == 0) {
            const std::wstring digits = token.substr(2);
            uint64_t width = 0;
            for (const wchar_t digit : digits) {
                if (digit < L'0' || digit > L'9') return {};
                width = width * 10 + uint64_t(digit - L'0');
                if (width > 255) return {};
            }
            if (width == 0) return {};
            base += padNumber(uint64_t(options.firstNumber) + index, size_t(width));
        } else {
            return {};
        }
        at = close + 1;
    }
    if (base.empty() || base.back() == L'.' || base.back() == L' ' || reservedName(base) || invalidCharacters(base))
        return {};

    const std::wstring extension = options.renameOnly ? sourceExtension : targetFormat(path, options).extension;
    const std::wstring name = base + extension;
    if (name.size() > 255) return {};
    return name;
}

namespace {

std::vector<BatchResult> runConvert(const std::vector<std::wstring>& files, const BatchOptions& options,
                                    std::atomic<bool>& cancel, const std::function<void(size_t)>& done) {
    const size_t count = files.size();
    std::vector<BatchResult> results(count);
    for (size_t i = 0; i < count; ++i) results[i].from = files[i];

    std::set<std::wstring, CiLess> sources;
    for (const std::wstring& path : files) sources.insert(fullPath(path));
    std::set<std::wstring, CiLess> assigned;
    std::vector<size_t> work;

    for (size_t i = 0; i < count; ++i) {
        const std::wstring name = batchName(files[i], options, uint32_t(i));
        if (name.empty()) {
            results[i].error = kInvalidName;
            continue;
        }
        const auto outPath = [&](const std::wstring& fileName) { return joinFolder(options.folder, fileName); };
        const auto isSource = [&](const std::wstring& full) { return sources.find(full) != sources.end(); };
        const auto taken = [&](const std::wstring& fileName) -> bool {
            const std::wstring full = fullPath(outPath(fileName));
            return isSource(full) || assigned.find(full) != assigned.end() || pathExists(full);
        };

        std::wstring chosen = name;
        std::wstring full = fullPath(outPath(chosen));
        if (taken(chosen)) {
            const bool sourceOrRun = isSource(full) || assigned.find(full) != assigned.end();
            if (options.clash == BatchClash::Skip) {
                results[i].skipped = true;
                continue;
            }
            const bool canReplace = options.clash == BatchClash::Replace && !sourceOrRun && !pathIsDirectory(full);
            if (!canReplace) {
                std::wstring numbered;
                if (!numberedName(chosen, taken, numbered)) {
                    results[i].error = kNoFreeName;
                    continue;
                }
                chosen = numbered;
                full = fullPath(outPath(chosen));
            }
        }
        assigned.insert(full);
        results[i].to = outPath(chosen);
        work.push_back(i);
    }

    if (work.empty()) {
        if (done) done(count);
        return results;
    }
    if (!ensureFolder(options.folder)) {
        for (const size_t i : work) {
            results[i].to.clear();
            results[i].error = kCantMakeFolder;
        }
        work.clear();
        if (done) done(count);
        return results;
    }

    if (cancel.load()) {
        for (const size_t i : work) {
            results[i].to.clear();
            results[i].error = kCancelled;
        }
        if (done) done(count);
        return results;
    }

    const uint32_t cores = std::thread::hardware_concurrency();
    const size_t maxWorkers = std::max<size_t>(1, cores / 2);
    const size_t workers = std::min({maxWorkers, size_t(4), work.size()});
    const size_t prefinished = count - work.size();
    std::atomic<size_t> next{0};
    std::atomic<size_t> finished{prefinished};
    std::vector<char> processed(work.size(), 0);
    std::mutex callbackLock;

    const auto worker = [&] {
        Decoder decoder;
        for (;;) {
            if (cancel.load()) break;
            const size_t slot = next.fetch_add(1);
            if (slot >= work.size()) break;
            const size_t index = work[slot];
            convertFile(decoder, files[index], results[index], options, cancel);
            processed[slot] = 1;
            finished.fetch_add(1);
            if (done) {
                std::lock_guard lock(callbackLock);
                done(finished.load());
            }
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(workers);
    for (size_t t = 0; t < workers; ++t) threads.emplace_back(worker);
    for (std::thread& thread : threads) thread.join();

    size_t doneWork = 0;
    for (size_t slot = 0; slot < work.size(); ++slot) {
        if (processed[slot]) {
            ++doneWork;
            continue;
        }
        BatchResult& result = results[work[slot]];
        result.to.clear();
        result.error = kCancelled;
    }
    if (prefinished + doneWork < count && done) {
        finished.store(count);
        std::lock_guard lock(callbackLock);
        done(count);
    }
    return results;
}

std::vector<BatchResult> runRename(const std::vector<std::wstring>& files, const BatchOptions& options,
                                   std::atomic<bool>& cancel, const std::function<void(size_t)>& done) {
    const size_t count = files.size();
    std::vector<BatchResult> results(count);
    std::vector<std::wstring> sourceFull(count), folders(count), rawNames(count), targets(count), errors(count);
    std::vector<char> valid(count, 0), unchanged(count, 0), skipped(count, 0), prevStationary(count, 0);

    for (size_t i = 0; i < count; ++i) {
        results[i].from = files[i];
        sourceFull[i] = fullPath(files[i]);
        folders[i] = folderOf(files[i]);
        rawNames[i] = batchName(files[i], options, uint32_t(i));
        if (rawNames[i].empty()) {
            errors[i] = kInvalidName;
            prevStationary[i] = 1;
            continue;
        }
        valid[i] = 1;
        const std::wstring target = joinFolder(folders[i], rawNames[i]);
        if (fullPath(target) == sourceFull[i]) {
            unchanged[i] = 1;
            prevStationary[i] = 1;
            targets[i] = target;
        }
    }

    // Named targets can be other files in this run; assume those move until a clash keeps them put, then plan again.
    std::vector<char> stationary(count, 0);
    for (size_t pass = 0; pass <= count + 1; ++pass) {
        stationary.assign(count, 0);
        std::fill(skipped.begin(), skipped.end(), '\0');
        std::fill(errors.begin(), errors.end(), std::wstring());
        std::set<std::wstring, CiLess> assigned;
        for (size_t i = 0; i < count; ++i) {
            if (!valid[i]) {
                errors[i] = kInvalidName;
                stationary[i] = 1;
                continue;
            }
            if (unchanged[i]) {
                stationary[i] = 1;
                targets[i] = joinFolder(folders[i], rawNames[i]);
                continue;
            }
            const auto occupied = [&](const std::wstring& fileName) -> bool {
                const std::wstring full = fullPath(joinFolder(folders[i], fileName));
                if (assigned.find(full) != assigned.end()) return true;
                if (samePath(full, sourceFull[i])) return false;
                bool otherSource = false;
                for (size_t j = 0; j < count; ++j) {
                    if (j == i || !samePath(sourceFull[j], full)) continue;
                    otherSource = true;
                    const bool stays = j < i ? stationary[j] != 0 : prevStationary[j] != 0;
                    if (stays) return true;
                }
                if (otherSource) return false;
                return pathExists(full);
            };

            std::wstring chosen = rawNames[i];
            if (occupied(chosen)) {
                if (options.clash == BatchClash::Skip) {
                    skipped[i] = 1;
                    stationary[i] = 1;
                    targets[i].clear();
                    continue;
                }
                // Replace may never destroy a file outside the run, so here it numbers like Number.
                std::wstring numbered;
                std::wstring stem, extension;
                splitFileName(chosen, stem, extension);
                bool found = false;
                for (uint32_t number = 2; number < 100000; ++number) {
                    const std::wstring candidate = stem + L" (" + std::to_wstring(number) + L")" + extension;
                    if (candidate.size() > 255) break;
                    if (!occupied(candidate)) {
                        numbered = candidate;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    errors[i] = kNoFreeName;
                    stationary[i] = 1;
                    targets[i].clear();
                    continue;
                }
                chosen = numbered;
            }
            const std::wstring target = joinFolder(folders[i], chosen);
            targets[i] = target;
            assigned.insert(fullPath(target));
            stationary[i] = 0;
        }
        if (stationary == prevStationary) break;
        prevStationary = stationary;
        if (pass == count + 1) break;
    }

    for (size_t i = 0; i < count; ++i) {
        if (!valid[i] || !errors[i].empty()) {
            results[i].to.clear();
            results[i].error = errors[i];
        } else if (skipped[i]) {
            results[i].skipped = true;
            results[i].to.clear();
        } else if (unchanged[i]) {
            results[i].to = files[i];
        } else {
            results[i].to = targets[i];
        }
    }

    std::vector<size_t> ops;
    for (size_t i = 0; i < count; ++i)
        if (valid[i] && errors[i].empty() && !skipped[i] && !unchanged[i]) ops.push_back(i);

    const auto finish = [&] {
        if (!done) return;
        for (size_t i = 0; i < count; ++i) done(i + 1);
    };

    if (ops.empty()) {
        finish();
        return results;
    }
    if (cancel.load()) {
        for (const size_t i : ops) {
            results[i].to.clear();
            results[i].error = kCancelled;
        }
        finish();
        return results;
    }

    const DWORD processId = GetCurrentProcessId();
    uint32_t tempCounter = 0;
    std::set<std::wstring, CiLess> reservedTargets;
    for (const size_t i : ops) reservedTargets.insert(fullPath(targets[i]));
    const auto makeTemp = [&](const std::wstring& folder) {
        for (;;) {
            const std::wstring candidate = joinFolder(folder, L".coverslip-" + std::to_wstring(processId) + L"-" +
                                                               std::to_wstring(tempCounter++) + L".tmp");
            if (!pathExists(candidate) && reservedTargets.find(fullPath(candidate)) == reservedTargets.end())
                return candidate;
        }
    };

    std::vector<std::wstring> temps(count);
    std::vector<size_t> staged;
    staged.reserve(ops.size());
    size_t failedStage = count;
    for (const size_t i : ops) {
        const std::wstring temp = makeTemp(folders[i]);
        if (!MoveFileExW(files[i].c_str(), temp.c_str(), 0)) {
            failedStage = i;
            break;
        }
        temps[i] = temp;
        staged.push_back(i);
    }

    if (failedStage != count) {
        std::set<size_t> putBackFailed;
        for (auto it = staged.rbegin(); it != staged.rend(); ++it) {
            if (!MoveFileExW(temps[*it].c_str(), files[*it].c_str(), 0)) putBackFailed.insert(*it);
        }
        for (const size_t i : ops) {
            results[i].to.clear();
            if (i == failedStage) results[i].error = kCantRename;
            else if (putBackFailed.count(i)) results[i].error = kCantPutBack;
            else results[i].error = kCantFinishRename;
        }
        finish();
        return results;
    }

    std::vector<size_t> committed;
    committed.reserve(ops.size());
    size_t failedCommit = count;
    for (const size_t i : ops) {
        if (!MoveFileExW(temps[i].c_str(), targets[i].c_str(), 0)) {
            failedCommit = i;
            break;
        }
        committed.push_back(i);
    }

    if (failedCommit != count) {
        std::set<size_t> putBackFailed;
        for (auto it = committed.rbegin(); it != committed.rend(); ++it) {
            if (!MoveFileExW(targets[*it].c_str(), temps[*it].c_str(), 0)) putBackFailed.insert(*it);
        }
        for (const size_t i : ops) {
            if (putBackFailed.count(i)) continue;
            if (!temps[i].empty() && pathExists(temps[i])) {
                if (!MoveFileExW(temps[i].c_str(), files[i].c_str(), 0)) putBackFailed.insert(i);
            }
        }
        for (const size_t i : ops) {
            results[i].to.clear();
            if (i == failedCommit) results[i].error = kCantRename;
            else if (putBackFailed.count(i)) results[i].error = kCantPutBack;
            else results[i].error = kCantFinishRename;
        }
        finish();
        return results;
    }

    finish();
    return results;
}

}  // namespace

std::vector<BatchResult> runBatch(const std::vector<std::wstring>& files, const BatchOptions& options,
                                  std::atomic<bool>& cancel, const std::function<void(size_t)>& done) {
    if (files.empty()) return {};
    if (options.renameOnly) return runRename(files, options, cancel, done);
    return runConvert(files, options, cancel, done);
}
