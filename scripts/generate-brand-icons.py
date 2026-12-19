#!/usr/bin/env python3
"""
Generate the complete Chromium RTCI brand icon kit from assets/icon-source.jpg
and assets/ChromiumRTCI-1024.png, and optionally install them into a Chromium
source tree (--apply-to /path/to/chromium/src).

Generates:
  1. Product SVG & animated intro SVG (chrome://intro, profile picker, signin)
  2. Showcase dock illustration (chrome://intro default browser screen)
  3. Product PNGs (unscaled, @1x/@2x, favicons, Linux, Windows tiles)
  4. Wordmark PNGs ("Chromium RTCI" light & dark, @1x/@2x for chrome://version & UI)
  5. Monochrome tray PNG (22x22 interlocking twin rings)
  6. Chromium native vector icons (.icon) & WebUI cr-iconset paths (chrome-product)
"""

import argparse
import base64
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


# ---------------------------------------------------------------------------
# Interlocking twin-ring (Hopf link) exact vector geometry on a 24x24 grid
# ---------------------------------------------------------------------------

def ring_arc_spec():
    """Return geometry for the two interlocking rings on a 24x24 canvas."""
    r_out = 6.75
    r_in = 4.45
    c1 = (9.2, 9.4)     # Upper-left ring (cyan)
    c2 = (14.8, 14.6)   # Lower-right ring (titanium)

    # Line C1 -> C2 angle in SVG y-down degrees
    dx, dy = c2[0] - c1[0], c2[1] - c1[1]
    d = math.hypot(dx, dy)
    r_mid = 0.5 * (r_out + r_in)
    base_ang = math.degrees(math.atan2(dy, dx))          # ~42.9 deg
    alpha = math.degrees(math.acos((d / 2.0) / r_mid))   # ~46.8 deg

    # Crossing where Ring 2 passes OVER Ring 1 (upper-right crossing on Ring 1)
    c1_gap_center = base_ang - alpha                     # ~ -3.9 deg
    # Crossing where Ring 1 passes OVER Ring 2 (lower-left crossing on Ring 2)
    c2_gap_center = (base_ang + 180.0) - alpha           # ~ 176.1 deg

    # Half-angle clearance from crossing center to rounded cap tip
    # Crossing ring stroke width is 2.3px (~12 deg half-angle) + 1.3px air gap (~13 deg)
    gap_half = 22.0
    return {
        "r_out": r_out,
        "r_in": r_in,
        "rings": [
            (c1[0], c1[1], c1_gap_center + gap_half, c1_gap_center - gap_half + 360.0),
            (c2[0], c2[1], c2_gap_center + gap_half, c2_gap_center - gap_half + 360.0),
        ],
    }


def _pt(cx, cy, r, deg):
    rad = math.radians(deg)
    return (cx + r * math.cos(rad), cy + r * math.sin(rad))


def svg_ring_path(cx, cy, r_out, r_in, start_deg, end_deg, scale=1.0, tx=0.0, ty=0.0):
    """Build an SVG path for one annular arc with rounded end caps."""
    # Shrink slightly on start/end to leave room for semicircular rounded caps
    cap_r = 0.5 * (r_out - r_in)
    r_mid = 0.5 * (r_out + r_in)
    cap_ang = math.degrees(cap_r / r_mid)
    a0 = start_deg + cap_ang
    a1 = end_deg - cap_ang
    sweep = (a1 - a0) % 360.0
    large_arc = 1 if sweep > 180.0 else 0

    def tf(p):
        return (p[0] * scale + tx, p[1] * scale + ty)

    p_out_start = tf(_pt(cx, cy, r_out, a0))
    p_out_end = tf(_pt(cx, cy, r_out, a1))
    p_in_end = tf(_pt(cx, cy, r_in, a1))
    p_in_start = tf(_pt(cx, cy, r_in, a0))
    ro = r_out * scale
    ri = r_in * scale
    cr = cap_r * scale

    return (
        f"M{p_out_start[0]:.2f} {p_out_start[1]:.2f}"
        f"A{ro:.2f} {ro:.2f} 0 {large_arc} 1 {p_out_end[0]:.2f} {p_out_end[1]:.2f}"
        f"A{cr:.2f} {cr:.2f} 0 0 1 {p_in_end[0]:.2f} {p_in_end[1]:.2f}"
        f"A{ri:.2f} {ri:.2f} 0 {large_arc} 0 {p_in_start[0]:.2f} {p_in_start[1]:.2f}"
        f"A{cr:.2f} {cr:.2f} 0 0 1 {p_out_start[0]:.2f} {p_out_start[1]:.2f}Z"
    )


