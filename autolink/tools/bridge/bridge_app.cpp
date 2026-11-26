/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/bridge_app.hpp"

#include <cstdlib>
#include <unistd.h>
#include <utility>

#include "glog/logging.h"

#include "autolink/service_discovery/topology_manager.hpp"
#include "autolink/time/time.hpp"
#include "autolink/tools/bridge/base64.hpp"
#include "autolink/tools/cli/proto_json.hpp"

namespace autolink {
namespace tools {

namespace {

int32_t PendingQueueSizeFromEnv() {
    constexpr int32_t kDefaultPendingQueueSize = 50;
    const char* value = std::getenv("AUTOLINK_PENDING_QUEUE_SIZE");
    if (value == nullptr) {
        return kDefaultPendingQueueSize;
    }
    char* end = nullptr;
    const long parsed = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || parsed <= 0) {
        return kDefaultPendingQueueSize;
    }
    return static_cast<int32_t>(parsed);
}

}  // namespace

BridgeApp::BridgeApp(foxglove::BridgeOptions options)
    : options_(std::move(options)) {}

BridgeApp::~BridgeApp() {
    Stop();
}

bool BridgeApp::Start() {
    if (running_) {
        return true;
    }

    const std::string node_name =
        "foxglove_bridge_" + std::to_string(getpid());
    node_ = CreateNode(node_name);
    if (node_ == nullptr) {
        LOG(ERROR) << "Failed to create bridge node: " << node_name;
        return false;
    }

    server_ = std::make_unique<foxglove::FoxgloveWsServer>(options_);
    server_->SetSubscribeHandler(
        [this](foxglove::ChannelId channel_id, mg_connection* conn) {
            OnSubscribe(channel_id, conn);
        });
    server_->SetUnsubscribeHandler(
        [this](foxglove::ChannelId channel_id, mg_connection* conn) {
            OnUnsubscribe(channel_id, conn);
        });
    if (!server_->Start()) {
        node_.reset();
        server_.reset();
        return false;
    }

    auto channel_manager =
        service_discovery::TopologyManager::Instance()->channel_manager();
    std::vector<proto::RoleAttributes> writers;
    channel_manager->GetWriters(&writers);
    for (const auto& writer : writers) {
        FindNewChannel(writer);
    }

    auto topology_callback = [this](const proto::ChangeMsg& change_msg) {
        autolink::Async([this, change_msg] { TopologyCallback(change_msg); });
    };
    change_conn_ = channel_manager->AddChangeListener(topology_callback);
    if (!change_conn_.IsConnected()) {
        LOG(ERROR) << "Failed to listen for topology changes";
        server_->Stop();
        server_.reset();
        node_.reset();
        return false;
    }

    running_ = true;
    return true;
}

void BridgeApp::Stop() {
    if (!running_) {
        return;
    }
    running_ = false;

    if (change_conn_.IsConnected()) {
        service_discovery::TopologyManager::Instance()
            ->channel_manager()
            ->RemoveChangeListener(change_conn_);
    }
    if (server_) {
        server_->Stop();
        server_.reset();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        channels_by_topic_.clear();
        topic_by_id_.clear();
    }
    node_.reset();
}

bool BridgeApp::IsRunning() const {
    return running_;
}

void BridgeApp::TopologyCallback(const proto::ChangeMsg& msg) {
    if (msg.role_type() != proto::ROLE_WRITER) {
        return;
    }
    if (msg.operate_type() == proto::OPT_LEAVE) {
        // Keep advertised channels for Studio; readers stay until unsubscribed.
        return;
    }
    FindNewChannel(msg.role_attr());
}

void BridgeApp::FindNewChannel(const proto::RoleAttributes& role_attr) {
    if (role_attr.channel_name().empty() || role_attr.message_type().empty()) {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (channels_by_topic_.count(role_attr.channel_name()) > 0) {
            return;
        }
    }

    foxglove::ChannelWithoutId channel;
    channel.topic = role_attr.channel_name();
    channel.encoding = options_.encoding;
    channel.schema_name = role_attr.message_type();
    if (!role_attr.proto_desc().empty()) {
        channel.schema = foxglove::Base64Encode(role_attr.proto_desc());
        channel.schema_encoding = "protobuf";
        RegisterProtoType(role_attr.message_type(), role_attr.proto_desc());
    } else {
        channel.schema = "";
    }

    auto ids = server_->AddChannels({channel});
    if (ids.empty()) {
        return;
    }

    ChannelEntry entry;
    entry.id = ids.front();
    entry.topic = role_attr.channel_name();
    entry.message_type = role_attr.message_type();
    entry.proto_desc = role_attr.proto_desc();

    std::lock_guard<std::mutex> lock(mutex_);
    topic_by_id_[entry.id] = entry.topic;
    channels_by_topic_.emplace(entry.topic, std::move(entry));
    LOG(INFO) << "Advertised channel " << role_attr.channel_name() << " ("
              << role_attr.message_type() << ") as id " << ids.front();
}

void BridgeApp::OnSubscribe(foxglove::ChannelId channel_id,
                            mg_connection* /*conn*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto topic_it = topic_by_id_.find(channel_id);
    if (topic_it == topic_by_id_.end()) {
        return;
    }
    auto entry_it = channels_by_topic_.find(topic_it->second);
    if (entry_it == channels_by_topic_.end()) {
        return;
    }
    auto& entry = entry_it->second;
    entry.subscriber_count++;
    if (entry.subscriber_count == 1) {
        if (!EnsureReader(&entry)) {
            entry.subscriber_count = 0;
        }
    }
}

void BridgeApp::OnUnsubscribe(foxglove::ChannelId channel_id,
                              mg_connection* /*conn*/) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto topic_it = topic_by_id_.find(channel_id);
    if (topic_it == topic_by_id_.end()) {
        return;
    }
    auto entry_it = channels_by_topic_.find(topic_it->second);
    if (entry_it == channels_by_topic_.end()) {
        return;
    }
    auto& entry = entry_it->second;
    if (entry.subscriber_count > 0) {
        entry.subscriber_count--;
    }
    if (entry.subscriber_count == 0) {
        entry.reader.reset();
    }
}

