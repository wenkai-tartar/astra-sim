/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#include "RdmaNuwaTransport.hh"

#include "ns3/boolean.h"
#include "ns3/config.h"
#include "ns3/data-rate.h"
#include "ns3/double.h"
#include "ns3/int-header.h"
#include "ns3/ipv4-list-routing.h"
#include "ns3/ipv4.h"
#include "ns3/pint.h"
#include "ns3/qbb-channel.h"
#include "ns3/qbb-net-device.h"
#include "ns3/rdma-driver.h"
#include "ns3/rdma-hw.h"
#include "ns3/non-minimal-policy.h"
#include "ns3/rule-based-routing.h"
#include "ns3/simulator.h"
#include "ns3/switch-node.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cmath>
#include <iostream>

namespace AstraNuwa {

using namespace ns3;

namespace {

static void NoOpRdmaCallback() {}

Ptr<RuleBasedRouting> FindRuleBasedRouting(Ptr<Ipv4RoutingProtocol> rp) {
    if (!rp) {
        return nullptr;
    }
    if (auto rbr = DynamicCast<RuleBasedRouting>(rp)) {
        return rbr;
    }
    if (auto list = DynamicCast<Ipv4ListRouting>(rp)) {
        for (uint32_t i = 0; i < list->GetNRoutingProtocols(); ++i) {
            int16_t prio = 0;
            if (auto rbr = DynamicCast<RuleBasedRouting>(list->GetRoutingProtocol(i, prio))) {
                return rbr;
            }
        }
    }
    return nullptr;
}

void GetDefaultEcnThresholds(uint64_t rate_bps,
                             uint32_t& kmin,
                             uint32_t& kmax,
                             double& pmax) {
    // Matches astra-network-ns3 config_clos.txt KMIN/KMAX/PMAX maps (in KB).
    if (rate_bps <= 25000000000ULL) {
        kmin = 100;
        kmax = 400;
    } else if (rate_bps <= 40000000000ULL) {
        kmin = 200;
        kmax = 800;
    } else if (rate_bps <= 100000000000ULL) {
        kmin = 400;
        kmax = 1600;
    } else if (rate_bps <= 200000000000ULL) {
        kmin = 600;
        kmax = 2400;
    } else {
        kmin = 800;
        kmax = 3200;
    }
    pmax = 0.2;
}

}  // namespace

void RdmaNuwaTransport::ConfigureDefaults(const TransportConfig& cfg) {
    Config::SetDefault("ns3::QbbNetDevice::PauseTime", UintegerValue(cfg.rdma_pause_time));
    Config::SetDefault("ns3::QbbNetDevice::QcnEnabled", BooleanValue(cfg.rdma_enable_qcn));
    Config::SetDefault("ns3::QbbNetDevice::DynamicThreshold", BooleanValue(cfg.rdma_dynamic_pfc));

    IntHop::multi = 1;
    if (cfg.rdma_cc_mode == 7) {
        IntHeader::mode = IntHeader::TS;
    } else if (cfg.rdma_cc_mode == 3) {
        IntHeader::mode = IntHeader::NORMAL;
    } else if (cfg.rdma_cc_mode == 10) {
        IntHeader::mode = IntHeader::PINT;
        Pint::set_log_base(1.05);
        IntHeader::pint_bytes = Pint::get_n_bytes();
    } else {
        IntHeader::mode = IntHeader::NONE;
    }
}

void RdmaNuwaTransport::Init(Ptr<StructuredTopology> topo,
                             int num_npus,
                             const TransportConfig& cfg,
                             FlowCompleteCallback on_complete) {
    cfg_ = cfg;
    on_complete_ = std::move(on_complete);

    const NodeContainer& hosts = topo->GetLevel(0);
    if (static_cast<int>(hosts.GetN()) < num_npus) {
        std::cerr << "Error: physical topology has " << hosts.GetN()
                  << " level-0 hosts, but logical topology requires "
                  << num_npus << " NPUs." << std::endl;
        std::exit(1);
    }

    host_nodes_.resize(num_npus);
    host_ips_.resize(num_npus);
    next_src_port_.assign(num_npus, kMinSrcPort);

    // 1. Discover minimum host NIC rate & link delay in O(N) (no O(N^2) tables).
    uint64_t nic_rate_bps = UINT64_MAX;
    uint64_t max_link_delay_ns = 0;
    for (int rank = 0; rank < num_npus; ++rank) {
        Ptr<Node> node = hosts.Get(static_cast<uint32_t>(rank));
        Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
        if (!ipv4 || ipv4->GetNInterfaces() < 2) {
            std::cerr << "Error: host rank " << rank
                      << " has no non-loopback IPv4 interface." << std::endl;
            std::exit(1);
        }
        host_nodes_[rank] = node;
        host_ips_[rank] = ipv4->GetAddress(1, 0).GetLocal();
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
            if (auto qbb = DynamicCast<QbbNetDevice>(ipv4->GetNetDevice(iface))) {
                nic_rate_bps = std::min(nic_rate_bps, qbb->GetDataRate().GetBitRate());
                if (auto ch = DynamicCast<QbbChannel>(qbb->GetChannel())) {
                    max_link_delay_ns = std::max(
                        max_link_delay_ns,
                        static_cast<uint64_t>(ch->GetDelay().GetNanoSeconds()));
                }
            }
        }
    }
    if (nic_rate_bps == UINT64_MAX) {
        nic_rate_bps = 100000000000ULL;
    }
    if (max_link_delay_ns == 0) {
        max_link_delay_ns = 1000;
    }

