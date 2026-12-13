/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#include "TcpNuwaTransport.hh"

#include "ns3/config.h"
#include "ns3/inet-socket-address.h"
#include "ns3/ipv4.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"
#include "ns3/string.h"
#include "ns3/tcp-socket-factory.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <iostream>

namespace AstraNuwa {

using namespace ns3;

void TcpNuwaTransport::Init(Ptr<StructuredTopology> topo,
                            int num_npus,
                            const TransportConfig& cfg,
                            FlowCompleteCallback on_complete) {
    on_complete_ = std::move(on_complete);

    // Configure ns-3 built-in TCP defaults.
    std::string sock_type = cfg.cc;
    if (sock_type.rfind("ns3::", 0) != 0) {
        sock_type = "ns3::" + sock_type;
    }
    Config::SetDefault("ns3::TcpL4Protocol::SocketType", StringValue(sock_type));
    Config::SetDefault("ns3::TcpSocket::SegmentSize", UintegerValue(cfg.segment_size));
    Config::SetDefault("ns3::TcpSocket::SndBufSize", UintegerValue(cfg.buffer_size));
    Config::SetDefault("ns3::TcpSocket::RcvBufSize", UintegerValue(cfg.buffer_size));
    if (cfg.enable_ecn || sock_type == "ns3::TcpDctcp") {
        Config::SetDefault("ns3::TcpSocketBase::UseEcn", StringValue("On"));
    }

    const NodeContainer& hosts = topo->GetLevel(0);
    if (static_cast<int>(hosts.GetN()) < num_npus) {
        std::cerr << "Error: physical topology has " << hosts.GetN()
                  << " level-0 hosts, but logical topology requires "
                  << num_npus << " NPUs." << std::endl;
        std::exit(1);
    }

    host_nodes_.resize(num_npus);
    host_ips_.resize(num_npus);
    listen_sockets_.resize(num_npus);
    next_src_port_.assign(num_npus, kMinSrcPort);

    for (int rank = 0; rank < num_npus; ++rank) {
        Ptr<Node> node = hosts.Get(static_cast<uint32_t>(rank));
        Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
        if (!ipv4 || ipv4->GetNInterfaces() < 2) {
            std::cerr << "Error: host rank " << rank
                      << " has no non-loopback IPv4 interface." << std::endl;
            std::exit(1);
        }
        Ipv4Address primary_ip = ipv4->GetAddress(1, 0).GetLocal();
        host_nodes_[rank] = node;
        host_ips_[rank] = primary_ip;
        // Register all non-loopback IPv4 addresses of this host (for multi-interface
        // topologies such as Torus, Mesh, BCube, and IntraHost/Rail-Optimized).
        for (uint32_t iface = 1; iface < ipv4->GetNInterfaces(); ++iface) {
            for (uint32_t a = 0; a < ipv4->GetNAddresses(iface); ++a) {
                Ipv4Address if_ip = ipv4->GetAddress(iface, a).GetLocal();
                auto [it, inserted] = ip_to_rank_.emplace(if_ip.Get(), rank);
                if (!inserted && it->second != rank) {
                    std::cerr << "Error: duplicate host IPv4 address " << if_ip
                              << " shared by ranks " << it->second
                              << " and " << rank << std::endl;
                    std::exit(1);
                }
            }
        }

        Ptr<Socket> listener = Socket::CreateSocket(node, TcpSocketFactory::GetTypeId());
        if (listener->Bind(InetSocketAddress(Ipv4Address::GetAny(), kListenPort)) == -1) {
            std::cerr << "Error: failed to bind TCP listener on rank " << rank << std::endl;
            std::exit(1);
        }
        listener->Listen();
        listener->SetAcceptCallback(
            MakeCallback(&TcpNuwaTransport::HandleAcceptRequest, this),
            MakeBoundCallback(
                +[](TcpNuwaTransport* self, int dst_id, Ptr<Socket> sock, const Address& from) {
                    self->HandleAccept(dst_id, sock, from);
                },
                this, rank));
        listen_sockets_[rank] = listener;
    }
}

Ipv4Address TcpNuwaTransport::PickUpDstIp(int dst_id) const {
    Ptr<Ipv4> ipv4 = host_nodes_[dst_id]->GetObject<Ipv4>();
    if (ipv4) {
        for (uint32_t iface = 1; iface < ipv4->GetNInterfaces(); ++iface) {
            if (ipv4->IsUp(iface) && ipv4->GetNAddresses(iface) > 0) {
                return ipv4->GetAddress(iface, 0).GetLocal();
            }
        }
    }
    return host_ips_[dst_id];
}

uint16_t TcpNuwaTransport::AllocateSrcPort(int src_id) {
    uint16_t port = next_src_port_[src_id];
    const uint32_t range = kMaxSrcPort - kMinSrcPort + 1;
    for (uint32_t tried = 0; tried < range; ++tried) {
        uint64_t key = MakeFlowKey(src_id, port);
        uint16_t next = (port == kMaxSrcPort) ? kMinSrcPort : static_cast<uint16_t>(port + 1);
        if (active_ports_.find(key) == active_ports_.end()) {
            next_src_port_[src_id] = next;
            active_ports_.insert(key);
            return port;
        }
        port = next;
    }
    std::cerr << "Error: exhausted ephemeral TCP ports on rank " << src_id << std::endl;
    std::exit(1);
}

uint16_t TcpNuwaTransport::SendFlow(int src_id,
                                    int dst_id,
                                    uint64_t bytes,
                                    int tag) {
    uint16_t src_port = AllocateSrcPort(src_id);
    uint64_t key = MakeFlowKey(src_id, src_port);

    if (bytes == 0 || src_id == dst_id) {
        Simulator::ScheduleNow(
            +[](TcpNuwaTransport* self, uint64_t k, int s, int d, uint64_t b, int t, uint16_t p) {
                self->active_ports_.erase(k);
                self->on_complete_(s, d, b, t, p);
            },
            this, key, src_id, dst_id, bytes, tag, src_port);
        return src_port;
    }

    auto flow = std::make_shared<ActiveFlow>();
    flow->src_id = src_id;
    flow->dst_id = dst_id;
    flow->tag = tag;
    flow->src_port = src_port;
    flow->total_bytes = bytes;

    Ptr<Socket> tx_socket =
        Socket::CreateSocket(host_nodes_[src_id], TcpSocketFactory::GetTypeId());
    if (tx_socket->Bind(InetSocketAddress(Ipv4Address::GetAny(), src_port)) == -1) {
        std::cerr << "Error: failed to bind TCP client socket on rank " << src_id
                  << " port " << src_port << std::endl;
        std::exit(1);
    }

    flow->tx_socket = tx_socket;
    active_flows_[key] = flow;

    tx_socket->SetConnectCallback(
        MakeBoundCallback(
            +[](TcpNuwaTransport* self, std::shared_ptr<ActiveFlow> f, Ptr<Socket>) {
                self->PumpSend(std::move(f));
            },
            this, flow),
        MakeBoundCallback(
            +[](int s, int d, Ptr<Socket>) {
                std::cerr << "Error: TCP connect failed from rank " << s
                          << " to rank " << d << std::endl;
                std::exit(1);
            },
            src_id, dst_id));

    tx_socket->SetSendCallback(MakeBoundCallback(
        +[](TcpNuwaTransport* self, std::shared_ptr<ActiveFlow> f, Ptr<Socket>, uint32_t) {
            self->PumpSend(std::move(f));
        },
        this, flow));

    auto tx_close_cb = MakeBoundCallback(
        +[](TcpNuwaTransport* self, uint64_t k, Ptr<Socket> sock) {
            self->HandleTxClose(k, sock);
        },
        this, key);
    tx_socket->SetCloseCallbacks(tx_close_cb, tx_close_cb);

    tx_socket->Connect(InetSocketAddress(PickUpDstIp(dst_id), kListenPort));
    return src_port;
}

void TcpNuwaTransport::PumpSend(std::shared_ptr<ActiveFlow> flow) {
    if (!flow->tx_socket || flow->sent_bytes >= flow->total_bytes) {
        return;
    }

    constexpr uint64_t kMaxChunk = 65536;
    while (flow->sent_bytes < flow->total_bytes) {
        uint32_t avail = flow->tx_socket->GetTxAvailable();
        if (avail == 0) {
            break;
        }
        uint64_t remaining = flow->total_bytes - flow->sent_bytes;
        uint32_t to_send = static_cast<uint32_t>(
            std::min<uint64_t>({remaining, static_cast<uint64_t>(avail), kMaxChunk}));
        Ptr<Packet> pkt = Create<Packet>(to_send);
        int actual = flow->tx_socket->Send(pkt);
        if (actual <= 0) {
            break;
        }
        flow->sent_bytes += static_cast<uint64_t>(actual);
    }

    if (flow->sent_bytes >= flow->total_bytes) {
        flow->tx_socket->Close();
    }
}

bool TcpNuwaTransport::HandleAcceptRequest(Ptr<Socket>, const Address&) {
    return true;
}

void TcpNuwaTransport::HandleAccept(int dst_id,
                                    Ptr<Socket> rx_socket,
                                    const Address& from) {
    InetSocketAddress peer = InetSocketAddress::ConvertFrom(from);
    auto rank_it = ip_to_rank_.find(peer.GetIpv4().Get());
    if (rank_it == ip_to_rank_.end()) {
        std::cerr << "Error: unknown peer IP " << peer.GetIpv4() << std::endl;
        std::exit(1);
    }
    int src_id = rank_it->second;
    uint16_t src_port = peer.GetPort();
    uint64_t key = MakeFlowKey(src_id, src_port);

    auto flow_it = active_flows_.find(key);
    if (flow_it == active_flows_.end()) {
        std::cerr << "Error: accepted TCP connection with no active flow ("
                  << src_id << " -> " << dst_id << ", sport=" << src_port << ")" << std::endl;
        std::exit(1);
    }

    std::shared_ptr<ActiveFlow> flow = flow_it->second;
    flow->rx_socket = rx_socket;

    rx_socket->SetRecvCallback(MakeBoundCallback(
        +[](TcpNuwaTransport* self, std::shared_ptr<ActiveFlow> f, Ptr<Socket> sock) {
            self->HandleRecv(std::move(f), sock);
        },
        this, flow));

    rx_socket->SetCloseCallbacks(
        MakeBoundCallback(
            +[](TcpNuwaTransport* self, std::shared_ptr<ActiveFlow> f, Ptr<Socket> sock) {
                self->HandleRxClose(std::move(f), sock);
            },
            this, flow),
        MakeBoundCallback(
            +[](TcpNuwaTransport* self, std::shared_ptr<ActiveFlow> f, Ptr<Socket> sock) {
                self->HandleRxClose(std::move(f), sock);
            },
            this, flow));

    // Drain any bytes already buffered upon accept.
    HandleRecv(flow, rx_socket);
}

void TcpNuwaTransport::HandleRecv(std::shared_ptr<ActiveFlow> flow,
                                  Ptr<Socket> rx_socket) {
    Ptr<Packet> pkt;
    while ((pkt = rx_socket->Recv())) {
        if (pkt->GetSize() == 0) {
            break;
        }
        flow->recv_bytes += pkt->GetSize();
    }
    FinishFlowIfReady(flow);
}

void TcpNuwaTransport::HandleRxClose(std::shared_ptr<ActiveFlow> flow,
                                     Ptr<Socket> rx_socket) {
    HandleRecv(flow, rx_socket);
    if (!flow->completed) {
        std::cerr << "Error: TCP connection closed early ("
                  << flow->src_id << " -> " << flow->dst_id
                  << ", received " << flow->recv_bytes
                  << "/" << flow->total_bytes << " bytes)" << std::endl;
        std::exit(1);
    }
    rx_socket->Close();
    flow->rx_socket = nullptr;
}

void TcpNuwaTransport::HandleTxClose(uint64_t key, Ptr<Socket>) {
    active_ports_.erase(key);
}

void TcpNuwaTransport::FinishFlowIfReady(std::shared_ptr<ActiveFlow> flow) {
    if (flow->completed || flow->recv_bytes < flow->total_bytes) {
        return;
    }
    flow->completed = true;
    uint64_t key = MakeFlowKey(flow->src_id, flow->src_port);
    active_flows_.erase(key);
    on_complete_(flow->src_id, flow->dst_id, flow->total_bytes, flow->tag, flow->src_port);
}

}  // namespace AstraNuwa
