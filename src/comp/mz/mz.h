/*
 * mz.h — minimal DEFLATE / zlib / PKZIP, pure C, zero deps.
 *
 *   Raw RFC 1951 DEFLATE  : mz_inflate / mz_deflate
 *   RFC 1950 zlib wrap    : mz_zlib_inflate / mz_zlib_deflate
 *   Checksums             : mz_adler32, mz_crc32
 *   PKZIP container reader: mz_zip_*
 *
 * Returns 0 on success and -1 on any error unless documented otherwise.
 * Targets WinXP+ (i686-w64-mingw32). C linkage; safe to include from C++.
 */
#ifndef MZ_H
#define MZ_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef _WIN32
#  include <wchar.h>
#endif

/* ===== compression ====================================================== */

int mz_inflate(const uint8_t *src, uint32_t src_len,
               uint8_t *dst, uint32_t dst_max, uint32_t *dst_len);

int mz_deflate(const uint8_t *src, uint32_t src_len,
               uint8_t *dst, uint32_t dst_max, uint32_t *dst_len);

/* zlib wrap. mz_zlib_inflate returns -2 on Adler32 mismatch. */
int mz_zlib_inflate(const uint8_t *src, uint32_t src_len,
                    uint8_t *dst, uint32_t dst_max, uint32_t *dst_len);
int mz_zlib_deflate(const uint8_t *src, uint32_t src_len,
                    uint8_t *dst, uint32_t dst_max, uint32_t *dst_len);

/* Conservative upper bound for mz_deflate / mz_zlib_deflate output. */
uint32_t mz_deflate_bound(uint32_t src_len);

uint32_t mz_adler32(const uint8_t *data, uint32_t len);
uint32_t mz_crc32  (const uint8_t *data, uint32_t len);

/* ===== zip reader ======================================================= */

typedef struct mz_zip mz_zip;

/* Open from caller-owned memory. The buffer must outlive the mz_zip. */
mz_zip *mz_zip_open_mem  (const uint8_t *data, uint32_t size);

/* Open from a path; the file is memory-mapped read-only for the lifetime
 * of the mz_zip handle. */
mz_zip *mz_zip_open_file (const char    *path);   /* CP_ACP-decoded */
#ifdef _WIN32
mz_zip *mz_zip_open_filew(const wchar_t *path);
#endif

void    mz_zip_close(mz_zip *z);

/* Number of central-directory entries (includes directory placeholders). */
int mz_zip_count(const mz_zip *z);

/* Locate by exact name (paths use '/'). Returns -1 if not found.
 * If ignore_case != 0, ASCII case is folded for the compare. */
int mz_zip_locate(const mz_zip *z, const char *name, int ignore_case);

const char *mz_zip_entry_name  (const mz_zip *z, int idx);
uint32_t    mz_zip_entry_size  (const mz_zip *z, int idx);   /* uncompressed */
uint32_t    mz_zip_entry_csize (const mz_zip *z, int idx);   /* compressed   */
int         mz_zip_entry_method(const mz_zip *z, int idx);   /* 0=stored, 8=deflate */
int         mz_zip_entry_is_dir(const mz_zip *z, int idx);
uint32_t    mz_zip_entry_crc32 (const mz_zip *z, int idx);

/* Decompress an entry into a caller buffer. Writes byte count to *dst_len. */
int mz_zip_extract(const mz_zip *z, int idx,
                   uint8_t *dst, uint32_t dst_max, uint32_t *dst_len);

/* Decompress into a freshly malloc'd buffer of size (uncompressed + 1).
 * The trailing byte is set to 0 so the result is safe to hand to a mutable
 * XML/text parser without further copying. Caller free()s *out_data. */
int mz_zip_extract_alloc(const mz_zip *z, int idx,
                         uint8_t **out_data, uint32_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* MZ_H */
