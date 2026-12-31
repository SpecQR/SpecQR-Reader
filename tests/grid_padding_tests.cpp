#include "specqr/reader.hpp"
#include <cassert>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {
std::vector<std::uint8_t> load(const char* path,std::size_t expected_size) {
    std::ifstream input(path);
    std::size_t size=0;
    input>>size;
    assert(size==expected_size);
    std::vector<std::uint8_t> modules;
    for (std::size_t y=0; y<size; ++y) {
        std::string row;
        input>>row;
        assert(row.size()==size);
        for (char c:row) { assert(c=='0' || c=='1'); modules.push_back(static_cast<std::uint8_t>(c-'0')); }
    }
    return modules;
}

void padding(const char* path) {
    constexpr std::size_t size=21;
    auto modules=load(path,size);
    specqr::GridView grid{modules.data(),size,size,modules.size()};
    auto default_result=specqr::decode_grid(grid);
    assert(default_result && default_result.symbol.noncanonical_padding);
    assert(default_result.symbol.trace.empty());
    specqr::Options strict;
    strict.strict_padding=true;
    auto strict_result=specqr::decode_grid(grid,strict);
    assert(!strict_result && strict_result.error==specqr::Error::payload);
    specqr::Options diagnostics;
    diagnostics.diagnostics=true;
    auto traced_result=specqr::decode_grid(grid,diagnostics);
    assert(traced_result && traced_result.symbol.bytes==default_result.symbol.bytes);
    bool compatibility=false;
    for (const auto& event:traced_result.symbol.trace)
        compatibility=compatibility || event.stage=="compatibility";
    assert(compatibility);
}

void dense(const char* path) {
    constexpr std::size_t size=97;
    auto modules=load(path,size);
    const specqr::GridView grid{modules.data(),size,size,modules.size()};
    std::vector<std::uint8_t> expected;
    for(unsigned i=0;i<510;++i) expected.push_back(std::uint8_t(37*i+171));
    specqr::Options options;options.strict_padding=true;options.diagnostics=true;
    const auto clean=specqr::decode_grid(grid,options);
    assert(clean && clean.symbol.bytes==expected && clean.symbol.version==20);
    assert(clean.symbol.ec_level=='M' && clean.symbol.mask==3);
    assert(clean.symbol.format_distance==0 && clean.symbol.corrected_codewords==0);

    // Flip the same bit in both copies of each BCH word. Equal copies
    // still require validation. Damage a data bit in the first codeword too.
    modules[8]^=1;modules[8*size+size-1]^=1;
    modules[size-11]^=1;modules[(size-11)*size]^=1;
    modules.back()^=1;
    const auto repaired=specqr::decode_grid(grid,options);
    assert(repaired && repaired.symbol.bytes==expected);
    assert(repaired.symbol.format_distance==1 && repaired.symbol.corrected_codewords==1);
    bool version_corrected=false;
    for(const auto& event:repaired.symbol.trace)
        if(event.stage=="version" && event.detail=="BCH distance=1") version_corrected=true;
    assert(version_corrected);

    // One intact copy takes precedence over the damaged copy.
    modules[8]^=1;
    const auto one=specqr::decode_grid(grid,options);
    assert(one && one.symbol.bytes==expected && one.symbol.format_distance==0);
    // A different, exact M/0 format word in the second copy must tie
    // with M/3 in the first. Do not silently favor the first copy.
    for(unsigned i=0;i<15;++i) {
        const auto x=i<8?size-1-i:8, y=i<8?8:size-15+i;
        modules[y*size+x]=(0x5412U>>i)&1U;
    }
    assert(!specqr::decode_grid(grid,options));
    modules.back()=2;
    assert(specqr::decode_grid(grid,options).error==specqr::Error::invalid_input);
}
}

int main(int argc, char** argv) {
    assert(argc==3);
    padding(argv[1]);
    dense(argv[2]);
    std::cout<<"Grid padding, BCH and high-density correction assertions passed\n";
}
