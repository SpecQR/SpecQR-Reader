// Reproduce the original speed corpus through the public API only.
// Build this same source against each Reader under comparison.
#include <specqr/reader.hpp>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

namespace {
using Bytes = std::vector<std::uint8_t>;

struct Input {
    int version, mask;
    char ec;
    Bytes payload, modules;
};

void read_bytes(Bytes& dest) {
    if (!std::cin.read(reinterpret_cast<char*>(dest.data()), dest.size()))
        throw std::runtime_error("truncated grid input");
}

Input read_grid(int index) {
    Bytes header(5);
    read_bytes(header);
    const int version = header[0], mask = header[2], size = 17 + 4 * version;
    const int length = header[3] + 256 * header[4];
    const char ec = static_cast<char>(header[1]);
    if (version != index / 32 + 1 || ec != "LMQH"[index / 8 % 4] ||
        mask != index % 8 || length != std::max(4, size * size / 40 - 7))
        throw std::runtime_error("unexpected grid header");
    Input input{version, mask, ec, Bytes(length), Bytes(size * size)};
    read_bytes(input.payload);
    read_bytes(input.modules);
    return input;
}

bool matches(const specqr::Symbol& s, const Input& in, bool inverted, bool mirrored) {
    if (s.bytes != in.payload || s.version != in.version || s.ec_level != in.ec ||
        s.mask != in.mask || s.inverted != inverted || s.mirrored != mirrored ||
        s.segments.size() != 1 || s.structured_append.present || s.fnc1 != 0 ||
        s.fnc1_application_indicator != -1 || s.noncanonical_padding)
        return false;
    const auto& segment = s.segments.front();
    return segment.mode == specqr::Mode::byte && segment.bytes == in.payload &&
           segment.eci == -1 && segment.bit_offset == 0 &&
           segment.bit_length == (in.version < 10 ? 12 : 20) + 8 * in.payload.size();
}

void probe(std::mt19937& rng, const Input& in, int index, bool distorted) {
    // Preserve draw order, integer truncation, channel selection and stride.
    const int n = 17 + 4 * in.version;
    const std::size_t scale = distorted ? 4 + rng() % 4 : 2 + index % 4;
    std::size_t width = (n + 8) * scale + rng() % 13;
    std::size_t height = (n + 8) * scale + rng() % 13;
    if (distorted) {
        width += n * scale * .6;
        height += n * scale * .6;
    }
    const std::size_t channels = index % 3 ? 1 : 3;
    const std::size_t stride = width * channels + rng() % 23;
    // The last scanline has no trailing padding.
    Bytes pixels((height - 1) * stride + width * channels, 99);
    const bool inverted = distorted && index % 12 == 0;
    const bool mirrored = distorted && index % 20 == 0;
    const double angle = distorted ? (int(rng() % 100) - 50) * .014 : 0;
    const double a = std::cos(angle), b = std::sin(angle);
    const double dx = distorted ? (int(rng() % 70) - 35) * .006 : 0;
    const double dy = distorted ? (int(rng() % 70) - 35) * .006 : 0;
    for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; ++x) {
            const double xx = (x + .5 - width / 2.0) / scale, yy = (y + .5 - height / 2.0) / scale;
            const double u = a * xx + b * yy, v = -b * xx + a * yy;
            const double d = std::max(.01, 1 + (dx * u + dy * v) / n);
            const int ix = int(std::floor((mirrored ? -u : u) / d + n * .5));
            const int iy = int(std::floor(v / d + n * .5));
            const bool dark = ix >= 0 && iy >= 0 && ix < n && iy < n && in.modules[iy * n + ix];
            unsigned value = dark != inverted ? 0 : 255;
            if (distorted)
                value = unsigned(((dark != inverted ? 20 : 204) + rng() % 50) * (1. - .35 * x / width));
            std::fill_n(pixels.data() + y * stride + x * channels, channels, std::uint8_t(value));
        }
    }

    specqr::Options options;
    options.try_invert = inverted;
    options.diagnostics = true;
    const auto result = specqr::read_image(
        {pixels.data(), width, height, stride, channels, pixels.size()}, options);
    const std::string id = std::string(distorted ? "distorted/" : "clean/") + "v" +
                           std::to_string(in.version) + in.ec + "m" + std::to_string(in.mask);
    if (result.trace.empty() || result.trace.back().stage != "image.work")
        throw std::runtime_error(id + ": missing diagnostics");
    if (result) {
        if (result.symbols.size() != 1 || !matches(result.symbols.front(), in, inverted, mirrored))
            throw std::runtime_error(id + ": unexpected symbol count, bytes or metadata");
    } else if (!result.symbols.empty() ||
               (result.error != specqr::Error::resource_limit && result.error != specqr::Error::not_found)) {
        throw std::runtime_error(id + ": unexpected error or partial response");
    }
    std::cout << id << ' ' << specqr::error_name(result.error) << ' ' << result.work_limit_reached << '\n';
}
} // namespace

int main() try {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    std::mt19937 clean(0xf10cc8ab), distorted(0xf10cc8ab);
    for (int index = 0; index < 1280; ++index) {
        const auto input = read_grid(index);
        probe(clean, input, index, false);
        if (index % 4 == 0) probe(distorted, input, index, true);
    }
    if (std::cin.peek() != std::char_traits<char>::eof() || !std::cout)
        throw std::runtime_error("unexpected trailing data or write failure");
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
