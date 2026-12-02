/* scar — file carver built on sfile's format table.
 *
 *   scar [-o outdir] [-m max-bytes] <image>
 *
 * Scans a raw disk image (or any file) for the magic bytes sfile knows
 * about — all 831 formats in src/formats.h — and carves out the files it
 * finds. Each recovered file is written to the output directory as
 * <offset>.<ext> (offset = decimal byte offset in the image, zero-padded)
 * and listed in a report: offset, format, size, confidence, how the end
 * was found, and the output filename. The same report is printed to
 * stdout and written to <outdir>/report.txt.
 *
 * How the end of a file is found, in order of preference:
 *   1. Structure walk (high confidence): PNG chunk walk, JPEG marker
 *      walk, GIF block walk, ZIP local-header walk + EOCD, gzip inflate.
 *      The walk either lands exactly on the end or fails cleanly.
 *   2. Footer scan (medium confidence): the trailer from footers.h is
 *      searched for (PDF %%EOF, PNG IEND, ZIP EOCD) when the walk fails
 *      on a damaged file.
 *   3. Next-header / EOF fallback (low confidence): the file runs until
 *      the next recognised header, or the end of the image, capped at
 *      -m (default 512 MiB). Used for formats with no footer and for
 *      files truncated by the end of the image. The scan for the next
 *      header starts after the bytes the structure walk already
 *      validated as this file's own, and a candidate header only counts
 *      if it sizes plausibly itself (or has a >= 4 byte magic) — a
 *      file's own data is full of byte sequences that are somebody
 *      else's magic (a JFIF header contains the ICO magic 00 00 01 00).
 *
 * After a file is carved, scanning resumes at its end — bytes inside a
 * recovered file are never re-scanned, so an embedded header (a JPEG
 * thumbnail inside a PNG's metadata, say) does not produce a second,
 * bogus carve. A header that fails structural validation is skipped by
 * one byte, so random data that happens to contain magic bytes (a 2-byte
 * gzip magic occurs about once per 64 KiB of random data) costs nothing
 * but a rejected inflate attempt.
 *
 * Exit codes: 0 = at least one file carved, 1 = usage error,
 * 2 = image unreadable, 3 = nothing found.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "formats.h"
#include "footers.h"

#define SCAR_VERSION "1.0"
#define DEFAULT_MAX (512ull * 1024 * 1024)   /* 512 MiB per carved file */

static const char *prog;
static uint64_t opt_max = DEFAULT_MAX;
static const char *opt_outdir = "carved";
static int opt_quiet = 0;

