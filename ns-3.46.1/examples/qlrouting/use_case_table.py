#!/usr/bin/env python3
"""Numbers behind the use case figure (plot_use_case.py), as Markdown tables.

For each topology: deadline-miss rate of the protected packets per system and
SLO (same computation as paper_plot.plot_deadline_miss_bar_all_experiments:
one rate per workload, then mean and std across workloads), the comparison
workload by workload of one system against the others, the undelivered
packets, the changes of next hop and of queue level, the QLR messages from
qlr_counters.txt and the checks on every run.

Reads results/<topology>_<cc>_use_case_*/<system>/0, where run-use-case.sh
writes them. Run it in the container (paper_plot needs matplotlib):

    python3 use_case_table.py --topologies abilene --profiles burst-3 \\
        --seeds 1234,1312,7262 --protected 5,50

--systems picks the results subdirectories to compare and their labels, e.g.
"baseline=Static,qlr=QLR,qlr_c1=QLR 5/20/80 ms" (default: the systems of
plot_use_case.py that have results).
"""
import argparse
import os
import re
import xml.etree.ElementTree as ET

import numpy as np

import paper_plot
from plot_use_case import SYSTEMS

PORT = 22222
QLR_MESSAGE_BYTES = 33  # size of a probe or of a feedback on a link
COUNTERS = (
    "cnt_probe_tx", "cnt_probe_rx", "cnt_probe_suppressed",
    "cnt_fb_tx", "cnt_fb_rx", "cnt_fb_suppressed", "cnt_fb_tx_cong", "cnt_qlr_drop",
)
ERROR_PATTERN = re.compile(r"assert|abort|segmentation|terminate called|Traceback|error:", re.IGNORECASE)
EXPERIMENT_PATTERN = re.compile(r"_use_case_(?P<profile>[^_]+)_seed(?P<seed>\d+)_prot(?P<prot>\d+)_")


def csv_list(value):
    return [v for v in value.split(",") if v]


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--topologies", type=csv_list, default=["abilene", "atlanta", "pdh"])
    parser.add_argument("--results-root", default="results")
    parser.add_argument("--profiles", type=csv_list, default=[], help="e.g. burst-3 (default: all)")
    parser.add_argument("--seeds", type=csv_list, default=[], help="default: all")
    parser.add_argument("--protected", type=csv_list, default=[], help="protected flow counts (default: all)")
    parser.add_argument("--link-selection", default="selwaypoint-random")
    parser.add_argument("--slo", type=lambda v: [int(x) for x in csv_list(v)], default=[10, 20, 50, 150])
    parser.add_argument("--systems", default="",
                        help="results subdirectories and labels, as dir=Label,dir=Label")
    parser.add_argument("--reference", default="qlr", help="system compared with the others")
    parser.add_argument("--tie", type=float, default=0.1,
                        help="two miss rates closer than this many percentage points are a tie")
    parser.add_argument("--duration", type=float, default=2.5,
                        help="seconds over which the QLR messages are sent (END minus the 0.5 s start)")
    return parser.parse_args()


def find_experiments(args, topology):
    """Experiments of the topology that pass the filters and whose workload has
    congestion events, as plot_deadline_miss_bar_all_experiments selects them."""
    workload_dir = os.path.join("resources", topology, "workloads")
    selected = []
    for experiment in sorted(os.listdir(args.results_root)):
        match = EXPERIMENT_PATTERN.search(experiment)
        if not experiment.startswith(f"{topology}_") or not match or "bg10" in experiment:
            continue
        if args.link_selection not in experiment:
            continue
        if args.profiles and match["profile"] not in args.profiles:
            continue
        if args.seeds and match["seed"] not in args.seeds:
            continue
        if args.protected and match["prot"] not in args.protected:
            continue
        workload_csv = paper_plot._experiment_workload_csv_path(experiment, workload_dir)
        if not os.path.isfile(workload_csv):
            print(f"WARNING: {experiment} skipped, workload {workload_csv} not found")
            continue
        events = paper_plot._count_congestion_events_in_workload(workload_csv)
        if not events:
            continue
        selected.append({
            "name": experiment,
            "tag": f"seed {match['seed']}, p = {match['prot']}, {match['profile']}",
            "prot": int(match["prot"]),
            "events": events,
        })
    return selected


