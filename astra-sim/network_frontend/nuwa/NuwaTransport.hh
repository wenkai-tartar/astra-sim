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
    std::string protocol = "tcp";
    std::string cc = "TcpDctcp";
    uint32_t segment_size = 1448;
    uint32_t buffer_size = 16 * 1024 * 1024;
    bool enable_ecn = true;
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