/* ---- little/big-endian readers ---- */
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint16_t rd16be(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd32le(const uint8_t *p) {
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t rd32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Sizer return convention: >= 0 exact size, -1 structurally invalid
   (reject the candidate), -2 truncated by end of image (fall back to
   next-header/EOF with low confidence). On -2, *consumed (when non-NULL)
   is set to how many leading bytes the walk validated as belonging to
   this file, so the fallback scan starts after the file's own structure
   instead of inside it — a JPEG's APP0 segment, for example, contains
   the byte sequence 00 00 01 00, which is a real ICO magic, and scanning
   for the next header from the file start would cut a truncated JPEG
   short at its own JFIF header. */
enum { SZ_NONE = 0, SZ_PNG, SZ_JPEG, SZ_GIF, SZ_ZIP, SZ_PDF, SZ_GZIP };

static int sizer_for(const SFormat *f)
{
    const char *e = f->ext;
    if (!e) return SZ_NONE;
    if (strcasecmp(e, ".PNG") == 0)  return SZ_PNG;
    if (strcasecmp(e, ".JPEG") == 0 || strcasecmp(e, ".JPG") == 0) return SZ_JPEG;
    if (strcasecmp(e, ".GIF") == 0)  return SZ_GIF;
    if (strcasecmp(e, ".ZIP") == 0)  return SZ_ZIP;
    if (strcasecmp(e, ".PDF") == 0)  return SZ_PDF;
    if (strcasecmp(e, ".GZ") == 0)   return SZ_GZIP;
    return SZ_NONE;
}

/* ---- first-byte index over the format table ---- */
static const SFormat **idx[256];
static int nidx[256];

static void build_index(void)
{
    int cnt[256] = { 0 };
    for (int i = 0; i < sfile_nformats; i++) {
        const SFormat *f = &sfile_formats[i];
        if (f->magic_off != 0 || f->magic_len == 0) continue;
        cnt[(uint8_t)f->magic[0]]++;
    }
    for (int b = 0; b < 256; b++) {
        idx[b] = malloc(sizeof(*idx[b]) * (cnt[b] + 1));
        if (!idx[b]) { fprintf(stderr, "%s: out of memory\n", prog); exit(2); }
        nidx[b] = 0;
    }
    for (int i = 0; i < sfile_nformats; i++) {
        const SFormat *f = &sfile_formats[i];
        if (f->magic_off != 0 || f->magic_len == 0) continue;
        int b = (uint8_t)f->magic[0];
        idx[b][nidx[b]++] = f;
    }
}

/* Best format whose magic matches at p: longest magic wins; on a tie a
   format scar knows how to size wins over one it can only bound. */
static const SFormat *match_at(const uint8_t *p, uint64_t avail)
{
    const SFormat *best = NULL;
    for (int i = 0; i < nidx[p[0]]; i++) {
        const SFormat *f = idx[p[0]][i];
        if (f->magic_len > avail) continue;
        if (memcmp(p, f->magic, f->magic_len) != 0) continue;
        if (!best || f->magic_len > best->magic_len ||
            (f->magic_len == best->magic_len &&
             sizer_for(f) != SZ_NONE && sizer_for(best) == SZ_NONE))
            best = f;
    }
    return best;
}

/* A header is worth carving on if scar can size it exactly (any magic
   length — gzip's magic is only 2 bytes, but inflate validates it) or
   its magic is at least 3 bytes long (a 2-byte magic in random data is
   a false positive every ~64 KiB; 3 bytes is ~1 in 16M). */
static int plausible_header(const SFormat *f)
{
    return f && (f->magic_len >= 3 || sizer_for(f) != SZ_NONE);
}

/* ---- structure walkers (one per format with a computable end) ---- */

/* PNG: walk chunks (length + type + data + CRC) until IEND.
   First chunk must be IHDR. */
static int64_t png_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 8 + 12 + 13 || memcmp(p + 12, "IHDR", 4) != 0) return -1;
    uint64_t pos = 8;
    while (pos + 12 <= avail) {
        uint32_t len = rd32be(p + pos);
        if (len > avail - pos - 12) {
            if (consumed) *consumed = pos;   /* chunk data runs past EOF */
            return -2;
        }
        int is_iend = memcmp(p + pos + 4, "IEND", 4) == 0;
        pos += 12 + (uint64_t)len;
        if (is_iend) return (int64_t)pos;
    }
    if (consumed) *consumed = pos;   /* ran out mid-chunk-table */
    return -2;
}

/* JPEG: walk markers. Standalone markers (RSTn, TEM) have no length;
   every other segment carries a 2-byte big-endian length that includes
   itself. SOS scan data is skipped byte-by-byte: 0xFF00 is an escaped
   literal, 0xFFD0-0xFFD7 are restart markers, anything else after 0xFF
   starts the next marker. */
