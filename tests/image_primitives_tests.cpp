// Direct reference calculations for the optimized image passes. Test-only
// includes keep the public API independent of how the search is implemented.
#include "image_filters.hpp"
#include "image_finders.hpp"
#include "image_sampling.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <queue>
#include <random>
#include <vector>

namespace {
using namespace specqr::detail::image;
using Bytes = std::vector<std::uint8_t>;
unsigned checks = 0;

void check(bool ok, const char* what) {
    ++checks;
    if (!ok) {
        std::cerr << "Mismatch in " << what << '\n';
        std::exit(1);
    }
}

void runs() {
    // The input ends exactly at the last byte, including unaligned starts
    // and widths on both sides of the word boundary. No extra row padding.
    std::mt19937 random(42);
    for (int width = 1; width <= 129; ++width)
        for (int offset = 0; offset < 8; ++offset) {
            Bytes bytes(offset + width);
            auto* row = bytes.data() + offset;
            for (int k = -4; k <= width; ++k) {
                for (int i = 0; i < width; ++i) {
                    if (k == -4) row[i] = random() & 1;
                    else if (k == -3) row[i] = i & 1;
                    else if (k == -2) row[i] = (i % 7) < 3;
                    else if (k == -1) row[i] = (random() & 31) == 0;
                    else row[i] = i < k;
                }
                RowRuns scanner(row, width);
                int start = 0;
                while (start < width) {
                    int end = start + 1;
                    while (end < width && row[end] == row[start]) ++end;
                    check(scanner.next_end() == end, "row transition");
                    start = end;
                }
            }
        }
}

template<int radius, Filter mode> void window(specqr::ImageView image, int level) {
    const int w = int(image.width), h = int(image.height);
    Raster raster{w, h, Bytes(w * h)};
    auto pixel = [&](int x, int y) {
        return image.data[std::size_t(std::clamp(y, 0, h - 1)) * image.stride + std::clamp(x, 0, w - 1)];
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            raster.pixels[y * w + x] = pixel(x, y);
    // Highpass consumes a previous result. Use a deliberately different
    // value from the input at every location. Sharpen runs in place.
    if (mode == Filter::highpass)
        for (auto& v : raster.pixels) v = 255 - v;
    auto source = image;
    if (mode == Filter::sharpen) {
        source.data = raster.pixels.data();
        source.stride = image.width;
        source.data_size = raster.pixels.size();
    }
    box_threshold<radius, mode>(source, raster, level);
    constexpr int side = 2 * radius + 1, area = side * side;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int sum = 0;
            for (int j = y - radius; j <= y + radius; ++j)
                for (int i = x - radius; i <= x + radius; ++i)
                    sum += pixel(i, j);
            const int v = pixel(x, y);
            int expected;
            if (mode == Filter::smooth) expected = (sum + area / 2) / area;
            else if (mode == Filter::sharpen) expected = (9 * v - 4 * level) * area <= 5 * sum;
            else if (mode == Filter::highpass) expected = (2 * v - (255 - v) + 1) * area < sum;
            else expected = (v + 1) * area < sum;
            check(raster.pixels[y * w + x] == expected, "replicated box window");
        }
}

void thresholds() {
    std::uint8_t in[8], out[8];
    for (int i = 0; i < 256; ++i) {
        for (int j = 0; j < 8; ++j) in[j] = std::uint8_t(i + 37 * j);
        for (int cut = 0; cut <= 256; ++cut)
            for (bool invert : {false, true}) {
                threshold_eight(in, out, cut, invert);
                for (int j = 0; j < 8; ++j)
                    check(out[j] == ((in[j] < cut) != invert), "byte threshold");
            }
    }
}

void phase_planes() {
    for (int n : {21, 45, 177}) {
        std::vector<double> raw(n * n), expected(n * n), strength(n * n);
        Bytes state(n * n, 255);
        std::priority_queue<PhaseEntry> work;
        for (int pass = 0; pass < 3; ++pass) {
            // A weak plane should follow a zero prior. The two strong
            // planes cross a half-cell boundary in opposite directions
            // and are anchored at zero at every finder center.
            for (int i = 0; i < n * n; ++i) {
                const int k = pass == 1 ? i % n : i / n;
                const double ramp = std::min({k - 3, n - 4 - k, 7}) * .125;
                strength[i] = pass == 0 ? 0 : 16;
                expected[i] = pass == 0 ? 0 : pass == 1 ? ramp : -ramp;
                raw[i] = pass == 0 ? .375 : expected[i] - std::round(expected[i]);
            }
            unwrap_phase(n, raw.data(), strength, state, work);
            check(work.empty(), "phase queue reuse");
            for (int i = 0; i < n * n; ++i)
                check(state[i] == 2 && raw[i] == expected[i], "unwrapped displacement");
        }
    }
}

void repeat_scores() {
    Raster raster{317, 287, Bytes(317 * 287)};
    std::mt19937 random(141);
    for (auto& v : raster.pixels) v = random() & 1;
    for (int n = 21; n <= 177; n += 4) {
        const GridSamples grid(n);
        const Map map{{29, 24}, {291, 37}, {15, 279}, double(n - 7), .19, -.12};
        for (double bound : {2., .45, .10}) {
            Budget initial(5);
            ScoreHistory record;
            pattern_score(raster, map, grid, initial, bound, &record);
            check(record.count > 0 && record.count <= int(record.rows.size()), "score history size");
            for (int step = 0; step <= 64; ++step) {
                const double tighter = bound * step / 64;
                Budget direct(5), replay(5);
                direct.probes = replay.probes = direct.probe_max - 800;
                const double expected = pattern_score(raster, map, grid, direct, tighter);
                const double actual = record.replay(score_cutoff(n, tighter), replay);
                check(actual == expected && replay.probes == direct.probes, "score and probe accounting");
                check(replay.exhausted() == direct.exhausted(), "repeated score limit");
            }
        }
    }
}

// Sum the original, clipped rectangle directly for each 8 by 8 tile.
// Check the reuse decision separately, even if all output pixels match.
void local(specqr::ImageView image, bool invert) {
    const int w = int(image.width), h = int(image.height);
    const auto hist = histogram(image);
    const int split = int(otsu(hist, w * h));
    int first = split + 1;
    while (first < 256 && !hist[first]) ++first;
    Raster raster{w, h, Bytes(w * h)};
    global_threshold(image, raster, split, invert);
    const bool reused = local_threshold(image, raster, split, first, invert);
    const int radius = std::max(3, std::min(w, h) / 128) * 8;
    bool unchanged = true;
    for (int y = 0; y < h; y += 8)
        for (int x = 0; x < w; x += 8) {
            const int x0 = std::max(0, x - radius), x1 = std::min(w, x + 8 + radius);
            const int y0 = std::max(0, y - radius), y1 = std::min(h, y + 8 + radius);
            int sum = 0;
            for (int j = y0; j < y1; ++j)
                for (int i = x0; i < x1; ++i)
                    sum += image.data[j * image.stride + i];
            const int cut = sum / ((x1 - x0) * (y1 - y0)) - 6;
            unchanged = unchanged && split < cut && cut <= first;
            for (int j = y; j < std::min(h, y + 8); ++j)
                for (int i = x; i < std::min(w, x + 8); ++i) {
                    const bool dark = image.data[j * image.stride + i] < cut;
                    check(raster.pixels[j * w + i] == (dark != invert), "local contrast");
                }
        }
    check(reused == unchanged, "local reuse");
}

void motion() {
    // Include both sides of a strip boundary, a short final row, and
    // offsets where one or both interpolation fractions vanish.
    std::mt19937 random(901);
    for (int w : {96, 127, 128, 129, 303}) {
        constexpr int h = 97;
        const int stride = w + 5;
        Bytes gray((h - 1) * stride + w);
        for (auto& v : gray) v = random() & 255;
        const specqr::ImageView image{gray.data(), std::size_t(w), h, std::size_t(stride), 1, gray.size()};
        Raster r{w, h, Bytes(w * h)};
        auto at = [&](int x, int y) {
            return gray[std::clamp(y, 0, h - 1) * stride + std::clamp(x, 0, w - 1)];
        };
        for (specqr::Point m : {specqr::Point{0, -12}, {0, 11}, {7, 0}, {9, -4}, {16, 17}, {24, 0}}) {
            check(motion_threshold(image, r, 128, m), "motion direction");
            const double length = std::max(std::abs(m.x), std::abs(m.y));
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    double score = .45 * (at(x, y) - 128);
                    for (double side : {-.5, .5})
                        for (int ring : {1, 3})
                            for (int sign : {-1, 1}) {
                                const double d = side * (ring + sign * 2 / length);
                                const double dx = d * m.x, dy = d * m.y;
                                const int i = int(std::floor(dx)), j = int(std::floor(dy));
                                const double u = dx - i, v = dy - j;
                                auto line = [&](int row) {
                                    return (1 - u) * at(x + i, row) + u * at(x + i + 1, row);
                                };
                                const double weight = -sign * length * (ring == 1 ? .25 : .125);
                                score += weight * ((1 - v) * line(y + j) + v * line(y + j + 1));
                            }
                    check(r.pixels[y * w + x] == (score <= 0), "motion interpolation");
                }
        }
    }
}

