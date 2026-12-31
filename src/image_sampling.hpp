#pragma once
#include "image_types.hpp"
#include "qr_tables.hpp"
#include <functional>
#include <limits>
#include <queue>
#include <utility>

namespace specqr::detail::image {

struct Map {
    Point tl, tr, bl;
    double span = 1;
    // The inner loop often loads both coefficients in one instruction.
    // Align the pair to keep that load from crossing a page boundary.
    alignas(16) double g = 0;
    double h = 0;
};

// Only skip identical proposals. Close projections can land on
// different sides of a pixel boundary, especially in high versions.
inline bool same_map(const Map& a, const Map& b) {
    return a.g == b.g && a.h == b.h && a.span == b.span && a.tl.x == b.tl.x && a.tl.y == b.tl.y &&
           a.tr.x == b.tr.x && a.tr.y == b.tr.y && a.bl.x == b.bl.x && a.bl.y == b.bl.y;
}

// The normalized center and the two offsets depend only on the grid
// dimension. Keep the order of operations, including both half-pixel shifts.
struct GridSamples {
    struct Axis {
        double center, low, high;
    };
    std::array<Axis, 177> axis;
    int size;
    explicit GridSamples(int n) : size(n) {
        for (int i = 0; i < n; ++i) {
            const double center = i + .5, span = n - 7;
            axis[i] = {(center - 3.5) / span, (center - .27 - 3.5) / span, (center + .27 - 3.5) / span};
        }
    }
};
struct Projector {
    const Map& m;
    Point a, b;
    explicit Projector(const Map& m)
        : m(m), a{(1 + m.g) * m.tr.x - m.tl.x, (1 + m.g) * m.tr.y - m.tl.y},
          b{(1 + m.h) * m.bl.x - m.tl.x, (1 + m.h) * m.bl.y - m.tl.y} {}
    // Keep the parenthesization of the homography. A column supplies the
    // first two terms of each sum, so a row only adds the final term.
    struct Term {
        double x, y, d;
    };
    struct Samples {
        Term center, low, high;
    };
    Term column(double u) const { return {m.tl.x + u * a.x, m.tl.y + u * a.y, 1 + m.g * u}; }
    Term row(double v) const { return {v * b.x, v * b.y, m.h * v}; }
    Samples column(const GridSamples::Axis& u) const {
        return {column(u.center), column(u.low), column(u.high)};
    }
    Samples row(const GridSamples::Axis& v) const { return {row(v.center), row(v.low), row(v.high)}; }
    static Point numerator(Term u, Term v) { return {u.x + v.x, u.y + v.y}; }
    static bool project(Term u, Term v, Point& out) {
        const double d = u.d + v.d;
        // Reject non-finite denominators as well as near-singular maps.
        if (!(d >= .15 && d <= std::numeric_limits<double>::max())) return false;
        const Point p = numerator(u, v);
        out = {p.x / d, p.y / d};
        return true;
    }
    bool project(double u, double v, Point& out) const { return project(column(u), row(v), out); }
    bool point(double x, double y, Point& out) const {
        return project((x - 3.5) / m.span, (y - 3.5) / m.span, out) && std::isfinite(out.x) &&
               std::isfinite(out.y);
    }
    static int nearest(const Raster& r, Point p) {
        // Check before converting. This rejects NaNs as well as samples
        // outside the raster, and truncation then equals floor(p + .5).
        const double x = p.x + .5, y = p.y + .5;
        if (!(x >= 0 && y >= 0 && x < r.width && y < r.height)) return -1;
        // hard_pixels bounds the index including expanded rasters.
        return r.pixels[std::uint32_t(y) * r.width + std::uint32_t(x)];
    }
    int pixel(const Raster& r, double u, double v) const {
        Point p;
        return project(u, v, p) ? nearest(r, p) : -1;
    }
    static unsigned errors(const Raster& r, const Samples& u, const Samples& v, bool expected) {
        auto wrong = [&](const Term& x, const Term& y) {
            Point p;
            return !project(x, y, p) || nearest(r, p) != expected;
        };
        return wrong(u.center, v.center) + wrong(u.low, v.center) + wrong(u.high, v.center) +
               wrong(u.center, v.low) + wrong(u.center, v.high);
    }
    unsigned errors(const Raster& r, const GridSamples::Axis& u, const GridSamples::Axis& v,
                    bool expected) const {
        return errors(r, column(u), row(v), expected);
    }
};
// A finder square and its two inward separators, viewed from its corner.
inline bool finder_bit(int x, int y) {
    return x < 7 && y < 7 && (x == 0 || x == 6 || y == 0 || y == 6 || (x >= 2 && x <= 4 && y >= 2 && y <= 4));
}
// A repeated map can face a tighter score bound. Remember the cumulative
// mismatches at each possible stopping point, not just the final score.
// Replay then charges exactly the same probes as a fresh comparison.
struct ScoreHistory {
    struct Checkpoint {
        std::uint16_t wrong, probes;
    };
    // Eight finder rows, then one check per eight timing positions.
    // Even version 40 has only 2695 probes in a full score.
    std::array<Checkpoint, 8 + (177 - 16) / 8> rows;
    int count;
    unsigned total;
    double value;
    double replay(double cutoff, Budget& budget) const {
        for (int i = 0; i < count; ++i) {
            if (rows[i].wrong >= cutoff) {
                budget.probes += rows[i].probes;
                return 1;
            }
        }
        budget.probes += total;
        return value;
    }
};
inline double score_cutoff(int n, double bound) {
    return bound * (5 * (3 * 64 + 2 * (n - 16) + (n > 21 ? 25 : 0)));
}

// A search comparison needs only a strict improvement. Stop when even
// perfect remaining probes could not beat its bound. Report the probes
// through this stopping point to the shared budget. Full scoring has no early exit.
inline double pattern_score(const Raster& r, const Map& map, const GridSamples& grid, Budget& budget,
                            double bound = 2, ScoreHistory* history = nullptr) {
    const int n = grid.size;
    const Projector projector(map);
    unsigned wrong = 0, total = 0;
    const double cutoff = score_cutoff(n, bound);
    if (history) history->count = 0;
    auto finish = [&](double value) {
        if (history) {
            history->total = total;
            history->value = value;
        }
        budget.probes += total;
        return value;
    };
    auto stop = [&]() {
        if (history)
            history->rows[history->count++] = {std::uint16_t(wrong), std::uint16_t(total)};
        return wrong >= cutoff;
    };
    auto check = [&](int x, int y, bool expected) {
        wrong += projector.errors(r, grid.axis[x], grid.axis[y], expected);
        total += 5;
    };
    // Each finder and its separators form an 8 by 8 pattern. The three
    // corners use the same 16 columns, and just two rows at each step.
    std::array<Projector::Samples, 8> left, right;
    for (int i = 0; i < 8; ++i) {
        left[i] = projector.column(grid.axis[i]);
        right[i] = projector.column(grid.axis[n - 1 - i]);
    }
    for (int y = 0; y < 8; ++y) {
        const auto top = projector.row(grid.axis[y]);
        const auto bottom = projector.row(grid.axis[n - 1 - y]);
        for (int x = 0; x < 8; ++x) {
            const bool expected = finder_bit(x, y);
            wrong += Projector::errors(r, left[x], top, expected);
            wrong += Projector::errors(r, right[x], top, expected);
            wrong += Projector::errors(r, left[x], bottom, expected);
            total += 15;
        }
        if (stop()) return finish(1);
    }
    const auto timing = projector.row(grid.axis[6]);
    for (int t = 8; t < n - 8; ++t) {
        const bool expected = (t & 1) == 0;
        wrong += Projector::errors(r, projector.column(grid.axis[t]), timing, expected);
        wrong += Projector::errors(r, left[6], projector.row(grid.axis[t]), expected);
        total += 10;
        if ((t & 7) == 7 && stop()) return finish(1);
    }
    if (n > 21)
        for (int y = -2; y <= 2; ++y)
            for (int x = -2; x <= 2; ++x)
                check(n - 7 + x, n - 7 + y, std::abs(x) == 2 || std::abs(y) == 2 || (x == 0 && y == 0));
    return finish(total ? double(wrong) / total : 1);
}
// Avoid a full homography search for unlikely triples. This is strictly
// a rejection filter; both the seeded projection and affine map get a vote.
inline bool plausible(const Raster& r, Map seeded, Budget& budget, unsigned limit) {
    std::array<double, 8> axis;
    for (int i = 0; i < 8; ++i) axis[i] = (i - 3) / seeded.span;
    auto check = [&](auto pixel) {
        unsigned errors = 0;
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                const double u = axis[x], v = axis[y];
                const bool expected = finder_bit(x, y);
                errors += pixel(u, v) != expected;
                errors += pixel(1 - u, v) != expected;
                errors += pixel(u, 1 - v) != expected;
            }
            budget.probes += 24;
            if (errors >= limit) return false;
        }
        return true;
    };
    const auto before = budget.probes;
    const Projector p(seeded);
    if (check([&](double u, double v) { return p.pixel(r, u, v); })) return true;
    if (seeded.g == 0 && seeded.h == 0) {
        // An identical second test would stop on the same row.
        budget.probes += budget.probes - before;
        return false;
    }
    // The affine denominator is exactly one for every sample.
    seeded.g = seeded.h = 0;
    const Projector flat(seeded);
    return check([&](double u, double v) {
        return Projector::nearest(r, Projector::numerator(flat.column(u), flat.row(v)));
    });
}
inline bool admissible(const Map& m) {
    return m.g >= -.65 && m.g <= 1.2 && m.h >= -.65 && m.h <= 1.2 && 1 + m.g + m.h > .3;
}
inline Map refine(const Raster& r, Map initial, const GridSamples& grid, Budget& budget, double& score) {
    // Only g and h change within one refinement. Never reuse a close
    // but distinct projection. Bounds can only tighten as the best score
    // improves, so an earlier partial comparison always suffices.
    struct Trial {
        double g, h, bound;
        ScoreHistory score;
    };
    std::array<Trial, 32> previous;
    std::size_t used = 0, next_slot = 0;
    auto evaluate = [&](const Map& m, double bound) {
        for (std::size_t i = 0; i < used; ++i) {
            const auto& t = previous[i];
            if (t.g == m.g && t.h == m.h && bound <= t.bound)
                return t.score.replay(score_cutoff(grid.size, bound), budget);
        }
        auto& t = previous[next_slot];
        t.g = m.g;
        t.h = m.h;
        t.bound = bound;
        next_slot = (next_slot + 1) % previous.size();
        if (used < previous.size()) ++used;
        return pattern_score(r, m, grid, budget, bound, &t.score);
    };
    Map best = initial;
    score = evaluate(best, 2);
    for (double step : {0.16, 0.08, 0.04, 0.02, 0.01}) {
        if (score == 0) break;
        for (int iteration = 0; iteration < 3; ++iteration) {
            Map next = best;
            double next_score = score;
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy) {
                    if ((!dx && !dy) || budget.probes >= budget.probe_max) continue;
                    Map m = best;
                    m.g += dx * step;
                    m.h += dy * step;
                    if (!admissible(m)) continue;
                    const double s = evaluate(m, next_score);
                    if (s + 1e-9 < next_score) {
                        next = m;
                        next_score = s;
                    }
                }
            if (next_score >= score) break;
            best = next;
            score = next_score;
        }
    }
    return best;
}
// Clock the horizontal and vertical timing tracks independently. High
// versions have many local minima: a small perspective error slips by an
// entire black/white cycle near the middle of the symbol. First locate the
// correct cycle, then recheck both axes together at sub-module precision.
inline Map time_tracks(const Raster& r, Map best, const GridSamples& grid, Budget& budget) {
    const int n = grid.size;
    auto adjust = [&](bool x_axis, double step, int count, bool fine) {
        unsigned lowest = ~0U;
        Map center = best;
        for (int i = 0; i <= count * 2 && budget.probes < budget.probe_max; ++i) {
            Map m = center;
            (x_axis ? m.g : m.h) += (i % 2 ? 1 : -1) * ((i + 1) / 2) * step;
            if (!admissible(m)) continue;
            const Projector p(m);
            unsigned wrong = 0;
            const auto line = grid.axis[6].center;
            for (int t = 8; t < n - 8; ++t) {
                const auto a = grid.axis[t];
                const bool expected = (t & 1) == 0;
                auto error = [&](double value) {
                    return (x_axis ? p.pixel(r, value, line) : p.pixel(r, line, value)) != expected;
                };
                wrong += error(a.center);
                if (fine) wrong += error(a.low) + error(a.high);
            }
            budget.probes += (n - 16) * (fine ? 3 : 1);
            if (wrong < lowest) {
                best = m;
                lowest = wrong;
            }
            if (!wrong) break;
        }
    };
    for (bool axis : {true, false})
        adjust(axis, 1.0 / best.span, int(.40 * best.span), false);
    for (bool axis : {true, false})
        adjust(axis, .20 / best.span, 14, true);
    return best;
}
inline double alignment_score(const Raster& r, const Map& map, const GridSamples& grid, Budget& budget,
                              double bound) {
    const int n = grid.size;
    const Projector projector(map);
    unsigned wrong = 0, total = 0;
    const auto& centers = detail::alignment_centers[(n - 21) / 4];
    int axes = 0;
    for (int c : centers)
        axes += c != 0;
    // Version 2 and up: 5 probes in each of the 25 cells, excluding the
    // three finder locations. This is an upper bound on the full cost.
    const double cutoff = bound * (125 * (axes * axes - 3));
    for (int cy : centers)
        for (int cx : centers) {
            if (!cx || !cy || (cx == 6 && (cy == 6 || cy == n - 7)) || (cy == 6 && cx == n - 7)) continue;
            for (int y = -2; y <= 2; ++y)
                for (int x = -2; x <= 2; ++x) {
                    const bool expected = std::abs(x) == 2 || std::abs(y) == 2 || (x == 0 && y == 0);
                    wrong += projector.errors(r, grid.axis[cx + x], grid.axis[cy + y], expected);
                    total += 5;
                }
            if (wrong >= cutoff) {
                budget.probes += total;
                return 1;
            }
        }
    budget.probes += total;
    return total ? double(wrong) / total : 1;
}
inline Map refine_centers(const Raster& r, Map initial, const GridSamples& grid, Budget& budget,
                          double& score) {
    // Finder scanline centers can be biased by perspective and thresholding.
    // Balance their surrounding patterns against the interior alignment marks,
    // then adjust all eight homography parameters within a small neighborhood.
    // Five scales, at most eight iterations and sixteen neighbors per scale:
    // at most 641 scores, each at most 8445 probes (version 40).
    const double module = (std::hypot(initial.tr.x - initial.tl.x, initial.tr.y - initial.tl.y) +
                           std::hypot(initial.bl.x - initial.tl.x, initial.bl.y - initial.tl.y)) /
                          (2 * initial.span);
    auto objective = [&](const Map& map, double bound) {
        const double functional = pattern_score(r, map, grid, budget, 2 * bound);
        if (functional >= 2 * bound) return 1.;
        return (functional + alignment_score(r, map, grid, budget, 2 * bound - functional)) * .5;
    };
    Map best = initial;
    score = objective(best, 2);
    for (double step : {.5, .25, .125, .0625, .03125}) {
        if (score == 0) break;
        for (int iteration = 0; iteration < 8 && budget.probes < budget.probe_max; ++iteration) {
            Map next = best;
            double next_score = score;
            for (int axis = 0; axis < 8 && budget.probes < budget.probe_max; ++axis)
                for (int sign : {-1, 1}) {
                    if (budget.probes >= budget.probe_max) break;
                    Map candidate = best;
                    double* parameter[] = {&candidate.tl.x, &candidate.tl.y, &candidate.tr.x, &candidate.tr.y,
                                           &candidate.bl.x, &candidate.bl.y, &candidate.g,    &candidate.h};
                    *parameter[axis] += sign * step * (axis < 6 ? module : .08);
                    if (!admissible(candidate) ||
                        std::hypot(candidate.tl.x - initial.tl.x, candidate.tl.y - initial.tl.y) >
                            .75 * module ||
                        std::hypot(candidate.tr.x - initial.tr.x, candidate.tr.y - initial.tr.y) >
                            .75 * module ||
                        std::hypot(candidate.bl.x - initial.bl.x, candidate.bl.y - initial.bl.y) > .75 * module)
                        continue;
                    const double candidate_score = objective(candidate, next_score);
                    if (candidate_score + 1e-9 < next_score) {
                        next = candidate;
                        next_score = candidate_score;
                    }
                }
            if (next_score >= score) break;
            best = next;
            score = next_score;
        }
    }
    return best;
}
// A centered radial distortion uses both bows together. The
// factor is zero at all three finder centers. The interior
// alignment marks constrain it on the larger QR versions.
struct Bend {
    bool horizontal;
    double along, across;
    bool lens = false;
    double shift_x = 0, shift_y = 0;
    Point offset(double u, double v) const {
        if (lens) {
            // Subtract the affine part of a cubic radial displacement.
            // The remaining terms vanish at the three finder centers.
            // A displaced optical center adds two quadratic terms.
            const double x = u * (1 - u), y = v * (1 - v);
            const double bow = along * (x + y), shear = 2 * u * v;
            return {(u - .5) * bow - shift_x * (3 * x + y) + shift_y * shear,
                    (v - .5) * bow - shift_y * (3 * y + x) + shift_x * shear};
        }
        const double t = horizontal ? u : v;
        const double bow = t * (1 - t);
        return {(u - .5) * bow * (horizontal ? along : across),
                (v - .5) * bow * (horizontal ? across : along)};
    }
};
struct Displacement {
    // Local phase needs a per-cell field. Curvature and lens distortion
    // have an analytic offset, evaluated once when sampling the cell.
    Bend bend{true, 0, 0};
    // One contiguous plane per scan direction. The second is transposed.
    std::vector<double> offsets;
    Point phase_at(int x, int y, int n) const {
        return {offsets[y * n + x], offsets[n * n + x * n + y]};
    }
    bool shifted = false;
};
// Keep the queue and buffers in the caller. One pass follows the
// neighbors of each cell, resolving whole-cell shifts in place.
using PhaseEntry = std::pair<double, int>;
inline void unwrap_phase(int n, double* raw, const std::vector<double>& strength,
                         std::vector<std::uint8_t>& state, std::priority_queue<PhaseEntry>& work) {
    // Flood out from known finder centers, visiting the most coherent
    // neighborhoods first to avoid accumulating a full-cell slip.
    std::fill(state.begin(), state.end(), 0);
    for (int seed : {3 * n + 3, 3 * n + n - 4, (n - 4) * n + 3}) {
        state[seed] = 1;
        work.push({1e6, seed});
    }
    while (!work.empty()) {
        const int u = work.top().second;
        const int k = u % n;
        work.pop();
        double sum = 0, weight = 0;
        auto visit = [&](int v) {
            if (state[v] == 0) {
                work.push({strength[v], v});
                state[v] = 1;
            } else if (state[v] == 2) {
                sum += raw[v] * (strength[v] + 1);
                weight += strength[v] + 1;
            }
        };
        if (k != 0) visit(u - 1);
        if (k + 1 < n) visit(u + 1);
        if (u >= n) visit(u - n);
        if (u + n < n * n) visit(u + n);
        const double prior = weight ? sum / weight : 0;
        const double local = strength[u] < 4 ? prior : raw[u] + std::round(prior - raw[u]);
        raw[u] = std::clamp(local, -1.5, 1.5);
        state[u] = 2;
    }
}
// Estimate a small, smooth displacement of rows and columns from observed
// edge positions, independently of the payload. A gently waving sheet need
// not be described by one homography. In rectified coordinates a transition
// should occur at an integral module boundary. Its fractional part measures
// the local grid phase; circular averaging handles offsets near +/- 0.5.
inline bool estimate_phase(const Raster& r, const Map& map, const GridSamples& grid, Budget& budget,
                           Displacement& field) {
    const int n = grid.size;
    const auto cost = std::uint64_t(16) * n * n;
    if (!budget.fits(cost)) return false;
    budget.probes += cost;
    field.offsets.resize(2 * n * n);
    const Projector p(map);
    constexpr double d = .7071067811865475;
    constexpr Point phase[] = {{1, 0}, {d, d}, {0, 1}, {-d, d}, {-1, 0}, {-d, -d}, {0, -1}, {d, -d}};
    std::vector<double> positions(8 * n);
    for (int i = 0; i < n * 8; ++i)
        positions[i] = ((i + .5) / 8 - 3.5) / map.span;
    // The local vote needs only the preceding, current and following
    // scanlines. The phase and strength maps are needed for the full flood.
    std::vector<Point> cells(3 * n);
    auto votes = [&](int line) { return cells.data() + (line % 3) * n; };
    std::vector<double> strength(n * n);
    std::vector<std::uint8_t> state(n * n);
    std::vector<PhaseEntry> entries;
    // Seed the queue storage once for both planes. It can grow normally.
    entries.reserve(128);
    std::priority_queue<PhaseEntry> work(std::less<PhaseEntry>{}, std::move(entries));
    for (bool horizontal : {true, false}) {
        auto* raw = field.offsets.data() + (horizontal ? 0 : n * n);
        auto scan = [&](int line) {
            auto* current = votes(line);
            std::fill_n(current, n, Point{});
            const double fixed = grid.axis[line].center;
            int prev = -1;
            for (int i = 0; i < n * 8; ++i) {
                const double t = positions[i];
                const int value = horizontal ? p.pixel(r, t, fixed) : p.pixel(r, fixed, t);
                if (value >= 0 && prev >= 0 && value != prev) {
                    current[i / 8].x += phase[i % 8].x;
                    current[i / 8].y += phase[i % 8].y;
                }
                prev = value;
            }
        };
        scan(0);
        for (int line = 0; line < n; ++line) {
            if (line + 1 < n) scan(line + 1);
            for (int k = 0; k < n; ++k) {
                double x = 0, y = 0;
                for (int j = std::max(0, line - 1); j <= std::min(n - 1, line + 1); ++j) {
                    const int w = (j == line ? 2 : 1);
                    const auto* row = votes(j);
                    for (int i = std::max(0, k - 3); i <= std::min(n - 1, k + 3); ++i) {
                        const auto& vote = row[i];
                        x += vote.x * w;
                        y += vote.y * w;
                    }
                }
                const double angle = std::atan2(y, x) / (2 * 3.141592653589793);
                raw[line * n + k] = angle;
                strength[line * n + k] = x * x + y * y;
            }
        }
        unwrap_phase(n, raw, strength, state, work);
        // Neighbors need unscaled values until the flood is complete.
        for (int i = 0; i < n * n; ++i)
            raw[i] /= map.span;
    }
    return true;
}
// A curved label compresses the spacing along one axis near the sides,
// while a straight generator of the cylinder stays straight. Fit a small
// cubic warp, anchored at the three finders, using fixed patterns only.
inline bool estimate_bend(const Raster& r, const Map& map, const GridSamples& grid, Budget& budget,
                          Displacement& field, bool radial) {
    const int n = grid.size;
    const Projector p(map);
    Bend best{true, 0, 0};
    double score = 1;
    auto evaluate = [&](const Bend& candidate) {
        unsigned wrong = 0, count = 0;
        auto test = [&](int x, int y, bool expected) {
            const double u = grid.axis[x].center, v = grid.axis[y].center;
            const auto d = candidate.offset(u, v);
            wrong += p.pixel(r, u + d.x, v + d.y) != expected;
            ++count;
        };
        for (int t = 8; t < n - 8; ++t) {
            test(t, 6, (t & 1) == 0);
            test(6, t, (t & 1) == 0);
        }
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                const bool expected = finder_bit(x, y);
                test(x, y, expected);
                test(n - 1 - x, y, expected);
                test(x, n - 1 - y, expected);
            }
        if (radial) {
            const auto& centers = detail::alignment_centers[(n - 21) / 4];
            for (int y : centers)
                for (int x : centers) {
                    if (!x || !y || x == 6 || y == 6) continue;
                    test(x, y, true);
                    for (int d : {-2, -1, 1, 2}) {
                        test(x + d, y, std::abs(d) == 2);
                        test(x, y + d, std::abs(d) == 2);
                    }
                }
        }
        budget.probes += count;
        if (wrong < score * count) {
            score = double(wrong) / count;
            best = candidate;
        }
    };
    if (radial) {
        for (int i = -18; i <= 18; ++i) {
            if (budget.exhausted()) return false;
            evaluate({true, i * .01, 0, true});
        }
        if (score < .15) {
            const auto center = best;
            for (int i = -5; i <= 5; ++i) {
                if (budget.exhausted()) return false;
                evaluate({true, center.along + i * .002, 0, true});
            }
        }
        // To first order the fractional difference between the finder
        // axes estimates shift_x - shift_y. The negative cosine of their
        // angle estimates shift_x + shift_y. Only consider near-square
        // projections. Fixed patterns decide which displacement to use.
        auto refine_lens = [&]() {
            const double w = std::sqrt(p.a.x * p.a.x + p.a.y * p.a.y);
            const double h = std::sqrt(p.b.x * p.b.x + p.b.y * p.b.y);
            if (!(w > 0 && h > 0)) return true;
            const double skew = -(p.a.x * p.b.x + p.a.y * p.b.y) / (w * h);
            const double stretch = 2 * (w - h) / (w + h);
            if (std::abs(skew) + std::abs(stretch) >= .1) return true;
            const double sx = (skew + stretch) * .5, sy = (skew - stretch) * .5;
            for (int i = -18; i <= 18; ++i) {
                if (budget.exhausted()) return false;
                evaluate({true, i * .01, 0, true, sx, sy});
            }
            // At most 37 coarse and 60 fine evaluations, sharing the
            // probe budget with every other projection and filter.
            for (double step : {.007, .0035, .00175, .000875, .0004375})
                for (int axis = 0; axis < 3; ++axis) {
                    const Bend center = best;
                    for (int i : {-2, -1, 1, 2}) {
                        if (budget.exhausted()) return false;
                        Bend trial = center;
                        if (axis == 0) trial.shift_x += i * step;
                        if (axis == 1) trial.shift_y += i * step;
                        if (axis == 2) trial.along += i * 3 * step;
                        evaluate(trial);
                    }
                }
            return true;
        };
        if (score > .004 && score < .375 && !refine_lens()) return false;
        if (!best.lens || std::abs(best.along) < .004) return false;
        field.shifted = best.shift_x != 0 || best.shift_y != 0;
    } else {
        for (bool axis : {true, false})
            for (int a = 1; a <= 10; ++a)
                for (int b = 0; b <= 6; ++b) {
                    if (budget.exhausted()) return false;
                    evaluate({axis, a * .075, b * .08});
                }
        if (score > .17) return false;
        for (double step : {.03, .012}) {
            const auto center = best;
            for (int i = -2; i <= 2; ++i)
                for (int j = -2; j <= 2; ++j) {
                    if (budget.exhausted()) return false;
                    evaluate({center.horizontal, center.along + i * step, center.across + j * step});
                }
        }
    }
    if (score > .095) return false;
    field.bend = best;
    return true;
}

