#include <specqr/reader.hpp>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using specqr::ImageResult;
using specqr::Options;
unsigned checks = 0;
void require(bool ok, const std::string& name) {
    ++checks;
    if (!ok) {
        std::cerr << "FAIL " << name << '\n';
        std::exit(1);
    }
}

struct Grid {
    int n;
    Bytes cells;
    Grid(const char* path, int expected) : n(0) {
        std::ifstream input(path);
        input >> n;
        require(n == expected, "fixture dimension");
        for (int y = 0; y < n; ++y) {
            std::string line;
            input >> line;
            require(int(line.size()) == n && line.find_first_not_of("01") == std::string::npos, "fixture row");
            for (char c : line)
                cells.push_back(c == '1');
        }
    }
    bool at(int x, int y) const { return x >= 0 && y >= 0 && x < n && y < n && cells[y * n + x]; }
};

struct Canvas {
    int w, h, stride;
    Bytes data;
    Canvas(int width, int height, int pad = 0)
        : w(width), h(height), stride(width + pad), data((h - 1) * stride + w, 255) {}
    specqr::ImageView view() const {
        return {data.data(), std::size_t(w), std::size_t(h), std::size_t(stride), 1, data.size()};
    }
    void place(const Grid& grid, int x, int y, int scale, bool mirror = false) {
        const int size = grid.n * scale;
        for (int v = 0; v < size; ++v)
            for (int u = 0; u < size; ++u) {
                const int col = mirror ? grid.n - 1 - u / scale : u / scale;
                data[(y + v) * stride + x + u] = grid.at(col, v / scale) ? 0 : 255;
            }
    }
};

bool stage(const std::vector<specqr::Trace>& entries, const std::string& tag) {
    return std::any_of(entries.begin(), entries.end(), [&](const auto& t) { return t.stage == tag; });
}

ImageResult check(const char* name, const Canvas& frame, const Bytes& expected, int version,
                  Options options = {}) {
    options.diagnostics = true;
    auto result = specqr::read_image(frame.view(), options);
    require(result && result.symbols.size() == 1, name);
    const auto& s = result.symbols.front();
    require(s.bytes == expected && s.version == version && s.segments.size() == 1 &&
                s.segments[0].mode == specqr::Mode::byte && s.segments[0].bytes == expected,
            "exact bytes and byte segment");
    require(stage(s.trace, "ecc") && stage(s.trace, "image.sample") && stage(result.trace, "image.work"),
            "diagnostic stages");
    for (const auto& p : s.corners)
        require(std::isfinite(p.x) && std::isfinite(p.y), "finite corners");
    return result;
}

// Render independently of the Reader by mapping pixel areas back into
// source modules. Use a fixed integer subsampling lattice, with no codec.
Canvas project(const Grid& grid, double scale, double angle, double tilt, int samples, bool curved = false,
               double lens = 0, double cx = 0, double cy = 0) {
    const int size = int(std::ceil(grid.n * scale * (curved ? 1.48 : 1.72))) + 14;
    Canvas out(size, size, 7);
    const double c = std::cos(angle), s = std::sin(angle), radius = grid.n / 1.65;
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            unsigned dark = 0;
            for (int a = 0; a < samples; ++a)
                for (int b = 0; b < samples; ++b) {
                    const double dx = (x + (a + .5) / samples - size * .5) / scale;
                    const double dy = (y + (b + .5) / samples - size * .5) / scale;
                    double u = c * dx + s * dy, v = c * dy - s * dx;
                    if (curved) {
                        if (std::abs(u) >= radius) continue;
                        const double t = std::asin(u / radius);
                        u = radius * t;
                        v *= 1 + .2 * (1 - std::cos(t));
                    }
                    const double x0 = cx * grid.n, y0 = cy * grid.n;
                    const double r2 = (u - x0) * (u - x0) + (v - y0) * (v - y0);
                    const double d = 1 + (u - .7 * v) * tilt / grid.n + lens * r2 / (grid.n * grid.n);
                    if (d > .1)
                        dark += grid.at(int(std::floor(x0 + (u - x0) / d + grid.n * .5)),
                                        int(std::floor(y0 + (v - y0) / d + grid.n * .5)));
                }
            out.data[y * out.stride + x] = std::uint8_t(255 - 255 * dark / (samples * samples));
        }
    return out;
}

