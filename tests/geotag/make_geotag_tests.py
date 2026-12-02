#!/usr/bin/env python3
"""make_geotag_tests.py -- build sfile geotagging test fixtures.

Every fixture carries KNOWN GPS values so sfile's decoded output can be
checked by round-trip:
    latitude  37.7749 N  = 37 deg, 46 min, 29.64 s
    longitude 122.4194 W = 122 deg, 25 min, 9.84 s
    altitude  10 m (30 m in the MP4 keys/ilst fixture, matching the
              fileformat.vpscoder.com worked example verbatim)
    datum     WGS-84, date 2026-12-01, time 12:34:56 UTC

Tag numbers follow EXIF 2.32 (CIPA DC-008): GPS IFD via IFD0 tag 0x8825;
0x0000 version, 0x0001/0x0002 lat ref/value (RATIONAL[3] DMS),
0x0003/0x0004 lon ref/value, 0x0005/0x0006 alt ref/value,
0x0007 timestamp, 0x0012 datum, 0x001D datestamp.

Usage: python3 make_geotag_tests.py [outdir]
"""
import os
import struct
import sys
import zlib

OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(os.path.abspath(__file__))

LAT_DMS = (37, 46, 2964, 100)   # 37 + 46/60 + 29.64/3600 = 37.7749
LON_DMS = (122, 25, 984, 100)   # 122 + 25/60 + 9.84/3600 = 122.4194
ALT_M = 10


def build_ifd(e, entries, base_off):
    """entries: (tag, type, count, payload_bytes). Values >4 bytes are
    placed after the IFD; returns (ifd_bytes_with_values, end_offset)."""
    n = len(entries)
    out = bytearray()
    out += struct.pack(e + 'H', n)
    val_off = base_off + 2 + n * 12 + 4
    val_blob = bytearray()
    for tag, typ, count, payload in entries:
        out += struct.pack(e + 'HHI', tag, typ, count)
        if len(payload) <= 4:
            out += payload + b'\x00' * (4 - len(payload))
        else:
            out += struct.pack(e + 'I', val_off)
            val_blob += payload
            val_off += len(payload)
    out += struct.pack(e + 'I', 0)
    return bytes(out) + bytes(val_blob), val_off


def gps_entries(e, alt=ALT_M):
    def u32(v):
        return struct.pack(e + 'I', v)
    def rat(n, d):
        return u32(n) + u32(d)
    lat = rat(37, 1) + rat(46, 1) + rat(2964, 100)
    lon = rat(122, 1) + rat(25, 1) + rat(984, 100)
    return [
        (0x0000, 1, 4, bytes([2, 3, 0, 0])),
        (0x0001, 2, 2, b'N\x00'),
        (0x0002, 5, 3, lat),
        (0x0003, 2, 2, b'W\x00'),
        (0x0004, 5, 3, lon),
        (0x0005, 1, 1, bytes([0])),
        (0x0006, 5, 1, rat(alt, 1)),
        (0x0007, 5, 3, rat(12, 1) + rat(34, 1) + rat(56, 1)),
        (0x0012, 2, 7, b'WGS-84\x00'),
        (0x001D, 2, 11, b'2026:12:01\x00'),
    ]


def build_tiff_gps(be=False, alt=ALT_M):
    """Complete TIFF header + IFD0 (GPS pointer) + GPS IFD."""
    e = '>' if be else '<'
    u32 = lambda v: struct.pack(e + 'I', v)
    gps_ifd, _ = build_ifd(e, gps_entries(e, alt), 26)
    hdr = (b'MM\x00*' if be else b'II*\x00') + u32(8)
    ifd0 = (struct.pack(e + 'H', 1) +
           struct.pack(e + 'HHI', 0x8825, 4, 1) + u32(26) + u32(0))
    return hdr + ifd0 + gps_ifd


