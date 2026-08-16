#pragma once
// util::comp — DEFLATE / zlib (RFC 1951 / 1950) over the vendored mz core.
// Vector-based C++ API; zero external deps. Engine: comp/mz (pure C).
#include <cstdint>
#include <vector>

namespace util { namespace comp {

// Raw DEFLATE (no header). Returns false on error.
bool inflateRaw (const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out, std::size_t hint = 0);
bool deflateRaw (const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out);

// zlib-wrapped (RFC 1950, 2-byte header + Adler32 trailer).
bool inflateZlib(const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out, std::size_t hint = 0);
bool deflateZlib(const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out);

// gzip-wrapped (RFC 1952: 10-byte header + optional FEXTRA/FNAME/FCOMMENT/FHCRC,
// raw DEFLATE body, CRC32 + ISIZE trailer).  Parses/skips the header fields and
// inflates the body.  When the trailer is present and intact, `out` is truncated
// to the ISIZE length and the CRC32 is verified; a truncated trailer (some
// archive containers store the member without it) is tolerated.  The size hint
// defaults to the trailer's ISIZE when available.  Returns false on error.
bool inflateGzip(const std::uint8_t* src, std::size_t n, std::vector<std::uint8_t>& out, std::size_t hint = 0);

// Convenience overloads.
inline bool inflateRaw (const std::vector<std::uint8_t>& s, std::vector<std::uint8_t>& o, std::size_t h=0){ return inflateRaw (s.data(),s.size(),o,h); }
inline bool deflateRaw (const std::vector<std::uint8_t>& s, std::vector<std::uint8_t>& o){ return deflateRaw (s.data(),s.size(),o); }
inline bool inflateZlib(const std::vector<std::uint8_t>& s, std::vector<std::uint8_t>& o, std::size_t h=0){ return inflateZlib(s.data(),s.size(),o,h); }
inline bool deflateZlib(const std::vector<std::uint8_t>& s, std::vector<std::uint8_t>& o){ return deflateZlib(s.data(),s.size(),o); }
inline bool inflateGzip(const std::vector<std::uint8_t>& s, std::vector<std::uint8_t>& o, std::size_t h=0){ return inflateGzip(s.data(),s.size(),o,h); }

}} // util::comp