def protected_flow_stats(flow_monitor):
    """Packets and bytes of the protected data flows (destination port PORT)."""
    root = ET.parse(flow_monitor).getroot()
    protected = {
        f.get("flowId")
        for f in root.find("Ipv4FlowClassifier").findall("Flow")
        if f.get("destinationPort") == str(PORT)
    }
    stats = {"flows": 0, "flows_without_rx": 0, "tx_packets": 0, "rx_packets": 0, "tx_bytes": 0}
    for f in root.find("FlowStats").findall("Flow"):
        if f.get("flowId") not in protected:
            continue
        stats["flows"] += 1
        stats["flows_without_rx"] += int(f.get("rxPackets")) == 0
        stats["tx_packets"] += int(f.get("txPackets"))
        stats["rx_packets"] += int(f.get("rxPackets"))
        stats["tx_bytes"] += int(f.get("txBytes"))
    return stats


def read_counters(path):
    """Totals of the P4 counters, and the QLR messages sent on the busiest port."""
    totals = {}
    per_port = {}
    if not os.path.isfile(path):
        return None
    with open(path) as f:
        for line in f:
            parts = line.split()
            if len(parts) != 4 or not parts[2].startswith("cnt_"):
                continue
            switch, port, name, value = parts[0], parts[1], parts[2], int(parts[3])
            totals[name] = totals.get(name, 0) + value
            if name in ("cnt_probe_tx", "cnt_fb_tx"):
                per_port[(switch, port)] = per_port.get((switch, port), 0) + value
    totals["max_port_tx"] = max(per_port.values()) if per_port else 0
    return totals


def read_queue_levels(path):
    """Changes of level of all the queues, and port-seconds above the first level."""
    if not os.path.isfile(path):
        return None
    changes = 0
    congested = 0.0
    with open(path) as f:
        for line in f:
            parts = line.split()
            if line.startswith("#") or len(parts) < 7:
                continue
            changes += int(parts[2])
            congested += sum(float(v) for v in parts[4:7])
    return {"changes": changes, "congested_s": congested}


def load_run(run_dir, slos):
    """Everything the tables need from one run, or None if it has no results."""
    flow_monitor = os.path.join(run_dir, "flow_monitor.xml")
    if not os.path.isfile(flow_monitor):
        return None
    run = {"issues": []}
    delays = paper_plot._extract_delays(flow_monitor, PORT)
    if delays:
        delays = np.array(delays)
        run["miss"] = {slo: float((delays > slo).mean() * 100.0) for slo in slos}
    else:
        run["miss"] = None
        run["issues"].append("no delay samples of the protected flows")
    run["flows"] = protected_flow_stats(flow_monitor)
    if run["flows"]["flows_without_rx"]:
        run["issues"].append(f"{run['flows']['flows_without_rx']} protected flows received nothing")
    run["levels"] = read_queue_levels(os.path.join(run_dir, "qdepth_levels.txt"))
    run["counters"] = read_counters(os.path.join(run_dir, "qlr_counters.txt"))
    if run["counters"] and run["counters"].get("cnt_qlr_drop", 0):
        run["issues"].append(f"cnt_qlr_drop = {run['counters']['cnt_qlr_drop']}")
    log = os.path.join(run_dir, "run.log")
    if os.path.isfile(log):
        with open(log, errors="replace") as f:
            text = f.read()
        if "Done." not in text[-300:]:
            run["issues"].append("run.log does not end with Done.")
        errors = [line.strip()[:100] for line in text.splitlines() if ERROR_PATTERN.search(line)]
        if errors:
            run["issues"].append(f"{len(errors)} error lines in run.log, first: {errors[0]}")
    else:
        run["issues"].append("no run.log")
    return run


def table(header, rows):
    print("| " + " | ".join(header) + " |")
    print("|" + "---|" * len(header))
    for row in rows:
        print("| " + " | ".join(str(c) for c in row) + " |")
    print()