def build_svg_d(scale=1.0, tx=0.0, ty=0.0):
    spec = ring_arc_spec()
    parts = [
        svg_ring_path(cx, cy, spec["r_out"], spec["r_in"], a0, a1, scale, tx, ty)
        for (cx, cy, a0, a1) in spec["rings"]
    ]
    return "".join(parts)


def chromium_icon_ring_cmds(cx, cy, r_out, r_in, start_deg, end_deg, scale=1.0):
    """Build Chromium .icon vector_icon commands for one annular arc with rounded caps."""
    cap_r = 0.5 * (r_out - r_in)
    r_mid = 0.5 * (r_out + r_in)
    cap_ang = math.degrees(cap_r / r_mid)
    a0 = start_deg + cap_ang
    a1 = end_deg - cap_ang
    sweep = (a1 - a0) % 360.0
    large_arc = 1 if sweep > 180.0 else 0

    def tf(p):
        return (p[0] * scale, p[1] * scale)

    p_out_start = tf(_pt(cx, cy, r_out, a0))
    p_out_end = tf(_pt(cx, cy, r_out, a1))
    p_in_end = tf(_pt(cx, cy, r_in, a1))
    p_in_start = tf(_pt(cx, cy, r_in, a0))
    ro = r_out * scale
    ri = r_in * scale
    cr = cap_r * scale

    return [
        f"MOVE_TO, {p_out_start[0]:.2f}f, {p_out_start[1]:.2f}f,",
        f"ARC_TO, {ro:.2f}f, {ro:.2f}f, 0, {large_arc}, 1, {p_out_end[0]:.2f}f, {p_out_end[1]:.2f}f,",
        f"ARC_TO, {cr:.2f}f, {cr:.2f}f, 0, 0, 1, {p_in_end[0]:.2f}f, {p_in_end[1]:.2f}f,",
        f"ARC_TO, {ri:.2f}f, {ri:.2f}f, 0, {large_arc}, 0, {p_in_start[0]:.2f}f, {p_in_start[1]:.2f}f,",
        f"ARC_TO, {cr:.2f}f, {cr:.2f}f, 0, 0, 1, {p_out_start[0]:.2f}f, {p_out_start[1]:.2f}f,",
        "CLOSE,",
    ]


def build_chromium_icon_file(canvas_size, multicolor=False):
    spec = ring_arc_spec()
    scale = canvas_size / 24.0
    lines = [
        "// Copyright 2026 The Chromium RTCI Authors",
        "// Use of this source code is governed by a BSD-style license that can be",
        "// found in the LICENSE file.",
        "",
        f"CANVAS_DIMENSIONS, {canvas_size},",
    ]
    if multicolor:
        colors = [
            ("0xFF, 0x00, 0xC8, 0xFF", "Upper-left cyan ring"),
            ("0xFF, 0x8E, 0x9B, 0xB8", "Lower-right titanium ring"),
        ]
        for idx, (cx, cy, a0, a1) in enumerate(spec["rings"]):
            if idx > 0:
                lines.append("NEW_PATH,")
            lines.append("FILL_RULE_NONZERO,")
            lines.append(f"// {colors[idx][1]}")
            lines.append(f"PATH_COLOR_ARGB, {colors[idx][0]},")
            cmds = chromium_icon_ring_cmds(cx, cy, spec["r_out"], spec["r_in"], a0, a1, scale)
            lines.extend(cmds)
    else:
        lines.append("FILL_RULE_NONZERO,")
        for (cx, cy, a0, a1) in spec["rings"]:
            lines.extend(
                chromium_icon_ring_cmds(cx, cy, spec["r_out"], spec["r_in"], a0, a1, scale)
            )
    # Remove trailing comma on final CLOSE
    if lines[-1] == "CLOSE,":
        lines[-1] = "CLOSE"
    return "\n".join(lines) + "\n"


# ---------------------------------------------------------------------------
# Swift CoreGraphics/CoreText renderer for crisp rasters, wordmarks, showcase
# ---------------------------------------------------------------------------

