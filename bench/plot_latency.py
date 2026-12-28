#!/usr/bin/env python3
"""Plot HdrHistogram tail-latency percentile curves from bench_ipc --csv output."""

import argparse
import csv
import math
from pathlib import Path

import matplotlib.pyplot as plt
from matplotlib.ticker import FuncFormatter


def percentile_to_x(p: float) -> float:
    """Map percentile in [0, 99.99] to HdrHistogram log-tail axis: log10(1 / (1 - p/100))."""
    clamped = min(max(p, 0.0), 99.99)
    return math.log10(1.0 / (1.0 - clamped / 100.0))


def format_ns(ns: float) -> str:
    if ns >= 1_000_000:
        return f"{ns / 1_000_000:.2f} ms"
    if ns >= 1_000:
        return f"{ns / 1_000:.2f} us"
    return f"{int(round(ns))} ns"


def format_axis_ns(ns: float, _pos: int) -> str:
    if ns >= 1_000_000:
        val = ns / 1_000_000
        return f"{val:g} ms"
    if ns >= 1_000:
        val = ns / 1_000
        return f"{val:g} us"
    return f"{ns:g} ns"


def load_series(csv_path: Path) -> dict[str, dict]:
    series: dict[str, dict] = {}
    with csv_path.open("r", newline="", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        for row in reader:
            transport = row["transport"]
            p = float(row["percentile"])
            latency_ns = int(row["latency_ns"])
            entry = series.setdefault(
                transport,
                {
                    "points": {},
                    "throughput": int(row["throughput_msg_s"]),
                    "pinned": row["pinned"],
                },
            )
            entry["points"][p] = latency_ns
    return series


def main() -> None:
    parser = argparse.ArgumentParser(description="Plot shm-ipc vs AF_UNIX latency percentile curve.")
    parser.add_argument("csv_path", type=Path, help="Input CSV produced by bench_ipc --csv")
    parser.add_argument("output_png", type=Path, help="Output PNG image path")
    parser.add_argument(
        "--title",
        default="Cross-Process 64B Open-Loop Latency: shm-ipc vs AF_UNIX",
        help="Plot title",
    )
    parser.add_argument("--subtitle", default="", help="Optional hardware/run subtitle")
    args = parser.parse_args()

    series = load_series(args.csv_path)
    if not series:
        raise SystemExit(f"No rows found in {args.csv_path}")

    fig, ax = plt.subplots(figsize=(9.5, 5.4), dpi=200)
    fig.patch.set_facecolor("#ffffff")
    ax.set_facecolor("#ffffff")

    styles = {
        "af_unix": {"label": "AF_UNIX SOCK_STREAM", "color": "#dc2626", "marker": "s"},
        "shm_ipc": {"label": "shm-ipc (double-mapped mmap)", "color": "#0f766e", "marker": "o"},
    }

    pinned_status = "unknown"
    for key in ("af_unix", "shm_ipc"):
        if key not in series:
            continue
        data = series[key]
        pinned_status = data["pinned"]
        pts = sorted((p, v) for p, v in data["points"].items() if p < 100.0)
        xs = [percentile_to_x(p) for p, _ in pts]
        ys = [max(v, 1) for _, v in pts]
        st = styles[key]
        ax.plot(
            xs,
            ys,
            label=st["label"],
            color=st["color"],
            marker=st["marker"],
            linewidth=2.2,
            markersize=5.5,
        )

        for target_p in (50.0, 99.0, 99.9):
            if target_p in data["points"]:
                val = data["points"][target_p]
                x_pos = percentile_to_x(target_p)
                other_key = "shm_ipc" if key == "af_unix" else "af_unix"
                other_val = series.get(other_key, {}).get("points", {}).get(target_p, 0)
                place_above = val >= other_val
                dx_pts = 0
                dy_pts = 11 if place_above else -16
                if target_p == 99.9:
                    dx_pts = -18 if place_above else 14
                    dy_pts = 12 if place_above else -18
                ax.annotate(
                    f"p{target_p:g}: {format_ns(val)}",
                    xy=(x_pos, max(val, 1)),
                    xytext=(dx_pts, dy_pts),
                    textcoords="offset points",
                    fontsize=8.5,
                    fontweight="bold",
                    color=st["color"],
                    ha="center",
                    bbox={"boxstyle": "round,pad=0.18", "fc": "#ffffff", "ec": "none", "alpha": 0.88},
                )

    tick_percentiles = [0.0, 50.0, 90.0, 99.0, 99.9, 99.99]
    tick_labels = ["min", "p50", "p90", "p99", "p99.9", "p99.99"]
    ax.set_xticks([percentile_to_x(p) for p in tick_percentiles])
    ax.set_xticklabels(tick_labels, fontsize=10)
    ax.set_xlim(-0.08, percentile_to_x(99.99) + 0.25)

    ax.set_yscale("log")
    all_ys = [max(v, 1) for d in series.values() for p, v in d["points"].items() if p < 100.0]
    if all_ys:
        ax.set_ylim(min(all_ys) * 0.55, max(all_ys) * 2.4)
    ax.yaxis.set_major_formatter(FuncFormatter(format_axis_ns))
    ax.set_xlabel("Latency Percentile (HdrHistogram log-tail scale)", fontsize=10.5, labelpad=8)
    ax.set_ylabel("One-Way Latency (log scale)", fontsize=10.5, labelpad=8)
    ax.grid(True, which="major", linestyle="-", alpha=0.35, color="#94a3b8")
    ax.grid(True, which="minor", linestyle=":", alpha=0.20, color="#cbd5e1")
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)

    subtitle = args.subtitle or f"Open-loop 64B payloads | core pinning: {pinned_status}"
    fig.suptitle(args.title, fontsize=12.5, fontweight="bold", y=0.97)
    ax.set_title(subtitle, fontsize=9.8, fontweight="normal", color="#475569", pad=10)
    ax.legend(frameon=True, facecolor="#f8fafc", edgecolor="#cbd5e1", fontsize=9.5, loc="upper left")

    args.output_png.parent.mkdir(parents=True, exist_ok=True)
    fig.tight_layout(rect=[0.0, 0.0, 1.0, 0.93])
    fig.savefig(args.output_png, dpi=200)
    print(f"Saved chart to {args.output_png}")


if __name__ == "__main__":
    main()