def report(args, topology):
    experiments = find_experiments(args, topology)
    print(f"## {topology}: {len(experiments)} workloads\n")
    if not experiments:
        print("No results found.\n")
        return
    if args.systems:
        systems = [tuple(item.split("=", 1)) for item in args.systems.split(",")]
    else:
        systems = [(sub, label) for enabled, label, _c, _s, _h, sub in SYSTEMS if enabled]
    labels = dict(systems)
    runs = {}  # (experiment name, system) -> run
    for experiment in experiments:
        for sub, _label in systems:
            run = load_run(os.path.join(args.results_root, experiment["name"], sub, "0"), args.slo)
            if run is not None:
                runs[(experiment["name"], sub)] = run
    present = [sub for sub, _ in systems if any((e["name"], sub) in runs for e in experiments)]

    def miss(experiment, sub, slo):
        run = runs.get((experiment["name"], sub))
        return run["miss"][slo] if run and run["miss"] else None

    # 1. mean and std across workloads, as in the figure
    print(f"### Deadline-miss rate of the protected packets [%], mean ± std over the workloads\n")
    rows = []
    for sub in present:
        row = [labels[sub]]
        count = 0
        for slo in args.slo:
            values = [v for v in (miss(e, sub, slo) for e in experiments) if v is not None]
            count = len(values)
            row.append(f"{np.mean(values):.1f} ± {np.std(values):.1f}" if values else "—")
        rows.append(row + [count])
    table(["System"] + [f"SLO {slo} ms" for slo in args.slo] + ["Workloads"], rows)

    # 2. the reference system against each other one, workload by workload
    if args.reference in present:
        print(f"### {labels[args.reference]} against each system, workload by workload: "
              f"wins / ties / losses (tie: less than {args.tie} points apart)\n")
        rows = []
        for sub in present:
            if sub == args.reference:
                continue
            row = [labels[sub]]
            for slo in args.slo:
                wins = ties = losses = 0
                diffs = []
                for experiment in experiments:
                    ref, other = miss(experiment, args.reference, slo), miss(experiment, sub, slo)
                    if ref is None or other is None:
                        continue
                    diffs.append(ref - other)
                    if abs(ref - other) < args.tie:
                        ties += 1
                    elif ref < other:
                        wins += 1
                    else:
                        losses += 1
                row.append(f"{wins} / {ties} / {losses} ({np.mean(diffs):+.1f})" if diffs else "—")
            rows.append(row)
        table(["Against"] + [f"SLO {slo} ms (mean difference)" for slo in args.slo], rows)

    # 3. every workload
    for slo in args.slo:
        print(f"### Deadline-miss rate [%] per workload, SLO {slo} ms\n")
        rows = []
        for experiment in experiments:
            row = [experiment["tag"]]
            for sub in present:
                value = miss(experiment, sub, slo)
                row.append("—" if value is None else f"{value:.2f}")
            rows.append(row)
        table(["Workload"] + [labels[sub] for sub in present], rows)

    # 3b. what the miss rate does not show
    print("### Undelivered packets, next hop changes and queue levels per run, mean over the workloads\n")
    rows = []
    for sub in present:
        group = [runs[(e["name"], sub)] for e in experiments if (e["name"], sub) in runs]
        undelivered = [(r["flows"]["tx_packets"] - r["flows"]["rx_packets"]) / r["flows"]["tx_packets"] * 100
                       for r in group if r["flows"]["tx_packets"]]
        adjusted = []
        for slo in (args.slo[0], args.slo[-1]):
            values = []
            for r in group:
                if r["miss"] is None or not r["flows"]["tx_packets"]:
                    continue
                tx, rx = r["flows"]["tx_packets"], r["flows"]["rx_packets"]
                values.append((r["miss"][slo] / 100 * rx + tx - rx) / tx * 100)
            adjusted.append(f"{np.mean(values):.1f}" if values else "—")
        changes = [r["counters"]["cnt_path_change"] for r in group
                   if r["counters"] and "cnt_path_change" in r["counters"]]
        levels = [r["levels"] for r in group if r["levels"]]
        rows.append([
            labels[sub], len(group),
            f"{np.mean(undelivered):.2f}%" if undelivered else "—",
            adjusted[0], adjusted[1],
            f"{np.mean(changes):.0f}" if changes else "—",
            f"{np.mean([l['changes'] for l in levels]):.0f}" if levels else "—",
            f"{np.mean([l['congested_s'] for l in levels]):.2f}" if levels else "—",
        ])
    table(["System", "Runs", "Protected packets sent and not delivered",
           f"Late or undelivered / sent [%], SLO {args.slo[0]} ms",
           f"Late or undelivered / sent [%], SLO {args.slo[-1]} ms",
           "Next hop changes", "Queue level changes", "Port-seconds above level 1"], rows)

    # 4. QLR messages, averaged over the workloads with the same number of protected flows
    print("### QLR messages per run, mean over the workloads with the same protected flows\n")
    rows = []
    for prot in sorted({e["prot"] for e in experiments}):
        for sub in present:
            group = [runs[(e["name"], sub)] for e in experiments
                     if e["prot"] == prot and (e["name"], sub) in runs and runs[(e["name"], sub)]["counters"]]
            if not group or not any(r["counters"].get("cnt_probe_tx", 0) + r["counters"].get("cnt_fb_tx", 0) for r in group):
                continue

            def mean(name):
                return np.mean([r["counters"].get(name, 0) for r in group])

            has_cong = any("cnt_fb_tx_cong" in r["counters"] for r in group)
            sent = mean("cnt_probe_tx") + mean("cnt_fb_tx")
            lost = sent - mean("cnt_probe_rx") - mean("cnt_fb_rx")
            data_packets = np.mean([r["flows"]["tx_packets"] for r in group])
            data_bytes = np.mean([r["flows"]["tx_bytes"] for r in group])
            max_port = max(r["counters"]["max_port_tx"] for r in group)
            rows.append([
                prot, labels[sub], len(group),
                f"{mean('cnt_probe_tx'):.0f}", f"{mean('cnt_fb_tx'):.0f}",
                f"{mean('cnt_probe_suppressed'):.0f}",
                f"{mean('cnt_fb_tx_cong'):.0f}" if has_cong else "—",
                f"{lost:.0f} ({lost / sent * 100:.1f}%)",
                f"{mean('cnt_fb_tx') / data_packets:.2f}",
                f"{mean('cnt_fb_tx') * QLR_MESSAGE_BYTES / data_bytes * 100:.0f}%",
                f"{sent * QLR_MESSAGE_BYTES / data_bytes * 100:.0f}%",
                f"{max_port * QLR_MESSAGE_BYTES * 8 / args.duration / 1000:.0f}",
            ])
    table(["Protected flows", "System", "Runs", "Probes sent", "Feedbacks sent", "Probes suppressed",
           "Feedbacks into a congested port", "Messages lost (sent − received)",
           "Feedbacks per protected data packet", "Feedback bytes / protected data bytes",
           "QLR bytes / protected data bytes",
           "Busiest port [kbit/s]"], rows)

    # 5. checks
    print("### Checks\n")
    problems = []
    for experiment in experiments:
        for sub in present:
            run = runs.get((experiment["name"], sub))
            if run is None:
                problems.append(f"- {experiment['tag']}, {labels[sub]}: no flow_monitor.xml")
            else:
                problems.extend(f"- {experiment['tag']}, {labels[sub]}: {issue}" for issue in run["issues"])
    flows = sorted({runs[key]["flows"]["flows"] for key in runs})
    print(f"{len(runs)} runs read ({len(experiments)} workloads, {len(present)} systems); "
          f"protected flows per run: {', '.join(str(f) for f in flows)}.")
    print("\n".join(problems) if problems else "No problem found: every run.log ends with Done. and has no error "
          "line, cnt_qlr_drop is 0, every protected flow received packets.")
    print()


def main():
    args = parse_args()
    for topology in args.topologies:
        report(args, topology)


if __name__ == "__main__":
    main()
