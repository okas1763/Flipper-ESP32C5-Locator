#!/usr/bin/env python3
"""
Generate factory-ready 2-layer RS-274X Gerber & Excellon drill files for the
Flipper Zero <-> ESP32-C5 SuperMini adapter PCB (27.90 x 17.78 mm).

Features over the single-sided LUT template:
- Plated Through-Holes (PTH) for reliable top & bottom soldering of 1x8 Flipper
  pin header (J1) and 2x9 ESP32-C5 SuperMini module (U1, 15.24 mm / 600 mil row
  pitch with elongated pads supporting both 2.54 mm headers and edge castellations).
- Top & Bottom GND copper pour polygons with 4-spoke thermal reliefs, 6 GND
  stitching vias, and an RF copper keepout zone (X = 0..3.80 mm) under the
  ESP32-C5 2.4 / 5 GHz antenna.
- SMD 0805 decoupling capacitor C1 (10 uF / 10V X5R/X7R) across 5V and GND right
  at the ESP32-C5 power entry pins.
"""

from __future__ import annotations

import os
import zipfile
from pathlib import Path

BOARD_W = 27.900
BOARD_H = 17.780

# J1: Flipper Zero 1x8 header (Y = 8.890 mm, pitch 2.540 mm, Pin 1 = 5V on left)
FLIPPER_Y = 8.890
FLIPPER_PINS = [
    (5.060 + i * 2.540, FLIPPER_Y, idx + 1)
    for idx, i in enumerate(range(8))
]
# Pin 1 = 5V, 2 = MOSI(IO0), 3 = MISO(IO1), 4 = CS(IO2), 5 = SCK(IO3), 6 = READY(IO4), 7 = NC, 8 = GND

# U1: ESP32-C5 SuperMini 2x9 (pitch 2.540 mm, row spacing 15.240 mm = 600 mil)
ESP_XS = [6.160 + i * 2.540 for i in range(9)]
ESP_BOT_Y = 1.270  # IO0, IO1, IO2, IO3, IO4, IO5, 3V3, GND, 5V (left -> right)
ESP_TOP_Y = 16.510  # Opposite 9-pin row (mechanical + unused GPIOs, isolated)

# C1: 0805 decoupling capacitor (10 uF) on F.Cu across GND and 5V near U1 power pins
C1_GND = (24.260, 4.600)
C1_5V = (26.160, 4.600)

# GND stitching vias (0.35 mm drill, 0.75 mm pad) inside the GND copper pour
STITCH_VIAS = [
    (6.200, 11.400),
    (11.400, 11.800),
    (16.500, 11.800),
    (21.500, 11.800),
    (21.400, 5.200),
    (23.940, 6.400),
]

# Signal & power tracks: (width_mm, [(x0, y0), (x1, y1), ...], layer)
# SPI signals routed cleanly on B.Cu; 5V wide power rail routed on F.Cu (+ C1)
SPI_TRACKS = [
    # Pin 2 MOSI -> IO0
    (0.500, [(7.600, 8.890), (7.600, 5.000), (6.160, 3.560), (6.160, 1.270)]),
    # Pin 3 MISO -> IO1
    (0.500, [(10.140, 8.890), (10.140, 5.000), (8.700, 3.560), (8.700, 1.270)]),
    # Pin 4 CS -> IO2
    (0.500, [(12.680, 8.890), (12.680, 5.000), (11.240, 3.560), (11.240, 1.270)]),
    # Pin 5 SCK -> IO3
    (0.500, [(15.220, 8.890), (15.220, 5.000), (13.780, 3.560), (13.780, 1.270)]),
    # Pin 6 READY -> IO4
    (0.500, [(17.760, 8.890), (17.760, 5.000), (16.320, 3.560), (16.320, 1.270)]),
]

POWER_5V_TRACK = (
    0.900,
    [
        (5.060, 8.890),
        (5.060, 13.600),
        (26.480, 13.600),
        (26.480, 4.600),
        (26.160, 4.600),
        (26.480, 4.600),
        (26.480, 1.270),
    ],
)

