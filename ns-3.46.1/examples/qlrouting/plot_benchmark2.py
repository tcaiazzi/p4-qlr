import os

import matplotlib.pyplot as plt

import paper_plot

# Results directory of each probe period and the period in milliseconds, from
# the most to the least frequent probes
PROBE_PERIODS = [("wl100", "5.12"), ("wl10", "51.2"), ("wl2", "256"), ("wl1", "512")]

# Marker of each scheme in the summary, so the lines differ by more than color
SUMMARY_MARKERS = {"qlr": "o", "probe": "s"}


def qlr_messages_sent(scheme_dir):
    """Probes plus feedbacks sent by all the switches of a run, from the
    counters file (one line per switch, port and counter)."""
    total = 0
    with open(os.path.join(scheme_dir, "qlr_counters.txt")) as counters_file:
        for line in counters_file:
            parts = line.split()
            if len(parts) == 4 and parts[2] in ("cnt_probe_tx", "cnt_fb_tx"):
                total += int(parts[3])
    return total


def plot_probe_period_summary_figure(results_path, figure_name, dst_port=22222):
    """How the protected flow and the signalling load change with the probe
    period: one panel per metric, one line per update scheme, the static
    baseline as a reference line."""
    def scheme_dir(wl, experiment_type):
        return os.path.join(results_path, f"microbenchmark_2_TcpLinuxReno_{wl}", experiment_type, "0")

    def throughput(wl, experiment_type):
        return paper_plot._extract_avg_throughput_mbps(
            os.path.join(scheme_dir(wl, experiment_type), "flow_monitor.xml"), dst_port
        )

    def max_delay(wl, experiment_type):
        return max(
            paper_plot._extract_delays(os.path.join(scheme_dir(wl, experiment_type), "flow_monitor.xml"), dst_port)
        )

    periods = [(wl, period) for wl, period in PROBE_PERIODS if os.path.isdir(scheme_dir(wl, "qlr"))]
    if not periods:
        return
    x = range(len(periods))
    styles = {
        experiment_type: (label, color)
        for experiment_type, label, color, _linestyle in paper_plot.BENCHMARK_SCHEMES
    }

    fig, (ax_tp, ax_delay, ax_msgs) = plt.subplots(1, 3, figsize=(10, 2.6))
    panels = [
        (ax_tp, throughput, "RX Throughput [Mbps]", True),
        (ax_delay, max_delay, "Maximum Delay [ms]", True),
        (ax_msgs, lambda wl, experiment_type: qlr_messages_sent(scheme_dir(wl, experiment_type)), "QLR Messages Sent", False),
    ]
    for ax, metric, ylabel, with_baseline in panels:
        if with_baseline:
            # The baseline sends no probes: the same run for every period
            label, color = styles["baseline"]
            ax.axhline(metric(periods[0][0], "baseline"), color=color, linestyle="--", linewidth=1.5, label=label)
        for experiment_type, marker in SUMMARY_MARKERS.items():
            label, color = styles[experiment_type]
            ax.plot(
                x,
                [metric(wl, experiment_type) for wl, _period in periods],
                color=color,
                marker=marker,
                markersize=7,
                linewidth=2,
                label=label,
            )
        ax.set_xticks(list(x))
        ax.set_xticklabels([period for _wl, period in periods])
        ax.set_xlabel("Probe Period [ms]", fontsize=12)
        ax.set_ylabel(ylabel, fontsize=12)
        ax.tick_params(axis="both", which="major", labelsize=12)
        ax.grid(linestyle="--", linewidth=0.5)
    ax_tp.set_ylim(70, 100)
    ax_delay.set_ylim(0, None)
    ax_msgs.set_yscale("log")
    fig.subplots_adjust(wspace=0.45)

    handles, labels = ax_tp.get_legend_handles_labels()
    fig.legend(handles, labels, loc="lower center", bbox_to_anchor=(0.5, 0.92), ncol=len(labels), fontsize=12)

    plt.savefig(
        os.path.join(paper_plot.figures_path, f"{figure_name}.pdf"),
        format="pdf",
        bbox_inches="tight",
    )
    plt.close(fig)


def main():
    results_path = "results_benchmark"
    paper_plot.figures_path = os.path.join("benchmark_figures", "benchmark2")
    os.makedirs(paper_plot.figures_path, exist_ok=True)

    plot_probe_period_summary_figure(results_path, "microbenchmark-2-probe-period-summary")

    # wl<rate>: the probes of every (neighbor, destination) pair have the period
    # of a 64-byte probe stream at <rate> Kbps (512, 256, 51.2 and 5.12 ms)
    for wl in ["wl1", "wl2", "wl10", "wl100"]:
        base_path = os.path.join(results_path, f"microbenchmark_2_TcpLinuxReno_{wl}")

        schemes, flow_info = paper_plot.benchmark_schemes(base_path)

        paper_plot.plot_throughput_figure(
            base_path,
            f"microbenchmark-2-throughput-{wl}",
            congestion_points=[(2.0, 2.6)],
            schemes=schemes,
        )

        paper_plot.plot_delay_cdf_figure(
            base_path,
            flow_info,
            f"microbenchmark-2-delay-cdf-{wl}",
        )

        paper_plot.plot_throughput_and_delay_cdf_figure(
            base_path,
            flow_info,
            f"microbenchmark-2-combined-{wl}",
            congestion_points=[(2.0, 2.6)],
            delay_ylim=(0.965, 1.0006),
            schemes=schemes,
        )


if __name__ == "__main__":
    main()
