#!/usr/bin/env python3
"""Q1 and Q2 with different queue level thresholds, as Markdown tables.

Reads the runs of run-thresholds-microbenchmarks.sh
(results/thresholds_<tag>_<scenario>_<cc>_<workload>/<variant>/0) and, as the
reference "t0", the ones of run-microbenchmark-1.sh and run-microbenchmark-3.sh.
All the numbers are of the protected flow (the one with most bytes toward port
22222), except the counters, which are summed over the switches.

    python3 thresholds_table.py --tags t0,c1,c2,c3,c4
"""
import argparse
import glob
import os
import re
import xml.etree.ElementTree as ET

PORT = "22222"
SCENARIOS = {
    "q1": ("Q1, Reno", "microbenchmark_1_TcpLinuxReno_wl3", "TcpLinuxReno_wl3"),
    "q2reno": ("Q2, Reno", "microbenchmark_3_TcpLinuxReno_wl3", "TcpLinuxReno_wl3"),
    "q2vegas": ("Q2, Vegas", "microbenchmark_3_TcpVegas_wl3", "TcpVegas_wl3"),
    "q2udp": ("Q2, UDP", "microbenchmark_3_None_wl3-udp", "None_wl3-udp"),
}
VARIANT_LABELS = {
    "baseline": "Static", "central": "Control Plane", "local_qlr": "HP-QLR",
    "qlr": "QLR", "probe": "QLR-Probe", "feedback": "QLR-FB",
}


def ns(text):
    return float(re.sub(r"[^0-9.e+-]", "", text))


def protected_flow(path):
    root = ET.parse(path).getroot()
    classes = {f.get("flowId"): f for f in root.find("Ipv4FlowClassifier").findall("Flow")}
    best = None
    for f in root.find("FlowStats").findall("Flow"):
        if classes[f.get("flowId")].get("destinationPort") != PORT:
            continue
        rx_bytes = int(f.get("rxBytes"))
        if best is None or rx_bytes > best["rx_bytes"]:
            rx = int(f.get("rxPackets"))
            duration = (ns(f.get("timeLastRxPacket")) - ns(f.get("timeFirstTxPacket"))) / 1e9
            best = {
                "rx_bytes": rx_bytes,
                "throughput": rx_bytes * 8 / duration / 1e6 if duration > 0 else 0.0,
                "delay_ms": ns(f.get("delaySum")) / 1e6 / max(rx, 1),
                "lost": int(f.get("lostPackets")),
            }
    return best


def counters(path):
    totals = {}
    if os.path.isfile(path):
        with open(path) as f:
            for line in f:
                parts = line.split()
                if len(parts) == 4 and parts[2].startswith("cnt_"):
                    totals[parts[2]] = totals.get(parts[2], 0) + int(parts[3])
    return totals


def queue_levels(path):
    """Changes of level of all the queues and, for the queue that stays longest
    above the first level, the seconds it spends there."""
    if not os.path.isfile(path):
        return None
    changes = 0
    longest = 0.0
    with open(path) as f:
        for line in f:
            parts = line.split()
            if line.startswith("#") or len(parts) < 7:
                continue
            changes += int(parts[2])
            longest = max(longest, sum(float(v) for v in parts[4:7]))
    return changes, longest


def retransmissions(run_dir):
    total = 0
    for path in glob.glob(os.path.join(run_dir, "retransmissions", f"*-{PORT}.rtx")):
        with open(path) as f:
            total += sum(1 for _ in f)
    return total


def reordering(run_dir):
    """Protected packets received, reordered, reordered by at least three
    positions (enough for a TCP fast retransmit), and the largest extent and
    lateness in ms of a reordered packet; None for runs without the tracer."""
    path = os.path.join(run_dir, "reordering.txt")
    if not os.path.isfile(path):
        return None
    packets = reordered = dupthresh = extent_max = 0
    late_max = 0.0
    with open(path) as f:
        for line in f:
            parts = line.split()
            if line.startswith("#") or len(parts) < 14:
                continue
            packets += int(parts[6])
            reordered += int(parts[8])
            dupthresh += int(parts[9])
            extent_max = max(extent_max, int(parts[11]))
            late_max = max(late_max, float(parts[13]))
    return {"packets": packets, "reordered": reordered, "dupthresh": dupthresh,
            "extent_max": extent_max, "late_max_ms": late_max}


