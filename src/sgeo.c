/* sgeo.c -- plot geotagged files from a directory on an OpenStreetMap image.
 *
 * Usage: sgeo [dir] [outfile]
 *   dir     directory to scan, non-recursive (default ".")
 *   outfile PNG file to write (default "map.png" in the cwd)
 *
 *   sgeo --trip <csv> [outfile]
 *     draw a trip path from a stag CSV: the geotagged rows in
 *     timestamp order, as an ordered polyline with time labels
 *     (default outfile "trip.png"; see docs/trip-path.md)
 *
 * Coordinates come from running the `sfile` binary on each file and
 * parsing its "Geotagging:" section (see src/geotag_client.c and
 * docs/geotag-contract.md). The map is built from OpenStreetMap raster
 * tiles fetched at runtime from tile.openstreetmap.org with libcurl and
 * stitched with libpng; the zoom is computed from the points' bounding
 * box (a single point, or several at the same spot, uses zoom 15).
 * One red marker is drawn per geotagged file. The attribution
 * "© OpenStreetMap contributors" is drawn ON the image with a small
 * self-contained 5x7 bitmap font -- no ImageMagick or other tool is
 * needed at runtime.
 *
 * Tile source override (for tests): $SGEO_TILE_BASE replaces
 * https://tile.openstreetmap.org, e.g. a local tile server URL.
 * The User-Agent identifies this tool, per the OSM tile usage policy.
 *
 * Exit status: 0 on success; 1 if the directory cannot be read, sfile
 * cannot be run, a tile cannot be fetched, or the map cannot be
 * written. If no file in the directory carries a geotag, sgeo prints
 * a message to stderr, exits 1, and writes NO output file. In
 * --trip mode the input is a stag CSV instead of a directory; a CSV
 * with no geotagged rows fails the same way.
 */
#define _GNU_SOURCE
#include <curl/curl.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "geotag_client.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TILE_PX 256
#define MAX_TILES 100       /* give up zooming in rather than fetching more */
#define TARGET_W 900        /* bounding-box fit target, pixels */
#define TARGET_H 620
#define PAD_PX 64           /* margin around the bounding box, pixels */
#define SINGLE_POINT_ZOOM 15
#define MAX_ZOOM 18
#define MAX_LAT 85.05112878 /* Web Mercator limit */

static const char *prog = "sgeo";

/* ------------------------------------------------------------------ */
/* Web Mercator                                                        */
/* ------------------------------------------------------------------ */

static double world_px(int zoom)
{
    return (double)TILE_PX * (double)(1u << zoom);
}

static double lon_to_px(double lon, int zoom)
{
    return (lon + 180.0) / 360.0 * world_px(zoom);
}

static double lat_to_px(double lat, int zoom)
{
    if (lat > MAX_LAT) lat = MAX_LAT;
    if (lat < -MAX_LAT) lat = -MAX_LAT;
    double r = lat * M_PI / 180.0;
    return (1.0 - asinh(tan(r)) / M_PI) / 2.0 * world_px(zoom);
}

/* ------------------------------------------------------------------ */
/* Tiny 5x7 bitmap font. Each glyph is 7 rows; bit 4 of a row is the   */
/* leftmost pixel. Defined: the letters in the attribution string     */
/* plus digits, '-' and ':' for the trip time labels; anything else    */
/* is blank. */
/* ------------------------------------------------------------------ */

static const unsigned char *font_glyph(char c)
{
    static const unsigned char g_space[7] = { 0, 0, 0, 0, 0, 0, 0 };
    static const unsigned char g_dot[7]   = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C };
    static const unsigned char g_O[7]     = { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E };
    static const unsigned char g_S[7]     = { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E };
    static const unsigned char g_M[7]     = { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 };
    static const unsigned char g_a[7]     = { 0x00, 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F };
    static const unsigned char g_b[7]     = { 0x10, 0x10, 0x1E, 0x11, 0x11, 0x11, 0x1E };
    static const unsigned char g_c[7]     = { 0x00, 0x00, 0x0E, 0x10, 0x10, 0x11, 0x0E };
    static const unsigned char g_e[7]     = { 0x00, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E };
    static const unsigned char g_i[7]     = { 0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E };
    static const unsigned char g_n[7]     = { 0x00, 0x00, 0x16, 0x19, 0x11, 0x11, 0x11 };
    static const unsigned char g_o[7]     = { 0x00, 0x00, 0x0E, 0x11, 0x11, 0x11, 0x0E };
    static const unsigned char g_p[7]     = { 0x00, 0x0E, 0x11, 0x11, 0x1E, 0x10, 0x10 };
    static const unsigned char g_r[7]     = { 0x00, 0x00, 0x16, 0x19, 0x10, 0x10, 0x10 };
    static const unsigned char g_s[7]     = { 0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E };
    static const unsigned char g_t[7]     = { 0x04, 0x04, 0x0E, 0x04, 0x04, 0x04, 0x03 };
    static const unsigned char g_u[7]     = { 0x00, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D };
    static const unsigned char g_0[7]     = { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E };
    static const unsigned char g_1[7]     = { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E };
    static const unsigned char g_2[7]     = { 0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F };
    static const unsigned char g_3[7]     = { 0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E };
    static const unsigned char g_4[7]     = { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 };
    static const unsigned char g_5[7]     = { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E };
    static const unsigned char g_6[7]     = { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E };
    static const unsigned char g_7[7]     = { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 };
    static const unsigned char g_8[7]     = { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E };
    static const unsigned char g_9[7]     = { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C };
    static const unsigned char g_dash[7]  = { 0x00, 0x00, 0x00, 0x0E, 0x00, 0x00, 0x00 };
    static const unsigned char g_colon[7] = { 0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00 };
    switch (c) {
    case ' ': return g_space;
    case '.': return g_dot;
    case 'O': return g_O;
    case 'S': return g_S;
    case 'M': return g_M;
    case 'a': return g_a;
    case 'b': return g_b;
    case 'c': return g_c;
    case 'e': return g_e;
    case 'i': return g_i;
    case 'n': return g_n;
    case 'o': return g_o;
    case 'p': return g_p;
    case 'r': return g_r;
    case 's': return g_s;
    case 't': return g_t;
    case 'u': return g_u;
    case '0': return g_0;
    case '1': return g_1;
    case '2': return g_2;
    case '3': return g_3;
    case '4': return g_4;
    case '5': return g_5;
    case '6': return g_6;
    case '7': return g_7;
    case '8': return g_8;
    case '9': return g_9;
    case '-': return g_dash;
    case ':': return g_colon;
    default: return g_space;
    }
}