# Direct wide GND strap between J1 Pin 8, C1_GND, and U1 GND (reinforced by pours)
GND_STRAP = (
    0.900,
    [
        (22.840, 8.890),
        (23.940, 7.790),
        (23.940, 4.600),
        (24.260, 4.600),
        (23.940, 4.600),
        (23.940, 1.270),
    ],
)

# GND pour boundary: X = 3.800..27.450 (X = 0..3.800 is RF antenna keepout!), Y = 0.450..17.330
POUR_BOX = (3.800, 0.450, 27.450, 17.330)
CLEARANCE = 0.400


def fmt_mm(val: float) -> str:
    """Format mm coordinate in Gerber FSLAX46Y46 (nanometer-like 1e-6 m = 1e-3 mm? No: 4.6 in mm = 1e-6 mm)."""
    return f"{int(round(val * 1_000_000)):d}"


class GerberWriter:
    def __init__(self, layer_function: str, polarity: str = "Positive") -> None:
        self.lines = [
            f"%TF.FileFunction,{layer_function}*%",
            f"%TF.FilePolarity,{polarity}*%",
            "%TF.GenerationSoftware,Flipper-ESP32C5-Locator,generate_gerber.py,1.5*%",
            "%FSLAX46Y46*%",
            "%MOMM*%",
            "G75*",
        ]
        self.apertures: dict[tuple, int] = {}
        self.next_d = 10
        self.defs: list[str] = []
        self.body: list[str] = []
        self.cur_pol = None

    def aperture(self, shape: str, *params: float) -> int:
        key = (shape, tuple(round(p, 4) for p in params))
        if key not in self.apertures:
            d = self.next_d
            self.next_d += 1
            self.apertures[key] = d
            p_str = "X".join(f"{p:.4f}" for p in params)
            self.defs.append(f"%ADD{d}{shape},{p_str}*%")
        return self.apertures[key]

    def set_polarity(self, dark: bool) -> None:
        pol = "D" if dark else "C"
        if self.cur_pol != pol:
            self.body.append(f"%LP{pol}*%")
            self.cur_pol = pol

    def flash(self, d: int, x: float, y: float) -> None:
        self.body.append(f"D{d}*")
        self.body.append(f"X{fmt_mm(x)}Y{fmt_mm(y)}D03*")

    def polyline(self, d: int, pts: list[tuple[float, float]]) -> None:
        self.body.append(f"D{d}*")
        self.body.append("G01*")
        x0, y0 = pts[0]
        self.body.append(f"X{fmt_mm(x0)}Y{fmt_mm(y0)}D02*")
        for x, y in pts[1:]:
            self.body.append(f"X{fmt_mm(x)}Y{fmt_mm(y)}D01*")

    def region_rect(self, x0: float, y0: float, x1: float, y1: float) -> None:
        self.body.append("G36*")
        self.body.append("G01*")
        self.body.append(f"X{fmt_mm(x0)}Y{fmt_mm(y0)}D02*")
        self.body.append(f"X{fmt_mm(x1)}Y{fmt_mm(y0)}D01*")
        self.body.append(f"X{fmt_mm(x1)}Y{fmt_mm(y1)}D01*")
        self.body.append(f"X{fmt_mm(x0)}Y{fmt_mm(y1)}D01*")
        self.body.append(f"X{fmt_mm(x0)}Y{fmt_mm(y0)}D01*")
        self.body.append("G37*")

    def save(self, path: Path) -> None:
        content = "\n".join(self.lines + self.defs + self.body + ["M02*"]) + "\n"
        path.write_text(content, encoding="utf-8")


