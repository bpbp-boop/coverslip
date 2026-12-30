#include "loader.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>

namespace {
constexpr auto kIdle = std::chrono::seconds(2);
constexpr uint64_t kDraftPixels = 30'000'000;  // larger images show a quick draft first
}

SIZE fitSize(uint32_t width, uint32_t height, SIZE box) {
    const double scale = std::min({1.0, double(box.cx) / width, double(box.cy) / height});
    return {std::max(1L, std::lround(width * scale)), std::max(1L, std::lround(height * scale))};
}

void Loader::start() {
    thread_ = std::thread([this] { run(); });
}

void Loader::stop() {
    {
        std::lock_guard lock(mutex_);
        quit_ = true;
    }
    wake_.notify_all();
    decoder_.abandon();
    if (thread_.joinable()) thread_.join();
}

template <class Change>
void Loader::post(Change change) {
    {
        std::lock_guard lock(mutex_);
        change();
    }
    wake_.notify_all();
}

uint64_t Loader::load(std::wstring path, SIZE box) {
    uint64_t generation = 0;
    post([&] {
        jobs_ = {};
        jobs_.path = std::move(path);
        jobs_.overview = box;
        generation = ++generation_;
    });
    hurry();
    return generation;
}

uint64_t Loader::edit(const Edit& edit, SIZE box) {
    uint64_t generation = 0;
    post([&] {
        jobs_.edit = edit;
        jobs_.overview = box;
        jobs_.detail.reset();
        jobs_.nextFrame = false;
        generation = ++generation_;
    });
    return generation;
}

Status Loader::call(std::function<Status(Decoder&)> work) {
    post([&] {
        jobs_.work = std::move(work);
        workDone_.reset();
    });
    std::unique_lock lock(mutex_);
    wake_.wait(lock, [this] { return workDone_.has_value(); });
    return *workDone_;
}

void Loader::overview(SIZE size) {
    post([&] { jobs_.overview = size; });
}

void Loader::detail(Region region, SIZE size) {
    post([&] { jobs_.detail = Detail{region, size}; });
}

void Loader::nextFrame() {
    post([&] { jobs_.nextFrame = true; });
}

void Loader::run() {
    Decoder& decoder = decoder_;
    decoder.start();
    std::wstring path;
    SIZE overview{};
    std::optional<Detail> detail;
    std::optional<Edit> edit;
    uint32_t fileWidth = 0, fileHeight = 0;  // before the edit
    uint32_t width = 0, height = 0;
    bool open = false, animated = false;

    for (;;) {
        Jobs jobs;
        auto result = std::make_unique<LoaderResult>();
        {
            std::unique_lock lock(mutex_);
            auto ready = [this] { return quit_ || jobs_.any(); };
            if (open && !animated && !wake_.wait_for(lock, kIdle, ready)) {
                // Give back the pixels, and let other programs replace the file.
                lock.unlock();
                decoder.close();
                open = false;
                continue;
            }
            wake_.wait(lock, ready);
            if (quit_) return;
            jobs = std::exchange(jobs_, {});
            result->generation = generation_;
        }

        if (jobs.path) {
            path = *jobs.path;
            detail.reset();
            edit.reset();
            open = animated = false;
            fileWidth = fileHeight = 0;
        }
        if (jobs.edit) edit = jobs.edit;
        bool setEdit = jobs.edit.has_value();
        if (!open) {
            const Reply reply = decoder.open(path, jobs.overview.value_or(overview));
            result->status = reply.status;
            if (reply.status == Status::Ok) {
                open = true;
                setEdit = edit.has_value();
                // The file may have been replaced since it was last open.
                if (reply.width != fileWidth || reply.height != fileHeight) {
                    if (!jobs.path) {
                        RECT c;
                        GetClientRect(target_, &c);
                        jobs.overview = SIZE{c.right, c.bottom};
                    }
                    jobs.detail.reset();
                    edit.reset();
                    setEdit = false;
                    result->opened = true;
                    width = fileWidth = reply.width;
                    height = fileHeight = reply.height;
                }
            } else {
                result->opened = true;
            }
        }
        if (open && setEdit) {
            result->status = decoder.edit(*edit).status;
            result->edited = jobs.edit.has_value();
            if (result->status == Status::Ok) {
                width = edit->width;
                height = edit->height;
            }
        }
        if (open) {
            if (jobs.overview) overview = fitSize(width, height, *jobs.overview);
            if (jobs.detail) detail = jobs.detail;
            else if (jobs.path || jobs.edit) detail.reset();
            if (jobs.nextFrame) result->status = decoder.nextFrame().status;

            Reply reply{};
            if (result->status == Status::Ok && (jobs.overview || jobs.nextFrame)) {
                const bool draft = (result->opened || result->edited) && uint64_t(fileWidth) * fileHeight > kDraftPixels;
                if (draft) {
                    std::lock_guard lock(mutex_);
                    if (!jobs_.path && !jobs_.overview) jobs_.overview = overview;
                }
                reply = decoder.render(uint32_t(overview.cx), uint32_t(overview.cy), {0, 0, width, height}, draft,
                                       result->overview);
                result->status = reply.status;
            }
            if (result->status == Status::Ok && detail && (jobs.detail || jobs.nextFrame)) {
                reply = decoder.render(uint32_t(detail->size.cx), uint32_t(detail->size.cy), detail->region, false,
                                       result->detail);
                result->region = detail->region;
                result->status = reply.status;
            }
            if (jobs.overview || jobs.detail || jobs.nextFrame) {
                result->delayMs = reply.delayMs;
                animated = reply.delayMs != 0;
            }
            if (result->status != Status::Ok) open = animated = false;
        }
        if (jobs.work) {
            const bool replaced = result->opened && !jobs.path;  // no longer the image this was meant for
            const Status status = replaced ? Status::Io
                                  : open   ? jobs.work(decoder)
                                           : result->status;
            decoder.close();  // the work may have been saving, and the next step replacing this file
            open = animated = false;
            {
                std::lock_guard lock(mutex_);
                workDone_ = status;
            }
            wake_.notify_all();
        }
        result->width = width;
        result->height = height;
        if (PostMessageW(target_, WM_LOADER_RESULT, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
    }
}
