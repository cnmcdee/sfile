/* geotag_client.c -- client side of the stag/sgeo <-> sfile seam.
 *
 * FIELD-NAME CONTRACT (see docs/geotag-contract.md for the full text):
 * stag/sgeo run the `sfile` binary on each file and parse its stdout.
 * The decoder prints a "Geotagging:" section; this parser accepts:
 *
 *   source: EXIF GPS
 *   gps_latitude: 37.774929 (37°46'29.64"N)      -- decimal degrees first
 *   gps_longitude: -122.419418 (122°25'9.90"W)
 *   gps_altitude_m: 12.000 (above sea level)
 *   gps_datum: WGS-84
 *   gps_datetime_utc: 2024:05:01 12:34:56
 *   none found (searched ...)                      -- no geotag
 *
 * and, as a fallback, the EXIF tag-name forms, either as "key: value"
 * lines or as rows of sfile's uniform header table:
 *
 *   GPSLatitude: 37/1, 46/1, 2964/100   GPSLatitudeRef: N
 *   GPSLongitude: 122/1, 25/1, 990/100  GPSLongitudeRef: W
 *   GPSAltitude: 12/1                   GPSAltitudeRef: 0
 *   GPSDateStamp: 2024:05:01            GPSTimeStamp: 12/1, 34/1, 56/1
 *
 * DMS rationals plus hemisphere refs are converted to signed decimal
 * degrees. Datum is WGS-84 unless the decoder says otherwise. When the
 * decoder reports several sources, the FIRST one wins.
 *
 * This module never parses image/video containers itself -- that is the
 * decoder's job, inside sfile.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "geotag_client.h"

#define GEO_OUT_CAP (1u << 20)  /* 1 MiB of sfile output is plenty */

/* ---- locating the sfile binary ---- */

static int path_has_exec(const char *dir, const char *name, char *buf, size_t n) {
    if (snprintf(buf, n, "%s/%s", dir, name) >= (int)n) return 0;
    return access(buf, X_OK) == 0;
}

int find_sfile(char *buf, size_t n) {
    const char *env = getenv("SFILE");
    if (env && *env) {
        if (access(env, X_OK) == 0) {
            snprintf(buf, n, "%s", env);
            return 1;
        }
        return 0;  /* $SFILE set but not executable: fail loudly, no guessing */
    }
    const char *path = getenv("PATH");
    if (path && *path) {
        char *copy = strdup(path);
        if (copy) {
            char *save = NULL, *dir;
            for (dir = strtok_r(copy, ":", &save); dir;
                 dir = strtok_r(NULL, ":", &save)) {
                if (path_has_exec(*dir ? dir : ".", "sfile", buf, n)) {
                    free(copy);
                    return 1;
                }
            }
            free(copy);
        }
    }
    /* alongside this executable (/proc/self/exe, Linux) */
    char self[PATH_MAX];
    ssize_t m = readlink("/proc/self/exe", self, sizeof self - 1);
    if (m > 0) {
        self[m] = 0;
        char *slash = strrchr(self, '/');
        if (slash) {
            *slash = 0;
            if (path_has_exec(self, "sfile", buf, n)) return 1;
        }
    }
    return 0;
}

/* ---- running sfile ---- */

/* Run sfile on path, capturing stdout. Returns a malloc'd NUL-terminated
 * buffer, or NULL if sfile could not be run. The exit status is stored in
 * *status_out when non-NULL (sfile exit 3 = unknown format still yields
 * usable output, so callers parse the buffer regardless). */
static char *run_sfile(const char *sfile, const char *path, int *status_out) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(pipefd[0]); close(pipefd[1]); return NULL; }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        /* stderr stays the caller's: sfile usage/file errors are its own */
        execl(sfile, "sfile", path, (char *)NULL);
        _exit(127);
    }
    close(pipefd[1]);
    size_t cap = 65536, len = 0;
    char *out = malloc(cap);
    if (!out) { close(pipefd[0]); return NULL; }
    for (;;) {
        if (len + 8192 >= cap) {
            if (cap >= GEO_OUT_CAP) break;
            cap *= 2;
            char *nb = realloc(out, cap);
            if (!nb) { free(out); close(pipefd[0]); return NULL; }
            out = nb;
        }
        ssize_t r = read(pipefd[0], out + len, cap - len - 1);
        if (r < 0) { if (errno == EINTR) continue; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
    out[len] = 0;
    if (status_out) *status_out = status;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127 && len == 0) {
        free(out);  /* exec failed: sfile binary unusable */
        return NULL;
    }
    return out;
}

