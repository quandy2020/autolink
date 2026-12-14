/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/bridge_app.hpp"

#include <sys/resource.h>
#include <unistd.h>
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <thread>

#include "glog/logging.h"
#include <nlohmann/json.hpp>

#include "autolink/common/types.hpp"
#include "autolink/message/protobuf_factory.hpp"
#include "autolink/message/raw_message.hpp"
#include "autolink/parameter/parameter_service_names.hpp"
#include "autolink/service_discovery/topology_manager.hpp"
#include "autolink/time/clock.hpp"
#include "autolink/tools/bridge/autolink_control.hpp"
#include "autolink/tools/bridge/base64.hpp"
#include "autolink/tools/bridge/protobuf_schema.hpp"

namespace autolink {
namespace tools {
namespace {

uint32_t PendingQueueSizeFromEnv() {
    constexpr uint32_t kDefaultPendingQueueSize = 50;
    const char* value = std::getenv("AUTOLINK_PENDING_QUEUE_SIZE");
    if (!value) {
        return kDefaultPendingQueueSize;
    }
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed <= 0 ||
        parsed > std::numeric_limits<uint32_t>::max()) {
        return kDefaultPendingQueueSize;
    }
    return static_cast<uint32_t>(parsed);
}

bool Matches(const std::vector<std::regex>& whitelist,
             const std::string& name) {
    return whitelist.empty() ||
           std::any_of(whitelist.begin(), whitelist.end(),
                       [&name](const std::regex& regex) {
                           return std::regex_match(name, regex);
                       });
}

bool EndsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) ==
               0;
}

bool VisibleTopic(const std::vector<std::regex>& whitelist,
                  const std::string& name) {
    return !name.empty() && !EndsWith(name, SRV_CHANNEL_REQ_SUFFIX) &&
           !EndsWith(name, SRV_CHANNEL_RES_SUFFIX) &&
           !EndsWith(name, PARAMETER_EVENT_CHANNEL_SUFFIX) &&
           Matches(whitelist, name);
}

constexpr char kRawMessageType[] = "autolink.message.RawMessage";
constexpr auto kBridgeWakeInterval = std::chrono::milliseconds(200);
constexpr uint32_t kMaxReaderQosDepth = 25;
constexpr auto kReaderRetryInterval = std::chrono::seconds(1);
constexpr auto kMetricsInterval = std::chrono::seconds(1);
constexpr char kSystemInfoTopic[] = "/autolink/bridge/sysinfo";
constexpr char kClientCountTopic[] = "/autolink/bridge/client_count";
constexpr char kSystemInfoSchema[] = R"({
  "$schema":"https://json-schema.org/draft/2020-12/schema",
  "type":"object",
  "properties":{
    "logicalCpus":{"type":"integer"},
    "loadAverage1m":{"type":"number"},
    "processUserCpuUs":{"type":"integer"},
    "processSystemCpuUs":{"type":"integer"},
    "processPeakRssBytes":{"type":"integer"},
    "processRssBytes":{"type":"integer"},
    "hostMemoryTotalBytes":{"type":"integer"},
    "hostMemoryAvailableBytes":{"type":"integer"},
    "hostCpuTotalTicks":{"type":"integer"},
    "hostCpuBusyTicks":{"type":"integer"}
  }
})";
constexpr char kClientCountSchema[] = R"({
  "$schema":"https://json-schema.org/draft/2020-12/schema",
  "type":"object","properties":{"count":{"type":"integer","minimum":0}},
  "required":["count"]
})";

