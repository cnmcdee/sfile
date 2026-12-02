/* sfile — "super file": detailed file header decoding.
 *
 * sfile <file> identifies the format (by magic bytes, falling back to the
 * filename extension) and prints a detailed decode of the file header:
 * field names, offsets, sizes and values, in a uniform table.
 *
 * This file is only the command-line front end. The decode engine lives
 * in libsfile (src/sfile_lib.c, public API in src/sfile.h); everything
 * printed here comes from sfile_result, so the CLI and the library
 * agree by construction. `--json` prints the same result as JSON
 * (one object per file, one per line) instead of the human table.
 *
 * Exit codes: 0 identified, 1 usage error, 2 file unreadable, 3 unknown.
 * With several files the worst code wins (unreadable beats unknown).
 *
 * In text mode, an identified file also gets the "Geotagging:" section
 * from decode_geotag() (src/geotag.c), exactly as upstream prints it.
 * In --json mode that section is not printed: the same locations come
 * from geotag_scan() inside libsfile and are carried in the JSON
 * "geotags" array instead.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sfile.h"
#include "geotag.h"

#define HEXDUMP_LEN 64  /* bytes shown for unknown / magic-only formats */

static const char *prog;

static void usage(void) {
    fprintf(stderr, "Usage: %s <file>... [--json] [--list]\n", prog);
    fprintf(stderr, "  sfile identifies a file's format and decodes its header.\n");
    fprintf(stderr, "  --json   print machine-readable JSON, one object per file (one per line)\n");
    fprintf(stderr, "  --list   list all known formats (task, extension, name, derivation is in formats.json)\n");
}

static int list_formats(void) {
    printf("%-6s %-8s %s\n", "task", "ext", "name");
    for (int i = 0; i < sfile_format_count(); i++) {
        sfile_format_info info;
        if (sfile_get_format_info(i, &info) != 0) continue;
        printf("%-6d %-8s %s\n", info.task, info.ext, info.name);
    }
    printf("%d formats\n", sfile_format_count());
    return 0;
}

/* The human-readable table, byte-identical to the historical output. */
static void print_result_text(const sfile_result *r) {
    printf("File: %s (%lld bytes)\n", r->file, (long long)r->size);
    if (!r->identified) {
        printf("Format: unknown (no magic match, no known extension)\n");
        printf("First %d bytes:\n  ", HEXDUMP_LEN);
        printf("%s%s\n", r->hexdump ? r->hexdump : "",
               r->hexdump && *r->hexdump ? " " : "");
        return;
    }

    printf("Format: %s (%s) — task %d\n", r->name, r->ext, r->task);
    printf("Identified by: %s\n", r->identified_by);
    if (r->has_magic) {
        printf("Magic: ");
        for (uint32_t i = 0; i < r->magic_len; i++) printf("%02x ", r->magic[i]);
        printf("at offset %u\n", r->magic_off);
    }
    if (r->ncandidates > 0) {
        printf("Note: %d formats share this magic; extension disambiguated to %s.\n",
               r->ncandidates + 1, r->ext);
        printf("Other candidates:");
        for (int i = 0; i < r->ncandidates; i++)
            printf(" %s (task %d)", r->candidates[i].ext, r->candidates[i].task);
        printf("\n");
    }

    if (r->doc_type != SFILE_DOC_NONE) {
        switch (r->doc_type) {
        case SFILE_DOC_XML:
            printf("Document type: XML\n");
            if (r->xml_declaration) printf("XML declaration: %s\n", r->xml_declaration);
            if (r->root_element) printf("Root element: %s\n", r->root_element);
            if (r->version_attr) printf("Version attribute: %s\n", r->version_attr);
            break;
        case SFILE_DOC_JSON:
            printf("Document type: JSON\n");
            if (r->first_key) printf("First key: %s\n", r->first_key);
            break;
        case SFILE_DOC_TEXT:
        default:
            printf("Document type: text\n");
            printf("First line: %s\n", r->first_line ? r->first_line : "");
            break;
        }
    } else if (r->has_header) {
        printf("Header (%s-endian):\n", r->endian ? "big" : "little");
        printf("  %-8s %-6s %-28s %s\n", "offset", "size", "field", "value");
        for (int i = 0; i < r->nfields; i++) {
            const sfile_field *fl = &r->fields[i];
            printf("  %-8u %-6u %-28s %s\n", fl->offset, fl->size, fl->name, fl->value);
        }
    } else {
        printf("Header layout: not derived for this format (see formats.json, derivation: %s).\n",
               r->format_kind == SFILE_FORMAT_UNKNOWN ? "unknown" : "magic-only");
        printf("First %d bytes:\n  ", HEXDUMP_LEN);
        printf("%s%s\n", r->hexdump ? r->hexdump : "",
               r->hexdump && *r->hexdump ? " " : "");
    }
}

int main(int argc, char **argv) {
    prog = argv[0];
    int json = 0, list = 0;
    const char *files[argc > 1 ? argc : 1];
    int nfiles = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) json = 1;
        else if (strcmp(argv[i], "--list") == 0) list = 1;
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        }
        else if (strcmp(argv[i], "--version") == 0) {
            printf("sfile %s\n", SFILE_VERSION);
            return 0;
        }
        else files[nfiles++] = argv[i];
    }

    if (list) return list_formats();
    if (nfiles == 0) { usage(); return 1; }

    int rc = 0;
    for (int i = 0; i < nfiles; i++) {
        sfile_result r;
        int st = sfile_decode_file(files[i], &r);
        if (st == 2) {
            /* same as the old perror(path) on stderr; stdout stays
               clean JSON when --json is on */
            fprintf(stderr, "%s: %s\n", files[i], r.error ? r.error : "unreadable");
            rc = 2;
        } else if (st == 3 && rc != 2) {
            rc = 3;
        }
        if (json) {
            char *js = sfile_result_to_json(&r);
            if (js) {
                puts(js);
                free(js);
            } else {
                fprintf(stderr, "%s: failed to serialize JSON\n", files[i]);
                if (rc == 0) rc = 2;
            }
        } else {
            if (st != 2) print_result_text(&r);
            if (st == 0) decode_geotag(files[i], r.task);
        }
        sfile_free_result(&r);
    }
    return rc;
}
