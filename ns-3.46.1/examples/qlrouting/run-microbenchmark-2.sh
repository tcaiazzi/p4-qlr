#!/bin/bash

set -e

# Sensitivity to the period of the probes. The workload is the same in every
# run; what changes is T_PROBE, the period of the probes of each (neighbor,
# destination) pair. Each period is labelled with the rate in Kbps of a stream
# of 64-byte probes with that period, which names the results directory
# (wl1, wl2, wl10, wl100).
CONGESTION_CONTROL="${CONGESTION_CONTROL:-TcpLinuxReno}"
EXPERIMENT_NAME="microbenchmark_2"
PROBE_PERIODS="1:512ms 2:256ms 10:51200us 100:5120us"
WORKLOAD_FILE="examples/qlrouting/resources/5_nodes/workloads/wl100.csv"
for CONGESTION_CONTROL in TcpLinuxReno
do
    WORKLOAD_NAME="$(basename "$WORKLOAD_FILE")"
    WORKLOAD_BASE="${WORKLOAD_NAME%.*}"
    # Where run_experiment.sh leaves the results of each run
    RUN_DIR="${EXPERIMENT_NAME}_${CONGESTION_CONTROL}_${WORKLOAD_BASE}"

    # The baseline sends no probes: one run for all the periods
    QLR_ACTIVE=0 P4_PROGRAM=examples/qlrouting/qlr_build/qlr.json EXPERIMENT_NAME=${EXPERIMENT_NAME} CONGESTION_CONTROL=${CONGESTION_CONTROL} WORKLOAD_FILE=${WORKLOAD_FILE} EDGES="0,1;1,2;0,3;3,4;2,4" HOSTS="1,1,1,1,1" SWITCHES=5 DAGS="0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3" END=10 bash run_experiment.sh

    for PROBE_PERIOD in $PROBE_PERIODS
    do
        RESULTS_DIR="${EXPERIMENT_NAME}_${CONGESTION_CONTROL}_wl${PROBE_PERIOD%%:*}"

        mkdir -p results/${RESULTS_DIR}/baseline/0
        cp -R results/${RUN_DIR}/qlr_0/0/* results/${RESULTS_DIR}/baseline/0

        # "qlr" is the hybrid update, "probe" the probes alone
        for VARIANT in qlr:hybrid probe:probe
        do
            QLR_ACTIVE=1 UPDATE_MODE=${VARIANT#*:} T_PROBE=${PROBE_PERIOD#*:} P4_PROGRAM=examples/qlrouting/qlr_build/qlr.json EXPERIMENT_NAME=${EXPERIMENT_NAME} CONGESTION_CONTROL=${CONGESTION_CONTROL} WORKLOAD_FILE=${WORKLOAD_FILE} EDGES="0,1;1,2;0,3;3,4;2,4" HOSTS="1,1,1,1,1" SWITCHES=5 DAGS="0:1-0,2-1,3-0,4-3,2-4;1:0-1,2-1,3-0,4-3,4-2;2:0-1,1-2,0-3,3-4,4-2;3:0-3,4-3,1-0,2-1;4:3-4,2-4,1-2,0-1,0-3" END=10 bash run_experiment.sh

            mkdir -p results/${RESULTS_DIR}/${VARIANT%%:*}/0
            cp -R results/${RUN_DIR}/qlr_1/0/* results/${RESULTS_DIR}/${VARIANT%%:*}/0
            rm -rf results/${RUN_DIR}/qlr_1
        done
    done

    rm -rf results/${RUN_DIR}/qlr_0
done
