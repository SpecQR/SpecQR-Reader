// Optional, single-threaded companion to benchmark_reader.py. Link statically
// to the Reader being measured. No interposition in the library or normal CLI.
#include "specqr/reader.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <new>
#include <vector>

namespace {
struct alignas(std::max_align_t) Header {
    std::size_t size;
};
std::uint64_t live = 0, high = 0, volume = 0, calls = 0;

void print_bytes(const specqr::Symbol& symbol) {
    std::putchar('"');
    for (auto byte : symbol.bytes) std::printf("%02x", unsigned(byte));
    std::putchar('"');
}

void begin() {
    high = live;
    calls = volume = 0;
}

void report(std::uint64_t start, specqr::Error error, bool limited) {
    // Capture the counters before printing. Include the returned result.
    const auto count = calls, bytes = volume, peak = high - start;
    std::printf("{\"calls\":%llu,\"requested_bytes\":%llu,\"peak_live_bytes\":%llu,"
                "\"error\":\"%s\",\"work_limit_reached\":%s,\"symbols\":[",
                static_cast<unsigned long long>(count), static_cast<unsigned long long>(bytes),
                static_cast<unsigned long long>(peak), specqr::error_name(error), limited ? "true" : "false");
}
} // namespace

// Count ordinary C++ new and new[] requests. The aligned bookkeeping
// header, allocator overhead, input buffer and stack are outside the totals.
void* operator new(std::size_t size) {
    if (size > std::numeric_limits<std::size_t>::max() - sizeof(Header)) throw std::bad_alloc();
    void* storage = std::malloc(sizeof(Header) + std::max<std::size_t>(1, size));
    if (!storage) throw std::bad_alloc();
    auto* header = new (storage) Header{size};
    live += size;
    high = std::max(high, live);
    volume += size;
    ++calls;
    return header + 1;
}

void operator delete(void* pointer) noexcept {
    if (!pointer) return;
    auto* header = static_cast<Header*>(pointer) - 1;
    live -= header->size;
    std::free(header);
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete[](void* pointer) noexcept { ::operator delete(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { ::operator delete(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { ::operator delete(pointer); }

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    std::ifstream input(argv[1], std::ios::binary);
    std::size_t width, height, channels, invert;
    // Private benchmark format. Zero channels means one byte per module.
    if (!(input >> width >> height >> channels >> invert) || input.get() != '\n' ||
        !width || width > 8192 || !height || height > 8192 || width * height > 16777216 ||
        (channels != 0 && channels != 1 && channels != 3) || (!channels && width != height) || invert > 1)
        return 2;
    const auto stride = width * std::max<std::size_t>(1, channels);
    std::vector<std::uint8_t> pixels(height * stride);
    if (!input.read(reinterpret_cast<char*>(pixels.data()), pixels.size()) || input.peek() != EOF) return 2;
    specqr::Options options;
    options.try_invert = invert != 0;
    const auto start = live;
    begin();
    if (channels) {
        const auto result = specqr::read_image({pixels.data(), width, height, stride, channels, pixels.size()}, options);
        report(start, result.error, result.work_limit_reached);
        bool first = true;
        for (const auto& symbol : result.symbols) {
            if (!first) std::putchar(',');
            print_bytes(symbol);
            first = false;
        }
    } else {
        const auto result = specqr::decode_grid({pixels.data(), width, stride, pixels.size()}, options);
        // DecodeResult reports limits through its error only. Match the CLI
        // and Wasm adapters, which reserve the partial-search flag for images.
        report(start, result.error, false);
        if (result) print_bytes(result.symbol);
    }
    if (live != start) {
        std::fputs("Live allocation count in bytes changed after result destruction\n", stderr);
        return 1;
    }
    std::puts("]}");
    return 0;
} catch (const std::bad_alloc&) {
    std::fputs("Allocation probe exhausted memory\n", stderr);
    return 1;
}