void dense(const Grid& grid) {
    // SpecQR version 40-Q mask 2. This case formerly lost the lower
    // finder under the 96-candidate default before forming the right triple.
    Bytes payload;
    for (int i = 0; i < 776; ++i)
        payload.push_back(std::uint8_t(i * 41 + 99));
    Options strict;
    strict.strict_padding = true;
    Canvas frame(749, 753, 11);
    frame.place(grid, 16, 16, 4);
    auto clean = check("dense 40", frame, payload, 40, strict);
    const auto& decoded = clean.symbols[0];
    require(decoded.corrected_codewords == 0 && decoded.format_distance == 0 && decoded.mask == 2 &&
                decoded.ec_level == 'Q' && !decoded.noncanonical_padding,
            "unchanged high-density metadata");
    require(clean.work_limit_reached, "candidate truncation survives successful decode");
    Options limited = strict;
    limited.limits.max_grid_attempts = 2;
    limited.limits.max_candidates = 5;
    auto small = check("dense with caps", frame, payload, 40, limited);
    require(small.work_limit_reached, "small finder cap exposed");
    Canvas inverse(384, 380, 17);
    inverse.place(grid, 12, 10, 2, true);
    for (auto& v : inverse.data)
        v = 255 - v;
    Options flags = strict;
    flags.try_invert = true;
    auto mirrored = check("dense inverted mirror", inverse, payload, 40, flags);
    require(mirrored.symbols[0].mirrored && mirrored.symbols[0].inverted, "polarity and reflection");
    flags.try_mirror = false;
    require(!specqr::read_image(inverse.view(), flags), "disabled reflection respected");
    require(!specqr::read_image(inverse.view(), strict), "disabled inversion respected");
    // A strict budget must still stop with a useful status when an
    // exactly sampled grid uses the last attempt.
    limited.limits.max_grid_attempts = 1;
    const auto exact = check("last allowed attempt", frame, payload, 40, limited);
    require(exact.work_limit_reached && exact.trace.back().detail.find("grid attempts=1,") == 0,
            "attempt cap and count");
    limited.limits.max_candidates = 2;
    const auto capped = specqr::read_image(frame.view(), limited);
    require(!capped && capped.symbols.empty() && capped.work_limit_reached &&
                capped.error == specqr::Error::resource_limit,
            "no fallback past a two-finder cap");
    auto projected = project(grid, 4.25, .34, .16, 1);
    check("dense perspective", projected, payload, 40, strict);
}

