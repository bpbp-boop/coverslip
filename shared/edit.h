#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>

#include "protocol.h"

// Every edit reduces to one of these: turn the upright image, crop the result, then resize that. Because each new
// edit folds into it, the pixels are resampled once however many edits are made, and undo only keeps old values.

inline Edit unedited(uint32_t width, uint32_t height) {
    return {1, {0, 0, width, height}, width, height};
}

// The EXIF orientation that has the effect of `first` followed by `second`.
inline uint32_t combineOrientations(uint32_t first, uint32_t second) {
    // Each orientation as (flip horizontally, then turn clockwise n times).
    constexpr uint32_t flips[] = {0, 1, 0, 1, 1, 0, 1, 0}, turns[] = {0, 0, 2, 2, 3, 1, 1, 3};
    constexpr uint32_t orientation[2][4] = {{1, 6, 3, 8}, {2, 7, 4, 5}};
    const uint32_t f1 = flips[first - 1], t1 = turns[first - 1], f2 = flips[second - 1], t2 = turns[second - 1];
    // A flip reverses the direction of the turns before it.
    return orientation[f1 ^ f2][((f2 ? 4 - t1 : t1) + t2) % 4];
}

// Where `r` in a width x height image ends up when the image is given an EXIF orientation.
inline Region turnRegion(Region r, uint32_t width, uint32_t height, uint32_t orientation) {
    const uint32_t right = width - r.x - r.w, below = height - r.y - r.h;
    switch (orientation) {
        case 2: return {right, r.y, r.w, r.h};
        case 3: return {right, below, r.w, r.h};
        case 4: return {r.x, below, r.w, r.h};
        case 5: return {r.y, r.x, r.h, r.w};
        case 6: return {below, r.x, r.h, r.w};
        case 7: return {below, right, r.h, r.w};
        case 8: return {r.y, right, r.h, r.w};
        default: return r;
    }
}

// `width` x `height` is the size of the image before any edit.
inline Edit turned(const Edit& e, uint32_t width, uint32_t height, uint32_t orientation) {
    if (e.orientation >= 5) std::swap(width, height);
    Edit result = e;
    result.orientation = combineOrientations(e.orientation, orientation);
    result.crop = turnRegion(e.crop, width, height, orientation);
    if (orientation >= 5) std::swap(result.width, result.height);
    return result;
}

// `r` is in the pixels of the edited image. It must not be empty or reach outside.
inline Edit cropped(const Edit& e, Region r) {
    const auto scale = [](uint32_t at, uint32_t from, uint32_t to) {
        return uint32_t((uint64_t(at) * from + to / 2) / to);
    };
    const uint32_t left = std::min(scale(r.x, e.crop.w, e.width), e.crop.w - 1);
    const uint32_t top = std::min(scale(r.y, e.crop.h, e.height), e.crop.h - 1);
    const uint32_t right = std::max(left + 1, scale(r.x + r.w, e.crop.w, e.width));
    const uint32_t bottom = std::max(top + 1, scale(r.y + r.h, e.crop.h, e.height));
    return {e.orientation, {e.crop.x + left, e.crop.y + top, right - left, bottom - top}, r.w, r.h};
}

inline Edit resized(const Edit& e, uint32_t width, uint32_t height) {
    return {e.orientation, e.crop, width, height};
}

inline bool validEdit(const Edit& e, uint32_t width, uint32_t height) {
    if (e.orientation < 1 || e.orientation > 8) return false;
    if (e.orientation >= 5) std::swap(width, height);
    return e.crop.w && e.crop.h && e.crop.x < width && e.crop.y < height && e.crop.w <= width - e.crop.x &&
           e.crop.h <= height - e.crop.y && e.width && e.height && e.width <= kMaxEditSide && e.height <= kMaxEditSide;
}