// At close to one pixel per module a detector pixel integrates the light
// from several neighboring cells. Estimate the cell brightnesses from those
// measured intensities. This model has no access to the encoded bytes.
constexpr int subdivisions = 4;
constexpr int area_taps = subdivisions * subdivisions;
template <class Index>
inline bool integrate_samples(ImageView gray, const Map& map, int n, int scale, bool inverted,
                              std::vector<std::uint8_t>& modules) {
    constexpr int taps = area_taps;
    const int area = n * n;
    const Projector p(map);
    const std::size_t pixels = gray.width * gray.height;
    std::vector<Index> indices(area * taps);
    std::vector<float> signal(pixels), weights(pixels);
    int low = 255, high = 0;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            int first = (y * n + x) * taps;
            for (int j = 0; j < subdivisions; ++j)
                for (int i = 0; i < subdivisions; ++i) {
                    Point s;
                    if (!p.point(x + (i + .5) / subdivisions, y + (j + .5) / subdivisions, s)) return false;
                    const double u = (s.x + .5) / scale, v = (s.y + .5) / scale;
                    if (!(u >= 0 && v >= 0 && u < gray.width && v < gray.height)) return false;
                    const int k = int(v) * int(gray.width) + int(u);
                    const int value = gray.data[std::size_t(v) * gray.stride + std::size_t(u)];
                    signal[k] = float(value);
                    low = std::min(low, value);
                    high = std::max(high, value);
                    weights[k] += 1;
                    indices[first++] = static_cast<Index>(k);
                }
        }
    if (high - low < 48) return false;
    for (std::size_t k = 0; k < pixels; ++k)
        if (weights[k] > 0) {
            weights[k] = 1 / weights[k];
            signal[k] = (signal[k] - low) * 2 / (high - low) - 1;
        }
    // Project measured module intensities onto the sensor, then
    // backproject the residual. The factor 1.6 relaxes the normalized
    // least-squares iteration. No new source pixels or decoder feedback
    // are involved, and all intensities stay within the observed range.
    std::vector<float> levels(area), error(pixels);
    auto update = [&](const std::vector<float>& residual) {
        for (int j = 0; j < area; ++j) {
            float mean = 0;
            for (int t = 0; t < taps; ++t)
                mean += residual[indices[j * taps + t]];
            levels[j] = std::clamp(levels[j] + 1.6f * mean / taps, -1.f, 1.f);
        }
    };
    // All initial levels are zero, so the first residual is the signal.
    update(signal);
    for (int iter = 1; iter < 20; ++iter) {
        std::fill(error.begin(), error.end(), 0);
        for (int j = 0; j < area; ++j)
            for (int t = 0; t < taps; ++t)
                error[indices[j * taps + t]] += levels[j];
        for (std::size_t k = 0; k < pixels; ++k)
            error[k] = signal[k] - error[k] * weights[k];
        update(error);
    }
    modules.resize(area);
    for (int j = 0; j < area; ++j)
        modules[j] = (levels[j] < 0) != inverted;
    return true;
}