static int64_t jpeg_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 4 || p[0] != 0xFF || p[1] != 0xD8 || p[2] != 0xFF) return -1;
    uint64_t pos = 2;
    while (pos + 1 < avail) {
        if (p[pos] != 0xFF) return -1;   /* expected a marker prefix */
        uint64_t m = pos + 1;
        while (m < avail && p[m] == 0xFF) m++;   /* fill bytes */
        if (m >= avail) {
            if (consumed) *consumed = pos;
            return -2;
        }
        uint8_t marker = p[m];
        if (marker == 0xD9) return (int64_t)(m + 1);   /* EOI */
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) {
            pos = m + 1;   /* standalone marker */
            continue;
        }
        if (m + 2 >= avail) {
            if (consumed) *consumed = m;
            return -2;
        }
        uint32_t seglen = rd16be(p + m + 1);
        if (seglen < 2) return -1;
        if (marker == 0xDA) {   /* SOS: skip entropy-coded scan data */
            uint64_t s = m + 1 + seglen;
            if (s >= avail) {
                if (consumed) *consumed = avail;   /* rest is scan data */
                return -2;
            }
            uint64_t i = s;
            int found = 0;
            while (i + 1 < avail) {
                if (p[i] != 0xFF) { i++; continue; }
                uint8_t n = p[i + 1];
                if (n == 0x00) { i += 2; continue; }          /* escaped FF */
                if (n >= 0xD0 && n <= 0xD7) { i += 2; continue; } /* restart */
                if (n == 0xFF) { i += 1; continue; }          /* fill */
                pos = i; found = 1; break;                    /* next marker */
            }
            if (!found) {
                if (consumed) *consumed = s;   /* scan data runs to EOF */
                return -2;
            }
            continue;
        }
        pos = m + 1 + seglen;
    }
    if (consumed) *consumed = pos;
    return -2;
}

/* GIF: skip sub-blocks (size byte, data, 0 terminates). */
static int gif_skip_subblocks(const uint8_t *p, uint64_t avail, uint64_t *pos)
{
    while (*pos < avail) {
        uint8_t n = p[*pos];
        if (n == 0) { (*pos)++; return 1; }
        if (n > avail - *pos - 1) return 0;
        *pos += 1 + n;
    }
    return 0;
}

static int64_t gif_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 13) return -2;
    if (memcmp(p, "GIF87a", 6) != 0 && memcmp(p, "GIF89a", 6) != 0) return -1;
    uint64_t pos = 13;   /* header 6 + logical screen descriptor 7 */
    uint8_t packed = p[10];
    if (packed & 0x80) {
        uint64_t gct = 3ull * (1u << ((packed & 0x07) + 1));
        if (gct > avail - pos) {
            if (consumed) *consumed = 13;
            return -2;
        }
        pos += gct;
    }
    while (pos < avail) {
        uint64_t block_start = pos;
        uint8_t b = p[pos];
        if (b == 0x3B) return (int64_t)(pos + 1);   /* trailer */
        if (b == 0x2C) {   /* image descriptor */
            if (pos + 10 > avail) {
                if (consumed) *consumed = block_start;
                return -2;
            }
            uint8_t ipacked = p[pos + 9];
            pos += 10;
            if (ipacked & 0x80) {
                uint64_t lct = 3ull * (1u << ((ipacked & 0x07) + 1));
                if (lct > avail - pos) {
                    if (consumed) *consumed = block_start;
                    return -2;
                }
                pos += lct;
            }
            if (pos >= avail) {
                if (consumed) *consumed = block_start;
                return -2;
            }
            pos += 1;   /* LZW minimum code size */
            if (!gif_skip_subblocks(p, avail, &pos)) {
                if (consumed) *consumed = block_start;
                return -2;
            }
        } else if (b == 0x21) {   /* extension */
            if (pos + 2 > avail) {
                if (consumed) *consumed = block_start;
                return -2;
            }
            pos += 2;
            if (!gif_skip_subblocks(p, avail, &pos)) {
                if (consumed) *consumed = block_start;
                return -2;
            }
        } else {
            return -1;   /* unknown block type: not a GIF */
        }
    }
    if (consumed) *consumed = pos;
    return -2;
}

/* ZIP: validate one EOCD candidate — central directory offset + size
   must land exactly on the EOCD itself, and the comment must fit. */
