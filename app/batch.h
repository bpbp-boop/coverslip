#pragma once
#include <windows.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

#include "../shared/protocol.h"

enum class BatchSize { Keep, LongestSide, Percent };
enum class BatchClash { Number, Skip, Replace };  // when the output's name is taken

struct BatchOptions {
    bool renameOnly = false;      // renames the files where they are; the picture options and `folder` are unused
    std::wstring folder;          // for the results; created if missing
    std::wstring pattern = L"{name}";  // without extension: {name}, {n}, {n:3} (padded to 3 digits), {date} (of the file, 2026-12-31)
    uint32_t firstNumber = 1;
    bool keepFormat = true;       // where it can be saved, else `format`
    SaveFormat format = SaveFormat::Jpeg;
    uint32_t quality = 100;
    BatchSize size = BatchSize::Keep;
    uint32_t amount = 0;          // pixels or percent
    bool enlarge = false;         // LongestSide only: also enlarge smaller pictures
    BatchClash clash = BatchClash::Number;
};

struct BatchResult {
    std::wstring from, to;  // `to` is empty if nothing was written
    bool skipped = false;
    std::wstring error;     // for people; empty if all went well
};

// The file name, without folder, that a pattern gives. Empty if the pattern makes no valid name.
std::wstring batchName(const std::wstring& path, const BatchOptions& options, uint32_t index);
// Converts or renames, several files at once. Results keep the order of `files`. `done` is called from worker threads
// with how many files are finished. Stops early when `cancel` becomes true; files not reached have an error.
std::vector<BatchResult> runBatch(const std::vector<std::wstring>& files, const BatchOptions& options,
                                  std::atomic<bool>& cancel, const std::function<void(size_t)>& done);