def goodput(run_dir):
    """Mbit/s delivered in order to the application by the protected source
    with most bytes, from its first to its last byte; None without the tracer."""
    path = os.path.join(run_dir, "goodput.txt")
    if not os.path.isfile(path):
        return None
    best = None
    with open(path) as f:
        for line in f:
            parts = line.split()
            if line.startswith("#") or len(parts) < 5:
                continue
            size, first, last = int(parts[2]), float(parts[3]), float(parts[4])
            if best is None or size > best[0]:
                best = (size, size * 8 / (last - first) / 1e6 if last > first else 0.0)
    return best[1] if best else None


def run_dir(root, tag, scenario, variant):
    _label, reference, suffix = SCENARIOS[scenario]
    name = reference if tag == "t0" else f"thresholds_{tag}_{scenario}_{suffix}"
    return os.path.join(root, name, variant, "0")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--results-root", default="results")
    parser.add_argument("--tags", default="t0", help="settings to compare, comma separated")
    parser.add_argument("--scenarios", default=",".join(SCENARIOS))
    parser.add_argument("--variants", default="central,local_qlr,qlr")
    args = parser.parse_args()

    header = ["Scenario", "System", "Setting", "Throughput [Mbit/s]", "Mean delay [ms]",
              "Goodput [Mbit/s]", "Retransmissions", "Reordered packets",
              "Reordered by 3 or more", "Next hop changes", "Queue level changes",
              "Longest time above level 1 [s]", "QLR messages lost", "Check"]
    print("| " + " | ".join(header) + " |")
    print("|" + "---|" * len(header))
    for scenario in args.scenarios.split(","):
        for variant in args.variants.split(","):
            for tag in args.tags.split(","):
                directory = run_dir(args.results_root, tag, scenario, variant)
                flow_monitor = os.path.join(directory, "flow_monitor.xml")
                if not os.path.isfile(flow_monitor):
                    continue
                flow = protected_flow(flow_monitor)
                cnt = counters(os.path.join(directory, "qlr_counters.txt"))
                levels = queue_levels(os.path.join(directory, "qdepth_levels.txt"))
                reorder = reordering(directory)
                good = goodput(directory)
                sent = cnt.get("cnt_probe_tx", 0) + cnt.get("cnt_fb_tx", 0)
                lost = sent - cnt.get("cnt_probe_rx", 0) - cnt.get("cnt_fb_rx", 0)
                issues = []
                log = os.path.join(directory, "run.log")
                if not os.path.isfile(log) or "Done." not in open(log, errors="replace").read()[-300:]:
                    issues.append("log incomplete")
                if cnt.get("cnt_qlr_drop", 0):
                    issues.append(f"cnt_qlr_drop {cnt['cnt_qlr_drop']}")
                row = [
                    SCENARIOS[scenario][0], VARIANT_LABELS.get(variant, variant), tag,
                    f"{flow['throughput']:.1f}", f"{flow['delay_ms']:.1f}",
                    f"{good:.1f}" if good is not None else "—",
                    retransmissions(directory),
                    (f"{reorder['reordered']} ({reorder['reordered'] / max(reorder['packets'], 1) * 100:.2f}%)"
                     if reorder else "—"),
                    reorder["dupthresh"] if reorder else "—",
                    cnt.get("cnt_path_change", "—"),
                    levels[0] if levels else "—",
                    f"{levels[1]:.2f}" if levels else "—",
                    f"{lost} ({lost / sent * 100:.1f}%)" if sent else "—",
                    ", ".join(issues) or "ok",
                ]
                print("| " + " | ".join(str(c) for c in row) + " |")
    print()


if __name__ == "__main__":
    main()
