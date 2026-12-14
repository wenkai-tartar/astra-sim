/******************************************************************************
This source code is licensed under the MIT license found in the
LICENSE file in the root directory of this source tree.
*******************************************************************************/

#include "astra-sim/common/AstraNetworkAPI.hh"
#include "astra-sim/system/Sys.hh"
#include "extern/remote_memory_backend/analytical/AnalyticalRemoteMemory.hh"
#include <json/json.hpp>

// Avoid macro collision between spdlog (<syslog.h>) and ns-3 LogLevel enums.
#define NS3_LOG_COMPAT_UNDEF_SYSLOG
#include "astra-sim/network_frontend/ns3/ns3_log_monkey_patch.h"

#include "RdmaNuwaTransport.hh"
#include "TcpNuwaTransport.hh"
#include "ns3/core-module.h"
#include "ns3/datacenter-module.h"

#undef NS3_LOG_COMPAT_UNDEF_SYSLOG
#include "astra-sim/network_frontend/ns3/ns3_log_monkey_patch.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <queue>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

using namespace std;
using namespace ns3;
using json = nlohmann::json;

namespace {

// ---------------------------------------------------------------------------
// Flow & Callback Tracking (aligned with network_frontend/ns3/entry.h,
// upgraded to uint64_t byte counts and O(N) transport state).
// ---------------------------------------------------------------------------
struct MsgEvent {
    int src_id = 0;
    int dst_id = 0;
    int type = 0;
    uint64_t remaining_msg_bytes = 0;
    int64_t start_ns = 0;
    void* fun_arg = nullptr;
    void (*msg_handler)(void* fun_arg) = nullptr;

    MsgEvent() = default;
    MsgEvent(int src,
             int dst,
             int t,
             uint64_t bytes,
             void* arg,
             void (*handler)(void*))
        : src_id(src),
          dst_id(dst),
          type(t),
          remaining_msg_bytes(bytes),
          start_ns(Simulator::Now().GetNanoSeconds()),
          fun_arg(arg),
          msg_handler(handler) {}

    void callHandler() const {
        if (msg_handler) {
            msg_handler(fun_arg);
        }
    }
};

// Key: <tag, <src_id, dst_id>>
using MsgEventKey = pair<int, pair<int, int>>;

map<pair<MsgEventKey, uint16_t>, MsgEvent> sim_send_waiting_hash;
map<MsgEventKey, queue<MsgEvent>> sim_recv_waiting_hash;
map<MsgEventKey, uint64_t> received_msg_standby_hash;

unique_ptr<AstraNuwa::INuwaTransport> g_transport;
Ptr<StructuredTopology> g_topo;
uint64_t g_completed_flows = 0;
string fct_output_path;
ofstream g_fct_out;

void notify_sender_sending_finished(int src_id,
                                    int dst_id,
                                    uint64_t message_size,
                                    int tag,
                                    uint16_t src_port) {
    auto send_key = make_pair(make_pair(tag, make_pair(src_id, dst_id)), src_port);
    auto it = sim_send_waiting_hash.find(send_key);
    if (it == sim_send_waiting_hash.end()) {
        cerr << "Error: cannot find send_event for tag=" << tag
             << " src=" << src_id << " dst=" << dst_id
             << " sport=" << src_port << endl;
        exit(1);
    }
    MsgEvent send_event = it->second;
    if (send_event.remaining_msg_bytes != message_size) {
        cerr << "Error: send size mismatch for tag=" << tag
             << " src=" << src_id << " dst=" << dst_id
             << " expected=" << send_event.remaining_msg_bytes
             << " actual=" << message_size << endl;
        exit(1);
    }
    if (g_fct_out.is_open()) {
        int64_t now_ns = Simulator::Now().GetNanoSeconds();
        g_fct_out << src_id << " " << dst_id << " " << src_port << " 9000 "
                  << message_size << " " << tag << " "
                  << send_event.start_ns << " " << (now_ns - send_event.start_ns) << "\n";
    }
    sim_send_waiting_hash.erase(it);
    send_event.callHandler();
}

void notify_receiver_receive_data(int src_id,
                                  int dst_id,
                                  uint64_t message_size,
                                  int tag) {
    MsgEventKey recv_key = make_pair(tag, make_pair(src_id, dst_id));
    uint64_t remaining_bytes = message_size;

    auto waiting_it = sim_recv_waiting_hash.find(recv_key);
    if (waiting_it != sim_recv_waiting_hash.end()) {
        queue<MsgEvent>& waiting_events = waiting_it->second;
        while (!waiting_events.empty() && remaining_bytes > 0) {
            MsgEvent& front_event = waiting_events.front();
            if (remaining_bytes < front_event.remaining_msg_bytes) {
                front_event.remaining_msg_bytes -= remaining_bytes;
                remaining_bytes = 0;
                break;
            } else {
                remaining_bytes -= front_event.remaining_msg_bytes;
                MsgEvent completed_event = front_event;
                waiting_events.pop();
                completed_event.callHandler();
            }
        }
        // Handle 0-byte receives if queued.
        while (!waiting_events.empty() &&
               waiting_events.front().remaining_msg_bytes == 0) {
            MsgEvent completed_event = waiting_events.front();
            waiting_events.pop();
            completed_event.callHandler();
        }
        if (waiting_events.empty()) {
            sim_recv_waiting_hash.erase(waiting_it);
        }
    }

    if (remaining_bytes > 0) {
        received_msg_standby_hash[recv_key] += remaining_bytes;
    }
}

void on_flow_finished(int src_id,
                      int dst_id,
                      uint64_t bytes,
                      int tag,
                      uint16_t src_port) {
    ++g_completed_flows;
    notify_sender_sending_finished(src_id, dst_id, bytes, tag, src_port);
    notify_receiver_receive_data(src_id, dst_id, bytes, tag);
}

class NuwaBackendCompletionTracker {
  public:
    explicit NuwaBackendCompletionTracker(int num_ranks)
        : num_unfinished_ranks_(num_ranks),
          completion_tracker_(num_ranks, 0) {}

