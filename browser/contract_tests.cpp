#include "bridge.h"
#include <specqr/reader.hpp>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <new>
#include <string>
#include <vector>

// Deterministic exhaustion exercises errors both inside Reader and while the
// adapter serializes/copies results. No fault hook is shipped in the Wasm ABI.
namespace {
long fail_after = -1;
bool fail_once = false;
}
void* operator new(std::size_t n) {
    if (fail_after == 0) {
        if (fail_once) fail_after = -1;
        throw std::bad_alloc();
    }
    if(fail_after>0)--fail_after;
    if(void* p=std::malloc(n?n:1))return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t n){return ::operator new(n);}
void operator delete(void* p) noexcept {std::free(p);}
void operator delete[](void* p) noexcept {std::free(p);}
void operator delete(void* p,std::size_t) noexcept {std::free(p);}
void operator delete[](void* p,std::size_t) noexcept {std::free(p);}

// Exercise the shared image API in both contract binaries. A one-shot
// failure lets the caller allocate the error result and keep earlier symbols.
static void check_image_allocations(const std::vector<std::uint8_t>& grid) {
    assert(grid.size() == 21 * 21);
    constexpr int side = 49;
    std::vector<std::uint8_t> image(2 * side * side);
    // Two copies at 25/24 pixels per module, each pixel averaged over
    // four subpixel samples. This exercises the magnified fallback.
    auto module = [](int pixel, int offset) {
        return int(std::floor(10.5 + .96 * (pixel - 24 + offset * .25)));
    };
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            int dark = 0;
            for (int dy : {-1, 1})
                for (int dx : {-1, 1}) {
                    const int u = module(x, dx), v = module(y, dy);
                    if (u >= 0 && u < 21 && v >= 0 && v < 21) dark += grid[v * 21 + u];
                }
            const int i = 2 * side * y + x;
            image[i] = image[i + side] = std::uint8_t(255 - 255 * dark / 4);
        }
    const specqr::ImageView view{image.data(), 2 * side, side, 2 * side, 1, image.size()};
    const std::vector<std::uint8_t> expected{0xc8, 0x79, 0xd7, 0x93, 0xd7};
    specqr::Options options;
    options.diagnostics = true;
    // Sweep allocation sites until a full run no longer triggers the fault.
    // Their number and the order of the two symbols can differ across runtimes.
    fail_once = true;
    unsigned partial = 0;
    for (long budget = 0; budget < 4096; ++budget) {
        fail_after = budget;
        const auto result = specqr::read_image(view, options);
        const bool injected = fail_after < 0;
        fail_after = -1;
        bool seen[2] = {};
        for (const auto& symbol : result.symbols) {
            assert(symbol.bytes == expected);
            double x = 0, y = 0;
            for (const auto& p : symbol.corners) {
                x += p.x / 4;
                y += p.y / 4;
            }
            const int index = x >= side;
            assert(!seen[index] && std::abs(x - (24 + index * side)) < 1 && std::abs(y - 24) < 1);
            seen[index] = true;
        }
        if (!injected) {
            assert(result && seen[0] && seen[1] && partial > 0);
            fail_once = false;
            std::cerr << "Image allocation faults=" << budget << ", partial results=" << partial << '\n';
            return;
        }
        assert(result.error == specqr::Error::resource_limit && result.work_limit_reached);
        if (result.symbols.size() == 1) ++partial;
    }
    assert(false && "allocation sweep did not reach a complete run");
}

int main(int argc,char** argv) {
    assert(argc==2);
    std::ifstream in(argv[1]);unsigned n=0;in>>n;
    std::vector<std::uint8_t> grid;std::string row;
    while(in>>row)for(char c:row)grid.push_back(static_cast<std::uint8_t>(c-'0'));
    assert(grid.size()==n*n);
    assert(!specqr_alloc(0));assert(!specqr_alloc(67108865));assert(!specqr_alloc(0xffffffffU));
    auto* input=specqr_alloc(static_cast<std::uint32_t>(grid.size()));assert(input);
    std::memcpy(input,grid.data(),grid.size());
    assert(specqr_live_input_bytes()==grid.size());assert(!specqr_alloc(1));
    specqr_free(input+1);assert(specqr_live_input_bytes()==grid.size());
    const auto length=static_cast<std::uint32_t>(grid.size());
    auto decode=[&](unsigned kind,unsigned flags,unsigned width,const std::uint8_t* pointer,std::uint32_t size){
        return specqr_decode(kind,pointer,size,width,n,n,1,flags,0,0,0);
    };
    assert(std::strstr(decode(0,0,n,input,length),"\"ok\":true"));
    assert(std::strstr(decode(0,0,n,input,length-1),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(0,0,n,input,length+1),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(0,0,n,input+1,length),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(0,0,n,nullptr,length),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(0,0,0xffffffffU,input,length),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(9,0,n,input,length),"\"error\":\"invalid_input\""));
    assert(std::strstr(decode(0,16,n,input,length),"\"error\":\"invalid_input\""));
    unsigned faults=0,successes=0;
    for(long budget=0;budget<512;++budget){
        fail_after=budget;
        const char* result=decode(0,1,n,input,length);
        // No allocating operation is needed to verify a complete fallback.
        assert(result&&std::strlen(result)==specqr_result_size());
        assert(result[0]=='{'&&result[specqr_result_size()-1]=='}');
        fail_after=-1;
        if(std::strstr(result,"\"ok\":true"))++successes;
        else {++faults;assert(std::strstr(result,"\"error\":\"resource_limit\""));}
        std::cout<<result<<'\n'; // Parse each line with an independent JSON parser.
        specqr_release_result();assert(specqr_result_size()==0);
        assert(specqr_live_input_bytes()==length);
    }
    assert(faults>0&&successes>0);
    specqr_free(input);specqr_free(input);specqr_release_result();
    assert(!specqr_live_input_bytes()&&!specqr_result_size());
    check_image_allocations(grid);
    std::cerr<<"{\"fault_injection_cases\":512,\"resource_limit_results\":"<<faults
             <<",\"successful_results\":"<<successes<<",\"live_input_bytes\":"<<specqr_live_input_bytes()
             <<",\"result_bytes\":"<<specqr_result_size()<<",\"contract\":\"passed\"}\n";
}