# Simple stroke vector font for silkscreen labels
GLYPHS: dict[str, list[list[tuple[float, float]]]] = {
    "1": [[(0.3, 0.0), (0.3, 1.0), (0.1, 0.8)]],
    "5": [[(0.6, 1.0), (0.0, 1.0), (0.0, 0.55), (0.6, 0.55), (0.6, 0.0), (0.0, 0.0)]],
    "8": [[(0.0, 0.0), (0.6, 0.0), (0.6, 1.0), (0.0, 1.0), (0.0, 0.0)], [(0.0, 0.5), (0.6, 0.5)]],
    "0": [[(0.0, 0.0), (0.6, 0.0), (0.6, 1.0), (0.0, 1.0), (0.0, 0.0)]],
    "2": [[(0.0, 1.0), (0.6, 1.0), (0.6, 0.5), (0.0, 0.5), (0.0, 0.0), (0.6, 0.0)]],
    "3": [[(0.0, 1.0), (0.6, 1.0), (0.6, 0.0), (0.0, 0.0)], [(0.1, 0.5), (0.6, 0.5)]],
    "C": [[(0.6, 1.0), (0.0, 1.0), (0.0, 0.0), (0.6, 0.0)]],
    "E": [[(0.6, 1.0), (0.0, 1.0), (0.0, 0.0), (0.6, 0.0)], [(0.0, 0.5), (0.45, 0.5)]],
    "F": [[(0.0, 0.0), (0.0, 1.0), (0.6, 1.0)], [(0.0, 0.5), (0.45, 0.5)]],
    "G": [[(0.6, 1.0), (0.0, 1.0), (0.0, 0.0), (0.6, 0.0), (0.6, 0.45), (0.3, 0.45)]],
    "I": [[(0.3, 0.0), (0.3, 1.0)]],
    "L": [[(0.0, 1.0), (0.0, 0.0), (0.6, 0.0)]],
    "N": [[(0.0, 0.0), (0.0, 1.0), (0.6, 0.0), (0.6, 1.0)]],
    "D": [[(0.0, 0.0), (0.0, 1.0), (0.45, 1.0), (0.6, 0.8), (0.6, 0.2), (0.45, 0.0), (0.0, 0.0)]],
    "P": [[(0.0, 0.0), (0.0, 1.0), (0.6, 1.0), (0.6, 0.5), (0.0, 0.5)]],
    "R": [[(0.0, 0.0), (0.0, 1.0), (0.6, 1.0), (0.6, 0.5), (0.0, 0.5)], [(0.3, 0.5), (0.6, 0.0)]],
    "S": [[(0.6, 1.0), (0.0, 1.0), (0.0, 0.5), (0.6, 0.5), (0.6, 0.0), (0.0, 0.0)]],
    "T": [[(0.0, 1.0), (0.6, 1.0)], [(0.3, 0.0), (0.3, 1.0)]],
    "U": [[(0.0, 1.0), (0.0, 0.0), (0.6, 0.0), (0.6, 1.0)]],
    "V": [[(0.0, 1.0), (0.3, 0.0), (0.6, 1.0)]],
    "A": [[(0.0, 0.0), (0.3, 1.0), (0.6, 0.0)], [(0.12, 0.4), (0.48, 0.4)]],
    "-": [[(0.1, 0.5), (0.5, 0.5)]],
}


def draw_text(gw: GerberWriter, d: int, text: str, x: float, y: float, h: float = 1.1, mirror_x: bool = False) -> None:
    step = h * 0.88
    for idx, ch in enumerate(text):
        strokes = GLYPHS.get(ch.upper())
        if not strokes:
            continue
        ox = x - idx * step if mirror_x else x + idx * step
        for st in strokes:
            pts = []
            for gx, gy in st:
                px = ox - gx * h if mirror_x else ox + gx * h
                py = y + gy * h
                pts.append((px, py))
            gw.polyline(d, pts)


