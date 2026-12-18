#!/usr/bin/env python3
"""
Generate the bmv2 CLI commands that configure qlr.p4 on every switch.

For each switch it writes s<N>.txt in the destination directory. When QLR is
active it also writes triggers.csv, the list of (node, neighbor, destination)
pairs for which the packet generator must ask the node for a probe (empty in
the update modes without probes).

Conventions shared with qlr.p4 and the simulator:
  - port 1 of a switch is its host; the n-th neighbor (in edge-list order) is
    on port n + 1, and its Q-value is in column n of the Q-table;
  - the host of node k has subnet 10.0.<k+1>.0/24;
  - protected destinations get identifiers 1..D in increasing node order.
"""

import argparse
import os
import re
from fractions import Fraction
from math import floor

import networkx as nx

PROTO_TCP = 6
PROTO_UDP = 17
PROTECTED_PORT = 22222
HOST_PORT = 1

N_COLS = 8          # columns of the Q-table in qlr.p4
MAX_DST = 256       # entries of each Q-table column in qlr.p4
MAX_Q = 255         # largest Q-value (8 bits)
LEVELS = [1, 2, 3, 4]

# Custom cost of each congestion level (None: the formula of level_weight) and
# how it is used: "absolute" as given, for every destination; "budget" scaled
# so that the highest level costs floor(MAX_Q / hmax), as in the formula
LEVEL_WEIGHTS = None
LEVEL_WEIGHTS_MODE = "absolute"

# Priorities of the classify table (ternary match): lower wins
PRIO_PORT = 1
PRIO_ANY = 10

# What each update mode sets in qlr_config: (probe_en, fb_en, cov_en, use_remote)
UPDATE_MODES = {
    "probe": (1, 0, 0, 1),      # periodic probes, local cost + advertised cost
    "feedback": (0, 1, 0, 1),   # feedbacks on protected packets only, no probes
    "hybrid": (1, 1, 1, 1),     # feedbacks, probes only for the pairs they do not cover
    "local": (1, 0, 0, 0),      # periodic probes, advertised cost ignored
}

# Feedback budget of a port for each congestion level of its queue, when the
# mode has probes too: no feedback joins a congested queue, the probes cover it
DEFAULT_FB_PORT_BUDGET = "0,off,off,off"

TIME_UNITS_NS = {"ns": 1, "us": 10**3, "ms": 10**6, "s": 10**9}


def parse_time_ns(text):
    """Parse a time such as "1ms", "500us" or "0" into nanoseconds."""
    match = re.fullmatch(r"(\d+(?:\.\d+)?)(ns|us|ms|s)?", text.strip())
    if not match or (match.group(2) is None and Fraction(match.group(1)) != 0):
        raise argparse.ArgumentTypeError(f"invalid time '{text}': expected e.g. 1ms, 500us, 0")
    value_ns = Fraction(match.group(1)) * TIME_UNITS_NS[match.group(2) or "ns"]
    if value_ns.denominator != 1 or value_ns >= 2**48:
        raise argparse.ArgumentTypeError(f"invalid time '{text}': not a 48-bit number of ns")
    return int(value_ns)


def parse_fb_port_budget(text):
    """
    Parse the feedback budget of a port, one value per congestion level of its
    queue: "0" leaves the feedbacks as they are, a time is the budget interval
    of the port, "off" sends no feedback. E.g. "100us,1ms,1ms,1ms" or
    "0,off,off,off". Returns None, nanoseconds or "off" for each level.
    """
    values = [value.strip() for value in text.split(",")]
    if len(values) != len(LEVELS):
        raise argparse.ArgumentTypeError(
            f"invalid budget '{text}': expected {len(LEVELS)} values, one per level"
        )
    budget = []
    for value in values:
        if value == "off":
            budget.append("off")
        else:
            budget.append(parse_time_ns(value) or None)
    return budget


def parse_edges_from_string(edges_str):
    """
    Parse edges from string format: "0,1;0,2;1,2;1,3;2,3;2,4;3,4"
    Returns a list of tuples: [(0,1), (0,2), ...]
    """
    edges = []
    for pair in edges_str.split(';'):
        node1, node2 = pair.split(',')
        edges.append((int(node1), int(node2)))
    return edges


