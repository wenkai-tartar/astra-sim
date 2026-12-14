/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#ifndef __ASTRA_NUWA_TRANSPORT_HH__
#define __ASTRA_NUWA_TRANSPORT_HH__

#include "ns3/ptr.h"
#include "ns3/structured-topology.h"

#include <cstdint>
#include <functional>
#include <string>

namespace AstraNuwa {

struct TransportConfig {
    std::string protocol = "tcp";  // "tcp" or "rdma"

    // TCP parameters
    std::string cc = "TcpDctcp";
    uint32_t segment_size = 1448;
    uint32_t buffer_size = 16 * 1024 * 1024;
    bool enable_ecn = true;

    // RDMA (RoCEv2) parameters (aligned with astra-network-ns3 config_clos.txt)
    uint32_t rdma_cc_mode = 12;          // 1=DCQCN, 3=HPCC, 7=TIMELY, 8=DCTCP, 10=PINT, 12=DCQCN(default)
    uint32_t rdma_payload_size = 1000;   // bytes
    uint32_t rdma_buffer_mb = 32;        // switch shared buffer in MB
    uint32_t rdma_pause_time = 5;        // us
    uint32_t rdma_headroom_factor = 3;
    bool rdma_enable_qcn = true;
    bool rdma_dynamic_pfc = true;
    bool rdma_has_win = true;
    bool rdma_var_win = true;
    bool rdma_fast_react = true;
    bool rdma_ack_high_prio = false;
    uint64_t rdma_max_rtt_ns = 0;        // global base RTT (ns); 0 = auto-estimate (2*hops*delay + hops*txDelay)
    uint32_t rdma_max_bdp_bytes = 0;     // 0 = auto-compute from nic_rate * max_rtt_ns
    double rdma_u_target = 0.95;
    uint32_t rdma_l2_chunk_size = 4000;
    uint32_t rdma_l2_ack_interval = 1;
};

using FlowCompleteCallback = std::function<void(
    int src_id, int dst_id, uint64_t bytes, int tag, uint16_t src_port)>;

class INuwaTransport {
  public:
    virtual ~INuwaTransport() = default;

    virtual void Init(ns3::Ptr<ns3::StructuredTopology> topo,
                      int num_npus,
                      const TransportConfig& cfg,
                      FlowCompleteCallback on_complete) = 0;

    virtual uint16_t SendFlow(int src_id,
                              int dst_id,
                              uint64_t bytes,
                              int tag) = 0;
};

}  // namespace AstraNuwa

#endif /* __ASTRA_NUWA_TRANSPORT_HH__ */
