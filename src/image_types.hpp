#pragma once
#include "specqr/reader.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace specqr::detail::image {

// These ceilings keep a caller-provided Limits object from disabling the
// implementation's allocation/work bounds. No image or codec state is global.
constexpr std::size_t hard_pixels = 64u * 1024u * 1024u, hard_dimension = 32768;
constexpr std::size_t hard_candidates = 128, hard_attempts = 16384;
struct Raster {
    int width = 0, height = 0;
    std::vector<std::uint8_t> pixels;
    // Expansion overwrites every pixel from the original gray input.
    // Release the previous pass before allocating the larger raster.
    void replace(int w, int h) {
        std::vector<std::uint8_t>().swap(pixels);
        pixels.resize(std::size_t(w) * h);
        width = w;
        height = h;
    }
    bool at(int x, int y) const {
        return x >= 0 && y >= 0 && x < width && y < height && pixels[std::size_t(y) * width + x] != 0;
    }
};
struct Finder {
    double x = 0, y = 0, module = 0;
    unsigned hits = 0, support = 0;
    int last = 0;
};

struct Budget {
    std::size_t attempts = 0, maximum;
    std::uint64_t probes = 0, probe_max;
    bool clipped = false;
    explicit Budget(std::size_t limit)
        : maximum(std::min(limit, hard_attempts)),
          probe_max(std::min<std::uint64_t>(256000000, 4000000 + std::uint64_t(maximum) * 65536)) {}
    bool exhausted() {
        if (attempts < maximum && probes < probe_max) return false;
        clipped = true;
        return true;
    }
    // Larger batches (phase estimation and multisampling) must
    // fit in full. Never subtract after an ordinary probe crossed the cap.
    bool fits(std::uint64_t count) {
        if (!exhausted() && count <= probe_max - probes) return true;
        clipped = true;
        return false;
    }
};

using Corners = std::array<Point, 4>;
inline bool inside_symbol(const Corners& corners, Finder point, double scale = 1) {
    if (scale != 1) {
        Point c{};
        for (const auto p : corners) {
            c.x += p.x * .25;
            c.y += p.y * .25;
        }
        point.x = c.x + (point.x - c.x) / scale;
        point.y = c.y + (point.y - c.y) / scale;
    }
    bool positive = false, negative = false;
    for (unsigned i = 0; i < 4; ++i) {
        const Point a = corners[i], b = corners[(i + 1) % 4];
        const double cross = (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x);
        positive = positive || cross > 0;
        negative = negative || cross < 0;
    }
    return !(positive && negative);
}

} // namespace specqr::detail::image
