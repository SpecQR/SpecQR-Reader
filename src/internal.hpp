#pragma once
#include "specqr/reader.hpp"
namespace specqr { namespace detail {
// Each public entry point translates allocation failure at its own boundary.
DecodeResult decode_grid_impl(GridView grid, const Options& options);
bool correct_rs(std::vector<std::uint8_t>& block, unsigned parity, unsigned& corrected);
DecodeResult parse_payload(const std::vector<std::uint8_t>& data, int version);
} }
