#!/usr/bin/env python3
"""Turns the benchmark JSON files into the autolink-vs-ROS 2 PNG charts.

  python3 plot_results.py --data docs/autolink_vs_ros/data --out docs/autolink_vs_ros

Every number is the median over the repetitions found in --data
(<label>_<mode>_r<rep>.json).  Plotted labels: autolink, fastrtps, cyclone.
Intra-process files (fastrtps_ipc_*, cyclone_ipc_*) are kept and not drawn.
"""
import argparse
import glob
import json
import os
import re
import statistics
from collections import defaultdict

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

plt.rcParams.update({
    "axes.spines.top": False,
    "axes.spines.right": False,
    "axes.titlesize": 11,
    "axes.labelsize": 9,
    "xtick.labelsize": 8,
    "ytick.labelsize": 8,
    "legend.frameon": False,
    "figure.facecolor": "white",
    "savefig.facecolor": "white",
})

PAGE_W = 10.4

COLORS = {
    "autolink": "#1f77b4",
    "fastrtps": "#ff7f0e",
    "cyclone": "#9467bd",
}
NAMES = {
    "autolink": "autolink",
    "fastrtps": "Fast DDS",
    "cyclone": "Cyclone DDS",
}
PLOT_LABELS = ("autolink", "fastrtps", "cyclone")
MODES = ["inproc", "xproc"]
MODE_TITLE = {"inproc": "same process", "xproc": "two processes"}
SIZE_LABEL = {16: "16 B", 64: "64 B", 1024: "1 KiB", 65536: "64 KiB", 1048576: "1 MiB"}


class Data:
    def __init__(self, folder):
        self.runs = defaultdict(list)  # (label, mode) -> [json]
        for path in sorted(glob.glob(os.path.join(folder, "*.json"))):
            m = re.match(r"(.+)_(inproc|xproc)_r\d+\.json$", os.path.basename(path))
            if not m:
                continue
            try:
                with open(path) as f:
                    self.runs[(m.group(1), m.group(2))].append(json.load(f))
            except (OSError, ValueError):
                pass

    def labels(self, mode):
        return [l for l in PLOT_LABELS if (l, mode) in self.runs]

    def reps(self, label, mode):
        return len(self.runs.get((label, mode), []))

    def med(self, label, mode, fn):
        """Median of fn(run) over the repetitions; None when unavailable."""
        vals = []
        for run in self.runs.get((label, mode), []):
            try:
                v = fn(run)
            except (KeyError, IndexError, TypeError, ZeroDivisionError):
                continue
            if v is not None and v >= 0:
                vals.append(v)
        return statistics.median(vals) if vals else None


def save(fig, out, name):
    path = os.path.join(out, name)
    fig.savefig(path, dpi=140, bbox_inches="tight", facecolor="white")
    plt.close(fig)
    print("wrote", path)


def footer(fig, d):
    parts = []
    for mode in MODES:
        for l in d.labels(mode):
            parts.append("%s/%s x%d" % (l, mode, d.reps(l, mode)))
    fig.text(0.01, -0.01, "median of repetitions: " + ", ".join(parts), fontsize=7, color="gray")


def lines(ax, xs, series, ylabel, logy=False, fmt=None):
    """series: {label: [value per x]}. Ordered x; missing values are gaps."""
    finite = []
    for label, vals in series.items():
        y = [np.nan if v is None else v for v in vals]
        finite.extend(v for v in y if not np.isnan(v))
        ax.plot(xs, y, "o-", color=COLORS[label], label=NAMES[label],
                linewidth=1.6, markersize=5)
        if fmt:
            for x, v in zip(xs, y):
                if not np.isnan(v):
                    ax.annotate(fmt.format(v), (x, v), textcoords="offset points",
                                xytext=(0, 4), ha="center", fontsize=6.5)
    ax.set_ylabel(ylabel)
    ax.grid(alpha=0.3)
    if not finite:
        return
    if logy:
        ax.set_yscale("log")
        ax.margins(y=0.12)
        return
    lo, hi = min(finite), max(finite)
    pad = (hi - lo) * 0.22 if hi > lo else max(hi, 1) * 0.22
    ax.set_ylim(0 if lo >= 0 else lo - pad, hi + pad)