/* The attribution string, with © as a single pseudo-character: the
 * draw routine maps the two-byte UTF-8 sequence 0xC2 0xA9 to g_copy. */
static void draw_text(unsigned char *img, int w, int h, int x0, int y0,
                      const char *text, unsigned char r, unsigned char g,
                      unsigned char b)
{
    int x = x0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        const unsigned char *glyph;
        if (p[0] == 0xC2 && p[1] == 0xA9) {
            static const unsigned char copy[7] =
                { 0x0E, 0x11, 0x15, 0x14, 0x15, 0x11, 0x0E };
            glyph = copy;
            p++;
        } else {
            glyph = font_glyph((char)*p);
        }
        for (int row = 0; row < 7; row++) {
            for (int col = 0; col < 5; col++) {
                if (glyph[row] & (1u << (4 - col))) {
                    int px = x + col, py = y0 + row;
                    if (px >= 0 && px < w && py >= 0 && py < h) {
                        unsigned char *d = img + ((size_t)py * w + px) * 3;
                        d[0] = r; d[1] = g; d[2] = b;
                    }
                }
            }
        }
        x += 6;
    }
}

static int text_width(const char *text)
{
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (p[0] == 0xC2 && p[1] == 0xA9) p++;
        n++;
    }
    return n ? n * 6 - 1 : 0;
}

/* ------------------------------------------------------------------ */
/* Image helpers (RGB, 8 bit)                                          */
/* ------------------------------------------------------------------ */

static void put_px(unsigned char *img, int w, int h, int x, int y,
                   unsigned char r, unsigned char g, unsigned char b)
{
    if (x < 0 || x >= w || y < 0 || y >= h) return;
    unsigned char *d = img + ((size_t)y * w + x) * 3;
    d[0] = r; d[1] = g; d[2] = b;
}

static void fill_rect(unsigned char *img, int w, int h, int x0, int y0,
                      int rw, int rh, unsigned char r, unsigned char g,
                      unsigned char b)
{
    for (int y = y0; y < y0 + rh; y++)
        for (int x = x0; x < x0 + rw; x++)
            put_px(img, w, h, x, y, r, g, b);
}

