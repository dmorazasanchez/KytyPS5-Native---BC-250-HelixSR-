// Discover native handlers from the user's own verified, unpatched executable.
// No native addresses or original machine-code excerpts are shipped in the table.
#include "local_guards.h"
#include "identity.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <vector>
namespace LocalGuards {
namespace {
constexpr uint64_t ids[] = {
#include "native_ids.inc"
};
constexpr size_t count = sizeof(ids)/sizeof(*ids);
static_assert(count == 6827);
constexpr uint64_t text_size = 0x8f692dc;
constexpr size_t block = 1u << 20;
uint64_t get64(const uint8_t* p) {
    uint64_t v = 0;
    for (unsigned i=0; i<8; ++i) v |= uint64_t(p[i]) << (8*i);
    return v;
}
uint32_t get32(const uint8_t* p) {
    uint32_t v = 0;
    for (unsigned i=0; i<4; ++i) v |= uint32_t(p[i]) << (8*i);
    return v;
}
struct Digest {
    uint64_t value = 14695981039346656037ULL;
    void byte(uint8_t b) { value=(value^b)*1099511628211ULL; }
    void number(uint64_t n, unsigned bytes) { for(unsigned i=0;i<bytes;++i) byte(uint8_t(n>>(8*i))); }
    void bytes(const uint8_t* p, size_t n) { for(size_t i=0;i<n;++i) byte(p[i]); }
};
}
bool Generate(uint64_t base, uint64_t size, kk_read_fn source, void* ctx, std::vector<Row>& out) {
    out.clear();
    if (!source || !base || size != text_size || base > std::numeric_limits<uint64_t>::max()-size)
        return false;
    std::vector<uint8_t> buf(block+128);
    std::vector<Row> rows(count);
    std::vector<bool> seen(count);
    size_t matches=0;
    for(uint64_t first=0; first<size; first+=block) {
        const uint64_t last=std::min(first+block,size);
        const uint64_t lo=first>=64?first-64:0, hi=std::min(size,last+64);
        if(source(ctx,base+lo,buf.data(),size_t(hi-lo))) return false;
        // The extra 64 bytes on each side permit both alignment and guard
        // decoding at block boundaries. Cold targets may be elsewhere.
        for(uint64_t pos=first;pos<last && pos+6<=size;++pos) {
            const auto* p=buf.data()+(pos-lo);
            if(p[0]!=0x83 || (p[1]!=0x7b && p[1]!=0x7f) || p[2]!=0x10 || p[3]!=0) continue;
            const size_t avail=size_t(std::min<uint64_t>(hi-pos,20));
            size_t j=4;
            if(avail>=7 && ((p[4]==0x48 && p[5]==0x89 && p[6]==0xfb) ||
                 (p[4]==0x49 && p[5]==0x89 && p[6]>=0xfc))) j+=3;
            else if(avail>=8 && p[4]==0x48 && p[5]==0x89 && p[6]==0x7d && p[7]==0xd0) j+=4;
            int64_t delta=0;
            if(j+2<=avail && p[j]==0x78) {
                delta=std::bit_cast<int8_t>(p[j+1]); j+=2;
            } else if(j+6<=avail && p[j]==0x0f && p[j+1]==0x88) {
                delta=std::bit_cast<int32_t>(get32(p+j+2)); j+=6;
            } else continue;
            const uint64_t end=pos+j;
            if(delta>=0 && end+uint64_t(delta)<size-34) {
                uint64_t cold=end+uint64_t(delta);
                std::array<uint8_t,34> other{};
                const uint8_t* q;
                if(cold>=lo && cold+34<=hi) q=buf.data()+(cold-lo);
                else {
                    if(source(ctx,base+cold,other.data(),other.size())) return false;
                    q=other.data();
                }
                for(size_t k=0;k+10<=34;) {
                    if((q[k]!=0x48 && q[k]!=0x49) || q[k+1]<0xb8 || q[k+1]>0xbf) { ++k; continue; }
                    const uint64_t id=get64(q+k+2);
                    const auto* it=std::lower_bound(std::begin(ids),std::end(ids),id);
                    if(it!=std::end(ids) && *it==id) {
                        size_t i=size_t(it-ids), entries=0;
                        uint64_t entry=0;
                        for(uint64_t a=pos&~uint64_t(15);a<=pos && pos-a<=48;) {
                            if(a+4<=size && buf[a-lo]==0x55 && buf[a-lo+1]==0x48 &&
                               buf[a-lo+2]==0x89 && buf[a-lo+3]==0xe5) { ++entries;entry=a; }
                            if(a<16) break;
                            a-=16;
                        }
                        if(!entries && pos%16==0) { entries=1;entry=pos; }
                        if(entries!=1 || seen[i]) return false;
                        auto& row=rows[i];
                        row.id=id;row.rva=uint32_t(entry);row.guard=uint32_t(pos);
                        row.cold=uint32_t(cold+k);row.len=uint8_t(j);
                        std::memcpy(row.guard_bytes,p,j);
                        std::memcpy(row.cold_bytes,q+k,10);
                        seen[i]=true;++matches;
                    }
                    k+=10;
                }
            }
            // Match Python's nonoverlapping guard regex even for a rejected target.
            pos+=j-1;
        }
    }
    if(matches!=count) return false;
    Digest digest;
    for(const Row& r:rows) {
        digest.number(r.id,8);digest.number(r.rva,4);digest.number(r.guard,4);
        digest.number(r.cold,4);digest.number(r.len,1);
        digest.bytes(r.guard_bytes,r.len);digest.bytes(r.cold_bytes,10);
    }
    if(digest.value!=expected_guard_map) return false;
    out.swap(rows);
    return true;
}
}
