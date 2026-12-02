/* geotag_client.h -- client side of the stag/sgeo <-> sfile seam.
 *
 * stag and sgeo do NOT link against sfile: sfile is a monolithic
 * single-file program, so there is no library to link. Instead they run
 * the `sfile` binary and parse the "Geotagging:" section it prints.
 * See docs/geotag-contract.md for the field-name contract this parser
 * accepts (it covers both the section format the decoder prints today
 * and the EXIF GPS tag-name / uniform-table forms).
 *
 * NOTE: this file is deliberately NOT named geotag.h -- src/geotag.h is
 * the decoder-side header owned by the geotagging-decoder work in sfile.
 * Do not confuse the two: this module consumes sfile output, it never
 * parses image/video containers itself.
 */
#ifndef SFILE_GEOTAG_CLIENT_H
#define SFILE_GEOTAG_CLIENT_H

#include <stddef.h>

typedef struct {
    int found;              /* 1 if a latitude/longitude was recovered */
    char source[64];        /* e.g. "EXIF GPS", "XMP", "QuickTime location" */
    double latitude;        /* signed decimal degrees, WGS-84 */
    double longitude;       /* signed decimal degrees, WGS-84 */
    int has_altitude;
    double altitude;        /* metres above sea level (negative = below) */
    char datum[48];         /* e.g. "WGS-84"; "WGS-84" when found and unset */
    char timestamp[48];     /* "YYYY:MM:DD HH:MM:SS" UTC, "YYYY:MM:DD", or "" */
    char format[64];        /* format name as reported by sfile, or "unknown" */
} Geotag;

/* Run sfile on path and fill out. Returns 0 on success (out->found tells
 * whether a geotag was present; out->format is set whenever sfile ran),
 * -1 if sfile could not be run at all. */
int extract_geotag(const char *path, Geotag *out);

/* Locate the sfile binary: $SFILE, then PATH, then alongside the current
 * executable. Returns 1 and fills buf, or 0 if not found. */
int find_sfile(char *buf, size_t n);

/* ---- shared directory scan (used by both stag and sgeo) ---- */

/* Is filename (a basename) an image/video file we scan? Extension
 * allowlist, case-insensitive. */
int is_media_file(const char *name);

/* Collect sorted basenames of media files in dir (non-recursive).
 * Returns 0 on success, -1 if dir cannot be opened. Caller frees the
 * list with free_media_list(). */
int collect_media_files(const char *dir, char ***out_names, int *out_n);
void free_media_list(char **names, int n);

#endif