/* ---- value parsing ---- */

static double dabs(double v) { return v < 0 ? -v : v; }

/* "num/den" rational; returns 0 on failure. */
static int parse_rational(const char *s, double *out) {
    char *end = NULL;
    double num = strtod(s, &end);
    if (end == s) return 0;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '/') { *out = num; return 1; }
    const char *d = end + 1;
    double den = strtod(d, &end);
    if (end == d || den == 0) return 0;
    *out = num / den;
    return 1;
}

/* Parse one coordinate value into decimal degrees.
 * Accepts: plain decimal ("37.774929"), DMS rationals
 * ("37/1, 46/1, 2964/100"), DMS with symbols ("37°46'29.64\"N").
 * On success returns 1 and sets *hemi to the hemisphere letter found in
 * the value itself (N/S/E/W), or 0 if none. */
static int parse_coord_value(const char *s, double *out, char *hemi) {
    while (*s && isspace((unsigned char)*s)) s++;
    *hemi = 0;
    /* A parenthesised DMS display after a decimal ("37.774929 (37°...N)"):
     * the decimal before it is authoritative; ignore the rest. */
    {
        const char *paren = strchr(s, '(');
        if (paren) {
            char *end = NULL;
            double v = strtod(s, &end);
            if (end != s && end <= paren) {
                /* hemisphere letter, if any, lives after the paren */
                const char *q = paren;
                while (*q) {
                    if (*q == 'N' || *q == 'S' || *q == 'E' || *q == 'W' ||
                        *q == 'n' || *q == 's' || *q == 'e' || *q == 'w')
                        *hemi = *q;
                    q++;
                }
                *out = v;
                return 1;
            }
        }
    }
    /* DMS rationals: contains '/' and ',' */
    if (strchr(s, '/') && strchr(s, ',')) {
        double comp[3] = { 0, 0, 0 };
        int ncomp = 0;
        char buf[128];
        snprintf(buf, sizeof buf, "%s", s);
        char *save = NULL, *tok;
        for (tok = strtok_r(buf, ",", &save); tok && ncomp < 3;
             tok = strtok_r(NULL, ",", &save)) {
            /* trailing hemisphere letter may ride on the last component */
            size_t L = strlen(tok);
            while (L > 0 && isspace((unsigned char)tok[L - 1])) tok[--L] = 0;
            if (L > 0 && isalpha((unsigned char)tok[L - 1])) {
                *hemi = tok[L - 1];
                tok[--L] = 0;
            }
            if (!parse_rational(tok, &comp[ncomp])) return 0;
            ncomp++;
        }
        if (ncomp == 0) return 0;
        *out = comp[0] + comp[1] / 60.0 + comp[2] / 3600.0;
        return 1;
    }
    /* DMS with symbols or plain decimal: scan the leading numbers. */
    {
        double comp[3] = { 0, 0, 0 };
        int ncomp = 0;
        const char *p = s;
        while (*p && ncomp < 3) {
            while (*p && !(isdigit((unsigned char)*p) || *p == '-' ||
                           *p == '+' || *p == '.')) {
                if (*p == 'N' || *p == 'S' || *p == 'E' || *p == 'W' ||
                    *p == 'n' || *p == 's' || *p == 'e' || *p == 'w')
                    *hemi = *p;
                p++;
            }
            if (!*p) break;
            char *end = NULL;
            double v = strtod(p, &end);
            if (end == p) break;
            comp[ncomp++] = v;
            p = end;
        }
        if (ncomp == 0) return 0;
        if (ncomp == 1) { *out = comp[0]; return 1; }
        *out = comp[0] + comp[1] / 60.0 + comp[2] / 3600.0;
        /* a negative degrees part already carries the sign */
        if (comp[0] < 0) *out = -dabs(*out);
        return 1;
    }
}

