#!/bin/bash
set -e

SCRIPT_DIR=$(dirname "$(realpath "$0")")
ASTRA_SIM_DIR=$(realpath "${SCRIPT_DIR}/../../..")
EXAMPLES_DIR="${ASTRA_SIM_DIR}/examples"
NUWA_DIR="${ASTRA_SIM_DIR}/extern/network_backend/nuwa"

WORKLOAD="${EXAMPLES_DIR}/workload/microbenchmarks/all_reduce/16npus_1MB/all_reduce"
SYSTEM="${EXAMPLES_DIR}/system/native_collectives/Ring_4chunks.json"
NETWORK="${EXAMPLES_DIR}/network/nuwa/fattree_k4_100g_rdma_failure.json"
LOGICAL_TOPOLOGY="${EXAMPLES_DIR}/network/ns3/sample_16nodes_1D.json"
MEMORY="${EXAMPLES_DIR}/remote_memory/analytical/no_memory_expansion.json"

"${NUWA_DIR}/build/scratch/ns3-dev-AstraSimNuwaNetwork" \
    --workload-configuration="${WORKLOAD}" \
    --system-configuration="${SYSTEM}" \
    --network-configuration="${NETWORK}" \
    --remote-memory-configuration="${MEMORY}" \
    --logical-topology-configuration="${LOGICAL_TOPOLOGY}" \
    --comm-group-configuration="empty"
