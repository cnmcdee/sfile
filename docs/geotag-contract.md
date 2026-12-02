# Geotag contract: what sfile prints, what the client parser accepts

Coordination doc for the two sides of the geotag seam:

- **Decoder side** — `src/geotag.c` (`decode_geotag()`), owned by the
  geotagging-decoder work. It walks the real container structures
  (EXIF GPS IFD, XMP, QuickTime location, GeoTIFF, ...) and prints a
  `Geotagging:` section.
- **Client side** — `src/geotag_client.c` (`extract_geotag()`), owned by
  the stag/sgeo work. It runs the `sfile` binary, captures stdout, and
  parses the section below into a `Geotag`. stag and sgeo never parse
  image/video containers themselves.

If the decoder changes what it prints, this doc and the client parser
change together. The client deliberately accepts *more* than the
decoder currently prints (the fallback forms in §3), so older sfile
output keeps working.

## 1. The section format (what the decoder prints)

Printed once per file, after the format header, for every format that
has a geotagging mechanism. One block per location found (up to 8),
each block starting with a `source:` line:

```
Geotagging:
  source: EXIF GPS
  gps_latitude: 37.774929 (37°46'29.64"N)
  gps_longitude: -122.419418 (122°25'9.90"W)
  gps_altitude_m: 12.000 (above sea level)
  gps_datum: WGS-84
  gps_datetime_utc: 2024-05-01 12:34:56
```

Field rules:

| Line | Meaning |
| ---- | ------- |
| `source: <text>` | Where the location came from, e.g. `EXIF GPS`, `XMP`, `QuickTime location`. Starts a new block. |
| `gps_latitude: <decimal> (<DMS>)` | Signed decimal degrees, WGS-84, 6 decimals. The parenthesised DMS display (`37°46'29.64"N`) is display-only; the decimal before it is authoritative. |
| `gps_longitude: <decimal> (<DMS>)` | Same, signed decimal degrees. |
| `gps_altitude_m: <value> (above\|below sea level)` | Metres above sea level, 3 decimals. Only printed when an altitude was recovered. `(below sea level)` means the value is a depth (client negates it). |
| `gps_datum: <text>` | Datum as recorded, usually `WGS-84`. Some sources append a qualifier in parentheses, e.g. `WGS-84 (EPSG:4326)` (GeoTIFF), `WGS-84 (ISO 6709 default)` (QuickTime location), `WGS-84 (OpenEXR default)`. Only printed when known. |
| `gps_datetime_utc: <datetime>` | UTC timestamp, ISO `YYYY-MM-DD HH:MM:SS`. The decoder normalises EXIF dates (`YYYY:MM:DD` as stored) to dashes so the field is machine-parseable. Date only (`YYYY-MM-DD`) when no time was recovered, time only when no date was. Only printed when known. |

No location found (format has a mechanism, but this file carries
none):

```
Geotagging:
  none found (searched EXIF GPS IFD in JPEG APP1; XMP in JPEG APP1)
```

The parenthesised text names what was searched; the client ignores
it — absence of coordinates already means "no geotag".

Formats with **no** geotagging mechanism print **no** `Geotagging:`
section at all; the client treats that the same as "none found".

## 2. Client semantics

- **First source wins.** When the decoder prints several blocks, the
  client parses the first block only; a second `source:` line stops
  parsing. (The decoder prints blocks in its own priority order.)
- **A geotag counts only if both latitude and longitude parse** and
  are in range (latitude ±90, longitude ±180); otherwise `found = 0`.
- **Datum** defaults to `WGS-84` when a location was found and no
  `gps_datum` line was printed. **Source** defaults to `unknown`
  when no `source:` line was seen.
- **Timestamp** is passed through verbatim from `gps_datetime_utc`,
  or assembled from the fallback date/time tags (§3).
- **Format name** comes from sfile's `Format:` line
  (`Format: NAME (ext) — task N` → `NAME`; `Format: unknown ...` →
  `unknown`).

## 3. Fallback forms the client also accepts

The decoder is not the only producer of GPS text: sfile's generic
header dump can also show the raw EXIF GPS tags. The client accepts
those too, so a file whose GPS tags appear in the uniform header
table still yields a geotag. Either of these forms works:

Key: value lines (as printed, or as rows of sfile's uniform table,
`offset size field value...`):

```
GPSLatitude: 37/1, 46/1, 2964/100   GPSLatitudeRef: N
GPSLongitude: 122/1, 25/1, 990/100  GPSLongitudeRef: W
GPSAltitude: 12/1                   GPSAltitudeRef: 0
GPSDateStamp: 2024:05:01            GPSTimeStamp: 12/1, 34/1, 56/1
```

Accepted variants:

- **Key matching** is case-insensitive and ignores `_`, space and
  `-` in the key, so `GPSLatitude`, `gps_latitude`, `GPS latitude`
  and `GPS map datum` all match. `gps_mapdatum` is accepted as an
  alias of `gps_datum`; `gps_datetime` as an alias of
  `gps_datetime_utc`.
- **Coordinate values** may be a plain decimal (`37.774929`), DMS
  rationals (`37/1, 46/1, 2964/100`), or DMS with symbols
  (`37°46'29.64"N`). A hemisphere letter in the value (`N`/`S`/
  `E`/`W`) applies, but an explicit `...Ref` tag wins over it:
  `S`/`W` negate, `N`/`E` keep positive.
- **Altitude** may be a rational (`12/1`) or a decimal; `GPSAltitudeRef`
  `1` (or the words `below sea level`) negates it, `0` / `above`
  keeps it positive.
- **Timestamp** may come from `gps_datetime_utc` verbatim, or from
  `GPSDateStamp` (`YYYY:MM:DD`) plus `GPSTimeStamp` (either
  `HH:MM:SS` or rationals `12/1, 34/1, 56/1`).

## 4. What stag/sgeo do with a parsed Geotag

stag writes one CSV row per scanned file with the columns
`file,format,latitude,longitude,altitude,datum,timestamp,source`
(latitude/longitude `%.6f`, altitude `%.3f`, empty when absent).
sgeo plots one marker per file with `found == 1`, at
(latitude, longitude). Both tools get the format name from the same
parsed `Format:` line.
