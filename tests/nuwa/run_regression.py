#!/usr/bin/env python3
"""One-click regression test suite for the ASTRA-sim Nüwa network backend.

Covers TCP/DCTCP, RoCEv2 RDMA, link-failure rerouting, Dragonfly UGAL,
3D Torus + Detour direct-topology RDMA, and Rail-Optimized + IntraHost.
"""

import os
import re
import subprocess
import sys
import time

SCRIPT_DIR = os.path.dirname(os.path.realpath(__file__))
ASTRA_SIM_DIR = os.path.realpath(os.path.join(SCRIPT_DIR, "..", ".."))
EXAMPLES_DIR = os.path.join(ASTRA_SIM_DIR, "examples")
NUWA_BIN = os.path.join(
    ASTRA_SIM_DIR,
    "extern",
    "network_backend",
    "nuwa",
    "build",
    "scratch",
    "ns3-dev-AstraSimNuwaNetwork",
)

WORKLOAD_16 = os.path.join(
    EXAMPLES_DIR, "workload", "microbenchmarks", "all_reduce", "16npus_1MB", "all_reduce"
)
SYSTEM_1D = os.path.join(
    EXAMPLES_DIR, "system", "native_collectives", "Ring_4chunks.json"
)
LOGICAL_16 = os.path.join(
    EXAMPLES_DIR, "network", "ns3", "sample_16nodes_1D.json"
)
MEMORY = os.path.join(
    EXAMPLES_DIR, "remote_memory", "analytical", "no_memory_expansion.json"
)
NET_DIR = os.path.join(EXAMPLES_DIR, "network", "nuwa")

# (name, net_cfg, expected_ranks, expected_flows, expected_sim_ns_or_None)
TESTS = [
    (
        "1. Fat-Tree k=4 RDMA AllReduce (baseline)",
        os.path.join(NET_DIR, "fattree_k4_100g_rdma.json"),
        16,
        1920,
        1038555,
    ),
    (
        "2. Fat-Tree k=4 TCP/DCTCP AllReduce",
        os.path.join(NET_DIR, "fattree_k4_100g_dctcp.json"),
        16,
        1920,
        None,
    ),
    (
        "3. Fat-Tree k=4 RDMA + 1 ToR-Agg Link Failure",
        os.path.join(NET_DIR, "fattree_k4_100g_rdma_failure.json"),
        16,
        1920,
        None,
    ),
    (
        "4. Dragonfly g=5 + UGAL (RDMA)",
        os.path.join(NET_DIR, "dragonfly_g5_ugal_rdma.json"),
        16,
        1920,
        None,
    ),
    (
        "5. 3D Torus 3x3x3 + Detour-2Stage (RDMA)",
        os.path.join(NET_DIR, "torus_3x3x3_detour_rdma.json"),
        16,
        1920,
        None,
    ),
    (
        "6. Rail-Optimized + IntraHost (RDMA)",
        os.path.join(NET_DIR, "rail_optimized_g256_rdma.json"),
        16,
        1920,
        None,
    ),
]


def main() -> int:
    if not os.path.isfile(NUWA_BIN):
        print(f"ERROR: binary not found at {NUWA_BIN}", file=sys.stderr)
        print("Build first with: ./build/astra_nuwa/build.sh -c", file=sys.stderr)
        return 1

    print(f"Running {len(TESTS)} ASTRA-sim + Nüwa regression tests...\n")
    hdr = f"{'Test Case':<48} | {'Status':<6} | {'Flows':>6} | {'Sim Time (ns)':>14} | {'Wall':>6}"
    print(hdr)
    print("-" * len(hdr))

    failed = 0
    for name, net_cfg, exp_ranks, exp_flows, exp_ns in TESTS:
        cmd = [
            NUWA_BIN,
            f"--workload-configuration={WORKLOAD_16}",
            f"--system-configuration={SYSTEM_1D}",
            f"--network-configuration={net_cfg}",
            f"--remote-memory-configuration={MEMORY}",
            f"--logical-topology-configuration={LOGICAL_16}",
            "--comm-group-configuration=empty",
        ]
        t0 = time.time()
        res = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        wall = time.time() - t0

        # Strip asynchronous spdlog lines that may interleave with stdout summary.
        cleaned = re.sub(r"\[\d{4}-\d{2}-\d{2} [^\n]+\n?", "", res.stdout).replace("\n", "")
        m = re.search(
            r"All (\d+) ranks finished at (\d+) ns "
            r"\((\d+) flows completed, residual_send=(\d+), residual_recv=(\d+), residual_standby=(\d+)\)",
            cleaned,
        )

        ok = False
        reason = ""
        flows_str = "-"
        sim_str = "-"
        if res.returncode != 0:
            reason = f"exit={res.returncode}"
        elif not m:
            reason = "missing completion summary"
        else:
            ranks = int(m.group(1))
            sim_ns = int(m.group(2))
            flows = int(m.group(3))
            r_send, r_recv, r_standby = int(m.group(4)), int(m.group(5)), int(m.group(6))
            flows_str = str(flows)
            sim_str = str(sim_ns)
            if ranks != exp_ranks or flows != exp_flows:
                reason = f"ranks/flows mismatch ({ranks}/{flows} != {exp_ranks}/{exp_flows})"
            elif r_send != 0 or r_recv != 0 or r_standby != 0:
                reason = f"non-zero residuals ({r_send},{r_recv},{r_standby})"
            elif exp_ns is not None and sim_ns != exp_ns:
                reason = f"sim_ns drift ({sim_ns} != {exp_ns})"
            else:
                ok = True

        status = "PASS" if ok else "FAIL"
        print(f"{name:<48} | {status:<6} | {flows_str:>6} | {sim_str:>14} | {wall:5.2f}s")
        if not ok:
            failed += 1
            print(f"  -> {reason}")
            if res.stderr.strip():
                print("  -> stderr tail:", res.stderr.strip().splitlines()[-3:])

    print("-" * len(hdr))
    if failed:
        print(f"FAILED: {failed}/{len(TESTS)} tests failed.")
        return 1
    print(f"ALL {len(TESTS)} REGRESSION TESTS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
