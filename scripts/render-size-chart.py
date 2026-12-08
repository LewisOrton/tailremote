#!/usr/bin/env python3
"""Generate dark and light release binary size history SVGs for TailRemote.

Add a new release by appending one tuple to RELEASES below, then run:
    python3 scripts/render-size-chart.py
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Sequence


@dataclass(frozen=True)
class ReleasePoint:
    version: str
    note: str
    macos_bytes: int
    windows_bytes: int

    @property
    def macos_kb(self) -> int:
        return round(self.macos_bytes / 1024)

    @property
    def windows_kb(self) -> int:
        return round(self.windows_bytes / 1024)


# Append one line per release: (version, short note, macOS .dmg bytes, Win setup.exe bytes)
RELEASES: list[ReleasePoint] = [
    ReleasePoint("v1.0.0", "TailRTC", 485_081, 606_176),
    ReleasePoint("v1.0.1", "Binary input", 489_010, 610_792),
    ReleasePoint("v1.0.2", "AI troubleshoot", 502_869, 620_008),
    ReleasePoint("v1.1.0", "OS crypto · <500 KB", 460_808, 496_640),
]

WIDTH = 900
HEIGHT = 284
Y_MAX_KB = 700
CEILING_KB = 500
Y_TICKS = (0, 200, 400, 600, 700)

PLOT_LEFT = 74.0
PLOT_RIGHT = 868.0
PLOT_TOP = 68.0
PLOT_BOTTOM = 232.0

# Reserve left space inside the plot for the 500 KB CEILING pill so it never
# touches any curve, dot, or value label.
X_FIRST = 204.0
X_LAST = 816.0


THEMES = {
    "dark": {
        "aria_suffix": "Dark",
        "id_suffix": "D",
        "bg_start": "#0b0d13",
        "bg_end": "#111622",
        "border": "#ffffff",
        "border_opacity": "0.09",
        "title": "#f4f4f5",
        "subtitle": "#9ca3af",
        "axis_label": "#71717a",
        "grid": "#ffffff",
        "grid_opacity": "0.07",
        "baseline_opacity": "0.18",
        "version_text": "#e4e4e7",
        "version_highlight": "#f8fafc",
        "note_text": "#71717a",
        "note_highlight": "#86efac",
        "mac": "#22c55e",
        "mac_label": "#86efac",
        "mac_fill_top": "0.20",
        "mac_fill_bottom": "0.01",
        "win": "#38bdf8",
        "win_label": "#7dd3fc",
        "win_fill_top": "0.20",
        "win_fill_bottom": "0.01",
        "ceiling_stroke": "#f59e0b",
        "ceiling_opacity": "0.65",
        "ceiling_pill_bg": "#1a1712",
        "ceiling_pill_stroke": "#f59e0b",
        "ceiling_pill_stroke_opacity": "0.45",
        "ceiling_pill_text": "#fbbf24",
        "dot_ring": "#0e121b",
        "label_halo": "#0e121b",
    },
    "light": {
        "aria_suffix": "Light",
        "id_suffix": "L",
        "bg_start": "#f8fafc",
        "bg_end": "#eef2ff",
        "border": "#0f172a",
        "border_opacity": "0.09",
        "title": "#0f172a",
        "subtitle": "#64748b",
        "axis_label": "#64748b",
        "grid": "#0f172a",
        "grid_opacity": "0.08",
        "baseline_opacity": "0.20",
        "version_text": "#1e293b",
        "version_highlight": "#0f172a",
        "note_text": "#64748b",
        "note_highlight": "#15803d",
        "mac": "#16a34a",
        "mac_label": "#15803d",
        "mac_fill_top": "0.18",
        "mac_fill_bottom": "0.01",
        "win": "#0284c7",
        "win_label": "#0369a1",
        "win_fill_top": "0.18",
        "win_fill_bottom": "0.01",
        "ceiling_stroke": "#d97706",
        "ceiling_opacity": "0.65",
        "ceiling_pill_bg": "#fffbeb",
        "ceiling_pill_stroke": "#d97706",
        "ceiling_pill_stroke_opacity": "0.45",
        "ceiling_pill_text": "#b45309",
        "dot_ring": "#f8fafc",
        "label_halo": "#f4f7fd",
    },
}


def y_for_kb(kb: float) -> float:
    return PLOT_BOTTOM - (kb / Y_MAX_KB) * (PLOT_BOTTOM - PLOT_TOP)


def x_positions(count: int) -> list[float]:
    if count <= 1:
        return [(X_FIRST + X_LAST) / 2.0]
    step = (X_LAST - X_FIRST) / (count - 1)
    return [X_FIRST + i * step for i in range(count)]


def monotone_cubic_path(points: Sequence[tuple[float, float]]) -> str:
    """Fritsch-Carlson monotone cubic Hermite spline -> SVG cubic Bezier path."""
    n = len(points)
    if n == 0:
        return ""
    if n == 1:
        x0, y0 = points[0]
        return f"M {x0:.1f} {y0:.1f}"

    xs = [p[0] for p in points]
    ys = [p[1] for p in points]
    dx = [xs[i + 1] - xs[i] for i in range(n - 1)]
    dy = [ys[i + 1] - ys[i] for i in range(n - 1)]
    slopes = [dy[i] / dx[i] for i in range(n - 1)]

    tangents = [0.0] * n
    tangents[0] = slopes[0]
    tangents[-1] = slopes[-1]

    for i in range(1, n - 1):
        if slopes[i - 1] * slopes[i] <= 0.0:
            tangents[i] = 0.0
        else:
            w1 = 2.0 * dx[i] + dx[i - 1]
            w2 = dx[i] + 2.0 * dx[i - 1]
            tangents[i] = (w1 + w2) / (w1 / slopes[i - 1] + w2 / slopes[i])

    # Clamp endpoint tangents so curves never overshoot
    if abs(slopes[0]) > 1e-9:
        if tangents[0] / slopes[0] > 3.0:
            tangents[0] = 3.0 * slopes[0]
    else:
        tangents[0] = 0.0

    if abs(slopes[-1]) > 1e-9:
        if tangents[-1] / slopes[-1] > 3.0:
            tangents[-1] = 3.0 * slopes[-1]
    else:
        tangents[-1] = 0.0

    cmds = [f"M {xs[0]:.1f} {ys[0]:.1f}"]
    for i in range(n - 1):
        h = dx[i]
        c1x = xs[i] + h / 3.0
        c1y = ys[i] + tangents[i] * h / 3.0
        c2x = xs[i + 1] - h / 3.0
        c2y = ys[i + 1] - tangents[i + 1] * h / 3.0
        cmds.append(
            f"C {c1x:.1f} {c1y:.1f}, {c2x:.1f} {c2y:.1f}, {xs[i + 1]:.1f} {ys[i + 1]:.1f}"
        )
    return " ".join(cmds)


def area_path(line_path: str, points: Sequence[tuple[float, float]]) -> str:
    return (
        f"{line_path} "
        f"L {points[-1][0]:.1f} {PLOT_BOTTOM:.1f} "
        f"L {points[0][0]:.1f} {PLOT_BOTTOM:.1f} Z"
    )


def render_svg(theme_name: str, releases: Sequence[ReleasePoint]) -> str:
    t = THEMES[theme_name]
    s = t["id_suffix"]

    xs = x_positions(len(releases))
    win_pts = [(xs[i], y_for_kb(r.windows_kb)) for i, r in enumerate(releases)]
    mac_pts = [(xs[i], y_for_kb(r.macos_kb)) for i, r in enumerate(releases)]

    win_line = monotone_cubic_path(win_pts)
    mac_line = monotone_cubic_path(mac_pts)
    win_area = area_path(win_line, win_pts)
    mac_area = area_path(mac_line, mac_pts)

    ceiling_y = y_for_kb(CEILING_KB)
    pill_x = PLOT_LEFT + 6.0
    pill_w = 104.0
    pill_h = 18.0
    pill_y = ceiling_y - pill_h / 2.0
    ceiling_line_x1 = pill_x + pill_w + 8.0

    lines: list[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {WIDTH} {HEIGHT}" '
        f'width="{WIDTH}" height="{HEIGHT}" role="img" '
        f'aria-label="TailRemote Release Binary Size History ({t["aria_suffix"]})">',
        "  <defs>",
        "    <style>",
        '      .sans { font-family: -apple-system, BlinkMacSystemFont, "SF Pro Display", "Segoe UI", Inter, sans-serif; }',
        '      .mono { font-family: ui-monospace, "SF Mono", Menlo, Consolas, monospace; }',
        "    </style>",
        f'    <linearGradient id="bgS{s}" x1="0%" y1="0%" x2="100%" y2="100%">',
        f'      <stop offset="0%" stop-color="{t["bg_start"]}"/>',
        f'      <stop offset="100%" stop-color="{t["bg_end"]}"/>',
        "    </linearGradient>",
        f'    <linearGradient id="winArea{s}" x1="0" y1="{PLOT_TOP:.1f}" x2="0" y2="{PLOT_BOTTOM:.1f}" gradientUnits="userSpaceOnUse">',
        f'      <stop offset="0%" stop-color="{t["win"]}" stop-opacity="{t["win_fill_top"]}"/>',
        f'      <stop offset="100%" stop-color="{t["win"]}" stop-opacity="{t["win_fill_bottom"]}"/>',
        "    </linearGradient>",
        f'    <linearGradient id="macArea{s}" x1="0" y1="{PLOT_TOP:.1f}" x2="0" y2="{PLOT_BOTTOM:.1f}" gradientUnits="userSpaceOnUse">',
        f'      <stop offset="0%" stop-color="{t["mac"]}" stop-opacity="{t["mac_fill_top"]}"/>',
        f'      <stop offset="100%" stop-color="{t["mac"]}" stop-opacity="{t["mac_fill_bottom"]}"/>',
        "    </linearGradient>",
        "  </defs>",
        "",
        "  <!-- Card container -->",
        f'  <rect x="0" y="0" width="{WIDTH}" height="{HEIGHT}" rx="16" fill="url(#bgS{s})"/>',
        f'  <rect x="0.5" y="0.5" width="{WIDTH - 1}" height="{HEIGHT - 1}" rx="15.5" fill="none" stroke="{t["border"]}" stroke-opacity="{t["border_opacity"]}"/>',
        "",
        "  <!-- Header -->",
        f'  <text x="28" y="31" class="sans" font-size="13.5" font-weight="650" fill="{t["title"]}">Release Binary Size History</text>',
        f'  <text x="28" y="47" class="sans" font-size="9.8" fill="{t["subtitle"]}">Signed installers · honest 0 KB baseline · strict &lt;500 KB ceiling</text>',
        "",
        "  <!-- Legend -->",
        f'  <line x1="654" y1="32" x2="670" y2="32" stroke="{t["mac"]}" stroke-width="2.4" stroke-linecap="round"/>',
        f'  <circle cx="662" cy="32" r="3" fill="{t["mac"]}"/>',
        f'  <text x="676" y="35.5" class="sans" font-size="10.2" font-weight="600" fill="{t["title"]}">macOS .dmg</text>',
        f'  <line x1="764" y1="32" x2="780" y2="32" stroke="{t["win"]}" stroke-width="2.4" stroke-linecap="round"/>',
        f'  <circle cx="772" cy="32" r="3" fill="{t["win"]}"/>',
        f'  <text x="786" y="35.5" class="sans" font-size="10.2" font-weight="600" fill="{t["title"]}">Win setup.exe</text>',
        "",
        "  <!-- Horizontal gridlines and Y-axis ticks -->",
    ]

    for tick in Y_TICKS:
        y = y_for_kb(tick)
        opacity = t["baseline_opacity"] if tick == 0 else t["grid_opacity"]
        lines.append(
            f'  <line x1="{PLOT_LEFT:.1f}" y1="{y:.1f}" x2="{PLOT_RIGHT:.1f}" y2="{y:.1f}" '
            f'stroke="{t["grid"]}" stroke-opacity="{opacity}" stroke-width="1"/>'
        )
        lines.append(
            f'  <text x="{PLOT_LEFT - 10.0:.1f}" y="{y + 3.2:.1f}" text-anchor="end" '
            f'class="mono" font-size="9.2" fill="{t["axis_label"]}">{tick} KB</text>'
        )

    lines.extend(
        [
            "",
            "  <!-- 500 KB ceiling line & pill -->",
            f'  <line x1="{ceiling_line_x1:.1f}" y1="{ceiling_y:.1f}" x2="{PLOT_RIGHT:.1f}" y2="{ceiling_y:.1f}" '
            f'stroke="{t["ceiling_stroke"]}" stroke-opacity="{t["ceiling_opacity"]}" stroke-width="1.3" stroke-dasharray="5 4"/>',
            f'  <rect x="{pill_x:.1f}" y="{pill_y:.1f}" width="{pill_w:.1f}" height="{pill_h:.1f}" rx="9" '
            f'fill="{t["ceiling_pill_bg"]}" stroke="{t["ceiling_pill_stroke"]}" stroke-opacity="{t["ceiling_pill_stroke_opacity"]}"/>',
            f'  <text x="{pill_x + pill_w / 2.0:.1f}" y="{ceiling_y + 3.1:.1f}" text-anchor="middle" '
            f'class="mono" font-size="8.6" font-weight="650" letter-spacing="0.4" fill="{t["ceiling_pill_text"]}">500 KB CEILING</text>',
            "",
            "  <!-- Area fills -->",
            f'  <path d="{win_area}" fill="url(#winArea{s})"/>',
            f'  <path d="{mac_area}" fill="url(#macArea{s})"/>',
            "",
            "  <!-- Series curves -->",
            f'  <path d="{win_line}" fill="none" stroke="{t["win"]}" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>',
            f'  <path d="{mac_line}" fill="none" stroke="{t["mac"]}" stroke-width="2.4" stroke-linecap="round" stroke-linejoin="round"/>',
            "",
            "  <!-- Release points, exact KB labels, and X-axis annotations -->",
        ]
    )

    last_idx = len(releases) - 1
    for i, r in enumerate(releases):
        x = xs[i]
        wy = win_pts[i][1]
        my = mac_pts[i][1]
        is_latest = i == last_idx

        # Subtle vertical drop guide at each release
        lines.append(
            f'  <line x1="{x:.1f}" y1="{PLOT_BOTTOM:.1f}" x2="{x:.1f}" y2="{PLOT_BOTTOM + 4.5:.1f}" '
            f'stroke="{t["grid"]}" stroke-opacity="{t["baseline_opacity"]}" stroke-width="1"/>'
        )

        # Label vertical placement: Windows above its dot, macOS below its dot.
        # Keep the Windows label clear of the 500 KB dashed line if close.
        win_label_y = wy - 10.5
        if abs(win_label_y - ceiling_y) < 9.5:
            win_label_y = ceiling_y - 10.5
        mac_label_y = my + 16.5

        # Windows point + label
        lines.append(
            f'  <circle cx="{x:.1f}" cy="{wy:.1f}" r="4.5" fill="{t["win"]}" stroke="{t["dot_ring"]}" stroke-width="2"/>'
        )
        lines.append(
            f'  <text x="{x:.1f}" y="{win_label_y:.1f}" text-anchor="middle" class="mono" font-size="9.6" font-weight="650" '
            f'fill="{t["win_label"]}" stroke="{t["label_halo"]}" stroke-width="3" paint-order="stroke">{r.windows_kb} KB</text>'
        )

        # macOS point + label
        lines.append(
            f'  <circle cx="{x:.1f}" cy="{my:.1f}" r="4.5" fill="{t["mac"]}" stroke="{t["dot_ring"]}" stroke-width="2"/>'
        )
        lines.append(
            f'  <text x="{x:.1f}" y="{mac_label_y:.1f}" text-anchor="middle" class="mono" font-size="9.6" font-weight="650" '
            f'fill="{t["mac_label"]}" stroke="{t["label_halo"]}" stroke-width="3" paint-order="stroke">{r.macos_kb} KB</text>'
        )

        # X-axis release version and short milestone note
        ver_fill = t["version_highlight"] if is_latest else t["version_text"]
        note_fill = t["note_highlight"] if is_latest else t["note_text"]
        note_weight = ' font-weight="600"' if is_latest else ""
        note_escaped = r.note.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
        lines.append(
            f'  <text x="{x:.1f}" y="250" text-anchor="middle" class="mono" font-size="10.4" font-weight="650" fill="{ver_fill}">{r.version}</text>'
        )
        lines.append(
            f'  <text x="{x:.1f}" y="264.5" text-anchor="middle" class="sans" font-size="9.2"{note_weight} fill="{note_fill}">{note_escaped}</text>'
        )

    lines.append("</svg>")
    return "\n".join(lines) + "\n"


def main() -> None:
    repo_root = Path(__file__).resolve().parent.parent
    assets_dir = repo_root / "docs" / "assets"
    assets_dir.mkdir(parents=True, exist_ok=True)

    for theme in ("dark", "light"):
        out_path = assets_dir / f"size-history-{theme}.svg"
        svg = render_svg(theme, RELEASES)
        out_path.write_text(svg, encoding="utf-8")
        print(f"Wrote {out_path.relative_to(repo_root)} ({len(svg)} bytes)")


if __name__ == "__main__":
    main()