SWIFT_RENDERER = r'''
import AppKit
import CoreGraphics
import Foundation

struct Args {
    let iconSource: String
    let squirclePng: String
    let outDir: String
    let showcaseSrc: String
}

let argv = CommandLine.arguments
guard argv.count >= 5 else {
    fputs("Usage: render <icon-source.jpg> <squircle-1024.png> <out-dir> <showcase-src.png>\n", stderr)
    exit(1)
}
let args = Args(iconSource: argv[1], squirclePng: argv[2], outDir: argv[3], showcaseSrc: argv[4])

func loadCGImage(_ path: String) -> CGImage {
    guard let ns = NSImage(contentsOfFile: path),
          let cg = ns.cgImage(forProposedRect: nil, context: nil, hints: nil) else {
        fputs("Failed to load image: \(path)\n", stderr)
        exit(1)
    }
    return cg
}

func savePNG(_ cg: CGImage, to path: String) {
    let url = URL(fileURLWithPath: path)
    try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
    let rep = NSBitmapImageRep(cgImage: cg)
    guard let data = rep.representation(using: .png, properties: [:]) else {
        fputs("Failed to encode PNG: \(path)\n", stderr)
        exit(1)
    }
    try! data.write(to: url)
}

func makeContext(w: Int, h: Int) -> CGContext {
    let cs = CGColorSpaceCreateDeviceRGB()
    let ctx = CGContext(
        data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0,
        space: cs, bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue
    )!
    ctx.interpolationQuality = .high
    ctx.setAllowsAntialiasing(true)
    ctx.setShouldAntialias(true)
    return ctx
}

func roundedRectPath(_ rect: CGRect, radius: CGFloat) -> CGPath {
    return CGPath(roundedRect: rect, cornerWidth: radius, cornerHeight: radius, transform: nil)
}

let srcArt = loadCGImage(args.squirclePng)

// 1. Render pure transparent floating rings (zero dark box, zero border)
func renderTightIcon(size: Int, paddingRatio: CGFloat = 0.02) -> CGImage {
    let ctx = makeContext(w: size, h: size)
    let pad = CGFloat(size) * paddingRatio
    let rect = CGRect(x: pad, y: pad, width: CGFloat(size) - 2 * pad, height: CGFloat(size) - 2 * pad)
    ctx.draw(srcArt, in: rect)
    return ctx.makeImage()!
}

// Emit standard sizes (transparent floating rings)
for sz in [16, 24, 32, 48, 64, 128, 176, 192, 256, 512, 600] {
    savePNG(renderTightIcon(size: sz), to: "\(args.outDir)/icon_\(sz).png")
}

// 2. Render wordmark banners: "[icon] Chromium RTCI"
func renderWordmark(w: Int, h: Int, iconSize: CGFloat, fontSize: CGFloat, darkText: Bool, outPath: String) {
    let ctx = makeContext(w: w, h: h)
    let icon = renderTightIcon(size: Int(ceil(iconSize * 2)), paddingRatio: 0.0)
    let iconY = (CGFloat(h) - iconSize) / 2.0
    let iconX: CGFloat = 1.0
    ctx.draw(icon, in: CGRect(x: iconX, y: iconY, width: iconSize, height: iconSize))

    // Draw "Chromium RTCI" using CoreText/NSAttributedString on flipped NSGraphicsContext
    let nsCtx = NSGraphicsContext(cgContext: ctx, flipped: false)
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = nsCtx

    let textColor: NSColor = darkText
        ? NSColor(calibratedRed: 0.235, green: 0.251, blue: 0.263, alpha: 1.0)
        : NSColor(calibratedWhite: 1.0, alpha: 0.96)
    let accentColor: NSColor = darkText
        ? NSColor(calibratedRed: 0.00, green: 0.45, blue: 0.78, alpha: 1.0)
        : NSColor(calibratedRed: 0.22, green: 0.85, blue: 1.0, alpha: 1.0)

    let fontRegular = NSFont.systemFont(ofSize: fontSize, weight: .medium)
    let fontBold = NSFont.systemFont(ofSize: fontSize, weight: .bold)

    let attr = NSMutableAttributedString(
        string: "Chromium ",
        attributes: [.font: fontRegular, .foregroundColor: textColor]
    )
    attr.append(NSAttributedString(
        string: "RTCI",
        attributes: [.font: fontBold, .foregroundColor: accentColor]
    ))

    let textSize = attr.size()
    let gap = max(4.0, iconSize * 0.26)
    let textX = iconX + iconSize + gap
    let textY = (CGFloat(h) - textSize.height) / 2.0 - (fontSize * 0.02)
    attr.draw(at: NSPoint(x: textX, y: textY))

    NSGraphicsContext.restoreGraphicsState()
    savePNG(ctx.makeImage()!, to: outPath)
}

// version_ui banners: 1x (200x32) and 2x (400x64)
renderWordmark(w: 204, h: 32, iconSize: 30, fontSize: 19.5, darkText: true,  outPath: "\(args.outDir)/version_logo_1x.png")
renderWordmark(w: 204, h: 32, iconSize: 30, fontSize: 19.5, darkText: false, outPath: "\(args.outDir)/version_logo_white_1x.png")
renderWordmark(w: 408, h: 64, iconSize: 60, fontSize: 39.0, darkText: true,  outPath: "\(args.outDir)/version_logo_2x.png")
renderWordmark(w: 408, h: 64, iconSize: 60, fontSize: 39.0, darkText: false, outPath: "\(args.outDir)/version_logo_white_2x.png")

// theme_resources product_logo_name_22: 1x (136x22) and 2x (272x44)
renderWordmark(w: 136, h: 22, iconSize: 20, fontSize: 13.0, darkText: true,  outPath: "\(args.outDir)/name_22_1x.png")
renderWordmark(w: 136, h: 22, iconSize: 20, fontSize: 13.0, darkText: false, outPath: "\(args.outDir)/name_22_white_1x.png")
renderWordmark(w: 272, h: 44, iconSize: 40, fontSize: 26.0, darkText: true,  outPath: "\(args.outDir)/name_22_2x.png")
renderWordmark(w: 272, h: 44, iconSize: 40, fontSize: 26.0, darkText: false, outPath: "\(args.outDir)/name_22_white_2x.png")

// 3. Render 22x22 monochrome interlocking rings for product_logo_22_mono.png
func renderMono22(outPath: String) {
    let scale = 8 // render at 176x176 then downsample cleanly to 22x22
    let hi = 22 * scale
    let ctx = makeContext(w: hi, h: hi)
    // Flip so math matches SVG y-down
    ctx.translateBy(x: 0, y: CGFloat(hi))
    ctx.scaleBy(x: CGFloat(hi) / 24.0, y: -CGFloat(hi) / 24.0)

    let rMid: CGFloat = 5.6
    let strokeW: CGFloat = 2.3
    let c1 = CGPoint(x: 9.2, y: 9.4)
    let c2 = CGPoint(x: 14.8, y: 14.6)
    let d = hypot(c2.x - c1.x, c2.y - c1.y)
    let baseAng = atan2(c2.y - c1.y, c2.x - c1.x)
    let alpha = acos((d / 2.0) / rMid)
    let capAng = (strokeW / 2.0) / rMid
    let gapHalf: CGFloat = (22.0 * .pi / 180.0) + capAng

    ctx.setStrokeColor(CGColor(red: 0, green: 0, blue: 0, alpha: 1))
    ctx.setLineWidth(strokeW)
    ctx.setLineCap(.round)

    let c1Gap = baseAng - alpha
    ctx.addArc(center: c1, radius: rMid, startAngle: c1Gap + gapHalf, endAngle: c1Gap - gapHalf + 2 * .pi, clockwise: false)
    ctx.strokePath()

    let c2Gap = (baseAng + .pi) - alpha
    ctx.addArc(center: c2, radius: rMid, startAngle: c2Gap + gapHalf, endAngle: c2Gap - gapHalf + 2 * .pi, clockwise: false)
    ctx.strokePath()

    let hiImg = ctx.makeImage()!
    let loCtx = makeContext(w: 22, h: 22)
    loCtx.draw(hiImg, in: CGRect(x: 0, y: 0, width: 22, height: 22))
    savePNG(loCtx.makeImage()!, to: outPath)
}
renderMono22(outPath: "\(args.outDir)/product_logo_22_mono.png")

// 4. Composite refresh_showcase_illustration_chromium.png (800x800)
//    Replace the blue Chromium globe inside the translucent dock tile with our squircle icon
if FileManager.default.fileExists(atPath: args.showcaseSrc) {
    let bg = loadCGImage(args.showcaseSrc)
    let w = bg.width
    let h = bg.height
    let ctx = makeContext(w: w, h: h)
    ctx.draw(bg, in: CGRect(x: 0, y: 0, width: w, height: h))

    // Cover the blue Chromium globe cleanly (the original dock tile is x=[236..564], y_top=[446..774],
    // with the original pill indicator at y_top=[746..774] — keep the original pill untouched!).
    let coverRectTopDown = CGRect(x: 248, y: 458, width: 304, height: 280)
    let coverRect = CGRect(x: coverRectTopDown.minX, y: CGFloat(h) - coverRectTopDown.maxY,
                           width: coverRectTopDown.width, height: coverRectTopDown.height)

    ctx.saveGState()
    ctx.addPath(roundedRectPath(coverRect, radius: 30))
    ctx.setFillColor(CGColor(red: 0.77, green: 0.81, blue: 0.85, alpha: 0.96))
    ctx.fillPath()
    ctx.restoreGState()

    // Draw our floating transparent rings centered in the dock tile above the original pill
    let iconSize: CGFloat = 252
    let iconRect = CGRect(x: CGFloat(w)/2.0 - iconSize/2.0,
                          y: coverRect.minY + (coverRect.height - iconSize) / 2.0,
                          width: iconSize, height: iconSize)
    let iconImg = renderTightIcon(size: 512, paddingRatio: 0.0)
    ctx.saveGState()
    ctx.setShadow(offset: CGSize(width: 0, height: -8), blur: 18,
                  color: CGColor(red: 0, green: 0, blue: 0, alpha: 0.35))
    ctx.draw(iconImg, in: iconRect)
    ctx.restoreGState()

    savePNG(ctx.makeImage()!, to: "\(args.outDir)/refresh_showcase_illustration_chromium.png")
}
'''


