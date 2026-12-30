// Checks edit.h against images turned and cropped pixel by pixel.
#include "../shared/edit.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

struct Image {
    uint32_t w, h;
    std::vector<uint32_t> p;
    bool operator==(const Image&) const = default;
};

Image flip(const Image& a) {
    Image b = a;
    for (uint32_t y = 0; y < a.h; ++y)
        for (uint32_t x = 0; x < a.w; ++x) b.p[y * a.w + x] = a.p[y * a.w + a.w - 1 - x];
    return b;
}

Image clockwise(const Image& a) {
    Image b{a.h, a.w, std::vector<uint32_t>(a.p.size())};
    for (uint32_t y = 0; y < a.h; ++y)
        for (uint32_t x = 0; x < a.w; ++x) b.p[x * b.w + a.h - 1 - y] = a.p[y * a.w + x];
    return b;
}

// From the EXIF definition of each value.
Image turn(Image a, uint32_t orientation) {
    constexpr int turns[] = {0, 0, 2, 2, 3, 1, 1, 3};
    if (orientation == 2 || orientation == 4 || orientation == 5 || orientation == 7) a = flip(a);
    for (int i = 0; i < turns[orientation - 1]; ++i) a = clockwise(a);
    return a;
}

Image crop(const Image& a, Region r) {
    Image b{r.w, r.h, {}};
    for (uint32_t y = 0; y < r.h; ++y)
        for (uint32_t x = 0; x < r.w; ++x) b.p.push_back(a.p[(r.y + y) * a.w + r.x + x]);
    return b;
}

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok && ++failures < 10) printf("FAIL %s\n", what);
}

}  // namespace

int main() {
    const Image original = [] {
        Image a{7, 5, {}};
        for (uint32_t i = 0; i < 35; ++i) a.p.push_back(i);
        return a;
    }();
    for (uint32_t a = 1; a <= 8; ++a)
        for (uint32_t b = 1; b <= 8; ++b)
            check(turn(turn(original, a), b) == turn(original, combineOrientations(a, b)), "combined orientation");

    srand(1);
    for (int run = 0; run < 20000; ++run) {
        Image expected = original;
        Edit e = unedited(original.w, original.h);
        for (int step = 0; step < 6; ++step) {
            if (rand() % 2) {
                const uint32_t o = 1 + rand() % 8;
                expected = turn(expected, o);
                e = turned(e, original.w, original.h, o);
            } else {
                Region r{rand() % expected.w, rand() % expected.h, 0, 0};
                r.w = 1 + rand() % (expected.w - r.x);
                r.h = 1 + rand() % (expected.h - r.y);
                expected = crop(expected, r);
                e = cropped(e, r);
            }
            check(validEdit(e, original.w, original.h), "edit stays valid");
        }
        check(e.width == expected.w && e.height == expected.h, "size");
        check(crop(turn(original, e.orientation), e.crop) == expected, "pixels");
    }

    for (int run = 0; run < 200000; ++run) {  // with resizing there's no exact answer, but it must stay inside
        Edit e = unedited(1 + rand() % 5000, 1 + rand() % 5000);
        const uint32_t w = e.width, h = e.height;
        for (int step = 0; step < 6; ++step) {
            if (rand() % 3 == 0) e = turned(e, w, h, 1 + rand() % 8);
            else if (rand() % 2) e = resized(e, 1 + rand() % 9000, 1 + rand() % 9000);
            else {
                Region r{rand() % e.width, rand() % e.height, 0, 0};
                r.w = 1 + rand() % (e.width - r.x);
                r.h = 1 + rand() % (e.height - r.y);
                e = cropped(e, r);
            }
            check(validEdit(e, w, h), "resized edit stays valid");
        }
    }
    puts(failures ? "edit tests FAILED" : "edit tests passed");
    return failures != 0;
}