nlohmann::json ReadSystemInfo() {
    auto info = nlohmann::json::object();
    if (const auto cpus = std::thread::hardware_concurrency()) {
        info["logicalCpus"] = cpus;
    }
    double load;
    if (getloadavg(&load, 1) == 1) {
        info["loadAverage1m"] = load;
    }
    struct rusage usage {};
    if (getrusage(RUSAGE_SELF, &usage) == 0) {
        const auto cpu_micros = [](const timeval& time) {
            return static_cast<uint64_t>(time.tv_sec) * 1'000'000 +
                   static_cast<uint64_t>(time.tv_usec);
        };
        info["processUserCpuUs"] = cpu_micros(usage.ru_utime);
        info["processSystemCpuUs"] = cpu_micros(usage.ru_stime);
#if defined(__APPLE__)
        info["processPeakRssBytes"] = usage.ru_maxrss;
#elif defined(__linux__)
        info["processPeakRssBytes"] = static_cast<uint64_t>(usage.ru_maxrss) * 1024;
#endif
    }
#if defined(__linux__)
    std::ifstream statm("/proc/self/statm");
    uint64_t total_pages, resident_pages;
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size > 0 && (statm >> total_pages >> resident_pages)) {
        info["processRssBytes"] = resident_pages * static_cast<uint64_t>(page_size);
    }
    std::ifstream memory("/proc/meminfo");
    for (std::string line; std::getline(memory, line);) {
        std::istringstream entry(line);
        std::string key, unit;
        uint64_t kilobytes;
        if ((entry >> key >> kilobytes >> unit) && unit == "kB") {
            if (key == "MemTotal:") {
                info["hostMemoryTotalBytes"] = kilobytes * 1024;
            } else if (key == "MemAvailable:") {
                info["hostMemoryAvailableBytes"] = kilobytes * 1024;
            }
        }
    }
    std::ifstream cpu("/proc/stat");
    std::string label;
    uint64_t user, nice, system, idle, iowait, irq, softirq, steal;
    if ((cpu >> label >> user >> nice >> system >> idle >> iowait >> irq >>
         softirq >> steal) && label == "cpu") {
        const auto busy = user + nice + system + irq + softirq + steal;
        info["hostCpuBusyTicks"] = busy;
        info["hostCpuTotalTicks"] = busy + idle + iowait;
    }
#endif
    return info;
}

bool ApplyCapabilitySelection(bridge::BridgeOptions& options) {
    if (options.capabilities.empty()) {
        return true;
    }
    const std::set<std::string> configurable{"clientPublish",
                                             "parameters",
                                             "parametersSubscribe",
                                             "parameterWrite",
                                             "services",
                                             "connectionGraph",
                                             "assets",
                                             "time",
                                             "diagnostics",
                                             "systemInfo",
                                             "clientCount",
                                             "rawTopics",
                                             "clientPublishRaw"};
    for (const auto& capability : options.capabilities) {
        if (!configurable.count(capability)) {
            LOG(ERROR) << "Unknown bridge capability: " << capability;
            return false;
        }
    }
    const auto selected = [&](const char* capability) {
        return std::find(options.capabilities.begin(),
                         options.capabilities.end(),
                         capability) != options.capabilities.end();
    };
    if (!selected("clientPublish")) {
        options.client_topic_whitelist.clear();
    }
    if (!selected("services")) {
        options.call_service_whitelist.clear();
    }
    if (!selected("assets")) {
        options.asset_root.clear();
        options.asset_uri_allowlist.clear();
    }
    options.connection_graph &= selected("connectionGraph");
    options.publish_time &= selected("time");
    options.system_info = selected("systemInfo");
    options.client_count = selected("clientCount");
    options.allow_raw_topics &= selected("rawTopics");
    options.allow_raw_publish &= selected("clientPublishRaw");
    options.allow_parameter_read &= selected("parameters");
    options.allow_parameter_subscribe &= selected("parametersSubscribe");
    options.allow_parameter_write &= selected("parameterWrite");
    if (!options.allow_parameter_read && !options.allow_parameter_subscribe &&
        !options.allow_parameter_write) {
        options.parameter_whitelist.clear();
    }
    return true;
}
}  // namespace

BridgeApp::BridgeApp(bridge::BridgeOptions options)
    : options_(std::move(options)) {}