/* Normalise a key for matching: lowercase, drop '_', ' ', '-'. */
static void norm_key(const char *s, char *out, size_t n) {
    size_t m = 0;
    for (; *s && m + 1 < n; s++) {
        if (*s == '_' || *s == ' ' || *s == '-' || *s == '\t') continue;
        out[m++] = (char)tolower((unsigned char)*s);
    }
    out[m] = 0;
}

static int all_digits(const char *s) {
    if (!*s) return 0;
    for (; *s; s++) if (!isdigit((unsigned char)*s)) return 0;
    return 1;
}

/* ---- output parsing ---- */

typedef struct {
    int seen_source;     /* a source: line was seen (first block only) */
    int done;            /* second source: seen: stop parsing geo keys */
    int have_lat, have_lon;
    double lat, lon;
    char lat_hemi, lon_hemi;
    char lat_ref, lon_ref;
    int have_alt;
    double alt;
    int alt_below;       /* from "(below sea level)" or GPSAltitudeRef 1 */
    int have_alt_ref;
    char datum[48];
    char date[16];       /* YYYY:MM:DD */
    char time[16];       /* HH:MM:SS */
    char datetime[48];   /* combined, or gps_datetime_utc verbatim */
    char source[64];
} GeoParse;

static void apply_key(GeoParse *g, const char *key, const char *val) {
    char nk[64];
    norm_key(key, nk, sizeof nk);
    if (strcmp(nk, "source") == 0) {
        if (g->seen_source) { g->done = 1; return; }  /* second block: stop */
        g->seen_source = 1;
        snprintf(g->source, sizeof g->source, "%s", val);
        /* trim trailing whitespace */
        size_t L = strlen(g->source);
        while (L > 0 && isspace((unsigned char)g->source[L - 1]))
            g->source[--L] = 0;
        return;
    }
    if (g->done) return;
    if (strcmp(nk, "gpslatitude") == 0) {
        char h = 0;
        double v;
        if (parse_coord_value(val, &v, &h)) {
            g->lat = v; g->have_lat = 1;
            if (h) g->lat_hemi = h;
        }
    } else if (strcmp(nk, "gpslatituderef") == 0) {
        if (*val) g->lat_ref = *val;
    } else if (strcmp(nk, "gpslongitude") == 0) {
        char h = 0;
        double v;
        if (parse_coord_value(val, &v, &h)) {
            g->lon = v; g->have_lon = 1;
            if (h) g->lon_hemi = h;
        }
    } else if (strcmp(nk, "gpslongituderef") == 0) {
        if (*val) g->lon_ref = *val;
    } else if (strcmp(nk, "gpsaltitude") == 0 ||
               strcmp(nk, "gpsaltitudem") == 0) {
        double v;
        int ok = 0;
        if (strchr(val, '/')) ok = parse_rational(val, &v);
        if (!ok) {
            char *end = NULL;
            v = strtod(val, &end);
            ok = (end != val);
        }
        if (ok) {
            g->alt = v; g->have_alt = 1;
            if (strstr(val, "below")) g->alt_below = 1;
            if (strstr(val, "above")) g->alt_below = 0;
        }
    } else if (strcmp(nk, "gpsaltituderef") == 0) {
        g->have_alt_ref = 1;
        if (*val == '1' || strstr(val, "below")) g->alt_below = 1;
        else g->alt_below = 0;
    } else if (strcmp(nk, "gpsdatum") == 0 || strcmp(nk, "gpsmapdatum") == 0) {
        snprintf(g->datum, sizeof g->datum, "%s", val);
        size_t L = strlen(g->datum);
        while (L > 0 && isspace((unsigned char)g->datum[L - 1]))
            g->datum[--L] = 0;
    } else if (strcmp(nk, "gpsdatetimeutc") == 0 ||
               strcmp(nk, "gpsdatetime") == 0) {
        snprintf(g->datetime, sizeof g->datetime, "%s", val);
        size_t L = strlen(g->datetime);
        while (L > 0 && isspace((unsigned char)g->datetime[L - 1]))
            g->datetime[--L] = 0;
    } else if (strcmp(nk, "gpsdatestamp") == 0) {
        snprintf(g->date, sizeof g->date, "%.10s", val);
    } else if (strcmp(nk, "gpstimestamp") == 0) {
        /* "HH:MM:SS" or rationals "12/1, 34/1, 56/1" */
        if (strchr(val, ':') && !strchr(val, '/')) {
            snprintf(g->time, sizeof g->time, "%.8s", val);
        } else if (strchr(val, '/')) {
            double comp[3] = { 0, 0, 0 };
            char buf[64];
            snprintf(buf, sizeof buf, "%s", val);
            char *save = NULL, *tok;
            int n = 0;
            for (tok = strtok_r(buf, ",", &save); tok && n < 3;
                 tok = strtok_r(NULL, ",", &save)) {
                if (parse_rational(tok, &comp[n])) n++;
            }
            if (n == 3)
                snprintf(g->time, sizeof g->time, "%02d:%02d:%02d",
                         (int)comp[0], (int)comp[1], (int)comp[2]);
        }
    }
}