inline bool integrate(ImageView gray, const Map& map, int n, int scale, bool inverted,
                      std::vector<std::uint8_t>& modules) {
    // Indices refer to the compact sensor buffers, independent of the
    // input row stride. The largest valid index is the pixel count minus one.
    if (gray.width * gray.height <= 65536)
        return integrate_samples<std::uint16_t>(gray, map, n, scale, inverted, modules);
    return integrate_samples<std::uint32_t>(gray, map, n, scale, inverted, modules);
}

inline Map square_fit(const Map& m) {
    // Least-squares similarity through the three measured centers.
    const double x = (m.tl.x + m.tr.x + m.bl.x) / 3, y = (m.tl.y + m.tr.y + m.bl.y) / 3;
    const double u = (m.tr.x - x + m.bl.y - y) * .75, v = (m.tr.y - y - m.bl.x + x) * .75;
    const Point a{x - (u - v) / 3, y - (u + v) / 3};
    return {a, {a.x + u, a.y + v}, {a.x - v, a.y + u}, m.span};
}

// Illumination can vary substantially over one symbol. Compare the
// measured cell intensities at the scale of the lattice, rather than a
// fixed pixel radius. Never infer missing data outside the original image.
inline bool cell_contrast(ImageView gray, const Map& map, const GridSamples& grid, bool inverted, bool deblur,
                          std::vector<std::uint8_t>& modules) {
    const int n = grid.size;
    const Projector projector(map);
    // Both the rounded interpolation and the five-point mean are in [0, 255].
    std::vector<std::uint8_t> means(n * n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const auto u = grid.axis[x], v = grid.axis[y];
            if (deblur) {
                // Interpolate at the projected center. This preserves a
                // narrower footprint than the cross in a defocused image.
                Point a;
                if (!projector.project(u.center, v.center, a) ||
                    !(a.x >= 0 && a.y >= 0 && a.x + 1 < gray.width && a.y + 1 < gray.height))
                    return false;
                const auto i = std::size_t(a.x), j = std::size_t(a.y);
                const auto top = gray.data + j * gray.stride + i, bottom = top + gray.stride;
                const double dx = a.x - i, dy = a.y - j;
                const double value = (top[0] + (top[1] - top[0]) * dx) * (1 - dy) +
                                     (bottom[0] + (bottom[1] - bottom[0]) * dx) * dy;
                means[y * n + x] = std::uint8_t(value + .5);
                continue;
            }
            int sum = 0;
            auto add = [&](double s, double t) {
                Point a;
                if (!projector.project(s, t, a)) return false;
                const double xx = a.x + .5, yy = a.y + .5;
                if (!(xx >= 0 && yy >= 0 && xx < gray.width && yy < gray.height)) return false;
                sum += gray.data[std::size_t(yy) * gray.stride + std::size_t(xx)];
                return true;
            };
            if (!add(u.center, v.center) || !add(u.low, v.center) || !add(u.high, v.center) ||
                !add(u.center, v.low) || !add(u.center, v.high))
                return false;
            means[y * n + x] = (sum + 2) / 5;
        }
    modules.resize(n * n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            int lo = 255, hi = 0, sum = 0, count = 0;
            for (int j = std::max(y - 2, 0); j <= std::min(n - 1, y + 2); ++j)
                for (int i = std::max(x - 2, 0); i <= std::min(n - 1, x + 2); ++i) {
                    const int v = means[j * n + i];
                    sum += v;
                    ++count;
                    lo = std::min(lo, v);
                    hi = std::max(hi, v);
                }
            // Use the average of the local mean and midrange as the
            // threshold. Subtract half of the four-neighbour blur for
            // ordinary shading, or 1.5 times on the narrower second try.
            const auto center = means[y * n + x];
            const int around =
                (x > 0 ? means[y * n + x - 1] : center) + (y > 0 ? means[(y - 1) * n + x] : center) +
                (x + 1 < n ? means[y * n + x + 1] : center) + (y + 1 < n ? means[(y + 1) * n + x] : center);
            const int sharpened = deblur ? 20 * center - 3 * around : 12 * center - around;
            modules[y * n + x] = (sharpened * count < 2 * (lo + hi) * count + 4 * sum) != inverted;
        }
    return true;
}

