/* sfile.h — public API for libsfile, the sfile decode engine as a library.
 *
 * sfile identifies a file's format (by magic bytes, falling back to the
 * filename extension) and decodes its header: field names, offsets, sizes
 * and values. This header exposes that engine so other tools (stag, sgeo,
 * scar, ...) can link it instead of shelling out to the `sfile` binary.
 *
 * The CLI in src/sfile.c is a thin wrapper over this API: everything it
 * prints comes from sfile_result, so library and CLI results agree by
 * construction.
 *
 * Ownership: strings that point into the format table (format name/ext,
 * field names, candidate exts) are borrowed — do not free them. Strings
 * owned by sfile_result (file, error, field value/raw, hexdump, document
 * strings) are freed by sfile_free_result(). sfile_result_to_json()
 * returns a malloc'd string the caller frees.
 *
 * Threading: the format table is static const and the decode itself
 * holds no shared state — except the geotag scan, which reuses
 * geotag.c's static result buffer. Concurrent sfile_decode_file()
 * calls are therefore NOT thread-safe; serialize them, or use
 * sfile_decode_mem() (which never scans for geotags).
 */
#ifndef SFILE_H
#define SFILE_H

#include <stddef.h>
#include <stdint.h>

#include "geotag.h"

#define SFILE_VERSION "1.1.0"

/* Max locations geotag_scan() can return for one file (geotag.c holds 8). */
#define SFILE_MAX_GEOTAGS 8

#ifdef __cplusplus
extern "C" {
#endif

/* Field value kinds — same order/values as FK_* in formats.h. */
enum sfile_field_kind {
    SFILE_U8 = 0, SFILE_U16, SFILE_U32, SFILE_U64,
    SFILE_I8, SFILE_I16, SFILE_I32, SFILE_I64,
    SFILE_F32, SFILE_F64, SFILE_ASCII, SFILE_BYTES
};

/* Format kinds — same values as FMT_* in formats.h. */
enum sfile_format_kind {
    SFILE_BINARY = 0, SFILE_TEXT, SFILE_FORMAT_UNKNOWN
};

/* What the text fallback decoder found. */
enum sfile_doc_type {
    SFILE_DOC_NONE = 0, SFILE_DOC_XML, SFILE_DOC_JSON, SFILE_DOC_TEXT
};

/* One decoded header field. `value` is formatted exactly as the CLI
 * prints it (numbers decimal, ASCII quoted, bytes as space-separated hex
 * with a trailing space). `raw` is the JSON-friendly form: numbers as
 * decimal, ASCII unquoted, bytes as hex without the trailing space;
 * NULL when the field runs past the bytes read (beyond_window). */
typedef struct {
    uint32_t offset;
    uint32_t size;
    const char *name;   /* borrowed from the format table */
    int kind;           /* enum sfile_field_kind */
    int beyond_window;  /* field runs past the header window / EOF */
    char *value;        /* owned */
    char *raw;          /* owned, NULL when beyond_window */
    int is_number;      /* value is a JSON number */
    int is_float;       /* number came from F32/F64 */
    unsigned long long unum;
    long long inum;
    double fnum;
} sfile_field;

/* Another format sharing the same magic (the chosen format excluded). */
typedef struct {
    const char *ext;    /* borrowed from the format table */
    int task;
} sfile_candidate;

typedef struct {
    char *file;         /* path as given (owned) */
    long size;          /* file size in bytes, -1 when unreadable */
    int identified;     /* 1 = a format was identified */
    int status;         /* 0 ok, 2 unreadable, 3 unknown — mirrors CLI exit codes */
    char *error;        /* human-readable reason when status != 0 (owned) */

    /* identified format (borrowed strings) */
    int task;
    const char *ext;
    const char *name;
    int format_kind;    /* enum sfile_format_kind */
    int endian;         /* 0 little, 1 big */
    int nfields_table;  /* fields the format declares (0 = no layout) */
    const char *identified_by;  /* "magic" | "extension" | NULL */
    uint8_t magic[32];
    uint32_t magic_len;
    uint32_t magic_off;
    int has_magic;
    sfile_candidate candidates[64];
    int ncandidates;    /* other formats sharing this magic */

    /* binary header decode */
    int has_header;     /* 1 when fields[] holds a decoded header table */
    sfile_field *fields;/* owned array, nfields entries */
    int nfields;
    int has_layout;     /* 0 = binary format with no derived layout */

    /* text fallback decode */
    int doc_type;       /* enum sfile_doc_type */
    char *xml_declaration;  /* "<?xml ...?>" including '>', when present */
    char *root_element;     /* XML root element name, when found */
    char *version_attr;     /* version="..." on the root element, when found */
    char *first_key;        /* first key of a JSON object, when found */
    char *first_line;       /* first line of a plain-text file */

    /* hex dump of the first 64 bytes (owned, space-separated hex, no
     * trailing space) — set for unknown files and for binary formats
     * with no derived layout */
    char *hexdump;

    /* geotags, from geotag_scan() (src/geotag.h): EXIF GPS, XMP,
     * QuickTime/GeoTIFF/EXR/PSD/CR3 locations. Only sfile_decode_file()
     * fills these — it has a path to scan. sfile_decode_mem() never
     * touches the filesystem, so its results carry no geotags.
     * geotag_status is the geotag_scan() return: -1 no geotagging
     * mechanism for this format, 0 mechanism but none found, >0 the
     * number of entries in geotags[]. */
    GeoResult geotags[SFILE_MAX_GEOTAGS];
    int ngeotags;
    int geotag_status;
} sfile_result;

/* Decode a file from disk. Returns 0 (identified), 2 (unreadable) or
 * 3 (unknown) and fills res either way; call sfile_free_result() when
 * done. `res` is zeroed on entry. Also runs geotag_scan() for the
 * geotag fields (see above) when the format was identified. */
int sfile_decode_file(const char *path, sfile_result *res);

/* Decode bytes already in memory. display_name is used for the
 * extension fallback and reported as `file` (may be NULL). fsize is
 * the full file size (may differ from n, the bytes available). Same
 * return codes as sfile_decode_file. No geotag scan is done here:
 * there is no path to scan (call geotag_scan() yourself if you have
 * one). */
int sfile_decode_mem(const uint8_t *buf, size_t n, const char *display_name,
                     long fsize, sfile_result *res);

/* Release everything sfile_decode_* allocated inside res. */
void sfile_free_result(sfile_result *res);

/* Serialize a decoded result as one compact JSON object (one line, no
 * trailing newline). Returns a malloc'd string the caller frees, or
 * NULL on allocation failure. See docs/json.md for the schema. */
char *sfile_result_to_json(const sfile_result *res);

/* Format-table introspection (powers `sfile --list`). */
int sfile_format_count(void);

typedef struct {
    int task;
    const char *ext;    /* borrowed from the format table */
    const char *name;   /* borrowed from the format table */
    int kind;           /* enum sfile_format_kind */
    int endian;         /* 0 little, 1 big */
    int nfields;
    int has_magic;
} sfile_format_info;

/* Fill info for format index (0 .. sfile_format_count()-1).
 * Returns 0 on success, -1 when index is out of range. */
int sfile_get_format_info(int index, sfile_format_info *info);

/* "u8" / "u16" / ... / "ascii" / "bytes" for a field kind. */
const char *sfile_field_kind_name(int kind);

#ifdef __cplusplus
}
#endif

#endif /* SFILE_H */
