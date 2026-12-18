#!/bin/bash
#
# Q1 (3 nodes, local congestion) and Q2 (5-node ring, remote congestion) with
# one setting of the queue level thresholds and weights, which
# run_experiment.sh reads from the environment:
#
#   TAG=c1 Q_THRESHOLDS=5ms,20ms,80ms Q_WEIGHTS=1,5,20,80 \
#       bash run-thresholds-microbenchmarks.sh
#
# Results go to results/thresholds_<TAG>_<scenario>_<cc>_<workload>/<variant>/0,
# apart from the ones of run-microbenchmark-1.sh and run-microbenchmark-3.sh.
#
#   TAG        name of the setting (required)
#   SCENARIOS  among "q1 q2reno q2vegas q2udp" (default: all)
#   VARIANTS   among "baseline central local_qlr qlr probe feedback"
#              (default: "central local_qlr qlr")

set -e

TAG="${TAG:?set TAG to the name of the thresholds setting}"
SCENARIOS="${SCENARIOS:-q1 q2reno q2vegas q2udp}"
VARIANTS="${VARIANTS:-central local_qlr qlr}"
CONTROLPLANE_SPEED="500ms"
END=4

for SCENARIO in $SCENARIOS; do
    case "$SCENARIO" in
        q1)
            CC="TcpLinuxReno"
            WORKLOAD="examples/qlrouting/resources/3_nodes/workloads/wl3.csv"
            ;;
        q2reno)
            CC="TcpLinuxReno"
            WORKLOAD="examples/qlrouting/resources/microbenchmark_3/workloads/wl3.csv"
            ;;
        q2vegas)
            CC="TcpVegas"
            WORKLOAD="examples/qlrouting/resources/microbenchmark_3/workloads/wl3.csv"
            ;;
        q2udp)
            CC="None"
            WORKLOAD="examples/qlrouting/resources/microbenchmark_3/workloads/wl3-udp.csv"
            ;;
        *)
            echo "Unknown scenario: $SCENARIO" >&2
            exit 1
            ;;
    esac

    if [ "$SCENARIO" = "q1" ]; then
        TOPOLOGY=(EDGES="0,1;0,2;1,2" HOSTS="1,1,1" SWITCHES=3
                  DAGS="0:1-0,2-0,2-1;1:0-1,0-2,2-1;2:0-1,0-2,1-2")
    else
        TOPOLOGY=(EDGES="0,1;1,2;0,3;3,4;2,4" HOSTS="1,1,1,1,1" SWITCHES=5
                  DAGS="0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3")
    fi

    EXPERIMENT_NAME="thresholds_${TAG}_${SCENARIO}"
    WORKLOAD_NAME="$(basename "$WORKLOAD")"
    RESULTS_DIR="${EXPERIMENT_NAME}_${CC}_${WORKLOAD_NAME%.*}"

    for VARIANT in $VARIANTS; do
        QLR_ACTIVE=1
        case "$VARIANT" in
            baseline) QLR_ACTIVE=0; SETTINGS=() ;;
            central) SETTINGS=(UPDATE_MODE=probe QLR_UPDATE_INTERVAL=$CONTROLPLANE_SPEED) ;;
            local_qlr) SETTINGS=(QLR_MODE=local) ;;
            qlr) SETTINGS=() ;;
            probe|feedback) SETTINGS=(UPDATE_MODE=$VARIANT) ;;
            *)
                echo "Unknown variant: $VARIANT" >&2
                exit 1
                ;;
        esac

        env QLR_ACTIVE=$QLR_ACTIVE \
            P4_PROGRAM=examples/qlrouting/qlr_build/qlr.json \
            EXPERIMENT_NAME="$EXPERIMENT_NAME" \
            CONGESTION_CONTROL="$CC" \
            WORKLOAD_FILE="$WORKLOAD" \
            END=$END \
            "${TOPOLOGY[@]}" \
            "${SETTINGS[@]}" \
            bash run_experiment.sh

        rm -rf "results/${RESULTS_DIR}/${VARIANT}/0"
        mkdir -p "results/${RESULTS_DIR}/${VARIANT}/0"
        cp -R "results/${RESULTS_DIR}/qlr_${QLR_ACTIVE}/0/"* "results/${RESULTS_DIR}/${VARIANT}/0/"
        rm -rf "results/${RESULTS_DIR}/qlr_${QLR_ACTIVE}"
    done
done
