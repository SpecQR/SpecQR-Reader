#include "specqr/reader.hpp"
#include "image_filters.hpp"
#include "image_finders.hpp"
#include "image_sampling.hpp"
#include "internal.hpp"
#include <limits>
#include <new>
#include <utility>

namespace specqr {
namespace {
using namespace detail::image;

static bool multiply(std::size_t a, std::size_t b, std::size_t& out) {
    if (b && a > std::numeric_limits<std::size_t>::max() / b) return false;
    out = a * b;
    return true;
}

// All projections, polarities and filters share one budget and result.
// A repeated, byte-identical local pass may reuse the candidate lists.
class Search {
    ImageView gray;
    const Raster& r;
    const Options& options;
    Budget& budget;
    const std::size_t symbol_limit, candidate_limit;
    ImageResult& result;
    std::vector<std::uint8_t> modules;
    detail::GridScratch grid_scratch;
    std::vector<Finder> found;
    // These records contain only geometry; never expose invalid bytes.
    // A rejected payload is different from an uncorrectable sample:
    // all blocks passed ECC but the parser refused the recovered data.
    std::vector<Corners> rejected;
    // Store only enough evidence to decide on extra passes, bounded by
    // the same caller limit as the current pass. Never decode from this list.
    std::vector<Finder> unresolved;
    std::array<std::vector<Finder>, 2> anchors;
    std::size_t pooled = 0, peak_candidates = 0;
    int fine_attempts = 0, bends = 0, lenses = 0, adaptive = 0, adaptive_pairs = 0;
    std::vector<Hypothesis> guesses;
    bool candidate_clipped = false, complete = false;
    bool saturated = false;
    std::size_t prior_symbols = 0;
    bool inverted = false, retry = false;
    const char* stage = "global";
    int scale_x() const { return r.width / int(gray.width); }
    int scale_y() const { return r.height / int(gray.height); }

    bool original_size() const { return r.width == int(gray.width) && r.height == int(gray.height); }
    bool rejected_position(const Map& map, int n) const {
        if (!rejected.empty() && original_size())
            for (const auto& region : rejected)
                if (same_position(region, map, n)) return true;
        return false;
    }
    bool covered(const Finder& point, double scale = 1) const {
        for (const auto& symbol : result.symbols)
            if (inside_symbol(symbol.corners, point, scale)) return true;
        if (!rejected.empty() && original_size())
            for (const auto& region : rejected) {
                // A distinct nested symbol can still supply its own
                // three observed finder centers well inside the parent.
                if (inside_symbol(region, point, scale) &&
                    !(scale == 1 && point.support == 2 && inside_symbol(region, point, .75)))
                    return true;
            }
        return false;
    }
    // A second blurred symbol may not have generated even a single
    // complete finder crossing. Check for a cluster of short, contrasting
    // edges in regions that are still uncovered, on a sparse grid.
    bool texture_outside_symbols() const {
        int samples = 0;
        const int w = int(gray.width), h = int(gray.height);
        for (int y = 6; y + 7 < h; y += 8) {
            const auto* a = gray.data + std::size_t(y - 6) * gray.stride;
            const auto* b = gray.data + std::size_t(y + 6) * gray.stride;
            for (int x = 6; x + 7 < w; x += 8) {
                // Compare small patches so that uncorrelated pixel noise
                // is unlikely to count as persistent contrast.
                auto sum = [&](const std::uint8_t* q) {
                    return q[0] + q[1] + q[gray.stride] + q[gray.stride + 1];
                };
                constexpr int threshold = 4 * 18;
                // A single edge is common outside a label. Require
                // alternating light and dark patches across both axes.
                const auto* row = gray.data + std::size_t(y) * gray.stride + x;
                const int center = sum(row);
                auto peak = [&](int u, int v) {
                    return (center >= std::max(u, v) + threshold || center + threshold <= std::min(u, v));
                };
                if (!peak(sum(row - 6), sum(row + 6)) || !peak(sum(a + x), sum(b + x))) continue;
                if (!covered({double(x), double(y)}, 1.30) && ++samples >= 8) return true;
            }
        }
        return false;
    }
    bool enough() {
        if (result.symbols.size() < symbol_limit) return false;
        result.work_limit_reached = true;
        return true;
    }
    bool attempt(const Map& map, const GridSamples& grid, Sampling mode = Sampling::center);
    bool try_contrast(const Map& map, const GridSamples& grid) {
        ++adaptive;
        return attempt(map, grid, Sampling::contrast) || attempt(map, grid, Sampling::deblur);
    }
    bool low_resolution(const Map& map) const {
        // At most two fits on ordinary passes and five in total. An
        // anisotropically expanded raster is not a square-pixel model.
        if (scale_x() != scale_y() || fine_attempts >= (scale_x() == 1 ? 2 : 5) ||
            gray.width * gray.height > 256u * 1024)
            return false;
        const double pitch = std::hypot(map.tr.x - map.tl.x, map.tr.y - map.tl.y) / map.span / scale_x();
        return pitch >= .85 && pitch <= 1.9;
    }
    void pool_finders();
    bool try_pair(const Finder& a, const Finder& b, int missing, bool fast);
    void scan_pairs(bool fast);
    void scan_inserts();
    bool try_layout(const Map& base, const Map& seeded, const GridSamples& grid, bool phase);
    void try_group(const Hypothesis& guess, bool first);
    void describe() const;