    // Estimate global max RTT & BDP in O(1) (matches global_t=1 in astra-network-ns3).
    uint32_t num_levels = topo->GetNumLevels();
    uint64_t max_hops =
        (num_levels > 1)
            ? std::max<uint64_t>(2, 2ULL * (num_levels - 1))
            : std::max<uint64_t>(
                  4,
                  static_cast<uint64_t>(
                      std::ceil(std::cbrt(static_cast<double>(hosts.GetN())))) *
                      2ULL);
    uint64_t tx_delay_ns = (cfg_.rdma_payload_size * 8ULL * 1000000000ULL) / nic_rate_bps;
    max_rtt_ns_ = (cfg_.rdma_max_rtt_ns > 0)
                      ? cfg_.rdma_max_rtt_ns
                      : (2 * max_hops * max_link_delay_ns + max_hops * tx_delay_ns);
    max_bdp_bytes_ = (cfg_.rdma_max_bdp_bytes > 0)
                         ? cfg_.rdma_max_bdp_bytes
                         : static_cast<uint32_t>((nic_rate_bps / 8) * max_rtt_ns_ / 1000000000ULL);

    // 2. Configure SwitchNodes & SwitchMmu in O(switches * degree).
    for (uint32_t lv = 1; lv < topo->GetNumLevels(); ++lv) {
        const NodeContainer& levelNodes = topo->GetLevel(lv);
        for (uint32_t idx = 0; idx < levelNodes.GetN(); ++idx) {
            Ptr<SwitchNode> sw = DynamicCast<SwitchNode>(levelNodes.Get(idx));
            if (!sw) {
                continue;
            }
            sw->SetAttribute("EcnEnabled", BooleanValue(cfg_.rdma_enable_qcn));
            sw->SetAttribute("CcMode", UintegerValue(cfg_.rdma_cc_mode));
            sw->SetAttribute("AckHighPrio", UintegerValue(cfg_.rdma_ack_high_prio ? 1 : 0));
            sw->SetAttribute("MaxRtt", UintegerValue(static_cast<uint32_t>(max_rtt_ns_)));
            sw->SetEcmpSeed(sw->GetId());

            uint32_t shift = 3;  // default 1/8
            for (uint32_t j = 1; j < sw->GetNDevices(); ++j) {
                Ptr<QbbNetDevice> dev = DynamicCast<QbbNetDevice>(sw->GetDevice(j));
                if (!dev) {
                    continue;
                }
                uint64_t rate = dev->GetDataRate().GetBitRate();
                uint32_t kmin = 400, kmax = 1600;
                double pmax = 0.2;
                GetDefaultEcnThresholds(rate, kmin, kmax, pmax);
                sw->m_mmu->ConfigEcn(j, kmin, kmax, pmax);

                uint64_t delay_ns = DynamicCast<QbbChannel>(dev->GetChannel())
                                        ->GetDelay()
                                        .GetTimeStep();
                uint32_t headroom = static_cast<uint32_t>(
                    (rate / 8) * delay_ns / 1000000000ULL * cfg_.rdma_headroom_factor);
                sw->m_mmu->ConfigHdrm(j, headroom);

                sw->m_mmu->pfc_a_shift[j] = shift;
                uint64_t r = rate;
                while (r > nic_rate_bps && sw->m_mmu->pfc_a_shift[j] > 0) {
                    sw->m_mmu->pfc_a_shift[j]--;
                    r /= 2;
                }
            }
            sw->m_mmu->ConfigNPort(sw->GetNDevices() - 1);
            sw->m_mmu->ConfigBufferSize(cfg_.rdma_buffer_mb * 1024 * 1024);
            sw->m_mmu->node_id = sw->GetId();
        }
    }