/* Filled circle: white ring, red fill, dark centre dot. */
static void draw_marker(unsigned char *img, int w, int h, int cx, int cy)
{
    for (int dy = -9; dy <= 9; dy++) {
        for (int dx = -9; dx <= 9; dx++) {
            int d2 = dx * dx + dy * dy;
            if (d2 <= 81) put_px(img, w, h, cx + dx, cy + dy, 255, 255, 255);
            if (d2 <= 49) put_px(img, w, h, cx + dx, cy + dy, 255, 0, 0);
            if (d2 <= 4)  put_px(img, w, h, cx + dx, cy + dy, 0, 0, 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Tile fetching (libcurl, memory buffer)                              */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char *data;
    size_t len, cap;
} MemBuf;

static size_t write_mem(void *ptr, size_t size, size_t nmemb, void *user)
{
    MemBuf *m = user;
    size_t n = size * nmemb;
    if (m->len + n + 1 > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 65536;
        while (nc < m->len + n + 1) nc *= 2;
        unsigned char *nb = realloc(m->data, nc);
        if (!nb) return 0;
        m->data = nb;
        m->cap = nc;
    }
    memcpy(m->data + m->len, ptr, n);
    m->len += n;
    return n;
}

static int fetch_tile(const char *base, int z, int x, int y, MemBuf *out)
{
    char url[1024];
    if (snprintf(url, sizeof url, "%s/%d/%d/%d.png", base, z, x, y) >= (int)sizeof url)
        return -1;
    CURL *c = curl_easy_init();
    if (!c) return -1;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT,
                     "sgeo/1.0 (sfile stag/sgeo; https://github.com/cnmcdee/sfile)");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, write_mem);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    if (rc == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    if (rc != CURLE_OK) {
        fprintf(stderr, "%s: fetching tile %d/%d/%d: %s\n",
                prog, z, x, y, curl_easy_strerror(rc));
        return -1;
    }
    if (code != 200) {
        fprintf(stderr, "%s: fetching tile %d/%d/%d: HTTP %ld\n",
                prog, z, x, y, code);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* PNG decode (libpng, from memory) -> RGB; PNG encode -> file         */
/* ------------------------------------------------------------------ */

typedef struct {
    const unsigned char *data;
    size_t len, pos;
} PngMem;

static void png_read_mem(png_structp png, png_bytep out, png_size_t n)
{
    PngMem *m = png_get_io_ptr(png);
    if (m->pos + n > m->len) png_error(png, "short PNG data");
    memcpy(out, m->data + m->pos, n);
    m->pos += n;
}

/* Decode a PNG into a fresh w*h*3 RGB buffer; NULL on failure. */
static unsigned char *decode_png(const unsigned char *data, size_t len,
                                 int *out_w, int *out_h)
{
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return NULL;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); return NULL; }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }
    PngMem mem = { data, len, 0 };
    png_set_read_fn(png, &mem, png_read_mem);
    png_read_info(png, info);
    png_uint_32 w, h;
    int bit_depth, color_type;
    png_get_IHDR(png, info, &w, &h, &bit_depth, &color_type, NULL, NULL, NULL);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    if (color_type & PNG_COLOR_MASK_ALPHA) png_set_strip_alpha(png);
    png_read_update_info(png, info);
    unsigned char *img = malloc((size_t)w * h * 3);
    if (!img) { png_destroy_read_struct(&png, &info, NULL); return NULL; }
    png_bytep *rows = malloc(sizeof *rows * h);
    if (!rows) { free(img); png_destroy_read_struct(&png, &info, NULL); return NULL; }
    for (png_uint_32 i = 0; i < h; i++) rows[i] = img + (size_t)i * w * 3;
    png_read_image(png, rows);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    *out_w = (int)w;
    *out_h = (int)h;
    return img;
}

static int write_png(const char *path, const unsigned char *img, int w, int h)
{
    FILE *fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "%s: cannot write '%s': %s\n", prog, path, strerror(errno));
        return -1;
    }
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return -1; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_write_struct(&png, NULL); fclose(fp); return -1; }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return -1;
    }
    png_init_io(png, fp);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    for (int y = 0; y < h; y++)
        png_write_row(png, (png_bytep)(img + (size_t)y * w * 3));
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    if (fclose(fp) != 0) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Zoom / tile-range selection                                         */
/* ------------------------------------------------------------------ */

typedef struct {
    int zoom, tx0, ty0, tx1, ty1;
} TileRange;

static void compute_range(const double *xs, const double *ys, int n,
                          int zoom, TileRange *r)
{
    double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
    for (int i = 1; i < n; i++) {
        if (xs[i] < minx) minx = xs[i];
        if (xs[i] > maxx) maxx = xs[i];
        if (ys[i] < miny) miny = ys[i];
        if (ys[i] > maxy) maxy = ys[i];
    }
    int ntiles = 1 << zoom;
    int tx0 = (int)floor((minx - PAD_PX) / TILE_PX);
    int tx1 = (int)floor((maxx + PAD_PX) / TILE_PX);
    int ty0 = (int)floor((miny - PAD_PX) / TILE_PX);
    int ty1 = (int)floor((maxy + PAD_PX) / TILE_PX);
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 > ntiles - 1) tx1 = ntiles - 1;
    if (ty1 > ntiles - 1) ty1 = ntiles - 1;
    r->zoom = zoom;
    r->tx0 = tx0; r->tx1 = tx1;
    r->ty0 = ty0; r->ty1 = ty1;
}

static int tile_count(const TileRange *r)
{
    return (r->tx1 - r->tx0 + 1) * (r->ty1 - r->ty0 + 1);
}

/* Largest zoom whose bounding box fits the target, or 15 for a
 * single point / coincident points. Never fetches more than
 * MAX_TILES tiles: zoom out until it fits. */
