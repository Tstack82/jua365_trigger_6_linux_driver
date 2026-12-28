#!/usr/bin/env python3
"""Generate docs/benchmark-chart.svg from the figures in BENCHMARK.md.

Pure standard library; run from anywhere:
    python3 scripts/make_benchmark_chart.py
"""
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs" / "benchmark-chart.svg"

# Two-output averages from BENCHMARK.md (keep in sync when benchmarks change).
FPS = [("Initial 50be22e", 16.6), ("Current", 49.4), ("DisplayLink 6000", 36.2)]
LAT = [("Initial 50be22e", 159.3), ("Current", 31.0), ("DisplayLink 6000", 45.0)]
COLORS = ["#8a949b", "#2d7a4d", "#0a7584"]


def panel(title, rows, maxval, unit, x, y, w):
    parts = [
        f'<g transform="translate({x},{y})">',
        f'<text x="0" y="0" class="title">{title}</text>',
    ]
    bar_h = 30
    gap = 14
    label_w = 150
    plot_w = w - label_w - 80
    for i, (label, value) in enumerate(rows):
        yy = 22 + i * (bar_h + gap)
        bw = 0 if maxval == 0 else plot_w * value / maxval
        parts += [
            f'<text x="{label_w - 10}" y="{yy + bar_h * 0.68}" class="label" text-anchor="end">{label}</text>',
            f'<rect x="{label_w}" y="{yy}" width="{plot_w}" height="{bar_h}" rx="4" class="track"/>',
            f'<rect x="{label_w}" y="{yy}" width="{bw:.1f}" height="{bar_h}" rx="4" fill="{COLORS[i]}"/>',
            f'<text x="{label_w + bw + 8:.1f}" y="{yy + bar_h * 0.68}" class="value">{value:g} {unit}</text>',
        ]
    parts.append("</g>")
    return "\n".join(parts)


def main():
    width, height = 920, 360
    svg = f"""<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}" role="img" aria-label="JUA365 benchmark comparison">
  <style>
    .bg {{ fill: #ffffff; }}
    .title {{ font: 600 16px -apple-system, "Segoe UI", sans-serif; fill: #101619; }}
    .label {{ font: 13px ui-monospace, monospace; fill: #5b6770; }}
    .value {{ font: 13px ui-monospace, monospace; fill: #101619; }}
    .track {{ fill: #eef2f4; }}
    .sub {{ font: 12px -apple-system, "Segoe UI", sans-serif; fill: #5b6770; }}
  </style>
  <rect class="bg" width="{width}" height="{height}"/>
  <text x="30" y="34" class="title">J5Create JUA365 vs DisplayLink 6000 — 1080p full-surface benchmark (two-output average)</text>
  <text x="30" y="54" class="sub">Software compositor/DRM/USB measurements, same laptop and monitors; see BENCHMARK.md for method and limits.</text>
  {panel("Presented FPS", FPS, 55.0, "fps", 20, 82, 430)}
  {panel("Sustained commit → present", LAT, 175.0, "ms", 470, 82, 440)}
</svg>
"""
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(svg)
    print(f"wrote {OUT}")


if __name__ == "__main__":
    main()