BridgeApp::~BridgeApp() {
    Stop();
}

bool BridgeApp::Start() {
    if (server_) {
        return true;
    }
    if (!ApplyCapabilitySelection(options_)) {
        return false;
    }
    topic_whitelist_.clear();
    service_whitelist_.clear();
    next_discovery_ = {};
    next_clock_ = {};
    next_metrics_ = {};
    system_info_channel_ = 0;
    client_count_channel_ = 0;
    demand_revision_ = 0;
    graph_epoch_ = 0;
    try {
        for (const auto& pattern : options_.topic_whitelist) {
            topic_whitelist_.emplace_back(pattern);
        }
        for (const auto& pattern : options_.service_whitelist) {
            service_whitelist_.emplace_back(pattern);
        }
    } catch (const std::regex_error& error) {
        LOG(ERROR) << "Invalid bridge whitelist: " << error.what();
        return false;
    }
    options_.system_info &= Matches(topic_whitelist_, kSystemInfoTopic);
    options_.client_count &= Matches(topic_whitelist_, kClientCountTopic);
    pending_queue_size_ = PendingQueueSizeFromEnv();
    node_ = CreateNode("autolink_bridge_" + std::to_string(getpid()));
    if (!node_) {
        return false;
    }
    try {
        auto control = bridge::CreateAutolinkControl(options_, node_);
        server_ = std::make_shared<bridge::WebSocketServer>(options_,
                                                            std::move(control));
        AddMetricsChannels();
    } catch (const std::exception& error) {
        LOG(ERROR) << "Cannot configure bridge controls: " << error.what();
        Stop();
        return false;
    }
    if (!server_->Start()) {
        Stop();
        return false;
    }
    auto* topology = service_discovery::TopologyManager::Instance();
    std::weak_ptr<bridge::WebSocketServer> weak_server = server_;
    const auto notify = [weak_server](const proto::ChangeMsg&) {
        if (auto server = weak_server.lock()) {
            server->NotifyTopologyChange();
        }
    };
    topology_listeners_.push_back(
        topology->channel_manager()->AddChangeListener(
            [notify, node_name = node_->Name(),
             graph = options_.connection_graph,
             whitelist = topic_whitelist_](const proto::ChangeMsg& change) {
                const auto& role = change.role_attr();
                if ((change.role_type() == proto::ROLE_WRITER ||
                     (graph && role.node_name() != node_name)) &&
                    VisibleTopic(whitelist, role.channel_name())) {
                    notify(change);
                }
            }));
    if (options_.connection_graph) {
        topology_listeners_.push_back(
            topology->node_manager()->AddChangeListener(notify));
        topology_listeners_.push_back(
            topology->service_manager()->AddChangeListener(
                [notify,
                 node_name = node_->Name()](const proto::ChangeMsg& change) {
                    if (change.role_type() == proto::ROLE_SERVER ||
                        (change.role_type() == proto::ROLE_CLIENT &&
                         change.role_attr().node_name() != node_name)) {
                        notify(change);
                    }
                }));
    }
    return true;
}

void BridgeApp::AddMetricsChannels() {
    if (options_.system_info) {
        system_info_channel_ = server_->AddChannels(
            {{kSystemInfoTopic, "json", "autolink.bridge.SystemInfo",
              kSystemInfoSchema, "jsonschema", {}}}).front();
    }
    if (options_.client_count) {
        client_count_channel_ = server_->AddChannels(
            {{kClientCountTopic, "json", "autolink.bridge.ClientCount",
              kClientCountSchema, "jsonschema", {}}}).front();
    }
}