  public:
    Search(ImageView image, const Raster& raster, const Options& opts, Budget& work, std::size_t limit,
           ImageResult& out)
        : gray(image), r(raster), options(opts), budget(work), symbol_limit(limit),
          candidate_limit(std::min(opts.limits.max_candidates, hard_candidates)), result(out) {}
    enum class Pass { standard, unchanged, fallback };
    bool scan(const char* name, bool polarity, Pass pass);
    bool scan_outline(bool polarity);
    bool has_candidates() const { return !found.empty(); }
    bool has_two_centers() const { return peak_candidates >= 2; }
    bool has_anchor_pair() const {
        for (const auto& list : anchors)
            if (list.size() >= 2) return true;
        return false;
    }
    bool needs_retry() const {
        if (result.symbols.empty() && rejected.empty()) return true;
        // On small images even a severely blurred finder may have only
        // two agreeing scanlines. On large, textured photos requiring
        // stronger evidence avoids rescanning millions of background pixels.
        const bool small = gray.width * gray.height <= 1024 * 1024;
        const Finder* previous = nullptr;
        for (const auto& anchor : unresolved) {
            // Isolated crossings on a textured background are common.
            // A partially occluded code can still have a single strong
            // finder, or a pair with fewer observations per scanline.
            if (!small && (!anchor.support || anchor.hits < .75 * anchor.module)) continue;
            if (covered(anchor, 1.20)) continue;
            if (small && result.symbols.size() > 1) return true;
            if (anchor.support && anchor.hits >= 4 &&
                (result.symbols.size() > 1 || anchor.hits >= (anchor.support == 2 ? 1.8 : 2.2) * anchor.module))
                return true;
            // A lone weak crossing in the background of a photograph
            // should not trigger a full set of extra passes. Look for a
            // second distinct observation of roughly the same module size.
            if (previous && (previous->support || anchor.support) &&
                std::max(previous->hits, anchor.hits) >= 3) {
                const auto widths = std::minmax(previous->module, anchor.module);
                const double d = distance(*previous, anchor);
                if (widths.second < widths.first * 1.8 && d > widths.second * 2 && d < widths.first * 180)
                    return true;
            }
            if (!previous || anchor.hits > previous->hits) previous = &anchor;
        }
        return small && texture_outside_symbols();
    }
};

bool Search::attempt(const Map& map, const GridSamples& grid, Sampling mode) {
    if (budget.exhausted()) return false;
    const int n = grid.size;
    for (const auto& symbol : result.symbols)
        if (same_position(symbol.corners, map, n)) return true;
    if (rejected_position(map, n)) return false;
    Displacement field;
    if ((mode == Sampling::curved || mode == Sampling::radial) &&
        !estimate_bend(r, map, grid, budget, field, mode == Sampling::radial))
        return false;
    if (mode == Sampling::local_phase && !estimate_phase(r, map, grid, budget, field)) return false;
    const bool multi_sample = mode == Sampling::contrast || mode == Sampling::vote;
    const unsigned taps = multi_sample                   ? 5
                          : mode == Sampling::deblur     ? 4
                          : mode == Sampling::pixel_area ? area_taps
                                                         : 1;
    const std::uint64_t cost = std::uint64_t(n) * n * taps;
    if (mode != Sampling::center && !budget.fits(cost)) return false;
    ++budget.attempts;
    budget.probes += cost;
    unsigned missing = 0;
    if (mode == Sampling::pixel_area) {
        ++fine_attempts;
        if (!integrate(gray, map, n, scale_x(), inverted, modules)) return false;
    } else if (mode == Sampling::contrast || mode == Sampling::deblur) {
        if (!cell_contrast(gray, map, grid, inverted, mode == Sampling::deblur, modules)) return false;
    } else if (!sample(r, map, grid, modules, missing, mode, field))
        return false;
    if ((mode != Sampling::center || missing || retry) && !supported_layout(modules, n)) {
        if (options.diagnostics && budget.attempts <= 16)
            result.trace.push_back(
                {"image.layout_reject", "weak fixed patterns, dimension=" + std::to_string(n)});
        return false;
    }
    Options grid_options = options;
    grid_options.try_invert = false;
    // Let read_image report allocation failure, even if it happens inside
    // grid decoding. A configured grid limit only truncates this candidate.
    const bool trace_rejection = options.diagnostics && budget.attempts <= 16;
    DecodeResult decoded = detail::decode_grid_impl(
        {modules.data(), std::size_t(n), std::size_t(n), modules.size()}, grid_options, grid_scratch,
        trace_rejection);
    if (decoded.error == Error::resource_limit) budget.clipped = true;
    const auto set_corners = [&](Corners& corners) {
        const Point boundaries[] = {{0, 0}, {double(n), 0}, {double(n), double(n)}, {0, double(n)}};
        const Projector projector(map);
        for (int i = 0; i < 4; ++i)
            if (!projector.point(boundaries[i].x, boundaries[i].y, corners[i])) return false;
        return true;
    };
    if (!decoded) {
        if ((decoded.error == Error::payload || decoded.error == Error::unsupported) && !missing &&
            rejected.size() < 8 && original_size() && supported_layout(modules, n)) {
            Corners region;
            if (set_corners(region)) {
                rejected.push_back(std::move(region));
                if (options.diagnostics)
                    result.trace.push_back(
                        {"image.payload_reject", "dimension=" + std::to_string(n) + ", " + decoded.message});
            }
        }
        if (trace_rejection)
            result.trace.push_back(
                {"image.grid_reject", "dimension=" + std::to_string(n) + ", g=" + std::to_string(map.g) +
                                          ", h=" + std::to_string(map.h) +
                                          ", error=" + error_name(decoded.error) + ", " + decoded.message});
        return false;
    }
    Symbol& symbol = decoded.symbol;
    symbol.inverted = inverted;
    if (missing) {
        // Only the identity and transpose preserve all three reserved
        // corners. The decoder must not have used any placeholder as data.
        if (symbol.rotation != (symbol.mirrored ? 270U : 0U)) return false;
        if (options.diagnostics)
            symbol.trace.push_back(
                {"image.clipped_finder", "unobserved finder modules=" + std::to_string(missing)});
    }
    if (!set_corners(symbol.corners)) return false;
    if (options.diagnostics) {
        if (retry) symbol.trace.push_back({"image.filter", stage});
        if (mode == Sampling::pixel_area)
            symbol.trace.push_back({"image.pixel_area", "measured subpixel coverage"});
        if (mode == Sampling::contrast) symbol.trace.push_back({"image.contrast", "local cell levels"});
        if (mode == Sampling::deblur) symbol.trace.push_back({"image.deblur", "interpolated cell centers"});
        if (mode == Sampling::radial)
            symbol.trace.push_back(
                {"image.radial", field.shifted ? "off-center radial distortion fit" : "radial distortion fit"});
        if (mode == Sampling::curved) symbol.trace.push_back({"image.curve", "timing and finder fit"});
        if (mode == Sampling::local_phase) symbol.trace.push_back({"image.phase", "local grid displacement"});
        if (mode == Sampling::vote) symbol.trace.push_back({"image.vote", "center and four diagonal samples"});
        symbol.trace.push_back({"image.sample", "dimension=" + std::to_string(n) + ", projective g=" +
                                                    std::to_string(map.g) + ", h=" + std::to_string(map.h)});
    }
    result.symbols.push_back(std::move(symbol));
    return true;
}

// In an array of similarly sized symbols, unrelated triples have almost
// identical angles and lengths. Test the measured third corner and timing
// tracks of a near-square layout before filling the bounded triple heap.
// A stricter, single-size check is used in this fast pass. The later
// recovery pass also handles a scratch interrupting one finder's scanlines.
bool Search::try_pair(const Finder& a, const Finder& b, int missing, bool fast) {
    const double dx = b.x - a.x, dy = b.y - a.y;
    Map m{{a.x, a.y}, {b.x, b.y}, {b.x, b.y}};
    if (missing == 0) {
        m.tl = {(a.x + b.x - dy) / 2, (a.y + b.y + dx) / 2};
        m.tr = {a.x, a.y};
    } else if (missing == 1)
        m.tr = {a.x + dy, a.y - dx};
    else
        m.bl = {a.x - dy, a.y + dx};
    const Point center = missing == 0 ? m.tl : missing == 1 ? m.tr : m.bl;
    if (center.x < 0 || center.y < 0 || center.x >= r.width || center.y >= r.height) return false;
    const double x = std::abs(m.tr.x - m.tl.x), y = std::abs(m.tr.y - m.tl.y);
    if (std::max(x, y) < 1) return false;
    const double span = (x * x + y * y) / (std::max(x, y) * (a.module + b.module) * .5);
    if (span < 11 || span > 187) return false;
    const int version = int(std::round((span - 10) / 4));
    for (int offset : {0, -1, 1}) {
        if (fast && offset != 0) break;
        if (budget.exhausted()) return false;
        const int v = version + offset;
        if (v < 1 || v > 40) continue;
        const int n = 17 + 4 * v;
        m.span = n - 7;
        const Projector project(m);
        unsigned errors = 0;
        for (int yp = 0; yp < 8; ++yp)
            for (int xp = 0; xp < 8; ++xp) {
                const double u = (xp - 3) / m.span, t = (yp - 3) / m.span;
                errors +=
                    project.pixel(r, missing == 1 ? 1 - u : u, missing == 2 ? 1 - t : t) != finder_bit(xp, yp);
            }
        budget.probes += 64;
        // Glare can wash out the predicted corner on a single threshold.
        // A pair of strong measured anchors can justify checking the raw
        // cell intensities. All three corners must pass on that final grid.
        const bool contrast_pair = !fast && adaptive_pairs < 12 && original_size() &&
                                   a.support + b.support >= 3 && a.hits >= 1.75 * a.module &&
                                   b.hits >= 1.75 * b.module && offset == 0;
        if (errors > (fast ? 2u : contrast_pair ? 36u : 14u) || budget.exhausted()) continue;
        const GridSamples grid(n);
        const double score = pattern_score(r, m, grid, budget);
        const bool compatible = errors <= (fast ? 2u : 14u) && score <= (fast ? .02 : .11);
        const auto before = result.symbols.size();
        bool success =
            compatible && (attempt(m, grid) || (!fast && score > 0 && attempt(m, grid, Sampling::vote)) ||
                           (!fast && score > 0 && low_resolution(m) && attempt(m, grid, Sampling::pixel_area)));
        if (!success && contrast_pair && score < .215) {
            ++adaptive_pairs;
            success = try_contrast(m, grid);
        }
        if (success) {
            if (result.symbols.size() == before) return false;
            if (options.diagnostics)
                result.symbols.back().trace.push_back(
                    {fast ? "image.affine" : "image.finder_recovery",
                     "initial third pattern mismatches=" + std::to_string(errors) + "/64"});
            return true;
        }
    }
    return false;
}

void Search::scan_pairs(bool fast) {
    // found is bounded by candidate_limit, including pooled anchors.
    std::array<const Finder*, hard_candidates> candidates;
    std::size_t count = 0;
    for (const auto& f : found) {
        if (f.support < (fast ? 2u : 1u) || f.hits < (fast ? 1.8 : 1) * f.module || covered(f)) continue;
        candidates[count++] = &f;
        if (!fast && count == 12) break;
    }
    for (std::size_t i = 0; i < count; ++i) {
        const auto& a = *candidates[i];
        if (covered(a)) continue;
        for (std::size_t j = 0; j < i; ++j) {
            if (budget.exhausted() || enough()) return;
            const auto& b = *candidates[j];
            const auto widths = std::minmax(a.module, b.module);
            if (widths.second > widths.first * (fast ? 1.12 : 1.4) || covered(b)) continue;
            if (try_pair(a, b, 2, fast) || try_pair(b, a, 2, fast) || try_pair(a, b, 1, fast) ||
                try_pair(b, a, 1, fast) || (!fast && (try_pair(a, b, 0, false) || try_pair(b, a, 0, false))))
                break;
        }
    }
}
// A printed insert can be a separate QR code. Only check for a much
// smaller, independently observed triple inside an already corrected
// symbol. A clean parent, a mere logo, or a pair cannot seed this path.
void Search::scan_inserts() {
    const auto count = result.symbols.size();
    for (std::size_t k = 0; k < count; ++k) {
        const auto& outer = result.symbols[k];
        if (!outer.corrected_codewords) continue;
        const auto& corners = outer.corners;
        const auto side = std::hypot(corners[1].x - corners[0].x, corners[1].y - corners[0].y);
        if (side < 42) continue;
        std::vector<Finder> inside;
        for (const auto& f : found) {
            if (f.support == 2 && f.hits >= 1.8 * f.module && f.module * 40 < side &&
                inside_symbol(outer.corners, f, .85))
                inside.push_back(f);
            if (inside.size() == 8) break;
        }
        if (inside.size() < 3) continue;
        bool clipped = false;
        std::vector<Hypothesis> nested;
        hypotheses(inside, nested, clipped);
        if (clipped) result.work_limit_reached = true;
        for (const auto& h : nested) {
            if (budget.exhausted() || enough()) return;
            const int version = int(std::round((h.dimension - 17) / 4));
            if (version < 1 || version > 40 || h.rank > -2.5) continue;
            const int n = 17 + 4 * version;
            if (std::max(distance(h.tl, h.tr), distance(h.tl, h.bl)) * n * 2 > side * (n - 7)) continue;
            const Map m{{h.tl.x, h.tl.y}, {h.tr.x, h.tr.y}, {h.bl.x, h.bl.y}, double(n - 7)};
            const GridSamples grid(n);
            if (pattern_score(r, m, grid, budget) > .10) continue;
            const auto before = result.symbols.size();
            if (!attempt(m, grid, Sampling::vote)) continue;
            if (options.diagnostics && before != result.symbols.size())
                result.symbols.back().trace.push_back({"image.nested", "separate, smaller finder triple"});
            break;
        }
    }
}

// Start with the original center sampler. More expensive attempts require
// visible evidence from the finders, timing tracks and alignment patterns.
bool Search::try_layout(const Map& base, const Map& seeded, const GridSamples& grid, bool phase) {
    const int n = grid.size;
    const double affine_score = pattern_score(r, base, grid, budget);
    if (affine_score < .24 && attempt(base, grid)) return true;
    if (budget.exhausted()) return false;
    double score = 1;
    Map best = refine(r, seeded, grid, budget, score);
    if (score < .22 && !same_map(base, best) && attempt(best, grid)) return true;
    if (budget.exhausted()) return false;
    const bool voted = affine_score > 0 && affine_score < .16 && budget.maximum - budget.attempts > 2;
    if (voted && attempt(base, grid, Sampling::vote)) return true;
    if (n >= 45 && score < .30) {
        const Map timed = time_tracks(r, seeded, grid, budget);
        if (budget.exhausted()) return false;
        const double timing_score = pattern_score(r, timed, grid, budget);
        if (options.diagnostics && timing_score < .15)
            result.trace.push_back(
                {"image.timing", "dimension=" + std::to_string(n) + ", score=" + std::to_string(timing_score)});
        if (timing_score < .22 && !same_map(best, timed) && !same_map(base, timed) && attempt(timed, grid))
            return true;
        if (timing_score < score) {
            best = timed;
            score = timing_score;
        }
    }
    if (budget.exhausted()) return false;
    if (std::abs(seeded.g) + std::abs(seeded.h) > .04) {
        double alternate_score = 1;
        const Map alternate = refine(r, base, grid, budget, alternate_score);
        if (alternate_score < .22 && !same_map(best, alternate) && !same_map(base, alternate) &&
            attempt(alternate, grid))
            return true;
        if (alternate_score < score) {
            best = alternate;
            score = alternate_score;
        }
    }
    if (budget.exhausted()) return false;
    if (n > 21 && score < .12) {
        double center_score = 1;
        const Map centered = refine_centers(r, best, grid, budget, center_score);
        if (options.diagnostics)
            result.trace.push_back(
                {"image.refine_centers", "dimension=" + std::to_string(n) +
                                             ", balanced pattern score=" + std::to_string(center_score)});
        if (center_score < .12 && !same_map(best, centered) && attempt(centered, grid)) return true;
        if (center_score < .14) best = centered;
    }
    const bool distinct = !same_map(base, best);
    if (score > 0 && score < .16 && (!voted || distinct) && attempt(best, grid, Sampling::vote)) return true;
    if (score > 0 && score < .18 && low_resolution(base)) {
        const Map square = square_fit(base);
        if (attempt(square, grid, Sampling::pixel_area)) return true;
        if (!same_map(best, square) && low_resolution(best) && attempt(best, grid, Sampling::pixel_area))
            return true;
    }
    if (score < .16 && adaptive < 12 && phase && original_size() &&
        (try_contrast(best, grid) || (distinct && adaptive < 12 && try_contrast(base, grid))))
        return true;
    if (phase && score < .19)
        return attempt(best, grid, Sampling::local_phase) ||
               (distinct && attempt(base, grid, Sampling::local_phase));
    return false;
}

void Search::try_group(const Hypothesis& guess, bool first) {
    const int version = std::clamp(int(std::round((guess.dimension - 17) / 4)), 1, 40);
    const double g = std::pow(guess.tl.module / guess.tr.module, 2.0 / 3) - 1;
    const double h = std::pow(guess.tl.module / guess.bl.module, 2.0 / 3) - 1;
    // In a busy scene insist on better corner patterns before spending
    // hundreds of perspective probes on an unconfirmed triple.
    const unsigned support = guess.tl.support + guess.tr.support + guess.bl.support;
    const unsigned limit = guesses.size() < 16 || support >= 5 ? 65 : support >= 3 ? 52 : 42;
    // Quantization of finder widths can shift a large dimension by several
    // versions. Only expand the search if all six diagonals agree.
    const bool extend = version >= 18 && support == 6;
    const bool phase = std::min({guess.tl.module, guess.tr.module, guess.bl.module}) > 2;
    const bool curve = phase && support >= 5 && guess.rank < -2.5;
    const int radius = extend ? std::clamp(version / 4 + 1, 6, 10) : 3;
    for (int step = 0; step <= 2 * radius; ++step) {
        const int delta = (step % 2 ? -1 : 1) * ((step + 1) / 2);
        if (budget.exhausted()) return;
        const int v = version + delta;
        if (v < 1 || v > 40) continue;
        const int n = 17 + 4 * v;
        Map base{{guess.tl.x, guess.tl.y}, {guess.tr.x, guess.tr.y}, {guess.bl.x, guess.bl.y}, double(n - 7)};
        for (const auto& symbol : result.symbols)
            if (same_position(symbol.corners, base, n)) return;
        if (rejected_position(base, n)) return;
        Map seeded = base;
        seeded.g = g;
        seeded.h = h;
        if (guesses.size() <= 3 || (first && delta == 0) || plausible(r, seeded, budget, limit)) {
            if (budget.exhausted() || try_layout(base, seeded, GridSamples(n), phase)) return;
        }
        if (curve && n >= 53 && lenses < 32) {
            ++lenses;
            if (attempt(base, GridSamples(n), Sampling::radial)) return;
        }
        if (curve && n >= 29 && delta <= 0 && bends < 16) {
            ++bends;
            if (attempt(base, GridSamples(n), Sampling::curved)) return;
        }
    }
}

void Search::describe() const {
    result.trace.push_back({"image.finders", std::string(stage) + (inverted ? " inverted" : "") +
                                                 ": candidates=" + std::to_string(found.size()) +
                                                 ", triples=" + std::to_string(guesses.size()) +
                                                 (candidate_clipped ? ", candidate cap reached" : "")});
    if (pooled)
        result.trace.push_back({"image.anchors", "retained from a previous pass=" + std::to_string(pooled)});
    if (complete)
        result.trace.push_back({"image.coverage", "fewer than three candidates outside decoded symbols"});
    const double sx = scale_x(), sy = scale_y();
    for (const auto& f : found) {
        result.trace.push_back(
            {"image.finder",
             "x=" + std::to_string((f.x + .5) / sx - .5) + ", y=" + std::to_string((f.y + .5) / sy - .5) +
                 ", module=" + std::to_string(f.module / std::sqrt(sx * sy)) +
                 ", hits=" + std::to_string(f.hits) + ", diagonals=" + std::to_string(f.support)});
    }
}

// Different parts of a label can require different thresholds. A strong
// observation on one raster may supply a missing geometric anchor on
// another. The target raster still has to support the entire layout.
void Search::pool_finders() {
    pooled = 0;
    if (!original_size()) return;
    auto& prior = anchors[inverted];
    const auto real = found.size();
    auto present = [](const std::vector<Finder>& list, const Finder& f) {
        for (const auto& old : list)
            if (distance(old, f) < 2 * std::min(f.module, old.module)) return true;
        return false;
    };
    if (retry && real >= 1) {
        for (const auto& f : prior) {
            if (found.size() == candidate_limit) break;
            if (!covered(f) && !present(found, f)) found.push_back(f);
        }
    }
    pooled = found.size() - real;
    for (std::size_t i = 0; i < real && prior.size() < std::min<std::size_t>(16, candidate_limit); ++i) {
        const auto& f = found[i];
        if (f.hits >= 1.65 * f.module && f.support >= 1 && !covered(f) && !present(prior, f))
            prior.push_back(f);
    }
}
bool Search::scan(const char* name, bool polarity, Pass pass) {
    stage = name;
    inverted = polarity;
    retry = pass == Pass::fallback;
    // When a previous pass filled the finder list, leave room for
    // later rows. Never change pixels used to sample neighbouring codes.
    const bool skip = saturated && !result.symbols.empty() && result.symbols.size() <= hard_candidates;
    const bool reuse = pass == Pass::unchanged && !(skip && prior_symbols != result.symbols.size());
    if (!reuse) {
        candidate_clipped = false;
        prior_symbols = result.symbols.size();
        finders(r, found, candidate_limit, candidate_clipped, [&](const Finder& f) { return skip && covered(f); });
        saturated = saturated || candidate_clipped;
        peak_candidates = std::max(peak_candidates, found.size());
        pool_finders();
        complete = false;
        if (found.size() >= 12) {
            if (budget.maximum - budget.attempts > 1) scan_pairs(true);
            // The normal loop discards every triple containing a covered
            // finder. If there cannot be any eligible triple, skip the heap.
            if (!result.symbols.empty()) {
                unsigned outside = 0;
                for (const auto& f : found)
                    if (!covered(f) && ++outside == 3) break;
                complete = outside < 3;
            }
        }
        if (complete || result.symbols.size() >= symbol_limit)
            guesses.clear();
        else if (!result.symbols.empty() && found.size() >= 12) {
            std::vector<Finder> remaining;
            for (const auto& f : found)
                if (!covered(f)) remaining.push_back(f);
            hypotheses(remaining, guesses, candidate_clipped);
        } else
            hypotheses(found, guesses, candidate_clipped);
    }
    if (candidate_clipped) result.work_limit_reached = true;
    if (options.diagnostics) describe();
    if (enough()) return false;
    if (reuse) {
        if (options.diagnostics)
            result.trace.push_back({"image.reuse", "threshold unchanged; no additional grid attempts"});
        return true;
    }
    for (std::size_t i = 0; i < guesses.size(); ++i) {
        const auto& guess = guesses[i];
        if (covered(guess.tl) || covered(guess.tr) || covered(guess.bl)) continue;
        if (budget.exhausted()) return false;
        try_group(guess, i == 0);
        if (enough() || budget.exhausted()) return false;
    }
    if (candidate_limit >= 3) {
        scan_pairs(false);
        if (enough() || budget.exhausted()) return false;
        scan_inserts();
        if (enough() || budget.exhausted()) return false;
        if (!retry || !result.symbols.empty())
            for (const auto& f : found) {
                if (unresolved.size() == candidate_limit) break;
                if (!covered(f)) unresolved.push_back(f);
            }
    }
    return true;
}

bool Search::scan_outline(bool polarity) {
    const auto box = outline(r);
    const double side = std::max(box.width(), box.height());
    if (side < 19 || std::min(box.width(), box.height()) < side * .84) return false;
    stage = "outline";
    inverted = polarity;
    retry = true;
    for (double align : {.5, 0., 1.}) {
        if (align != .5 && std::abs(box.width() - box.height()) < 1) break;
        const double u = box.u0 + align * (box.width() - side) - .5;
        const double v = box.v0 + align * (box.height() - side) - .5;
        for (int n = 21; n <= 177 && n <= 1.15 * side; n += 4) {
            const double d = 3.5 * side / n, z = side - d;
            const Point f[] = {box.point(u + d, v + d), box.point(u + z, v + d), box.point(u + z, v + z),
                               box.point(u + d, v + z)};
            unsigned wrong[4] = {};
            for (int j = 0; j < 4; ++j) {
                const Map m{f[j], f[(j + 1) % 4], f[(j + 3) % 4], double(n - 7)};
                const Projector p(m);
                for (int y = 0; y < 8; ++y)
                    for (int x = 0; x < 8; ++x)
                        wrong[j] += p.pixel(r, (x - 3) / m.span, (y - 3) / m.span) != finder_bit(x, y);
            }
            budget.probes += 256;
            for (int j = 0; j < 4; ++j) {
                if (budget.exhausted()) return false;
                const auto a = wrong[j], b = wrong[(j + 1) % 4], c = wrong[(j + 3) % 4];
                if (std::max({a, b, c}) > 21 || a + b + c > 40) continue;
                const Map m{f[j], f[(j + 1) % 4], f[(j + 3) % 4], double(n - 7)};
                const GridSamples grid(n);
                if (attempt(m, grid) || (low_resolution(m) && attempt(m, grid, Sampling::pixel_area))) {
                    if (options.diagnostics)
                        result.symbols.back().trace.push_back(
                            {"image.outline",
                             "initial corner mismatches=" + std::to_string(a + b + c) + "/192"});
                    return true;
                }
            }
        }
    }
    return false;
}

static void search_image(ImageView gray, const Options& options, Budget& budget, std::size_t symbol_limit,
                         ImageResult& result) {
    const auto pixels = gray.width * gray.height;
    const auto hist = histogram(gray);
    const bool uniform = hist[gray.data[0]] == pixels;
    const unsigned split = otsu(hist, pixels);
    unsigned first_light = split + 1;
    while (first_light < 256 && !hist[first_light])
        ++first_light;
    Raster raster{int(gray.width), int(gray.height), std::vector<std::uint8_t>(uniform ? 0 : pixels)};
    Search search(gray, raster, options, budget, symbol_limit, result);
    bool saw_finders = false;
    // Retain global and local searches of both requested polarities even
    // after success. A different region can contain a second QR code.
    for (int polarity = 0; polarity <= (options.try_invert ? 1 : 0); ++polarity) {
        if (!uniform) global_threshold(gray, raster, std::uint8_t(split), polarity);
        if (!search.scan("global", polarity, uniform ? Search::Pass::unchanged : Search::Pass::standard))
            return;
        saw_finders = saw_finders || search.has_candidates();
        const bool reuse = uniform || local_threshold(gray, raster, split, first_light, polarity);
        if (!search.scan("local", polarity, reuse ? Search::Pass::unchanged : Search::Pass::standard)) return;
        saw_finders = saw_finders || search.has_candidates();
    }
    if (uniform || !search.needs_retry()) return;
    const bool two_tone = first_light < 256 && hist[first_light] + hist[split] == pixels;
    if (result.symbols.empty() && options.limits.max_candidates >= 3 && pixels <= 1024 * 1024 &&
        std::max(gray.width, gray.height) <= 2048) {
        for (int polarity = 0; polarity <= (options.try_invert ? 1 : 0); ++polarity) {
            global_threshold(gray, raster, std::uint8_t(split), polarity);
            if (search.scan_outline(polarity) || budget.exhausted()) return;
        }
    }
    if (two_tone && !saw_finders) return;

    // Additional filters are fallback-only. All operate on the same
    // original gray pixels. Use one raster and invert it in place.
    auto retry = [&](const char* stage) {
        const int sx = raster.width / int(gray.width), sy = raster.height / int(gray.height);
        const bool resized = sx != 1 || sy != 1;
        // Resized passes are only entered with an empty result. Keep their
        // whole search in raster coordinates, then undo the pixel-center
        // transform exactly once, even on a partial or limited result.
        struct RestoreInputCoordinates {
            ImageResult& result;
            int sx, sy;
            ~RestoreInputCoordinates() noexcept {
                if (sx == 1 && sy == 1) return;
                for (auto& symbol : result.symbols)
                    for (auto& p : symbol.corners) {
                        p.x = (p.x + .5) / sx - .5;
                        p.y = (p.y + .5) / sy - .5;
                    }
            }
        } restore{result, sx, sy};
        auto more = [&]() { return resized ? result.symbols.empty() : search.needs_retry(); };
        bool keep = search.scan(stage, false, Search::Pass::fallback) && more();
        if (keep && options.try_invert) {
            for (auto& pixel : raster.pixels)
                pixel ^= 1;
            keep = search.scan(stage, true, Search::Pass::fallback) && more();
        }
        return keep;
    };
    const int midpoint = int((split + first_light) / 2);
    box_threshold<1, Filter::smooth>(gray, raster, midpoint);
    ImageView smooth{raster.pixels.data(), gray.width, gray.height, gray.width, 1, pixels};
    const auto smooth_split = otsu(histogram(smooth), pixels);
    for (auto& pixel : raster.pixels)
        pixel = pixel <= smooth_split;
    if (!retry("smooth")) return;
    if (two_tone) {
        remove_impulses(gray, raster, split);
        retry("impulse");
        return;
    }
    box_threshold<4, Filter::contrast>(gray, raster, midpoint);
    if (!retry("near")) return;
    box_threshold<14, Filter::contrast>(gray, raster, midpoint);
    if (!retry("wide")) return;
    Stretch stretch = Stretch::none;
    const auto motion = motion_vector(gray, result, stretch);
    if (motion_threshold(gray, raster, robust_midpoint(hist, pixels), motion) && !retry("motion")) return;
    if (!result.symbols.empty()) return;
    auto fits = [&](int sx, int sy, std::size_t limit) {
        return pixels <= std::min(options.limits.max_pixels, limit) / (sx * sy) &&
               std::max(gray.width * sx, gray.height * sy) <=
                   std::min(hard_dimension, options.limits.max_dimension);
    };
    if (pixels <= 1024 * 1024 && search.has_anchor_pair()) {
        box_threshold<3, Filter::smooth>(gray, raster, midpoint);
        box_threshold<7, Filter::highpass>(gray, raster, midpoint);
        if (!retry("highpass") || !result.symbols.empty()) return;
    }
    // Expansion is expensive on background textures. Very small images
    // can have no visible crossings before interpolation. For larger images
    // require at least two centers in any of the unscaled passes.
    if (pixels > 128 * 128 && !search.has_two_centers()) return;
    if (stretch != Stretch::none) {
        const int sx = stretch == Stretch::horizontal ? 2 : 1, sy = stretch == Stretch::vertical ? 2 : 1;
        if (fits(sx, sy, 4 * 1024 * 1024)) {
            expand_axis(gray, raster, midpoint, sx, sy);
            if (!retry("aspect")) return;
        }
    }
    if (fits(3, 3, 1024 * 1024)) {
        magnify(gray, raster, midpoint);
        retry("magnified");
    }
}
} // namespace

ImageResult read_image(ImageView image, const Options& options) {
    using namespace detail::image;
    ImageResult result;
    // Every call exits read_image. Move the captured result so a late
    // resource error never copies previously decoded symbols or traces.
    auto fail = [&](Error error, const char* message) {
        result.error = error;
        result.message = message;
        if (error == Error::resource_limit) result.work_limit_reached = true;
        return std::move(result);
    };
    std::size_t row = 0, pixels = 0, last = 0;
    if (!image.data || !image.width || !image.height || (image.channels != 1 && image.channels != 3) ||
        !multiply(image.width, image.channels, row) || image.stride < row ||
        !multiply(image.width, image.height, pixels) || !multiply(image.height - 1, image.stride, last) ||
        last > std::numeric_limits<std::size_t>::max() - row || last + row > image.data_size)
        return fail(Error::invalid_input, "invalid image extent, channel count, stride, or buffer size");
    if (image.width > std::min(options.limits.max_dimension, hard_dimension) ||
        image.height > std::min(options.limits.max_dimension, hard_dimension) ||
        pixels > std::min(options.limits.max_pixels, hard_pixels) || !options.limits.max_candidates ||
        !options.limits.max_symbols || !options.limits.max_grid_attempts)
        return fail(Error::resource_limit, "image dimensions, pixel count, or work limits exceeded");
    if (image.width < 21 || image.height < 21)
        return fail(Error::not_found, "image is smaller than a Model 2 module grid");
    try {
        const int w = int(image.width), h = int(image.height);
        ImageView gray = image;
        std::vector<std::uint8_t> luminance;
        if (image.channels == 3) {
            luminance.resize(pixels);
            for (int y = 0; y < h; ++y) {
                const auto* rgb = image.data + std::size_t(y) * image.stride;
                auto* dst = luminance.data() + std::size_t(y) * w;
                for (int x = 0; x < w; ++x)
                    dst[x] = std::uint8_t(
                        (77u * rgb[3 * x] + 150u * rgb[3 * x + 1] + 29u * rgb[3 * x + 2] + 128u) / 256u);
            }
            gray = {luminance.data(), image.width, image.height, image.width, 1, pixels};
        }
        const std::size_t symbol_limit = std::min<std::size_t>(options.limits.max_symbols, 1024);
        Budget budget(options.limits.max_grid_attempts);
        search_image(gray, options, budget, symbol_limit, result);
        if (options.diagnostics)
            result.trace.push_back({"image.work", "grid attempts=" + std::to_string(budget.attempts) +
                                                      ", sample probes=" + std::to_string(budget.probes)});
        result.work_limit_reached = result.work_limit_reached || budget.clipped;
        if (result.symbols.empty())
            return fail(result.work_limit_reached ? Error::resource_limit : Error::not_found,
                        result.work_limit_reached ? "image search budget or candidate cap exhausted"
                                                  : "no decodable Model 2 symbol found");
        result.error = Error::none;
        if (budget.clipped)
            result.message = "symbols decoded; image search budget exhausted before completion";
        else if (result.symbols.size() >= symbol_limit) {
            // The outline fallback can finish without another call to
            // Search::enough(). Keep the public flag and message in sync.
            result.work_limit_reached = true;
            result.message = "symbol limit reached; additional symbols may be present";
        } else if (result.work_limit_reached)
            result.message = "symbols decoded; finder or hypothesis cap truncated search";
        return result;
    } catch (const std::bad_alloc&) {
        return fail(Error::resource_limit, "image allocation failed");
    }
}
} // namespace specqr