    // 3. Install RdmaHw & RdmaDriver on all level-0 hosts (O(N)).
    RdmaEgressQueue::ack_q_idx = cfg_.rdma_ack_high_prio ? 0 : 3;

    for (uint32_t i = 0; i < hosts.GetN(); ++i) {
        Ptr<Node> node = hosts.Get(i);
        Ptr<RdmaHw> rdmaHw = CreateObject<RdmaHw>();
        rdmaHw->SetAttribute("ClampTargetRate", BooleanValue(false));
        rdmaHw->SetAttribute("AlphaResumInterval", DoubleValue(1.0));
        rdmaHw->SetAttribute("RPTimer", DoubleValue(900.0));
        rdmaHw->SetAttribute("FastRecoveryTimes", UintegerValue(1));
        rdmaHw->SetAttribute("EwmaGain", DoubleValue(1.0 / 256.0));
        rdmaHw->SetAttribute("RateAI", DataRateValue(DataRate("50Mb/s")));
        rdmaHw->SetAttribute("RateHAI", DataRateValue(DataRate("100Mb/s")));
        rdmaHw->SetAttribute("L2BackToZero", BooleanValue(false));
        rdmaHw->SetAttribute("L2ChunkSize", UintegerValue(cfg_.rdma_l2_chunk_size));
        rdmaHw->SetAttribute("L2AckInterval", UintegerValue(cfg_.rdma_l2_ack_interval));
        rdmaHw->SetAttribute("CcMode", UintegerValue(cfg_.rdma_cc_mode));
        rdmaHw->SetAttribute("RateDecreaseInterval", DoubleValue(4.0));
        rdmaHw->SetAttribute("MinRate", DataRateValue(DataRate("100Mb/s")));
        rdmaHw->SetAttribute("Mtu", UintegerValue(cfg_.rdma_payload_size));
        rdmaHw->SetAttribute("MiThresh", UintegerValue(0));
        rdmaHw->SetAttribute("VarWin", BooleanValue(cfg_.rdma_var_win));
        rdmaHw->SetAttribute("FastReact", BooleanValue(cfg_.rdma_fast_react));
        rdmaHw->SetAttribute("MultiRate", BooleanValue(false));
        rdmaHw->SetAttribute("SampleFeedback", BooleanValue(false));
        rdmaHw->SetAttribute("TargetUtil", DoubleValue(cfg_.rdma_u_target));
        rdmaHw->SetAttribute("RateBound", BooleanValue(true));
        rdmaHw->SetAttribute("DctcpRateAI", DataRateValue(DataRate("1000Mb/s")));
        rdmaHw->SetPintSmplThresh(1.0);
        rdmaHw->SetAttribute("TotalPauseTimes", UintegerValue(0));

        // Wire host NIC selection -> Nüwa RuleBasedRouting (zero host m_rtTable!)
        Ptr<Ipv4> ipv4 = node->GetObject<Ipv4>();
        Ptr<RuleBasedRouting> rbr =
            ipv4 ? FindRuleBasedRouting(ipv4->GetRoutingProtocol()) : nullptr;
        if (rbr) {
            rdmaHw->SetExternalNicSelectCallback(MakeBoundCallback(
                +[](Ptr<RuleBasedRouting> routing,
                    Ipv4Address sip,
                    Ipv4Address dip,
                    uint16_t sport,
                    uint16_t dport) -> int32_t {
                    return routing->LookupOutInterface(
                        sip, dip, 0x11, sport, dport, nullptr, 0, true);
                },
                rbr));
            // Enable host-level transit forwarding on multi-interface / direct topologies
            // (e.g. 3D Torus, Mesh, BCube). Single-NIC hosts (Fat-Tree, Star) skip this for 0 overhead.
            if (ipv4->GetNInterfaces() > 2) {
                rdmaHw->SetExternalTransitRouteCallback(MakeBoundCallback(
                    +[](Ptr<RuleBasedRouting> routing,
                        Ptr<const Packet> p,
                        const CustomHeader& ch,
                        uint32_t inIf) -> int32_t {
                        uint16_t sport = 0;
                        uint16_t dport = 0;
                        if (ch.l3Prot == 0x11) {
                            sport = ch.udp.sport;
                            dport = ch.udp.dport;
                        } else if (ch.l3Prot == 0xFC || ch.l3Prot == 0xFD) {
                            sport = ch.ack.sport;
                            dport = ch.ack.dport;
                        } else if (ch.l3Prot == 0xFF) {
                            sport = ch.cnp.fid;
                            dport = 0;
                        }
                        return routing->LookupOutInterface(
                            Ipv4Address(ch.sip),
                            Ipv4Address(ch.dip),
                            ch.l3Prot,
                            sport,
                            dport,
                            p,
                            inIf,
                            false);
                    },
                    rbr));
            }
            // Attach NonMinimalRoutingTag on packet injection when host has a non-minimal policy
            // (e.g. Torus + Detour).
            if (rbr->GetNonMinimalPolicy() != nullptr) {
                rdmaHw->SetExternalPacketInjectCallback(MakeBoundCallback(
                    +[](Ptr<RuleBasedRouting> routing,
                        Ptr<Packet> p,
                        Ipv4Address sip,
                        Ipv4Address dip,
                        uint8_t l3Prot,
                        uint16_t sport,
                        uint16_t dport) {
                        routing->LookupOutInterface(
                            sip, dip, l3Prot, sport, dport, p, 0, true);
                    },
                    rbr));
            }
        }

        Ptr<RdmaDriver> rdma = CreateObject<RdmaDriver>();
        rdma->SetNode(node);
        rdma->SetRdmaHw(rdmaHw);
        node->AggregateObject(rdma);
        rdma->Init();
        rdma->TraceConnectWithoutContext(
            "QpComplete",
            MakeBoundCallback(
                +[](RdmaNuwaTransport* self, Ptr<RdmaQueuePair> q) {
                    self->HandleQpComplete(q);
                },
                this));
    }
}