void BridgeApp::PublishMetrics(const bridge::WebSocketServer::Demand& demand,
                               std::chrono::steady_clock::time_point now) {
    const bool system_info =
        system_info_channel_ != 0 && demand.channels.count(system_info_channel_);
    const bool client_count =
        client_count_channel_ != 0 && demand.channels.count(client_count_channel_);
    if (!system_info && !client_count) {
        next_metrics_ = {};
        return;
    }
    if (now < next_metrics_) {
        return;
    }
    next_metrics_ = now + kMetricsInterval;
    const auto timestamp = options_.publish_time
                               ? server_->SampleClock()
                               : bridge::WebSocketServer::SampleTime{
                                     Time::Now().ToNanosecond()};
    if (system_info) {
        server_->BroadcastMessage(
            system_info_channel_, timestamp,
            std::make_shared<const std::string>(ReadSystemInfo().dump()));
    }
    if (client_count) {
        const nlohmann::json count{{"count", demand.active_clients}};
        server_->BroadcastMessage(
            client_count_channel_, timestamp,
            std::make_shared<const std::string>(count.dump()));
    }
}

void BridgeApp::Stop() {
    for (auto& listener : topology_listeners_) {
        listener.Disconnect();
    }
    topology_listeners_.clear();
    if (server_) {
        server_->Stop();
    }
    for (auto& [topic, entry] : channels_) {
        RemoveReader(topic, entry);
    }
    channels_.clear();
    server_.reset();
    node_.reset();
}

void BridgeApp::RemoveReader(const std::string& topic, ChannelEntry& entry) {
    if (entry.reading) {
        node_->DeleteReader(topic);
    }
    if (entry.reading ||
        entry.retry_reader_at != std::chrono::steady_clock::time_point{}) {
        server_->UpdateReaderStatus(entry.id, entry.reader_qos,
                                    bridge::WebSocketServer::ReaderState::Idle);
    }
    entry.reading = false;
    entry.retry_reader_at = {};
}

void BridgeApp::CreateReader(const std::string& topic, ChannelEntry& entry) {
    ReaderConfig config;
    config.channel_name = topic;
    config.pending_queue_size = pending_queue_size_;
    config.qos_profile.set_depth(entry.reader_qos.depth);
    if (entry.reader_qos.best_effort) {
        config.qos_profile.set_reliability(
            proto::QosReliabilityPolicy::RELIABILITY_BEST_EFFORT);
    }
    if (entry.reader_qos.transient_local) {
        config.qos_profile.set_durability(
            proto::QosDurabilityPolicy::DURABILITY_TRANSIENT_LOCAL);
    }
    std::weak_ptr<bridge::WebSocketServer> weak_server = server_;
    entry.reading =
        node_->CreateReader<message::RawMessage>(
            config,
            [weak_server, id = entry.id, type = entry.message_type,
             codec = entry.json_codec, publish_time = options_.publish_time,
             foxglove = entry.foxglove, foxglove_source = entry.foxglove_source](
                const std::shared_ptr<const message::RawMessage>& message) {
                auto server = weak_server.lock();
                if (!server || !message) {
                    return;
                }
                const auto timestamp = publish_time
                    ? server->SampleClock()
                    : bridge::WebSocketServer::SampleTime{
                          message->timestamp != 0 ? message->timestamp
                                                  : Time::Now().ToNanosecond()};
                if (foxglove != bridge::FoxgloveKind::kNone && foxglove_source) {
                    if (!server->ShouldTranscode(id)) {
                        return;
                    }
                    auto decoded = foxglove_source->Parse(message->message);
                    auto payload = std::make_shared<std::string>();
                    if (!decoded ||
                        !bridge::EncodeFoxglove(foxglove, *decoded, payload.get())) {
                        LOG_EVERY_N(WARNING, 100)
                            << "Bridge foxglove encode failed for " << type;
                        return;
                    }
                    server->BroadcastMessage(id, timestamp, std::move(payload),
                                             false);
                    return;
                }
                // Keep the original buffer alive across asynchronous sends.
                const bool json_ready = server->BroadcastMessage(
                    id, timestamp, std::shared_ptr<const std::string>(
                                       message, &message->message),
                    codec != nullptr);
                if (!codec || !json_ready) {
                    return;
                }
                auto payload = std::make_shared<std::string>();
                if (codec->DecodeJson(message->message, payload.get(), true)) {
                    server->BroadcastMessage(id, timestamp, std::move(payload));
                } else {
                    LOG_EVERY_N(WARNING, 100)
                        << "Bridge JSON encode failed for " << type;
                }
            }) != nullptr;
    server_->UpdateReaderStatus(
        entry.id, entry.reader_qos,
        entry.reading ? bridge::WebSocketServer::ReaderState::Active
                      : bridge::WebSocketServer::ReaderState::Failed);
    if (!entry.reading) {
        entry.retry_reader_at =
            std::chrono::steady_clock::now() + kReaderRetryInterval;
        LOG_EVERY_N(WARNING, 100)
            << "Cannot create bridge reader for " << topic
            << " (" << entry.message_type << ")";
    }
}