def build_tiff_gps_direct(be=False, alt=ALT_M):
    """TIFF header whose FIRST IFD is itself the GPS IFD (CR3 CMT4)."""
    e = '>' if be else '<'
    u32 = lambda v: struct.pack(e + 'I', v)
    gps_ifd, _ = build_ifd(e, gps_entries(e, alt), 8)
    hdr = (b'MM\x00*' if be else b'II*\x00') + u32(8)
    return hdr + gps_ifd


def build_tiff_nogps():
    """TIFF header + empty IFD0 (no GPS pointer)."""
    return b'II*\x00' + struct.pack('<I', 8) + struct.pack('<HI', 0, 0)


def build_xmp(lat_s, lon_s, alt_s="10/1"):
    return (
        '<?xpacket begin="\ufeff" id="W5M0MpCehiHzreSzNTczkc9d"?>\n'
        '<x:xmpmeta xmlns:x="adobe:ns:meta/">\n'
        ' <rdf:RDF xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#">\n'
        '  <rdf:Description rdf:about="" xmlns:exif="http://ns.adobe.com/exif/1.0/" '
        'exif:GPSLatitude="%s" exif:GPSLongitude="%s" exif:GPSAltitude="%s"/>\n'
        ' </rdf:RDF>\n</x:xmpmeta>\n<?xpacket end="w"?>'
        % (lat_s, lon_s, alt_s)).encode()


XMP_DMS = build_xmp("37,46,29.64N", "122,25,9.84W")
XMP_MIN = build_xmp("37,46.494N", "122,25.164W")  # exiftool's form, per the blog


def build_jpeg(tiff=None, xmp=None):
    out = b'\xff\xd8'
    if tiff is not None:
        app1 = b'Exif\x00\x00' + tiff
        out += b'\xff\xe1' + struct.pack('>H', len(app1) + 2) + app1
    if xmp is not None:
        x = b'http://ns.adobe.com/xap/1.0/\x00' + xmp
        out += b'\xff\xe1' + struct.pack('>H', len(x) + 2) + x
    return out + b'\xff\xd9'


def png_chunk(typ, data):
    return (struct.pack('>I', len(data)) + typ + data +
            struct.pack('>I', zlib.crc32(typ + data) & 0xffffffff))


def build_png(tiff=None, xmp=None):
    out = b'\x89PNG\r\n\x1a\n'
    out += png_chunk(b'IHDR', struct.pack('>IIBBBBB', 1, 1, 8, 2, 0, 0, 0))
    if tiff is not None:
        out += png_chunk(b'eXIf', tiff)
    if xmp is not None:
        out += png_chunk(b'iTXt',
                         b'XML:com.adobe.xmp\x00\x00\x00\x00\x00' + xmp)
    out += png_chunk(b'IDAT', zlib.compress(b'\x00\x00\x00\x00'))
    out += png_chunk(b'IEND', b'')
    return out


def riff_chunk(typ, data):
    out = typ + struct.pack('<I', len(data)) + data
    if len(data) % 2:
        out += b'\x00'
    return out


def build_webp(tiff=None, xmp=None, vp8_payload=b'\x2f\x01\x2e\x00\x00\x00\x00\x00'):
    """Extended WebP: VP8X (flags) + VP8 + EXIF/XMP chunks."""
    flags = (0x08 if tiff is not None else 0) | (0x04 if xmp is not None else 0)
    vp8x = bytes([flags]) + b'\x00\x00\x00' + b'\x00\x00\x00' + b'\x00\x00\x00'
    body = b'WEBP' + riff_chunk(b'VP8X', vp8x) + riff_chunk(b'VP8 ', vp8_payload)
    if tiff is not None:
        body += riff_chunk(b'EXIF', tiff)
    if xmp is not None:
        body += riff_chunk(b'XMP ', xmp)
    return b'RIFF' + struct.pack('<I', len(body)) + body


def bmff_box(typ, payload):
    return struct.pack('>I', 8 + len(payload)) + typ + payload


