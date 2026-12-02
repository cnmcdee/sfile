/* geotag.h -- GPS/geotagging decode for sfile.
 *
 * Prints a "Geotagging:" section for formats that carry a real location
 * mechanism, and nothing for formats that have none. See geotag.c for the
 * per-format sources and the specs each layout is grounded in.
 */
#ifndef SFILE_GEOTAG_H
#define SFILE_GEOTAG_H

/* One decoded location. `found` is set when latitude/longitude were
 * recovered; altitude, datum and datetime are optional (see the
 * has_* flags). Public so other sfile tools (stag, sgeo) can reuse
 * the decoders without parsing sfile's text output. */
typedef struct {
    int found;
    char source[96];
    double lat, lon;
    int has_alt;
    double alt;
    int alt_below;              /* GPSAltitudeRef 1 = below sea level */
    char datum[48];
    int has_datum;
    char datetime[48];
    int has_datetime;
} GeoResult;

/* Scan the file at path (identified as task) and fill out[0..max_results)
 * with the locations found. Returns the number filled, 0 when the format
 * has a mechanism but no location was found, or -1 when the format has
 * no geotagging mechanism at all. */
int geotag_scan(const char *path, int task, GeoResult *out, int max_results);


/* Decode and print any GPS location carried by the file at path, whose
 * format was identified as task (a task number from formats.h).
 * Prints a "Geotagging:" section (coordinates, or a "none found" line
 * naming what was searched) for geotag-capable formats; prints nothing
 * for formats with no geotagging mechanism. */
void decode_geotag(const char *path, int task);

#endif