/* Split one output line into a (key, value) pair, if it looks like one.
 * Handles "key: value" lines and uniform-table rows
 * ("  <offset> <size> <field> <value>"). Returns 1 on success. */
static int split_line(char *line, char **key_out, char **val_out) {
    while (*line && isspace((unsigned char)*line)) line++;
    if (!*line) return 0;
    char *colon = strchr(line, ':');
    if (colon) {
        /* a "key: value" line -- but not a bare time or a table row whose
         * value merely contains a colon; keys have no spaces... except
         * "GPS map datum" style keys do. Accept any key up to the colon
         * as long as it is short and has no digits at the start. */
        if (colon - line < 40 && !isdigit((unsigned char)line[0])) {
            *colon = 0;
            char *val = colon + 1;
            while (*val && isspace((unsigned char)*val)) val++;
            /* trim trailing whitespace on the key */
            char *k = line + strlen(line);
            while (k > line && isspace((unsigned char)k[-1])) *--k = 0;
            *key_out = line;
            *val_out = val;
            return 1;
        }
    }
    /* uniform-table row: offset size field value... */
    {
        char *save = NULL;
        char *t1 = strtok_r(line, " \t", &save);
        char *t2 = t1 ? strtok_r(NULL, " \t", &save) : NULL;
        char *t3 = t2 ? strtok_r(NULL, " \t", &save) : NULL;
        if (t1 && t2 && t3 && all_digits(t1) && all_digits(t2)) {
            *key_out = t3;
            *val_out = save ? save : (char *)"";
            while (**val_out && isspace((unsigned char)**val_out)) (*val_out)++;
            return 1;
        }
    }
    return 0;
}

static void finish_geo(const GeoParse *g, Geotag *out) {
    memset(out, 0, sizeof *out);
    snprintf(out->format, sizeof out->format, "%s", "unknown");
    if (!g->have_lat || !g->have_lon) return;
    double lat = g->lat, lon = g->lon;
    char lr = g->lat_ref ? g->lat_ref : g->lat_hemi;
    char orr = g->lon_ref ? g->lon_ref : g->lon_hemi;
    if (lr == 'S' || lr == 's') lat = -dabs(lat);
    else if (lr == 'N' || lr == 'n') lat = dabs(lat);
    if (orr == 'W' || orr == 'w') lon = -dabs(lon);
    else if (orr == 'E' || orr == 'e') lon = dabs(lon);
    if (lat < -90.0 || lat > 90.0 || lon < -180.0 || lon > 180.0) return;
    out->found = 1;
    out->latitude = lat;
    out->longitude = lon;
    snprintf(out->source, sizeof out->source, "%s",
             g->source[0] ? g->source : "unknown");
    if (g->have_alt) {
        out->has_altitude = 1;
        /* below-sea-level ref/text forces negative; otherwise keep the
         * parsed sign (a negative value already means below). */
        out->altitude = g->alt_below ? -dabs(g->alt) : g->alt;
    }
    snprintf(out->datum, sizeof out->datum, "%s",
             g->datum[0] ? g->datum : "WGS-84");
    if (g->datetime[0])
        snprintf(out->timestamp, sizeof out->timestamp, "%s", g->datetime);
    else if (g->date[0] && g->time[0])
        snprintf(out->timestamp, sizeof out->timestamp, "%s %s", g->date, g->time);
    else if (g->date[0])
        snprintf(out->timestamp, sizeof out->timestamp, "%s", g->date);
    else if (g->time[0])
        snprintf(out->timestamp, sizeof out->timestamp, "%s", g->time);
}