enum class Sampling { center, contrast, deblur, vote, local_phase, pixel_area, curved, radial };
inline bool sample(const Raster& r, const Map& map, const GridSamples& grid, std::vector<std::uint8_t>& modules,
                   unsigned& missing, Sampling mode, const Displacement& field) {
    const int n = grid.size;
    const Projector projector(map);
    modules.resize(std::size_t(n) * n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const auto& u = grid.axis[x];
            const auto& v = grid.axis[y];
            const int i = y * n + x;
            int value;
            if (mode == Sampling::local_phase || mode == Sampling::curved || mode == Sampling::radial) {
                const Point shift = mode == Sampling::local_phase ? field.phase_at(x, y, n)
                                                                  : field.bend.offset(u.center, v.center);
                value = projector.pixel(r, u.center + shift.x, v.center + shift.y);
            } else {
                value = projector.pixel(r, u.center, v.center);
            }
            if (value < 0) {
                // A clipped corner can miss a few cells of a finder square.
                // Never substitute for a data, format, or version module.
                if (!((y < 7 && (x < 7 || x >= n - 7)) || (x < 7 && y >= n - 7)) || ++missing > 8) return false;
                value = 0;
            } else if (mode == Sampling::vote) {
                // Salt-and-pepper noise can affect a single center. Only vote
                // with all four diagonal samples present, retaining ties at center.
                const int a = projector.pixel(r, u.low, v.low), b = projector.pixel(r, u.high, v.low);
                const int c = projector.pixel(r, u.low, v.high), d = projector.pixel(r, u.high, v.high);
                if (a >= 0 && b >= 0 && c >= 0 && d >= 0) value = (value + a + b + c + d) >= 3;
            }
            modules[i] = std::uint8_t(value);
        }
    return true;
}
// A refined projection or filtered image must still exhibit the expected
// fixed geometry in the actual sampled grid. No data bits are used to fit it.
inline bool supported_layout(const std::vector<std::uint8_t>& modules, int n) {
    unsigned tl = 0, tr = 0, bl = 0, clock = 0;
    auto bit = [&](int x, int y) { return modules[y * n + x] != 0; };
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) {
            const bool expected = finder_bit(x, y);
            tl += bit(x, y) != expected;
            tr += bit(n - 1 - x, y) != expected;
            bl += bit(x, n - 1 - y) != expected;
        }
    for (int t = 8; t < n - 8; ++t) {
        const bool expected = (t & 1) == 0;
        clock += bit(t, 6) != expected;
        clock += bit(6, t) != expected;
    }
    // At least two-thirds of each corner and four-fifths of the
    // complete test pattern should be observed at the sampled centers.
    return std::max({tl, tr, bl}) <= 21 && (tl + tr + bl + clock) * 5 <= unsigned(192 + 2 * (n - 16));
}