def edges_to_network(edges):
    """
    Convert the edge list to {node: {neighbor: column}}. The column of a
    neighbor is also its port index: the neighbor is on port column + 1.
    """
    network = {}
    for src, dst in edges:
        network.setdefault(src, {})
        network.setdefault(dst, {})

    for src, dst in edges:
        if dst not in network[src]:
            network[src][dst] = len(network[src]) + 1
        if src not in network[dst]:
            network[dst][src] = len(network[dst]) + 1

    return network


def parse_host_vector(host_vector_str):
    """
    Parse host vector from string format: "1,1,1,1,1"
    Returns a list of integers
    """
    return [int(x) for x in host_vector_str.split(',')]


def parse_dags(dags_str, network, host_vector):
    """
    Parse the DAGs from string format "0:1-0,2-0,3-1;1:0-1,2-0,2-1;...".
    Returns {destination: DiGraph} for the protected destinations only.
    """
    dags = {}
    for entry in dags_str.split(';'):
        dst_str, edges_str = entry.split(':')
        dst = int(dst_str)
        if host_vector[dst] == 0:
            continue

        dag = nx.DiGraph()
        dag.add_nodes_from(network.keys())
        if edges_str.strip():
            for edge_entry in edges_str.split(','):
                src, dest = edge_entry.split('-')
                dag.add_edge(int(src), int(dest))
        dags[dst] = dag

    return dags


def host_subnet(node):
    return f"10.0.{node + 1}.0/24"


def level_weight(level, hmax):
    """
    Local cost of a queue at the given congestion level, for a destination
    whose DAG has paths of at most hmax hops. Even with every queue of the
    longest path at the highest level, the path cost fits in a Q-value.
    """
    if LEVEL_WEIGHTS is not None:
        weight = LEVEL_WEIGHTS[level - 1]
        if level > 1 and LEVEL_WEIGHTS_MODE == "budget":
            scaled = Fraction(weight * floor(MAX_Q / hmax), LEVEL_WEIGHTS[-1])
            weight = max(1, floor(scaled + Fraction(1, 2)))
        return weight
    if level == 1:
        return 1
    return max(1, floor(level * floor(MAX_Q / hmax) / len(LEVELS)))


def parse_level_weights(text):
    """
    Parse the cost of each congestion level, e.g. "1,5,20,80". The first level
    costs 1, as a hop of an idle network does in the initial Q-values.
    """
    try:
        weights = [int(value) for value in text.split(",")]
    except ValueError:
        raise argparse.ArgumentTypeError(f"invalid weights '{text}': expected integers")
    if len(weights) != len(LEVELS):
        raise argparse.ArgumentTypeError(
            f"invalid weights '{text}': expected {len(LEVELS)} values, one per level"
        )
    if weights[0] != 1 or weights != sorted(weights) or weights[-1] > MAX_Q:
        raise argparse.ArgumentTypeError(
            f"invalid weights '{text}': expected 1 for the first level, then "
            f"non-decreasing values up to {MAX_Q}"
        )
    return weights


def idle_costs(dag, dst):
    """
    Residual cost of each node toward the destination when every queue is at
    the lowest level: one per hop of its shortest path in the DAG.
    """
    return nx.single_source_shortest_path_length(dag.reverse(copy=False), dst)


def check_topology(edges, network, dags):
    links = set()
    for src, dst in edges:
        # The simulator creates one link per edge, the port numbers here assume
        # one link per pair of nodes
        if src == dst or (min(src, dst), max(src, dst)) in links:
            raise ValueError(f"Link {src},{dst}: self-loops and parallel links are not supported")
        links.add((min(src, dst), max(src, dst)))
    for node, neighbors in network.items():
        if neighbors and max(neighbors.values()) >= N_COLS:
            raise ValueError(
                f"Node {node} has {len(neighbors)} neighbors, at most {N_COLS - 1} are supported"
            )
    if len(dags) >= MAX_DST:
        raise ValueError(f"{len(dags)} destinations, at most {MAX_DST - 1} are supported")
    for dst, dag in dags.items():
        if not nx.is_directed_acyclic_graph(dag):
            raise ValueError(f"The graph of destination {dst} is not acyclic")
        reachable = idle_costs(dag, dst)
        for src, nxt in dag.edges:
            if nxt not in network[src]:
                raise ValueError(f"DAG of destination {dst}: {src}-{nxt} is not a link")
            if nxt not in reachable:
                raise ValueError(f"DAG of destination {dst}: {src}-{nxt} does not lead to it")
        hmax = nx.dag_longest_path_length(dag)
        if hmax > MAX_Q:
            raise ValueError(
                f"DAG of destination {dst}: paths of {hmax} hops, at most {MAX_Q} are supported"
            )
        if hmax and MAX_Q // hmax < len(LEVELS):
            print(f"WARNING: destination {dst} has paths of {hmax} hops, "
                  "some congestion levels get the same cost")