def latency_lines(ax, sizes, p50, p99, ylabel):
    """Solid p50, dashed p99. One legend entry per backend."""
    x = np.arange(len(sizes))
    for label, vals in p50.items():
        y = [np.nan if v is None else v for v in vals]
        ax.plot(x, y, "o-", color=COLORS[label], label=NAMES[label],
                linewidth=1.6, markersize=5)
        tail = p99.get(label)
        if tail:
            ax.plot(x, [np.nan if v is None else v for v in tail], "o--",
                    color=COLORS[label], linewidth=1.0, markersize=3.5, alpha=0.85)
    ax.set_xticks(x)
    ax.set_xticklabels([SIZE_LABEL[s] for s in sizes])
    ax.set_xlabel("payload")
    ax.set_ylabel(ylabel)
    ax.set_yscale("log")
    ax.grid(alpha=0.3)
    ax.margins(y=0.15)


def size_lines(ax, sizes, series, ylabel, logy=False, xlabel=True):
    x = np.arange(len(sizes))
    lines(ax, x, series, ylabel, logy=logy)
    ax.set_xticks(x)
    ax.set_xticklabels([SIZE_LABEL[s] for s in sizes])
    if xlabel:
        ax.set_xlabel("payload")


def grouped_bars(ax, cats, series, ylabel, log=False, fmt="{:.0f}", errs=None):
    """series: {label: [value per cat]}; errs: {label: [upper value per cat]}."""
    n = max(1, len(series))
    width = 0.8 / n
    x = np.arange(len(cats))
    for i, (label, vals) in enumerate(series.items()):
        v = [np.nan if y is None else y for y in vals]
        pos = x - 0.4 + width * (i + 0.5)
        ax.bar(pos, v, width, label=NAMES[label], color=COLORS[label])
        if errs and label in errs:
            e = [np.nan if y is None else y for y in errs[label]]
            ax.scatter(pos, e, marker="_", s=120, color="black", zorder=3,
                       label="p99" if i == 0 else None)
        for px, y in zip(pos, v):
            if not np.isnan(y):
                ax.text(px, y, fmt.format(y), ha="center", va="bottom", fontsize=6.5)
    ax.set_xticks(x)
    ax.set_xticklabels(cats)
    ax.set_ylabel(ylabel)
    if log:
        ax.set_yscale("log")
    ax.grid(axis="y", alpha=0.3)
    ax.margins(y=0.18)


def by_size(d, mode, section, get, sizes):
    """{label: [value for each size]} from a list section."""
    out = {}
    for l in d.labels(mode):
        out[l] = [
            d.med(l, mode, lambda r, s=s: get(next(e for e in r[section] if e["size"] == s)))
            for s in sizes
        ]
    return out


# ---------------------------------------------------------------------------
def plot_pubsub_latency(d, out):
    sizes = [16, 1024, 65536, 1048576]
    fig, axes = plt.subplots(1, 2, figsize=(PAGE_W, 3.7), layout="constrained")
    for ax, mode in zip(axes, MODES):
        p50 = by_size(d, mode, "pubsub_latency", lambda e: e["oneway"]["p50_us"], sizes)
        p99 = by_size(d, mode, "pubsub_latency", lambda e: e["oneway"]["p99_us"], sizes)
        latency_lines(ax, sizes, p50, p99, "µs")
        ax.set_title(MODE_TITLE[mode])
        ax.legend(fontsize=7)
    fig.suptitle("Pub/Sub latency, RTT/2. Solid p50, dashed p99.")
    save(fig, out, "1_pubsub_latency.png")


def plot_pubsub_throughput(d, out):
    sizes = [1024, 65536, 1048576]
    fig, axes = plt.subplots(2, 3, figsize=(PAGE_W, 5.8), layout="constrained")
    specs = [
        ("msgs_per_s", "messages / s", True),
        ("mb_per_s", "MiB / s", True),
        ("delivery_pct", "delivery (%)", False),
    ]
    for row, mode in enumerate(MODES):
        for col, (key, yl, log) in enumerate(specs):
            ax = axes[row][col]
            ser = by_size(d, mode, "pubsub_throughput", lambda e, k=key: e[k], sizes)
            size_lines(ax, sizes, ser, MODE_TITLE[mode] if col == 0 else "",
                       logy=log, xlabel=(row == 1))
            if row == 0:
                ax.set_title(yl)
            if key == "delivery_pct":
                ax.set_ylim(0, 110)
            if row == 0 and col == 1:
                ax.legend(fontsize=8, loc="upper left")
    fig.suptitle("Pub/Sub throughput, unthrottled burst")
    save(fig, out, "2_pubsub_throughput.png")


