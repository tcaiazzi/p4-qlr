#!/bin/bash

set -e

# Learning rate of QLR under intermittent congestion: a train of bursts on the
# short path of the protected flow, on the 5-node ring of microbenchmark 3.
# The "qlr" variant runs once per learning rate alpha = 2^-ALPHA_SHIFT.
CONGESTION_CONTROL="${CONGESTION_CONTROL:-TcpLinuxReno}"
EXPERIMENT_NAME="microbenchmark_5"
ALPHA_SHIFTS="0 1 2 3 4"
DUMP_TRAFFIC=0
END=6

for WORKLOAD_FILE in \
    "examples/qlrouting/resources/microbenchmark_5/workloads/wl1.csv"
do
    WORKLOAD_NAME="$(basename "$WORKLOAD_FILE")"
    WORKLOAD_BASE="${WORKLOAD_NAME%.*}"
    RESULTS_DIR="${EXPERIMENT_NAME}_${CONGESTION_CONTROL}_${WORKLOAD_BASE}"

    QLR_ACTIVE=0 P4_PROGRAM=examples/qlrouting/qlr_build/qlr.json EXPERIMENT_NAME=${EXPERIMENT_NAME} CONGESTION_CONTROL=${CONGESTION_CONTROL} WORKLOAD_FILE=${WORKLOAD_FILE} EDGES="0,1;1,2;0,3;3,4;2,4" HOSTS="1,1,1,1,1" SWITCHES=5 DAGS="0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3" END=${END} DUMP_TRAFFIC=$DUMP_TRAFFIC bash run_experiment.sh

    mkdir -p results/${RESULTS_DIR}/baseline/0
    cp -R results/${RESULTS_DIR}/qlr_0/0/* results/${RESULTS_DIR}/baseline/0
    rm -rf results/${RESULTS_DIR}/qlr_0

    for ALPHA_SHIFT in $ALPHA_SHIFTS; do
        QLR_ACTIVE=1 ALPHA_SHIFT=${ALPHA_SHIFT} P4_PROGRAM=examples/qlrouting/qlr_build/qlr.json EXPERIMENT_NAME=${EXPERIMENT_NAME} CONGESTION_CONTROL=${CONGESTION_CONTROL} WORKLOAD_FILE=${WORKLOAD_FILE} EDGES="0,1;1,2;0,3;3,4;2,4" HOSTS="1,1,1,1,1" SWITCHES=5 DAGS="0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3" END=${END} DUMP_TRAFFIC=$DUMP_TRAFFIC bash run_experiment.sh

        mkdir -p results/${RESULTS_DIR}/alpha${ALPHA_SHIFT}/0
        cp -R results/${RESULTS_DIR}/qlr_1/0/* results/${RESULTS_DIR}/alpha${ALPHA_SHIFT}/0
        rm -rf results/${RESULTS_DIR}/qlr_1
    done
done