void BridgeApp::Refresh() {
    const auto now = std::chrono::steady_clock::now();
    const auto demand = server_->TakeDemand();
    demand_revision_ = demand.revision;
    const bool graph = options_.connection_graph && demand.graph;
    if (demand.topology_changed || now >= next_discovery_ ||
        (graph && demand.graph_epoch != graph_epoch_)) {
        RefreshTopology(graph, demand.graph_epoch);
        next_discovery_ = now + std::chrono::milliseconds(500);
    } else if (graph && demand.graph_snapshot_pending) {
        server_->SendPendingGraphSnapshots(demand.graph_epoch);
    }
    graph_epoch_ = graph ? demand.graph_epoch : 0;

    if (options_.publish_time && now >= next_clock_) {
        server_->BroadcastTime();
        next_clock_ = now + kBridgeWakeInterval;
    }
    PublishMetrics(demand, now);
    for (auto& [topic, entry] : channels_) {
        if (entry.id != 0 &&
            (!entry.retained_writers.empty() || demand.channels.count(entry.id))) {
            if (!entry.reading && now >= entry.retry_reader_at) {
                CreateReader(topic, entry);
            }
        } else {
            RemoveReader(topic, entry);
        }
    }
}

void BridgeApp::WaitForWork() {
    auto deadline =
        std::min(std::chrono::steady_clock::now() + kBridgeWakeInterval,
                 next_discovery_);
    if (options_.publish_time) {
        deadline = std::min(deadline, next_clock_);
    }
    server_->WaitForDemandChange(demand_revision_, deadline);
}