def build_chrome_logo_dark_svg() -> str:
    """24x24 dark-mode WebUI toolbar logo (Settings, History, Downloads, Bookmarks, Extensions)."""
    spec = ring_arc_spec()
    r1 = svg_ring_path(*spec["rings"][0][:2], spec["r_out"], spec["r_in"], *spec["rings"][0][2:])
    r2 = svg_ring_path(*spec["rings"][1][:2], spec["r_out"], spec["r_in"], *spec["rings"][1][2:])
    return (
        '<svg width="24" height="24" viewBox="0 0 24 24" fill="none" xmlns="http://www.w3.org/2000/svg">'
        f'<path d="{r1}" fill="#38BDF8"/>'
        f'<path d="{r2}" fill="#E2E8F0"/>'
        '</svg>\n'
    )


def build_product_logo_svg(icon_256_path: Path) -> str:
    b64 = base64.b64encode(icon_256_path.read_bytes()).decode("ascii")
    return (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 256 256" width="256" height="256">\n'
        f'  <image href="data:image/png;base64,{b64}" x="0" y="0" width="256" height="256" preserveAspectRatio="xMidYMid meet"/>\n'
        '</svg>\n'
    )


def build_product_logo_animation_svg(icon_256_path: Path) -> str:
    b64 = base64.b64encode(icon_256_path.read_bytes()).decode("ascii")
    # Matches Chromium's 160x160 1-second intro animation timing with a smooth
    # glow/scale settle into final crisp rest state (fill="freeze").
    return (
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 160 160" width="160" height="160">\n'
        '  <g id="rtci-logo" opacity="0">\n'
        f'    <image href="data:image/png;base64,{b64}" x="24" y="24" width="112" height="112" preserveAspectRatio="xMidYMid meet"/>\n'
        '    <animate attributeName="opacity" from="0" to="1" dur="0.45s" begin="0.1s" fill="freeze" calcMode="spline" keySplines="0.2 0 0 1"/>\n'
        '    <animateTransform attributeName="transform" type="translate" values="80 80;80 80;80 80" keyTimes="0;0.55;1" dur="0.9s" fill="freeze"/>\n'
        '    <animateTransform additive="sum" attributeName="transform" type="scale" values="0.72 0.72;1.04 1.04;1 1" keyTimes="0;0.6;1" dur="0.9s" fill="freeze" calcMode="spline" keySplines="0.2 0.8 0.2 1;0.4 0 0.2 1"/>\n'
        '    <animateTransform additive="sum" attributeName="transform" type="translate" values="-80 -80;-80 -80;-80 -80" keyTimes="0;0.55;1" dur="0.9s" fill="freeze"/>\n'
        '  </g>\n'
        '</svg>\n'
    )