def populate_copper(gw: GerberWriter, is_top: bool) -> None:
    # 1. Pour solid GND polygon (leaving antenna keepout X=0..3.800 free of copper)
    gw.set_polarity(True)
    gw.region_rect(*POUR_BOX)

    # 2. Clear anti-pads & trace clearances in LPC polarity
    gw.set_polarity(False)

    # Clear around all J1 pins (even Pin 8 GND gets cleared first so we add clean thermal spokes)
    d_j1_sq_clr = gw.aperture("R", 1.90 + 2 * CLEARANCE, 1.90 + 2 * CLEARANCE)
    d_j1_ci_clr = gw.aperture("C", 1.90 + 2 * CLEARANCE)
    for x, y, pin in FLIPPER_PINS:
        gw.flash(d_j1_sq_clr if pin == 1 else d_j1_ci_clr, x, y)

    # Clear around all U1 2x9 pads (1.70 x 2.00 mm oblong/rect pads)
    d_u1_clr = gw.aperture("R", 1.70 + 2 * CLEARANCE, 2.00 + 2 * CLEARANCE)
    for x in ESP_XS:
        gw.flash(d_u1_clr, x, 1.250)
        gw.flash(d_u1_clr, x, 16.530)

    # Clear around C1 on F.Cu
    if is_top:
        d_c1_clr = gw.aperture("R", 1.10 + 2 * CLEARANCE, 1.35 + 2 * CLEARANCE)
        gw.flash(d_c1_clr, *C1_GND)
        gw.flash(d_c1_clr, *C1_5V)
        # Clear around 5V track on F.Cu
        w5, pts5 = POWER_5V_TRACK
        d_t5_clr = gw.aperture("C", w5 + 2 * CLEARANCE)
        gw.polyline(d_t5_clr, pts5)
    else:
        # Clear around SPI tracks on B.Cu
        for w, pts in SPI_TRACKS:
            d_tr_clr = gw.aperture("C", w + 2 * CLEARANCE)
            gw.polyline(d_tr_clr, pts)

    # 3. Switch back to Dark polarity and draw all pads, tracks, vias & GND thermal spokes
    gw.set_polarity(True)

    # J1 pads
    d_j1_sq = gw.aperture("R", 1.90, 1.90)
    d_j1_ci = gw.aperture("C", 1.90)
    for x, y, pin in FLIPPER_PINS:
        gw.flash(d_j1_sq if pin == 1 else d_j1_ci, x, y)

    # U1 pads (1.70 x 2.00 mm at Y=1.250 and Y=16.530; drill is at Y=1.270 and Y=16.510)
    d_u1 = gw.aperture("R", 1.70, 2.00)
    for x in ESP_XS:
        gw.flash(d_u1, x, 1.250)
        gw.flash(d_u1, x, 16.530)

    # Thermal relief spokes connecting GND pins directly to the GND copper pour
    d_spoke = gw.aperture("C", 0.45)
    for gx, gy in [(22.840, FLIPPER_Y), (23.940, 1.270)]:
        gw.polyline(d_spoke, [(gx - 1.55, gy), (gx + 1.55, gy)])
        gw.polyline(d_spoke, [(gx, gy - 1.55 if gy > 2.0 else gy), (gx, gy + 1.65)])

    # GND stitching vias
    d_via = gw.aperture("C", 0.75)
    for vx, vy in STITCH_VIAS:
        gw.flash(d_via, vx, vy)

    # Direct GND strap on both layers
    wg, ptsg = GND_STRAP
    d_gnd_tr = gw.aperture("C", wg)
    gw.polyline(d_gnd_tr, ptsg)

    if is_top:
        # C1 0805 pads + thermal spoke on C1_GND + 5V power rail
        d_c1 = gw.aperture("R", 1.10, 1.35)
        gw.flash(d_c1, *C1_GND)
        gw.flash(d_c1, *C1_5V)
        gw.polyline(d_spoke, [(C1_GND[0] - 1.25, C1_GND[1]), (C1_GND[0], C1_GND[1])])
        gw.polyline(d_spoke, [(C1_GND[0], C1_GND[1] - 1.30), (C1_GND[0], C1_GND[1] + 1.30)])

        w5, pts5 = POWER_5V_TRACK
        d_t5 = gw.aperture("C", w5)
        gw.polyline(d_t5, pts5)
    else:
        for w, pts in SPI_TRACKS:
            d_tr = gw.aperture("C", w)
            gw.polyline(d_tr, pts)