static int pick_zoom(const Geotag *pts, int n)
{
    double minlon = pts[0].longitude, maxlon = pts[0].longitude;
    double minlat = pts[0].latitude, maxlat = pts[0].latitude;
    for (int i = 1; i < n; i++) {
        if (pts[i].longitude < minlon) minlon = pts[i].longitude;
        if (pts[i].longitude > maxlon) maxlon = pts[i].longitude;
        if (pts[i].latitude < minlat) minlat = pts[i].latitude;
        if (pts[i].latitude > maxlat) maxlat = pts[i].latitude;
    }
    double lon_span = (maxlon - minlon) / 360.0;
    double lat_span = 0.0;
    {
        double y0 = lat_to_px(minlat, 0) / world_px(0);
        double y1 = lat_to_px(maxlat, 0) / world_px(0);
        lat_span = fabs(y1 - y0);
    }
    if (lon_span == 0.0 && lat_span == 0.0) return SINGLE_POINT_ZOOM;
    int zoom = 0;
    for (int z = MAX_ZOOM; z >= 0; z--) {
        double px = lon_span * world_px(z);
        double py = lat_span * world_px(z);
        if (px <= TARGET_W && py <= TARGET_H) { zoom = z; break; }
    }
    /* shrink until the padded tile grid fits the tile budget */
    for (;;) {
        double *xs = malloc(sizeof *xs * (size_t)n);
        double *ys = malloc(sizeof *ys * (size_t)n);
        if (!xs || !ys) { free(xs); free(ys); return zoom; }
        for (int i = 0; i < n; i++) {
            xs[i] = lon_to_px(pts[i].longitude, zoom);
            ys[i] = lat_to_px(pts[i].latitude, zoom);
        }
        TileRange r;
        compute_range(xs, ys, n, zoom, &r);
        free(xs); free(ys);
        if (tile_count(&r) <= MAX_TILES || zoom == 0) return zoom;
        zoom--;
    }
}

/* ------------------------------------------------------------------ */
/* Shared map rendering (directory mode and --trip mode)               */
/* ------------------------------------------------------------------ */

/* Fetch every tile in range r into img (w wide, already allocated).
 * Returns 0 on success, -1 on any fetch or decode failure. */
static int fetch_tiles(const char *base, const TileRange *r,
                       unsigned char *img, int w)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    int failed = 0;
    for (int ty = r->ty0; ty <= r->ty1 && !failed; ty++) {
        for (int tx = r->tx0; tx <= r->tx1 && !failed; tx++) {
            MemBuf m = { NULL, 0, 0 };
            if (fetch_tile(base, r->zoom, tx, ty, &m) != 0) {
                free(m.data);
                failed = 1;
                break;
            }
            int tw = 0, th = 0;
            unsigned char *tile = decode_png(m.data, m.len, &tw, &th);
            free(m.data);
            if (!tile) {
                fprintf(stderr, "%s: tile %d/%d/%d is not a decodable PNG\n",
                        prog, r->zoom, tx, ty);
                failed = 1;
                break;
            }
            int cw = tw < TILE_PX ? tw : TILE_PX;
            int ch = th < TILE_PX ? th : TILE_PX;
            int dx = (tx - r->tx0) * TILE_PX, dy = (ty - r->ty0) * TILE_PX;
            for (int row = 0; row < ch; row++)
                memcpy(img + ((size_t)(dy + row) * w + dx) * 3,
                       tile + (size_t)row * tw * 3, (size_t)cw * 3);
            free(tile);
        }
    }
    curl_global_cleanup();
    return failed ? -1 : 0;
}

/* Attribution, drawn on the image: white plaque, black text,
 * bottom-left. Drawn last so it is never covered up. */
static void draw_attribution(unsigned char *img, int w, int h)
{
    static const char attr[] = "\xC2\xA9 OpenStreetMap contributors";
    int tw = text_width(attr);
    int px = 4, py = h - 15;
    if (py < 0) py = 0;
    fill_rect(img, w, h, px, py, tw + 8, 13, 255, 255, 255);
    draw_text(img, w, h, px + 4, py + 3, attr, 0, 0, 0);
}

/* ------------------------------------------------------------------ */
/* Trip mode: sgeo --trip <csv> [outfile]                              */
/*                                                                     */
/* Reads a stag CSV (docs/stag-sgeo.md), orders the geotagged rows by  */
/* their timestamp, and draws the journey as an ordered polyline --    */
/* a blue line with a white halo, an arrowhead per leg showing the     */
/* direction of travel, a red marker per stop, and a time label        */
/* ("MM-DD HH:MM", UTC, as stag printed it) next to each marker.      */
/* Rows without a timestamp go last, in CSV order; rows with no        */
/* coordinates are skipped (the CSV's empty-coords rule). A single     */
/* point draws just its marker and label, like the directory mode.     */
/* ------------------------------------------------------------------ */

typedef struct {
    Geotag g;               /* latitude/longitude, timestamp text */
    char file[256];         /* basename, for diagnostics only */
    long long tkey;         /* sortable timestamp, LLONG_MAX when unknown */
    int has_time;           /* timestamp parsed */
    int has_clock;          /* timestamp included a time of day */
    int mo, dy, hh, mi;     /* label pieces */
    int order;              /* CSV row order: tiebreak */
} TripPoint;

/* Timestamp order; ties (including all timestamp-less rows) keep CSV
 * order, so the path is deterministic. */
static int trip_cmp(const void *a, const void *b)
{
    const TripPoint *x = a, *y = b;
    if (x->tkey != y->tkey) return x->tkey < y->tkey ? -1 : 1;
    return x->order - y->order;
}

/* Filled disc, used as the brush for the path line. */
static void draw_disc(unsigned char *img, int w, int h, int cx, int cy, int r,
                      unsigned char R, unsigned char G, unsigned char B)
{
    for (int dy = -r; dy <= r; dy++)
        for (int dx = -r; dx <= r; dx++)
            if (dx * dx + dy * dy <= r * r)
                put_px(img, w, h, cx + dx, cy + dy, R, G, B);
}

