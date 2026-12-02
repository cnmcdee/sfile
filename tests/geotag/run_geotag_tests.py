#!/usr/bin/env python3
"""run_geotag_tests.py -- round-trip checks for sfile's geotagging decoder.

For each fixture in tests/geotag/ (built by make_geotag_tests.py), run
./sfile on it and assert the known GPS values appear in the Geotagging
section. Exit non-zero if any check fails.

Usage: python3 run_geotag_tests.py [sfile_binary] [fixtures_dir]
"""
import os
import subprocess
import sys

SFILE = sys.argv[1] if len(sys.argv) > 1 else "./sfile"
FIX = sys.argv[2] if len(sys.argv) > 2 else os.path.dirname(os.path.abspath(__file__))

LAT = "gps_latitude: 37.774900"
LON = "gps_longitude: -122.419400"
ALT10 = "gps_altitude_m: 10.000 (above sea level)"
DATUM = "gps_datum: WGS-84"
WHEN = "gps_datetime_utc: 2026-12-01 12:34:56"
NONE = "none found"

CASES = {
    'test-gps.jpg': [LAT, LON, ALT10, DATUM, WHEN,
                     "source: EXIF GPS IFD (JPEG APP1 segment)"],
    'test-gps-be.jpg': [LAT, LON, ALT10, DATUM, WHEN],
    'test-gps.tiff': [LAT, LON, ALT10, DATUM, WHEN,
                      "source: EXIF GPS IFD (TIFF IFD0)"],
    'test-gps-be.tiff': [LAT, LON, ALT10, DATUM, WHEN],
    'test-gps.dng': [LAT, LON, ALT10, DATUM, WHEN],
    'test-gps.png': [LAT, LON, ALT10, DATUM, WHEN,
                     "source: EXIF GPS IFD (PNG eXIf chunk)"],
    'test-gps-xmp.png': [LAT, LON, "gps_altitude_m: 10.000",
                         "source: XMP packet (PNG iTXt chunk)"],
    'test-gps.webp': [LAT, LON, ALT10, DATUM, WHEN,
                      "source: EXIF GPS IFD (WebP EXIF chunk)"],
    'test-gps-xmp.webp': [LAT, LON, "gps_altitude_m: 10.000",
                          "source: XMP packet (WebP XMP chunk)"],
    'test-gps.heic': [LAT, LON, ALT10, DATUM, WHEN,
                      "source: EXIF GPS IFD (HEIF meta Exif item)"],
    'test-gps-xmp.heic': [LAT, LON, "gps_altitude_m: 10.000",
                          "source: XMP packet (HEIF meta mime item)"],
    # both QuickTime sources agree on lat/lon; altitudes differ (10 vs 30 m)
    'test-gps.mp4': [LAT, LON,
                     "gps_altitude_m: 10.000 (above sea level)",
                     "gps_altitude_m: 30.000 (above sea level)",
                     "source: QuickTime location (moov/udta (c)xyz atom)",
                     "source: QuickTime location (moov/udta/meta com.apple.quicktime.location.ISO6709)"],
    'test-gps-moov-end.mp4': [LAT, LON, ALT10,
                              "source: QuickTime location (moov/udta (c)xyz atom)"],
    # canonical QuickTime text layout: [u16 size][u16 lang] + string
    'test-gps.mov': [LAT, LON, ALT10],
    # 16.16 fixed point: 37.7749 -> 37.774902, -122.4194 -> -122.419403
    'test-gps-3gp.3gp': ["gps_latitude: 37.774902",
                         "gps_longitude: -122.419403", ALT10,
                         "source: 3GPP location (moov/udta loci box)"],
    'test-gps-xmp.mp4': [LAT, LON, "gps_altitude_m: 10.000",
                         "source: XMP packet (MP4/MOV udta XMP_ box)"],
    'test-gps-xmp-uuid.mp4': [LAT, LON, "gps_altitude_m: 10.000",
                              "source: XMP packet (MP4/MOV uuid box)"],
    'test-gps.mkv': [LAT, LON, "gps_altitude_m: 10.000",
                     "source: XMP packet (MKV attachment)"],
    'test-gps.avi': [LAT, LON, "gps_altitude_m: 10.000",
                     "source: XMP packet (AVI _PMX chunk)"],
    'test-gps.cr3': [LAT, LON, ALT10, DATUM, WHEN,
                     "source: EXIF GPS IFD (CR3 CMT4 box)",
                     "source: XMP packet (CR3 CTBO entry 1)"],
    # float32: 37.7749 -> 37.774899, -122.4194 -> -122.419403
    'test-gps.exr': ["gps_latitude: 37.774899",
                     "gps_longitude: -122.419403", ALT10,
                     "source: EXR header attributes (longitude/latitude/altitude)"],
    'test-gps.jp2': [LAT, LON, "gps_altitude_m: 10.000",
                     "source: XMP packet (JP2 uuid box)"],
    'test-gps.psd': [LAT, LON, ALT10, DATUM, WHEN,
                     "source: EXIF GPS IFD (PSD resource 1058)",
                     "source: XMP packet (PSD resource 1060)"],
    'test-gps.geotiff': [LAT, LON, "gps_datum: WGS-84 (EPSG:4326)",
                         "source: GeoTIFF tiepoint (TIFF IFD0)"],
    'test-gps-no-gps.jpg': [NONE],
    # free-text RECORDING_LOCATION must NOT be reported as coordinates
    'test-gps-no-gps.mkv': [NONE],
}


def main():
    n_pass = n_fail = 0
    failures = []
    for name, wants in sorted(CASES.items()):
        path = os.path.join(FIX, name)
        if not os.path.exists(path):
            print("MISSING fixture %s" % name)
            n_fail += 1
            failures.append((name, "fixture missing"))
            continue
        r = subprocess.run([SFILE, path], capture_output=True, text=True)
        out = r.stdout
        missing = [w for w in wants if w not in out]
        bad = []
        if r.returncode != 0:
            bad.append("exit code %d" % r.returncode)
        if "Geotagging:" not in out:
            bad.append("no Geotagging section")
        if missing:
            bad.append("missing: %s" % "; ".join(missing))
        # negative cases must not report coordinates
        if NONE in wants and ("gps_latitude:" in out or "gps_longitude:" in out):
            bad.append("reported coordinates where none exist")
        if bad:
            n_fail += 1
            failures.append((name, " | ".join(bad)))
            print("FAIL %s: %s" % (name, " | ".join(bad)))
        else:
            n_pass += 1
            print("PASS %s" % name)
    print("%d PASS, %d FAIL, %d total" % (n_pass, n_fail, n_pass + n_fail))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