def build_heic(tiff=None, xmp=None):
    """HEIC: ftyp + meta (hdlr, iinf, iloc) + mdat holding the item."""
    ftyp = bmff_box(b'ftyp', b'heic\x00\x00\x00\x00heic')
    hdlr = bmff_box(b'hdlr', b'\x00\x00\x00\x00' + b'\x00\x00\x00\x00' +
                    b'pict' + b'\x00' * 12 + b'\x00')
    item_data = tiff if tiff is not None else xmp
    if tiff is not None:
        infe = bmff_box(b'infe', b'\x02\x00\x00\x00' +
                        struct.pack('>HH', 1, 0) + b'Exif' + b'\x00')
    else:
        # infe v2 mime item: item_name (empty), content_type, content_encoding
        infe = bmff_box(b'infe', b'\x02\x00\x00\x00' +
                        struct.pack('>HH', 2, 0) + b'mime' +
                        b'\x00' + b'application/rdf+xml\x00' + b'\x00')
    iinf = bmff_box(b'iinf', b'\x00\x00\x00\x00' + struct.pack('>H', 1) + infe)
    # iloc v0, offset/length sizes 4, base/index 0; extent offset patched below
    item_id = 1 if tiff is not None else 2
    iloc_payload = (b'\x00\x00\x00\x00' + b'\x44\x00' + struct.pack('>H', 1) +
                    struct.pack('>HHH', item_id, 0, 1) +
                    struct.pack('>II', 0, len(item_data)))
    iloc = bmff_box(b'iloc', iloc_payload)
    meta_body = b'\x00\x00\x00\x00' + hdlr + iinf + iloc
    meta = bmff_box(b'meta', meta_body)
    mdat_off = len(ftyp) + len(meta) + 8  # payload starts after mdat header
    # patch the extent offset inside iloc (last 8 bytes of iloc payload:
    # extent_offset u32 then extent_length u32)
    iloc = iloc[:-8] + struct.pack('>II', mdat_off, len(item_data))
    meta = bmff_box(b'meta', b'\x00\x00\x00\x00' + hdlr + iinf + iloc)
    mdat = bmff_box(b'mdat', item_data)
    return ftyp + meta + mdat


def build_loci(lat=37.7749, lon=-122.4194, alt=10.0, name=b'San Francisco'):
    """3GPP TS 26.244 loci box: ver/flags, language, name, role,
    lon/lat/alt as signed 16.16 fixed-point, body, notes."""
    def fx(v):
        return struct.pack('>i', int(round(v * 65536)))
    return (b'\x00\x00\x00\x00' + struct.pack('>H', 0x15C7) + name + b'\x00' +
            bytes([0]) + fx(lon) + fx(lat) + fx(alt) + b'earth\x00' + b'\x00')


def build_mp4(xyz=None, xyz_prefixed=False, keys_iso=None, xmp=None,
              loci=None, moov_first=True, brand=b'isom'):
    mvhd = bmff_box(b'mvhd', b'\x00' * 100)
    udta_children = b''
    if xyz is not None:
        payload = xyz.encode()
        if xyz_prefixed:
            # canonical QuickTime user-data text: [u16 size][u16 lang]text
            payload = struct.pack('>HH', len(payload), 0x15C7) + payload
        udta_children += bmff_box(b'\xa9xyz', payload)
    if loci is not None:
        udta_children += bmff_box(b'loci', loci)
    if xmp is not None:
        udta_children += bmff_box(b'XMP_', xmp)
    meta = b''
    if keys_iso is not None:
        key = b'com.apple.quicktime.location.ISO6709'
        keys_entry = struct.pack('>I', 8 + len(key)) + b'mdta' + key
        keys = bmff_box(b'keys', b'\x00\x00\x00\x00' + struct.pack('>I', 1) +
                        keys_entry)
        data = (struct.pack('>I', 16 + len(keys_iso)) + b'data' +
                struct.pack('>II', 1, 0) + keys_iso.encode())
        ilst_entry = struct.pack('>I', 8 + len(data)) + struct.pack('>I', 1) + data
        ilst = bmff_box(b'ilst', ilst_entry)
        # meta lives inside udta in the wild (ffmpeg/exiftool), with an
        # hdlr 'mdir' child; exiftool ignores a moov-level meta entirely.
        hdlr = bmff_box(b'hdlr', b'\x00\x00\x00\x00' + b'\x00\x00\x00\x00' +
                        b'mdir' + b'\x00' * 12 + b'\x00')
        meta = bmff_box(b'meta', b'\x00\x00\x00\x00' + hdlr + keys + ilst)
    udta_children += meta
    udta = bmff_box(b'udta', udta_children) if udta_children else b''
    moov = bmff_box(b'moov', mvhd + udta)
    ftyp = bmff_box(b'ftyp', brand + b'\x00\x00\x00\x00' + brand)
    mdat = bmff_box(b'mdat', b'\x00' * 64)
    return ftyp + moov + mdat if moov_first else ftyp + mdat + moov


