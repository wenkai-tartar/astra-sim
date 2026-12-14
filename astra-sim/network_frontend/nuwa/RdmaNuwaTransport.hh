/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#ifndef __ASTRA_RDMA_NUWA_TRANSPORT_HH__
#define __ASTRA_RDMA_NUWA_TRANSPORT_HH__

#include "NuwaTransport.hh"

#include "ns3/ipv4-address.h"
#include "ns3/node.h"
#include "ns3/rdma-queue-pair.h"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AstraNuwa {

class RdmaNuwaTransport : public INuwaTransport {
  public:
    RdmaNuwaTransport() = default;
    ~RdmaNuwaTransport() override = default;

    static void ConfigureDefaults(const TransportConfig& cfg);

    void Init(ns3::Ptr<ns3::StructuredTopology> topo,
              int num_npus,
              const TransportConfig& cfg,
              FlowCompleteCallback on_complete) override;

    uint16_t SendFlow(int src_id,
                      int dst_id,
                      uint64_t bytes,
                      int tag) override;

  private:
    static constexpr uint16_t kRdmaPg = 3;
    static constexpr uint16_t kRdmaDstPort = 100;
    static constexpr uint16_t kMinSrcPort = 10000;
    static constexpr uint16_t kMaxSrcPort = 60000;

    static uint64_t MakeFlowKey(int src_id, uint16_t src_port) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(src_id)) << 16) |
               static_cast<uint64_t>(src_port);
    }

    uint16_t AllocateSrcPort(int src_id);
    ns3::Ipv4Address PickUpDstIp(int dst_id) const;
    ns3::Ipv4Address PickSrcIpForDst(int src_id,
                                     ns3::Ipv4Address dst_ip,
                                     uint16_t src_port) const;
    void HandleQpComplete(ns3::Ptr<ns3::RdmaQueuePair> q);

    FlowCompleteCallback on_complete_;
    TransportConfig cfg_;
    uint64_t max_rtt_ns_ = 12000;
    uint32_t max_bdp_bytes_ = 0;

    std::vector<ns3::Ptr<ns3::Node>> host_nodes_;
    std::vector<ns3::Ipv4Address> host_ips_;
    std::unordered_map<uint32_t, int> ip_to_rank_;
    std::vector<uint16_t> next_src_port_;
    std::unordered_set<uint64_t> active_ports_;
    std::unordered_map<uint64_t, int> port_to_tag_;
};

}  // namespace AstraNuwa

#endif /* __ASTRA_RDMA_NUWA_TRANSPORT_HH__ */