void small(const Grid& grid) {
    const Bytes data{0xc8, 0x79, 0xd7, 0x93, 0xd7};
    Canvas scratched(161, 157, 5);
    scratched.place(grid, 17, 16, 6);
    for (int y = 16; y < 58; ++y)
        for (int x = 35; x < 41; ++x)
            scratched.data[y * scratched.stride + x] = 255;
    auto restored = check("interrupted finder", scratched, data, 1);
    require(stage(restored.symbols[0].trace, "image.finder_recovery"), "recovered corner diagnosed");
    Options strict;
    strict.strict_padding = true;
    require(!specqr::read_image(scratched.view(), strict), "recovery respects strict padding");
    Canvas torn(153, 159, 5);
    torn.place(grid, 11, 15, 6);
    for (int y = 15; y < 15 + 21 * 6; ++y)
        for (int x = 11 + 6 * 3; x < 11 + 6 * 4; ++x)
            torn.data[y * torn.stride + x] = 255;
    auto two = check("scratch through two corners", torn, data, 1);
    require(stage(two.symbols[0].trace, "image.filter"), "damaged corners require recovery");
    {
        require(stage(two.symbols[0].trace, "image.outline") && !two.work_limit_reached,
                "outline recovery without a restrictive cap");
        Options one;
        one.limits.max_symbols = 1;
        const auto capped = check("outline at the symbol limit", torn, data, 1, one);
        require(capped.work_limit_reached && stage(capped.symbols[0].trace, "image.outline"),
                "outline recovery reports the symbol limit");
        const auto quiet = specqr::read_image(torn.view(), one);
        require(quiet && quiet.work_limit_reached && quiet.message == capped.message && quiet.trace.empty() &&
                    quiet.symbols.size() == 1 && quiet.symbols[0].bytes == data,
                "symbol limit and exact bytes are independent of diagnostics");
    }
    require(!specqr::read_image(torn.view(), strict), "new geometry cannot bypass padding policy");
    Grid conflict = grid;
    // A different valid mask in only one copy of the format bits. Both
    // distances are zero, so the format must be rejected even after retries.
    for (int bit = 0; bit < 15; ++bit) {
        const int x = bit < 8 ? grid.n - 1 - bit : 8, y = bit < 8 ? 8 : grid.n - 15 + bit;
        conflict.cells[y * grid.n + x] ^= (0x537 >> bit) & 1;
    }
    Canvas invalid(116, 116);
    invalid.place(conflict, 16, 16, 4);
    Options opt;
    opt.try_invert = true;
    opt.diagnostics = true;
    const auto reject = specqr::read_image(invalid.view(), opt);
    require(!reject && reject.symbols.empty() && stage(reject.trace, "image.grid_reject"),
            "conflicting format words rejected");
    Canvas array(5 * 90, 4 * 90, 3);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            array.place(grid, x * 90 + 12, y * 90 + 12, 3);
    const auto sheet = specqr::read_image(array.view());
    require(sheet && sheet.symbols.size() == 20 && sheet.trace.empty(), "packed sheet");
    std::set<std::pair<int, int>> positions;
    for (const auto& s : sheet.symbols) {
        double x = 0, y = 0;
        for (auto p : s.corners) {
            x += p.x * .25;
            y += p.y * .25;
        }
        require(s.bytes == data && s.trace.empty(), "same data distinct symbols, diagnostics off");
        positions.emplace(int(x / 90), int(y / 90));
    }
    require(positions.size() == 20, "distinct centers");
    opt.limits.max_symbols = 3;
    const auto partial = specqr::read_image(array.view(), opt);
    require(partial && partial.symbols.size() == 3 && partial.work_limit_reached, "partial sheet limit");
    // A later pass should be able to use finder slots for the rest of the
    // sheet. This caller explicitly asks for more than the default 32.
    Canvas packed(8 * 90, 5 * 90);
    for (int y = 0; y < 5; ++y)
        for (int x = 0; x < 8; ++x)
            packed.place(grid, x * 90 + 12, y * 90 + 12, 3);
    Options many;
    many.limits.max_symbols = 48;
    const auto additional = specqr::read_image(packed.view(), many);
    require(additional && additional.symbols.size() == 40 && additional.work_limit_reached,
            "capped finder list reused across passes");
    positions.clear();
    for (const auto& symbol : additional.symbols) {
        require(symbol.bytes == data, "packed sheet bytes");
        positions.emplace(int(symbol.corners[0].x / 90), int(symbol.corners[0].y / 90));
    }
    require(positions.size() == 40, "distinct sheet positions across passes");
    // The brightness prefix sum can wrap 32 bits. A local window across
    // that boundary must still recover the code on the shaded patch.
    Canvas large(5200, 4096);
    large.place(grid, 4340, 3370, 20);
    for (int y = 2700; y < large.h; ++y)
        for (int x = 3800; x < large.w; ++x) {
            auto& value = large.data[y * large.stride + x];
            value = value ? 148 : 73;
        }
    opt.limits.max_pixels = large.data.size();
    opt.try_invert = false;
    auto window = check("large local threshold", large, data, 1, opt);
    require(window.trace[0].stage == "image.finders" &&
                window.trace[0].detail.find("candidates=0") != std::string::npos,
            "global threshold alone insufficient");
}