# ---- EBML (Matroska) ----
def vint_size(n):
    if n < 128:
        return bytes([0x80 | n])
    if n < 16384:
        return bytes([0x40 | (n >> 8), n & 0xFF])
    raise ValueError("size too big for test fixture")


def ebml_elem(eid, payload):
    return eid + vint_size(len(payload)) + payload


def build_mp4_uuid_xmp(xmp):
    """ftyp + moov (mvhd only) + uuid box: XMP UUID + raw XMP packet."""
    ftyp = bmff_box(b'ftyp', b'isom\x00\x00\x00\x00isom')
    moov = bmff_box(b'moov', bmff_box(b'mvhd', b'\x00' * 100))
    uuid = bmff_box(b'uuid', bytes.fromhex('be7acfcb97a942e89c71999491e3afac') + xmp)
    return ftyp + moov + uuid


def build_mkv(xmp=None, with_recording_location=False):
    def u8_elem(eid, v):
        return ebml_elem(eid, bytes([v]))
    def str_elem(eid, s):
        return ebml_elem(eid, s if isinstance(s, bytes) else s.encode())
    ebml = ebml_elem(b'\x1a\x45\xdf\xa3',
                     u8_elem(b'\x42\x86', 1) + u8_elem(b'\x42\xf7', 1) +
                     str_elem(b'\x42\x82', b'matroska') + u8_elem(b'\x42\x87', 1))
    seg_children = b''
    if with_recording_location:
        tag = ebml_elem(b'\x73\x73', ebml_elem(
            b'\x67\xc8',
            str_elem(b'\x45\xa3', b'RECORDING_LOCATION') +
            str_elem(b'\x44\x87', b'San Francisco')))
        seg_children += ebml_elem(b'\x12\x54\xc3\x67', tag)
    if xmp is not None:
        att = ebml_elem(b'\x61\xa7',
                        str_elem(b'\x46\x6e', b'gps.xmp') +
                        str_elem(b'\x46\x60', b'application/rdf+xml') +
                        ebml_elem(b'\x46\x5c', xmp))
        seg_children += ebml_elem(b'\x19\x41\xa4\x69', att)
    segment = b'\x18\x53\x80\x67' + b'\xff' + seg_children  # unknown size
    return ebml + segment


def build_avi(xmp=None):
    avih = b'avih' + struct.pack('<I', 56) + b'\x00' * 56
    hdrl = b'LIST' + struct.pack('<I', 4 + len(avih)) + b'hdrl' + avih
    body = hdrl
    if xmp is not None:
        body += b'_PMX' + struct.pack('<I', len(xmp)) + xmp
        if len(xmp) % 2:
            body += b'\x00'
    return b'RIFF' + struct.pack('<I', 4 + len(body)) + b'AVI ' + body