/* One leg of the journey: a blue line with a white halo, stamped as
 * discs along a Bresenham walk so it stays visible over the tiles.
 * Two passes: the whole halo first, then the whole core. (Stamping
 * both at each step would let each step's halo paint over the
 * previous step's core, leaving a white line.) */
static void draw_path_seg(unsigned char *img, int w, int h,
                          int x0, int y0, int x1, int y1)
{
    for (int pass = 0; pass < 2; pass++) {
        int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
        int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
        int err = dx + dy, x = x0, y = y0;
        for (;;) {
            if (pass == 0) draw_disc(img, w, h, x, y, 4, 255, 255, 255);
            else draw_disc(img, w, h, x, y, 2, 0, 0, 255);
            if (x == x1 && y == y1) break;
            int e2 = 2 * err;
            if (e2 >= dy) { err += dy; x += sx; }
            if (e2 <= dx) { err += dx; y += sy; }
        }
    }
}

static double tri_sign(double x1, double y1, double x2, double y2,
                       double x3, double y3)
{
    return (x1 - x3) * (y2 - y3) - (x2 - x3) * (y1 - y3);
}

static int in_tri(double px, double py,
                  double ax, double ay, double bx, double by,
                  double cx, double cy)
{
    double d1 = tri_sign(px, py, ax, ay, bx, by);
    double d2 = tri_sign(px, py, bx, by, cx, cy);
    double d3 = tri_sign(px, py, cx, cy, ax, ay);
    int neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    int pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

/* Direction arrow at the midpoint of a leg: a small filled triangle
 * pointing along the leg, blue with a white halo. Only drawn when the
 * leg is long enough that the arrow clears both markers. */
static void draw_arrow(unsigned char *img, int w, int h,
                       int x0, int y0, int x1, int y1)
{
    double dx = (double)(x1 - x0), dy = (double)(y1 - y0);
    double len = sqrt(dx * dx + dy * dy);
    if (len < 80.0) return;
    double ux = dx / len, uy = dy / len;   /* along the leg */
    double px = -uy, py = ux;              /* perpendicular */
    double mx = (x0 + x1) / 2.0, my = (y0 + y1) / 2.0;
    /* tip 9px ahead, base 7px back, half-width 5px */
    double ax = mx + ux * 9, ay = my + uy * 9;
    double bx = mx - ux * 7 + px * 5, by = my - uy * 7 + py * 5;
    double cx = mx - ux * 7 - px * 5, cy = my - uy * 7 - py * 5;
    /* halo: same triangle grown 1.6x about its centroid */
    double gx = (ax + bx + cx) / 3.0, gy = (ay + by + cy) / 3.0;
    double ax2 = gx + (ax - gx) * 1.6, ay2 = gy + (ay - gy) * 1.6;
    double bx2 = gx + (bx - gx) * 1.6, by2 = gy + (by - gy) * 1.6;
    double cx2 = gx + (cx - gx) * 1.6, cy2 = gy + (cy - gy) * 1.6;
    int minx = (int)floor(fmin(fmin(ax2, bx2), cx2)) - 1;
    int maxx = (int)ceil(fmax(fmax(ax2, bx2), cx2)) + 1;
    int miny = (int)floor(fmin(fmin(ay2, by2), cy2)) - 1;
    int maxy = (int)ceil(fmax(fmax(ay2, by2), cy2)) + 1;
    for (int y = miny; y <= maxy; y++) {
        for (int x = minx; x <= maxx; x++) {
            double cxp = x + 0.5, cyp = y + 0.5;
            if (in_tri(cxp, cyp, ax2, ay2, bx2, by2, cx2, cy2))
                put_px(img, w, h, x, y, 255, 255, 255);
            if (in_tri(cxp, cyp, ax, ay, bx, by, cx, cy))
                put_px(img, w, h, x, y, 0, 0, 255);
        }
    }
}

/* Time label next to a marker: white plaque, black text, upper-right
 * of the marker, flipped to the left (or below) at the image edge. */
static void draw_time_label(unsigned char *img, int w, int h,
                            int mx, int my, const char *text)
{
    int tw = text_width(text);
    int lx = mx + 12, ly = my - 18;
    if (lx + tw + 8 > w) lx = mx - 12 - (tw + 8);
    if (lx < 0) lx = 0;
    if (ly < 0) ly = my + 12;
    if (ly + 13 > h) ly = h - 13;
    if (ly < 0) ly = 0;
    fill_rect(img, w, h, lx, ly, tw + 8, 13, 255, 255, 255);
    draw_text(img, w, h, lx + 4, ly + 3, text, 0, 0, 0);
}

/* ---- stag CSV reading ---- */

static void free_csv_fields(char **fields, int n)
{
    if (!fields) return;
    for (int i = 0; i < n; i++) free(fields[i]);
    free(fields);
}

static int csv_add_field(char ***fields, int *n, int *cap, const char *buf)
{
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 8;
        char **nf = realloc(*fields, sizeof *nf * (size_t)nc);
        if (!nf) return -1;
        *fields = nf; *cap = nc;
    }
    (*fields)[*n] = strdup(buf);
    if (!(*fields)[*n]) return -1;
    (*n)++;
    return 0;
}

