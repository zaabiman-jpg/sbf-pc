"""Read the player's own Sega Bass Fishing disc image (.cue/.bin or .gdi).

Only what Setup needs: find the high-density data track, walk its ISO9660
file system, read files. Nothing from the disc is stored in this package.
"""
import os
import struct

RAW = 2352
HD_START = 45000          # first LBA of the GD-ROM high-density area


class DiscError(Exception):
    pass


class Track:
    def __init__(self, lba, path, sector_size, data):
        self.lba, self.path, self.sector_size, self.data = lba, path, sector_size, data
        self.count = os.path.getsize(path) // sector_size if os.path.exists(path) else 0
        self.f = open(path, 'rb') if data and os.path.exists(path) else None


class Disc:
    def __init__(self, tracks):
        self.tracks = tracks

    def hd_track(self):
        """The data track the game runs from: the one at LBA 45000."""
        for t in self.tracks:
            if t.data and t.lba == HD_START:
                return t
        return None

    def read_sector(self, lba):
        for t in self.tracks:
            if t.f is not None and t.lba <= lba < t.lba + t.count:
                off = 16 if t.sector_size == RAW else 0
                t.f.seek((lba - t.lba) * t.sector_size + off)
                return t.f.read(2048)
        return b''

    def close(self):
        for t in self.tracks:
            if t.f:
                t.f.close()


def _cue(path):
    base = os.path.dirname(os.path.abspath(path))
    entries, high, cur = [], False, None
    for line in open(path, 'r', errors='replace'):
        t = line.strip()
        up = t.upper()
        if up.startswith('REM') and 'HIGH-DENSITY' in up:
            high = True
        elif up.startswith('FILE'):
            cur = t.split('"')[1] if '"' in t else t.split()[1]
        elif up.startswith('TRACK'):
            mode = up.split()[2] if len(up.split()) > 2 else ''
            size = 2048 if mode.endswith('/2048') else RAW
            entries.append({'file': cur, 'high': high, 'audio': mode == 'AUDIO',
                            'size': size, 'pregap': 0})
        elif up.startswith('PREGAP') and entries:
            mm, ss, ff = (int(x) for x in t.split()[1].split(':'))
            entries[-1]['pregap'] = (mm * 60 + ss) * 75 + ff
    if not entries:
        raise DiscError("The .cue file lists no tracks.")
    tracks, lba = [], 0
    for e in entries:
        if e['high'] and lba < HD_START:
            lba = HD_START
        lba += e['pregap']
        full = os.path.join(base, e['file'] or '')
        if not os.path.exists(full):
            raise DiscError("The .cue file names a track that is not there:\n%s" % full)
        t = Track(lba, full, e['size'], not e['audio'])
        tracks.append(t)
        lba += t.count
    return Disc(tracks)


def _gdi(path):
    base = os.path.dirname(os.path.abspath(path))
    lines = [l.strip() for l in open(path, 'r', errors='replace') if l.strip()]
    tracks = []
    for l in lines[1:]:
        if '"' in l:                       # quoted file name with spaces
            a, name, b = l.split('"', 2)
            parts = a.split()
            num, lba, kind, size = int(parts[0]), int(parts[1]), int(parts[2]), int(parts[3])
        else:
            p = l.split()
            num, lba, kind, size, name = int(p[0]), int(p[1]), int(p[2]), int(p[3]), p[4]
        full = os.path.join(base, name)
        if not os.path.exists(full):
            raise DiscError("The .gdi file names a track that is not there:\n%s" % full)
        tracks.append(Track(lba, full, size, kind == 4))
    if not tracks:
        raise DiscError("The .gdi file lists no tracks.")
    return Disc(tracks)


def open_disc(path):
    ext = os.path.splitext(path)[1].lower()
    if ext == '.cue':
        d = _cue(path)
    elif ext == '.gdi':
        d = _gdi(path)
    elif ext == '.chd':
        raise DiscError("CHD images are compressed and can't be read directly.\n"
                        "Convert it first (chdman extractcd -i game.chd -o game.cue) and pick the .cue.")
    else:
        raise DiscError("Pick the disc's .cue or .gdi file (not a .bin track on its own).")
    if d.hd_track() is None:
        raise DiscError("No GD-ROM data track at LBA 45000 in this image: not a Dreamcast GD-ROM dump.")
    return d


def ip_header(d):
    s = d.read_sector(HD_START)
    g = lambda a, b: s[a:b].decode('ascii', 'replace').strip()
    return {'hardware': g(0, 16), 'device': g(0x20, 0x30), 'area': g(0x30, 0x38),
            'product': g(0x40, 0x50), 'version': g(0x4A, 0x50), 'title': g(0x80, 0x100)}


def _records(data, size):
    off = 0
    while off < size:
        n = data[off] if off < len(data) else 0
        if n == 0:
            nxt = (off // 2048 + 1) * 2048
            if nxt >= size:
                break
            off = nxt
            continue
        r = data[off:off + n]
        lba, length, flags, nl = struct.unpack_from('<I', r, 2)[0], struct.unpack_from('<I', r, 10)[0], r[25], r[32]
        name = r[33:33 + nl]
        off += n
        if name in (b'\x00', b'\x01'):
            continue
        yield name.decode('ascii', 'replace').split(';')[0], lba, length, bool(flags & 2)


def walk(d, lba=None, size=None, prefix=''):
    """(path, lba, size) for every file on the disc, sorted by path."""
    if lba is None:
        pvd = d.read_sector(HD_START + 16)
        if pvd[1:6] != b'CD001':
            raise DiscError("No file system found on the data track (the image may be damaged).")
        lba, size = struct.unpack_from('<I', pvd, 158)[0], struct.unpack_from('<I', pvd, 166)[0]
    data = b''.join(d.read_sector(lba + i) for i in range((size + 2047) // 2048))
    out = []
    for name, l, s, is_dir in _records(data, size):
        path = prefix + name
        if is_dir:
            out += walk(d, l, s, path + '/')
        else:
            out.append((path, l, s))
    return sorted(out)


def read_file(d, lba, size):
    chunks, left, i = [], size, 0
    while left > 0:
        s = d.read_sector(lba + i)
        if not s:
            raise DiscError("The image ends early (a track file is cut short).")
        chunks.append(s[:min(left, 2048)])
        left -= 2048
        i += 1
    return b''.join(chunks)