def populate_mask(gw: GerberWriter, is_top: bool) -> None:
    gw.set_polarity(True)
    exp = 0.10  # 0.05 mm solder mask expansion per side
    d_j1_sq = gw.aperture("R", 1.90 + exp, 1.90 + exp)
    d_j1_ci = gw.aperture("C", 1.90 + exp)
    for x, y, pin in FLIPPER_PINS:
        gw.flash(d_j1_sq if pin == 1 else d_j1_ci, x, y)

    d_u1 = gw.aperture("R", 1.70 + exp, 2.00 + exp)
    for x in ESP_XS:
        gw.flash(d_u1, x, 1.250)
        gw.flash(d_u1, x, 16.530)

    if is_top:
        d_c1 = gw.aperture("R", 1.10 + exp, 1.35 + exp)
        gw.flash(d_c1, *C1_GND)
        gw.flash(d_c1, *C1_5V)
    # Note: GND stitching vias are tented (no mask opening) for clean insulation!


def write_excellon_drill(path: Path) -> None:
    lines = [
        "M48",
        "; Layer_Color=9474304",
        "; FILE_FORMAT=4:3",
        "METRIC,TZ",
        "FMAT,2",
        "T1C1.000",
        "T2C0.350",
        "%",
        "G90",
        "G05",
        "T1",
    ]

    def dc(v: float) -> str:
        return f"{v:.3f}"

    # 1.00 mm PTH holes: J1 (8) + U1 (18) = 26 holes
    for x, y, _ in FLIPPER_PINS:
        lines.append(f"X{dc(x)}Y{dc(y)}")
    for x in ESP_XS:
        lines.append(f"X{dc(x)}Y{dc(ESP_BOT_Y)}")
        lines.append(f"X{dc(x)}Y{dc(ESP_TOP_Y)}")

    # 0.35 mm GND stitching vias
    lines.append("T2")
    for vx, vy in STITCH_VIAS:
        lines.append(f"X{dc(vx)}Y{dc(vy)}")

    lines.extend(["T0", "M30"])
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def write_preview_svg(path: Path) -> None:
    """Write a clean visual SVG preview of the 2-layer PCB (Top & Bottom specs)."""
    scale = 10.0
    pad = 4.0
    w_svg = (BOARD_W + 2 * pad) * scale
    h_svg = (BOARD_H + 2 * pad) * scale

    def sx(x: float) -> float:
        return (pad + x) * scale

    def sy(y: float) -> float:
        return (pad + (BOARD_H - y)) * scale

    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w_svg:.0f}" height="{h_svg:.0f}" viewBox="0 0 {w_svg:.1f} {h_svg:.1f}">',
        '<rect width="100%" height="100%" fill="#101418"/>',
        # FR4 board body
        f'<rect x="{sx(0):.2f}" y="{sy(BOARD_H):.2f}" width="{BOARD_W*scale:.2f}" height="{BOARD_H*scale:.2f}" rx="4" fill="#154726" stroke="#e2b93b" stroke-width="2"/>',
        # Antenna keepout zone
        f'<rect x="{sx(0.2):.2f}" y="{sy(BOARD_H-0.45):.2f}" width="{3.5*scale:.2f}" height="{(BOARD_H-0.9)*scale:.2f}" fill="none" stroke="#e06c75" stroke-dasharray="4,3" stroke-width="1.2"/>',
        f'<text x="{sx(1.95):.2f}" y="{sy(8.89):.2f}" fill="#e06c75" font-family="monospace" font-size="9" text-anchor="middle" transform="rotate(-90 {sx(1.95):.2f} {sy(8.89):.2f})">ANT KEEPOUT</text>',
        # GND copper pour zone
        f'<rect x="{sx(POUR_BOX[0]):.2f}" y="{sy(POUR_BOX[3]):.2f}" width="{(POUR_BOX[2]-POUR_BOX[0])*scale:.2f}" height="{(POUR_BOX[3]-POUR_BOX[1])*scale:.2f}" fill="#236b3b" fill-opacity="0.55" stroke="#2ea043" stroke-width="0.8"/>',
    ]

    # B.Cu SPI tracks (blue/cyan)
    for w, pts in SPI_TRACKS:
        d = " L ".join(f"{sx(x):.2f},{sy(y):.2f}" for x, y in pts)
        out.append(f'<path d="M {d}" fill="none" stroke="#4da3ff" stroke-width="{w*scale:.2f}" stroke-linecap="round" stroke-linejoin="round"/>')

    # F.Cu 5V track (red) & GND strap (green)
    for (w, pts), col in [(POWER_5V_TRACK, "#ff5f56"), (GND_STRAP, "#3fb950")]:
        d = " L ".join(f"{sx(x):.2f},{sy(y):.2f}" for x, y in pts)
        out.append(f'<path d="M {d}" fill="none" stroke="{col}" stroke-width="{w*scale:.2f}" stroke-linecap="round" stroke-linejoin="round"/>')

    # C1 0805 pads & body
    for cx, cy in [C1_GND, C1_5V]:
        out.append(f'<rect x="{sx(cx-0.55):.2f}" y="{sy(cy+0.675):.2f}" width="{1.10*scale:.2f}" height="{1.35*scale:.2f}" fill="#d4af37"/>')
    out.append(f'<rect x="{sx(24.75):.2f}" y="{sy(5.05):.2f}" width="{0.92*scale:.2f}" height="{0.90*scale:.2f}" fill="#8b6f4e" stroke="#fff" stroke-width="0.7"/>')
    out.append(f'<text x="{sx(25.21):.2f}" y="{sy(5.75):.2f}" fill="#ffffff" font-family="monospace" font-size="8.5" text-anchor="middle">C1 10uF</text>')

    # J1 pads
    for x, y, pin in FLIPPER_PINS:
        if pin == 1:
            out.append(f'<rect x="{sx(x-0.95):.2f}" y="{sy(y+0.95):.2f}" width="{1.90*scale:.2f}" height="{1.90*scale:.2f}" fill="#e5c07b"/>')
        else:
            out.append(f'<circle cx="{sx(x):.2f}" cy="{sy(y):.2f}" r="{0.95*scale:.2f}" fill="#e5c07b"/>')
        out.append(f'<circle cx="{sx(x):.2f}" cy="{sy(y):.2f}" r="{0.50*scale:.2f}" fill="#101418"/>')

    # U1 pads
    for x in ESP_XS:
        for py, dy in [(1.250, ESP_BOT_Y), (16.530, ESP_TOP_Y)]:
            out.append(f'<rect x="{sx(x-0.85):.2f}" y="{sy(py+1.00):.2f}" width="{1.70*scale:.2f}" height="{2.00*scale:.2f}" rx="2" fill="#e5c07b"/>')
            out.append(f'<circle cx="{sx(x):.2f}" cy="{sy(dy):.2f}" r="{0.50*scale:.2f}" fill="#101418"/>')

    # Stitching vias
    for vx, vy in STITCH_VIAS:
        out.append(f'<circle cx="{sx(vx):.2f}" cy="{sy(vy):.2f}" r="{0.375*scale:.2f}" fill="#c8a858"/>')
        out.append(f'<circle cx="{sx(vx):.2f}" cy="{sy(vy):.2f}" r="{0.175*scale:.2f}" fill="#101418"/>')

    out.append(f'<text x="{sx(5.06):.2f}" y="{sy(10.35):.2f}" fill="#ffffff" font-family="monospace" font-size="9" text-anchor="middle">1:5V</text>')
    out.append(f'<text x="{sx(22.84):.2f}" y="{sy(10.35):.2f}" fill="#ffffff" font-family="monospace" font-size="9" text-anchor="middle">8:GND</text>')
    out.append("</svg>\n")
    path.write_text("\n".join(out), encoding="utf-8")