def classify_entry(action, subnet, proto, param, dst_port=None):
    if dst_port is None:
        return f"table_add classify {action} {subnet} {proto} 0&&&0 => {param} {PRIO_ANY}"
    return f"table_add classify {action} {subnet} {proto} {dst_port}&&&0xFFFF => {param} {PRIO_PORT}"


def generate_classify(node, network, graph, dst_ids, qlr_active):
    """
    Protected traffic (all TCP, and UDP to the protected port) toward a
    protected destination gets the destination identifier; everything else
    follows the shortest path.
    """
    cmds = []
    for target in sorted(network):
        subnet = host_subnet(target)
        if target == node:
            static_port = HOST_PORT
        else:
            next_hop = nx.shortest_path(graph, source=node, target=target)[1]
            static_port = network[node][next_hop] + 1

        if qlr_active and target in dst_ids:
            cmds.append(classify_entry("qlr_dst", subnet, PROTO_TCP, dst_ids[target]))
            cmds.append(classify_entry("qlr_dst", subnet, PROTO_UDP, dst_ids[target], PROTECTED_PORT))
        else:
            cmds.append(classify_entry("set_nhop", subnet, PROTO_TCP, static_port))
        cmds.append(classify_entry("set_nhop", subnet, PROTO_UDP, static_port))

    return cmds


def generate_fb_limits(node, network, dags, t_fb_ns, t_probe_ns, cov_en, fb_port_budget):
    """
    Feedback limits of the ports of a switch. The budget of a port is shared
    in equal parts by the destinations its neighbor reaches through this
    switch: with n of them and a budget interval tau, a pair gets a feedback
    at most every max(t_fb, n * tau), so the port carries at most 1 / tau
    feedbacks per second and no pair is left out.
    """
    cmds = []
    for neighbor, column in sorted(network[node].items(), key=lambda item: item[1]):
        port = column + 1
        pairs = sum(1 for dag in dags.values() if dag.has_edge(neighbor, node))
        slower = []
        for level, budget in zip(LEVELS, fb_port_budget):
            if budget is None:
                continue
            if budget == "off":
                cmds.append(f"table_add fb_limits block_fb {port} {level} =>")
                continue
            period = max(t_fb_ns, pairs * budget)
            if period == t_fb_ns:
                continue
            cmds.append(f"table_add fb_limits set_fb_period {port} {level} => {period}")
            if cov_en and period > t_probe_ns:
                slower.append(level)
        if slower:
            print(f"NOTE: node {node} port {port}, {pairs} destinations share the feedback "
                  f"budget: at levels {slower} a destination gets a feedback less often than "
                  "a probe, and the probes take over")
    return cmds


