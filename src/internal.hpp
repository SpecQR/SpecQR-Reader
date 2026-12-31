#pragma once
#include "specqr/reader.hpp"
namespace specqr { namespace detail {
// Owned by a single public call. Only the function-module map (keyed
// by grid size) contains data reusable across orientation attempts.
struct GridScratch {
    std::vector<std::uint8_t> reserved, words, block, data;
};
// Each public entry point translates allocation failure at its own boundary.
DecodeResult decode_grid_impl(GridView grid, const Options& options, GridScratch& scratch,
                              bool explain_rejection);
bool correct_rs(std::vector<std::uint8_t>& block, unsigned parity, unsigned& corrected);
DecodeResult parse_payload(const std::vector<std::uint8_t>& data, int version);
} }
