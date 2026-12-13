#!/bin/bash
set -e

SCRIPT_DIR=$(dirname "$(realpath "$0")")
ASTRA_SIM_ROOT=$(realpath "${SCRIPT_DIR}/../..")
NUWA_DIR="${ASTRA_SIM_ROOT}/extern/network_backend/nuwa"
CHAKRA_PROTO_DIR="${ASTRA_SIM_ROOT}/extern/graph_frontend/chakra/schema/protobuf"

NS3_MODULES="datacenter,applications,internet,point-to-point,network,core,flow-monitor"

function setup {
    if [[ ! -f "${CHAKRA_PROTO_DIR}/et_def.pb.h" || ! -f "${CHAKRA_PROTO_DIR}/et_def.pb.cc" ]]; then
        protoc et_def.proto \
            --proto_path "${CHAKRA_PROTO_DIR}" \
            --cpp_out "${CHAKRA_PROTO_DIR}"
    fi
}

function compile {
    cd "${NUWA_DIR}"
    ./ns3 configure -d release \
        --enable-modules="${NS3_MODULES}" \
        --enable-asserts \
        --disable-werror \
        -G Ninja \
        -- -DASTRA_SIM_DIR="${ASTRA_SIM_ROOT}"
    ./ns3 build AstraSimNuwaNetwork -j "$(nproc)"
    cd "${SCRIPT_DIR}"
}

function debug {
    cd "${NUWA_DIR}"
    ./ns3 configure -d debug \
        --enable-modules="${NS3_MODULES}" \
        --enable-asserts \
        --disable-werror \
        -G Ninja \
        -- -DASTRA_SIM_DIR="${ASTRA_SIM_ROOT}"
    ./ns3 build AstraSimNuwaNetwork -j "$(nproc)"
    cd "${SCRIPT_DIR}"
}

function cleanup {
    cd "${NUWA_DIR}"
    ./ns3 distclean
    cd "${SCRIPT_DIR}"
}

case "$1" in
-l|--clean)
    cleanup;;
-d|--debug)
    setup
    debug;;
-c|--compile|"")
    setup
    compile;;
-h|--help|*)
    printf "Usage: %s [-c|--compile|-d|--debug|-l|--clean]\n" "$0";;
esac