def generate_qlr(node, network, dags, dst_ids, update_mode, alpha_shift, t_fb_ns, t_probe_ns,
                 fb_port_budget=None):
    """
    QLR state of a switch. Returns the commands and the pairs
    (neighbor, destination identifier) the switch advertises with probes.
    """
    probe_en, fb_en, cov_en, use_remote = UPDATE_MODES[update_mode]
    cmds = [
        "table_set_default qlr_config set_config "
        f"{probe_en} {fb_en} {cov_en} {use_remote} {alpha_shift} {t_fb_ns} {t_probe_ns}"
    ]
    pairs = []

    for column in sorted(network[node].values()):
        port = column + 1
        cmds.append(f"register_write ig_qdepths {column} 1")
        # Feedbacks go back through the mirror session of the ingress port,
        # which the simulator binds to the port with the same number
        cmds.append(f"table_add fb_enable enable_fb {port} => {port}")

    if fb_en and fb_port_budget:
        cmds += generate_fb_limits(
            node, network, dags, t_fb_ns, t_probe_ns, cov_en, fb_port_budget
        )

    for dst in sorted(dags):
        dag = dags[dst]
        dst_id = dst_ids[dst]

        # Neighbors that can reach the destination through this switch
        for neighbor in sorted(dag.predecessors(node)):
            port = network[node][neighbor] + 1
            cmds.append(f"table_add probe_pairs send_probe {host_subnet(neighbor)} {dst_id} => {port}")
            if probe_en:
                pairs.append((neighbor, dst_id))

        if node == dst:
            cmds.append(f"table_add dst_mask set_local {dst_id} => {HOST_PORT}")
            continue

        columns = sorted(network[node][nxt] for nxt in dag.successors(node))
        if not columns:
            print(f"WARNING: node {node} has no next hop toward destination {dst}")
            continue

        mask = sum(1 << column for column in columns)
        cmds.append(f"table_add dst_mask set_mask {dst_id} => {mask}")

        # Q-values start from the cost of the idle network, so that no next
        # hop looks cheaper than it is before its first update
        hmax = nx.dag_longest_path_length(dag)
        idle = idle_costs(dag, dst)
        for nxt in dag.successors(node):
            initial_q = level_weight(LEVELS[0], hmax) + (idle[nxt] if use_remote else 0)
            cmds.append(f"register_write q_col_{network[node][nxt]} {dst_id} {initial_q}")

        for level in LEVELS:
            weight = level_weight(level, hmax)
            # Absolute custom weights may saturate the cost of a path
            assert hmax * weight <= MAX_Q or (
                LEVEL_WEIGHTS is not None and LEVEL_WEIGHTS_MODE == "absolute"
            )
            cmds.append(f"table_add weights set_weight {level} {dst_id} => {weight}")

    return cmds, pairs


def generate_all_commands(
    dst_path, network, dags, qlr_active, update_mode, alpha_shift, t_fb_ns, t_probe_ns,
    fb_port_budget=None
):
    graph = nx.Graph()
    for node, neighbors in network.items():
        graph.add_edges_from((node, neighbor) for neighbor in neighbors)

    dst_ids = {dst: i + 1 for i, dst in enumerate(sorted(dags))}
    triggers = []

    for node in sorted(network):
        cmds = [f"register_write node_id_reg 0 {node}"]
        cmds += generate_classify(node, network, graph, dst_ids, qlr_active)
        if qlr_active:
            qlr_cmds, pairs = generate_qlr(
                node, network, dags, dst_ids, update_mode, alpha_shift, t_fb_ns, t_probe_ns,
                fb_port_budget
            )
            cmds += qlr_cmds
            triggers += [(node, neighbor, dst_id) for neighbor, dst_id in pairs]

        with open(os.path.join(dst_path, f"s{node + 1}.txt"), "w") as f:
            f.write("\n".join(cmds) + "\n")

    triggers_path = os.path.join(dst_path, "triggers.csv")
    if qlr_active:
        with open(triggers_path, "w") as f:
            f.write("# node,neighbor,dst_id\n")
            for node, neighbor, dst_id in triggers:
                f.write(f"{node},{neighbor},{dst_id}\n")
    elif os.path.exists(triggers_path):
        os.remove(triggers_path)

    return dst_ids, triggers