int extract_geotag(const char *path, Geotag *out) {
    memset(out, 0, sizeof *out);
    snprintf(out->format, sizeof out->format, "%s", "unknown");
    char sfile[PATH_MAX];
    if (!find_sfile(sfile, sizeof sfile)) return -1;
    int status = 0;
    char *txt = run_sfile(sfile, path, &status);
    if (!txt) return -1;

    GeoParse g;
    memset(&g, 0, sizeof g);
    int none_found = 0;

    char *save = NULL;
    for (char *line = strtok_r(txt, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        /* Format line: "Format: NAME (ext) — task N" / "Format: unknown ..." */
        if (strncmp(line, "Format:", 7) == 0) {
            const char *v = line + 7;
            while (*v && isspace((unsigned char)*v)) v++;
            if (strncmp(v, "unknown", 7) == 0) {
                snprintf(out->format, sizeof out->format, "%s", "unknown");
            } else {
                const char *paren = strstr(v, " (");
                size_t m = paren ? (size_t)(paren - v) : strlen(v);
                if (m >= sizeof out->format) m = sizeof out->format - 1;
                memcpy(out->format, v, m);
                out->format[m] = 0;
                /* trim trailing whitespace */
                while (m > 0 && isspace((unsigned char)out->format[m - 1]))
                    out->format[--m] = 0;
            }
            continue;
        }
        if (strstr(line, "none found")) none_found = 1;
        char *key = NULL, *val = NULL;
        char *copy = line;  /* split_line mutates in place; line is ours */
        if (split_line(copy, &key, &val))
            apply_key(&g, key, val);
    }
    (void)none_found;  /* absence of coordinates already means "no geotag" */
    free(txt);

    Geotag tmp;
    finish_geo(&g, &tmp);
    /* keep the parsed format, which finish_geo reset to "unknown" */
    char fmt[64];
    snprintf(fmt, sizeof fmt, "%s", out->format);
    *out = tmp;
    snprintf(out->format, sizeof out->format, "%s", fmt);
    return 0;
}

/* ---- shared directory scan ---- */

static const char *const media_exts[] = {
    "jpg", "jpeg", "png", "gif", "webp", "tif", "tiff",
    "heic", "heif", "avif", "jxl", "bmp", "dib",
    "mp4", "m4v", "mov", "mkv", "webm", "avi",
    "m2ts", "mts", "3gp", "3g2", "mpg", "mpeg", "wmv", "flv", "f4v", "ogv",
    NULL
};

int is_media_file(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name || !dot[1]) return 0;
    const char *ext = dot + 1;
    for (int i = 0; media_exts[i]; i++) {
        const char *a = ext, *b = media_exts[i];
        int eq = 1;
        while (*a && *b) {
            if (tolower((unsigned char)*a) != *b) { eq = 0; break; }
            a++; b++;
        }
        if (eq && *a == 0 && *b == 0) return 1;
    }
    return 0;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int collect_media_files(const char *dir, char ***out_names, int *out_n) {
    *out_names = NULL;
    *out_n = 0;
    DIR *d = opendir(dir);
    if (!d) return -1;
    char **names = NULL;
    int n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;  /* skip dotfiles, . and .. */
        if (!is_media_file(e->d_name)) continue;
        char full[PATH_MAX];
        if (snprintf(full, sizeof full, "%s/%s", dir, e->d_name) >= (int)sizeof full)
            continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (n == cap) {
            cap = cap ? cap * 2 : 32;
            char **nb = realloc(names, (size_t)cap * sizeof *nb);
            if (!nb) break;
            names = nb;
        }
        names[n] = strdup(e->d_name);
        if (!names[n]) break;
        n++;
    }
    closedir(d);
    if (names) qsort(names, (size_t)n, sizeof *names, cmp_str);
    *out_names = names;
    *out_n = n;
    return 0;
}

void free_media_list(char **names, int n) {
    if (!names) return;
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}