/* Split one CSV line into fields. Handles stag's quoting: a field
 * containing ',' '"' or a newline is wrapped in '"' with '""' for a
 * quote. Returns the field count, or -1 on allocation failure.
 * Caller frees with free_csv_fields(). */
static int split_csv_line(char *line, char ***out)
{
    char **fields = NULL;
    int n = 0, cap = 0;
    char *buf = malloc(strlen(line) + 1);
    if (!buf) return -1;
    size_t blen = 0;
    int in_quotes = 0;
    int rc = -1;
    for (char *p = line; ; p++) {
        char c = *p;
        if (in_quotes) {
            if (c == '"') {
                if (p[1] == '"') { buf[blen++] = '"'; p++; }
                else in_quotes = 0;
            } else if (c == '\0') {
                buf[blen] = '\0';  /* unterminated quote: keep the field */
                if (csv_add_field(&fields, &n, &cap, buf) != 0) goto out;
                rc = n;
                goto out;
            } else buf[blen++] = c;
            continue;
        }
        if (c == '"') { in_quotes = 1; continue; }
        if (c == ',' || c == '\0') {
            buf[blen] = '\0';
            if (csv_add_field(&fields, &n, &cap, buf) != 0) goto out;
            blen = 0;
            if (c == '\0') { rc = n; goto out; }
            continue;
        }
        buf[blen++] = c;
    }
out:
    free(buf);
    if (rc < 0) free_csv_fields(fields, n);
    else *out = fields;
    return rc;
}

/* Parse a stag timestamp into a sort key. Accepts the ISO form the
 * decoder prints ("YYYY-MM-DD HH:MM:SS", date-only "YYYY-MM-DD") and
 * the EXIF-colon form the fallback path passes through
 * ("YYYY:MM:DD HH:MM:SS"). Returns 1 on success, filling the sort
 * key and the label pieces; 0 when there is no usable timestamp
 * (a time-only value is also 0: with no date it cannot be ordered). */
static int parse_trip_time(const char *s, long long *key, int *has_clock,
                           int *mo, int *dy, int *hh, int *mi)
{
    int y = 0, m = 0, d = 0, h = 0, mn = 0, sec = 0, n = 0;
    if (!s || !*s) return 0;
    n = sscanf(s, "%d-%d-%d %d:%d:%d", &y, &m, &d, &h, &mn, &sec);
    if (n < 3)
        n = sscanf(s, "%d:%d:%d %d:%d:%d", &y, &m, &d, &h, &mn, &sec);
    if (n < 3) return 0;
    if (n < 6) { h = 0; mn = 0; sec = 0; }
    if (m < 1 || m > 12 || d < 1 || d > 31 || h < 0 || h > 23 ||
        mn < 0 || mn > 59 || sec < 0 || sec > 59) return 0;
    *key = (((((long long)y * 12 + (m - 1)) * 31 + (d - 1)) * 24 + h) * 60 + mn) * 60 + sec;
    *has_clock = (n >= 5);
    *mo = m; *dy = d; *hh = h; *mi = mn;
    return 1;
}

/* "MM-DD HH:MM" for a full timestamp, "MM-DD" for a date-only one.
 * The year is omitted: a trip path fits on one map, and the year is
 * in the CSV. Times are UTC, as stag prints them. */
static void trip_label(char *buf, size_t n, const TripPoint *t)
{
    if (t->has_clock)
        snprintf(buf, n, "%02d-%02d %02d:%02d", t->mo, t->dy, t->hh, t->mi);
    else
        snprintf(buf, n, "%02d-%02d", t->mo, t->dy);
}

/* Strict decimal: strtod must consume the whole field (modulo
 * surrounding blanks). Returns 1 on success. */
static int parse_coord(const char *s, double *v)
{
    if (!s || !*s) return 0;
    char *end = NULL;
    double x = strtod(s, &end);
    if (end == s) return 0;
    while (*end == ' ' || *end == '\t') end++;
    if (*end != '\0') return 0;
    *v = x;
    return 1;
}

/* Read a stag CSV into timestamp-sorted TripPoints. Returns 0 on
 * success, -1 on any fatal problem (unreadable file, bad header, no
 * geotagged rows). Rows with empty coordinates are skipped silently
 * (the CSV's empty-coords rule); rows with garbage coordinates are
 * warned about and skipped. *out_rows counts data rows seen. */