static int64_t zip_eocd_end(const uint8_t *p, uint64_t avail, uint64_t from)
{
    int64_t e;
    while ((e = scar_find_bytes(p, avail, FOOT_ZIP_EOCD, 4, from)) >= 0) {
        if ((uint64_t)e + 22 > avail) return -2;
        uint32_t cd_size = rd32le(p + e + 12);
        uint32_t cd_off  = rd32le(p + e + 16);
        uint16_t comment = rd16le(p + e + 20);
        uint64_t end = (uint64_t)e + 22 + comment;
        if ((uint64_t)cd_off + cd_size == (uint64_t)e && end <= avail)
            return (int64_t)end;
        from = (uint64_t)e + 1;   /* stray PK\x05\x06 in file data: keep looking */
    }
    return -1;
}

/* ZIP: walk local file headers, then expect the central directory and
   EOCD. Entries with the data-descriptor flag (bit 3) carry no sizes in
   the header, so the data is skipped by scanning for the next PK
   signature. Returns the EOCD end, -1 if invalid, -2 if truncated. */
static int64_t zip_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 30) return -2;
    if (rd16le(p + 4) > 63) return -1;              /* version needed */
    uint16_t method = rd16le(p + 8);
    if (method > 99) return -1;                     /* unknown method */
    uint64_t pos = 0;
    int entries = 0;
    while (1) {
        uint64_t entry_start = pos;
        if (pos + 30 > avail) {
            if (consumed) *consumed = pos;
            return entries ? -2 : -1;
        }
        if (memcmp(p + pos, "PK\x03\x04", 4) != 0) break;
        uint16_t flags   = rd16le(p + pos + 6);
        uint32_t csize   = rd32le(p + pos + 18);
        uint16_t fnlen   = rd16le(p + pos + 26);
        uint16_t extralen = rd16le(p + pos + 28);
        pos += 30 + fnlen + extralen;
        if (pos > avail) {
            if (consumed) *consumed = entry_start;
            return -2;
        }
        entries++;
        if (flags & 0x08) {
            /* sizes unknown: scan for the next local header, central
               directory or EOCD signature (data descriptors in between
               are skipped over, they sit just before the signature). */
            int64_t nx = -1;
            uint64_t s = pos;
            while (s + 4 <= avail) {
                if (memcmp(p + s, "PK\x03\x04", 4) == 0 ||
                    memcmp(p + s, "PK\x01\x02", 4) == 0 ||
                    memcmp(p + s, "PK\x05\x06", 4) == 0) { nx = (int64_t)s; break; }
                s++;
            }
            if (nx < 0) {
                if (consumed) *consumed = pos;
                return -2;
            }
            pos = (uint64_t)nx;
            continue;
        }
        if (csize > avail - pos) {
            if (consumed) *consumed = pos;   /* compressed data truncated */
            return -2;
        }
        pos += csize;
    }
    if (!entries) return -1;
    int64_t eocd = zip_eocd_end(p, avail, pos);
    if (eocd >= 0) return eocd;
    if (consumed) *consumed = pos;   /* headers walked, EOCD beyond EOF */
    return -2;
}

/* PDF: header "%PDF-M.m", end at "%%EOF" plus trailing newline. */
static int64_t pdf_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 8 || memcmp(p, "%PDF-", 5) != 0) return -1;
    if (!isdigit(p[5]) || p[6] != '.' || !isdigit(p[7])) return -1;
    int64_t e = scar_find_bytes(p, avail, FOOT_PDF_EOF, 5, 5);
    if (e < 0) {
        if (consumed) *consumed = 8;   /* header only; body is PDF data */
        return -2;
    }
    uint64_t end = (uint64_t)e + 5;
    while (end < avail && (p[end] == '\r' || p[end] == '\n')) end++;
    return (int64_t)end;
}

/* gzip: no fixed trailer — inflate the stream (windowBits 31 = gzip
   wrapper) and stop at Z_STREAM_END; total_in is the member length.
   Concatenated members are followed. Inflate error = not gzip (-1);
   running out of input first = truncated (-2). */