uint16_t RdmaNuwaTransport::AllocateSrcPort(int src_id) {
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
    std::cerr << "Error: exhausted ephemeral RDMA ports on rank " << src_id << std::endl;
    std::exit(1);
}

Ipv4Address RdmaNuwaTransport::PickUpDstIp(int dst_id) const {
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

Ipv4Address RdmaNuwaTransport::PickSrcIpForDst(int src_id,
                                               Ipv4Address dst_ip,
                                               uint16_t src_port) const {
    Ptr<Ipv4> ipv4 = host_nodes_[src_id]->GetObject<Ipv4>();
    if (ipv4 && ipv4->GetNInterfaces() > 2) {
        Ptr<RuleBasedRouting> rbr = FindRuleBasedRouting(ipv4->GetRoutingProtocol());
        if (rbr) {
            int32_t out_if = rbr->LookupOutInterface(
                host_ips_[src_id], dst_ip, 0x11, src_port, kRdmaDstPort, nullptr, 0, true);
            if (out_if >= 1 && static_cast<uint32_t>(out_if) < ipv4->GetNInterfaces() &&
                ipv4->GetNAddresses(static_cast<uint32_t>(out_if)) > 0) {
                return ipv4->GetAddress(static_cast<uint32_t>(out_if), 0).GetLocal();
            }
        }
    }
    return host_ips_[src_id];
}

uint16_t RdmaNuwaTransport::SendFlow(int src_id,
                                     int dst_id,
                                     uint64_t bytes,
                                     int tag) {
    uint16_t src_port = AllocateSrcPort(src_id);
    uint64_t key = MakeFlowKey(src_id, src_port);

    if (bytes == 0 || src_id == dst_id) {
        Simulator::ScheduleNow(
            +[](RdmaNuwaTransport* self, uint64_t k, int s, int d, uint64_t b, int t, uint16_t p) {
                self->active_ports_.erase(k);
                self->on_complete_(s, d, b, t, p);
            },
            this, key, src_id, dst_id, bytes, tag, src_port);
        return src_port;
    }

    port_to_tag_[key] = tag;

    Ipv4Address dip = PickUpDstIp(dst_id);
    Ipv4Address sip = PickSrcIpForDst(src_id, dip, src_port);
    uint32_t win = cfg_.rdma_has_win ? max_bdp_bytes_ : 0;

    Ptr<RdmaDriver> rdma = host_nodes_[src_id]->GetObject<RdmaDriver>();
    rdma->AddQueuePair(static_cast<uint32_t>(src_id),
                       static_cast<uint32_t>(dst_id),
                       static_cast<uint64_t>(tag),
                       bytes,
                       kRdmaPg,
                       sip,
                       dip,
                       src_port,
                       kRdmaDstPort,
                       win,
                       max_rtt_ns_,
                       MakeCallback(&NoOpRdmaCallback),
                       MakeCallback(&NoOpRdmaCallback));
    return src_port;
}

void RdmaNuwaTransport::HandleQpComplete(Ptr<RdmaQueuePair> q) {
    auto sit = ip_to_rank_.find(q->sip.Get());
    auto dit = ip_to_rank_.find(q->dip.Get());
    if (sit == ip_to_rank_.end() || dit == ip_to_rank_.end()) {
        std::cerr << "Error: RDMA QpComplete unknown IP sip=" << q->sip
                  << " dip=" << q->dip << std::endl;
        std::exit(1);
    }
    int sid = sit->second;
    int did = dit->second;

    // Clean up RxQp on receiver (same as network_frontend/ns3/entry.h::qp_finish)
    Ptr<RdmaDriver> dst_rdma = host_nodes_[did]->GetObject<RdmaDriver>();
    dst_rdma->m_rdma->DeleteRxQp(q->sip.Get(), q->m_pg, q->sport);

    uint64_t key = MakeFlowKey(sid, q->sport);
    auto tit = port_to_tag_.find(key);
    if (tit == port_to_tag_.end()) {
        std::cerr << "Error: RDMA QpComplete missing tag for src=" << sid
                  << " dst=" << did << " sport=" << q->sport << std::endl;
        std::exit(1);
    }
    int tag = tit->second;
    port_to_tag_.erase(tit);
    active_ports_.erase(key);

    on_complete_(sid, did, q->m_size, tag, q->sport);
}

}  // namespace AstraNuwa