static int read_trip_csv(const char *path, TripPoint **out_pts, int *out_n,
                         int *out_rows)
{
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "%s: cannot read '%s': %s\n", prog, path, strerror(errno));
        return -1;
    }
    char *line = NULL;
    size_t cap = 0;
    ssize_t len = getline(&line, &cap, fp);
    if (len < 0) {
        fprintf(stderr, "%s: '%s' is empty -- not a stag CSV\n", prog, path);
        fclose(fp);
        free(line);
        return -1;
    }
    while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
    {
        static const char want[] = "file,format,latitude,longitude";
        size_t wlen = strlen(want);
        if (strncmp(line, want, wlen) != 0 ||
            (line[wlen] != ',' && line[wlen] != '\0')) {
            fprintf(stderr, "%s: '%s' is not a stag CSV (bad header -- expected "
                    "'file,format,latitude,longitude,...')\n", prog, path);
            fclose(fp);
            free(line);
            return -1;
        }
    }
    TripPoint *pts = NULL;
    int npts = 0, rows = 0, skipped = 0;
    int rc = -1;
    while ((len = getline(&line, &cap, fp)) >= 0) {
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;  /* blank line */
        rows++;
        char **f = NULL;
        int nf = split_csv_line(line, &f);
        if (nf < 0) {
            fprintf(stderr, "%s: out of memory\n", prog);
            goto out;
        }
        if (nf < 7) {
            fprintf(stderr, "%s: skipping malformed row %d (%d field(s))\n", prog, rows, nf);
            free_csv_fields(f, nf);
            skipped++;
            continue;
        }
        double lat = 0, lon = 0;
        if (f[2][0] == '\0' && f[3][0] == '\0') {
            free_csv_fields(f, nf);  /* no geotag: the empty-coords rule */
            continue;
        }
        if (!parse_coord(f[2], &lat) || !parse_coord(f[3], &lon) ||
            lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) {
            fprintf(stderr, "%s: skipping row %d ('%s'): bad coordinates\n", prog, rows, f[0]);
            free_csv_fields(f, nf);
            skipped++;
            continue;
        }
        TripPoint *nb = realloc(pts, sizeof *pts * (size_t)(npts + 1));
        if (!nb) { fprintf(stderr, "%s: out of memory\n", prog); free_csv_fields(f, nf); goto out; }
        pts = nb;
        TripPoint *t = &pts[npts];
        memset(t, 0, sizeof *t);
        t->g.latitude = lat;
        t->g.longitude = lon;
        t->g.found = 1;
        snprintf(t->g.timestamp, sizeof t->g.timestamp, "%s", f[6]);
        snprintf(t->file, sizeof t->file, "%s", f[0]);
        t->order = rows;
        t->tkey = LLONG_MAX;
        {
            long long key = 0;
            int hc = 0, mo = 0, dy = 0, hh = 0, mi = 0;
            if (parse_trip_time(f[6], &key, &hc, &mo, &dy, &hh, &mi)) {
                t->tkey = key;
                t->has_time = 1;
                t->has_clock = hc;
                t->mo = mo; t->dy = dy; t->hh = hh; t->mi = mi;
            }
        }
        npts++;
        free_csv_fields(f, nf);
    }
    if (npts == 0) {
        fprintf(stderr, "%s: no geotagged rows in '%s' -- nothing to plot\n", prog, path);
        goto out;
    }
    qsort(pts, (size_t)npts, sizeof *pts, trip_cmp);
    if (skipped)
        fprintf(stderr, "%s: skipped %d malformed row(s)\n", prog, skipped);
    *out_pts = pts;
    *out_n = npts;
    *out_rows = rows;
    rc = 0;
out:
    if (rc != 0) free(pts);
    fclose(fp);
    free(line);
    return rc;
}

