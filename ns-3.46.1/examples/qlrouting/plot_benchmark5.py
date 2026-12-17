import os
import xml.etree.ElementTree as ET

import matplotlib.pyplot as plt

import paper_plot
import plot_topology

EDGES = "0,1;1,2;0,3;3,4;2,4"
DAGS = "0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3"
HOSTS = "1,1,1,1,1"

# One run of QLR per learning rate alpha = 2^-shift, in the results directory
# alpha<shift>: label of the rate and color, lighter to darker as alpha decreases
ALPHA_RUNS = [
    ("alpha0", "1", "#84b9f3"),
    ("alpha1", "1/2", "#519ced"),
    ("alpha2", "1/4", "#257de0"),
    ("alpha3", "1/8", "#1b64be"),
    ("alpha4", "1/16", "#0e3d7e"),
]
ALPHA_SCHEMES = [("baseline", "Static", "red", "-.")] + [
    (run, rf"$\alpha$ = {rate}", color, "-") for run, rate, color in ALPHA_RUNS
]

# The receiver counts as stalled between two packets of the protected flow that
# are farther apart than this: several times the gap of an undisturbed flow,
# which stays below 0.25 ms at 100 Mbps
STALL_MS = 1


def protected_flow_stats(scheme_dir, dst_port=22222):
    """Completion time in seconds and total stalled time in milliseconds of the
    protected flow of a run, or None when the run is missing."""
    flow_monitor = os.path.join(scheme_dir, "flow_monitor.xml")
    if not os.path.exists(flow_monitor):
        return None
    root = ET.parse(flow_monitor).getroot()
    classified = {
        flow.get("flowId"): flow
        for flow in root.find("Ipv4FlowClassifier").findall("Flow")
        if flow.get("destinationPort") == str(dst_port)
    }
    stats = max(
        (flow for flow in root.find("FlowStats").findall("Flow") if flow.get("flowId") in classified),
        key=lambda flow: int(flow.get("rxBytes")),
        default=None,
    )
    if stats is None:
        return None
    flow = classified[stats.get("flowId")]
    completion_s = (
        paper_plot._parse_time_to_ns(stats.get("timeLastRxPacket"))
        - paper_plot._parse_time_to_ns(stats.get("timeFirstTxPacket"))
    ) * 1e-9

    # Host of node N has address 10.0.N+1.1 and its tracer writes host<N+1>.ipg,
    # one line per received packet: time_s ipg_ms srcIp:srcPort
    receiver = "host" + flow.get("destinationAddress").split(".")[2]
    stalled_ms = 0.0
    ipg_path = os.path.join(scheme_dir, "ipg", f"{receiver}.ipg")
    if os.path.exists(ipg_path):
        with open(ipg_path) as ipg_file:
            for line in ipg_file:
                parts = line.split()
                if len(parts) < 3 or parts[2].split(":")[0] != flow.get("sourceAddress"):
                    continue
                gap_ms = float(parts[1])
                if gap_ms > STALL_MS:
                    stalled_ms += gap_ms
    return completion_s, stalled_ms


def plot_alpha_summary_figure(base_path, figure_name):
    """Completion time and stalled time of the protected flow for each learning
    rate, one panel per metric."""
    rates, colors, completion, stalled = [], [], [], []
    for run, rate, color in ALPHA_RUNS:
        stats = protected_flow_stats(os.path.join(base_path, run, "0"))
        if stats is None:
            continue
        rates.append(rate)
        colors.append(color)
        completion.append(stats[0])
        stalled.append(stats[1])
    if not rates:
        return

    fig, axes = plt.subplots(1, 2, figsize=(6.5, 2.5))
    panels = [
        (completion, "Completion Time [s]", "{:.2f}"),
        (stalled, "Stalled Time [ms]", "{:.0f}"),
    ]
    for ax, (values, ylabel, fmt) in zip(axes, panels):
        bars = ax.bar(rates, values, color=colors, width=0.6)
        ax.bar_label(bars, labels=[fmt.format(value) for value in values], padding=2, fontsize=10)
        ax.set_xlabel(r"Learning Rate $\alpha$", fontsize=12)
        ax.set_ylabel(ylabel, fontsize=12)
        ax.tick_params(axis="both", which="major", labelsize=12)
        ax.grid(axis="y", linestyle="--", linewidth=0.5)
        ax.set_axisbelow(True)
        ax.set_ylim(0, max(values) * 1.15)
    fig.subplots_adjust(wspace=0.45)

    plt.savefig(
        os.path.join(paper_plot.figures_path, f"{figure_name}.pdf"),
        format="pdf",
        bbox_inches="tight",
    )
    plt.close(fig)


def main():
    results_path = "results"
    paper_plot.figures_path = os.path.join("benchmark_figures", "benchmark5")
    os.makedirs(paper_plot.figures_path, exist_ok=True)

    workloads = [
        ("wl1", [(1.5 + 0.35 * burst, 1.6 + 0.35 * burst) for burst in range(6)]),
    ]

    for congestion_control in ["TcpLinuxReno"]:
        for wl, congestions in workloads:
            base_path = os.path.join(results_path, f"microbenchmark_5_{congestion_control}_{wl}")

            plot_topology.generate_topology_figures(
                EDGES, DAGS, HOSTS,
                output_dir=os.path.join(paper_plot.figures_path, "topology"),
                workload_file=os.path.join("resources", "microbenchmark_5", "workloads", f"{wl}.csv"),
            )

            schemes, flow_info = paper_plot.benchmark_schemes(base_path, table=ALPHA_SCHEMES)

            plot_alpha_summary_figure(
                base_path,
                f"microbenchmark-5-alpha-summary-{congestion_control}-{wl}",
            )

            paper_plot.plot_throughput_delay_ipg_figure(
                base_path,
                f"microbenchmark-5-throughput-delay-ipg-{congestion_control}-{wl}",
                flow_info,
                congestion_points=congestions,
                schemes=schemes,
                delay_xlim=(0, 600),
                delay_ylim=(0.93, 1.001),
                ipg_xlim=(0.03, 1000),
                ipg_ylim=(0.993, 1.0003),
                time_xlim=(1, 6),
                time_xticks=(1, 2, 3, 4, 5, 6),
            )

            paper_plot.plot_delay_cdf_figure(
                base_path,
                flow_info,
                f"microbenchmark-5-delay-cdf-{congestion_control}-{wl}",
            )

            paper_plot.plot_ipg_cdf_per_experiment(
                base_path,
                flow_info,
                f"microbenchmark-5-ipg-cdf-{congestion_control}-{wl}",
                ylim=(0.993, 1.0003),
                xlim=(0.03, 1000),
            )


if __name__ == "__main__":
    main()
