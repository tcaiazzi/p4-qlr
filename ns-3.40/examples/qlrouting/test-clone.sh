#!/bin/bash
# Checks the ingress-to-egress clone of the ns-3 P4 pipeline: runs
# p4src/clone_test.p4 on the three-node topology and verifies in the traces
# that each packet crossing a switch-to-switch link is cloned back, truncated.

set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"
export PATH="$PATH:$(pwd)/../../src/p4-switch/helper"

EDGES="0,1;0,2;1,2"
HOSTS="1,1,1"
DAGS="0:1-0,2-0,2-1;1:0-1,0-2,2-1;2:0-1,0-2,1-2"
COMMANDS="resources/clone_test/commands"
RESULTS="results/clone_test"

rm -rf "$RESULTS"
mkdir -p "$RESULTS"

# QLR not active: static forwarding rules only
python3 generate_p4_commands.py "$COMMANDS" 0 --edges "$EDGES" --host-vector "$HOSTS" --dags "$DAGS" > /dev/null

(cd p4src && p4c -o ../qlr_build ./clone_test.p4)

../../ns3 run qlr-experiment -- \
    --host-bw=100Gbps --switch-bw=100Mbps \
    --edges="$EDGES" --hosts="$HOSTS" --switches=3 \
    --workload-file=examples/qlrouting/resources/clone_test/workloads/wl.csv \
    --end=3 --cc=TcpLinuxReno --mode=baseline \
    --p4-program=examples/qlrouting/qlr_build/clone_test.json \
    --p4-command="examples/qlrouting/$COMMANDS" \
    --dump-traffic \
    --results-path="examples/qlrouting/$RESULTS/" |& tee "$RESULTS/run.log"

python3 check_clone_pcap.py "$RESULTS/traces"
