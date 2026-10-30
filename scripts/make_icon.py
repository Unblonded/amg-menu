#!/usr/bin/env python3
"""Generate the amg-menu app icon (a tachometer dial with a red needle) as a
1024x1024 PNG, with no third-party dependencies. The macOS .icns is then built
from it with sips + iconutil (see the commands in the repo, or just run this and
pipe the PNG through those tools).

Pure-Python: draws into an RGBA buffer with 2x2 supersampling for anti-aliasing
and writes a PNG by hand (zlib + CRC). Run: python3 scripts/make_icon.py out.png
"""
import math
import struct
import sys
import zlib


def write_png(path, w, h, buf):
    def chunk(typ, data):
        return (struct.pack(">I", len(data)) + typ + data +
                struct.pack(">I", zlib.crc32(typ + data) & 0xffffffff))
    sig = b"\x89PNG\r\n\x1a\n"
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0)  # 8-bit RGBA
    stride = w * 4
    raw = bytearray()
    for y in range(h):
        raw.append(0)                      # filter: none
        raw += buf[y * stride:(y + 1) * stride]
    idat = zlib.compress(bytes(raw), 9)
    with open(path, "wb") as f:
        f.write(sig + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))


def lerp(a, b, t):
    return a + (b - a) * t


def mix(c0, c1, t):
    return tuple(lerp(c0[i], c1[i], t) for i in range(3))


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "amg-menu.png"
    RES = 1024
    SS = 2
    HW = RES * SS
    cx = cy = HW / 2.0

    # Palette
    bg_top = (0x23, 0x27, 0x2b)      # graphite
    bg_bot = (0x0d, 0x0f, 0x11)      # near black
    ring = (0x3a, 0x40, 0x46)
    face = (0x15, 0x18, 0x1b)
    tick = (0xc8, 0xcf, 0xd6)
    red = (0xE2, 0x00, 0x1A)         # AMG red
    red_glow = (0xff, 0x3b, 0x4a)
    hub = (0x20, 0x24, 0x28)

    # Geometry (in hi-res pixels)
    margin = HW * 0.085
    rr_r = HW * 0.225                # rounded-rect corner radius
    x0, y0, x1, y1 = margin, margin, HW - margin, HW - margin
    R_out = HW * 0.335               # gauge outer edge
    R_ring = HW * 0.300              # inner edge of the bezel ring
    R_tick_o = HW * 0.280
    R_tick_i = HW * 0.235
    R_hub = HW * 0.050

    # Dial sweep: 225 deg arc, from lower-left (135) sweeping clockwise to
    # lower-right (-135 i.e. 405). Angles measured math-style (0 = +x, ccw+),
    # but screen y is down, so we negate y when computing angle.
    a_start = math.radians(225.0)
    a_end = math.radians(-45.0)
    n_major = 9                      # 0..8 ticks
    needle_frac = 0.78               # needle sits near the top of the sweep

    def rrect_cov(px, py):
        # signed-distance coverage of the rounded rectangle
        dx = max(x0 + rr_r - px, px - (x1 - rr_r), 0.0)
        dy = max(y0 + rr_r - py, py - (y1 - rr_r), 0.0)
        # inside the straight bands
        if px < x0 + rr_r or px > x1 - rr_r:
            if y0 <= py <= y1 and (x0 <= px <= x1):
                if y0 + rr_r <= py <= y1 - rr_r:
                    return 1.0
        d = math.hypot(dx, dy) - rr_r
        if px < x0 or px > x1 or py < y0 or py > y1:
            if dx == 0 and dy == 0:
                return 0.0
        return 1.0 if d <= 0 else 0.0

    # Needle tip angle
    a_needle = a_start + (a_end - a_start) * needle_frac

    buf = bytearray(RES * RES * 4)

    # Precompute tick angles
    majors = [a_start + (a_end - a_start) * (i / (n_major - 1)) for i in range(n_major)]
    redline_from = n_major - 3       # last two gaps are the red zone

    for py_ in range(RES):
        for px_ in range(RES):
            r_acc = g_acc = b_acc = a_acc = 0.0
            for sy in range(SS):
                for sx in range(SS):
                    px = (px_ + (sx + 0.5) / SS) * SS
                    py = (py_ + (sy + 0.5) / SS) * SS
                    # start transparent
                    cr = cg = cb = 0.0
                    ca = 0.0
                    inside = (x0 <= px <= x1 and y0 <= py <= y1)
                    # rounded rect
                    if inside:
                        dx = max(x0 + rr_r - px, px - (x1 - rr_r), 0.0)
                        dy = max(y0 + rr_r - py, py - (y1 - rr_r), 0.0)
                        if math.hypot(dx, dy) <= rr_r:
                            t = (py - y0) / (y1 - y0)
                            base = mix(bg_top, bg_bot, t)
                            cr, cg, cb, ca = base[0], base[1], base[2], 255.0

                    if ca > 0:
                        dxc = px - cx
                        dyc = py - cy
                        dist = math.hypot(dxc, dyc)
                        if dist <= R_out:
                            # bezel ring
                            if dist >= R_ring:
                                cr, cg, cb = ring
                            else:
                                cr, cg, cb = face
                                ang = math.atan2(-dyc, dxc)
                                # normalize ang into sweep space
                                # ticks
                                if R_tick_i <= dist <= R_tick_o:
                                    for idx, ta in enumerate(majors):
                                        da = (ang - ta + math.pi) % (2 * math.pi) - math.pi
                                        half = 0.016 if idx < redline_from else 0.022
                                        if abs(da) <= half:
                                            col = tick if idx < redline_from else red
                                            cr, cg, cb = col
                                            break
                                # red arc along the redline zone (thin band)
                                if R_tick_o + HW * 0.004 <= dist <= R_tick_o + HW * 0.020:
                                    a_rl0 = majors[redline_from]
                                    a_rl1 = majors[-1]
                                    lo, hi = min(a_rl0, a_rl1), max(a_rl0, a_rl1)
                                    if lo <= ang <= hi:
                                        cr, cg, cb = red

                                # needle: line from center to tip
                                nx = math.cos(a_needle)
                                ny = math.sin(a_needle)
                                # project point onto needle direction (screen y down -> use -ny)
                                proj = dxc * nx + (-dyc) * ny
                                perp = abs(dxc * (-ny) + (-dyc) * nx)
                                tiplen = R_tick_o
                                if 0 <= proj <= tiplen:
                                    width = lerp(HW * 0.020, HW * 0.004, proj / tiplen)
                                    if perp <= width:
                                        cr, cg, cb = red_glow if proj > tiplen * 0.5 else red
                                # hub
                                if dist <= R_hub:
                                    cr, cg, cb = hub
                                if dist <= R_hub * 0.45:
                                    cr, cg, cb = red

                    r_acc += cr; g_acc += cg; b_acc += cb; a_acc += ca
            n = SS * SS
            o = (py_ * RES + px_) * 4
            buf[o + 0] = int(r_acc / n + 0.5)
            buf[o + 1] = int(g_acc / n + 0.5)
            buf[o + 2] = int(b_acc / n + 0.5)
            buf[o + 3] = int(a_acc / n + 0.5)

    write_png(out, RES, RES, buf)
    print("wrote", out)


if __name__ == "__main__":
    main()