void BridgeApp::RefreshTopology(bool graph_requested, uint64_t graph_epoch) {
    auto* topology = service_discovery::TopologyManager::Instance();
    auto channel_manager = topology->channel_manager();
    std::vector<proto::RoleAttributes> writers;
    channel_manager->GetWriters(&writers);

    bridge::ConnectionGraph graph;
    // Select one schema per topic. Hide ambiguous types instead of decoding
    // the same topic with an arbitrary publisher's schema.
    std::map<std::string, const proto::RoleAttributes*> candidates;
    struct TopicQos {
        bridge::ReaderQos reader;
        WriterSet transient_writers;
        bool all_transient = true;
    };
    std::map<std::string, TopicQos> topic_qos;
    const auto depth_limit = std::min(pending_queue_size_, kMaxReaderQosDepth);
    for (const auto& writer : writers) {
        const auto& topic = writer.channel_name();
        if ((system_info_channel_ && topic == kSystemInfoTopic) ||
            (client_count_channel_ && topic == kClientCountTopic)) {
            continue;
        }
        if (!VisibleTopic(topic_whitelist_, topic)) {
            continue;
        }
        if (graph_requested && !writer.node_name().empty()) {
            graph.publishers[topic].insert(writer.node_name());
        }
        auto& qos = topic_qos[topic];
        const auto& offered = writer.qos_profile();
        qos.reader.depth =
            std::max(qos.reader.depth, std::min(depth_limit, offered.depth()));
        qos.reader.best_effort |= offered.reliability() ==
            proto::QosReliabilityPolicy::RELIABILITY_BEST_EFFORT;
        if (offered.durability() ==
            proto::QosDurabilityPolicy::DURABILITY_TRANSIENT_LOCAL) {
            qos.transient_writers.emplace(writer.host_name(), writer.process_id(),
                                          writer.id());
        } else {
            qos.all_transient = false;
        }
        const bool raw = writer.message_type() == kRawMessageType;
        if (writer.message_type().empty() ||
            (raw && !options_.allow_raw_topics)) {
            continue;
        }
        auto [it, added] = candidates.emplace(topic, &writer);
        if (!added && it->second && !raw) {
            if (it->second->message_type() == kRawMessageType) {
                it->second = &writer;
            } else if (it->second->message_type() != writer.message_type() ||
                       (!it->second->proto_desc().empty() &&
                        !writer.proto_desc().empty() &&
                        it->second->proto_desc() != writer.proto_desc())) {
                it->second = nullptr;
            } else if (it->second->proto_desc().empty()) {
                it->second = &writer;
            }
        }
    }
    for (auto& [_, qos] : topic_qos) {
        qos.reader.transient_local = qos.all_transient;
        if (!qos.all_transient) {
            qos.transient_writers.clear();
        }
    }

    std::vector<bridge::ChannelId> removed;
    for (auto it = channels_.begin(); it != channels_.end();) {
        const auto writer = candidates.find(it->first);
        if (writer == candidates.end() || !writer->second ||
            writer->second->message_type() != it->second.message_type ||
            writer->second->proto_desc() != it->second.proto_desc ||
            topic_qos.at(it->first).transient_writers !=
                it->second.retained_writers) {
            RemoveReader(it->first, it->second);
            if (it->second.id != 0) {
                removed.push_back(it->second.id);
            }
            it = channels_.erase(it);
        } else {
            auto& entry = it->second;
            const auto& qos = topic_qos.at(it->first).reader;
            if (entry.reader_qos != qos) {
                RemoveReader(it->first, entry);
                entry.reader_qos = qos;
                server_->UpdateReaderStatus(
                    entry.id, qos, bridge::WebSocketServer::ReaderState::Idle);
            }
            ++it;
        }
    }
    server_->RemoveChannels(removed);

    std::vector<bridge::ChannelWithoutId> announcements;
    std::vector<std::pair<std::string, ChannelEntry>> entries;
    for (const auto& [topic, writer] : candidates) {
        if (!writer || channels_.count(topic)) {
            continue;
        }
        const auto& type = writer->message_type();
        bridge::ChannelWithoutId channel;
        channel.topic = topic;
        channel.encoding = type == kRawMessageType ? "raw" : options_.encoding;
        channel.schema_name = type;
        const auto& qos = topic_qos.at(topic);
        channel.retain_latest = qos.reader.transient_local;
        channel.reader_qos = qos.reader;
        std::shared_ptr<const bridge::ProtobufSchema> codec;
        if (channel.encoding == "protobuf") {
            std::string desc = writer->proto_desc();
            if (desc.empty()) {
                message::ProtobufFactory::Instance()->GetDescriptorString(
                    type, &desc);
            }
            std::string schema;
            if (!bridge::BuildDescriptorSet(type, desc, &schema)) {
                continue;
            }
            channel.schema = bridge::Base64Encode(schema);
            channel.schema_encoding = "protobuf";
        } else if (type != kRawMessageType) {
            codec = bridge::ProtobufSchema::Create(type, writer->proto_desc());
            if (!codec) {
                continue;
            }
            channel.schema = codec->JsonSchema();
            channel.schema_encoding = "jsonschema";
            channel.protobuf_schema =
                bridge::Base64Encode(codec->DescriptorSet());
        }
        std::shared_ptr<const bridge::ProtobufSchema> foxglove_source;
        auto foxglove = bridge::FoxgloveKind::kNone;
        if (options_.subprotocol == "foxglove" && type != kRawMessageType) {
            foxglove = bridge::MatchFoxglove(type);
        }
        if (foxglove != bridge::FoxgloveKind::kNone) {
            std::string desc = writer->proto_desc();
            if (desc.empty()) {
                message::ProtobufFactory::Instance()->GetDescriptorString(
                    type, &desc);
            }
            foxglove_source = bridge::ProtobufSchema::Create(type, desc);
            const auto* descriptor = bridge::FoxgloveDescriptor(foxglove);
            if (!foxglove_source || !descriptor) {
                continue;
            }
            channel.encoding = "protobuf";
            channel.schema_name = descriptor->full_name();
            channel.schema = bridge::FoxgloveSchemaBase64(foxglove);
            channel.schema_encoding = "protobuf";
            channel.protobuf_schema.clear();
            codec.reset();
        }
        announcements.push_back(std::move(channel));
        ChannelEntry made;
        made.id = 0;
        made.message_type = type;
        made.proto_desc = writer->proto_desc();
        made.json_codec = std::move(codec);
        made.retained_writers = qos.transient_writers;
        made.reader_qos = qos.reader;
        made.foxglove_source = std::move(foxglove_source);
        made.foxglove = foxglove;
        entries.emplace_back(topic, std::move(made));
    }
    // The returned IDs follow the announcement order.
    const auto ids = server_->AddChannels(std::move(announcements));
    for (size_t index = 0; index < ids.size(); ++index) {
        auto& [topic, entry] = entries[index];
        entry.id = ids[index];
        channels_.emplace(std::move(topic), std::move(entry));
    }

    if (graph_requested) {
        std::vector<proto::RoleAttributes> readers;
        channel_manager->GetReaders(&readers);
        for (const auto& reader : readers) {
            if ((system_info_channel_ && reader.channel_name() == kSystemInfoTopic) ||
                (client_count_channel_ && reader.channel_name() == kClientCountTopic)) {
                continue;
            }
            if (reader.node_name() != node_->Name() &&
                !reader.node_name().empty() &&
                VisibleTopic(topic_whitelist_, reader.channel_name())) {
                graph.subscribers[reader.channel_name()].insert(
                    reader.node_name());
            }
        }
        std::vector<proto::RoleAttributes> services;
        topology->service_manager()->GetServers(&services);
        for (const auto& service : services) {
            if (!service.node_name().empty() &&
                !service.service_name().empty() &&
                Matches(service_whitelist_, service.service_name())) {
                graph.services[service.service_name()].insert(
                    service.node_name());
            }
        }
        std::vector<proto::RoleAttributes> callers;
        topology->service_manager()->GetClients(&callers);
        for (const auto& caller : callers) {
            if (caller.node_name() != node_->Name() &&
                !caller.node_name().empty() && !caller.service_name().empty() &&
                Matches(service_whitelist_, caller.service_name())) {
                graph.service_callers[caller.service_name()].insert(
                    caller.node_name());
            }
        }
        for (const auto* edges : {&graph.publishers, &graph.subscribers,
                                  &graph.services, &graph.service_callers}) {
            for (const auto& [_, names] : *edges) {
                graph.nodes.insert(names.begin(), names.end());
            }
        }
        if (topic_whitelist_.empty() && service_whitelist_.empty()) {
            std::vector<proto::RoleAttributes> nodes;
            topology->node_manager()->GetNodes(&nodes);
            for (const auto& node : nodes) {
                if (!node.node_name().empty() &&
                    node.node_name() != node_->Name()) {
                    graph.nodes.insert(node.node_name());
                }
            }
        }
        server_->UpdateGraph(std::move(graph), graph_epoch);
    }
}

}  // namespace tools
}  // namespace autolink
