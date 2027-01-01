#pragma once
#include "image_types.hpp"
#include <cstring>
#include <numeric>
#include <utility>

namespace specqr::detail::image {

struct Hypothesis {
    Finder tl, tr, bl;
    double rank = 0, dimension = 0;
};

inline double distance(const Finder& a, const Finder& b) {
    return std::hypot(a.x - b.x, a.y - b.y);
}
inline double module_dimension(const Finder& a, const Finder& b, double length) {
    // A horizontal/vertical cut through a rotated finder measures a longer
    // chord than the side length. Project back onto its inferred symbol axis.
    const double dx = std::abs(a.x - b.x), dy = std::abs(a.y - b.y);
    const double orientation = std::max(dx, dy) / length;
    return length / (((a.module + b.module) * 0.5) * orientation);
}

inline bool ratio(const std::array<int, 5>& runs, double& module) {
    const int total = std::accumulate(runs.begin(), runs.end(), 0);
    if (total < 7) return false;
    module = total / 7.0;
    // A cut through a rotated square changes the outer runs most strongly.
    for (int i = 0; i < 5; ++i) {
        const double target = (i == 2 ? 3 : 1) * module;
        if (runs[i] <= 0 || std::abs(runs[i] - target) > (i == 2 ? 1.30 : 0.85) * module) return false;
    }
    return true;
}
enum class Direction { horizontal, vertical };
inline bool cross(const Raster& r, int x, int y, Direction direction, double expected, double& center,
                  double& module) {
    if (!r.at(x, y)) return false;
    const bool horizontal = direction == Direction::horizontal;
    const int position = horizontal ? x : y, extent = horizontal ? r.width : r.height;
    const int step = horizontal ? 1 : r.width;
    const auto* origin = r.pixels.data() + std::size_t(y) * r.width + x;
    // Clip both walks to the image before indexing, including the center
    // only in the backward run. A crossing may end at either image edge.
    const int cap = std::min(4096, std::max(5, int(expected * 5 + 3)));
    const int backward = std::min(cap, position + 1), forward = std::min(cap, extent - position);
    std::array<int, 5> runs{};
    int k = 0;
    while (k < backward && origin[-k * step]) {
        ++runs[2];
        ++k;
    }
    while (k < backward && !origin[-k * step]) {
        ++runs[1];
        ++k;
    }
    while (k < backward && origin[-k * step]) {
        ++runs[0];
        ++k;
    }
    int p = 1;
    while (p < forward && origin[p * step]) {
        ++runs[2];
        ++p;
    }
    while (p < forward && !origin[p * step]) {
        ++runs[3];
        ++p;
    }
    while (p < forward && origin[p * step]) {
        ++runs[4];
        ++p;
    }
    // If an image edge cuts through the white ring, allow a candidate
    // based on the opposite outer run. Do not move the measured center.
    const int right_edge = p - runs[4] - runs[3];
    if (k == position + 1 && runs[0] == 0 && runs[1] > 0) runs[0] = runs[4];
    if (p == extent - position && runs[4] == 0 && runs[3] > 0) runs[4] = runs[0];
    // Perspective can compress one of the two measured axes. Keep
    // the 1:1:3:1:1 check in both directions even at this wider aspect.
    if (!ratio(runs, module) || module < expected * 0.30 || module > expected * 3.3) return false;
    center = position + right_edge - runs[2] / 2.0 - 0.5;
    return true;
}
// The two diagonals provide independent evidence for concentric squares.
// Measure in diagonal steps. A rotated or foreshortened pattern can have a
// much shorter chord here than in the horizontal and vertical cross checks.
inline bool diagonal(const Raster& r, const Finder& f, int dx) {
    const int x = int(std::round(f.x)), y = int(std::round(f.y));
    if (!r.at(x, y)) return false;
    const int cap = std::min(4096, int(f.module * 5) + 3);
    std::array<int, 5> runs{};
    for (int sign : {-1, 1}) {
        const int sx = sign * dx;
        const int end = std::min({cap, sx < 0 ? x + 1 : r.width - x, sign < 0 ? y + 1 : r.height - y});
        const auto* row = r.pixels.data() + std::size_t(y) * r.width + x;
        const int step = sign * r.width + sx;
        int k = sign > 0;
        while (k < end && row[k * step]) {
            ++runs[2];
            ++k;
        }
        while (k < end && !row[k * step]) {
            ++runs[2 + sign];
            ++k;
        }
        while (k < end && row[k * step]) {
            ++runs[2 + 2 * sign];
            ++k;
        }
    }
    double m;
    return ratio(runs, m) && m > .30 * f.module && m < 1.5 * f.module;
}
inline void add_finder(const Raster& r, std::vector<Finder>& found, Finder f, std::size_t cap, bool& clipped) {
    for (auto& old : found) {
        const double dx = old.x - f.x, dy = old.y - f.y;
        const double small = std::min(old.module, f.module);
        const double radius = std::max(2.0, small * 1.7);
        if (std::abs(dx) < radius && std::abs(dy) < radius && std::max(old.module, f.module) < small * 2.2 &&
            std::hypot(dx, dy) < radius) {
            const double count = old.hits;
            old.x = (old.x * count + f.x) / (count + 1);
            old.y = (old.y * count + f.y) / (count + 1);
            old.module = (old.module * count + f.module) / (count + 1);
            ++old.hits;
            old.last = f.last;
            // A rotated finder may produce only half the central
            // scanlines of an upright one relative to its measured chord.
            // Small lists cannot afford to protect as many early hits.
            const double full = (cap < 12 ? 2.5 : 1.5) * old.module;
            if (old.hits >= full && old.hits < full + 1 && diagonal(r, old, 1) && diagonal(r, old, -1))
                old.support = 2;
            return;
        }
    }
    if (found.size() < cap)
        found.push_back(f);
    else {
        clipped = true;
        // Keep a rolling opportunity for evidence near the bottom of the
        // frame. Give a freshly seen center time to be confirmed on the next row.
        auto priority = [&](const Finder& p) {
            return std::make_pair(p.support, p.hits + (p.last + 1 >= f.last ? 4 : 0));
        };
        auto weakest = std::min_element(found.begin(), found.end(), [&](const Finder& a, const Finder& b) {
            return priority(a) < priority(b);
        });
        // Avoid evicting a complete finder for a single new scanline
        // if the caller's limit leaves just enough slots for one symbol.
        if (!weakest->support) *weakest = f;
    }
}
// Read 0/1 pixels in address order, one bit per column. Multiplication
// places eight distinct bits in the high byte, with no carries. Loading
// the weights like the pixels works on both little- and big-endian hosts.
inline std::uint32_t pack_eight(const std::uint8_t* p) {
    constexpr std::uint8_t weights[] = {128, 64, 32, 16, 8, 4, 2, 1};
    std::uint64_t pixels, factor;
    std::memcpy(&pixels, p, sizeof pixels);
    std::memcpy(&factor, weights, sizeof factor);
    if (factor == 0x0102040810204080ULL || factor == 0x8040201008040201ULL)
        return std::uint32_t((pixels * factor) >> 56);
    // Mixed byte order: keep the same mapping explicitly.
    std::uint32_t bits = 0;
    for (int i = 0; i < 8; ++i)
        bits |= std::uint32_t(p[i]) << i;
    return bits;
}

// Return every transition in increasing order, including the end of
// the final run. A word starts with the previous word's last color.
class RowRuns {
    const std::uint8_t* row;
    int width, next = 0;
    std::uint32_t previous, changes = 0;