if __name__ == "__main__":
    parser = argparse.ArgumentParser(
        description='Generate P4 commands for QLR routing'
    )

    parser.add_argument('dst_path', type=str, help='Destination path for generated files')
    parser.add_argument('qlr_active', type=int, choices=[0, 1], help='QLR active flag (0 or 1)')

    parser.add_argument(
        '--edges',
        type=str,
        required=True,
        help='Edge list as pairs of node IDs (format: 0,1;0,2;1,2;...)'
    )

    parser.add_argument(
        '--host-vector',
        type=str,
        required=True,
        help='Host vector for each switch (format: 1,1,1,1,1)'
    )

    parser.add_argument(
        '--dags',
        required=True,
        type=str,
        help='DAGs string (format: "0:1-0,2-0,3-1;1:0-1,2-0,2-1;...").'
    )

    parser.add_argument(
        '--update-mode',
        choices=sorted(UPDATE_MODES),
        default='hybrid',
        help='How Q-values are updated: "probe" adds the cost advertised by '
             'periodic probes to the local one, "feedback" the cost sent back '
             'by the next hop on protected packets (no probes), "hybrid" '
             'uses feedbacks and sends probes only for the pairs without a '
             'recent feedback, "local" uses the local cost only'
    )

    parser.add_argument(
        '--t-fb',
        type=parse_time_ns,
        default=parse_time_ns('1ms'),
        help='Minimum time between two feedbacks to the same neighbor for the '
             'same destination, e.g. 1ms, 500us; 0 answers every protected '
             'packet (default 1ms)'
    )

    parser.add_argument(
        '--t-probe',
        type=parse_time_ns,
        default=parse_time_ns('5120us'),
        help='Period of the probes, the same given to the simulator: in the '
             '"hybrid" mode a feedback covers its pair for this long '
             '(default 5120us)'
    )

    parser.add_argument(
        '--alpha-shift',
        type=int,
        choices=range(0, 8),
        default=0,
        help='Learning rate as a shift: alpha = 2^-shift (default 0, alpha = 1)'
    )

    parser.add_argument(
        '--fb-port-budget',
        type=parse_fb_port_budget,
        default=None,
        help='Feedback budget of a port for each congestion level of its '
             'queue, e.g. "100us,1ms,1ms,1ms": the interval is shared in equal '
             'parts by the destinations behind the port. "0" leaves a level as '
             'it is, "off" sends no feedback at that level (default: '
             f'"{DEFAULT_FB_PORT_BUDGET}" in the "hybrid" mode, no budget in '
             'the others; "0,0,0,0" for no budget)'
    )

    parser.add_argument(
        '--level-weights',
        type=parse_level_weights,
        default=None,
        help='Cost of each congestion level of a queue, e.g. "1,5,20,80" '
             '(default: 1, then level * floor(255 / hmax) / 4 for a destination '
             'with paths of at most hmax hops)'
    )

    parser.add_argument(
        '--level-weights-mode',
        choices=['absolute', 'budget'],
        default='absolute',
        help='With --level-weights: "absolute" uses the costs as given, and the '
             'cost of a path may saturate at 255; "budget" scales them so that '
             'the highest level costs floor(255 / hmax) (default absolute)'
    )

    args = parser.parse_args()

    LEVEL_WEIGHTS = args.level_weights
    LEVEL_WEIGHTS_MODE = args.level_weights_mode

    probe_en, fb_en, cov_en, _ = UPDATE_MODES[args.update_mode]
    if args.fb_port_budget is None and probe_en and fb_en:
        args.fb_port_budget = parse_fb_port_budget(DEFAULT_FB_PORT_BUDGET)
    if fb_en and cov_en and args.t_fb > args.t_probe:
        # Otherwise a pair with traffic would look uncovered between two feedbacks
        parser.error("--t-fb must not exceed --t-probe in the hybrid mode")

    dst_path = os.path.abspath(args.dst_path)
    qlr_active = bool(args.qlr_active)
    os.makedirs(dst_path, exist_ok=True)

    edges = parse_edges_from_string(args.edges)
    network = edges_to_network(edges)
    host_vector = parse_host_vector(args.host_vector)
    dags = parse_dags(args.dags, network, host_vector)
    try:
        check_topology(edges, network, dags)
    except ValueError as exc:
        parser.error(str(exc))

    dst_ids, triggers = generate_all_commands(
        dst_path, network, dags, qlr_active, args.update_mode, args.alpha_shift,
        args.t_fb, args.t_probe, args.fb_port_budget
    )

    print(f"Destination path: {dst_path}")
    print(f"QLR active: {qlr_active}")
    if qlr_active:
        print(f"Update mode: {args.update_mode}, alpha shift: {args.alpha_shift}, "
              f"T_fb: {args.t_fb} ns, T_probe: {args.t_probe} ns")
        if fb_en and args.fb_port_budget and any(args.fb_port_budget):
            print(f"Feedback budget of a port per congestion level: {args.fb_port_budget}")
        print(f"Destination identifiers (node: id): {dst_ids}")
        if LEVEL_WEIGHTS is not None:
            print(f"Level weights: {LEVEL_WEIGHTS} ({LEVEL_WEIGHTS_MODE})")
        for dst, dag in sorted(dags.items()):
            hmax = nx.dag_longest_path_length(dag)
            line = f"  destination {dst}: longest path {hmax} hops"
            if LEVEL_WEIGHTS is not None and hmax:
                weights = [level_weight(level, hmax) for level in LEVELS]
                line += f", level weights {weights}"
                if hmax * weights[-1] > MAX_Q:
                    line += " (the cost of a path can saturate)"
            print(line)
        print(f"Pairs (node, neighbor, destination) advertised with probes: {len(triggers)}")
