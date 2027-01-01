#pragma once
#include "image_types.hpp"
#include <cstring>
#include <numeric>

namespace specqr::detail::image {

// Even the hard limit on pixels fits a 32-bit bin. Independent partial
// histograms avoid a serial increment chain on long runs of one color.
using Histogram = std::array<std::uint32_t, 256>;
inline Histogram histogram(ImageView gray) {
    Histogram a{};
    // On two-tone rows, count both values without per-pixel updates to
    // shared bins. On seeing a third value, histogram this entire row and
    // the remaining rows normally. No partially counted row is committed.
    std::size_t y = 0;
    const auto first = gray.data[0];
    auto second = first;
    for (; y < gray.height; ++y) {
        const auto* row = gray.data + y * gray.stride;
        auto occurrences = [&](std::uint8_t value) {
            unsigned count = 0;
            for (std::size_t x = 0; x < gray.width; ++x)
                count += row[x] == value;
            return count;
        };
        const unsigned count = occurrences(first);
        if (count != gray.width) {
            if (first == second)
                second = *std::find_if(row, row + gray.width, [first](auto v) { return v != first; });
            const unsigned other = occurrences(second);
            if (count + other != gray.width) break;
            a[second] += other;
        }
        a[first] += count;
    }
    if (y == gray.height) return a;
    Histogram b{}, c{}, d{};
    for (; y < gray.height; ++y) {
        const auto* row = gray.data + y * gray.stride;
        std::size_t x = 0;
        for (; x + 4 <= gray.width; x += 4) {
            ++a[row[x]];
            ++b[row[x + 1]];
            ++c[row[x + 2]];
            ++d[row[x + 3]];
        }
        for (; x < gray.width; ++x)
            ++a[row[x]];
    }
    for (std::size_t i = 0; i < a.size(); ++i)
        a[i] += b[i] + c[i] + d[i];
    return a;
}
inline unsigned otsu(const Histogram& hist, std::size_t count) {
    long double sum = 0;
    for (unsigned i = 0; i < 256; ++i)
        sum += static_cast<long double>(i) * hist[i];
    std::size_t left = 0;
    long double leftsum = 0, best = -1;
    unsigned split = 127;
    for (unsigned i = 0; i < 255; ++i) {
        left += hist[i];
        leftsum += static_cast<long double>(i) * hist[i];
        if (!left || left == count) continue;
        const long double a = leftsum / left, b = (sum - leftsum) / (count - left),
                          between = static_cast<long double>(left) * (count - left) * (a - b) * (a - b);
        if (between > best) {
            best = between;
            split = i;
        }
    }
    return split;
}
// Work on eight adjacent bytes without requiring aligned rows or SIMD.
// Each 16-bit lane has room for two input values per row, for eight rows.
constexpr std::uint64_t low_bytes = 0x00ff00ff00ff00ffULL, lane_ones = 0x0001000100010001ULL;

inline unsigned block_sum(const std::uint8_t* start, std::size_t stride) {
    std::uint64_t lanes = 0;
    for (int y = 0; y < 8; ++y) {
        std::uint64_t pixels;
        std::memcpy(&pixels, start + y * stride, sizeof pixels);
        lanes += (pixels & low_bytes) + ((pixels >> 8) & low_bytes);
    }
    // Multiplication sums all four lanes in the top 16 bits. The total
    // is at most 64 * 255, so no partial sum carries into another lane.
    return unsigned((lanes * lane_ones) >> 48);
}

// Convert eight values to (gray < cut) XOR invert. For cut in [0,256],
// adding 256 - cut sets bit 8 exactly when a value is at least cut.
// Work on alternate bytes so the carry never reaches the next lane.
inline void threshold_eight(const std::uint8_t* src, std::uint8_t* dst, int cut, bool invert) {
    const auto bias = (256 - cut) * lane_ones;
    std::uint64_t pixels;
    std::memcpy(&pixels, src, sizeof pixels);
    const auto even = (pixels & low_bytes) + bias;
    const auto odd = ((pixels >> 8) & low_bytes) + bias;
    auto bits = ((even >> 8) & lane_ones) | (odd & (lane_ones << 8));
    if (!invert) bits ^= 0x0101010101010101ULL;
    std::memcpy(dst, &bits, sizeof bits);
}

inline void global_threshold(ImageView gray, Raster& r, std::uint8_t split, bool invert) {
    const int w = r.width, h = r.height;
    auto* pixels = r.pixels.data();
    for (int y = 0; y < h; ++y) {
        const auto* row = gray.data + std::size_t(y) * gray.stride;
        auto* dst = pixels + std::size_t(y) * w;
        int x = 0;
#if defined(__wasm__) && !defined(__wasm_simd128__)
        // Scalar WebAssembly cannot vectorize this loop. Use the same
        // eight-byte comparison as the local pass for complete blocks.
        for (; x + 8 <= w; x += 8)
            threshold_eight(row + x, dst + x, split + 1, invert);
#endif
        for (; x < w; ++x)
            dst[x] = (row[x] <= split) != invert;
    }
}
inline bool local_threshold(ImageView gray, Raster& r, int split, int first_light, bool invert) {
    // Start from the global raster of this polarity.
    const int w = r.width, h = r.height;
    constexpr int block = 8;
    const int tw = (w + block - 1) / block, th = (h + block - 1) / block;
    // A window is at most 1032 by 1032 even at hard_pixels. Unsigned
    // prefix sums may wrap, but their rectangle difference is exact.
    const int radius = std::max(3, std::min(w, h) / (16 * block));
    // Only the prefix rows spanning the current window are live. Keep
    // one more than its height so both endpoints are always distinct.
    const int rows = std::min(th + 1, 2 * radius + 2);
    std::vector<std::uint32_t> sums(std::size_t(tw + 1) * rows, 0);
    auto prefix = [&](int y) { return sums.data() + std::size_t(y % rows) * (tw + 1); };
    auto append = [&](int ty) {
        const auto* above = prefix(ty);
        auto* current = prefix(ty + 1);
        std::uint32_t running = 0;
        for (int tx = 0; tx < tw; ++tx) {
            unsigned sum = 0;
            const int x = tx * block, y = ty * block;
            if (x + block <= w && y + block <= h) {
                sum = block_sum(gray.data + std::size_t(y) * gray.stride + x, gray.stride);
            } else {
                for (int i = y; i < std::min(h, y + block); ++i) {
                    const auto* row = gray.data + std::size_t(i) * gray.stride;
                    sum = std::accumulate(row + x, row + std::min(w, x + block), sum);
                }
            }
            running += sum;
            current[tx + 1] = above[tx + 1] + running;
        }
    };
    bool unchanged = true;
    int ready = 0;
    for (int ty = 0; ty < th; ++ty) {
        const int y0 = std::max(0, ty - radius), y1 = std::min(th, ty + radius + 1);
        while (ready < y1)
            append(ready++);
        const auto* top = prefix(y0);
        const auto* bottom = prefix(y1);
        for (int tx = 0; tx < tw; ++tx) {
            const int x0 = std::max(0, tx - radius), x1 = std::min(tw, tx + radius + 1);
            const auto sum = (bottom[x1] - bottom[x0]) - (top[x1] - top[x0]);
            const int count = (std::min(w, x1 * block) - x0 * block) * (std::min(h, y1 * block) - y0 * block);
            const int cut = int(sum / count) - 6;
            // No input intensity lies strictly between split and first_light.
            // In that gap, gray < cut and gray <= split select the same pixels.
            if (split < cut && cut <= first_light) continue;
            unchanged = false;
            for (int y = ty * block; y < std::min(h, (ty + 1) * block); ++y) {
                const auto* row = gray.data + std::size_t(y) * gray.stride;
                auto* dst = r.pixels.data() + std::size_t(y) * w;
                const int start = tx * block;
                if (start + block <= w)
                    threshold_eight(row + start, dst + start, std::max(0, cut), invert);
                else
                    for (int x = start; x < w; ++x)
                        dst[x] = (row[x] < cut) != invert;
            }
        }
    }
    return unchanged;
}
// A rolling square window with replicated borders. Only a column of sums
// per image column is needed. The widest window here is 29 by 29.
enum class Filter { smooth, contrast, sharpen, highpass };
template <int radius, Filter mode> inline void box_threshold(ImageView gray, Raster& r, int midpoint) {
    const int w = r.width, h = r.height;
    const int area = (2 * radius + 1) * (2 * radius + 1);
    auto row = [&](int y) { return gray.data + std::size_t(std::clamp(y, 0, h - 1)) * gray.stride; };
    // Duplicate the two border sums once per row. A one-element
    // sentinel permits the unused final horizontal update.
    // A column holds at most 29 * 255. The full square still needs int.
    static_assert((2 * radius + 1) * 255 <= 65535);
    std::vector<std::uint16_t> padded(w + 2 * radius + 1, 0);
    auto* sums = padded.data() + radius;
    // Sharpening consumes the enlarged raster in place. Keep the original
    // rows until their last subtraction, including repeated top rows.
    std::vector<std::uint8_t> history;
    if constexpr (mode == Filter::sharpen) history.resize((radius + 1) * w);
    for (int y = -radius; y <= radius; ++y) {
        const auto* p = row(y);
        for (int x = 0; x < w; ++x)
            sums[x] += p[x];
    }
    for (int y = 0; y < h; ++y) {
        const auto* src = row(y);
        auto* dst = r.pixels.data() + std::size_t(y) * w;
        const auto* leaving = row(y - radius);
        if constexpr (mode == Filter::sharpen) {
            auto saved = [&](int i) { return history.data() + (i % (radius + 1)) * w; };
            std::copy_n(src, w, saved(y));
            leaving = saved(std::max(0, y - radius));
        }
        std::fill(sums - radius, sums, sums[0]);
        std::fill(sums + w, sums + w + radius, sums[w - 1]);
        auto store = [&](int x, int sum) {
            const int center = src[x] * area;
            if constexpr (mode == Filter::smooth)
                dst[x] = std::uint8_t((sum + area / 2) / area);
            else if constexpr (mode == Filter::contrast)
                dst[x] = center + area < sum;
            else if constexpr (mode == Filter::highpass)
                // The destination contains the small-window average.
                // Compare an unsharp mask with the local background
                // instead of assuming uniform lighting over the frame.
                dst[x] = 2 * center - area * dst[x] + area < sum;
            else
                dst[x] = 9 * center - 5 * sum <= 4 * area * midpoint;
        };
        auto window = [&](int x) {
            return std::accumulate(sums + x - radius, sums + x + radius + 1, 0);
        };
        // Independent short sums vectorize well on Arm. A moving sum
        // needs less arithmetic for wide windows and scalar targets.
#if defined(__ARM_NEON)
        constexpr int direct_radius = 7;
#else
        constexpr int direct_radius = 1;
#endif
        if constexpr (radius <= direct_radius) {
            for (int x = 0; x < w; ++x)
                store(x, window(x));
        } else {
            // Two independent halves shorten the serial accumulation chain.
            const int mid = w / 2;
            int left = window(0), right = window(mid);
            auto advance = [&](int x, int& sum) {
                store(x, sum);
                sum += sums[x + radius + 1] - sums[x - radius];
            };
            for (int x = 0; x < mid; ++x) {
                advance(x, left);
                advance(x + mid, right);
            }
            if (w % 2) store(w - 1, right);
        }
        if (y + 1 == h) break;
        const auto* entering = row(y + radius + 1);
        for (int x = 0; x < w; ++x)
            sums[x] += entering[x] - leaving[x];
    }
}
// For impulsive noise on a binary source, a 3 by 3 mean can erase
// a two-pixel module. Keep edges and corners with two matching neighbors.
inline void remove_impulses(ImageView image, Raster& r, int split) {
    const int w = r.width, h = r.height;
    auto row = [&](int y) { return image.data + std::size_t(std::clamp(y, 0, h - 1)) * image.stride; };
    for (int y = 0; y < h; ++y) {
        const auto *a = row(y - 1), *b = row(y), *c = row(y + 1);
        auto* dst = r.pixels.data() + std::size_t(y) * w;
        dst[0] = b[0] <= split;
        for (int x = 1; x < w - 1; ++x) {
            const int votes = (a[x] <= split) + (b[x - 1] <= split) + (b[x + 1] <= split) + (c[x] <= split);
            dst[x] = votes + (b[x] <= split) >= 3;
        }
        dst[w - 1] = b[w - 1] <= split;
    }
}
// Uniform linear motion averages a line segment. The directional derivative
// of that average is the difference of its endpoints. Its autocorrelation
// therefore has a negative peak one blur length away. Only try this model
// with strong directional evidence. Bound the estimation grid and lag search.
enum class Stretch { none, horizontal, vertical };
inline Point motion_vector(ImageView gray, const ImageResult& result, Stretch& stretch) {
    constexpr int reach = 24, border = reach + 1;
    const int w = int(gray.width), h = int(gray.height);
    if (w < 96 || h < 96) return {};
    struct Gradient {
        const std::uint8_t* center;
        int dx, dy;
    };
    // For a mixed scene the samples inside already decoded symbols
    // are excluded, including the high-contrast edges of their margins.
    const int target = result.symbols.empty() ? 8192 : 32768;
    const int step = std::max(1, int(std::ceil(std::sqrt(double(w - 2 * border) * (h - 2 * border) / target))));
    double xx = 0, xy = 0, yy = 0;
    auto row = [&](int y) { return gray.data + std::size_t(y) * gray.stride; };
    auto visit = [&](auto accept) {
        for (int y = border; y < h - border; y += step) {
            for (int x = border + (y / step) % step; x < w - border; x += step) {
                const int dx = row(y)[x + 1] - row(y)[x - 1], dy = row(y + 1)[x] - row(y - 1)[x];
                if ((dx == 0 && dy == 0) || (!result.symbols.empty() && dx * dx + dy * dy < 256)) continue;
                bool decoded = false;
                for (const auto& symbol : result.symbols)
                    if (inside_symbol(symbol.corners, {double(x), double(y)}, 1.6)) {
                        decoded = true;
                        break;
                    }
                if (decoded) continue;
                accept(row(y) + x, dx, dy);
            }
        }
    };
    // First decide whether a directional search is warranted. Most
    // backgrounds need only these three sums, not a list of gradients.
    std::size_t count = 0;
    visit([&](const std::uint8_t*, int dx, int dy) {
        xx += dx * dx;
        xy += dx * dy;
        yy += dy * dy;
        ++count;
    });
    if (count >= 64 && std::min(xx, yy) > count) {
        if (xx > 1.25 * yy) stretch = Stretch::horizontal;
        if (yy > 1.25 * xx) stretch = Stretch::vertical;
    }
    const double mean = (xx + yy) * .5, spread = std::hypot(xx - yy, 2 * xy) * .5;
    if (count < 64 || spread < mean * (result.symbols.empty() ? .4 : .25) || mean - spread < count)
        return {};
    std::vector<Gradient> samples;
    samples.reserve(count);
    visit([&](const std::uint8_t* center, int dx, int dy) { samples.push_back({center, dx, dy}); });
    // At least 96 rows already fit in the input buffer. The signed
    // displacement of at most 25 rows and one column is representable.
    const auto stride = std::ptrdiff_t(gray.stride);
    Point best;
    double score = -.30;
    // Use one traversal of the gradients for four displacements. Each
    // dot product uses integer derivatives bounded by 255 * (|dx| + |dy|).
    // Products fit in int and their sums are exact in 64 bits.
    struct Shift {
        int dx, dy;
        std::ptrdiff_t offset;
        double variance;
    };
    static constexpr std::size_t batch = 4;
    std::array<Shift, batch> shifts{};
    std::size_t used = 0;
    auto correlate = [&] {
        std::array<std::int64_t, batch> correlation{}, shifted{};
        for (const auto& s : samples) {
            for (std::size_t i = 0; i < batch; ++i) {
                const auto& d = shifts[i];
                const auto* p = s.center + d.offset;
                const int a = d.dx * s.dx + d.dy * s.dy;
                const int b = d.dx * (p[1] - p[-1]) + d.dy * (p[stride] - p[-stride]);
                correlation[i] += a * b;
                shifted[i] += b * b;
            }
        }
        // Compare only active entries, in the original order for ties.
        for (std::size_t i = 0; i < used; ++i) {
            const auto& d = shifts[i];
            const double energy = d.variance + shifted[i];
            if (energy > 0 && 2 * correlation[i] < score * energy) {
                score = 2 * correlation[i] / energy;
                best = {double(d.dx), double(d.dy)};
            }
        }
        used = 0;
    };
    for (int dx = 0; dx <= reach; ++dx)
        for (int dy = -reach; dy <= reach; ++dy) {
            const int len2 = dx * dx + dy * dy;
            if (len2 < 25 || len2 > reach * reach) continue;
            const double variance = dx * dx * xx + 2 * dx * dy * xy + dy * dy * yy;
            if (variance > (mean - .80 * spread) * len2) continue;
            shifts[used++] = {dx, dy, dy * stride + dx, variance};
            if (used == batch) correlate();
        }
    if (used) correlate(); // Unused offsets are zero or previously valid shifts.
    return best;
}
inline bool motion_threshold(ImageView gray, Raster& r, int midpoint, Point m) {
    const double length = std::max(std::abs(m.x), std::abs(m.y));
    if (!length) return false;
    // Compare endpoints on either side of the center. A tapered second
    // pair one blur length farther suppresses the neighboring ghost edges.
    struct Tap {
        int x, y;
        double u, v, weight;
        const std::uint8_t *a, *b;
    };
    int left = 0, right = r.width;
    std::array<Tap, 8> taps;
    int k = 0;
    for (double side : {-.5, .5})
        for (int ring : {1, 3})
            for (int delta : {-1, 1}) {
                const double offset = side * (ring + delta * 2 / length);
                const double x = offset * m.x, y = offset * m.y;
                const int u = int(std::floor(x)), v = int(std::floor(y));
                taps[k++] = {u, v, x - u, y - v, -delta * length * (ring == 1 ? .25 : .125), nullptr, nullptr};
                left = std::max(left, -u);
                right = std::min(right, r.width - 1 - u);
            }
    for (int y = 0; y < r.height; ++y) {
        auto row = [&](int i) { return gray.data + std::size_t(std::clamp(i, 0, r.height - 1)) * gray.stride; };
        auto* dst = r.pixels.data() + std::size_t(y) * r.width;
        const auto* source = row(y);
        for (auto& t : taps) {
            t.a = row(y + t.y);
            t.b = row(y + t.y + 1);
        }
        auto border = [&](int x) {
            double score = .45 * (source[x] - midpoint);
            for (const auto& t : taps) {
                const int i = std::clamp(x + t.x, 0, r.width - 1);
                const int j = std::clamp(x + t.x + 1, 0, r.width - 1);
                score += t.weight * ((1 - t.v) * ((1 - t.u) * t.a[i] + t.u * t.a[j]) +
                                     t.v * ((1 - t.u) * t.b[i] + t.u * t.b[j]));
            }
            dst[x] = score <= 0;
        };
        // motion_vector requires width >= 96. The largest offset is 37.
        for (int x = 0; x < left; ++x)
            border(x);
        // Apply each tap to a short strip. An integral offset on either
        // axis needs no interpolation on that axis. Keep the accumulation
        // order for each pixel, including values close to the threshold.
        constexpr int strip = 128;
        std::array<double, strip> scores;
        for (int x = left; x < right; x += strip) {
            const int n = std::min(right - x, strip);
            for (int i = 0; i < n; ++i)
                scores[i] = .45 * (source[x + i] - midpoint);
            for (const auto& t : taps) {
                const auto* a = t.a + (x + t.x);
                const auto* b = t.b + (x + t.x);
                if (t.u == 0 && t.v == 0) {
                    for (int i = 0; i < n; ++i)
                        scores[i] += t.weight * a[i];
                } else if (t.u == 0) {
                    for (int i = 0; i < n; ++i)
                        scores[i] += t.weight * ((1 - t.v) * a[i] + t.v * b[i]);
                } else if (t.v == 0) {
                    for (int i = 0; i < n; ++i)
                        scores[i] += t.weight * ((1 - t.u) * a[i] + t.u * a[i + 1]);
                } else {
                    for (int i = 0; i < n; ++i)
                        scores[i] += t.weight * ((1 - t.v) * ((1 - t.u) * a[i] + t.u * a[i + 1]) +
                                                 t.v * ((1 - t.u) * b[i] + t.u * b[i + 1]));
                }
            }
            for (int i = 0; i < n; ++i)
                dst[x + i] = scores[i] <= 0;
        }
        for (int x = right; x < r.width; ++x)
            border(x);
    }
    return true;
}
// Restore the aspect when the measured horizontal and vertical
// gradient energies are markedly different. The ordinary grid check
// still decides acceptance, with no assumptions about the encoded data.
inline void expand_axis(ImageView gray, Raster& r, int midpoint, int sx, int sy) {
    const int w = int(gray.width), h = int(gray.height);
    r.replace(sx * w, sy * h);
    for (int y = 0; y < r.height; ++y) {
        const auto* src = gray.data + std::size_t(y / sy) * gray.stride;
        auto* dst = r.pixels.data() + std::size_t(y) * r.width;
        if (sx == 2) {
            for (int x = 0; x < w; ++x) {
                dst[2 * x] = 3 * src[x] + src[std::max(0, x - 1)] <= 4 * midpoint;
                dst[2 * x + 1] = 3 * src[x] + src[std::min(w - 1, x + 1)] <= 4 * midpoint;
            }
        } else {
            const auto* other =
                gray.data + std::size_t(std::clamp(y / 2 + (y % 2 ? 1 : -1), 0, h - 1)) * gray.stride;
            for (int x = 0; x < w; ++x)
                dst[x] = 3 * src[x] + other[x] <= 4 * midpoint;
        }
    }
}
// Interpolate at the two third-pixel offsets surrounding each pixel center.
// Integer Catmull-Rom coefficients for t=1/3 are (-2,21,9,-1)/27.
inline void magnify(ImageView gray, Raster& r, int midpoint) {
    const int w = int(gray.width), h = int(gray.height);
    auto interpolate = [](int a, int b, int c, int d) {
        return std::uint8_t(std::clamp((-2 * a + 21 * b + 9 * c - d + 13) / 27, 0, 255));
    };
    r.replace(3 * w, 3 * h);
    auto& enlarged = r.pixels;
    for (int y = 0; y < h; ++y) {
        const auto* src = gray.data + std::size_t(y) * gray.stride;
        auto at = [&](int x) { return src[std::clamp(x, 0, w - 1)]; };
        auto* dst = enlarged.data() + std::size_t(3 * y + 1) * r.width;
        for (int x = 0; x < w; ++x) {
            dst[3 * x] = interpolate(at(x + 1), src[x], at(x - 1), at(x - 2));
            dst[3 * x + 1] = src[x];
            dst[3 * x + 2] = interpolate(at(x - 1), src[x], at(x + 1), at(x + 2));
        }
    }
    for (int y = 0; y < h; ++y) {
        auto row = [&](int i) {
            return enlarged.data() + std::size_t(3 * std::clamp(i, 0, h - 1) + 1) * r.width;
        };
        const auto *a = row(y - 2), *b = row(y - 1), *c = row(y), *d = row(y + 1), *e = row(y + 2);
        auto* dst = enlarged.data() + std::size_t(3 * y) * r.width;
        for (int x = 0; x < r.width; ++x) {
            dst[x] = interpolate(d[x], c[x], b[x], a[x]);
            dst[x + 2 * r.width] = interpolate(b[x], c[x], d[x], e[x]);
        }
    }
    const std::size_t width = r.width;
    box_threshold<3, Filter::sharpen>(
        {enlarged.data(), width, std::size_t(r.height), width, 1, enlarged.size()}, r, midpoint);
}

// Use a robust midpoint for a blurred image whose black and white extremes
// can be contaminated by a few outliers.
inline int robust_midpoint(const Histogram& hist, std::size_t pixels) {
    int dark = 0, light = 255;
    std::size_t low = 0, high = 0;
    while (dark < 255 && (low += hist[dark]) <= pixels / 100)
        ++dark;
    while (light > 0 && (high += hist[light]) <= pixels / 100)
        --light;
    return (dark + light) / 2;
}

} // namespace specqr::detail::image
