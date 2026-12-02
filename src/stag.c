/* stag.c -- scan a directory of image/video files and tabulate geotags.
 *
 * Usage: stag [dir] [outfile]
 *   dir     directory to scan, non-recursive (default ".")
 *   outfile CSV file to write (default "geotags.csv" in the cwd)
 *
 * Each media file in dir gets one CSV row:
 *   file,format,latitude,longitude,altitude,datum,timestamp,source
 * Coordinates come from running the `sfile` binary on each file and
 * parsing its "Geotagging:" section (see src/geotag_client.c and
 * docs/geotag-contract.md). Files with no geotag still get a row, with
 * the latitude/longitude/altitude/timestamp/source fields empty.
 * The sfile binary is located by $SFILE, then PATH, then alongside
 * this executable (see find_sfile()).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "geotag_client.h"

static void csv_field(FILE *fp, const char *s)
{
    int need_quote = 0;
    for (const char *p = s; *p; p++) {
        if (*p == ',' || *p == '"' || *p == '\n' || *p == '\r') {
            need_quote = 1;
            break;
        }
    }
    if (!need_quote) {
        fputs(s, fp);
        return;
    }
    fputc('"', fp);
    for (const char *p = s; *p; p++) {
        if (*p == '"') fputc('"', fp);
        fputc(*p, fp);
    }
    fputc('"', fp);
}

static void csv_num(FILE *fp, int present, double v, const char *fmt)
{
    if (present) fprintf(fp, fmt, v);
}

int main(int argc, char **argv)
{
    const char *dir = ".";
    const char *outfile = "geotags.csv";
    if (argc > 1) dir = argv[1];
    if (argc > 2) outfile = argv[2];
    if (argc > 3) {
        fprintf(stderr, "usage: stag [dir] [outfile]\n");
        return 2;
    }

    char **names = NULL;
    int n = 0;
    if (collect_media_files(dir, &names, &n) != 0) {
        fprintf(stderr, "stag: cannot open directory '%s': %s\n",
                dir, strerror(errno));
        return 1;
    }

    FILE *fp = fopen(outfile, "w");
    if (!fp) {
        fprintf(stderr, "stag: cannot write '%s': %s\n",
                outfile, strerror(errno));
        free_media_list(names, n);
        return 1;
    }

    fputs("file,format,latitude,longitude,altitude,datum,timestamp,source\n", fp);
    int geotagged = 0;
    int rc = 0;
    for (int i = 0; i < n; i++) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof full, "%s/%s", dir, names[i]) >= (int)sizeof full) {
            fprintf(stderr, "stag: path too long: '%s/%s'\n", dir, names[i]);
            rc = 1;
            break;
        }
        Geotag g;
        if (extract_geotag(full, &g) != 0) {
            fprintf(stderr, "stag: cannot run sfile on '%s' "
                    "(set $SFILE or put sfile on PATH)\n", full);
            rc = 1;
            break;
        }
        if (g.found) geotagged++;
        csv_field(fp, names[i]);
        fputc(',', fp);
        csv_field(fp, g.format);
        fputc(',', fp);
        csv_num(fp, g.found, g.latitude, "%.6f");
        fputc(',', fp);
        csv_num(fp, g.found, g.longitude, "%.6f");
        fputc(',', fp);
        csv_num(fp, g.found && g.has_altitude, g.altitude, "%.3f");
        fputc(',', fp);
        if (g.found) csv_field(fp, g.datum);
        fputc(',', fp);
        if (g.found) csv_field(fp, g.timestamp);
        fputc(',', fp);
        if (g.found) csv_field(fp, g.source);
        fputc('\n', fp);
    }
    if (fclose(fp) != 0 && rc == 0) {
        fprintf(stderr, "stag: cannot finish writing '%s': %s\n",
                outfile, strerror(errno));
        rc = 1;
    }
    free_media_list(names, n);
    if (rc == 0)
        fprintf(stderr, "stag: %d file(s), %d geotagged -> %s\n",
                n, geotagged, outfile);
    return rc;
}
