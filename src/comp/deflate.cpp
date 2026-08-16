#include "deflate.h"
#include <cstdint>
#include "mz/mz.h"

namespace util { namespace comp {

// inflate has no length prefix; caller supplies a size hint, we grow on overflow.
static bool inflate_impl(int (*fn)(const std::uint8_t*,std::uint32_t,std::uint8_t*,std::uint32_t,std::uint32_t*),
                         const std::uint8_t* src, std::size_t n,
                         std::vector<std::uint8_t>& out, std::size_t hint) {
    if (n > 0xFFFFFFFFull) return false;
    std::size_t cap = hint ? hint : (n < 4096 ? n*8 + 64 : n*4);
    if (cap < 64) cap = 64;
    for (int tries = 0; tries < 24; ++tries) {
        out.resize(cap);
        std::uint32_t got = 0;
        int r = fn(src, (std::uint32_t)n, out.data(), (std::uint32_t)cap, &got);
        if (r == 0) { out.resize(got); return true; }
        if (cap > 0x40000000u) break;           // ~1 GiB ceiling
        cap *= 2;                                // -1 usually = dst too small; grow + retry
    }
    out.clear();
    return false;
}

bool inflateRaw (const std::uint8_t* s, std::size_t n, std::vector<std::uint8_t>& o, std::size_t h){ return inflate_impl(mz_inflate, s, n, o, h); }
bool inflateZlib(const std::uint8_t* s, std::size_t n, std::vector<std::uint8_t>& o, std::size_t h){ return inflate_impl(mz_zlib_inflate, s, n, o, h); }

static bool deflate_impl(int (*fn)(const std::uint8_t*,std::uint32_t,std::uint8_t*,std::uint32_t,std::uint32_t*),
                         const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out) {
    if (n > 0xFFFFFFFFull) return false;
    std::uint32_t bound = mz_deflate_bound((std::uint32_t)n);
    out.resize(bound);
    std::uint32_t got = 0;
    if (fn(src, (std::uint32_t)n, out.data(), bound, &got) != 0) { out.clear(); return false; }
    out.resize(got);
    return true;
}

bool deflateRaw (const std::uint8_t* s, std::size_t n, std::vector<std::uint8_t>& o){ return deflate_impl(mz_deflate, s, n, o); }
bool deflateZlib(const std::uint8_t* s, std::size_t n, std::vector<std::uint8_t>& o){ return deflate_impl(mz_zlib_deflate, s, n, o); }

// RFC 1952. Header: ID1=0x1F ID2=0x8B CM=8 FLG MTIME(4) XFL OS, then optional
// FEXTRA (XLEN + data), FNAME (NUL-terminated), FCOMMENT (NUL-terminated),
// FHCRC (2). Body is raw DEFLATE. Trailer: CRC32(4) + ISIZE(4), both LE.
bool inflateGzip(const std::uint8_t* s, std::size_t n, std::vector<std::uint8_t>& o, std::size_t hint){
    o.clear();
    if(n < 18) return false;                          // 10 header + trailer 8 is the floor
    if(s[0]!=0x1F || s[1]!=0x8B || s[2]!=8) return false;
    const std::uint8_t flg = s[3];
    if(flg & 0xE0) return false;                       // reserved bits must be zero
    std::size_t p = 10;
    if(flg & 0x04){                                   // FEXTRA
        if(p+2 > n) return false;
        std::size_t xlen = (std::size_t)s[p] | ((std::size_t)s[p+1]<<8); p += 2;
        if(xlen > n-p) return false;
        p += xlen;
    }
    if(flg & 0x08){                                   // FNAME
        while(p < n && s[p]) ++p;
        if(p >= n) return false;
        ++p;
    }
    if(flg & 0x10){                                   // FCOMMENT
        while(p < n && s[p]) ++p;
        if(p >= n) return false;
        ++p;
    }
    if(flg & 0x02){                                   // FHCRC
        if(p+2 > n) return false;
        p += 2;
    }
    if(p > n) return false;

    // Trailer is optional in some container-embedded members; use it when the
    // full 8 bytes are present after a non-empty body.
    bool haveTrailer = (n - p) >= 8 + 1;
    std::size_t bodyLen = haveTrailer ? (n - p - 8) : (n - p);
    std::uint32_t isize = 0, wantCrc = 0;
    if(haveTrailer){
        const std::uint8_t* t = s + p + bodyLen;
        wantCrc = (std::uint32_t)t[0] | ((std::uint32_t)t[1]<<8) | ((std::uint32_t)t[2]<<16) | ((std::uint32_t)t[3]<<24);
        isize   = (std::uint32_t)t[4] | ((std::uint32_t)t[5]<<8) | ((std::uint32_t)t[6]<<16) | ((std::uint32_t)t[7]<<24);
    }
    const std::size_t useHint = hint ? hint : (haveTrailer && isize ? (std::size_t)isize : 0);
    if(!inflate_impl(mz_inflate, s + p, bodyLen, o, useHint)) return false;

    if(haveTrailer){
        // ISIZE is the uncompressed length mod 2^32; trust it to trim any slack
        // the grow-and-retry inflate may have left, then verify CRC32.
        if(isize <= o.size()) o.resize(isize);
        if(mz_crc32(o.data(), (std::uint32_t)o.size()) != wantCrc){ o.clear(); return false; }
    }
    return true;
}

}} // util::comp