def plot_service(d, out):
    sizes = [16, 1024, 65536, 1048576]
    fig, axes = plt.subplots(2, 2, figsize=(PAGE_W, 6.6), layout="constrained")
    for col, mode in enumerate(MODES):
        ax = axes[0][col]
        p50 = by_size(d, mode, "service_latency", lambda e: e["rtt"]["p50_us"], sizes)
        p99 = by_size(d, mode, "service_latency", lambda e: e["rtt"]["p99_us"], sizes)
        latency_lines(ax, sizes, p50, p99, "RTT (µs)")
        ax.set_title(MODE_TITLE[mode])
        if col == 0:
            ax.legend(fontsize=7)
        ax = axes[1][col]
        clients = [1, 4, 16]
        for l in d.labels(mode):
            ys = [d.med(l, mode, lambda r, c=c: next(e for e in r["service_throughput"]
                                                    if e["clients"] == c)["req_per_s"])
                  for c in clients]
            ax.plot(clients, [np.nan if y is None else y for y in ys], "o-",
                    color=COLORS[l], label=NAMES[l])
        ax.set_xscale("log", base=2)
        ax.set_xticks(clients)
        ax.set_xticklabels([str(c) for c in clients])
        ax.set_xlabel("clients")
        ax.set_ylabel("requests / s")
        ax.set_title("throughput, 16 B, %s" % MODE_TITLE[mode])
        ax.grid(alpha=0.3)
        ax.set_ylim(bottom=0)
    fig.suptitle("Service. Top: RTT, solid p50 / dashed p99. Bottom: throughput.")
    save(fig, out, "3_service.png")


def plot_action(d, out):
    fig, axes = plt.subplots(4, 2, figsize=(PAGE_W, 10.2), layout="constrained")
    for col, mode in enumerate(MODES):
        labels = d.labels(mode)
        # accept / total
        ax = axes[0][col]
        ser = {}
        for l in labels:
            ser[l] = [d.med(l, mode, lambda r: r["action_latency"]["accept"]["p50_us"]),
                      d.med(l, mode, lambda r: r["action_latency"]["total"]["p50_us"])]
        grouped_bars(ax, ["accepted", "result"], ser, "p50 (µs)", fmt="{:.0f}")
        ax.set_title("latency, %s" % MODE_TITLE[mode])
        if col == 0:
            ax.legend(fontsize=7)
        ax = axes[1][col]
        ser = {}
        for l in labels:
            ser[l] = [
                d.med(l, mode, lambda r: r["action_deferred"]["completion_to_result"]["p50_us"]),
                d.med(l, mode, lambda r: r["action_cancel"]["cancel_ack"]["p50_us"]),
                d.med(l, mode, lambda r: r["action_cancel"]["cancel_to_canceled"]["p50_us"]),
            ]
        grouped_bars(ax, ["finish→result", "cancel ack", "canceled"], ser,
                     "p50 (µs)", fmt="{:.0f}")
        ax.set_title("deferred / cancel, %s" % MODE_TITLE[mode])
        ax = axes[2][col]
        ser = {l: [d.med(l, mode, lambda r: r["action_feedback"]["latency"]["p50_us"])] for l in labels}
        grouped_bars(ax, ["latency"], ser, "µs", fmt="{:.0f}")
        ax.set_title("feedback, 200 msgs, %s" % MODE_TITLE[mode])
        ax = axes[3][col]
        clients = [1, 2, 4, 8]
        for l in labels:
            ys = [d.med(l, mode, lambda r, c=c: next(e for e in r["action_throughput"]
                                                    if e["clients"] == c)["goals_per_s"])
                  for c in clients]
            ax.plot(clients, [np.nan if y is None else y for y in ys], "o-",
                    color=COLORS[l], label=NAMES[l])
        ax.set_xscale("log", base=2)
        ax.set_xticks(clients)
        ax.set_xticklabels([str(c) for c in clients])
        ax.set_xlabel("concurrent clients")
        ax.set_ylabel("goals / s")
        ax.set_title("throughput, %s" % MODE_TITLE[mode])
        ax.grid(alpha=0.3)
        ax.set_ylim(bottom=0)
    fig.suptitle("Action")
    save(fig, out, "4_action.png")


