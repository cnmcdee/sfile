/* sgeo.c -- plot geotagged files from a directory on an OpenStreetMap image.
 *
 * Usage: sgeo [dir] [outfile]
 *   dir     directory to scan, non-recursive (default ".")
 *   outfile PNG file to write (default "map.png" in the cwd)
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
 * a message to stderr, exits 1, and writes NO output file.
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
/* Tiny 5x7 bitmap font (attribution only). Each glyph is 7 rows;     */
/* bit 4 of a row is the leftmost pixel. Only the characters in        */
/* "© OpenStreetMap contributors" are defined; anything else is blank. */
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

int main(int argc, char **argv)
{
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
    curl_global_init(CURL_GLOBAL_DEFAULT);
    int fetch_failed = 0;
    for (int ty = r.ty0; ty <= r.ty1 && !fetch_failed; ty++) {
        for (int tx = r.tx0; tx <= r.tx1 && !fetch_failed; tx++) {
            MemBuf m = { NULL, 0, 0 };
            if (fetch_tile(base, zoom, tx, ty, &m) != 0) {
                free(m.data);
                fetch_failed = 1;
                break;
            }
            int tw = 0, th = 0;
            unsigned char *tile = decode_png(m.data, m.len, &tw, &th);
            free(m.data);
            if (!tile) {
                fprintf(stderr, "%s: tile %d/%d/%d is not a decodable PNG\n",
                        prog, zoom, tx, ty);
                fetch_failed = 1;
                break;
            }
            int cw = tw < TILE_PX ? tw : TILE_PX;
            int ch = th < TILE_PX ? th : TILE_PX;
            int dx = (tx - r.tx0) * TILE_PX, dy = (ty - r.ty0) * TILE_PX;
            for (int row = 0; row < ch; row++)
                memcpy(img + ((size_t)(dy + row) * w + dx) * 3,
                       tile + (size_t)row * tw * 3, (size_t)cw * 3);
            free(tile);
        }
    }
    curl_global_cleanup();
    if (fetch_failed) { free(img); free(xs); free(ys); goto done; }

    for (int i = 0; i < npts; i++)
        draw_marker(img, w, h, (int)lrint(xs[i]) - ox, (int)lrint(ys[i]) - oy);
    free(xs); free(ys);

    /* Attribution, drawn on the image: white plaque, black text. */
    {
        static const char attr[] = "\xC2\xA9 OpenStreetMap contributors";
        int tw = text_width(attr);
        int px = 4, py = h - 15;
        if (py < 0) py = 0;
        fill_rect(img, w, h, px, py, tw + 8, 13, 255, 255, 255);
        draw_text(img, w, h, px + 4, py + 3, attr, 0, 0, 0);
    }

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