static int64_t gzip_end(const uint8_t *p, uint64_t avail, uint64_t *consumed)
{
    if (avail < 10 || p[2] != 8 || (p[3] & 0xE0)) return -1;
    uint64_t pos = 0;
    uint8_t out[8192];
    for (;;) {
        z_stream zs;
        memset(&zs, 0, sizeof zs);
        if (inflateInit2(&zs, 31) != Z_OK) return -1;
        zs.next_in = (Bytef *)(p + pos);
        uint64_t left = avail - pos;
        zs.avail_in = (uInt)(left > (1u << 30) ? (1u << 30) : left);
        int ret = Z_OK;
        while (ret != Z_STREAM_END) {
            zs.next_out = out;
            zs.avail_out = sizeof out;
            ret = inflate(&zs, Z_NO_FLUSH);
            if (ret != Z_OK && ret != Z_STREAM_END) {
                if (consumed) *consumed = pos + zs.total_in;
                inflateEnd(&zs);
                return ret == Z_BUF_ERROR ? -2 : -1;
            }
        }
        pos += zs.total_in;
        inflateEnd(&zs);
        /* concatenated member? */
        if (pos + 10 <= avail && p[pos] == 0x1F && p[pos + 1] == 0x8B &&
            p[pos + 2] == 8 && !(p[pos + 3] & 0xE0))
            continue;
        return (int64_t)pos;
    }
}

/* ---- fallback sizing: next recognised header, else EOF, capped ----
 *
 * A "next header" is only trusted as a boundary if it is itself a real
 * file start: formats scar can size must size plausibly here (exact end,
 * or truncated-but-structural), and formats it cannot size need a magic
 * of at least 4 bytes. A bare 3-byte magic is not enough — random data
 * contains one about every 16M bytes, and JPEG scan data / compressed
 * streams are effectively random, so an unvalidated 3-byte match inside
 * a file's own data would cut the carve short. (That is exactly what
 * happened to a truncated JPEG in the first test run: a 3-byte magic
 * 13 bytes into its scan data ended the carve at 13 bytes instead of
 * the 200 that were really there.) */
static int64_t fallback_end(const uint8_t *img, uint64_t size, uint64_t off,
                            uint64_t consumed, const char **method)
{
    /* Start after the bytes the structure walk already validated as this
       file's own — never inside them (see the consumed note above). */
    uint64_t start = off + (consumed ? consumed : 1);
    if (start >= size) {
        uint64_t rem = size - off;
        if (rem > opt_max) { *method = "capped"; return (int64_t)opt_max; }
        *method = "eof";
        return (int64_t)rem;
    }
    for (uint64_t m = start; m < size; m++) {
        const SFormat *f = match_at(img + m, size - m);
        if (!f) continue;
        int sz = sizer_for(f);
        if (sz != SZ_NONE) {
            int64_t e = -1;
            switch (sz) {
            case SZ_PNG:  e = png_end(img + m, size - m, NULL); break;
            case SZ_JPEG: e = jpeg_end(img + m, size - m, NULL); break;
            case SZ_GIF:  e = gif_end(img + m, size - m, NULL); break;
            case SZ_ZIP:  e = zip_end(img + m, size - m, NULL); break;
            case SZ_PDF:  e = pdf_end(img + m, size - m, NULL); break;
            case SZ_GZIP: e = gzip_end(img + m, size - m, NULL); break;
            }
            if (e == -1) continue;   /* looks like a header, isn't one */
            *method = "next-header";
            return (int64_t)(m - off);
        }
        if (f->magic_len >= 4) {
            *method = "next-header";
            return (int64_t)(m - off);
        }
        /* 3-byte magic with no structural check: too weak to trust as a
           boundary inside another file's data — keep scanning. */
    }
    uint64_t rem = size - off;
    if (rem > opt_max) {
        *method = "capped";
        return (int64_t)opt_max;
    }
    *method = "eof";
    return (int64_t)rem;
}

