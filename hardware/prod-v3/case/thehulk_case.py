"""TheHulk cartridge case: base and lid as STL.

The port end (outer width 52 mm, PCB height, partition between the edge
fingers and the rest of the board) is taken from the SidecarTridge case
(side_cart_base.stl / side_cart_top_01.stl).

Requires: pip install numpy trimesh manifold3d
Run:      python thehulk_case.py   -> thehulk_case_base.stl, thehulk_case_lid.stl

Case coordinates: X along the board, port end at X = +55 (PCB end flush),
Y across, Z up from the underside of the base (which rests on the desk).
KiCad board coordinates map as  X = bx - 144.4,  Y = 94.3 - by.
"""
from pathlib import Path

import numpy as np
import trimesh
from manifold3d import CrossSection, Manifold, set_circular_segments

set_circular_segments(96)

# --- SidecarTridge dimensions -------------------------------------------
OUT_W = 52.0            # outer width
WALL = 2.0
FLOOR = 2.0
IN_W = OUT_W - 2 * WALL # 48
PCB_Z0 = 15.01          # underside of the PCB above the desk
PCB_T = 1.6
PCB_Z1 = PCB_Z0 + PCB_T # 16.61
BASE_H = 17.36          # top of the base walls
LID_IN = BASE_H + 4.24  # 21.60, inside of the lid plate (4.99 above PCB)
LID_TOP = LID_IN + 2.0  # 23.60
BASE_R = 2.0            # bottom edge radius
LID_R_OUT, LID_R_IN = 5.0, 3.0
PART_X0, PART_X1 = 42.03, 44.03   # partition, 11..13 mm from the port end
PCB_GUIDE_Y = 21.2                # PCB is 42 wide, guides at +-21.2
PORT_X = 55.0

# --- TheHulk board ----------------------------------------------------------
BX0 = -144.4
def bx(x): return x + BX0
def by(y): return 94.3 - y

PCB_X0 = bx(115.3)              # -29.1, board end opposite the port
ANT_X0 = bx(109.06)             # ESP32 antenna courtyard, overhangs the board
END_IN = ANT_X0 - 2.0           # inside of the far end wall
END_OUT = END_IN - WALL

MOUNT = (bx(124.05), by(101.35))  # 4 mm PCB hole -> M3 screw
SCREW_SEAT = 4.6                  # head seat above the desk: M3x16 ends 4 mm into the lid
SW1 = (bx(123.975), by(110.75))   # 6x6 mm tactile switch, 9.5 mm high
D6 = (bx(149.65), by(87.775))     # optional WS2812D-F5 5 mm LED
USB_X = bx(140.74)                # J3 micro USB, opening at the +Y side
USB_ZC = PCB_Z1 + 1.4
SD_X = bx(141.06)                 # TF-01A, card slot at the -Y side

LENGTH = PORT_X - END_OUT
EPS = 0.01


def box(x0, x1, y0, y1, z0, z1):
    return Manifold.cube([x1 - x0, y1 - y0, z1 - z0]).translate([x0, y0, z0])


def cyl(x, y, z0, z1, r, r_top=None):
    return Manifold.cylinder(z1 - z0, r, r if r_top is None else r_top).translate([x, y, z0])


def rounded_profile(y0, y1, z0, z1, r_bottom=0.0, r_top=0.0, n=24):
    """Polygon in the (y, z) plane with optionally rounded bottom/top corners."""
    pts = []
    def arc(cy, cz, r, a0, a1):
        for a in np.linspace(a0, a1, n):
            pts.append((cy + r * np.cos(a), cz + r * np.sin(a)))
    if r_bottom:
        arc(y0 + r_bottom, z0 + r_bottom, r_bottom, np.pi, 1.5 * np.pi)
        arc(y1 - r_bottom, z0 + r_bottom, r_bottom, 1.5 * np.pi, 2 * np.pi)
    else:
        pts += [(y0, z0), (y1, z0)]
    if r_top:
        arc(y1 - r_top, z1 - r_top, r_top, 0, 0.5 * np.pi)
        arc(y0 + r_top, z1 - r_top, r_top, 0.5 * np.pi, np.pi)
    else:
        pts += [(y1, z1), (y0, z1)]
    return pts


def extrude_x(profile, x0, x1):
    """Extrude a (y, z) profile along X from x0 to x1."""
    m = CrossSection([profile]).extrude(x1 - x0)
    # (X, Y, Z) = (y, z, x) -> cyclic permutation keeps the orientation
    return m.warp(lambda v: (v[2] + x0, v[0], v[1]))


def usb_cut():
    w, h, r = 12.0, 7.6, 1.5
    prof = CrossSection.square([w - 2 * r, h]).translate([-(w - 2 * r) / 2, -h / 2]) + \
        CrossSection.square([w, h - 2 * r]).translate([-w / 2, -(h - 2 * r) / 2]) + \
        sum((CrossSection.circle(r).translate([sx * (w / 2 - r), sz * (h / 2 - r)])
             for sx in (-1, 1) for sz in (-1, 1)), CrossSection())
    m = prof.extrude(6.0)  # along Z -> rotate to +Y
    # swap Y/Z plus a sign flip: a rotation, a plain swap would mirror the
    # solid inside out
    m = m.warp(lambda v: (v[0] + USB_X, v[2] + IN_W / 2 - 2.0, -v[1] + USB_ZC))
    assert m.volume() > 0
    return m