def patch_webui_icons_ts(src_root: Path):
    """Replace <g id="chrome-product"> paths in WebUI cr-iconset TypeScript files."""
    d24 = build_svg_d(scale=1.0)
    d20 = build_svg_d(scale=20.0 / 24.0)
    d16 = build_svg_d(scale=16.0 / 24.0)
    d960 = build_svg_d(scale=960.0 / 24.0, tx=0.0, ty=-960.0)

    def write_if_changed(path: Path, new_text: str):
        if path.read_text() != new_text:
            path.write_text(new_text)

    # 1. chrome/browser/resources/settings/icons.html.ts (2 occurrences, both size=20)
    p = src_root / "chrome/browser/resources/settings/icons.html.ts"
    txt = p.read_text()
    new_txt, n = re.subn(
        r'<g id="chrome-product"><path d="[^"]*"></path></g>',
        f'<g id="chrome-product"><path d="{d20}"></path></g>',
        txt,
    )
    assert n == 2, f"Expected 2 chrome-product icons in settings/icons.html.ts, got {n}"
    write_if_changed(p, new_txt)

    # 2. ui/webui/resources/cr_elements/icons.html.ts (one 24x24, one viewBox="0 -960 960 960")
    p = src_root / "ui/webui/resources/cr_elements/icons.html.ts"
    txt = p.read_text()
    new_txt, n1 = re.subn(
        r'(<g id="chrome-product">\s*<path d=")[^"]*(")',
        rf'\g<1>{d24}\g<2>',
        txt,
    )
    new_txt, n2 = re.subn(
        r'(<g id="chrome-product" viewBox="0 -960 960 960">\s*<path d=")[^"]*(")',
        rf'\g<1>{d960}\g<2>',
        new_txt,
    )
    assert n1 == 1 and n2 == 1, f"Expected 1+1 chrome-product icons in cr_elements/icons.html.ts, got {n1}+{n2}"
    write_if_changed(p, new_txt)

    # 3. chrome/browser/resources/webui_browser/icons.html.ts (2 occurrences, viewBox="0 0 16 16")
    p = src_root / "chrome/browser/resources/webui_browser/icons.html.ts"
    txt = p.read_text()
    new_txt, n = re.subn(
        r'(<g id="chrome-product" viewBox="0 0 16 16">\s*<path d=")[^"]*(")',
        rf'\g<1>{d16}\g<2>',
        txt,
    )
    assert n == 2, f"Expected 2 chrome-product icons in webui_browser/icons.html.ts, got {n}"
    write_if_changed(p, new_txt)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo-root", default=str(Path(__file__).resolve().parent.parent))
    ap.add_argument("--apply-to", help="Chromium src/ directory to install generated icons into")
    ap.add_argument("--showcase-src", help="Original refresh_showcase_illustration_chromium.png to composite onto")
    args = ap.parse_args()

    repo_root = Path(args.repo_root).resolve()
    assets_dir = repo_root / "assets"
    brand_dir = assets_dir / "brand"
    brand_dir.mkdir(parents=True, exist_ok=True)

    icon_source = assets_dir / "icon-source.jpg"
    squircle_png = assets_dir / "ChromiumRTCI-transparent-1024.png"

    showcase_src = args.showcase_src
    if not showcase_src and args.apply_to:
        cand = Path(args.apply_to) / "chrome/browser/resources/intro/images/refresh_showcase_illustration_chromium.png"
        if cand.exists():
            showcase_src = str(cand)
    if not showcase_src:
        showcase_src = str(brand_dir / "refresh_showcase_illustration_chromium.png")

    with tempfile.TemporaryDirectory() as td:
        swift_file = Path(td) / "render.swift"
        swift_file.write_text(SWIFT_RENDERER)
        subprocess.run(
            ["swift", str(swift_file), str(icon_source), str(squircle_png), str(brand_dir), showcase_src],
            check=True,
        )

    # Generate SVGs
    icon_256 = brand_dir / "icon_256.png"
    (brand_dir / "product_logo.svg").write_text(build_product_logo_svg(icon_256))
    (brand_dir / "product_logo_animation.svg").write_text(build_product_logo_animation_svg(icon_256))
    (brand_dir / "chrome_logo_dark.svg").write_text(build_chrome_logo_dark_svg())

    # Generate C++ embedded 192x192 PNG header for chrome://whats-new/
    icon_192_bytes = (brand_dir / "icon_192.png").read_bytes()
    hex_rows = []
    for i in range(0, len(icon_192_bytes), 12):
        chunk = icon_192_bytes[i:i + 12]
        hex_rows.append("  " + ", ".join(f"0x{b:02x}" for b in chunk) + ",")
    whats_new_hdr = (
        "// Auto-generated transparent 192x192 PNG for chrome://whats-new/\n"
        "#ifndef THIRD_PARTY_RTCI_RTCI_WHATS_NEW_ICON_H_\n"
        "#define THIRD_PARTY_RTCI_RTCI_WHATS_NEW_ICON_H_\n\n"
        "#include <stdint.h>\n\n"
        "inline constexpr uint8_t kRtciWhatsNewIconPng[] = {\n"
        + "\n".join(hex_rows)
        + "\n};\n\n"
        "#endif  // THIRD_PARTY_RTCI_RTCI_WHATS_NEW_ICON_H_\n"
    )
    gn_icon_hdr = repo_root / "gn/third_party/rtci/rtci_whats_new_icon.h"
    gn_icon_hdr.write_text(whats_new_hdr)

    # Generate Chromium .icon vector icon files
    (brand_dir / "omnibox_chrome_product.icon").write_text(build_chromium_icon_file(24, multicolor=False))
    (brand_dir / "omnibox_product_chrome_refresh_old.icon").write_text(build_chromium_icon_file(15, multicolor=False))
    (brand_dir / "omnibox_product_old.icon").write_text(build_chromium_icon_file(32, multicolor=False))
    (brand_dir / "chrome_app_chrome_product.icon").write_text(build_chromium_icon_file(16, multicolor=False))
    (brand_dir / "components_product.icon").write_text(build_chromium_icon_file(24, multicolor=False))
    (brand_dir / "components_product_refresh.icon").write_text(build_chromium_icon_file(24, multicolor=True))

    # Also save standalone monochrome 24px preview SVG for inspection
    d24 = build_svg_d(scale=1.0)
    (brand_dir / "monochrome_rings_preview.svg").write_text(
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" width="256" height="256">'
        f'<rect width="24" height="24" fill="#111827"/>'
        f'<path d="{d24}" fill="#ffffff"/>'
        f'</svg>\n'
    )

    print(f"Generated brand assets in {brand_dir}")

    if args.apply_to:
        src = Path(args.apply_to).resolve()
        copies = [
            # Unscaled PNGs & SVGs (chrome/app/theme/chromium)
            (brand_dir / "icon_16.png",  src / "chrome/app/theme/chromium/product_logo_16.png"),
            (brand_dir / "icon_24.png",  src / "chrome/app/theme/chromium/product_logo_24.png"),
            (brand_dir / "icon_48.png",  src / "chrome/app/theme/chromium/product_logo_48.png"),
            (brand_dir / "icon_64.png",  src / "chrome/app/theme/chromium/product_logo_64.png"),
            (brand_dir / "icon_128.png", src / "chrome/app/theme/chromium/product_logo_128.png"),
            (brand_dir / "icon_256.png", src / "chrome/app/theme/chromium/product_logo_256.png"),
            (brand_dir / "product_logo_22_mono.png", src / "chrome/app/theme/chromium/product_logo_22_mono.png"),
            (brand_dir / "product_logo.svg", src / "chrome/app/theme/chromium/product_logo.svg"),
            (brand_dir / "product_logo_animation.svg", src / "chrome/app/theme/chromium/product_logo_animation.svg"),

            # Linux PNGs
            (brand_dir / "icon_24.png",  src / "chrome/app/theme/chromium/linux/product_logo_24.png"),
            (brand_dir / "icon_48.png",  src / "chrome/app/theme/chromium/linux/product_logo_48.png"),
            (brand_dir / "icon_64.png",  src / "chrome/app/theme/chromium/linux/product_logo_64.png"),
            (brand_dir / "icon_128.png", src / "chrome/app/theme/chromium/linux/product_logo_128.png"),
            (brand_dir / "icon_256.png", src / "chrome/app/theme/chromium/linux/product_logo_256.png"),
            (brand_dir / "icon_16.png",  src / "chrome/app/theme/default_100_percent/chromium/linux/product_logo_16.png"),
            (brand_dir / "icon_32.png",  src / "chrome/app/theme/default_100_percent/chromium/linux/product_logo_32.png"),

            # Windows tile PNGs
            (brand_dir / "icon_600.png", src / "chrome/app/theme/chromium/win/tiles/Logo.png"),
            (brand_dir / "icon_176.png", src / "chrome/app/theme/chromium/win/tiles/SmallLogo.png"),

            # Scaled theme PNGs (@1x / @2x) + wordmark_22 + NTP favicon
            (brand_dir / "icon_16.png",          src / "chrome/app/theme/default_100_percent/chromium/product_logo_16.png"),
            (brand_dir / "icon_32.png",          src / "chrome/app/theme/default_100_percent/chromium/product_logo_32.png"),
            (brand_dir / "icon_16.png",          src / "chrome/app/theme/default_100_percent/common/favicon_ntp.png"),
            (brand_dir / "name_22_1x.png",       src / "chrome/app/theme/default_100_percent/chromium/product_logo_name_22.png"),
            (brand_dir / "name_22_white_1x.png", src / "chrome/app/theme/default_100_percent/chromium/product_logo_name_22_white.png"),
            (brand_dir / "icon_32.png",          src / "chrome/app/theme/default_200_percent/chromium/product_logo_16.png"),
            (brand_dir / "icon_64.png",          src / "chrome/app/theme/default_200_percent/chromium/product_logo_32.png"),
            (brand_dir / "icon_32.png",          src / "chrome/app/theme/default_200_percent/common/favicon_ntp.png"),
            (brand_dir / "name_22_2x.png",       src / "chrome/app/theme/default_200_percent/chromium/product_logo_name_22.png"),
            (brand_dir / "name_22_white_2x.png", src / "chrome/app/theme/default_200_percent/chromium/product_logo_name_22_white.png"),

            # components/resources (chrome://version + internal page favicons)
            (brand_dir / "icon_16.png",             src / "components/resources/default_100_percent/chromium/favicon_product.png"),
            (brand_dir / "version_logo_1x.png",     src / "components/resources/default_100_percent/chromium/product_logo.png"),
            (brand_dir / "version_logo_white_1x.png", src / "components/resources/default_100_percent/chromium/product_logo_white.png"),
            (brand_dir / "icon_32.png",             src / "components/resources/default_200_percent/chromium/favicon_product.png"),
            (brand_dir / "version_logo_2x.png",     src / "components/resources/default_200_percent/chromium/product_logo.png"),
            (brand_dir / "version_logo_white_2x.png", src / "components/resources/default_200_percent/chromium/product_logo_white.png"),

            # chrome://intro dock showcase illustration, dark-mode WebUI toolbar logo, & whats-new header
            (brand_dir / "refresh_showcase_illustration_chromium.png",
             src / "chrome/browser/resources/intro/images/refresh_showcase_illustration_chromium.png"),
            (brand_dir / "chrome_logo_dark.svg",
             src / "ui/webui/resources/images/chrome_logo_dark.svg"),
            (gn_icon_hdr,
             src / "third_party/rtci/rtci_whats_new_icon.h"),

            # Vector icons (.icon)
            (brand_dir / "omnibox_chrome_product.icon",             src / "components/omnibox/browser/vector_icons/chrome_product.icon"),
            (brand_dir / "omnibox_product_chrome_refresh_old.icon", src / "components/omnibox/browser/vector_icons/product_chrome_refresh_old.icon"),
            (brand_dir / "omnibox_product_old.icon",                src / "components/omnibox/browser/vector_icons/product_old.icon"),
            (brand_dir / "chrome_app_chrome_product.icon",          src / "chrome/app/vector_icons/chrome_product.icon"),
            (brand_dir / "components_product.icon",                 src / "components/vector_icons/chromium/product.icon"),
            (brand_dir / "components_product_refresh.icon",         src / "components/vector_icons/chromium/product_refresh.icon"),
        ]
        copied = 0
        for src_p, dst_p in copies:
            if not src_p.exists():
                raise FileNotFoundError(f"Missing generated asset: {src_p}")
            dst_p.parent.mkdir(parents=True, exist_ok=True)
            if dst_p.exists() and dst_p.read_bytes() == src_p.read_bytes():
                continue
            shutil.copy2(src_p, dst_p)
            copied += 1

        patch_webui_icons_ts(src)
        print(f"Applied {copied}/{len(copies)} updated icon files + 3 WebUI iconsets to {src}")


if __name__ == "__main__":
    main()