    void mark_rank_as_finished(int rank) {
        if (completion_tracker_[rank] == 0) {
            completion_tracker_[rank] = 1;
            --num_unfinished_ranks_;
        }
        if (num_unfinished_ranks_ == 0) {
            if (g_fct_out.is_open()) {
                g_fct_out.flush();
                g_fct_out.close();
            }
            bool clean = sim_send_waiting_hash.empty() &&
                         sim_recv_waiting_hash.empty() &&
                         received_msg_standby_hash.empty();
            cout << "[ASTRA-sim + Nuwa] All " << completion_tracker_.size()
                 << " ranks finished at " << Simulator::Now().GetNanoSeconds()
                 << " ns (" << g_completed_flows << " flows completed, "
                 << "residual_send=" << sim_send_waiting_hash.size()
                 << ", residual_recv=" << sim_recv_waiting_hash.size()
                 << ", residual_standby=" << received_msg_standby_hash.size()
                 << ")." << endl;
            Simulator::Stop();
            Simulator::Destroy();
            exit(clean ? 0 : 2);
        }
    }

  private:
    int num_unfinished_ranks_;
    vector<int> completion_tracker_;
};

class AstraSimNuwaNetwork : public AstraSim::AstraNetworkAPI {
  public:
    AstraSimNuwaNetwork(int rank, NuwaBackendCompletionTracker* tracker)
        : AstraNetworkAPI(rank), completion_tracker_(tracker) {}

    ~AstraSimNuwaNetwork() override = default;

    void sim_notify_finished() override {
        completion_tracker_->mark_rank_as_finished(rank);
    }

    AstraSim::timespec_t sim_get_time() override {
        AstraSim::timespec_t ts;
        ts.time_res = AstraSim::NS;
        ts.time_val = Simulator::Now().GetNanoSeconds();
        return ts;
    }

    void sim_schedule(AstraSim::timespec_t delta,
                      void (*fun_ptr)(void* fun_arg),
                      void* fun_arg) override {
        Simulator::Schedule(NanoSeconds(delta.time_val), fun_ptr, fun_arg);
    }

    int sim_send(void*,
                 uint64_t message_size,
                 int,
                 int dst_id,
                 int tag,
                 AstraSim::sim_request*,
                 void (*msg_handler)(void* fun_arg),
                 void* fun_arg) override {
        int src_id = rank;
        uint16_t src_port = g_transport->SendFlow(src_id, dst_id, message_size, tag);
        MsgEvent send_event(src_id, dst_id, 0, message_size, fun_arg, msg_handler);
        auto send_key = make_pair(make_pair(tag, make_pair(src_id, dst_id)), src_port);
        sim_send_waiting_hash[send_key] = send_event;
        return 0;
    }

    int sim_recv(void*,
                 uint64_t message_size,
                 int,
                 int src_id,
                 int tag,
                 AstraSim::sim_request*,
                 void (*msg_handler)(void* fun_arg),
                 void* fun_arg) override {
        int dst_id = rank;
        MsgEvent recv_event(src_id, dst_id, 1, message_size, fun_arg, msg_handler);
        MsgEventKey recv_key = make_pair(tag, make_pair(src_id, dst_id));

        auto standby_it = received_msg_standby_hash.find(recv_key);
        if (standby_it != received_msg_standby_hash.end()) {
            uint64_t received_bytes = standby_it->second;
            if (received_bytes == message_size) {
                received_msg_standby_hash.erase(standby_it);
                recv_event.callHandler();
            } else if (received_bytes > message_size) {
                standby_it->second = received_bytes - message_size;
                recv_event.callHandler();
            } else {
                received_msg_standby_hash.erase(standby_it);
                recv_event.remaining_msg_bytes -= received_bytes;
                sim_recv_waiting_hash[recv_key].push(recv_event);
            }
        } else {
            sim_recv_waiting_hash[recv_key].push(recv_event);
        }
        return 0;
    }