def plot_misc(d, out):
    fig, axes = plt.subplots(2, 2, figsize=(PAGE_W, 6.4), layout="constrained")
    ax = axes[0][0]
    ser = {}
    for l in d.labels("xproc"):
        ser[l] = [d.med(l, "xproc", lambda r: r["param_latency"]["set"]["p50_us"]),
                  d.med(l, "xproc", lambda r: r["param_latency"]["get"]["p50_us"])]
    grouped_bars(ax, ["set", "get"], ser, "p50 RTT (µs)", fmt="{:.0f}")
    ax.set_title("Parameters, two processes")
    ax.legend(fontsize=7)
    ax = axes[0][1]
    ser = {l: [d.med(l, m, lambda r: r["coldstart"]["median_ms"]) for m in MODES]
           for l in PLOT_LABELS
           if any(d.reps(l, m) for m in MODES)}
    grouped_bars(ax, [MODE_TITLE[m] for m in MODES], ser,
                 "first reply (ms)", log=True, fmt="{:.1f}")
    ax.set_title("Cold start")
    ax = axes[1][0]
    sizes = [64, 1024, 65536, 1048576]
    for l in d.labels("inproc"):
        ys = [d.med(l, "inproc", lambda r, s=s: next(e for e in r["serialization"]
                                                    if e["size"] == s)["ns_per_op"]) for s in sizes]
        ax.plot(range(len(sizes)), [np.nan if y is None else y for y in ys], "o-",
                color=COLORS[l], label=NAMES[l])
    ax.set_xticks(range(len(sizes)))
    ax.set_xticklabels([SIZE_LABEL[s] for s in sizes])
    ax.set_yscale("log")
    ax.set_ylabel("ns / op")
    ax.set_xlabel("payload")
    ax.set_title("Serialization")
    ax.grid(alpha=0.3)
    ax.legend(fontsize=7)
    ax = axes[1][1]
    keys = [("inproc", "driver"), ("xproc", "driver"), ("xproc", "responder")]
    labs = ["same process", "client", "server"]
    ser = {}
    for l in PLOT_LABELS:
        vals = [d.med(l, m, lambda r, k=k: r["rss_kb"][k + "_peak"] / 1024.0) for m, k in keys]
        if any(v is not None for v in vals):
            ser[l] = vals
    grouped_bars(ax, labs, ser, "peak RSS (MiB)", fmt="{:.0f}")
    ax.set_title("Memory")
    fig.suptitle("Parameters, cold start, serialization, memory")
    save(fig, out, "5_params_coldstart_serialization_memory.png")


ZC_ROW = re.compile(
    r"^(\d+ (?:B|KiB|MiB))\s*\|\s*([\d.]+) /\s*[\d.]+ /\s*[\d.]+ us"
    r"\s*\|\s*([\d.]+) /\s*[\d.]+ /\s*[\d.]+ us"
)


def load_zero_copy(folder):
    """Parses data/zero_copy_r<rep>.txt (zero_copy_bench stdout).

    Returns {size_label: {"pb": [p50 per rep], "zc": [p50 per rep]}} in
    payload order.  Values are one-way p50 latencies in µs.
    """
    rows = {}
    for path in sorted(glob.glob(os.path.join(folder, "zero_copy_r*.txt"))):
        with open(path) as f:
            for line in f:
                m = ZC_ROW.match(line.strip())
                if not m:
                    continue
                row = rows.setdefault(m.group(1), {"pb": [], "zc": []})
                row["pb"].append(float(m.group(2)))
                row["zc"].append(float(m.group(3)))
    return rows


def plot_zero_copy(data_folder, out):
    """Cross-process one-way p50 latency: protobuf SHM vs Loan/Publish/Take.

    Solid line = median over reps; shaded band = min..max over reps.
    """
    rows = load_zero_copy(data_folder)
    if not rows:
        raise SystemExit("no zero_copy_r*.txt in " + data_folder)
    labels = list(rows)
    x = np.arange(len(labels))
    series = {
        "protobuf SHM": ("pb", "#ff7f0e"),
        "Loan / Publish / Take": ("zc", "#1f77b4"),
    }
    fig, ax = plt.subplots(figsize=(PAGE_W, 4.4), layout="constrained")
    for name, (key, color) in series.items():
        reps = [rows[lab][key] for lab in labels]
        med = [statistics.median(r) for r in reps]
        lo = [min(r) for r in reps]
        hi = [max(r) for r in reps]
        ax.fill_between(x, lo, hi, color=color, alpha=0.2, linewidth=0)
        ax.plot(x, med, "o-", color=color, label=name, linewidth=1.6, markersize=5)
    ax.set_xticks(x)
    ax.set_xticklabels(labels)
    ax.set_xlabel("payload")
    ax.set_ylabel("one-way latency p50 (µs, log)")
    ax.set_yscale("log")
    ax.set_title("Cross-process zero-copy vs protobuf SHM (median of 3 runs)")
    ax.grid(alpha=0.3)
    ax.legend(fontsize=8)
    ax.margins(y=0.15)
    save(fig, out, "6_zero_copy.png")


