# ASTRA-sim Nüwa Network Frontend

This directory implements the `AstraNetworkAPI` frontend connecting ASTRA-sim to
[`astra-network-nuwa`](https://github.com/wenkai-tartar/astra-network-nuwa)
(Nüwa, ACM SIGCOMM '26)—a generative-control-plane ns-3 network backend
supporting packet-level **RoCEv2 RDMA** and **TCP/DCTCP** simulation up to
65,536+ GPUs.

## Architecture

- `AstraSimNuwaNetwork.cc`: Main entry point and `NuwaAstraNetwork`
  (`AstraNetworkAPI` implementation) handling ASTRA-sim `sim_send` / `sim_recv`
  matching, event scheduling, and JSON configuration loading.
- `NuwaTransport.hh`: Pluggable transport abstraction (`Init`, `StartFlow`,
  `Shutdown`) isolating the ASTRA-sim frontend from the underlying ns-3 transport.
- `RdmaNuwaTransport.{hh,cc}`: RoCEv2 RDMA transport (`QbbNetDevice`,
  `SwitchNode`, `RdmaDriver`/`RdmaHw`, DCQCN/HPCC/TIMELY/HPCC-PINT) using Nüwa's
  `RuleBasedRouting` callbacks and $O(1)$ scalar `max_rtt_ns` / `max_bdp_bytes`
  configuration (no $O(N^2)$ routing or RTT/BDP tables).
- `TcpNuwaTransport.{hh,cc}`: Native ns-3 TCP/DCTCP transport with
  multi-interface host and failure-aware destination selection.

## Build & Run

Ensure `astra-network-nuwa` is placed at `extern/network_backend/nuwa`, then:

```bash
# Build (requires a C++23 compiler, CMake >= 3.20, Ninja, Protobuf)
./build/astra_nuwa/build.sh -c

# Run 16-GPU Fat-Tree AllReduce (RoCEv2 RDMA)
./examples/run_scripts/nuwa/AllReduce_16npus_fattree_rdma.sh

# Run 16-GPU Fat-Tree AllReduce (TCP/DCTCP)
./examples/run_scripts/nuwa/AllReduce_16npus_fattree.sh
```

## Scaling Highlights (RoCEv2 RDMA vs. Official `astra-network-ns3`)

Measured on Fat-Tree (100 Gbps / 1 µs, `cc_mode=12`, Release builds, identical
3D logical topologies):

| Scale (GPUs) | `astra-network-nuwa` Wall (Topo+Routing) | `astra-network-nuwa` Peak RSS | Official `astra-network-ns3` Wall | Official `astra-network-ns3` Peak RSS |
| :--- | :---: | :---: | :---: | :---: |
| 128 (`k=8`) | **0.25 s** (0.15 s) | **52.6 MB** | 13.98 s | 2,776.9 MB |
| 432 (`k=12`) | **0.60 s** (0.38 s) | **97.2 MB** | 132.57 s | 6,656.2 MB |
| 1,024 (`k=16`) | **1.26 s** (0.81 s) | **176.4 MB** | TIMEOUT (>180 s) | >12,077 MB |
| 8,192 (`k=32`) | **9.25 s** (5.55 s) | **1.07 GB** | — | — |
| 16,000 (`k=40`) | **18.39 s** (10.91 s) | **1.98 GB** | — | — |
| 65,536 (`k=64`) | **77.88 s** (43.16 s) | **8.69 GB** | — | — |

See `extern/network_backend/nuwa/README.md` for full fidelity results, JSON
configuration options, and large-scale execution tips (`ulimit -n` and
multi-dimensional `logical-dims`).