static int trip_main(int argc, char **argv)
{
    const char *csv = NULL;
    const char *outfile = "trip.png";
    if (argc > 1) csv = argv[1];
    if (argc > 2) outfile = argv[2];
    if (!csv || argc > 3) {
        fprintf(stderr, "usage: sgeo --trip <csv> [outfile]\n");
        return 2;
    }

    TripPoint *trip = NULL;
    int ntrip = 0, rows = 0;
    if (read_trip_csv(csv, &trip, &ntrip, &rows) != 0)
        return 1;

    Geotag *pts = malloc(sizeof *pts * (size_t)ntrip);
    if (!pts) { fprintf(stderr, "%s: out of memory\n", prog); free(trip); return 1; }
    int ntimed = 0;
    for (int i = 0; i < ntrip; i++) {
        pts[i] = trip[i].g;
        if (trip[i].has_time) ntimed++;
    }

    int zoom = pick_zoom(pts, ntrip);
    double *xs = malloc(sizeof *xs * (size_t)ntrip);
    double *ys = malloc(sizeof *ys * (size_t)ntrip);
    if (!xs || !ys) {
        fprintf(stderr, "%s: out of memory\n", prog);
        free(xs); free(ys); free(pts); free(trip);
        return 1;
    }
    for (int i = 0; i < ntrip; i++) {
        xs[i] = lon_to_px(pts[i].longitude, zoom);
        ys[i] = lat_to_px(pts[i].latitude, zoom);
    }
    TileRange r;
    compute_range(xs, ys, ntrip, zoom, &r);
    int w = (r.tx1 - r.tx0 + 1) * TILE_PX;
    int h = (r.ty1 - r.ty0 + 1) * TILE_PX;
    int ox = r.tx0 * TILE_PX, oy = r.ty0 * TILE_PX;

    unsigned char *img = malloc((size_t)w * h * 3);
    if (!img) {
        fprintf(stderr, "%s: out of memory\n", prog);
        free(xs); free(ys); free(pts); free(trip);
        return 1;
    }
    memset(img, 0xF2, (size_t)w * h * 3);

    const char *base = getenv("SGEO_TILE_BASE");
    if (!base || !*base) base = "https://tile.openstreetmap.org";
    int rc = 1;
    if (fetch_tiles(base, &r, img, w) != 0) goto done;

    /* The journey, in timestamp order: legs, then direction arrows,
     * then markers, then time labels. Markers sit on top of the line. */
    for (int i = 1; i < ntrip; i++)
        draw_path_seg(img, w, h,
                      (int)lrint(xs[i - 1]) - ox, (int)lrint(ys[i - 1]) - oy,
                      (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy);
    for (int i = 1; i < ntrip; i++)
        draw_arrow(img, w, h,
                   (int)lrint(xs[i - 1]) - ox, (int)lrint(ys[i - 1]) - oy,
                   (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy);
    for (int i = 0; i < ntrip; i++)
        draw_marker(img, w, h, (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy);
    for (int i = 0; i < ntrip; i++) {
        if (!trip[i].has_time) continue;
        char label[16];
        trip_label(label, sizeof label, &trip[i]);
        draw_time_label(img, w, h,
                        (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy, label);
    }

    draw_attribution(img, w, h);

    if (write_png(outfile, img, w, h) != 0) {
        remove(outfile);
        goto done;
    }
    fprintf(stderr, "%s: %d row(s) in '%s', %d point(s), %d with timestamps, "
            "zoom %d, %dx%d, %d tile(s) -> %s\n",
            prog, rows, csv, ntrip, ntimed, zoom, w, h, tile_count(&r), outfile);
    rc = 0;
done:
    free(img);
    free(xs); free(ys);
    free(pts);
    free(trip);
    return rc;
}

/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "--trip") == 0)
        return trip_main(argc - 1, argv + 1);

    const char *dir = ".";
    const char *outfile = "map.png";
    if (argc > 1) dir = argv[1];
    if (argc > 2) outfile = argv[2];
    if (argc > 3) {
        fprintf(stderr, "usage: sgeo [dir] [outfile]\n");
        return 2;
    }

    char **names = NULL;
    int n = 0;
    if (collect_media_files(dir, &names, &n) != 0) {
        fprintf(stderr, "%s: cannot open directory '%s': %s\n",
                prog, dir, strerror(errno));
        return 1;
    }

    Geotag *pts = NULL;
    int npts = 0;
    int rc = 1;
    for (int i = 0; i < n; i++) {
        char full[PATH_MAX];
        if (snprintf(full, sizeof full, "%s/%s", dir, names[i]) >= (int)sizeof full) {
            fprintf(stderr, "%s: path too long: '%s/%s'\n", prog, dir, names[i]);
            goto done;
        }
        Geotag g;
        if (extract_geotag(full, &g) != 0) {
            fprintf(stderr, "%s: cannot run sfile on '%s' "
                    "(set $SFILE or put sfile on PATH)\n", prog, full);
            goto done;
        }
        if (!g.found) continue;
        Geotag *nb = realloc(pts, sizeof *pts * (size_t)(npts + 1));
        if (!nb) { fprintf(stderr, "%s: out of memory\n", prog); goto done; }
        pts = nb;
        pts[npts++] = g;
    }
    if (npts == 0) {
        fprintf(stderr, "%s: no geotagged files found in '%s' -- nothing to plot\n",
                prog, dir);
        goto done;  /* no output file is written */
    }

    int zoom = pick_zoom(pts, npts);
    double *xs = malloc(sizeof *xs * (size_t)npts);
    double *ys = malloc(sizeof *ys * (size_t)npts);
    if (!xs || !ys) { fprintf(stderr, "%s: out of memory\n", prog); goto done; }
    for (int i = 0; i < npts; i++) {
        xs[i] = lon_to_px(pts[i].longitude, zoom);
        ys[i] = lat_to_px(pts[i].latitude, zoom);
    }
    TileRange r;
    compute_range(xs, ys, npts, zoom, &r);
    int w = (r.tx1 - r.tx0 + 1) * TILE_PX;
    int h = (r.ty1 - r.ty0 + 1) * TILE_PX;
    int ox = r.tx0 * TILE_PX, oy = r.ty0 * TILE_PX;

    unsigned char *img = malloc((size_t)w * h * 3);
    if (!img) { fprintf(stderr, "%s: out of memory\n", prog); goto done; }
    memset(img, 0xF2, (size_t)w * h * 3);  /* pale grey until tiles land */

    const char *base = getenv("SGEO_TILE_BASE");
    if (!base || !*base) base = "https://tile.openstreetmap.org";
    if (fetch_tiles(base, &r, img, w) != 0) { free(img); free(xs); free(ys); goto done; }

    for (int i = 0; i < npts; i++)
        draw_marker(img, w, h, (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy);
    free(xs); free(ys);

    draw_attribution(img, w, h);

    if (write_png(outfile, img, w, h) != 0) {
        remove(outfile);
        free(img);
        goto done;
    }
    free(img);
    fprintf(stderr, "%s: %d file(s), %d geotagged, zoom %d, %dx%d, %d tile(s) -> %s\n",
            prog, n, npts, zoom, w, h, tile_count(&r), outfile);
    rc = 0;

done:
    free(pts);
    free_media_list(names, n);
    return rc;
}