def plot_summary(d, out):
    """Ratio chart: ROS 2 value / autolink value  (>1 -> autolink better)."""
    def lat(section, key, size=None):
        def f(r):
            e = r[section]
            if size is not None:
                e = next(x for x in e if x["size"] == size)
            for k in key:
                e = e[k]
            return e
        return f

    def thr(section, field, size=None, clients=None):
        def f(r):
            e = r[section]
            if size is not None:
                e = next(x for x in e if x["size"] == size)
            if clients is not None:
                e = next(x for x in e if x["clients"] == clients)
            return e[field]
        return f

    # (title, fn, higher_is_better)
    metrics = [
        ("pub/sub latency 16 B", lat("pubsub_latency", ["oneway", "p50_us"], 16), False),
        ("pub/sub latency 64 KiB", lat("pubsub_latency", ["oneway", "p50_us"], 65536), False),
        ("pub/sub latency 1 MiB", lat("pubsub_latency", ["oneway", "p50_us"], 1048576), False),
        ("pub/sub throughput 1 KiB", thr("pubsub_throughput", "msgs_per_s", 1024), True),
        ("pub/sub throughput 1 MiB", thr("pubsub_throughput", "mb_per_s", 1048576), True),
        ("service RTT 16 B", lat("service_latency", ["rtt", "p50_us"], 16), False),
        ("service RTT 1 MiB", lat("service_latency", ["rtt", "p50_us"], 1048576), False),
        ("service throughput 1 client", thr("service_throughput", "req_per_s", None, 1), True),
        ("service throughput 4 clients", thr("service_throughput", "req_per_s", None, 4), True),
        ("action goal->result", lat("action_latency", ["total", "p50_us"]), False),
        ("action cancel ack", lat("action_cancel", ["cancel_ack", "p50_us"]), False),
        ("action throughput 1 client", thr("action_throughput", "goals_per_s", None, 1), True),
        ("action throughput 4 clients", thr("action_throughput", "goals_per_s", None, 4), True),
        ("parameter set", lat("param_latency", ["set", "p50_us"]), False),
        ("cold start", lambda r: r["coldstart"]["median_ms"], False),
    ]
    baselines = ("fastrtps", "cyclone")
    fig, axes = plt.subplots(1, 2, figsize=(PAGE_W, 6.8), sharey=True, layout="constrained")
    nbase = len(baselines)
    height = 0.8 / nbase
    for ax, mode in zip(axes, MODES):
        names = []
        ratios = {b: [] for b in baselines}
        for title, fn, higher in metrics:
            a = d.med("autolink", mode, fn)
            row = []
            ok = a is not None and a > 0
            for b in baselines:
                other = d.med(b, mode, fn)
                if not ok or other is None or other <= 0:
                    row.append(None)
                else:
                    row.append((a / other) if higher else (other / a))
            if all(v is None for v in row):
                continue
            names.append(title)
            for b, value in zip(baselines, row):
                ratios[b].append(value)
        y = np.arange(len(names))
        finite = []
        for i, b in enumerate(baselines):
            vals = [np.nan if v is None else v for v in ratios[b]]
            pos = y - 0.4 + height * (i + 0.5)
            ax.barh(pos, vals, height, color=COLORS[b], label=NAMES[b])
            for py, v in zip(pos, vals):
                if not np.isnan(v):
                    finite.append(v)
                    ax.text(v, py, " %.1fx" % v, va="center", fontsize=6)
        ax.set_yticks(y)
        ax.set_yticklabels(names, fontsize=8)
        ax.invert_yaxis()
        ax.set_xscale("log")
        if finite:
            ax.set_xlim(0.8, max(finite) * 3.5)
        ax.axvline(1.0, color="black", lw=1)
        ax.set_xlabel("autolink speedup (log), 1× = parity")
        ax.set_title(MODE_TITLE[mode])
        ax.grid(axis="x", alpha=0.3)
        if mode == "inproc":
            ax.legend(fontsize=7, loc="lower right")
    fig.suptitle("autolink versus Fast DDS and Cyclone DDS")
    save(fig, out, "0_summary.png")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--data", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    d = Data(args.data)
    if not d.runs:
        raise SystemExit("no JSON files in " + args.data)
    os.makedirs(args.out, exist_ok=True)
    plot_summary(d, args.out)
    plot_pubsub_latency(d, args.out)
    plot_pubsub_throughput(d, args.out)
    plot_service(d, args.out)
    plot_action(d, args.out)
    plot_misc(d, args.out)
    plot_zero_copy(args.data, args.out)


if __name__ == "__main__":
    main()