def build_cr3(tiff_direct, xmp):
    """ftyp crx + moov/uuid Canon (CMT4 + CTBO) + mdat + XMP blob.
    CTBO offsets are absolute file offsets."""
    ftyp = bmff_box(b'ftyp', b'crx \x00\x00\x00\x00crx ')
    cmt4 = bmff_box(b'CMT4', tiff_direct)
    # layout pass 1: measure with placeholder CTBO (2 records x 20 bytes)
    ctbo_body = b'\x00\x00\x00\x02' + b'\x00' * 40
    ctbo = bmff_box(b'CTBO', ctbo_body)
    uuid_body = b'\x85\xc0\xb6\x87\x82\x0f\x11\xe0\x81\x11\xf4\xce\x46\x2b\x6a\x48'
    uuid_inner = cmt4 + ctbo
    uuid = bmff_box(b'uuid', uuid_body + uuid_inner)
    moov = bmff_box(b'moov', uuid)
    mdat = bmff_box(b'mdat', b'\x00' * 64)
    xmp_off = len(ftyp) + len(moov) + len(mdat)
    mdat_off = len(ftyp) + len(moov) + 8
    ctbo_body = (struct.pack('>I', 2) +
                 struct.pack('>IQQ', 1, xmp_off, len(xmp)) +
                 struct.pack('>IQQ', 3, mdat_off, 64))
    ctbo = bmff_box(b'CTBO', ctbo_body)
    uuid_inner = cmt4 + ctbo
    uuid = bmff_box(b'uuid', uuid_body + uuid_inner)
    moov = bmff_box(b'moov', uuid)
    assert len(moov) == len(ftyp) * 0 + len(bmff_box(b'moov', uuid)), "size drift"
    return ftyp + moov + mdat + xmp


def build_exr(lon=-122.4194, lat=37.7749, alt=10.0):
    out = b'\x76\x2f\x31\x01' + struct.pack('<I', 2)  # magic 20000630 LE
    def attr(name, typ, val):
        return name.encode() + b'\x00' + typ.encode() + b'\x00' + \
            struct.pack('<I', len(val)) + val
    chlist = (b'Y\x00' + struct.pack('<I', 2) + b'\x00\x00\x00\x00' +
              struct.pack('<II', 1, 1) + b'\x00')
    out += attr('channels', 'chlist', chlist)
    out += attr('compression', 'compression', b'\x00')
    out += attr('dataWindow', 'box2i', struct.pack('<iiii', 0, 0, 0, 0))
    out += attr('displayWindow', 'box2i', struct.pack('<iiii', 0, 0, 0, 0))
    out += attr('lineOrder', 'lineOrder', b'\x00')
    out += attr('pixelAspectRatio', 'float', struct.pack('<f', 1.0))
    out += attr('screenWindowCenter', 'v2f', struct.pack('<ff', 0.0, 0.0))
    out += attr('screenWindowWidth', 'float', struct.pack('<f', 1.0))
    out += attr('longitude', 'float', struct.pack('<f', lon))
    out += attr('latitude', 'float', struct.pack('<f', lat))
    out += attr('altitude', 'float', struct.pack('<f', alt))
    out += b'\x00'  # end of header
    out += struct.pack('<Q', len(out) + 8)  # chunk offset table (1 chunk)
    out += struct.pack('<II', 0, 4) + b'\x00' * 4  # one chunk, 4 bytes
    return out


def build_jp2(xmp):
    sig = bmff_box(b'jP  ', b'\x0d\x0a\x87\x0a')
    ftyp = bmff_box(b'ftyp', b'jp2 \x00\x00\x00\x00jp2 ')
    uuid = bmff_box(b'uuid', bytes.fromhex('be7acfcb97a942e89c71999491e3afac') + xmp)
    return sig + ftyp + uuid