def sd_cut():
    w, z0, z1 = 14.0, PCB_Z1 - 0.2, PCB_Z1 + 2.8
    slot = box(SD_X - w / 2, SD_X + w / 2, -OUT_W / 2 - 1, -IN_W / 2 + 2.0, z0, z1)
    # 1 mm chamfer on the outside for a fingernail
    c = 1.0
    hull = Manifold.hull(box(SD_X - w / 2 - c, SD_X + w / 2 + c, -OUT_W / 2 - 1, -OUT_W / 2 + EPS,
                             z0 - c, z1 + c) +
                         box(SD_X - w / 2, SD_X + w / 2, -OUT_W / 2 + c, -OUT_W / 2 + c + EPS, z0, z1))
    return slot + hull


def base():
    outer = extrude_x(rounded_profile(-OUT_W / 2, OUT_W / 2, 0, BASE_H, r_bottom=BASE_R), END_OUT, PORT_X)
    cavity = box(END_IN, PORT_X + 1, -IN_W / 2, IN_W / 2, FLOOR, BASE_H + 1)
    m = outer - cavity

    # partition: PCB rests on it, guides beside the PCB up to its top
    m += box(PART_X0, PART_X1, -IN_W / 2, IN_W / 2, FLOOR - EPS, PCB_Z0)
    for s in (-1, 1):
        m += box(PART_X0, PART_X1, *sorted((s * PCB_GUIDE_Y, s * IN_W / 2)), FLOOR - EPS, PCB_Z1)
    # gusset behind the partition (as in the sidecart base)
    gus = CrossSection([[(0, 0), (8, 0), (0, PCB_Z0 - FLOOR - 0.5)]]).extrude(2.0)
    m += gus.warp(lambda v: (PART_X0 - v[0] + EPS, v[2] - 1.0, v[1] + FLOOR - EPS))

    # PCB supports along the long sides: ledge under the PCB + edge guide
    for x in (-26.0, 12.0, 30.0):
        for s in (-1, 1):
            m += box(x - 1.25, x + 1.25, *sorted((s * (PCB_GUIDE_Y - 1.0), s * IN_W / 2)), FLOOR - EPS, PCB_Z0)
            m += box(x - 1.25, x + 1.25, *sorted((s * PCB_GUIDE_Y, s * IN_W / 2)), FLOOR - EPS, PCB_Z1)

    # boss under the mounting hole; the M3 screw goes in from the underside,
    # head in a counterbore, into the standoff of the lid (M3x16 self-tapping)
    mx, my = MOUNT
    m += cyl(mx, my, FLOOR - EPS, PCB_Z0, 4.5)
    m -= cyl(mx, my, -1, PCB_Z0 + 1, 1.7)
    m -= cyl(mx, my, -1, SCREW_SEAT, 3.1)

    m -= usb_cut()
    m -= sd_cut()
    return m


def lid():
    outer = extrude_x(rounded_profile(-OUT_W / 2, OUT_W / 2, BASE_H, LID_TOP, r_top=LID_R_OUT), END_OUT, PORT_X)
    inner = extrude_x(rounded_profile(-IN_W / 2, IN_W / 2, BASE_H - 1, LID_IN, r_top=LID_R_IN), END_IN, PORT_X + 1)
    m = outer - inner

    # partition, clamps the PCB onto the base partition (as side_cart_top_01)
    m += box(PART_X0, PART_X1, -IN_W / 2 - EPS, IN_W / 2 + EPS, PCB_Z1 - 0.01, LID_IN + EPS)

    # locating lips inside the base walls at the far end; above the seam
    # they run into the lid wall
    t, gap, z0 = 1.0, 0.1, BASE_H - 1.45
    yi = IN_W / 2 - gap
    zb0, zb1 = BASE_H + 0.3, BASE_H + 1.3   # not flush with the wall bottom
    for s in (-1, 1):
        m += box(END_IN + gap, -29.5, *sorted((s * yi, s * (yi - t))), z0, zb1)
        m += box(END_IN - EPS, -29.5, *sorted((s * (IN_W / 2 + EPS), s * (yi - t))), zb0, zb1)
    m += box(END_IN + gap, END_IN + gap + t, -yi, yi, z0, zb1)
    m += box(END_IN - EPS, END_IN + gap + t, -yi, yi, zb0, zb1)

    # standoff on the mounting hole, blind pilot hole for the M3 screw
    # from the underside, so the top of the lid stays closed
    mx, my = MOUNT
    m += cyl(mx, my, PCB_Z1, LID_IN + EPS, 3.2)
    m -= cyl(mx, my, PCB_Z1 - 1, LID_TOP - 0.8, 1.25)

    # SW1: hole for the plunger of the 9.5 mm switch (sticks out 2.5 mm)
    m -= cyl(SW1[0], SW1[1], LID_IN - 1, LID_TOP + 1, 2.0)

    # optional 5 mm LED D6 (also shows the SMD LED D5 next to it)
    m -= cyl(D6[0], D6[1], LID_IN - 1, LID_TOP + 1, 2.7)

    m -= usb_cut()
    m -= sd_cut()
    return m


def save(m, path):
    mesh = m.to_mesh()
    tm = trimesh.Trimesh(vertices=np.asarray(mesh.vert_properties)[:, :3],
                         faces=np.asarray(mesh.tri_verts), process=True)
    tm.export(path)
    return tm


if __name__ == "__main__":
    here = Path(__file__).parent
    b = base()
    l = lid()
    save(b, here / "thehulk_case_base.stl")
    # lid upside down for printing: top on the bed
    save(l.rotate([180, 0, 0]).translate([0, 0, LID_TOP]), here / "thehulk_case_lid.stl")
    print(f"length {LENGTH:.2f} mm, width {OUT_W} mm, height {LID_TOP} mm")
    print(f"base volume {b.volume() / 1000:.1f} cm3, lid volume {l.volume() / 1000:.1f} cm3")