  private:
    NuwaBackendCompletionTracker* completion_tracker_;
};

// Command-line arguments (matching ASTRA-sim ns-3 frontend flags).
string workload_configuration;
string system_configuration;
string network_configuration;
string memory_configuration;
string comm_group_configuration = "empty";
string logical_topology_configuration;
string logging_configuration = "empty";
int num_queues_per_dim = 1;
double comm_scale = 1.0;
double injection_scale = 1.0;
bool rendezvous_protocol = false;
vector<int> logical_dims;
int num_npus = 1;
vector<int> queues_per_dim;

void read_logical_topo_config(const string& path, vector<int>& dims) {
    ifstream inFile(path);
    if (!inFile) {
        cerr << "Unable to open logical topology file: " << path << endl;
        exit(1);
    }
    json j;
    inFile >> j;
    if (j.contains("logical-dims")) {
        for (const auto& dim_val : j["logical-dims"]) {
            if (dim_val.is_string()) {
                dims.push_back(stoi(dim_val.get<string>()));
            } else {
                dims.push_back(dim_val.get<int>());
            }
        }
    }
    stringstream dimstr;
    for (int d : dims) {
        num_npus *= d;
        dimstr << d << ",";
    }
    cout << "There are " << num_npus << " npus: " << dimstr.str() << endl;
    queues_per_dim = vector<int>(dims.size(), num_queues_per_dim);
}

void parse_args(int argc, char* argv[]) {
    CommandLine cmd;
    cmd.AddValue("workload-configuration", "Workload configuration file", workload_configuration);
    cmd.AddValue("system-configuration", "System configuration file", system_configuration);
    cmd.AddValue("network-configuration", "Nuwa network configuration JSON file", network_configuration);
    cmd.AddValue("remote-memory-configuration", "Memory configuration file", memory_configuration);
    cmd.AddValue("comm-group-configuration", "Communicator group configuration file", comm_group_configuration);
    cmd.AddValue("logical-topology-configuration", "Logical topology configuration file", logical_topology_configuration);
    cmd.AddValue("logging-configuration", "Logging configuration file", logging_configuration);
    cmd.AddValue("num-queues-per-dim", "Number of queues per each dimension", num_queues_per_dim);
    cmd.AddValue("comm-scale", "Communication scale", comm_scale);
    cmd.AddValue("injection-scale", "Injection scale", injection_scale);
    cmd.AddValue("rendezvous-protocol", "Whether to enable rendezvous protocol", rendezvous_protocol);
    cmd.AddValue("fct-output", "Optional path to write per-flow FCT trace", fct_output_path);
    cmd.Parse(argc, argv);
}

string resolve_path(const filesystem::path& base_dir, const string& maybe_rel) {
    if (maybe_rel.empty()) {
        return "";
    }
    filesystem::path p(maybe_rel);
    if (p.is_absolute() || filesystem::exists(p)) {
        return p.string();
    }
    return (base_dir / p).string();
}

void setup_nuwa_simulation(const string& net_cfg_path) {
    ifstream ifs(net_cfg_path);
    if (!ifs.is_open()) {
        cerr << "Unable to open network configuration file: " << net_cfg_path << endl;
        exit(1);
    }
    json j;
    ifs >> j;

    filesystem::path cfg_dir = filesystem::path(net_cfg_path).parent_path();
    string topo_path;
    string failure_path;
    bool failure_pre_apply = false;
    string routing_override;
    AstraNuwa::TransportConfig transport_cfg;

    if (j.contains("levels")) {
        // Direct Nüwa topology JSON.
        topo_path = net_cfg_path;
    } else {
        topo_path = resolve_path(cfg_dir, j.at("topology_file").get<string>());
        if (j.contains("failure_file") && !j["failure_file"].is_null()) {
            failure_path = resolve_path(cfg_dir, j["failure_file"].get<string>());
        }
        failure_pre_apply = j.value("failure_pre_apply", false);
        routing_override = j.value("routing", "");
        if (j.contains("transport") && j["transport"].is_object()) {
            const auto& t = j["transport"];
            transport_cfg.protocol = t.value("protocol", transport_cfg.protocol);
            transport_cfg.cc = t.value("cc", transport_cfg.cc);
            transport_cfg.segment_size = t.value("segment_size", transport_cfg.segment_size);
            transport_cfg.buffer_size = t.value("buffer_size", transport_cfg.buffer_size);
            transport_cfg.enable_ecn = t.value("enable_ecn", transport_cfg.enable_ecn);
            transport_cfg.rdma_cc_mode = t.value("cc_mode", transport_cfg.rdma_cc_mode);
            transport_cfg.rdma_payload_size = t.value("payload_size", transport_cfg.rdma_payload_size);
            transport_cfg.rdma_buffer_mb = t.value("buffer_mb", transport_cfg.rdma_buffer_mb);
            transport_cfg.rdma_pause_time = t.value("pause_time", transport_cfg.rdma_pause_time);
            transport_cfg.rdma_headroom_factor = t.value("headroom_factor", transport_cfg.rdma_headroom_factor);
            transport_cfg.rdma_enable_qcn = t.value("enable_qcn", transport_cfg.rdma_enable_qcn);
            transport_cfg.rdma_dynamic_pfc = t.value("dynamic_pfc", transport_cfg.rdma_dynamic_pfc);
            transport_cfg.rdma_has_win = t.value("has_win", transport_cfg.rdma_has_win);
            transport_cfg.rdma_var_win = t.value("var_win", transport_cfg.rdma_var_win);
            transport_cfg.rdma_fast_react = t.value("fast_react", transport_cfg.rdma_fast_react);
            transport_cfg.rdma_ack_high_prio = t.value("ack_high_prio", transport_cfg.rdma_ack_high_prio);
            transport_cfg.rdma_max_rtt_ns = t.value("max_rtt_ns", transport_cfg.rdma_max_rtt_ns);
            transport_cfg.rdma_max_bdp_bytes = t.value("max_bdp_bytes", transport_cfg.rdma_max_bdp_bytes);
            transport_cfg.rdma_u_target = t.value("u_target", transport_cfg.rdma_u_target);
        }
    }

    auto link_mode = (transport_cfg.protocol == "rdma")
                         ? TopologyHelper::LinkMode::QbbRdma
                         : TopologyHelper::LinkMode::PointToPoint;
    if (transport_cfg.protocol == "rdma") {
        AstraNuwa::RdmaNuwaTransport::ConfigureDefaults(transport_cfg);
    }

    auto t0 = chrono::steady_clock::now();
    g_topo = JsonTopologyHelper::BuildFromFile(
        topo_path, failure_path, failure_pre_apply, routing_override, link_mode);
    auto t1 = chrono::steady_clock::now();
    double init_ms = chrono::duration<double, milli>(t1 - t0).count();
    cout << "[ASTRA-sim + Nuwa] Topology & routing initialized in " << init_ms
         << " ms (protocol=" << transport_cfg.protocol
         << ", hosts=" << g_topo->GetLevel(0).GetN()
         << ", total_nodes=" << g_topo->GetAll().GetN() << ")." << endl;

    if (transport_cfg.protocol == "tcp") {
        g_transport = make_unique<AstraNuwa::TcpNuwaTransport>();
    } else if (transport_cfg.protocol == "rdma") {
        g_transport = make_unique<AstraNuwa::RdmaNuwaTransport>();
    } else {
        cerr << "Error: unsupported transport protocol: " << transport_cfg.protocol << endl;
        exit(1);
    }
    if (!fct_output_path.empty()) {
        g_fct_out.open(fct_output_path);
        if (!g_fct_out.is_open()) {
            cerr << "Error: cannot open fct-output file: " << fct_output_path << endl;
            exit(1);
        }
    }
    g_transport->Init(g_topo, num_npus, transport_cfg, on_flow_finished);
}

}  // namespace

int main(int argc, char* argv[]) {
    cout << "ASTRA-sim + Nuwa" << endl;

    parse_args(argc, argv);
    AstraSim::LoggerFactory::init(logging_configuration);
    read_logical_topo_config(logical_topology_configuration, logical_dims);

    vector<AstraSimNuwaNetwork*> networks(num_npus, nullptr);
    vector<AstraSim::Sys*> systems(num_npus, nullptr);
    auto* mem = new Analytical::AnalyticalRemoteMemory(memory_configuration);
    auto* completion_tracker = new NuwaBackendCompletionTracker(num_npus);

    for (int npu_id = 0; npu_id < num_npus; ++npu_id) {
        networks[npu_id] = new AstraSimNuwaNetwork(npu_id, completion_tracker);
        systems[npu_id] = new AstraSim::Sys(
            npu_id, workload_configuration, comm_group_configuration,
            system_configuration, mem, networks[npu_id], logical_dims,
            queues_per_dim, injection_scale, comm_scale, rendezvous_protocol);
    }

    setup_nuwa_simulation(network_configuration);

    for (int i = 0; i < num_npus; ++i) {
        systems[i]->workload->fire();
    }

    Simulator::Run();
    Simulator::Destroy();
    return 0;
}