    static int first(std::uint32_t bits) {
        // Called only for nonzero words. C++17 has no std::countr_zero.
#if defined(__clang__) || defined(__GNUC__)
        return __builtin_ctz(bits);
#else
        int n = 0;
        while (!(bits & 1)) {
            bits >>= 1;
            ++n;
        }
        return n;
#endif
    }

  public:
    RowRuns(const std::uint8_t* row, int width) : row(row), width(width), previous(row[0]) {}
    int next_end() {
        while (!changes && next + 32 <= width) {
            const auto* p = row + next;
            const std::uint32_t bits = pack_eight(p) | (pack_eight(p + 8) << 8) |
                                       (pack_eight(p + 16) << 16) | (pack_eight(p + 24) << 24);
            changes = bits ^ ((bits << 1) | previous);
            previous = bits >> 31;
            next += 32;
        }
        if (changes) {
            const int x = next - 32 + first(changes);
            changes &= changes - 1;
            return x;
        }
        // Read only the bytes supplied in the last, possibly short row.
        while (next < width && row[next] == previous)
            ++next;
        if (next == width) return width;
        previous = row[next];
        const int x = next;
        ++next;
        return x;
    }
};

template <class Covered>
inline void finders(const Raster& r, std::vector<Finder>& found, std::size_t cap, bool& clipped,
                    Covered already_read) {
    found.clear();
    found.reserve(cap);
    // The thresholded raster contains only 0 and 1. Search each row for
    // transitions, including a final black run at the right edge.
    for (int y = 0; y < r.height; ++y) {
        const auto* row = r.pixels.data() + std::size_t(y) * r.width;
        auto observe = [&](const std::array<int, 5>& lengths, int center_end) {
            double m = 0;
            if (ratio(lengths, m)) {
                const double cx = center_end - lengths[2] / 2.0 - 0.5;
                double cy = 0, mv = 0, refined = 0, mh = 0;
                if (cross(r, int(std::round(cx)), y, Direction::vertical, m, cy, mv) &&
                    cross(r, int(std::round(cx)), int(std::round(cy)), Direction::horizontal, m, refined,
                          mh)) {
                    const Finder f{refined, cy, (mh + mv) / 2, 1, 0, y};
                    if (!already_read(f)) add_finder(r, found, f, cap, clipped);
                }
            }
        };
        RowRuns runs(row, r.width);
        // Process a white run and a black run together. Remember the
        // two previous black runs and the separator between them.
        int left = 0, gap = 0, center = 0;
        int x = row[0] ? 0 : runs.next_end();
        int center_end = 0;
        while (true) {
            const int white = x - center_end;
            if (x == r.width) {
                // The right outer run may be clipped by the image edge.
                if (left) observe({left, gap, center, white, left}, center_end);
                break;
            }
            const int start = x;
            x = runs.next_end();
            const int right = x - start;
            // A missing left outer run is possible only at the left edge.
            if (gap) observe({left ? left : right, gap, center, white, right}, center_end);
            left = center;
            gap = white;
            center = right;
            if (x == r.width) break;
            center_end = x;
            x = runs.next_end();
        }
    }
    for (auto& f : found)
        if (f.hits >= 2) f.support = diagonal(r, f, 1) + diagonal(r, f, -1);
    found.erase(std::remove_if(found.begin(), found.end(), [](const Finder& f) { return f.hits < 2; }),
                found.end());
    std::sort(found.begin(), found.end(), [](const Finder& a, const Finder& b) { return a.hits > b.hits; });
}
struct FinderPair {
    double length, dimension, scale_penalty;
};
inline void hypotheses(const std::vector<Finder>& f, std::vector<Hypothesis>& out, bool& clipped) {
    out.clear();
    if (f.size() < 3) return;
    // Each pair participates in many triples. Store the symmetric quantities
    // once in a triangular table bounded by hard_candidates (128 finders).
    std::vector<FinderPair> pairs;
    pairs.reserve(f.size() * (f.size() - 1) / 2);
    std::array<double, hard_candidates> hit_bonus;
    for (std::size_t j = 0; j < f.size(); ++j) {
        hit_bonus[j] = std::log(1.0 + f[j].hits) * 0.55 + f[j].support * .45 + (f[j].support == 2 ? 1.5 : 0);
        for (std::size_t i = 0; i < j; ++i) {
            const double length = distance(f[i], f[j]);
            const auto scale = std::minmax(f[i].module, f[j].module);
            pairs.push_back({length, length > 0 ? module_dimension(f[i], f[j], length) : 0,
                             std::log(scale.second / scale.first)});
        }
    }
    auto pair = [&](std::size_t i, std::size_t j) -> const FinderPair& {
        return pairs[j * (j - 1) / 2 + i]; // i < j
    };
    // Three choices of corner per unordered triple. A typical single
    // symbol has just three finders and needs at most three entries.
    out.reserve(std::min<std::size_t>(256, f.size() * (f.size() - 1) * (f.size() - 2) / 2));
    // In a dense sheet of codes, triples spanning a row of unrelated
    // anchors also form near-perfect right angles. Prefer nearby corners
    // when there is independent evidence for at least four symbols.
    const bool many = std::count_if(f.begin(), f.end(), [](const Finder& p) {
                          return p.support == 2 && p.hits >= 1.8 * p.module;
                      }) >= 12;
    const auto lower_rank = [](const Hypothesis& a, const Hypothesis& b) { return a.rank < b.rank; };
    // The other terms in rank are nonnegative. Adding a third finder
    // can only increase the largest penalty and decrease the least
    // support. Do not prune before the first actual truncation: a full
    // heap alone must not set (or hide) the public work-limit flag.
    auto cannot_improve = [&](double penalty, double support) {
        return clipped && out.size() == 256 && penalty - support >= out.front().rank;
    };
    for (std::size_t i = 0; i < f.size(); ++i)
        for (std::size_t j = i + 1; j < f.size(); ++j) {
            const auto scale = std::minmax(f[i].module, f[j].module);
            if (scale.first < 0.7 || scale.second > scale.first * 2.8) continue;
            if (cannot_improve(pair(i, j).scale_penalty, std::min(hit_bonus[i], hit_bonus[j]))) continue;
            for (std::size_t k = j + 1; k < f.size(); ++k) {
                const double small = std::min(scale.first, f[k].module);
                const double large = std::max(scale.second, f[k].module);
                if (small < 0.7 || large > small * 2.8) continue;
                const Finder* set[] = {&f[i], &f[j], &f[k]};
                const FinderPair* edges[] = {&pair(i, j), &pair(j, k), &pair(i, k)};
                // Score the weakest corner. A pair of strong finders is not enough
                // to prefer a chance crossing in a dense data region.
                const double support = std::min({hit_bonus[i], hit_bonus[j], hit_bonus[k]});
                const double penalty =
                    std::max({edges[0]->scale_penalty, edges[1]->scale_penalty, edges[2]->scale_penalty});
                if (cannot_improve(penalty, support)) continue;

                for (int t = 0; t < 3; ++t) {
                    const auto& first = *edges[t];
                    const auto& second = *edges[(t + 2) % 3];
                    const double ab = first.length, ac = second.length;
                    if (std::min(ab, ac) < small * 10 || std::max(ab, ac) > std::min(ab, ac) * 2.7) continue;
                    const double dim = (first.dimension + second.dimension) * 0.5 + 7;
                    // Only a preliminary estimate: allow foreshortening error
                    // with strong independent support. Actual versions stay 1..40.
                    if (dim < 17 || dim > (support > 2.5 ? 235 : 195)) continue;
                    const Finder& a = *set[t];
                    const Finder& b = *set[(t + 1) % 3];
                    const Finder& c = *set[(t + 2) % 3];
                    const double cosine = ((b.x - a.x) * (c.x - a.x) + (b.y - a.y) * (c.y - a.y)) / (ab * ac);
                    if (std::abs(cosine) > 0.85) continue;
                    if (out.size() == 256) {
                        clipped = true;
                        // A conservative lower bound: use 2 instead of 3 and
                        // omit the nonnegative log term. Equal ranks never replace.
                        if (std::abs(cosine) * 2 + penalty - support >= out.front().rank) continue;
                    }
                    double rank = std::abs(cosine) * 3 + std::abs(std::log(ab / ac)) + penalty - support;
                    if (many) rank += .035 * (dim - 17);
                    if (out.size() == 256 && rank >= out.front().rank) continue;
                    const bool swap = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x) < 0;
                    const Hypothesis candidate{a, swap ? c : b, swap ? b : c, rank, dim};
                    if (out.size() < 256) {
                        out.push_back(candidate);
                    } else {
                        std::pop_heap(out.begin(), out.end(), lower_rank);
                        out.back() = candidate;
                    }
                    std::push_heap(out.begin(), out.end(), lower_rank);
                }
            }
        }
    std::sort(out.begin(), out.end(), [](const Hypothesis& a, const Hypothesis& b) { return a.rank < b.rank; });
}

} // namespace specqr::detail::image
