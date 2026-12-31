#include "specqr/reader.hpp"
#include "qr_tables.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <numeric>
#include <utility>

namespace specqr { namespace {
// These ceilings keep a caller-provided Limits object from disabling the
// implementation's allocation/work bounds. No image or codec state is global.
constexpr std::size_t hard_pixels=64u*1024u*1024u, hard_dimension=32768;
constexpr std::size_t hard_candidates=128, hard_attempts=16384;
struct Raster {
    int width=0,height=0;
    std::vector<std::uint8_t> pixels;
    bool at(int x,int y) const { return x>=0 && y>=0 && x<width && y<height && pixels[std::size_t(y)*width+x]!=0; }
};
struct Finder { double x=0,y=0,module=0; unsigned hits=0; };
struct Hypothesis { Finder tl,tr,bl; double rank=0,dimension=0; };
struct Map {
    Point tl,tr,bl;
    double span=1;
    // The inner loop often loads both coefficients in one instruction.
    // Align the pair to keep that load from crossing a page boundary.
    alignas(16) double g=0;
    double h=0;
};
struct Budget { std::size_t attempts=0,maximum=0; std::uint64_t probes=0,probe_max=0; bool clipped=false; };
static double distance(const Finder& a,const Finder& b) { return std::hypot(a.x-b.x,a.y-b.y); }
static double module_dimension(const Finder& a,const Finder& b,double length) {
    // A horizontal/vertical cut through a rotated finder measures a longer
    // chord than the side length. Project back onto its inferred symbol axis.
    const double dx=std::abs(a.x-b.x),dy=std::abs(a.y-b.y);
    const double orientation=std::max(dx,dy)/length;
    return length/(((a.module+b.module)*0.5)*orientation);
}
static bool multiply(std::size_t a,std::size_t b,std::size_t& out) {
    if (b && a>std::numeric_limits<std::size_t>::max()/b) return false;
    out=a*b; return true;
}
static bool ratio(const std::array<int,5>& runs,double& module) {
    const int total=std::accumulate(runs.begin(),runs.end(),0);
    if(total<7) return false;
    module=total/7.0;
    // A cut through a rotated square changes the outer runs most strongly.
    for(int i=0;i<5;++i) {
        const double target=(i==2?3:1)*module;
        if(runs[i]<=0 || std::abs(runs[i]-target)>(i==2?1.30:0.85)*module) return false;
    }
    return true;
}
enum class Direction { horizontal, vertical };
static bool cross(const Raster& r,int x,int y,Direction direction,double expected,double& center,double& module) {
    if(!r.at(x,y)) return false;
    const bool horizontal=direction==Direction::horizontal;
    const int position=horizontal?x:y,extent=horizontal?r.width:r.height;
    const int step=horizontal?1:r.width;
    const auto* origin=r.pixels.data()+std::size_t(y)*r.width+x;
    // Clip both walks to the image before indexing, including the center
    // only in the backward run. A crossing may end at either image edge.
    const int cap=std::min(4096,std::max(5,int(expected*5+3)));
    const int backward=std::min(cap,position+1),forward=std::min(cap,extent-position);
    std::array<int,5> runs{};
    int k=0;
    while(k<backward && origin[-k*step]) {++runs[2];++k;}
    while(k<backward && !origin[-k*step]) {++runs[1];++k;}
    while(k<backward && origin[-k*step]) {++runs[0];++k;}
    int p=1;
    while(p<forward && origin[p*step]) {++runs[2];++p;}
    while(p<forward && !origin[p*step]) {++runs[3];++p;}
    while(p<forward && origin[p*step]) {++runs[4];++p;}
    if(!ratio(runs,module) || module<expected*0.45 || module>expected*2.2) return false;
    center=position+(p-runs[4]-runs[3])-runs[2]/2.0-0.5;
    return true;
}
static void add_finder(std::vector<Finder>& found,Finder f,std::size_t cap,bool& clipped) {
    for(auto& old:found) {
        const double dx=old.x-f.x,dy=old.y-f.y;
        const double small=std::min(old.module,f.module);
        const double radius=std::max(2.0,small*1.7);
        if(std::abs(dx)<radius && std::abs(dy)<radius &&
           std::max(old.module,f.module)<small*2.2 && std::hypot(dx,dy)<radius) {
            const double count=old.hits;
            old.x=(old.x*count+f.x)/(count+1);old.y=(old.y*count+f.y)/(count+1);
            old.module=(old.module*count+f.module)/(count+1);++old.hits; return;
        }
    }
    if(found.size()<cap) found.push_back(f);
    else {
        clipped=true;
        auto weakest=std::min_element(found.begin(),found.end(),[](const Finder& a,const Finder& b){return a.hits<b.hits;});
        if(weakest->hits<2)*weakest=f;
    }
}
static std::vector<Finder> finders(const Raster& r,std::size_t cap,bool& clipped) {
    std::vector<Finder> found;
    found.reserve(cap);
    // The thresholded raster contains only 0 and 1. Search each row for
    // transitions, including a final black run at the right edge.
    for(int y=0;y<r.height;++y) {
        const auto* row=r.pixels.data()+std::size_t(y)*r.width;
        std::array<int,5> runs{};
        int count=0;
        for(int start=0;start<r.width;) {
            // Handle short runs inline, especially on noisy backgrounds.
            constexpr int short_run=5;
            int x=start+1;
            while(x<r.width && x<start+short_run && row[x]==row[start]) ++x;
            if(x==start+short_run && x<r.width) {
                const auto* end=static_cast<const std::uint8_t*>(
                    std::memchr(row+x,1-row[start],r.width-x));
                x=end?int(end-row):r.width;
            }
            runs[4]=x-start;
            if(++count>=5 && row[start]) {
                double m=0;
                if(ratio(runs,m)) {
                    const double cx=x-runs[4]-runs[3]-runs[2]/2.0-0.5;
                    double cy=0,mv=0,refined=0,mh=0;
                    if(cross(r,int(std::round(cx)),y,Direction::vertical,m,cy,mv)
                       && cross(r,int(std::round(cx)),int(std::round(cy)),Direction::horizontal,m,refined,mh))
                        add_finder(found,{refined,cy,(mh+mv)/2,1},cap,clipped);
                }
            }
            for(int k=0;k<4;++k) runs[k]=runs[k+1];
            start=x;
        }
    }
    found.erase(std::remove_if(found.begin(),found.end(),[](const Finder& f){return f.hits<2;}),found.end());
    std::sort(found.begin(),found.end(),[](const Finder&a,const Finder&b){return a.hits>b.hits;});
    return found;
}
struct FinderPair {
    double length, dimension, scale_penalty;
};
static std::vector<Hypothesis> hypotheses(const std::vector<Finder>& f,bool& clipped) {
    if(f.size()<3) return {};
    // Each pair participates in many triples. Store the symmetric quantities
    // once in a triangular table bounded by hard_candidates (128 finders).
    std::vector<FinderPair> pairs;
    pairs.reserve(f.size()*(f.size()-1)/2);
    std::array<double,hard_candidates> hit_bonus;
    for(std::size_t j=0;j<f.size();++j) {
        hit_bonus[j]=std::log(1.0+f[j].hits)*0.25;
        for(std::size_t i=0;i<j;++i) {
            const double length=distance(f[i],f[j]);
            const auto scale=std::minmax(f[i].module,f[j].module);
            pairs.push_back({length,length>0?module_dimension(f[i],f[j],length):0,
                             std::log(scale.second/scale.first)});
        }
    }
    auto pair=[&](std::size_t i,std::size_t j)->const FinderPair& {
        return pairs[j*(j-1)/2+i]; // i < j
    };
    std::vector<Hypothesis> out; out.reserve(256);
    const auto lower_rank=[](const Hypothesis& a,const Hypothesis& b){return a.rank<b.rank;};
    for(std::size_t i=0;i<f.size();++i) for(std::size_t j=i+1;j<f.size();++j) for(std::size_t k=j+1;k<f.size();++k) {
        const double small=std::min({f[i].module,f[j].module,f[k].module});
        const double large=std::max({f[i].module,f[j].module,f[k].module});
        if(small<0.7 || large>small*2.8) continue;
        const Finder* set[]={&f[i],&f[j],&f[k]};
        const FinderPair* edges[]={&pair(i,j),&pair(j,k),&pair(i,k)};
        // Largest ratio = largest module / smallest module. Finders are
        // sorted by decreasing hits, so k always supplies the minimum.
        const double penalty=std::max({edges[0]->scale_penalty,edges[1]->scale_penalty,edges[2]->scale_penalty});

        for(int t=0;t<3;++t) {
            const auto& first=*edges[t];
            const auto& second=*edges[(t+2)%3];
            const double ab=first.length,ac=second.length;
            if(std::min(ab,ac)<small*10 || std::max(ab,ac)>std::min(ab,ac)*2.7) continue;
            const double dim=(first.dimension+second.dimension)*0.5+7;
            if(dim<17 || dim>195) continue;
            const Finder& a=*set[t];
            const Finder& b=*set[(t+1)%3];
            const Finder& c=*set[(t+2)%3];
            const double cosine=((b.x-a.x)*(c.x-a.x)+(b.y-a.y)*(c.y-a.y))/(ab*ac);
            if(std::abs(cosine)>0.85) continue;
            if(out.size()==256) {
                clipped=true;
                // A conservative lower bound: use 2 instead of 3 and
                // omit the nonnegative log term. Equal ranks never replace.
                if(std::abs(cosine)*2+penalty-hit_bonus[k]>=out.front().rank) continue;
            }
            const double rank=std::abs(cosine)*3+std::abs(std::log(ab/ac))+penalty-hit_bonus[k];
            if(out.size()==256 && rank>=out.front().rank) continue;
            const bool swap=(b.x-a.x)*(c.y-a.y)-(b.y-a.y)*(c.x-a.x)<0;
            const Hypothesis candidate{a,swap?c:b,swap?b:c,rank,dim};
            if(out.size()<256) {
                out.push_back(candidate);
            } else {
                std::pop_heap(out.begin(),out.end(),lower_rank);
                out.back()=candidate;
            }
            std::push_heap(out.begin(),out.end(),lower_rank);
        }
    }
    std::sort(out.begin(),out.end(),[](const Hypothesis&a,const Hypothesis&b){return a.rank<b.rank;});
    return out;
}
// The normalized center and the two offsets depend only on the grid
// dimension. Keep the order of operations, including both half-pixel shifts.
struct GridSamples {
    struct Axis { double center,low,high; };
    std::array<Axis,177> axis;
    int size;
    explicit GridSamples(int n):size(n) {
        for(int i=0;i<n;++i) {
            const double center=i+.5,span=n-7;
            axis[i]={(center-3.5)/span,(center-.27-3.5)/span,(center+.27-3.5)/span};
        }
    }
};
struct Projector {
    const Map& m;
    Point a,b;
    explicit Projector(const Map& m):m(m),
        a{(1+m.g)*m.tr.x-m.tl.x,(1+m.g)*m.tr.y-m.tl.y},
        b{(1+m.h)*m.bl.x-m.tl.x,(1+m.h)*m.bl.y-m.tl.y} {}
    bool project(double u,double v,Point& out) const {
        const double d=1+m.g*u+m.h*v;
        if(!std::isfinite(d)||d<.15) return false;
        out.x=(m.tl.x+u*a.x+v*b.x)/d;
        out.y=(m.tl.y+u*a.y+v*b.y)/d;
        return true;
    }
    bool point(double x,double y,Point& out) const {
        return project((x-3.5)/m.span,(y-3.5)/m.span,out)
            && std::isfinite(out.x) && std::isfinite(out.y);
    }
    int pixel(const Raster& r,double u,double v) const {
        Point p;
        if(!project(u,v,p)) return -1;
        // Check before converting. This rejects NaNs as well as samples
        // outside the raster, and truncation then equals floor(p + .5).
        const double x=p.x+.5,y=p.y+.5;
        if(!(x>=0 && y>=0 && x<r.width && y<r.height)) return -1;
        return r.pixels[std::size_t(y)*r.width+std::size_t(x)];
    }
    unsigned errors(const Raster& r,const GridSamples::Axis& u,const GridSamples::Axis& v,bool expected) const {
        return (pixel(r,u.center,v.center)!=expected)
             + (pixel(r,u.low,v.center)!=expected) + (pixel(r,u.high,v.center)!=expected)
             + (pixel(r,u.center,v.low)!=expected) + (pixel(r,u.center,v.high)!=expected);
    }
};
static double pattern_score(const Raster& r,const Map& map,const GridSamples& grid,Budget& budget) {
    const int n=grid.size;
    const Projector projector(map);
    unsigned wrong=0,total=0;
    auto check=[&](int x,int y,bool expected) {
        wrong+=projector.errors(r,grid.axis[x],grid.axis[y],expected);
        total+=5;
    };
    // Each finder and its inner two separators form the same 8 by 8
    // pattern when traversed inward from the three image-grid corners.
    for(int y=0;y<8;++y) for(int x=0;x<8;++x) {
        const bool expected=x<7 && y<7 && (x==0||x==6||y==0||y==6||(x>=2&&x<=4&&y>=2&&y<=4));
        check(x,y,expected);
        check(n-1-x,y,expected);
        check(x,n-1-y,expected);
    }
    for(int t=8;t<n-8;++t) {check(t,6,(t&1)==0);check(6,t,(t&1)==0);}
    if(n>21) for(int y=-2;y<=2;++y) for(int x=-2;x<=2;++x) check(n-7+x,n-7+y,std::abs(x)==2||std::abs(y)==2||(x==0&&y==0));
    budget.probes+=total;
    return total?double(wrong)/total:1;
}
static bool admissible(const Map& m) { return m.g>=-.65&&m.g<=1.2&&m.h>=-.65&&m.h<=1.2&&1+m.g+m.h>.3; }
static Map refine(const Raster& r,Map initial,const GridSamples& grid,Budget& budget,double& score) {
    Map best=initial;score=pattern_score(r,best,grid,budget);
    for(double step: {0.16,0.08,0.04,0.02,0.01}) {
        for(int iteration=0;iteration<3;++iteration) {
            Map next=best;double next_score=score;
            for(int dx=-1;dx<=1;++dx) for(int dy=-1;dy<=1;++dy) {
                if((!dx&&!dy)||budget.probes>=budget.probe_max) continue;
                Map m=best;m.g+=dx*step;m.h+=dy*step;
                if(!admissible(m))continue;
                const double s=pattern_score(r,m,grid,budget);
                if(s+1e-9<next_score) {next=m;next_score=s;}
            }
            if(next_score>=score)break;
            best=next;score=next_score;
        }
    }
    return best;
}
static double alignment_score(const Raster& r,const Map& map,const GridSamples& grid,Budget& budget) {
    const int n=grid.size;
    const Projector projector(map);
    unsigned wrong=0,total=0;
    const auto& centers=detail::alignment_centers[(n-21)/4];
    for(int cy:centers)for(int cx:centers) {
        if(!cx||!cy||(cx==6&&(cy==6||cy==n-7))||(cy==6&&cx==n-7))continue;
        for(int y=-2;y<=2;++y)for(int x=-2;x<=2;++x) {
            const bool expected=std::abs(x)==2||std::abs(y)==2||(x==0&&y==0);
            wrong+=projector.errors(r,grid.axis[cx+x],grid.axis[cy+y],expected);
            total+=5;
        }
    }
    budget.probes+=total;
    return total?double(wrong)/total:1;
}
static Map refine_centers(const Raster& r,Map initial,const GridSamples& grid,Budget& budget,double& score) {
    // Finder scanline centers can be biased by perspective and thresholding.
    // Balance their surrounding patterns against the interior alignment marks,
    // then adjust all eight homography parameters within a small neighborhood.
    // Five scales, at most eight iterations and sixteen neighbors per scale:
    // at most 641 scores, each at most 8445 probes (version 40).
    const double module=(std::hypot(initial.tr.x-initial.tl.x,initial.tr.y-initial.tl.y)
                        +std::hypot(initial.bl.x-initial.tl.x,initial.bl.y-initial.tl.y))/(2*initial.span);
    auto objective=[&](const Map& map){
        const double functional=pattern_score(r,map,grid,budget);
        return (functional+alignment_score(r,map,grid,budget))*.5;
    };
    Map best=initial;score=objective(best);
    for(double step:{.5,.25,.125,.0625,.03125}) {
        for(int iteration=0;iteration<8&&budget.probes<budget.probe_max;++iteration) {
            Map next=best;double next_score=score;
            for(int axis=0;axis<8&&budget.probes<budget.probe_max;++axis)for(int sign:{-1,1}) {
                if(budget.probes>=budget.probe_max)break;
                Map candidate=best;
                double* parameter[]={&candidate.tl.x,&candidate.tl.y,&candidate.tr.x,&candidate.tr.y,
                                     &candidate.bl.x,&candidate.bl.y,&candidate.g,&candidate.h};
                *parameter[axis]+=sign*step*(axis<6?module:.08);
                if(!admissible(candidate)
                   ||std::hypot(candidate.tl.x-initial.tl.x,candidate.tl.y-initial.tl.y)>.75*module
                   ||std::hypot(candidate.tr.x-initial.tr.x,candidate.tr.y-initial.tr.y)>.75*module
                   ||std::hypot(candidate.bl.x-initial.bl.x,candidate.bl.y-initial.bl.y)>.75*module)continue;
                const double candidate_score=objective(candidate);
                if(candidate_score+1e-9<next_score){next=candidate;next_score=candidate_score;}
            }
            if(next_score>=score)break;
            best=next;score=next_score;
        }
    }
    return best;
}
static bool sample(const Raster& r,const Map& map,const GridSamples& grid,std::vector<std::uint8_t>& modules) {
    const int n=grid.size;
    const Projector projector(map);
    modules.resize(std::size_t(n)*n);
    for(int y=0;y<n;++y)for(int x=0;x<n;++x) {
        const int value=projector.pixel(r,grid.axis[x].center,grid.axis[y].center);
        if(value<0)return false;
        modules[std::size_t(y)*n+x]=std::uint8_t(value);
    }
    return true;
}
static bool inside_symbol(const Symbol& symbol,const Finder& point) {
    bool positive=false,negative=false;
    for(unsigned i=0;i<4;++i) {
        const Point a=symbol.corners[i],b=symbol.corners[(i+1)%4];
        const double cross=(b.x-a.x)*(point.y-a.y)-(b.y-a.y)*(point.x-a.x);
        positive=positive||cross>0;negative=negative||cross<0;
    }
    return !(positive&&negative);
}
static bool same_position(const Symbol& old,const Map& map,int n) {
    Point center; if(!Projector(map).point(n/2.0,n/2.0,center))return false;
    const Point a=old.corners[0],b=old.corners[1],c=old.corners[2],d=old.corners[3];
    const double denominator=(c.x-a.x)*(d.y-b.y)-(c.y-a.y)*(d.x-b.x);
    if(std::abs(denominator)<1e-9)return false;
    const double t=((b.x-a.x)*(d.y-b.y)-(b.y-a.y)*(d.x-b.x))/denominator;
    const Point oldcenter{a.x+t*(c.x-a.x),a.y+t*(c.y-a.y)};
    const double side=std::hypot(old.corners[1].x-old.corners[0].x,old.corners[1].y-old.corners[0].y);
    return std::hypot(oldcenter.x-center.x,oldcenter.y-center.y)<std::max(3.0,side*0.22);
}
static bool attempt(const Raster& r,const Map& map,const GridSamples& grid,const Options& options,bool inverted,Budget& budget,ImageResult& result,std::vector<std::uint8_t>& modules) {
    const int n=grid.size;
    if(budget.attempts>=budget.maximum || budget.probes>=budget.probe_max) {budget.clipped=true;return false;}
    for(const auto& symbol:result.symbols) if(same_position(symbol,map,n))return true;
    ++budget.attempts;budget.probes+=std::uint64_t(n)*n;
    if(!sample(r,map,grid,modules))return false;
    Options grid_options=options;grid_options.try_invert=false;
    DecodeResult decoded=decode_grid({modules.data(),std::size_t(n),std::size_t(n),modules.size()},grid_options);
    if(!decoded) {
        if(options.diagnostics&&budget.attempts<=16)result.trace.push_back({"image.grid_reject","dimension="+std::to_string(n)+", g="+std::to_string(map.g)+", h="+std::to_string(map.h)+", error="+error_name(decoded.error)+", "+decoded.message});
        return false;
    }
    Symbol& symbol=decoded.symbol;symbol.inverted=inverted;
    const std::array<Point,4> boundaries={Point{0,0},Point{double(n),0},Point{double(n),double(n)},Point{0,double(n)}};
    const Projector projector(map);
    for(int i=0;i<4;++i) if(!projector.point(boundaries[i].x,boundaries[i].y,symbol.corners[i]))return false;
    if(options.diagnostics) symbol.trace.push_back({"image.sample","dimension="+std::to_string(n)+", projective g="+std::to_string(map.g)+", h="+std::to_string(map.h)});
    result.symbols.push_back(std::move(symbol));return true;
}
// Even the hard limit on pixels fits a 32-bit bin. Independent partial
// histograms avoid a serial increment chain on long runs of one color.
using Histogram=std::array<std::uint32_t,256>;
static Histogram histogram(ImageView gray) {
    Histogram a{};
    // On two-tone rows, count both values without per-pixel updates to
    // shared bins. On seeing a third value, histogram this entire row and
    // the remaining rows normally. No partially counted row is committed.
    std::size_t y=0;
    const auto first=gray.data[0];
    auto second=first;
    for(;y<gray.height;++y) {
        const auto* row=gray.data+y*gray.stride;
        auto occurrences=[&](std::uint8_t value) {
            unsigned count=0;
            for(std::size_t x=0;x<gray.width;++x) count+=row[x]==value;
            return count;
        };
        const unsigned count=occurrences(first);
        if(count!=gray.width) {
            if(first==second) second=*std::find_if(row,row+gray.width,[first](auto v){return v!=first;});
            const unsigned other=occurrences(second);
            if(count+other!=gray.width) break;
            a[second]+=other;
        }
        a[first]+=count;
    }
    if(y==gray.height) return a;
    Histogram b{},c{},d{};
    for(;y<gray.height;++y) {
        const auto* row=gray.data+y*gray.stride;
        std::size_t x=0;
        for(;x+4<=gray.width;x+=4) {
            ++a[row[x]]; ++b[row[x+1]]; ++c[row[x+2]]; ++d[row[x+3]];
        }
        for(;x<gray.width;++x) ++a[row[x]];
    }
    for(std::size_t i=0;i<a.size();++i) a[i]+=b[i]+c[i]+d[i];
    return a;
}
static unsigned otsu(const Histogram& hist,std::size_t count) {
    long double sum=0;for(unsigned i=0;i<256;++i)sum+=static_cast<long double>(i)*hist[i];
    std::size_t left=0;long double leftsum=0,best=-1;unsigned split=127;
    for(unsigned i=0;i<255;++i) {
        left+=hist[i];leftsum+=static_cast<long double>(i)*hist[i];if(!left||left==count)continue;
        const long double a=leftsum/left,b=(sum-leftsum)/(count-left),between=static_cast<long double>(left)*(count-left)*(a-b)*(a-b);
        if(between>best){best=between;split=i;}
    }
    return split;
}
static void global_threshold(ImageView gray,Raster& r,std::uint8_t split,bool invert) {
    for(int y=0;y<r.height;++y) {
        const auto* row=gray.data+std::size_t(y)*gray.stride;
        auto* dst=r.pixels.data()+std::size_t(y)*r.width;
        for(int x=0;x<r.width;++x) dst[x]=(row[x]<=split)!=invert;
    }
}
static bool local_threshold(ImageView gray,Raster& r,int split,int first_light,bool invert) {
    // Start from the global raster of this polarity. Store one summed-area
    // table; the pixel count follows from the clipped rectangle dimensions.
    const int w=r.width,h=r.height;
    constexpr int block=8;
    const int tw=(w+block-1)/block,th=(h+block-1)/block;
    std::vector<std::uint64_t> sums(std::size_t(tw+1)*(th+1),0);
    for(int ty=0;ty<th;++ty)for(int tx=0;tx<tw;++tx){
        unsigned sum=0;
        const int x=tx*block,y=ty*block;
        if(x+block<=w && y+block<=h) {
            for(int i=0;i<block;++i) {
                const auto* row=gray.data+std::size_t(y+i)*gray.stride+x;
                sum=std::accumulate(row,row+block,sum);
            }
        } else {
            for(int i=y;i<std::min(h,y+block);++i) {
                const auto* row=gray.data+std::size_t(i)*gray.stride;
                sum=std::accumulate(row+x,row+std::min(w,x+block),sum);
            }
        }
        const std::size_t p=std::size_t(ty+1)*(tw+1)+tx+1;
        sums[p]=sum+sums[p-1]+sums[p-tw-1]-sums[p-tw-2];
    }
    bool unchanged=true;
    const int radius=std::max(3,std::min(w,h)/(16*block));
    for(int ty=0;ty<th;++ty)for(int tx=0;tx<tw;++tx){
        const int x0=std::max(0,tx-radius),x1=std::min(tw,tx+radius+1),y0=std::max(0,ty-radius),y1=std::min(th,ty+radius+1);
        const auto* top=sums.data()+std::size_t(y0)*(tw+1);
        const auto* bottom=sums.data()+std::size_t(y1)*(tw+1);
        const auto sum=(bottom[x1]-bottom[x0])-(top[x1]-top[x0]);
        const int count=(std::min(w,x1*block)-x0*block)*(std::min(h,y1*block)-y0*block);
        const int cut=int(sum/count)-6;
        // No input intensity lies strictly between split and first_light.
        // In that gap, gray < cut and gray <= split select the same pixels.
        if(split<cut && cut<=first_light) continue;
        unchanged=false;
        for(int y=ty*block;y<std::min(h,(ty+1)*block);++y) {
            const auto* row=gray.data+std::size_t(y)*gray.stride;
            auto* dst=r.pixels.data()+std::size_t(y)*w;
            for(int x=tx*block;x<std::min(w,(tx+1)*block);++x) dst[x]=(row[x]<cut)!=invert;
        }
    }
    return unchanged;
}
} // namespace

ImageResult read_image(ImageView image,const Options& options) {
    ImageResult result;
    auto fail=[&](Error error,const char* message){result.error=error;result.message=message;if(error==Error::resource_limit)result.work_limit_reached=true;return result;};
    std::size_t row=0,pixels=0,last=0;
    if(!image.data||!image.width||!image.height||(image.channels!=1&&image.channels!=3)
       ||!multiply(image.width,image.channels,row)||image.stride<row
       ||!multiply(image.width,image.height,pixels)||!multiply(image.height-1,image.stride,last)
       ||last>std::numeric_limits<std::size_t>::max()-row||last+row>image.data_size)
        return fail(Error::invalid_input,"invalid image extent, channel count, stride, or buffer size");
    if(image.width>std::min(options.limits.max_dimension,hard_dimension)||image.height>std::min(options.limits.max_dimension,hard_dimension)
       ||pixels>std::min(options.limits.max_pixels,hard_pixels)||!options.limits.max_candidates||!options.limits.max_symbols||!options.limits.max_grid_attempts)
        return fail(Error::resource_limit,"image dimensions, pixel count, or work limits exceeded");
    if(image.width<21||image.height<21)return fail(Error::not_found,"image is smaller than a Model 2 module grid");
    try {
        const int w=int(image.width),h=int(image.height);
        ImageView gray=image;
        std::vector<std::uint8_t> luminance;
        if(image.channels==3) {
            luminance.resize(pixels);
            for(int y=0;y<h;++y) {
                const auto* rgb=image.data+std::size_t(y)*image.stride;
                auto* dst=luminance.data()+std::size_t(y)*w;
                for(int x=0;x<w;++x)
                    dst[x]=std::uint8_t((77u*rgb[3*x]+150u*rgb[3*x+1]+29u*rgb[3*x+2]+128u)/256u);
            }
            gray={luminance.data(),image.width,image.height,image.width,1,pixels};
        }
        const auto hist=histogram(gray);
        const bool uniform=hist[gray.data[0]]==pixels;
        const unsigned split=otsu(hist,pixels);
        unsigned first_light=split+1;
        while(first_light<256 && !hist[first_light]) ++first_light;
        Budget budget;budget.maximum=std::min(options.limits.max_grid_attempts,hard_attempts);
        budget.probe_max=std::min<std::uint64_t>(256000000,4000000+std::uint64_t(budget.maximum)*65536);
        const std::size_t symbol_limit=std::min<std::size_t>(options.limits.max_symbols,1024);
        const std::size_t candidate_limit=std::min(options.limits.max_candidates,hard_candidates);
        std::vector<std::uint8_t> modules;
        Raster r{w,h,std::vector<std::uint8_t>(uniform?0:pixels)};
        std::vector<Finder> found;
        std::vector<Hypothesis> guesses;
        bool candidate_clipped=false;
        bool stop=false;
        for(int polarity=0;polarity<(options.try_invert?2:1)&&!stop;++polarity)for(int local=0;local<2&&!stop;++local){
            // Only reuse finder data for a provably identical raster. Replay
            // the search with its original diagnostics and shared work limits.
            bool reuse=uniform;
            if(!uniform) {
                if(local) reuse=local_threshold(gray,r,split,first_light,polarity!=0);
                else global_threshold(gray,r,std::uint8_t(split),polarity!=0);
            }
            if(!reuse) {
                candidate_clipped=false;
                found=finders(r,candidate_limit,candidate_clipped);
                guesses=hypotheses(found,candidate_clipped);
            }
            if(candidate_clipped)result.work_limit_reached=true;
            if(options.diagnostics)result.trace.push_back({"image.finders",std::string(local?"local":"global")+(polarity?" inverted":"")+": candidates="+std::to_string(found.size())+", triples="+std::to_string(guesses.size())+(candidate_clipped?", candidate cap reached":"")});
            if(options.diagnostics)for(const auto& finder:found)result.trace.push_back({"image.finder","x="+std::to_string(finder.x)+", y="+std::to_string(finder.y)+", module="+std::to_string(finder.module)+", hits="+std::to_string(finder.hits)});
            for(const auto& guess:guesses){
                bool covered=false;
                for(const auto& symbol:result.symbols)if(inside_symbol(symbol,guess.tl)||inside_symbol(symbol,guess.tr)||inside_symbol(symbol,guess.bl)){covered=true;break;}
                if(covered)continue;
                if(budget.attempts>=budget.maximum||budget.probes>=budget.probe_max){budget.clipped=true;stop=true;break;}
                const int version=std::max(1,std::min(40,int(std::round((guess.dimension-17)/4))));
                bool decoded=false;
                for(int delta:{0,-1,1,-2,2,-3,3}){
                    const int v=version+delta;if(v<1||v>40)continue;const int n=17+4*v;
                    Map base{{guess.tl.x,guess.tl.y},{guess.tr.x,guess.tr.y},{guess.bl.x,guess.bl.y},double(n-7),0,0};
                    for(const auto& symbol:result.symbols)if(same_position(symbol,base,n)){decoded=true;break;}
                    if(decoded)break;
                    const GridSamples grid(n);
                    const double affine_score=pattern_score(r,base,grid,budget);
                    if(affine_score<.24&&attempt(r,base,grid,options,polarity!=0,budget,result,modules)){decoded=true;break;}
                    Map seeded=base;
                    seeded.g=std::pow(guess.tl.module/guess.tr.module,2.0/3)-1;
                    seeded.h=std::pow(guess.tl.module/guess.bl.module,2.0/3)-1;
                    double projective_score=1;Map improved=refine(r,seeded,grid,budget,projective_score);
                    if(projective_score<.22&&attempt(r,improved,grid,options,polarity!=0,budget,result,modules)){decoded=true;break;}
                    if(std::abs(seeded.g)+std::abs(seeded.h)>.04){
                        double alternate_score=1;Map alternate=refine(r,base,grid,budget,alternate_score);
                        if(alternate_score<.22&&attempt(r,alternate,grid,options,polarity!=0,budget,result,modules)){decoded=true;break;}
                        if(alternate_score<projective_score){improved=alternate;projective_score=alternate_score;}
                    }
                    // Spend the extra search only on a promising failed geometry,
                    // once per dimension, and retain the ordinary grid acceptance.
                    if(n>21&&projective_score<.12&&budget.attempts<budget.maximum&&budget.probes<budget.probe_max){
                        double center_score=1;Map centered=refine_centers(r,improved,grid,budget,center_score);
                        if(options.diagnostics)result.trace.push_back({"image.refine_centers","dimension="+std::to_string(n)
                            +", balanced pattern score="+std::to_string(center_score)});
                        if(center_score<.12&&attempt(r,centered,grid,options,polarity!=0,budget,result,modules)){decoded=true;break;}
                    }
                    if(budget.attempts>=budget.maximum||budget.probes>=budget.probe_max){budget.clipped=true;stop=true;break;}
                }
                if(result.symbols.size()>=symbol_limit){result.work_limit_reached=true;stop=true;break;}
            }
        }
        if(options.diagnostics)result.trace.push_back({"image.work","grid attempts="+std::to_string(budget.attempts)+", sample probes="+std::to_string(budget.probes)});
        result.work_limit_reached=result.work_limit_reached||budget.clipped;
        if(result.symbols.empty())return fail(result.work_limit_reached?Error::resource_limit:Error::not_found,result.work_limit_reached?"image search budget or candidate cap exhausted":"no decodable Model 2 symbol found");
        result.error=Error::none;
        if(budget.clipped)result.message="symbols decoded; image search budget exhausted before completion";
        else if(result.symbols.size()>=symbol_limit)result.message="symbol limit reached; additional symbols may be present";
        else if(result.work_limit_reached)result.message="symbols decoded; finder or hypothesis cap truncated search";
        return result;
    } catch(const std::bad_alloc&) {return fail(Error::resource_limit,"image allocation failed");}
}
} // namespace specqr
