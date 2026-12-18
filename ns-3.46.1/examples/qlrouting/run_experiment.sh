#!/bin/bash


export PATH="$PATH:$(pwd)/../../src/p4-switch/helper"

# Default parameters (can be overridden by environment or CLI)
MODE="${MODE:-qlr}"
QLR_ACTIVE="${QLR_ACTIVE:-1}"
HOST_BW="${HOST_BW:-100Gbps}"
SWITCH_BW="${SWITCH_BW:-100Mbps}"
EDGES="${EDGES:-0,1;0,2;1,2;1,3;2,3;2,4;3,4}"
HOSTS="${HOSTS:-1,1,1,1,1}"
SWITCHES="${SWITCHES:-5}"
DAGS="${DAGS:-0:1-0,2-0,3-1,3-4,4-2;1:0-1,2-0,2-1,3-1,3-4,4-2;2:0-1,0-2,1-2,1-3,3-2,4-2,4-3;3:0-1,0-2,1-3,2-3,2-4,4-3;4:0-1,0-2,1-3,2-4,3-2,3-4}"
WORKLOAD_FILE="${WORKLOAD_FILE:-examples/qlrouting/resources/3_nodes/workloads/wl1.csv}"
WORKLOAD_NAME="$(basename "$WORKLOAD_FILE")"
WORKLOAD_BASE="${WORKLOAD_NAME%.*}"
END="${END:-20}"
DUMP_TRAFFIC="${DUMP_TRAFFIC:-0}"
CONGESTION_CONTROL="${CONGESTION_CONTROL:-TcpLinuxReno}"
EXPERIMENT_NAME="${EXPERIMENT_NAME:-qlr-experiment}"
QLR_UPDATE_INTERVAL="${QLR_UPDATE_INTERVAL:-200ns}"
P4_PROGRAM="${P4_PROGRAM:-examples/qlrouting/qlr_build/qlr.json}"
QLR_MODE="${QLR_MODE:-global}"  # local or global
HYSTERESIS="${HYSTERESIS:-1}"
THREADS="${THREADS:-0}"  # Unison threads (0: sequential simulator)
# How the Q-values are updated: "probe" uses the costs advertised by the
# neighbors with periodic probes, "feedback" the costs sent back by the next
# hop on protected packets, "hybrid" feedbacks plus probes for the pairs
# without a recent feedback, "local" only the queue levels of the node.
# QLR_MODE=local is the old name of UPDATE_MODE=local.
if [ "$QLR_MODE" = "local" ]; then
    UPDATE_MODE="${UPDATE_MODE:-local}"
else
    UPDATE_MODE="${UPDATE_MODE:-hybrid}"
fi
T_PROBE="${T_PROBE:-5120us}"      # period of the probes of each (neighbor, destination) pair
T_FB="${T_FB:-1ms}"               # minimum time between two feedbacks of a pair (0: every packet)
ALPHA_SHIFT="${ALPHA_SHIFT:-0}"   # learning rate 2^-ALPHA_SHIFT
# Feedback budget of a port for each congestion level of its queue, e.g.
# "100us,1ms,1ms,1ms". Empty: the default of generate_p4_commands.py, which in
# the hybrid mode is "0,off,off,off" (no feedback into a congested queue);
# "0,0,0,0": no budget
FB_PORT_BUDGET="${FB_PORT_BUDGET:-}"
# Thresholds between the congestion levels of a queue as queueing delays, e.g.
# "5ms,20ms,80ms". Empty: one, two and three quarters of the queue limit
Q_THRESHOLDS="${Q_THRESHOLDS:-}"
# Cost of each congestion level, e.g. "1,5,20,80", and how it is used:
# "absolute" as given, "budget" scaled so that the highest level costs
# floor(255 / hmax). Empty: the default of generate_p4_commands.py
Q_WEIGHTS="${Q_WEIGHTS:-}"
Q_WEIGHTS_MODE="${Q_WEIGHTS_MODE:-absolute}"

# Commands live in a topology-named directory (defaults to "<N>_nodes" for
# standalone/microbenchmark runs). The commands are both GENERATED here and
# passed as the full path to the simulator, so the two always agree.
RESOURCES_TAG="${RESOURCES_TAG:-${SWITCHES}_nodes}"
commands_reldir="resources/${RESOURCES_TAG}/commands"

experiment_params="--host-bw=$HOST_BW --switch-bw=$SWITCH_BW --edges=$EDGES --hosts=$HOSTS --switches=$SWITCHES --workload-file=$WORKLOAD_FILE --end=$END  --cc=$CONGESTION_CONTROL --color-update-interval=$QLR_UPDATE_INTERVAL --mode=$MODE --p4-program=$P4_PROGRAM --hysteresis=$HYSTERESIS"
experiment_params+=" --p4-command=examples/qlrouting/${commands_reldir}"
experiment_params+=" --t-probe=$T_PROBE"
experiment_params+=" --threads=$THREADS"
if [ -n "$Q_THRESHOLDS" ]; then
    experiment_params+=" --q-thresholds=$Q_THRESHOLDS"
fi

if [ "$DUMP_TRAFFIC" = "1" ]; then
    experiment_params+=" --dump-traffic"
fi

if [ "$QLR_ACTIVE" = "0" ]; then
    experiment_params+=" --mode=baseline"
fi

echo "Running experiment with parameters: $experiment_params"

RESULTS_DIR="${EXPERIMENT_NAME}_${CONGESTION_CONTROL}_${WORKLOAD_BASE}"
RESULTS_PATH="results/$RESULTS_DIR"

i=0
result_path=""

result_path="$RESULTS_PATH/qlr_${QLR_ACTIVE}/${i}/"
mkdir -p $result_path

# Generate commands into the same topology-named dir that is passed to the
# simulator (--p4-command above), so tables always match the running topology.
echo "Generating P4 commands with command: python3 generate_p4_commands.py \"${commands_reldir}\" ${QLR_ACTIVE} --edges \"$EDGES\" --host-vector \"$HOSTS\" --dags \"$DAGS\" --update-mode $UPDATE_MODE --alpha-shift $ALPHA_SHIFT --t-fb $T_FB --t-probe $T_PROBE ${FB_PORT_BUDGET:+--fb-port-budget $FB_PORT_BUDGET} ${Q_WEIGHTS:+--level-weights $Q_WEIGHTS --level-weights-mode $Q_WEIGHTS_MODE}"
python3 generate_p4_commands.py "${commands_reldir}" ${QLR_ACTIVE} --edges $EDGES --host-vector $HOSTS --dags $DAGS --update-mode $UPDATE_MODE --alpha-shift $ALPHA_SHIFT --t-fb $T_FB --t-probe $T_PROBE ${FB_PORT_BUDGET:+--fb-port-budget $FB_PORT_BUDGET} ${Q_WEIGHTS:+--level-weights $Q_WEIGHTS --level-weights-mode $Q_WEIGHTS_MODE} || exit 1

(cd p4src && p4c -o ../qlr_build ./qlr.p4) || exit 1

sleep 1

../../ns3 run qlr-experiment -- $experiment_params --results-path="examples/qlrouting/$result_path"  |& tee $result_path/run.log

chmod -R 777 results