def main() -> None:
    hw_dir = Path(__file__).resolve().parent
    gerber_dir = hw_dir / "gerber"
    gerber_dir.mkdir(parents=True, exist_ok=True)

    prefix = "ESP32C5_Flipper_Adapter"

    # Copper layers
    f_cu = GerberWriter("Copper,L1,Top")
    populate_copper(f_cu, is_top=True)
    f_cu.save(gerber_dir / f"{prefix}-F_Cu.gbr")

    b_cu = GerberWriter("Copper,L2,Bot")
    populate_copper(b_cu, is_top=False)
    b_cu.save(gerber_dir / f"{prefix}-B_Cu.gbr")

    # Solder mask layers
    f_mask = GerberWriter("Soldermask,Top", polarity="Negative")
    populate_mask(f_mask, is_top=True)
    f_mask.save(gerber_dir / f"{prefix}-F_Mask.gbr")

    b_mask = GerberWriter("Soldermask,Bot", polarity="Negative")
    populate_mask(b_mask, is_top=False)
    b_mask.save(gerber_dir / f"{prefix}-B_Mask.gbr")

    # Top Paste (for SMD C1 0805)
    f_paste = GerberWriter("Paste,Top")
    f_paste.set_polarity(True)
    d_c1_p = f_paste.aperture("R", 1.05, 1.30)
    f_paste.flash(d_c1_p, *C1_GND)
    f_paste.flash(d_c1_p, *C1_5V)
    f_paste.save(gerber_dir / f"{prefix}-F_Paste.gbr")

    # Silkscreen Top (ESP32-C5 side)
    f_silk = GerberWriter("Legend,Top")
    f_silk.set_polarity(True)
    d_slk = f_silk.aperture("C", 0.16)
    # Antenna outline marker on left
    f_silk.polyline(d_slk, [(3.60, 2.50), (0.40, 2.50), (0.40, 15.28), (3.60, 15.28)])
    draw_text(f_silk, d_slk, "ANT", 1.00, 8.40, h=0.95)
    draw_text(f_silk, d_slk, "1-5V", 4.10, 10.30, h=0.90)
    draw_text(f_silk, d_slk, "8-GND", 20.80, 10.30, h=0.90)
    draw_text(f_silk, d_slk, "C1 10UF", 22.80, 6.00, h=0.80)
    draw_text(f_silk, d_slk, "ESP32-C5 TOP", 7.80, 14.30, h=0.85)
    f_silk.save(gerber_dir / f"{prefix}-F_Silkscreen.gbr")

    # Silkscreen Bottom (Flipper Zero side - mirrored X so text reads right-side-up on bottom)
    b_silk = GerberWriter("Legend,Bot")
    b_silk.set_polarity(True)
    d_bslk = b_silk.aperture("C", 0.16)
    draw_text(b_silk, d_bslk, "FLIPPER PINS 1-8", 22.50, 11.40, h=0.90, mirror_x=True)
    draw_text(b_silk, d_bslk, "1-5V", 6.20, 6.40, h=0.90, mirror_x=True)
    draw_text(b_silk, d_bslk, "8-GND", 24.40, 6.40, h=0.90, mirror_x=True)
    b_silk.save(gerber_dir / f"{prefix}-B_Silkscreen.gbr")

    # Board Outline (Edge.Cuts)
    edge = GerberWriter("Profile,NP")
    edge.set_polarity(True)
    d_edge = edge.aperture("C", 0.15)
    edge.polyline(
        d_edge,
        [
            (0.000, 0.000),
            (BOARD_W, 0.000),
            (BOARD_W, BOARD_H),
            (0.000, BOARD_H),
            (0.000, 0.000),
        ],
    )
    edge.save(gerber_dir / f"{prefix}-Edge_Cuts.gbr")

    # Excellon PTH + Via Drill file
    write_excellon_drill(gerber_dir / f"{prefix}.drl")

    # Zip archive ready for direct upload to JLCPCB / PCBWay / Rezonit
    zip_path = hw_dir / "gerber_esp32c5_flipper_2layer.zip"
    with zipfile.ZipFile(zip_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for f in sorted(gerber_dir.iterdir()):
            if f.is_file():
                zf.write(f, arcname=f.name)

    # SVG preview
    write_preview_svg(hw_dir / "preview_2layer_pcb.svg")
    print(f"Generated {len(list(gerber_dir.iterdir()))} Gerber/Drill files and {zip_path.name}")


if __name__ == "__main__":
    main()