// A scratch across two finders can spoil every central scanline. For
// an isolated symbol on a clear background the outlines still determine
// the axes. Use the extremes only as a proposal, and require evidence
// from all three actual corner patterns before calling the grid decoder.
struct Outline {
    double u0, u1, v0, v1, c, s;
    double width() const { return u1 - u0 + 1; }
    double height() const { return v1 - v0 + 1; }
    Point point(double u, double v) const { return {u * c - v * s, u * s + v * c}; }
};
inline Outline outline(const Raster& r) {
    struct Extent {
        int y, left, right;
    };
    std::vector<Extent> edges;
    edges.reserve(r.height);
    for (int y = 0; y < r.height; ++y) {
        const auto* row = r.pixels.data() + std::size_t(y) * r.width;
        int x = 0, last = r.width - 1;
        while (x < r.width && !row[x])
            ++x;
        if (x == r.width) continue;
        while (!row[last])
            --last;
        edges.push_back({y, x, last});
    }
    if (edges.size() < 16) return {};
    double best = 1e20, angle = 0;
    Outline box{};
    auto test = [&](double a) {
        Outline b{1e10, -1e10, 1e10, -1e10, std::cos(a), std::sin(a)};
        for (const auto& row : edges) {
            for (int x : {row.left, row.right}) {
                const double u = x * b.c + row.y * b.s, v = row.y * b.c - x * b.s;
                b.u0 = std::min(b.u0, u);
                b.u1 = std::max(b.u1, u);
                b.v0 = std::min(b.v0, v);
                b.v1 = std::max(b.v1, v);
            }
        }
        const double cost = b.width() + b.height();
        if (cost + 1e-7 < best) {
            best = cost;
            angle = a;
            box = b;
        }
    };
    test(0);
    for (int i = -20; i <= 20; ++i)
        test(i * .04);
    for (double step : {.008, .0016, .00032, .000064}) {
        const auto center = angle;
        for (int k = -4; k <= 4; ++k)
            test(center + k * step);
    }
    return box;
}

inline bool same_position(const Corners& corners, const Map& map, int n) {
    Point center;
    if (!Projector(map).point(n / 2.0, n / 2.0, center)) return false;
    const Point a = corners[0], b = corners[1], c = corners[2], d = corners[3];
    const double denominator = (c.x - a.x) * (d.y - b.y) - (c.y - a.y) * (d.x - b.x);
    if (std::abs(denominator) < 1e-9) return false;
    const double t = ((b.x - a.x) * (d.y - b.y) - (b.y - a.y) * (d.x - b.x)) / denominator;
    const Point oldcenter{a.x + t * (c.x - a.x), a.y + t * (c.y - a.y)};
    const double side = std::hypot(b.x - a.x, b.y - a.y);
    if (std::hypot(oldcenter.x - center.x, oldcenter.y - center.y) >= std::max(3.0, side * 0.22)) return false;
    // Two differently sized symbols can share a center. Never suppress
    // a geometrically distinct insert solely on the basis of its position.
    const double span = std::hypot(map.tr.x - map.tl.x, map.tr.y - map.tl.y) * n / map.span;
    return span * 2 >= side && side * 2 >= span;
}

} // namespace specqr::detail::image