typedef struct {
    const SFormat *fmt;
    uint64_t off;
    uint64_t size;
    const char *conf;     /* high / medium / low */
    const char *method;   /* how the end was found */
    char *file;           /* output filename */
} Carve;

static void ext_lower(const char *ext, char *out, size_t n)
{
    size_t j = 0;
    for (size_t i = 0; ext[i] && j + 1 < n; i++) {
        char c = ext[i];
        if (c == '.' && i == 0) continue;
        out[j++] = (isalnum((unsigned char)c) || c == '.')
                       ? (char)tolower((unsigned char)c) : '_';
    }
    out[j] = '\0';
    if (j == 0) snprintf(out, n, "bin");
}

static int write_file(const char *path, const uint8_t *data, uint64_t len)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    if (len > 0 && fwrite(data, 1, (size_t)len, fp) != (size_t)len) {
        fclose(fp);
        return -1;
    }
    if (fclose(fp) != 0) return -1;
    return 0;
}

static void usage(void)
{
    fprintf(stderr,
        "scar " SCAR_VERSION " — file carver built on sfile's format table\n"
        "usage: %s [-o outdir] [-m max-bytes] [-q] <image>\n"
        "  -o dir   output directory (default: carved)\n"
        "  -m size  cap per carved file, suffix k/m/g allowed (default: 512m)\n"
        "  -q       quiet: write report.txt only, no stdout table\n",
        prog);
}

static uint64_t parse_size(const char *s)
{
    char *end;
    uint64_t v = strtoull(s, &end, 10);
    if (*end == 'k' || *end == 'K') v *= 1024;
    else if (*end == 'm' || *end == 'M') v *= 1024 * 1024;
    else if (*end == 'g' || *end == 'G') v *= 1024ull * 1024 * 1024;
    return v;
}

