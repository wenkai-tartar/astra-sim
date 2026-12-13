/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#ifndef __ASTRA_TCP_NUWA_TRANSPORT_HH__
#define __ASTRA_TCP_NUWA_TRANSPORT_HH__

#include "NuwaTransport.hh"

#include "ns3/ipv4-address.h"
#include "ns3/node.h"
#include "ns3/socket.h"

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AstraNuwa {

class TcpNuwaTransport : public INuwaTransport {
  public:
    TcpNuwaTransport() = default;
    ~TcpNuwaTransport() override = default;

    void Init(ns3::Ptr<ns3::StructuredTopology> topo,
              int num_npus,
              const TransportConfig& cfg,
              FlowCompleteCallback on_complete) override;

    uint16_t SendFlow(int src_id,
                      int dst_id,
                      uint64_t bytes,
                      int tag) override;

  private:
    struct ActiveFlow {
        int src_id = -1;
        int dst_id = -1;
        int tag = 0;
        uint16_t src_port = 0;
        uint64_t total_bytes = 0;
        uint64_t sent_bytes = 0;
        uint64_t recv_bytes = 0;
        bool completed = false;
        ns3::Ptr<ns3::Socket> tx_socket;
        ns3::Ptr<ns3::Socket> rx_socket;
    };

    static constexpr uint16_t kListenPort = 9000;
    static constexpr uint16_t kMinSrcPort = 10000;
    static constexpr uint16_t kMaxSrcPort = 60000;

    static uint64_t MakeFlowKey(int src_id, uint16_t src_port) {
        return (static_cast<uint64_t>(static_cast<uint32_t>(src_id)) << 16) |
               static_cast<uint64_t>(src_port);
    }

    uint16_t AllocateSrcPort(int src_id);
    ns3::Ipv4Address PickUpDstIp(int dst_id) const;
    void PumpSend(std::shared_ptr<ActiveFlow> flow);
    bool HandleAcceptRequest(ns3::Ptr<ns3::Socket> socket,
                             const ns3::Address& from);
    void HandleAccept(int dst_id,
                      ns3::Ptr<ns3::Socket> rx_socket,
                      const ns3::Address& from);
    void HandleRecv(std::shared_ptr<ActiveFlow> flow,
                    ns3::Ptr<ns3::Socket> rx_socket);
    void HandleRxClose(std::shared_ptr<ActiveFlow> flow,
                       ns3::Ptr<ns3::Socket> rx_socket);
    void HandleTxClose(uint64_t key, ns3::Ptr<ns3::Socket> tx_socket);
    void FinishFlowIfReady(std::shared_ptr<ActiveFlow> flow);

    FlowCompleteCallback on_complete_;
    std::vector<ns3::Ptr<ns3::Node>> host_nodes_;
    std::vector<ns3::Ipv4Address> host_ips_;
    std::vector<ns3::Ptr<ns3::Socket>> listen_sockets_;
    std::unordered_map<uint32_t, int> ip_to_rank_;
    std::vector<uint16_t> next_src_port_;
    std::unordered_map<uint64_t, std::shared_ptr<ActiveFlow>> active_flows_;
    std::unordered_set<uint64_t> active_ports_;
};

}  // namespace AstraNuwa

#endif /* __ASTRA_TCP_NUWA_TRANSPORT_HH__ */