void area_indices() {
    // The bottom-right sample uses the very last logical index. Compare
    // both sides of the 16-bit boundary with a padded input stride.
    constexpr int n = 21, h = 256;
    for (int w : {255, 256, 257}) {
        const int stride = w + 9, x0 = w - n, y0 = h - n;
        Bytes gray((h - 1) * stride + w, 127), modules, expected(n * n);
        const specqr::ImageView image{gray.data(), std::size_t(w), h, std::size_t(stride), 1, gray.size()};
        for (int y = 0; y < n; ++y)
            for (int x = 0; x < n; ++x) {
                expected[y * n + x] = (x + y) % 2 == 0;
                gray[(y + y0) * stride + x + x0] = expected[y * n + x] ? 0 : 255;
            }
        Map m{{x0 + 3., y0 + 3.}, {x0 + 17., y0 + 3.}, {x0 + 3., y0 + 17.}, 14};
        check(integrate(image, m, n, 1, false, modules) && modules == expected, "last sensor index");
        for (auto& bit : expected) bit ^= 1;
        check(integrate(image, m, n, 1, true, modules) && modules == expected, "inverted sensor");
        m.tr.x += 1;
        check(!integrate(image, m, n, 1, false, modules), "outside sensor");
    }
}

void filters() {
    std::mt19937 random(2026);
    for (std::size_t w : {21, 31, 32, 33, 64, 81}) {
        const std::size_t h = w / 2 + 11, stride = w + 7;
        Bytes gray((h - 1) * stride + w);
        for (int level : {0, 128, 255}) {
            for (auto& v : gray) v = level == 128 ? (random() & 255) : level;
            const specqr::ImageView view{gray.data(), w, h, stride, 1, gray.size()};
            local(view, false);
            local(view, true);
            window<1, Filter::smooth>(view, level);
            window<3, Filter::smooth>(view, level);
            window<3, Filter::sharpen>(view, level);
            window<4, Filter::contrast>(view, level);
            window<7, Filter::highpass>(view, level);
            window<14, Filter::contrast>(view, level);
        }
    }
    // Many wraps of the row buffer, a larger radius and a partial last tile.
    Bytes large(517 * 521);
    for (auto& v : large) v = random() & 255;
    local({large.data(), 517, 521, 517, 1, large.size()}, true);
    for (auto& v : large) v = v & 1 ? 240 : 12;
    local({large.data(), 517, 521, 517, 1, large.size()}, false);
}
} // namespace

int main() {
    runs();
    thresholds();
    filters();
    motion();
    area_indices();
    phase_planes();
    repeat_scores();
    std::cout << "Image primitive comparisons passed (" << checks << ")\n";
}