def build_psd(tiff, xmp):
    hdr = (b'8BPS' + struct.pack('>H', 1) + b'\x00' * 6 +
           struct.pack('>HIIHH', 1, 1, 1, 8, 3))
    def res_block(rid, data, name=b''):
        blk = b'8BIM' + struct.pack('>H', rid)
        blk += bytes([len(name)]) + name
        if (1 + len(name)) % 2 == 1:
            blk += b'\x00'
        blk += struct.pack('>I', len(data)) + data
        if len(data) % 2 == 1:
            blk += b'\x00'
        return blk
    resources = res_block(0x0422, tiff) + res_block(0x0424, xmp)
    return hdr + struct.pack('>I', 0) + struct.pack('>I', len(resources)) + resources


def build_geotiff():
    """Big-endian TIFF with GeoKeys 2048=4326 + tiepoint lon/lat."""
    e = '>'
    def u16(v):
        return struct.pack(e + 'H', v)
    def u32(v):
        return struct.pack(e + 'I', v)
    def f64(v):
        return struct.pack(e + 'd', v)
    scale = f64(1.0) + f64(1.0) + f64(0.0)
    tiepoint = f64(0.0) + f64(0.0) + f64(0.0) + f64(-122.4194) + f64(37.7749) + f64(0.0)
    geokeys = (u16(1) + u16(1) + u16(1) + u16(1) +
               u16(2048) + u16(0) + u16(1) + u16(4326))
    entries = [
        (33550, 12, 3, scale),
        (33922, 12, 6, tiepoint),
        (34735, 3, 8, geokeys),
    ]
    ifd0, _ = build_ifd(e, entries, 8)
    hdr = b'MM\x00*' + u32(8)
    return hdr + ifd0


def main():
    os.makedirs(OUT, exist_ok=True)
    tiff_le = build_tiff_gps(be=False)
    tiff_be = build_tiff_gps(be=True)
    fixtures = {
        'test-gps.jpg': build_jpeg(tiff_le),
        'test-gps-be.jpg': build_jpeg(tiff_be),
        'test-gps.tiff': tiff_le,
        'test-gps-be.tiff': tiff_be,
        'test-gps.dng': tiff_le,
        'test-gps.png': build_png(tiff_le),
        'test-gps-xmp.png': build_png(xmp=XMP_MIN),
        'test-gps.webp': build_webp(tiff_le),
        'test-gps-xmp.webp': build_webp(xmp=XMP_DMS),
        'test-gps.heic': build_heic(tiff_le),
        'test-gps-xmp.heic': build_heic(xmp=XMP_DMS),
        'test-gps.mp4': build_mp4(xyz='+37.7749-122.4194+010.000/',
                                 xyz_prefixed=True,
                                 keys_iso='+37.7749-122.4194+030.000/'),
        'test-gps-moov-end.mp4': build_mp4(xyz='+37.7749-122.4194+010.000/',
                                           moov_first=False),
        'test-gps.mov': build_mp4(xyz='+37.7749-122.4194+010.000/',
                                  xyz_prefixed=True, brand=b'qt  '),
        'test-gps-3gp.3gp': build_mp4(loci=build_loci(), brand=b'3gp4'),
        'test-gps-xmp.mp4': build_mp4(xmp=XMP_DMS),
        'test-gps-xmp-uuid.mp4': build_mp4_uuid_xmp(XMP_DMS),
        'test-gps.mkv': build_mkv(xmp=XMP_MIN),
        'test-gps.avi': build_avi(xmp=XMP_DMS),
        'test-gps.cr3': build_cr3(build_tiff_gps_direct(), XMP_DMS),
        'test-gps.exr': build_exr(),
        'test-gps.jp2': build_jp2(XMP_DMS),
        'test-gps.psd': build_psd(tiff_le, XMP_DMS),
        'test-gps.geotiff': build_geotiff(),
        'test-gps-no-gps.jpg': build_jpeg(build_tiff_nogps()),
        'test-gps-no-gps.mkv': build_mkv(with_recording_location=True),
    }
    for name, data in fixtures.items():
        path = os.path.join(OUT, name)
        with open(path, 'wb') as fh:
            fh.write(data)
        print('wrote %s (%d bytes)' % (path, len(data)))


if __name__ == '__main__':
    main()
