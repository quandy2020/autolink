#!/usr/bin/env python3
"""Turns the benchmark JSON files into the autolink-vs-ROS 2 PNG charts.

  python3 plot_results.py --data docs/autolink_vs_ros/data --out docs/autolink_vs_ros

Every number is the median over the repetitions found in --data
(<label>_<mode>_r<rep>.json).  Labels: autolink, ros2, ros2_ipc.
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

COLORS = {"autolink": "#1f77b4", "ros2": "#ff7f0e", "ros2_ipc": "#2ca02c"}
NAMES = {
    "autolink": "autolink",
    "ros2": "ROS 2 Humble (Fast DDS)",
    "ros2_ipc": "ROS 2 + rclcpp intra-process",
}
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
        return [l for l in ("autolink", "ros2", "ros2_ipc") if (l, mode) in self.runs]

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
    fig, axes = plt.subplots(1, 2, figsize=(13, 4.6))
    for ax, mode in zip(axes, MODES):
        p50 = by_size(d, mode, "pubsub_latency", lambda e: e["oneway"]["p50_us"], sizes)
        p99 = by_size(d, mode, "pubsub_latency", lambda e: e["oneway"]["p99_us"], sizes)
        grouped_bars(ax, [SIZE_LABEL[s] for s in sizes], p50, "one-way latency (us, lower is better)",
                     log=True, fmt="{:.1f}", errs=p99)
        ax.set_title("Pub/Sub latency, %s (p50 bar, p99 tick)" % MODE_TITLE[mode])
        ax.legend(fontsize=7)
    fig.suptitle("Pub/Sub: ping-pong latency (RTT/2), reliable QoS, depth 1000", y=1.02)
    footer(fig, d)
    save(fig, out, "1_pubsub_latency.png")


def plot_pubsub_throughput(d, out):
    sizes = [1024, 65536, 1048576]
    fig, axes = plt.subplots(2, 3, figsize=(16, 8))
    for row, mode in enumerate(MODES):
        cols = [
            ("msgs_per_s", "messages / s (higher is better)", True, "{:.0f}"),
            ("mb_per_s", "MiB / s (higher is better)", True, "{:.0f}"),
            ("delivery_pct", "delivered % of burst", False, "{:.1f}"),
        ]
        for col, (key, yl, log, fmt) in enumerate(cols):
            ax = axes[row][col]
            ser = by_size(d, mode, "pubsub_throughput", lambda e, k=key: e[k], sizes)
            grouped_bars(ax, [SIZE_LABEL[s] for s in sizes], ser, yl, log=log, fmt=fmt)
            ax.set_title("%s - %s" % (MODE_TITLE[mode], key))
            if key == "delivery_pct":
                ax.set_ylim(0, 125)
            if row == 0 and col == 0:
                ax.legend(fontsize=7)
    fig.suptitle("Pub/Sub throughput: unthrottled burst, receiver-side counting", y=1.0)
    footer(fig, d)
    save(fig, out, "2_pubsub_throughput.png")


def plot_service(d, out):
    sizes = [16, 1024, 65536, 1048576]
    fig, axes = plt.subplots(2, 2, figsize=(14, 9))
    for col, mode in enumerate(MODES):
        ax = axes[0][col]
        p50 = by_size(d, mode, "service_latency", lambda e: e["rtt"]["p50_us"], sizes)
        p99 = by_size(d, mode, "service_latency", lambda e: e["rtt"]["p99_us"], sizes)
        grouped_bars(ax, [SIZE_LABEL[s] for s in sizes], p50, "round-trip (us, lower is better)",
                     log=True, fmt="{:.0f}", errs=p99)
        ax.set_title("Service RTT, %s (p50 bar, p99 tick)" % MODE_TITLE[mode])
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
            for c, y in zip(clients, ys):
                if y is not None:
                    ax.annotate("%.0f" % y, (c, y), textcoords="offset points", xytext=(0, 5),
                                ha="center", fontsize=7)
        ax.set_xscale("log", base=2)
        ax.set_xticks(clients)
        ax.set_xticklabels([str(c) for c in clients])
        ax.set_xlabel("concurrent clients (one node each)")
        ax.set_ylabel("requests / s (higher is better)")
        ax.set_title("Service throughput (16 B payload), %s" % MODE_TITLE[mode])
        ax.grid(alpha=0.3)
        ax.margins(y=0.2)
    fig.suptitle("Service / Client", y=1.0)
    footer(fig, d)
    save(fig, out, "3_service.png")


def plot_action(d, out):
    fig, axes = plt.subplots(2, 4, figsize=(20, 9))
    for row, mode in enumerate(MODES):
        labels = d.labels(mode)
        # accept / total
        ax = axes[row][0]
        ser = {}
        for l in labels:
            ser[l] = [d.med(l, mode, lambda r: r["action_latency"]["accept"]["p50_us"]),
                      d.med(l, mode, lambda r: r["action_latency"]["total"]["p50_us"])]
        grouped_bars(ax, ["goal accepted", "goal -> result"], ser, "p50 (us, lower is better)",
                     fmt="{:.0f}")
        ax.set_title("Action latency, %s" % MODE_TITLE[mode])
        if row == 0:
            ax.legend(fontsize=7)
        # deferred / cancel
        ax = axes[row][1]
        ser = {}
        for l in labels:
            ser[l] = [
                d.med(l, mode, lambda r: r["action_deferred"]["completion_to_result"]["p50_us"]),
                d.med(l, mode, lambda r: r["action_cancel"]["cancel_ack"]["p50_us"]),
                d.med(l, mode, lambda r: r["action_cancel"]["cancel_to_canceled"]["p50_us"]),
            ]
        grouped_bars(ax, ["finish -> result\n(20 ms job)", "cancel\nack", "cancel ->\nCANCELED"],
                     ser, "p50 (us, lower is better)", fmt="{:.0f}")
        ax.set_title("Deferred result / cancel, %s" % MODE_TITLE[mode])
        # feedback
        ax = axes[row][2]
        ser = {l: [d.med(l, mode, lambda r: r["action_feedback"]["latency"]["p50_us"])] for l in labels}
        grouped_bars(ax, ["feedback latency p50"], ser, "us (lower is better)", fmt="{:.0f}")
        n = max(1, len(labels))
        width = 0.8 / n
        for i, l in enumerate(labels):
            dl = d.med(l, mode, lambda r: r["action_feedback"]["delivery_pct"])
            if dl is not None:
                ax.text(-0.4 + width * (i + 0.5), 0, "%.0f%%\ndelivered" % dl, ha="center",
                        va="bottom", fontsize=7, color="white", fontweight="bold")
        ax.set_title("Feedback burst (200 msgs), %s" % MODE_TITLE[mode])
        # throughput
        ax = axes[row][3]
        clients = [1, 2, 4, 8]
        for l in labels:
            ys = [d.med(l, mode, lambda r, c=c: next(e for e in r["action_throughput"]
                                                    if e["clients"] == c)["goals_per_s"])
                  for c in clients]
            ax.plot(clients, [np.nan if y is None else y for y in ys], "o-",
                    color=COLORS[l], label=NAMES[l])
            for c, y in zip(clients, ys):
                if y is not None:
                    ax.annotate("%.0f" % y, (c, y), textcoords="offset points", xytext=(0, 5),
                                ha="center", fontsize=7)
        ax.set_xscale("log", base=2)
        ax.set_xticks(clients)
        ax.set_xticklabels([str(c) for c in clients])
        ax.set_xlabel("concurrent clients")
        ax.set_ylabel("goals / s (higher is better)")
        ax.set_title("Action throughput, %s" % MODE_TITLE[mode])
        ax.grid(alpha=0.3)
        ax.margins(y=0.2)
    fig.suptitle("Action (autolink action vs rclcpp_action)", y=1.0)
    footer(fig, d)
    save(fig, out, "4_action.png")


def plot_misc(d, out):
    fig, axes = plt.subplots(1, 4, figsize=(20, 4.8))
    # parameters
    ax = axes[0]
    ser = {}
    for l in d.labels("xproc"):
        ser[l] = [d.med(l, "xproc", lambda r: r["param_latency"]["set"]["p50_us"]),
                  d.med(l, "xproc", lambda r: r["param_latency"]["get"]["p50_us"])]
    grouped_bars(ax, ["set", "get"], ser, "p50 round-trip (us, lower is better)", fmt="{:.0f}")
    ax.set_title("Parameters (two processes)")
    ax.legend(fontsize=7)
    # cold start
    ax = axes[1]
    ser = {}
    for mode in MODES:
        pass
    ser = {l: [d.med(l, m, lambda r: r["coldstart"]["median_ms"]) for m in MODES]
           for l in ("autolink", "ros2", "ros2_ipc")
           if any(d.reps(l, m) for m in MODES)}
    grouped_bars(ax, [MODE_TITLE[m] for m in MODES], ser,
                 "first successful call (ms, lower is better)", log=True, fmt="{:.1f}")
    ax.set_title("Cold start: new node + client -> first reply")
    # serialization
    ax = axes[2]
    sizes = [64, 1024, 65536, 1048576]
    for l in d.labels("inproc"):
        ys = [d.med(l, "inproc", lambda r, s=s: next(e for e in r["serialization"]
                                                    if e["size"] == s)["ns_per_op"]) for s in sizes]
        ax.plot(range(len(sizes)), [np.nan if y is None else y for y in ys], "o-",
                color=COLORS[l], label=NAMES[l])
    ax.set_xticks(range(len(sizes)))
    ax.set_xticklabels([SIZE_LABEL[s] for s in sizes])
    ax.set_yscale("log")
    ax.set_ylabel("serialize + deserialize (ns/op, lower is better)")
    ax.set_title("Serialization (protobuf vs CDR)")
    ax.grid(alpha=0.3)
    ax.legend(fontsize=7)
    # memory
    ax = axes[3]
    keys = [("inproc", "driver"), ("xproc", "driver"), ("xproc", "responder")]
    labs = ["same process", "client proc\n(two procs)", "server proc\n(two procs)"]
    ser = {}
    for l in ("autolink", "ros2", "ros2_ipc"):
        vals = [d.med(l, m, lambda r, k=k: r["rss_kb"][k + "_peak"] / 1024.0) for m, k in keys]
        if any(v is not None for v in vals):
            ser[l] = vals
    grouped_bars(ax, labs, ser, "peak RSS after the whole run (MiB)", fmt="{:.0f}")
    ax.set_title("Memory (includes shared-memory mappings)")
    fig.suptitle("Parameters, cold start, serialization, memory", y=1.03)
    footer(fig, d)
    save(fig, out, "5_params_coldstart_serialization_memory.png")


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
    fig, axes = plt.subplots(1, 2, figsize=(15, 7), sharey=True)
    for ax, mode in zip(axes, MODES):
        names, vals, cols = [], [], []
        for title, fn, higher in metrics:
            a = d.med("autolink", mode, fn)
            b = d.med("ros2", mode, fn)
            if a is None or b is None or a <= 0 or b <= 0:
                continue
            ratio = (a / b) if higher else (b / a)  # >1 means autolink better
            names.append(title)
            vals.append(ratio)
            cols.append(COLORS["autolink"] if ratio >= 1 else COLORS["ros2"])
        y = np.arange(len(names))
        ax.barh(y, vals, color=cols)
        ax.set_xscale("log")
        ax.axvline(1.0, color="black", lw=1)
        ax.set_yticks(y)
        ax.set_yticklabels(names, fontsize=8)
        if not ax.yaxis_inverted():
            ax.invert_yaxis()
        for yy, v in zip(y, vals):
            ax.text(v, yy, " %.2fx" % v, va="center", fontsize=7)
        ax.set_title("%s" % MODE_TITLE[mode])
        ax.set_xlabel("advantage factor (log):  <- ROS 2 better | autolink better ->")
        ax.grid(axis="x", alpha=0.3)
    fig.suptitle("autolink vs ROS 2 Humble (rmw_fastrtps_cpp): relative result per metric", y=1.0)
    footer(fig, d)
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


if __name__ == "__main__":
    main()
