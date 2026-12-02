"""Decoder for the game's animation files (INTRO.DAT, MENDWIN.DAT, the menu transitions M*.DAT).

They are Autodesk FLC streams with a 12-byte header (size 12, magic AF12, frame count, width, height) in
place of the 128-byte one.  A frame's size field is not always right (the first frame's is too large), so the
next frame is found from the end of the frame's last chunk.

    for index, pixels, palette in fli.frames(path):   # pixels: bytes w*h, palette: 256 (r, g, b) of 0..255
"""
import struct


def header(d):
    size, magic, count, w, h = struct.unpack_from('<IHHHH', d, 0)
    if magic != 0xAF12:
        raise ValueError('not an animation file (magic %04x)' % magic)
    return size, count, w, h


def is_fli(path):
    with open(path, 'rb') as f:
        d = f.read(12)
    return len(d) == 12 and d[4:6] == b'\x12\xaf'


def _colour(d, p, pal):
    packets, = struct.unpack_from('<H', d, p)
    p += 2
    i = 0
    for _ in range(packets):
        i += d[p]
        n = d[p + 1] or 256
        p += 2
        for k in range(n):
            r, g, b = d[p], d[p + 1], d[p + 2]
            # 6-bit VGA values, widened as src/rt/vga.c does
            r, g, b = (r << 2 | r >> 4) & 255, (g << 2 | g >> 4) & 255, (b << 2 | b >> 4) & 255
            pal[(i + k) & 255] = (r, g, b)
            p += 3
        i += n


def _brun(d, p, pix, w, h):
    for y in range(h):
        p += 1  # packet count: not reliable, the line is decoded to its width
        x, row = 0, y * w
        while x < w:
            n = d[p]
            p += 1
            if n < 128:
                pix[row + x:row + x + n] = bytes([d[p]]) * n
                p += 1
            else:
                n = 256 - n
                pix[row + x:row + x + n] = d[p:p + n]
                p += n
            x += n


def _lc(d, p, pix, w, h):
    y, lines = struct.unpack_from('<HH', d, p)
    p += 4
    for _ in range(lines):
        packets = d[p]
        p += 1
        x, row = 0, y * w
        for _ in range(packets):
            x += d[p]
            n = d[p + 1]
            p += 2
            if n < 128:
                pix[row + x:row + x + n] = d[p:p + n]
                p += n
            else:
                n = 256 - n
                pix[row + x:row + x + n] = bytes([d[p]]) * n
                p += 1
            x += n
        y += 1


def _ss2(d, p, pix, w, h):
    lines, = struct.unpack_from('<H', d, p)
    p += 2
    y = 0
    while lines > 0:
        op, = struct.unpack_from('<H', d, p)
        p += 2
        if op & 0xC000 == 0xC000:      # skip lines
            y += 0x10000 - op
            continue
        if op & 0xC000 == 0x8000:      # the last pixel of the line
            pix[y * w + w - 1] = op & 255
            continue
        x, row = 0, y * w
        for _ in range(op):
            x += d[p]
            n = d[p + 1]
            p += 2
            if n < 128:
                pix[row + x:row + x + 2 * n] = d[p:p + 2 * n]
                p += 2 * n
                x += 2 * n
            else:
                n = 256 - n
                pix[row + x:row + x + 2 * n] = d[p:p + 2] * n
                p += 2
                x += 2 * n
        y += 1
        lines -= 1


def frames(path):
    """yields (index, pixels, palette) for every frame; pixels and palette are fresh copies"""
    with open(path, 'rb') as f:
        d = f.read()
    pos, count, w, h = header(d)
    pix = bytearray(w * h)
    pal = [(0, 0, 0)] * 256
    for index in range(count):
        if pos + 16 > len(d):
            break
        size, magic, chunks = struct.unpack_from('<IHH', d, pos)
        if magic != 0xF1FA:
            raise ValueError('%s: frame %d at %d has magic %04x' % (path, index, pos, magic))
        p = pos + 16
        for _ in range(chunks):
            csize, ctype = struct.unpack_from('<IH', d, p)
            body = p + 6
            if ctype in (4, 11):  # both hold 6-bit VGA values here (a standard FLC has 8-bit ones in type 4)
                _colour(d, body, pal)
            elif ctype == 7:
                _ss2(d, body, pix, w, h)
            elif ctype == 12:
                _lc(d, body, pix, w, h)
            elif ctype == 13:
                pix[:] = bytes(w * h)
            elif ctype == 15:
                _brun(d, body, pix, w, h)
            elif ctype == 16:
                pix[:] = d[body:body + w * h]
            elif ctype != 18:  # 18: a preview picture, skipped
                raise ValueError('%s: frame %d has a chunk of type %d' % (path, index, ctype))
            p += csize
        pos = p if chunks else pos + size
        yield index, bytes(pix), list(pal)


def rgb(pixels, palette):
    """the frame as RGB bytes"""
    table = [bytes(c) for c in palette]
    return b''.join([table[v] for v in pixels])