int main(int argc, char **argv)
{
    prog = argv[0];
    int ch;
    while ((ch = getopt(argc, argv, "o:m:q")) != -1) {
        switch (ch) {
        case 'o': opt_outdir = optarg; break;
        case 'm': opt_max = parse_size(optarg); break;
        case 'q': opt_quiet = 1; break;
        default: usage(); return 1;
        }
    }
    if (optind >= argc) { usage(); return 1; }
    const char *path = argv[optind];

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "%s: cannot open %s: %s\n", prog, path, strerror(errno));
        return 2;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size == 0) {
        fprintf(stderr, "%s: %s is empty or unreadable\n", prog, path);
        close(fd);
        return 2;
    }
    uint64_t size = (uint64_t)st.st_size;
    const uint8_t *img = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (img == MAP_FAILED) {
        fprintf(stderr, "%s: cannot map %s: %s\n", prog, path, strerror(errno));
        return 2;
    }

    build_index();

    if (mkdir(opt_outdir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "%s: cannot create %s: %s\n", prog, opt_outdir, strerror(errno));
        return 2;
    }

    Carve *carves = NULL;
    size_t ncarves = 0, cap = 0;

    uint64_t pos = 0;
    while (pos < size) {
        const SFormat *f = match_at(img + pos, size - pos);
        if (!plausible_header(f)) { pos++; continue; }

        int64_t end = -1;
        const char *method = NULL, *conf = NULL;
        uint64_t consumed = 0;
        switch (sizer_for(f)) {
        case SZ_PNG:
            end = png_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "png-chunk-walk"; conf = "high"; }
            else if (end == -1) {   /* damaged chunks: fall back to IEND scan */
                int64_t ie = scar_find_bytes(img + pos, size - pos,
                                             FOOT_PNG_IEND, 8, 8);
                if (ie >= 0) { end = ie + 8; method = "png-iend-scan"; conf = "medium"; }
            }
            break;
        case SZ_JPEG:
            end = jpeg_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "jpeg-marker-walk"; conf = "high"; }
            break;
        case SZ_GIF:
            end = gif_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "gif-block-walk"; conf = "high"; }
            break;
        case SZ_ZIP:
            end = zip_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "zip-local-walk"; conf = "high"; }
            else {   /* damaged headers: EOCD scan alone still bounds it */
                int64_t eocd = zip_eocd_end(img + pos, size - pos, 0);
                if (eocd >= 0) { end = eocd; method = "zip-eocd-scan"; conf = "medium"; }
            }
            break;
        case SZ_PDF:
            end = pdf_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "pdf-eof-scan"; conf = "high"; }
            break;
        case SZ_GZIP:
            end = gzip_end(img + pos, size - pos, &consumed);
            if (end >= 0) { method = "gzip-inflate"; conf = "high"; }
            break;
        default:
            break;
        }

        if (end == -1) { pos++; continue; }   /* invalid header: not a file */
        if (end == -2 || end < 0) {           /* truncated, or no sizer */
            end = fallback_end(img, size, pos, consumed, &method);
            conf = "low";
        }
        if (end <= 0 || (uint64_t)end > size - pos) { pos++; continue; }

        /* carve [pos, pos+end) */
        char extbuf[32];
        ext_lower(f->ext, extbuf, sizeof extbuf);
        char fname[64];
        snprintf(fname, sizeof fname, "%010llu.%s",
                 (unsigned long long)pos, extbuf);
        char outpath[1024];
        snprintf(outpath, sizeof outpath, "%s/%s", opt_outdir, fname);
        if (write_file(outpath, img + pos, (uint64_t)end) != 0) {
            fprintf(stderr, "%s: cannot write %s: %s\n", prog, outpath, strerror(errno));
            pos++;
            continue;
        }
        if (ncarves == cap) {
            cap = cap ? cap * 2 : 16;
            carves = realloc(carves, cap * sizeof(*carves));
            if (!carves) { fprintf(stderr, "%s: out of memory\n", prog); return 2; }
        }
        carves[ncarves].fmt = f;
        carves[ncarves].off = pos;
        carves[ncarves].size = (uint64_t)end;
        carves[ncarves].conf = conf;
        carves[ncarves].method = method;
        carves[ncarves].file = strdup(fname);
        ncarves++;

        pos += (uint64_t)end;   /* resume after the carved file */
    }

    /* report: stdout table + <outdir>/report.txt */
    char rep_path[1024];
    snprintf(rep_path, sizeof rep_path, "%s/report.txt", opt_outdir);
    FILE *rep = fopen(rep_path, "w");
    if (!rep) fprintf(stderr, "%s: cannot write %s: %s\n", prog, rep_path, strerror(errno));

    uint64_t total = 0;
    for (size_t i = 0; i < ncarves; i++) total += carves[i].size;

    FILE *outs[2] = { rep, opt_quiet ? NULL : stdout };
    for (int o = 0; o < 2; o++) {
        FILE *fp = outs[o];
        if (!fp) continue;
        fprintf(fp, "scar " SCAR_VERSION ": %s (%" PRIu64 " bytes) — %zu file%s carved, "
                    "%" PRIu64 " bytes total\n",
                path, size, ncarves, ncarves == 1 ? "" : "s", total);
        fprintf(fp, "%-12s %-10s %-28s %-6s %-10s %-17s %s\n",
                "offset", "size", "format", "ext", "confidence", "method", "file");
        for (size_t i = 0; i < ncarves; i++) {
            const Carve *c = &carves[i];
            char extbuf[32];
            ext_lower(c->fmt->ext, extbuf, sizeof extbuf);
            fprintf(fp, "%-12llu %-10llu %-28s %-6s %-10s %-17s %s\n",
                    (unsigned long long)c->off, (unsigned long long)c->size,
                    c->fmt->name, extbuf, c->conf, c->method, c->file);
        }
    }
    if (rep) fclose(rep);
    munmap((void *)img, (size_t)size);
    return ncarves ? 0 : 3;
}