bool BridgeApp::EnsureReader(ChannelEntry* entry) {
    if (entry->reader != nullptr || node_ == nullptr) {
        return entry->reader != nullptr;
    }
    try {
        std::weak_ptr<BridgeApp> weak_this = shared_from_this();
        const auto channel_id = entry->id;
        const auto message_type = entry->message_type;
        auto callback =
            [weak_this, channel_id, message_type](
                const std::shared_ptr<message::RawMessage>& raw_message) {
                auto self = weak_this.lock();
                if (!self) {
                    return;
                }
                self->OnRawMessage(raw_message, channel_id, message_type);
            };
        ReaderConfig config;
        config.channel_name = entry->topic;
        config.pending_queue_size = PendingQueueSizeFromEnv();
        entry->reader = node_->CreateReader<message::RawMessage>(config, callback);
        if (entry->reader == nullptr) {
            LOG(ERROR) << "CreateReader failed for " << entry->topic;
            return false;
        }
        LOG(INFO) << "Subscribed Autolink reader on " << entry->topic;
        return true;
    } catch (const std::bad_weak_ptr& e) {
        LOG(ERROR) << e.what();
        return false;
    }
}

void BridgeApp::OnRawMessage(
    const std::shared_ptr<message::RawMessage>& message,
    foxglove::ChannelId channel_id, const std::string& message_type) {
    if (!running_ || !server_ || message == nullptr) {
        return;
    }

    uint64_t timestamp_ns = message->timestamp;
    if (timestamp_ns == 0) {
        timestamp_ns = Time::Now().ToNanosecond();
    }

    if (options_.encoding == "json") {
        std::string json;
        std::string err;
        if (!ProtobufBytesToJson(message_type, message->message, &json, &err)) {
            LOG_EVERY_N(WARNING, 100)
                << "JSON encode failed for channel id " << channel_id << ": "
                << err;
            return;
        }
        server_->BroadcastMessage(
            channel_id, timestamp_ns,
            reinterpret_cast<const uint8_t*>(json.data()), json.size());
        return;
    }

    server_->BroadcastMessage(
        channel_id, timestamp_ns,
        reinterpret_cast<const uint8_t*>(message->message.data()),
        message->message.size());
}

}  // namespace tools
}  // namespace autolink
