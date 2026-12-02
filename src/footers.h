/* footers.h — footer / trailer signatures used by scar.
 *
 * A carver cannot trust a header alone: it has to know where the file
 * ENDS. Some formats carry their length up front (PNG chunks, ZIP local
 * headers) so the end is computed by walking the structure; the rest end
 * at a recognisable trailer, listed here. Two formats have no fixed
 * trailer at all and need special handling, noted below:
 *
 *   - gzip: the trailer is just CRC32 + ISIZE (8 bytes, no magic), so the
 *     end is found by inflating the stream (see gzip_end() in scar.c).
 *   - GIF: the trailer is a single 0x3B byte, which also appears inside
 *     image data, so GIF is walked block-by-block instead (gif_end()).
 *
 * This header is shared data, not code: scar.c does the walking, this
 * file only names the byte patterns it looks for.
 */
#ifndef SCAR_FOOTERS_H
#define SCAR_FOOTERS_H

#include <stdint.h>
#include <string.h>

typedef struct {
    const char *ext;        /* extension, as in sfile's format table */
    const char *name;       /* what the trailer is */
    const uint8_t *sig;     /* trailer bytes (NULL when there is no fixed trailer) */
    uint32_t len;           /* trailer length in bytes */
    const char *note;       /* how the end is really found */
} ScarFooter;

/* JPEG: End Of Image marker. Found by walking markers, not by scanning,
   because 0xFFD9 can also occur inside entropy-coded scan data. */
static const uint8_t FOOT_JPEG_EOI[] = { 0xFF, 0xD9 };

/* PNG: IEND chunk — type "IEND" + its fixed CRC AE 42 60 82.
   The chunk walk finds it structurally; this pattern is the fallback
   when a chunk header is damaged. */
static const uint8_t FOOT_PNG_IEND[] = { 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };

/* GIF: trailer byte 0x3B. Only meaningful after block walking. */
static const uint8_t FOOT_GIF_TRAILER[] = { 0x3B };

/* ZIP: End Of Central Directory record. Walking the local file headers
   lands on the central directory; the EOCD then gives the exact end
   (record + comment). Validated: cd_offset + cd_size must equal the
   EOCD's own offset, which rejects stray PK\x05\x06 bytes in file data. */
static const uint8_t FOOT_ZIP_EOCD[] = { 'P', 'K', 0x05, 0x06 };

/* PDF: "%%EOF" near the end of the file, usually followed by a newline. */
static const uint8_t FOOT_PDF_EOF[] = { '%', '%', 'E', 'O', 'F' };

static const ScarFooter scar_footers[] = {
    { ".JPEG", "EOI marker",        FOOT_JPEG_EOI,     2, "marker walk; EOI ends the file" },
    { ".JPG",  "EOI marker",        FOOT_JPEG_EOI,     2, "marker walk; EOI ends the file" },
    { ".PNG",  "IEND chunk",        FOOT_PNG_IEND,     8, "chunk walk; IEND chunk ends the file" },
    { ".GIF",  "trailer byte 0x3B", FOOT_GIF_TRAILER,  1, "block walk; 0x3B ends the file" },
    { ".ZIP",  "EOCD record",       FOOT_ZIP_EOCD,     4, "local-header walk, then EOCD + comment" },
    { ".PDF",  "%%EOF",             FOOT_PDF_EOF,      5, "scan for %%EOF, consume trailing newline" },
    { ".GZ",   "(none — CRC+ISIZE)", NULL,             0, "no fixed trailer; end found by inflate" },
};

#define SCAR_NFOOTERS (sizeof(scar_footers) / sizeof(scar_footers[0]))

/* find_bytes: first occurrence of needle in haystack at or after `from`,
   or -1. (memmem wrapper; glibc has memmem, this keeps the call sites
   readable and the -1 convention uniform.) */
static inline int64_t scar_find_bytes(const uint8_t *hay, uint64_t hay_len,
                                      const uint8_t *needle, uint32_t needle_len,
                                      uint64_t from)
{
    if (needle_len == 0 || hay_len < needle_len || from > hay_len - needle_len)
        return -1;
    const uint8_t *hit = memmem(hay + from, (size_t)(hay_len - from),
                                needle, needle_len);
    if (!hit) return -1;
    return (int64_t)(hit - hay);
}

#endif /* SCAR_FOOTERS_H */