// Fixed, separable box blur followed by a light falloff and a diagonal
// reflection. The rendering code has no access to the image search.
Canvas glare(const Grid& grid, int scale, int radius, int slope, int length) {
    const int edge = (grid.n + 10) * scale;
    Canvas frame(edge, edge);
    frame.place(grid, 5 * scale, 5 * scale, scale);
    for (int pass = 0; pass < 2; ++pass) {
        const auto src = frame.data;
        for (int y = radius; y < edge - radius; ++y)
            for (int x = radius; x < edge - radius; ++x) {
                int t = 0;
                for (int k = -radius; k <= radius; ++k)
                    t += src[(y + (pass ? k : 0)) * edge + x + (pass ? 0 : k)];
                frame.data[y * edge + x] = std::uint8_t(t / (2 * radius + 1));
            }
    }
    for (int y = 0; y < edge; ++y)
        for (int x = 0; x < edge; ++x) {
            auto& pixel = frame.data[y * edge + x];
            const int dx = std::abs((x + 2 * y) % edge - edge / 2);
            const int shine = std::max(0, length - 3 * dx / scale);
            pixel = std::uint8_t(
                std::min(255, 10 + slope * x / edge + (120 - slope * x / (edge * 2)) * pixel / 255 + shine));
        }
    return frame;
}

void optics(const Grid& grid) {
    Bytes data;
    for (int i = 0; i < 510; ++i)
        data.push_back(std::uint8_t(37 * i + 171));
    auto tiny = project(grid, 1.08, .46, 0, 6);
    Options single;
    single.limits.max_symbols = 1;
    auto low = check("one pixel per cell", tiny, data, 20, single);
    require(low.work_limit_reached, "partial low-resolution decode status");
    require(stage(low.symbols[0].trace, "image.pixel_area"), "subpixel fitting diagnosed");
    double x = 0, y = 0;
    for (auto p : low.symbols[0].corners) {
        x += p.x * .25;
        y += p.y * .25;
    }
    require(std::abs(x - (tiny.w - 1) * .5) < 2 && std::abs(y - (tiny.h - 1) * .5) < 2,
            "original-space corners");
    auto curve = project(grid, 4.7, -.21, 0, 1, true);
    auto bent = check("curved label", curve, data, 20);
    require(stage(bent.symbols[0].trace, "image.curve"), "curved label correction diagnosed");

    auto lens = project(grid, 4.0, .25, 0, 2, false, .115);
    auto fixed = check("lens distortion", lens, data, 20);
    require(stage(fixed.symbols[0].trace, "image.radial"), "lens correction diagnosed");

    // Shift the optical center away from the center of the symbol.
    // Use both directions of radial distortion on the same opaque bytes.
    for (double strength : {-.09, .09}) {
        auto angled = project(grid, 4.1, .24, 0, 2, false, strength, .16, -.13);
        auto hit = check("offset lens", angled, data, 20);
        const auto& trace = hit.symbols.front().trace;
        require(std::any_of(trace.begin(), trace.end(),
                            [](const specqr::Trace& t) {
                                return t.stage == "image.radial" &&
                                       t.detail == "off-center radial distortion fit";
                            }),
                "off-center lens correction diagnosed");
    }
    const double angle = .43;
    auto original_label = project(grid, 4, angle, 0, 2);
    const int margin = int((original_label.w - 4 * grid.n * (std::cos(angle) + std::sin(angle))) * .5);
    auto trim = [&](int rows) {
        Canvas cropped(original_label.w, original_label.h - rows, 7);
        std::copy(original_label.data.begin() + rows * original_label.stride, original_label.data.end(),
                  cropped.data.begin());
        return cropped;
    };
    auto clipped = check("clipping restricted to a finder", trim(margin + 6), data, 20);
    require(stage(clipped.symbols[0].trace, "image.clipped_finder"), "missing finder cells diagnosed");
    require(!specqr::read_image(trim(margin + 59).view()), "missing data region not reconstructed");
    auto reflection = check("defocus with a reflection", glare(grid, 3, 2, 125, 120), data, 20);
    require(stage(reflection.symbols[0].trace, "image.deblur"), "interpolation pass diagnosed");
    Canvas noisy(540, 536, 13);
    noisy.place(grid, 22, 25, 5);
    std::uint32_t state = 94781;
    for (int y0 = 0; y0 < noisy.h; ++y0)
        for (int x0 = 0; x0 < noisy.w; ++x0) {
            auto& value = noisy.data[y0 * noisy.stride + x0];
            state = 1664525u * state + 1013904223u;
            value = std::uint8_t(15 + 128 * x0 / noisy.w + (value ? 84 : 0) + (state % 16));
            if (state % 29 == 0) value = (state & 1) ? 255 : 0;
        }
    check("uneven and noisy", noisy, data, 20);
    Canvas blurred(653, 658, 7);
    blurred.place(grid, 38, 33, 6);
    const auto original = blurred.data;
    for (int y0 = 0; y0 < blurred.h; ++y0)
        for (int x0 = 6; x0 < blurred.w - 6; ++x0) {
            unsigned sum = 0;
            for (int dx = -5; dx <= 5; ++dx)
                sum += original[y0 * blurred.stride + x0 + dx];
            blurred.data[y0 * blurred.stride + x0] = std::uint8_t(sum / 11);
        }
    auto moving = check("motion blur", blurred, data, 20);
    require(stage(moving.symbols[0].trace, "image.filter"), "motion correction diagnosed");
}

void nested(const Grid& outside, const Grid& center) {
    const Bytes data{0xc8, 0x79, 0xd7, 0x93, 0xd7};
    Bytes payload;
    for (int i = 0; i < 776; ++i)
        payload.push_back(std::uint8_t(i * 41 + 99));
    Canvas page(740, 740);
    page.place(outside, 16, 16, 4);
    for (int y = 300; y < 440; ++y)
        for (int x = 300; x < 440; ++x)
            page.data[y * page.stride + x] = 255;
    page.place(center, 339, 339, 3);
    Options flags;
    flags.diagnostics = true;
    auto both = specqr::read_image(page.view(), flags);
    require(both && both.symbols.size() == 2, "centered inset");
    const auto& first = both.symbols[0];
    const auto& second = both.symbols[1];
    require(first.bytes == payload && first.corrected_codewords > 0 && second.bytes == data &&
                stage(second.trace, "image.nested"),
            "two independent nested results");
    flags.strict_padding = true;
    check("inset cannot override padding policy", page, payload, 40, flags);
    // One malformed symbol must not hide a valid neighbour. Only the
    // Segno padding is rejected when the strict policy is enabled.
    Canvas adjacent(690, 405, 11);
    adjacent.place(center, 17, 39, 10);
    adjacent.place(outside, 305, 21, 2);
    auto only = check("strict padding with a neighbour", adjacent, payload, 40, flags);
    require(stage(only.trace, "image.payload_reject"), "corrected, invalid payload diagnosed");
    require(only.symbols.front().corners.front().x > 280, "accepted correct position");
    flags.strict_padding = false;
    auto pair = specqr::read_image(adjacent.view(), flags);
    require(pair && pair.symbols.size() == 2, "compatibility admits both adjacent labels");
    require(std::count_if(pair.symbols.begin(), pair.symbols.end(),
                          [&](const auto& sym) { return sym.noncanonical_padding && sym.bytes == data; }) == 1,
            "only the designated compatibility label is noncanonical");
    flags.limits.max_symbols = 1;
    auto partial = check("nested symbol cap", page, payload, 40, flags);
    require(partial.work_limit_reached, "nested limit indicated");
}
} // namespace

int main(int argc, char** argv) {
    require(argc == 4, "three fixture paths");
    dense(Grid(argv[3], 177));
    small(Grid(argv[1], 21));
    optics(Grid(argv[2], 97));
    nested(Grid(argv[3], 177), Grid(argv[1], 21));
    std::cout << "image_accuracy_tests checks=" << checks << " passed\n";
}
