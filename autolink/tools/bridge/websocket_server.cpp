/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include "autolink/tools/bridge/websocket_server.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>

#include "autolink/time/clock.hpp"
#include "autolink/tools/bridge/base64.hpp"
#include "autolink/tools/bridge/websocket_limits.h"
#include "autolink/tools/bridge/websocket_transport.h"
#include "autolink/tools/bridge/wire_encoding.hpp"
#include "glog/logging.h"

namespace autolink {
namespace tools {
namespace bridge {
namespace {
using Json = nlohmann::json;

constexpr size_t kControlBufferLimit = 32 * 1024 * 1024;
// Reserve a maximum-size asset reply plus its framing and queue overhead.
constexpr size_t kParameterNoticeBufferLimit =
    kControlBufferLimit - (8 * 1024 * 1024 + 64 * 1024);
constexpr size_t kCatalogPageTarget = 1024 * 1024;
constexpr size_t kGraphPageTarget = 1024 * 1024;
constexpr uint64_t kMaxGraphPageRows = 512;
// A uint32 channel ID takes at most ten digits and a comma.
constexpr size_t kRemovalIdsPerPage = (kCatalogPageTarget - 64) / 11;
constexpr size_t kMaxRetainedSample = 1024 * 1024;
constexpr size_t kRetainedBufferLimit = 16 * 1024 * 1024;
constexpr size_t kServiceEventQueueTarget = 1024 * 1024;
constexpr size_t kServiceEventIdentifierLimit = 256;
constexpr unsigned kMaxControlBurst = 8;
constexpr uint32_t kMaxSubscriptionIntervalMs = 60'000;
constexpr size_t kMaxControlRequest = AUTOLINK_BRIDGE_WS_TEXT_LIMIT;
constexpr size_t kMaxBinaryRequest = AUTOLINK_BRIDGE_WS_BINARY_LIMIT;
constexpr size_t kRequestBufferLimit = 32 * 1024 * 1024;
constexpr uint32_t kMaxRequestQueueMs = 3000;
constexpr auto kMaxControlPollDefer = std::chrono::milliseconds(100);
constexpr size_t kAssetRequestsPerClient = 4;
constexpr size_t kAssetRequestLimit = 16;
constexpr size_t kAssetResponseNoticeReserve = 2 * kMaxControlRequest;
constexpr auto kShutdownCloseGrace = std::chrono::milliseconds(250);
constexpr char kAdvertisementPrefix[] = R"({"op":"advertise","channels":[)";
constexpr std::string_view kBrowserTokenPrefix = "autolink.auth.";

bool EqualToken(std::string_view supplied, std::string_view expected) {
    if (supplied.size() != expected.size()) {
        return false;
    }
    unsigned differences = 0;
    for (size_t i = 0; i < supplied.size(); ++i) {
        differences |= static_cast<unsigned char>(supplied[i] ^ expected[i]);
    }
    return differences == 0;
}

std::vector<std::shared_ptr<const std::string>> BuildCatalogPages(
    const std::vector<std::shared_ptr<const std::string>>& channels) {
    std::vector<std::shared_ptr<const std::string>> pages;
    std::string page = kAdvertisementPrefix;
    const auto has_channel = [&] {
        return page.size() != sizeof(kAdvertisementPrefix) - 1;
    };
    const auto finish_page = [&] {
        page += "]}";
        pages.push_back(std::make_shared<const std::string>(std::move(page)));
        page = kAdvertisementPrefix;
    };
    for (const auto& channel : channels) {
        if (!channel) {
            continue;
        }
        if (has_channel() && page.size() + channel->size() + 3 > kCatalogPageTarget) {
            finish_page();
        }
        if (has_channel()) {
            page.push_back(',');
        }
        page.append(*channel);
    }
    if (has_channel()) {
        finish_page();
    }
    return pages;
}

std::string CloseStatus(uint16_t code) {
    return {static_cast<char>(code >> 8), static_cast<char>(code & 0xff)};
}

bool ValidUtf8(const char* data, size_t size) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(data);
    for (size_t offset = 0; offset < size;) {
        const auto head = bytes[offset++];
        if (head < 0x80) {
            continue;
        }
        if (head < 0xc2 || head > 0xf4) {
            return false;
        }
        const size_t tails = head < 0xe0 ? 1 : (head < 0xf0 ? 2 : 3);
        if (tails > size - offset) {
            return false;
        }
        const auto second = bytes[offset];
        // Reject overlong forms, UTF-16 surrogates and values above U+10FFFF.
        if ((head == 0xe0 && second < 0xa0) ||
            (head == 0xed && second > 0x9f) ||
            (head == 0xf0 && second < 0x90) ||
            (head == 0xf4 && second > 0x8f)) {
            return false;
        }
        for (size_t tail = 0; tail < tails; ++tail) {
            if ((bytes[offset++] & 0xc0) != 0x80) {
                return false;
            }
        }
    }
    return true;
}

std::string CloseReply(const char* data, size_t size) {
    if (size == 0) {
        return {};
    }
    if (size < 2 || size > 125) {
        return CloseStatus(1002);
    }
    const auto code =
        (static_cast<uint16_t>(static_cast<uint8_t>(data[0])) << 8) |
        static_cast<uint8_t>(data[1]);
    if (!((code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
          (code >= 3000 && code <= 4999))) {
        return CloseStatus(1002);
    }
    if (size > 2 && !ValidUtf8(data + 2, size - 2)) {
        return CloseStatus(1007);
    }
    return std::string(data, size);
}

Json EdgeList(const GraphEdges& edges, const char* ids,
              const GraphEdges* previous) {
    auto list = Json::array();
    for (const auto& [name, nodes] : edges) {
        if (previous) {
            const auto old = previous->find(name);
            if (old != previous->end() && old->second == nodes) {
                continue;
            }
        }
        list.push_back({{"name", name}, {ids, nodes}});
    }
    return list;
}

Json GraphMessage(const ConnectionGraph& graph, uint64_t revision,
                  const ConnectionGraph& previous = {}, bool delta = false) {
    auto removed_topics = std::set<std::string>{};
    for (const auto* edges : {&previous.publishers, &previous.subscribers}) {
        for (const auto& [topic, _] : *edges) {
            if (!graph.publishers.count(topic) &&
                !graph.subscribers.count(topic)) {
                removed_topics.insert(topic);
            }
        }
    }
    auto removed_services = Json::array();
    for (const auto& [name, _] : previous.services) {
        if (!graph.services.count(name)) {
            removed_services.push_back(name);
        }
    }
    auto publishers = EdgeList(graph.publishers, "publisherIds",
                               delta ? &previous.publishers : nullptr);
    auto subscribers = EdgeList(graph.subscribers, "subscriberIds",
                                delta ? &previous.subscribers : nullptr);
    auto callers = EdgeList(graph.service_callers, "callerIds",
                            delta ? &previous.service_callers : nullptr);
    if (delta) {
        for (const auto& [name, _] : previous.service_callers) {
            if (!graph.service_callers.count(name)) {
                callers.push_back(
                    {{"name", name}, {"callerIds", Json::array()}});
            }
        }
    }
    // Clear an old edge even when the other direction keeps the topic alive.
    for (const auto& [topic, _] : previous.publishers) {
        if (!graph.publishers.count(topic) && graph.subscribers.count(topic)) {
            publishers.push_back(
                {{"name", topic}, {"publisherIds", Json::array()}});
        }
    }
    for (const auto& [topic, _] : previous.subscribers) {
        if (!graph.subscribers.count(topic) && graph.publishers.count(topic)) {
            subscribers.push_back(
                {{"name", topic}, {"subscriberIds", Json::array()}});
        }
    }
    auto removed_nodes = Json::array();
    for (const auto& node : previous.nodes) {
        if (!graph.nodes.count(node)) {
            removed_nodes.push_back(node);
        }
    }
    auto nodes = Json::array();
    for (const auto& node : graph.nodes) {
        if (!delta || !previous.nodes.count(node)) {
            nodes.push_back(node);
        }
    }
    Json message{
        {"op", "connectionGraphUpdate"},
        {"snapshot", !delta},
        {"revision", revision},
        {"nodes", std::move(nodes)},
        {"removedNodes", std::move(removed_nodes)},
        {"publishedTopics", std::move(publishers)},
        {"subscribedTopics", std::move(subscribers)},
        {"advertisedServices", EdgeList(graph.services, "providerIds",
                                        delta ? &previous.services : nullptr)},
        {"calledServices", std::move(callers)},
        {"removedTopics", removed_topics},
        {"removedServices", std::move(removed_services)}};
    if (delta) {
        message["baseRevision"] = revision - 1;
    }
    return message;
}

bool ValidOrigin(std::string_view origin) {
    constexpr std::string_view https = "https://";
    constexpr std::string_view http = "http://";
    if (origin.substr(0, https.size()) == https) {
        origin.remove_prefix(https.size());
    } else if (origin.substr(0, http.size()) == http) {
        origin.remove_prefix(http.size());
    } else {
        return false;
    }

    return !origin.empty() && origin.size() <= 255 &&
           origin.find_first_of("/?#@,*") == std::string_view::npos &&
           std::all_of(origin.begin(), origin.end(), [](unsigned char c) {
               return c > 0x20 && c < 0x7f && c != '\\';
           });
}

void CorrelateReply(const Json& request, Json* reply) {
    if (request.contains("id")) {
        (*reply)["id"] = request["id"];
    }
    if (request.value("binary", false)) {
        (*reply)["op"] = "serviceCallFailure";
        (*reply)["serviceId"] = request["serviceId"];
        (*reply)["callId"] = request["callId"];
    } else if (request.contains("requestId")) {
        (*reply)["requestId"] = request["requestId"];
    }
    if (request.contains("op") && request["op"] == "publish" &&
        request.contains("channelId") &&
        request["channelId"].is_number_unsigned()) {
        (*reply)["channelId"] = request["channelId"];
    }
}

Json RequestError(const Json& request, const char* error) {
    Json reply{{"op", "status"}, {"level", 2}, {"message", error}};
    CorrelateReply(request, &reply);
    return reply;
}

Json MakeGraphPage(const ConnectionGraph& graph, uint64_t revision,
                   const Json& request) {
    const auto section_field = request.find("section");
    if (section_field == request.end() || !section_field->is_string()) {
        return RequestError(request, "Expected a connection graph section");
    }
    const auto& section = section_field->get_ref<const std::string&>();
    const std::pair<const char*, const GraphEdges*> sections[] = {
        {"publishedTopics", &graph.publishers},
        {"subscribedTopics", &graph.subscribers},
        {"advertisedServices", &graph.services},
        {"calledServices", &graph.service_callers},
    };
    const GraphEdges* edges = nullptr;
    for (const auto& [name, entries] : sections) {
        if (name == section) {
            edges = entries;
            break;
        }
    }
    if (!edges && section != "nodes") {
        return RequestError(request, "Unknown connection graph section");
    }

    const auto page_revision = request.find("revision");
    const auto after = request.find("after");
    const bool continued = after != request.end();
    if ((page_revision != request.end() && !page_revision->is_number_unsigned()) ||
        (continued && page_revision == request.end())) {
        return RequestError(request, "Expected the connection graph revision");
    }
    if (page_revision != request.end() &&
        page_revision->get<uint64_t>() != revision) {
        return RequestError(request, "Connection graph revision changed. Restart pagination.");
    }
    if (continued &&
        (!after->is_array() || after->size() != (edges ? 2 : 1) ||
         !std::all_of(after->begin(), after->end(),
                      [](const Json& item) { return item.is_string(); }))) {
        return RequestError(request, "Invalid connection graph cursor");
    }
    const auto limit_field = request.find("limit");
    if (limit_field != request.end() &&
        (!limit_field->is_number_unsigned() ||
         limit_field->get<uint64_t>() == 0 ||
         limit_field->get<uint64_t>() > kMaxGraphPageRows)) {
        return RequestError(request, "Invalid connection graph page limit");
    }
    const auto limit = limit_field == request.end()
                           ? kMaxGraphPageRows : limit_field->get<uint64_t>();
    Json reply{{"op", "connectionGraphPage"},
               {"revision", revision},
               {"section", section},
               {"rows", Json::array()}};
    CorrelateReply(request, &reply);
    const auto encoded_size = [](const Json& value) {
        return value.dump(-1, ' ', false, Json::error_handler_t::replace).size();
    };
    size_t bytes = encoded_size(reply) + 32;
    auto& rows = reply["rows"];
    Json last;
    bool has_more = false;
    const auto append = [&](Json row) {
        const auto cost = encoded_size(row) + 1;
        if (rows.size() == limit || bytes + 2 * cost > kGraphPageTarget) {
            has_more = true;
            return false;
        }
        bytes += cost;
        last = row;
        rows.push_back(std::move(row));
        return true;
    };
    if (edges) {
        const std::string cursor = continued ? (*after)[0].get<std::string>() : "";
        const auto first = continued ? edges->lower_bound(cursor) : edges->begin();
        for (auto edge = first; edge != edges->end() && !has_more; ++edge) {
            const auto& [name, nodes] = *edge;
            auto node = continued && name == cursor
                            ? nodes.upper_bound((*after)[1].get_ref<const std::string&>())
                            : nodes.begin();
            for (; node != nodes.end(); ++node) {
                if (!append(Json::array({name, *node}))) {
                    break;
                }
            }
        }
    } else {
        auto node = continued
                        ? graph.nodes.upper_bound((*after)[0].get_ref<const std::string&>())
                        : graph.nodes.begin();
        for (; node != graph.nodes.end(); ++node) {
            if (!append(Json::array({*node}))) {
                break;
            }
        }
    }
    if (has_more) {
        if (rows.empty()) {
            return RequestError(request, "Connection graph row exceeds the page budget");
        }
        reply["nextAfter"] = std::move(last);
    }
    return reply;
}

bool ReadId(const Json& value, uint32_t* id) {
    if (!value.is_number_unsigned()) {
        return false;
    }
    const auto number = value.get<uint64_t>();
    if (number > std::numeric_limits<uint32_t>::max()) {
        return false;
    }
    *id = static_cast<uint32_t>(number);
    return true;
}
}  // namespace

WebSocketServer::WebSocketServer(BridgeOptions options,
                                 std::unique_ptr<ControlBackend> backend)
    : options_(std::move(options)), backend_(std::move(backend)) {
    if (options_.subprotocol == "foxglove") {
        offered_subprotocols_[0] = kFoxgloveSubprotocol;
    } else if (options_.subprotocol == "autolink") {
        offered_subprotocols_[0] = kSubprotocol;
    }
    offered_subprotocols_[1] = nullptr;
    subprotocols_.nb_subprotocols = offered_subprotocols_[0] == nullptr ? 0 : 1;
    subprotocols_.subprotocols = offered_subprotocols_;
}

bool WebSocketServer::OffersSubprotocol(const char* name) const {
    return name != nullptr && offered_subprotocols_[0] != nullptr &&
           std::string_view(name) == offered_subprotocols_[0];
}

WebSocketServer::~WebSocketServer() {
    Stop();
}

bool WebSocketServer::Start() {
    if (running_) {
        return true;
    }
    if (subprotocols_.nb_subprotocols <= 0 ||
        options_.send_buffer_limit < 1024 || options_.num_threads == 0 ||
        options_.num_threads > 64) {
        return false;
    }
    if (options_.max_clients > options_.num_threads) {
        LOG(ERROR) << "WebSocket client limit exceeds the worker thread count";
        return false;
    }
    if (options_.service_threads == 0 ||
        options_.service_threads > BridgeOptions::kMaxServiceThreads) {
        LOG(ERROR) << "Invalid bridge service thread count";
        return false;
    }
    if (options_.send_timeout_ms < BridgeOptions::kMinSendTimeoutMs ||
        options_.send_timeout_ms > BridgeOptions::kMaxSendTimeoutMs) {
        LOG(ERROR) << "Invalid WebSocket frame write timeout";
        return false;
    }
    const auto& host = options_.host;
    const bool loopback =
        host == "127.0.0.1" || host == "::1" || host == "[::1]";
    if (host.empty() || host.find(',') != std::string::npos) {
        LOG(ERROR) << "Bridge requires one listen address";
        return false;
    }
    const bool extended = !options_.call_service_whitelist.empty() ||
                          !options_.client_topic_whitelist.empty() ||
                          !options_.parameter_whitelist.empty() ||
                          !options_.asset_root.empty();
    if (!loopback && ((extended && options_.auth_token_file.empty()) ||
                      ((extended || !options_.auth_token_file.empty()) &&
                       options_.tls_certificate.empty()))) {
        LOG(ERROR) << "Remote bridge control requires both TLS and a token";
        return false;
    }
    if (!std::all_of(options_.allowed_origins.begin(),
                     options_.allowed_origins.end(), ValidOrigin)) {
        LOG(ERROR)
            << "Use exact HTTP(S) origins without a path for --allowed-origin";
        return false;
    }
    if (!options_.auth_token_file.empty()) {
        std::ifstream token(options_.auth_token_file, std::ios::binary);
        char buffer[513]{};
        token.getline(buffer, sizeof(buffer));
        if (token.bad() || token.fail()) {
            LOG(ERROR) << "Cannot read bridge token file";
            return false;
        }
        auth_token_ = buffer;
        if (!auth_token_.empty() && auth_token_.back() == '\r') {
            auth_token_.pop_back();
        }
        if (auth_token_.size() < 16 ||
            auth_token_.find_first_not_of(
                "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"
                "-_.~+/=") != std::string::npos) {
            LOG(ERROR)
                << "Bridge token must contain at least 16 token characters";
            return false;
        }
    }
    if (options_.allow_browser_token) {
        if (options_.tls_certificate.empty() || auth_token_.empty() ||
            options_.allowed_origins.empty()) {
            LOG(ERROR) << "Browser token authentication requires TLS, a token "
                          "and an origin allowlist";
            return false;
        }
        browser_token_ = Base64Encode(auth_token_);
        std::replace(browser_token_.begin(), browser_token_.end(), '+', '-');
        std::replace(browser_token_.begin(), browser_token_.end(), '/', '_');
        browser_token_.erase(browser_token_.find_last_not_of('=') + 1);
    }
#ifndef AUTOLINK_BRIDGE_WITH_TLS
    if (!options_.tls_certificate.empty()) {
        LOG(ERROR) << "Bridge TLS support is disabled in this build";
        return false;
    }
#endif
    const auto features = static_cast<unsigned>(MG_FEATURES_WEBSOCKET) |
                          (options_.tls_certificate.empty()
                               ? 0u
                               : static_cast<unsigned>(MG_FEATURES_TLS));
    const auto initialized = mg_init_library(features);
    if ((initialized & features) != features) {
        if (initialized != 0) {
            mg_exit_library();
        }
        LOG(ERROR) << "Cannot initialize required CivetWeb features";
        return false;
    }
    session_id_ = std::to_string(
        std::chrono::system_clock::now().time_since_epoch().count());
    session_start_ = std::chrono::steady_clock::now();
    track_clock_rewinds_ =
        options_.publish_time && Clock::mode() == ClockMode::MODE_MOCK;
    last_clock_time_.reset();
    clock_generation_ = 0;
    initial_catalog_.reset();
    const std::string bind_host =
        host.find(':') != std::string::npos && host.front() != '['
            ? "[" + host + "]"
            : host;
    const std::string address = bind_host + ":" +
                                std::to_string(options_.port) +
                                (options_.tls_certificate.empty() ? "" : "s");
    const std::string threads = std::to_string(options_.num_threads);
    std::vector<const char*> options = {"listening_ports",
                                        address.c_str(),
                                        "num_threads",
                                        threads.c_str(),
                                        "request_timeout_ms",
                                        "2000",
                                        "websocket_timeout_ms",
                                        "30000",
                                        "enable_websocket_ping_pong",
                                        "yes"};
    if (!options_.tls_certificate.empty()) {
        options.insert(options.end(),
                       {"ssl_certificate", options_.tls_certificate.c_str(),
                        "ssl_protocol_version", "4"});
    }
    options.push_back(nullptr);
    mg_callbacks callbacks{};
    context_ = mg_start(&callbacks, this, options.data());
    if (context_ == nullptr) {
        mg_exit_library();
        LOG(ERROR) << "Failed to start WebSocket server on " << address;
        return false;
    }
    running_ = true;
    if (backend_) {
        try {
            backend_->SetEventWakeup([this] {
                std::lock_guard<std::mutex> lock(mutex_);
                backend_events_pending_ = true;
                control_requests_.ready.notify_one();
            });
            control_worker_ =
                std::thread([this] { RequestLoop(control_requests_, true); });
            if (!options_.call_service_whitelist.empty()) {
                const auto clients = options_.max_clients != 0
                                         ? options_.max_clients : options_.num_threads;
                const auto workers = std::min(options_.service_threads, clients);
                service_workers_.reserve(workers);
                for (unsigned i = 0; i < workers; ++i) {
                    service_workers_.emplace_back(
                        [this] { RequestLoop(control_requests_, false, true); });
                }
            }
            if (!options_.asset_root.empty()) {
                asset_worker_ =
                    std::thread([this] { RequestLoop(asset_requests_, false); });
            }
        } catch (const std::exception& error) {
            LOG(ERROR) << "Cannot start bridge request worker: "
                       << error.what();
            Stop();
            return false;
        }
    }
    mg_set_websocket_handler_with_subprotocols(
        context_, "/", &subprotocols_, ConnectCallback, ReadyCallback,
        DataCallback, CloseCallback, this);
    return true;
}

void WebSocketServer::Stop() {
    if (!running_.exchange(false)) {
        return;
    }
    {
        std::unique_lock<std::mutex> lock(mutex_);
        demand_changed_.notify_all();
        control_requests_.ready.notify_one();
        control_requests_.service_ready.notify_all();
        asset_requests_.ready.notify_one();
        control_requests_.ClearPending();
        asset_requests_.ClearPending();
        while (!retained_order_.empty()) {
            DropRetainedSample(*retained_order_.front());
        }
        for (auto& [_, client] : clients_) {
            if (!client->closing) {
                client->close_payload = CloseStatus(1001);  // Going Away
                MarkClientClosing(*client);
            }
        }
        senders_finished_.wait_for(lock, kShutdownCloseGrace,
                                   [this] { return active_senders_ == 0; });
    }
    if (control_worker_.joinable()) {
        control_worker_.join();
    }
    for (auto& worker : service_workers_) {
        worker.join();
    }
    service_workers_.clear();
    if (asset_worker_.joinable()) {
        asset_worker_.join();
    }
    // CivetWeb invokes OnClose and waits for each connection to finish.
    mg_stop(context_);
    context_ = nullptr;
    // Destroy connection-owned Autolink writers while runtime is still alive.
    if (backend_) {
        backend_->SetEventWakeup({});
    }
    backend_.reset();
    mg_exit_library();
}

bool WebSocketServer::Enqueue(ClientInfo& client, Frame frame) {
    if (client.closing) {
        return false;
    }
    const auto cost = frame.Cost();
    frame.enqueue_sequence = client.next_frame_sequence++;
    if (frame.IsData()) {
        frame.requires_controls_before =
            std::max(frame.requires_controls_before, client.clock_reset_barrier);
        const bool is_clock = frame.kind == FrameKind::Clock;
        const auto limit =
            options_.send_buffer_limit - client.in_flight_data_bytes;
        if (is_clock && client.pending_clock) {
            client.queued_data_bytes -= client.pending_clock->Cost();
            client.pending_clock.reset();
            ++client.coalesced_clock_frames;
        }
        if (cost > limit ||
            (is_clock && cost > limit - client.queued_data_bytes)) {
            ++client.dropped_data;
            client.dropped_data_bytes += cost;
            return false;
        }
        if (frame.kind == FrameKind::LatestTopic &&
            DropLatestFrame(client, *frame.subscription)) {
            ++client.coalesced_topic_frames;
        }
        while (client.queued_data_bytes > limit - cost) {
            const auto evicted = client.PopDataFront().Cost();
            ++client.dropped_data;
            client.dropped_data_bytes += evicted;
        }
        if (is_clock) {
            client.pending_clock = std::move(frame);
        } else if (frame.kind == FrameKind::LatestTopic) {
            const auto id = *frame.subscription;
            client.latest_frames.push_back(std::move(frame));
            client.latest_by_subscription.emplace(
                id, std::prev(client.latest_frames.end()));
        } else {
            client.data_frames.push_back(std::move(frame));
        }
        client.queued_data_bytes += cost;
    } else {
        if (cost > kControlBufferLimit - client.queued_control_bytes) {
            // Losing control frames could desynchronize the client.
            client.close_payload = CloseStatus(1009);
            MarkClientClosing(client);
            return false;
        }
        if (frame.kind == FrameKind::Graph) {
            DCHECK(!client.graph_queued);
            client.graph_queued = true;
        }
        client.control_frames.push_back(std::move(frame));
        client.queued_control_bytes += cost;
    }
    client.ready.notify_one();
    return true;
}

void WebSocketServer::MarkClientClosing(ClientInfo& client) {
    if (client.closing) {
        return;
    }
    client.closing = true;
    if (client.request_cancelled) {
        client.request_cancelled->store(true, std::memory_order_relaxed);
    }
    active_clients_.erase(client.id);
    if (client.graph_subscribed) {
        DCHECK_GT(graph_subscribers_, 0u);
        --graph_subscribers_;
        client.graph_subscribed = false;
        NotifyDemandChange();
    }
    client.ClearFrames();
    for (const auto& [_, channel] : client.subscription_channels) {
        RemoveSubscriber(client, channel);
    }
    client.subscription_channels.clear();
    CancelRequests(control_requests_, client.id);
    CancelRequests(asset_requests_, client.id);
    client.ready.notify_one();
    if (backend_ && running_) {
        client_cleanup_pending_ = true;
        control_requests_.ready.notify_one();
    }
}

void WebSocketServer::CancelRequests(RequestQueue& requests, ClientId client) {
    const auto pending = requests.by_client.find(client);
    if (pending == requests.by_client.end()) {
        return;
    }
    requests.count -= pending->second.pending.size();
    for (const auto& request : pending->second.pending) {
        requests.bytes -= request.cost;
    }
    requests.by_client.erase(pending);
    auto& ready = requests.ready_clients;
    ready.erase(std::remove(ready.begin(), ready.end(), client), ready.end());
    auto& services = requests.ready_services;
    services.erase(std::remove(services.begin(), services.end(), client),
                   services.end());
}

void WebSocketServer::BroadcastTextLocked(
    const std::shared_ptr<const std::string>& payload) {
    for (auto& [_, client] : clients_) {
        Enqueue(*client, {payload, std::nullopt, 0});
    }
}

std::vector<ChannelId> WebSocketServer::AddChannels(
    std::vector<ChannelWithoutId> channels) {
    if (channels.empty()) {
        return {};
    }
    std::vector<ChannelId> ids;
    ids.reserve(channels.size());
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t index = 0; index < channels.size(); ++index) {
            ids.push_back(next_channel_id_++);
        }
    }

    // Escaping large schemas must not hold up topic enqueueing or sending.
    constexpr size_t overhead =
        sizeof(kAdvertisementPrefix) - 1 + 2 + sizeof(Frame) + 13;
    std::vector<std::shared_ptr<const std::string>> serialized(channels.size());
    std::vector<ChannelId> protobuf_alternatives;
    std::vector<ChannelId> retained_ids;
    std::vector<std::pair<ChannelId, ReaderQos>> native_channels;
    for (size_t index = 0; index < channels.size(); ++index) {
        auto channel = Channel{ids[index], std::move(channels[index])};
        auto description = ChannelToJson(channel).dump();
        if (description.size() > kControlBufferLimit - overhead &&
            !channel.protobuf_schema.empty()) {
            channel.protobuf_schema.clear();
            description = ChannelToJson(channel).dump();
        }
        if (description.size() > kControlBufferLimit - overhead) {
            LOG(WARNING) << "Bridge channel schema exceeds the frame budget: "
                         << channel.topic;
            ids[index] = 0;
            continue;
        }
        if (!channel.protobuf_schema.empty()) {
            protobuf_alternatives.push_back(channel.id);
        }
        if (channel.retain_latest) {
            retained_ids.push_back(channel.id);
        }
        if (channel.reader_qos) {
            native_channels.emplace_back(channel.id, *channel.reader_qos);
        }
        serialized[index] =
            std::make_shared<const std::string>(std::move(description));
    }
    if (std::none_of(serialized.begin(), serialized.end(),
                     [](const auto& description) { return bool(description); })) {
        return ids;
    }

    std::unique_lock<std::mutex> lock(mutex_);
    InitialFrames pages;
    if (!clients_.empty()) {
        lock.unlock();
        pages = BuildCatalogPages(serialized);
        lock.lock();
    }
    // A connection registered before this commit sees the old snapshot and
    // receives the new pages through its control queue.
    initial_catalog_.reset();
    protobuf_alternatives_.insert(protobuf_alternatives.begin(),
                                  protobuf_alternatives.end());
    for (auto id : retained_ids) {
        retained_topics_.try_emplace(id);
    }
    for (const auto& [id, qos] : native_channels) {
        reader_status_.emplace(id, ReaderStatus{qos});
    }
    for (size_t index = 0; index < ids.size(); ++index) {
        if (ids[index] != 0) {
            channels_.emplace(ids[index], std::move(serialized[index]));
        }
    }
    for (const auto& page : pages) {
        BroadcastTextLocked(page);
    }
    return ids;
}

void WebSocketServer::RemoveChannels(
    const std::vector<ChannelId>& channel_ids) {
    if (channel_ids.empty()) {
        return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    InitialFrames pages;
    if (!clients_.empty()) {
        lock.unlock();
        for (size_t first = 0; first < channel_ids.size();) {
            const auto count =
                std::min(kRemovalIdsPerPage, channel_ids.size() - first);
            const auto begin = channel_ids.begin() + first;
            const std::vector<ChannelId> batch(begin, begin + count);
            const Json notice{{"op", "unadvertise"}, {"channelIds", batch}};
            pages.push_back(std::make_shared<const std::string>(notice.dump()));
            first += count;
        }
        lock.lock();
    }
    initial_catalog_.reset();
    std::unordered_set<ClientInfo*> affected;
    for (auto id : channel_ids) {
        channels_.erase(id);
        reader_status_.erase(id);
        protobuf_alternatives_.erase(id);
        const auto retained = retained_topics_.find(id);
        if (retained != retained_topics_.end()) {
            for (auto& sample : retained->second) {
                DropRetainedSample(sample);
            }
            retained_topics_.erase(retained);
        }
        const auto listeners = subscribers_.find(id);
        if (listeners == subscribers_.end()) {
            continue;
        }
        for (const auto& [client, subscription] : listeners->second) {
            client->subscription_channels.erase(subscription.id);
            affected.insert(client);
        }
        subscribers_.erase(listeners);
    }
    if (!affected.empty()) {
        NotifyDemandChange();
    }
    for (auto* client : affected) {
        DropUnsubscribedFrames(*client);
    }
    for (const auto& page : pages) {
        BroadcastTextLocked(page);
    }
}

void WebSocketServer::UpdateReaderStatus(ChannelId id, ReaderQos qos,
                                          ReaderState state) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto reader = reader_status_.find(id);
        reader != reader_status_.end()) {
        reader->second = {qos, state};
    }
}

void WebSocketServer::UpdateGraph(ConnectionGraph graph, uint64_t demand_epoch) {
    std::lock_guard<std::mutex> graph_lock(graph_mutex_);
    const bool changed = graph.nodes != graph_.nodes ||
                         graph.publishers != graph_.publishers ||
                         graph.subscribers != graph_.subscribers ||
                         graph.services != graph_.services ||
                         graph.service_callers != graph_.service_callers;
    const auto revision = graph_revision_ + (changed ? 1 : 0);
    bool needs_snapshot = false;
    bool needs_full = false;
    bool needs_delta = false;
    std::unique_lock<std::mutex> lock(mutex_);
    if (!graph_subscribers_ || demand_epoch != graph_demand_epoch_) {
        return;
    }
    for (const auto& [_, client] : clients_) {
        if (client->graph_subscribed && !client->graph_paged && !client->closing) {
            if (changed) {
                client->graph_snapshot_oversized = false;
                client->graph_retry_bytes = 0;
            } else if (!GraphSnapshotReady(*client)) {
                continue;
            }
            if (!client->graph_initialized ||
                (changed && client->graph_queued)) {
                needs_snapshot = true;
            } else if (changed && client->graph_delta) {
                needs_delta = true;
            } else if (changed) {
                needs_full = true;
            }
        }
    }
    lock.unlock();

    std::shared_ptr<const std::string> snapshot;
    std::shared_ptr<const std::string> update;
    std::shared_ptr<const std::string> delta_update;
    if (needs_snapshot) {
        snapshot = !changed && graph_snapshot_
                       ? graph_snapshot_
                       : std::make_shared<const std::string>(
                             GraphMessage(graph, revision).dump());
    }
    if (needs_full) {
        update = std::make_shared<const std::string>(
            GraphMessage(graph, revision, graph_).dump());
    }
    if (needs_delta) {
        delta_update = std::make_shared<const std::string>(
            GraphMessage(graph, revision, graph_, true).dump());
    }

    lock.lock();
    if (!graph_subscribers_ || demand_epoch != graph_demand_epoch_) {
        return;
    }
    for (auto& [_, client] : clients_) {
        if (!client->graph_subscribed || client->graph_paged || client->closing ||
            client->graph_snapshot_oversized) {
            continue;
        }
        // New subscriptions during serialization can start with the next
        // snapshot.
        if (!client->graph_initialized || (changed && client->graph_queued)) {
            if (snapshot && (changed || GraphSnapshotReady(*client))) {
                if (client->graph_queued) {
                    DropQueuedGraph(*client);
                    ++client->coalesced_graph_frames;
                }
                EnqueueGraph(*client, snapshot, true);
            }
        } else if (changed) {
            // The sender may have dequeued a graph frame during serialization.
            const auto& incremental = client->graph_delta ? delta_update : update;
            const auto& payload = incremental ? incremental : snapshot;
            if (payload) {
                EnqueueGraph(*client, payload, !incremental);
            }
        }
    }
    lock.unlock();
    graph_ = std::move(graph);
    graph_collected_epoch_ = demand_epoch;
    graph_revision_ = revision;
    if (snapshot || changed) {
        graph_snapshot_ = std::move(snapshot);
    }
}

void WebSocketServer::DropQueuedGraph(ClientInfo& client) {
    if (!client.graph_queued) {
        return;
    }
    const auto frame =
        std::find_if(client.control_frames.begin(), client.control_frames.end(),
                     [](const Frame& value) {
                         return value.kind == FrameKind::Graph;
                     });
    DCHECK(frame != client.control_frames.end());
    client.queued_control_bytes -= frame->Cost();
    client.control_frames.erase(frame);
    client.graph_queued = false;
}

void WebSocketServer::EnqueueGraph(
    ClientInfo& client, const std::shared_ptr<const std::string>& payload,
    bool snapshot) {
    Frame frame{payload, std::nullopt, 0, FrameKind::Graph};
    const auto available = kControlBufferLimit -
        std::min(kControlBufferLimit, client.OutstandingControlBytes());
    if (frame.Cost() <= available) {
        Enqueue(client, std::move(frame));
        client.graph_initialized = true;
        client.graph_retry_bytes = 0;
        return;
    }

    // Missing any graph revision invalidates the client's delta base.
    client.graph_initialized = false;
    ++client.deferred_graph_frames;
    // A failed delta can be larger than its replacement snapshot. Once there
    // is room to try a snapshot, measure and keep its actual cost.
    client.graph_retry_bytes =
        snapshot ? std::min(frame.Cost(), kControlBufferLimit) : 1;
    if (!snapshot && GraphSnapshotReady(client)) {
        NotifyDemandChange();
    }
    if (snapshot && frame.Cost() > kControlBufferLimit) {
        client.graph_snapshot_oversized = true;
        client.graph_retry_bytes = 0;
        static const auto status = std::make_shared<const std::string>(
            R"({"op":"status","level":2,"message":"Connection graph snapshot exceeds the control frame budget"})");
        Frame warning{status, std::nullopt};
        if (warning.Cost() <= available) {
            Enqueue(client, std::move(warning));
        }
    }
}

bool WebSocketServer::GraphSnapshotReady(const ClientInfo& client) {
    return !client.closing && client.graph_subscribed && !client.graph_paged &&
           !client.graph_initialized && !client.graph_snapshot_oversized &&
           client.OutstandingControlBytes() <=
               kControlBufferLimit - client.graph_retry_bytes;
}

std::shared_ptr<const std::string> WebSocketServer::GraphSnapshot(
    const ConnectionGraph& graph) {
    if (!graph_snapshot_) {
        graph_snapshot_ = std::make_shared<const std::string>(
            GraphMessage(graph, graph_revision_).dump());
    }
    return graph_snapshot_;
}

void WebSocketServer::SendPendingGraphSnapshots(uint64_t demand_epoch) {
    std::lock_guard<std::mutex> graph_lock(graph_mutex_);
    if (demand_epoch != graph_collected_epoch_) {
        return;
    }
    auto snapshot = GraphSnapshot(graph_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (demand_epoch != graph_demand_epoch_) {
        return;
    }
    for (auto& [_, client] : clients_) {
        if (GraphSnapshotReady(*client)) {
            EnqueueGraph(*client, snapshot, true);
        }
    }
}

void WebSocketServer::DropRetainedSample(RetainedSample& retained) {
    if (!retained.frame.payload) {
        return;
    }
    DCHECK_LE(retained.frame.Cost(), retained_bytes_);
    retained_bytes_ -= retained.frame.Cost();
    retained_order_.erase(retained.position);
    retained.frame = {};
}

void WebSocketServer::ReplaceRetainedSample(RetainedSample& retained,
                                            Frame sample) {
    DropRetainedSample(retained);
    const auto cost = sample.Cost();
    if (sample.payload->size() > kMaxRetainedSample ||
        cost > options_.send_buffer_limit) {
        return;
    }
    DCHECK_LE(cost, kRetainedBufferLimit);
    while (cost > kRetainedBufferLimit - retained_bytes_) {
        DCHECK(!retained_order_.empty());
        DropRetainedSample(*retained_order_.front());
        ++retained_sample_evictions_;
    }
    retained.position = retained_order_.insert(retained_order_.end(), &retained);
    retained_bytes_ += cost;
    retained.frame = std::move(sample);
}

bool WebSocketServer::EnqueueTopic(ClientInfo& client,
                                   const Subscriber& subscriber,
                                   const Frame& sample) {
    if (subscriber.max_payload_bytes != 0 &&
        sample.payload->size() > subscriber.max_payload_bytes) {
        ++client.oversized_topic_frames;
        return false;
    }
    Frame frame{sample.payload, subscriber.id, sample.timestamp_ns,
                subscriber.latest_only ? FrameKind::LatestTopic
                                       : FrameKind::Text};
    frame.requires_controls_before = subscriber.requires_controls_before;
    return Enqueue(client, std::move(frame));
}

bool WebSocketServer::CanFitTopicFrame(const ClientInfo& client) const {
    // Queued samples can be evicted. The active write still owns its budget.
    return options_.send_buffer_limit - client.in_flight_data_bytes >=
           Frame::CostForPayload(0);
}

bool WebSocketServer::ShouldTranscode(ChannelId channel_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        return false;
    }
    if (retained_topics_.count(channel_id)) {
        return true;
    }
    const auto listeners = subscribers_.find(channel_id);
    if (listeners == subscribers_.end()) {
        return false;
    }
    std::optional<std::chrono::steady_clock::time_point> now;
    const auto eligible = [&](const Subscriber& subscriber) {
        if (subscriber.interval.count() == 0) {
            return true;
        }
        if (!now) {
            now = std::chrono::steady_clock::now();
        }
        return *now >= subscriber.next_delivery;
    };
    for (const auto& [client, subscriber] : listeners->second) {
        if (eligible(subscriber) && CanFitTopicFrame(*client)) {
            return true;
        }
    }
    for (const auto& [client, subscriber] : listeners->second) {
        if (eligible(subscriber)) {
            ++client->skipped_transcodes_by_backpressure;
        } else {
            ++client->rate_limited_topic_frames;
            ++client->skipped_topic_transcodes;
        }
    }
    return false;
}

bool WebSocketServer::BroadcastMessage(
    ChannelId channel_id, SampleTime time,
    std::shared_ptr<const std::string> payload, bool protobuf_alternative) {
    if (!running_ || !payload) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_ || time.clock_generation != clock_generation_) {
        return false;
    }
    const Frame sample{payload, std::nullopt, time.timestamp_ns};
    bool json_ready = false;
    if (const auto retained = retained_topics_.find(channel_id);
        retained != retained_topics_.end()) {
        if (protobuf_alternative) {
            // The next JSON representation belongs to this native sample.
            DropRetainedSample(retained->second[0]);
            json_ready = payload->size() <= kMaxRetainedSample;
        }
        if (!protobuf_alternative || protobuf_alternatives_.count(channel_id)) {
            ReplaceRetainedSample(retained->second[protobuf_alternative], sample);
        }
    }
    const auto listeners = subscribers_.find(channel_id);
    if (listeners == subscribers_.end()) {
        return json_ready;
    }
    std::optional<std::chrono::steady_clock::time_point> now;
    for (auto& [client, subscription] : listeners->second) {
        if (!protobuf_alternative && subscription.protobuf_alternative) {
            continue;
        }
        const bool rate_limited = subscription.interval.count() != 0;
        if (rate_limited && !now) {
            now = std::chrono::steady_clock::now();
        }
        const bool eligible = !rate_limited || *now >= subscription.next_delivery;
        if (protobuf_alternative && !subscription.protobuf_alternative) {
            json_ready |= eligible && CanFitTopicFrame(*client);
            continue;
        }
        if (!eligible) {
            ++client->rate_limited_topic_frames;
            continue;
        }
        if (EnqueueTopic(*client, subscription, sample) && rate_limited) {
            subscription.next_delivery = *now + subscription.interval;
        }
    }
    // The JSON send rechecks demand when encoding goes ahead.
    if (protobuf_alternative && !json_ready) {
        for (const auto& [client, subscription] : listeners->second) {
            if (subscription.protobuf_alternative) {
                continue;
            }
            if (subscription.interval.count() != 0 &&
                *now < subscription.next_delivery) {
                ++client->rate_limited_topic_frames;
                ++client->skipped_json_encodes;
            } else {
                ++client->skipped_transcodes_by_backpressure;
            }
        }
    }
    return json_ready;
}

namespace {
std::shared_ptr<const std::string> TimePayload(uint64_t timestamp_ns) {
    auto payload = std::make_shared<std::string>(9, '\0');
    (*payload)[0] = static_cast<char>(BinaryOpcode::TIME);
    WriteUint64LE(reinterpret_cast<uint8_t*>(payload->data()) + 1, timestamp_ns);
    return payload;
}
}  // namespace

WebSocketServer::SampleTime WebSocketServer::SampleClock() {
    if (!track_clock_rewinds_) {
        return {Clock::Now().ToNanosecond()};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return SampleClockLocked();
}

WebSocketServer::SampleTime WebSocketServer::SampleClockLocked() {
    const auto timestamp_ns = Clock::Now().ToNanosecond();
    if (!track_clock_rewinds_ || !running_) {
        return {timestamp_ns, clock_generation_};
    }
    const bool rewind = last_clock_time_ && timestamp_ns < *last_clock_time_;
    if (rewind) {
        auto payload = TimePayload(timestamp_ns);
        ++clock_generation_;
        while (!retained_order_.empty()) {
            DropRetainedSample(*retained_order_.front());
        }
        for (auto& [_, client] : clients_) {
            if (client->closing) {
                continue;
            }
            client->topic_frames_discarded_on_rewind +=
                client->data_frames.size() + client->latest_frames.size();
            client->ClearDataFrames();
            client->clock_reset_barrier = client->next_frame_sequence + 1;
            Enqueue(*client, {payload, std::nullopt, 0, FrameKind::BinaryControl});
        }
    }
    last_clock_time_ = timestamp_ns;
    return {timestamp_ns, clock_generation_};
}

void WebSocketServer::BroadcastTime() {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto previous_generation = clock_generation_;
    const auto time = SampleClockLocked();
    if (!running_ || time.clock_generation != previous_generation) {
        return;
    }
    auto frame = TimePayload(time.timestamp_ns);
    for (auto& [_, client] : clients_) {
        Enqueue(*client, {frame, std::nullopt, 0, FrameKind::Clock});
    }
}

WebSocketServer::Demand WebSocketServer::TakeDemand() {
    std::lock_guard<std::mutex> lock(mutex_);
    Demand demand;
    demand.active_clients = active_clients_.size();
    demand.channels.reserve(subscribers_.size());
    for (const auto& [id, _] : subscribers_) {
        demand.channels.insert(id);
    }
    for (const auto& [_, client] : clients_) {
        if (!client->closing && client->graph_subscribed) {
            demand.graph = true;
            demand.graph_snapshot_pending |= GraphSnapshotReady(*client);
        }
    }
    demand.graph_epoch = graph_demand_epoch_;
    demand.revision = demand_revision_;
    demand.topology_changed = topology_changed_;
    topology_changed_ = false;
    return demand;
}

void WebSocketServer::NotifyTopologyChange() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ && !topology_changed_) {
        topology_changed_ = true;
        NotifyDemandChange();
    }
}

void WebSocketServer::WaitForDemandChange(
    uint64_t revision, std::chrono::steady_clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    demand_changed_.wait_until(lock, deadline, [this, revision] {
        return !running_ || demand_revision_ != revision;
    });
}

void WebSocketServer::SendLoop(mg_connection* conn, ClientInfo& client) {
    size_t sent_topic_bytes = 0;
    unsigned control_burst = 0;
    for (;;) {
        std::unique_lock<std::mutex> lock(mutex_);
        // Release the previous frame's budget on the next pass through the
        // queue lock.
        const bool graph_waited_for_space =
            client.in_flight_control_bytes && client.graph_retry_bytes &&
            !GraphSnapshotReady(client);
        client.in_flight_data_bytes = 0;
        client.in_flight_control_bytes = 0;
        if (graph_waited_for_space && GraphSnapshotReady(client)) {
            NotifyDemandChange();
        }
        if (sent_topic_bytes != 0) {
            ++client.sent_topic_frames;
            client.sent_topic_bytes += sent_topic_bytes;
            sent_topic_bytes = 0;
        }
        client.ready.wait(lock, [&] {
            return client.closing || client.initial_frames ||
                   client.DataFront() ||
                   !client.control_frames.empty();
        });
        if (client.closing) {
            auto close = std::move(client.close_payload);
            if (close) {
                lock.unlock();
                autolink_bridge_write_frame(
                    conn, MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE, close->data(),
                    close->size(), options_.send_timeout_ms);
            }
            return;
        }
        Frame frame;
        if (client.initial_frames) {
            frame.payload =
                (*client.initial_frames)[client.next_initial_frame++];
            if (client.next_initial_frame == client.initial_frames->size()) {
                client.initial_frames.reset();
            }
        } else {
            const auto* data_front = client.DataFront();
            const bool control_pending = !client.control_frames.empty();
            bool take_data = !control_pending;
            if (data_front && control_pending) {
                if (options_.prioritize_control) {
                    take_data =
                        control_burst >= kMaxControlBurst &&
                        client.control_frames.front().enqueue_sequence >=
                            data_front->requires_controls_before;
                    if (take_data) {
                        control_burst = 0;
                    } else if (control_burst < kMaxControlBurst) {
                        ++control_burst;
                    }
                } else {
                    take_data = data_front->enqueue_sequence <
                                client.control_frames.front().enqueue_sequence;
                }
            } else {
                control_burst = 0;
            }
            if (take_data) {
                frame = client.PopDataFront();
                client.in_flight_data_bytes = frame.Cost();
            } else {
                frame = std::move(client.control_frames.front());
                client.control_frames.pop_front();
                const auto cost = frame.Cost();
                client.queued_control_bytes -= cost;
                client.in_flight_control_bytes = cost;
                if (frame.kind == FrameKind::Graph) {
                    client.graph_queued = false;
                }
            }
        }
        lock.unlock();

        int result;
        size_t size;
        if (frame.subscription) {
            char header[AUTOLINK_BRIDGE_TOPIC_HEADER_SIZE];
            auto* data = reinterpret_cast<uint8_t*>(header);
            data[0] = static_cast<uint8_t>(BinaryOpcode::MESSAGE_DATA);
            WriteUint32LE(data + 1, *frame.subscription);
            WriteUint64LE(data + 5, frame.timestamp_ns);
            size = sizeof(header) + frame.payload->size();
            result = autolink_bridge_write_topic_frame(
                conn, header, frame.payload->data(), frame.payload->size(),
                options_.send_timeout_ms);
        } else {
            size = frame.payload->size();
            const auto opcode =
                frame.kind == FrameKind::Text || frame.kind == FrameKind::Graph
                    ? MG_WEBSOCKET_OPCODE_TEXT
                    : MG_WEBSOCKET_OPCODE_BINARY;
            result =
                autolink_bridge_write_frame(conn, opcode, frame.payload->data(),
                                            size, options_.send_timeout_ms);
        }
        if (result <= 0 || static_cast<size_t>(result) != size) {
            lock.lock();
            client.in_flight_data_bytes = 0;
            client.in_flight_control_bytes = 0;
            ++failed_frame_writes_;
            MarkClientClosing(client);
            return;
        }
        if (frame.subscription) {
            sent_topic_bytes = size;
        }
    }
}

std::shared_ptr<WebSocketServer::InitialCatalog>
WebSocketServer::GetInitialCatalogLocked() {
    if (initial_catalog_) {
        return initial_catalog_;
    }
    auto catalog = std::make_shared<InitialCatalog>();
    auto capabilities = Json::array(
        {"diagnostics", "subscriptionRateLimit", "subscriptionLatestOnly",
         "subscriptionMaxPayload", "subscriptionUpdateLimits"});
    auto encodings = Json::array({"protobuf", "json"});
    if (options_.encoding == "json") {
        capabilities.push_back("subscriptionProtobuf");
    }
    if (options_.allow_raw_topics) {
        capabilities.push_back("rawTopics");
    }
    if (options_.connection_graph) {
        capabilities.push_back("connectionGraph");
        capabilities.push_back("connectionGraphDelta");
        capabilities.push_back("connectionGraphResync");
        capabilities.push_back("connectionGraphServiceCallers");
        capabilities.push_back("connectionGraphPages");
    }
    if (options_.publish_time) {
        capabilities.push_back("time");
    }
    if (options_.system_info) {
        capabilities.push_back("systemInfo");
    }
    if (options_.client_count) {
        capabilities.push_back("clientCount");
    }
    if (backend_ && !options_.client_topic_whitelist.empty()) {
        capabilities.push_back("clientPublish");
        capabilities.push_back("clientPublishAck");
        capabilities.push_back("clientPublishDeadline");
        capabilities.push_back("clientPublishSchema");
        if (options_.allow_raw_publish) {
            capabilities.push_back("clientPublishRaw");
            encodings.push_back("raw");
        }
    }
    if (backend_ && !options_.call_service_whitelist.empty()) {
        capabilities.push_back("services");
        capabilities.push_back("serviceCallEvents");
    }
    if (backend_ && !options_.parameter_whitelist.empty()) {
        if (options_.allow_parameter_read) {
            capabilities.push_back("parameters");
        }
        if (options_.allow_parameter_subscribe) {
            capabilities.push_back("parametersSubscribe");
        }
        if (options_.allow_parameter_write) {
            capabilities.push_back("parameterWrite");
            capabilities.push_back("parameterUnset");
        }
    }
    if (backend_ && !options_.asset_root.empty()) {
        capabilities.push_back("assets");
        capabilities.push_back("assetRanges");
        capabilities.push_back("assetVersions");
        capabilities.push_back("assetMetadata");
        capabilities.push_back("assetResponseBackpressure");
    }
    auto info = Json{{"op", "serverInfo"},
                     {"name", options_.server_name},
                     {"capabilities", capabilities},
                     {"supportedEncodings", std::move(encodings)},
                     {"metadata", Json::object()},
                     {"sessionId", session_id_}};
    catalog->server_info = std::make_shared<const std::string>(info.dump());
    catalog->channels.reserve(channels_.size());
    for (const auto& [_, channel] : channels_) {
        catalog->channels.push_back(channel);
    }
    initial_catalog_ = std::move(catalog);
    return initial_catalog_;
}

std::shared_ptr<const WebSocketServer::InitialFrames>
WebSocketServer::InitialCatalog::GetFrames() {
    std::call_once(build_frames, [this] {
        auto result = std::make_shared<InitialFrames>(BuildCatalogPages(channels));
        result->insert(result->begin(), server_info);
        frames = std::move(result);
        channels.clear();
        server_info.reset();
    });
    return frames;
}

bool WebSocketServer::HasConnectionSlotLocked() const {
    return running_ &&
           (options_.max_clients == 0 || clients_.size() < options_.max_clients);
}

void WebSocketServer::OnReady(mg_connection* conn) {
    std::unique_lock<std::mutex> lock(mutex_);
    if (!HasConnectionSlotLocked()) {
        autolink_bridge_reject_ready(conn);
        return;
    }
    const auto [entry, inserted] =
        clients_.try_emplace(conn, std::make_unique<ClientInfo>());
    if (!inserted) {
        return;
    }
    auto& client = *entry->second;
    client.id = next_client_id_++;
    active_clients_.emplace(client.id, &client);
    // Register under the same lock as catalog updates so later changes queue
    // behind this snapshot, even while its pages are being assembled.
    auto catalog = GetInitialCatalogLocked();
    lock.unlock();
    auto frames = catalog->GetFrames();
    lock.lock();
    if (!running_ || client.closing) {
        autolink_bridge_reject_ready(conn);
        return;
    }
    client.initial_frames = std::move(frames);
    client.sender = std::thread([this, conn, &client] {
        SendLoop(conn, client);
        std::lock_guard<std::mutex> lock(mutex_);
        if (--active_senders_ == 0) {
            senders_finished_.notify_one();
        }
    });
    ++active_senders_;
    if (backend_ && !options_.call_service_whitelist.empty()) {
        client_catalog_pending_ = true;
        control_requests_.ready.notify_one();
    }
}

void WebSocketServer::OnClose(const mg_connection* conn) {
    std::unique_ptr<ClientInfo> client;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = clients_.find(conn);
        if (it == clients_.end()) {
            return;
        }
        client = std::move(it->second);
        clients_.erase(it);
        MarkClientClosing(*client);
    }
    // The raw connection remains valid until this callback returns.
    if (client->sender.joinable()) {
        client->sender.join();
    }
}

bool WebSocketServer::CloseWithReply(const mg_connection* conn,
                                     std::string payload) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto client = clients_.find(conn);
    if (client != clients_.end() && !client->second->closing) {
        client->second->close_payload = std::move(payload);
        MarkClientClosing(*client->second);
    }
    return false;
}

bool WebSocketServer::OnData(mg_connection* conn, int bits, const char* data,
                             size_t data_len) {
    int opcode = bits & 0xf;
    if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) {
        return CloseWithReply(conn, CloseReply(data, data_len));
    }
    if (opcode != MG_WEBSOCKET_OPCODE_TEXT &&
        opcode != MG_WEBSOCKET_OPCODE_BINARY &&
        opcode != MG_WEBSOCKET_OPCODE_CONTINUATION) {
        return running_;
    }
    const bool final = (bits & 0x80) != 0;
    ClientInfo* client = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = clients_.find(conn);
        if (it == clients_.end() || it->second->closing) {
            return false;
        }
        client = it->second.get();
    }
    // CivetWeb runs data and close callbacks sequentially on this connection.
    // Only that thread touches fragments; copying them never holds mutex_.
    std::string assembled;
    if (opcode == MG_WEBSOCKET_OPCODE_CONTINUATION) {
        if (!client->fragment_opcode) {
            return CloseWithReply(conn, CloseStatus(1002));
        }
        opcode = *client->fragment_opcode;
        const auto limit = opcode == MG_WEBSOCKET_OPCODE_TEXT
                               ? kMaxControlRequest
                               : kMaxBinaryRequest;
        if (data_len > limit - client->fragments.size()) {
            return CloseWithReply(conn, CloseStatus(1009));
        }
        client->fragments.append(data, data_len);
        if (!final) {
            return true;
        }
        assembled.swap(client->fragments);
        client->fragment_opcode.reset();
        data = assembled.data();
        data_len = assembled.size();
    } else {
        if (client->fragment_opcode) {
            return CloseWithReply(conn, CloseStatus(1002));
        }
        const auto limit = opcode == MG_WEBSOCKET_OPCODE_TEXT
                               ? kMaxControlRequest
                               : kMaxBinaryRequest;
        if (data_len > limit) {
            return CloseWithReply(conn, CloseStatus(1009));
        }
        if (!final) {
            client->fragment_opcode = opcode;
            client->fragments.assign(data, data_len);
            return true;
        }
    }
    return OnMessage(conn, opcode, data, data_len, assembled);
}

bool WebSocketServer::OnMessage(mg_connection* conn, int opcode,
                                const char* data, size_t data_len,
                                std::string& assembled) {
    if (opcode == MG_WEBSOCKET_OPCODE_BINARY) {
        if (data_len > kMaxBinaryRequest) {
            return CloseWithReply(conn, CloseStatus(1009));
        }
        auto request = Json::object();
        const auto reject = [&](const char* message) {
            auto reply = RequestError(request, message);
            auto payload = std::make_shared<const std::string>(reply.dump());
            std::lock_guard<std::mutex> lock(mutex_);
            const auto client = clients_.find(conn);
            if (client == clients_.end() || client->second->closing) {
                return false;
            }
            Enqueue(*client->second, {std::move(payload), std::nullopt, 0});
            return true;
        };
        if (data_len == 0) {
            return reject("Expected a binary message opcode");
        }
        size_t offset;
        const auto operation = static_cast<ClientOpcode>(data[0]);
        switch (operation) {
            case ClientOpcode::MESSAGE_DATA:
            case ClientOpcode::ACKNOWLEDGED_MESSAGE_DATA:
            case ClientOpcode::TIMED_MESSAGE_DATA:
                if (data_len < 5) {
                    return reject("Incomplete binary publication header");
                }
                request = {{"op", "publish"},
                           {"binaryPublication", true},
                           {"channelId", ReadUint32LE(data + 1)}};
                offset = 5;
                if (operation != ClientOpcode::MESSAGE_DATA) {
                    constexpr size_t request_id_size = 4;
                    if (data_len < offset + request_id_size) {
                        return reject("Incomplete publication request ID");
                    }
                    request["id"] = ReadUint32LE(data + offset);
                    offset += request_id_size;
                }
                if (operation == ClientOpcode::TIMED_MESSAGE_DATA) {
                    constexpr size_t queue_ms_size = 4;
                    if (data_len < offset + queue_ms_size) {
                        return reject("Incomplete publication queue deadline");
                    }
                    request["maxQueueMs"] = ReadUint32LE(data + offset);
                    offset += queue_ms_size;
                }
                if (!backend_ || options_.client_topic_whitelist.empty()) {
                    return reject("Client publishing is disabled");
                }
                break;
            case ClientOpcode::SERVICE_CALL_REQUEST: {
                constexpr size_t identifiers = 9;
                constexpr size_t header = 13;
                if (data_len < identifiers) {
                    return reject("Incomplete binary service identifiers");
                }
                request = {{"op", "callService"},
                           {"serviceId", ReadUint32LE(data + 1)},
                           {"callId", ReadUint32LE(data + 5)},
                           {"binary", true}};
                if (data_len < header) {
                    return reject("Incomplete binary service header");
                }
                if (!backend_ || options_.call_service_whitelist.empty()) {
                    return reject("Service calls are disabled");
                }
                const auto encoding_length = ReadUint32LE(data + identifiers);
                if (encoding_length > data_len - header) {
                    return reject("Incomplete binary service encoding");
                }
                const std::string_view encoding(data + header, encoding_length);
                if (encoding != "protobuf" && encoding != "json") {
                    return reject("Only protobuf and json are supported");
                }
                request["encoding"] = std::string(encoding);
                offset = header + encoding_length;
                break;
            }
            default:
                return reject("Unsupported binary message opcode");
        }
        std::string binary;
        if (assembled.empty()) {
            binary.assign(data + offset, data_len - offset);
        } else {
            assembled.erase(0, offset);
            binary = std::move(assembled);
        }
        std::lock_guard<std::mutex> lock(mutex_);
        auto client = clients_.find(conn);
        if (client == clients_.end() || client->second->closing) {
            return false;
        }
        QueueRequest(*client->second, std::move(request), std::move(binary),
                     data_len);
        return true;
    }
    if (!ValidUtf8(data, data_len)) {
        return CloseWithReply(conn, CloseStatus(1007));
    }
    // A raw NUL must not be interpreted as the end of an otherwise valid JSON
    // prefix.
    const auto* end = data + data_len;
    auto value = std::find(data, end, '\0') == end
                     ? Json::parse(data, end, nullptr, false)
                     : Json::object();
    if (!value.is_object()) {
        value = Json::object();
    }
    value.erase("binary");
    value.erase("binaryPublication");
    if (value.contains("op") && value["op"] == "getConnectionGraph") {
        return SendGraphPage(conn, value);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = clients_.find(conn);
    if (it == clients_.end() || it->second->closing) {
        return false;
    }
    auto& client = *it->second;
    const auto operation = value.find("op");
    if (operation == value.end() || !operation->is_string()) {
        auto reply =
            RequestError(value, "Expected a JSON object with a string op");
        Enqueue(client, {std::make_shared<const std::string>(reply.dump()),
                         std::nullopt, 0});
        return true;
    }
    const auto& op = operation->get_ref<const std::string&>();
    if (op == "subscribe" || op == "unsubscribe") {
        HandleSubscriptions(client, value, op == "subscribe");
    } else if (op == "getChannelDiagnostics") {
        ChannelId id;
        const auto field = value.find("channelId");
        Json reply;
        if (field == value.end() || !ReadId(*field, &id) || !channels_.count(id)) {
            reply = RequestError(value, "Unknown or invalid channel ID");
        } else {
            const auto listeners = subscribers_.find(id);
            const auto reader = reader_status_.find(id);
            reply = {{"op", "channelDiagnostics"},
                     {"channelId", id},
                     {"subscribers", listeners == subscribers_.end()
                                         ? 0
                                         : listeners->second.size()},
                     {"reader", nullptr}};
            if (reader != reader_status_.end()) {
                const auto& [qos, state] = reader->second;
                const char* status = state == ReaderState::Active ? "active"
                                     : state == ReaderState::Failed ? "failed"
                                                                    : "idle";
                reply["reader"] = {
                    {"state", status},
                    {"depth", qos.depth},
                    {"reliability", qos.best_effort ? "bestEffort" : "reliable"},
                    {"durability",
                     qos.transient_local ? "transientLocal" : "volatile"}};
            }
            CorrelateReply(value, &reply);
        }
        SendReplyLocked(client.id,
                        std::make_shared<const std::string>(reply.dump()));
    } else if (op == "getDiagnostics") {
        Json reply{
            {"op", "diagnostics"},
            {"activeClients", active_clients_.size()},
            {"failedFrameWrites", failed_frame_writes_},
            {"dataDropped", client.dropped_data},
            {"dataDroppedBytes", client.dropped_data_bytes},
            {"topicFramesSent", client.sent_topic_frames},
            {"topicBytesSent", client.sent_topic_bytes},
            {"topicFramesRateLimited", client.rate_limited_topic_frames},
            {"topicFramesOversized", client.oversized_topic_frames},
            {"jsonEncodesSkippedByRateLimit", client.skipped_json_encodes},
            {"topicTranscodesSkippedByRateLimit", client.skipped_topic_transcodes},
            {"topicTranscodesSkippedByBackpressure",
             client.skipped_transcodes_by_backpressure},
            {"retainedTopics", retained_topics_.size()},
            {"retainedTopicBytes", retained_bytes_},
            {"retainedSampleEvictions", retained_sample_evictions_},
            {"queuedDataBytes", client.queued_data_bytes},
            {"inFlightDataBytes", client.in_flight_data_bytes},
            {"queuedDataFrames",
             client.data_frames.size() + client.latest_frames.size() +
                 client.pending_clock.has_value()},
            {"clockFramesCoalesced", client.coalesced_clock_frames},
            {"clockRewinds", clock_generation_},
            {"topicFramesDiscardedOnRewind",
             client.topic_frames_discarded_on_rewind},
            {"topicFramesCoalesced", client.coalesced_topic_frames},
            {"queuedControlBytes", client.queued_control_bytes},
            {"inFlightControlBytes", client.in_flight_control_bytes},
            {"queuedControlFrames", client.control_frames.size()},
            {"graphFramesCoalesced", client.coalesced_graph_frames},
            {"graphFramesDeferred", client.deferred_graph_frames},
            {"graphRetryBytes", client.graph_retry_bytes},
            {"graphSnapshotOversized", client.graph_snapshot_oversized},
            {"controlRequestsRejected", client.rejected_requests},
            {"controlRequestsExpired", client.expired_requests},
            {"serviceCallEventsDropped", client.dropped_service_call_events},
            {"parameterUpdatesDeferred", client.deferred_parameter_updates},
            {"parameterEventsDropped",
             backend_ ? backend_->DroppedParameterEvents() : 0},
            {"serviceCatalogUpdatesDeferred",
             client.deferred_service_catalog_updates},
            {"serviceCatalogTopologyRefreshes",
             backend_ ? backend_->ServiceTopologyRefreshes() : 0},
            {"pendingControlRequests", control_requests_.count},
            {"pendingControlBytes", control_requests_.bytes},
            {"activeControlRequests", control_requests_.active_count},
            {"activeControlRequestBytes", control_requests_.active_bytes},
            {"pendingAssetRequests", asset_requests_.count},
            {"pendingAssetBytes", asset_requests_.bytes},
            {"activeAssetRequests", asset_requests_.active_count},
            {"activeAssetRequestBytes", asset_requests_.active_bytes},
            {"assetResponsesBackpressured", asset_responses_backpressured_}};
        CorrelateReply(value, &reply);
        SendReplyLocked(client.id,
                        std::make_shared<const std::string>(reply.dump()));
    } else if (op == "subscribeConnectionGraph" ||
               op == "unsubscribeConnectionGraph") {
        HandleGraphSubscription(client, value,
                                op == "subscribeConnectionGraph");
    } else if (op == "subscribeServiceCallEvents" ||
               op == "unsubscribeServiceCallEvents") {
        Json reply;
        if (!backend_ || options_.call_service_whitelist.empty()) {
            reply = RequestError(value, "Service calls are disabled");
        } else {
            client.service_call_events = op == "subscribeServiceCallEvents";
            reply = {{"op", "serviceCallEventsSubscription"},
                     {"subscribed", client.service_call_events}};
            CorrelateReply(value, &reply);
        }
        SendReplyLocked(client.id,
                        std::make_shared<const std::string>(reply.dump()));
    } else if (backend_) {
        QueueRequest(client, std::move(value), {}, data_len);
    } else {
        EnqueueRequestError(client, value, "Bridge controls are disabled");
    }
    return true;
}

void WebSocketServer::HandleGraphSubscription(ClientInfo& client,
                                              const Json& request,
                                              bool subscribe) {
    const auto delta = request.find("delta");
    const auto resync = request.find("resync");
    const auto paged = request.find("paged");
    Json reply;
    if (!options_.connection_graph) {
        reply = RequestError(request, "Connection graph is disabled");
    } else if (subscribe && delta != request.end() && !delta->is_boolean()) {
        reply = RequestError(request, "Expected a boolean graph delta mode");
    } else if (subscribe && resync != request.end() && !resync->is_boolean()) {
        reply = RequestError(request, "Expected a boolean graph resync flag");
    } else if (subscribe && paged != request.end() && !paged->is_boolean()) {
        reply = RequestError(request, "Expected a boolean graph paging flag");
    } else if (subscribe && request.value("paged", false) &&
               request.value("delta", false)) {
        reply = RequestError(request, "Paged graph subscriptions use snapshot requests");
    } else {
        const bool use_delta = subscribe && request.value("delta", false);
        const bool use_paging = subscribe && request.value("paged", false);
        const bool need_snapshot = subscribe && request.value("resync", false);
        if (client.graph_subscribed != subscribe ||
            client.graph_delta != use_delta ||
            client.graph_paged != use_paging || need_snapshot) {
            DropQueuedGraph(client);
            if (subscribe && !client.graph_subscribed) {
                if (graph_subscribers_++ == 0) {
                    ++graph_demand_epoch_;
                }
            } else if (!subscribe && client.graph_subscribed) {
                DCHECK_GT(graph_subscribers_, 0u);
                --graph_subscribers_;
            }
            client.graph_subscribed = subscribe;
            client.graph_delta = use_delta;
            client.graph_paged = use_paging;
            client.graph_initialized = false;
            client.graph_snapshot_oversized = false;
            client.graph_retry_bytes = 0;
            NotifyDemandChange();
        }
        if (!request.contains("id")) {
            return;
        }
        reply = {{"op", "connectionGraphSubscription"},
                 {"subscribed", subscribe},
                 {"delta", use_delta}};
        if (use_paging) {
            reply["paged"] = true;
        }
        CorrelateReply(request, &reply);
    }
    Enqueue(client, {std::make_shared<const std::string>(reply.dump()),
                     std::nullopt, 0});
}

bool WebSocketServer::SendGraphPage(mg_connection* conn, const Json& request) {
    ClientId id;
    uint64_t demand_epoch;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto client = clients_.find(conn);
        if (client == clients_.end() || client->second->closing) {
            return false;
        }
        id = client->second->id;
        if (!options_.connection_graph || !client->second->graph_subscribed) {
            auto error = RequestError(
                request, "Subscribe to the connection graph before reading pages");
            SendReplyLocked(id, std::make_shared<const std::string>(error.dump()));
            return true;
        }
        demand_epoch = graph_demand_epoch_;
    }
    Json page;
    {
        std::lock_guard<std::mutex> lock(graph_mutex_);
        page = graph_collected_epoch_ == demand_epoch
                   ? MakeGraphPage(graph_, graph_revision_, request)
                   : RequestError(request, "Connection graph snapshot is pending");
    }
    auto payload = std::make_shared<const std::string>(
        page.dump(-1, ' ', false, Json::error_handler_t::replace));
    std::lock_guard<std::mutex> lock(mutex_);
    if (demand_epoch != graph_demand_epoch_) {
        const auto pending =
            RequestError(request, "Connection graph snapshot is pending");
        payload = std::make_shared<const std::string>(pending.dump());
    }
    SendReplyLocked(id, std::move(payload));
    return true;
}

void WebSocketServer::DropUnsubscribedFrames(ClientInfo& client) {
    // Compact the deque in one pass even when many subscriptions end together.
    const auto keep = std::remove_if(
        client.data_frames.begin(), client.data_frames.end(),
        [&](const Frame& frame) {
            if (!frame.subscription ||
                client.subscription_channels.count(*frame.subscription)) {
                return false;
            }
            client.queued_data_bytes -= frame.Cost();
            return true;
        });
    client.data_frames.erase(keep, client.data_frames.end());
    for (auto it = client.latest_frames.begin();
         it != client.latest_frames.end();) {
        if (client.subscription_channels.count(*it->subscription)) {
            ++it;
        } else {
            client.queued_data_bytes -= it->Cost();
            client.latest_by_subscription.erase(*it->subscription);
            it = client.latest_frames.erase(it);
        }
    }
}

bool WebSocketServer::DropLatestFrame(ClientInfo& client, SubscriptionId id) {
    const auto indexed = client.latest_by_subscription.find(id);
    if (indexed == client.latest_by_subscription.end()) {
        return false;
    }
    client.queued_data_bytes -= indexed->second->Cost();
    client.latest_frames.erase(indexed->second);
    client.latest_by_subscription.erase(indexed);
    return true;
}

void WebSocketServer::UpdatePendingSamples(
    ClientInfo& client, const Subscriber& subscription, bool keep_latest) {
    std::optional<Frame> newest;
    const auto remove = [&](const Frame& frame) {
        if (frame.subscription != subscription.id) {
            return false;
        }
        if (subscription.max_payload_bytes &&
            frame.payload->size() > subscription.max_payload_bytes) {
            ++client.oversized_topic_frames;
            return true;
        }
        if (!keep_latest) {
            return false;
        }
        if (!newest || frame.enqueue_sequence > newest->enqueue_sequence) {
            newest = frame;
        }
        ++client.coalesced_topic_frames;
        return true;
    };
    const auto current = client.latest_by_subscription.find(subscription.id);
    if (current != client.latest_by_subscription.end() && remove(*current->second)) {
        DropLatestFrame(client, subscription.id);
    }
    auto& frames = client.data_frames;
    const auto keep = std::remove_if(
        frames.begin(), frames.end(), [&](const Frame& frame) {
            if (!remove(frame)) {
                return false;
            }
            client.queued_data_bytes -= frame.Cost();
            return true;
        });
    frames.erase(keep, frames.end());
    if (newest) {
        newest->kind = FrameKind::LatestTopic;
        newest->requires_controls_before =
            std::max(newest->requires_controls_before,
                     subscription.requires_controls_before);
        const auto position = std::find_if(
            client.latest_frames.begin(), client.latest_frames.end(),
            [&](const Frame& frame) {
                return frame.enqueue_sequence > newest->enqueue_sequence;
            });
        const auto kept = client.latest_frames.insert(position, std::move(*newest));
        client.latest_by_subscription.emplace(subscription.id, kept);
        client.queued_data_bytes += kept->Cost();
        --client.coalesced_topic_frames;
    }
}

const char* WebSocketServer::AddSubscription(
    ClientInfo& client, ChannelId channel, SubscriptionId id,
    const SubscriptionOptions& options) {
    const auto listeners = subscribers_.find(channel);
    if (listeners != subscribers_.end()) {
        const auto existing = listeners->second.find(&client);
        if (existing != listeners->second.end()) {
            auto& subscription = existing->second;
            if (subscription.id != id) {
                return "Channel already subscribed";
            }
            if (options.protobuf_alternative &&
                !subscription.protobuf_alternative) {
                return "Unsubscribe before changing the subscription encoding";
            }
            bool limit_reduced = false;
            if (options.max_payload_bytes) {
                const auto previous = subscription.max_payload_bytes;
                subscription.max_payload_bytes = *options.max_payload_bytes;
                limit_reduced = subscription.max_payload_bytes &&
                                (!previous || subscription.max_payload_bytes < previous);
            }
            if (options.interval &&
                *options.interval != subscription.interval) {
                subscription.interval = *options.interval;
                subscription.next_delivery =
                    std::chrono::steady_clock::time_point::min();
            }
            const bool switched_to_latest =
                options.latest_only.value_or(false) && !subscription.latest_only;
            if (options.latest_only) {
                subscription.latest_only = *options.latest_only;
            }
            subscription.requires_controls_before =
                std::max(subscription.requires_controls_before,
                         options.requires_controls_before);
            if (limit_reduced || switched_to_latest) {
                UpdatePendingSamples(client, subscription, switched_to_latest);
            }
            return nullptr;
        }
    }
    if (!client.subscription_channels.emplace(id, channel).second) {
        return "Subscription ID already in use";
    }
    auto [active, first] = subscribers_.try_emplace(channel);
    active->second.emplace(
        &client,
        Subscriber{id,
                   options.interval.value_or(std::chrono::milliseconds::zero()),
                   options.latest_only.value_or(false),
                   options.protobuf_alternative,
                   options.max_payload_bytes.value_or(0),
                   options.requires_controls_before});
    if (first) {
        NotifyDemandChange();
    }
    return nullptr;
}

void WebSocketServer::RemoveSubscriber(ClientInfo& client, ChannelId channel) {
    const auto listeners = subscribers_.find(channel);
    DCHECK(listeners != subscribers_.end());
    listeners->second.erase(&client);
    if (listeners->second.empty()) {
        subscribers_.erase(listeners);
        NotifyDemandChange();
    }
}

void WebSocketServer::NotifyDemandChange() {
    ++demand_revision_;
    demand_changed_.notify_one();
}

void WebSocketServer::HandleSubscriptions(ClientInfo& client,
                                          const Json& request, bool subscribe) {
    const auto entries =
        request.find(subscribe ? "subscriptions" : "subscriptionIds");
    if (entries == request.end() || !entries->is_array()) {
        auto error =
            RequestError(request, "Expected an array of subscriptions");
        Enqueue(client, {std::make_shared<const std::string>(error.dump()),
                         std::nullopt, 0});
        return;
    }

    auto results = Json::array();
    const bool correlated = request.contains("id");
    const char* first_error = nullptr;
    bool removed = false;
    std::vector<ChannelId> replay;
    for (const auto& entry : *entries) {
        SubscriptionId id;
        ChannelId channel;
        const auto id_field = entry.find("id");
        const bool valid_id =
            subscribe ? id_field != entry.end() && ReadId(*id_field, &id)
                      : ReadId(entry, &id);
        const char* error = nullptr;
        if (!valid_id) {
            error = "Invalid subscription ID";
        } else if (subscribe) {
            const auto channel_field = entry.find("channelId");
            const auto interval_field = entry.find("minIntervalMs");
            const auto latest_field = entry.find("latestOnly");
            const auto encoding = entry.find("encoding");
            const auto limit = entry.find("maxPayloadBytes");
            uint32_t interval_ms = 0;
            uint32_t limit_bytes = 0;
            if (channel_field == entry.end() ||
                !ReadId(*channel_field, &channel)) {
                error = "Invalid channel ID";
            } else if (!channels_.count(channel)) {
                error = "Unknown channel ID";
            } else if (interval_field != entry.end() &&
                       (!ReadId(*interval_field, &interval_ms) ||
                        interval_ms > kMaxSubscriptionIntervalMs)) {
                error = "Invalid subscription interval";
            } else if (latest_field != entry.end() &&
                       !latest_field->is_boolean()) {
                error = "Expected a boolean latestOnly mode";
            } else if (encoding != entry.end() &&
                       (*encoding != "protobuf" ||
                        !protobuf_alternatives_.count(channel))) {
                error = "Requested encoding is unavailable for this channel";
            } else if (limit != entry.end() && !limit->is_null() &&
                       (!ReadId(*limit, &limit_bytes) || limit_bytes == 0)) {
                error = "Invalid subscription payload limit";
            } else {
                SubscriptionOptions options;
                if (interval_field != entry.end()) {
                    options.interval = std::chrono::milliseconds(interval_ms);
                }
                if (latest_field != entry.end()) {
                    options.latest_only = latest_field->get<bool>();
                }
                options.protobuf_alternative = encoding != entry.end();
                if (limit != entry.end()) {
                    options.max_payload_bytes = limit_bytes;
                }
                if (correlated && options_.prioritize_control) {
                    // The reply is the next enqueue while mutex_ is held.
                    options.requires_controls_before =
                        client.next_frame_sequence + 1;
                }
                const bool replay_retained = retained_topics_.count(channel) &&
                                             !client.subscription_channels.count(id);
                error = AddSubscription(client, channel, id, options);
                if (replay_retained && !error) {
                    replay.push_back(channel);
                }
            }
        } else if (const auto existing = client.subscription_channels.find(id);
                   existing != client.subscription_channels.end()) {
            RemoveSubscriber(client, existing->second);
            client.subscription_channels.erase(existing);
            removed = true;
        } else {
            error = "Unknown subscription ID";
        }
        if (error && !first_error) {
            first_error = error;
        }
        if (correlated) {
            Json result{{"ok", error == nullptr}};
            if (valid_id) {
                result["subscriptionId"] = id;
            }
            if (error) {
                result["message"] = error;
            }
            results.push_back(std::move(result));
        }
    }
    if (removed) {
        DropUnsubscribedFrames(client);
    }
    if (correlated) {
        Json reply{{"op", subscribe ? "subscribeResult" : "unsubscribeResult"},
                   {"ok", first_error == nullptr},
                   {"results", std::move(results)}};
        CorrelateReply(request, &reply);
        Enqueue(client, {std::make_shared<const std::string>(reply.dump()),
                         std::nullopt, 0});
    } else if (first_error) {
        auto error = RequestError(request, first_error);
        Enqueue(client, {std::make_shared<const std::string>(error.dump()),
                         std::nullopt, 0});
    }
    for (auto channel : replay) {
        if (client.closing) {
            break;
        }
        auto& subscriber = subscribers_.at(channel).at(&client);
        const auto& sample =
            retained_topics_.at(channel)[subscriber.protobuf_alternative].frame;
        if (sample.payload && EnqueueTopic(client, subscriber, sample) &&
            subscriber.interval.count() != 0) {
            subscriber.next_delivery =
                std::chrono::steady_clock::now() + subscriber.interval;
        }
    }
}

void WebSocketServer::QueueRequest(ClientInfo& client, nlohmann::json message,
                                   std::string binary, size_t cost) {
    if (!running_) {
        return;
    }
    const auto queued = std::chrono::steady_clock::now();
    uint32_t queue_ms = kMaxRequestQueueMs;
    if (message["op"] == "publish") {
        const auto limit = message.find("maxQueueMs");
        if (limit != message.end() &&
            (!ReadId(*limit, &queue_ms) || queue_ms == 0 ||
             queue_ms > kMaxRequestQueueMs)) {
            ++client.rejected_requests;
            EnqueueRequestError(client, message, "Invalid publication queue deadline");
            return;
        }
    }
    const bool asset =
        !options_.asset_root.empty() && message["op"] == "fetchAsset";
    auto& requests = asset ? asset_requests_ : control_requests_;
    const auto pending = requests.by_client.find(client.id);
    const auto per_client = asset ? kAssetRequestsPerClient : 8;
    const auto total = asset ? kAssetRequestLimit : 64;
    if ((pending != requests.by_client.end() &&
         pending->second.pending.size() >= per_client) ||
        requests.count >= total ||
        cost > kRequestBufferLimit - requests.OutstandingBytes()) {
        ++client.rejected_requests;
        EnqueueRequestError(client, message, "Bridge request queue is full");
        EnqueueServiceCallEvent(client, message, "queueRejected", queued,
                                std::nullopt, queued);
        return;
    }
    auto& queue = requests.by_client[client.id];
    const bool activate = queue.pending.empty() && !queue.executing;
    queue.pending.push_back(
        {std::move(message), std::move(binary), cost, queued,
         queued + std::chrono::milliseconds(queue_ms)});
    ++requests.count;
    requests.bytes += cost;
    if (activate) {
        ActivateNextRequest(requests, client.id, queue);
    }
}

void WebSocketServer::ActivateNextRequest(
    RequestQueue& requests, ClientId id, const RequestQueue::ClientRequests& queue) {
    const bool service = &requests == &control_requests_ &&
                         !options_.call_service_whitelist.empty() &&
                         queue.pending.front().message.at("op") == "callService";
    if (service) {
        requests.ready_services.push_back(id);
        requests.service_ready.notify_one();
    } else {
        requests.ready_clients.push_back(id);
        requests.ready.notify_one();
    }
}

void WebSocketServer::FinishRequest(RequestQueue& requests, ClientId id,
                                    size_t cost) {
    DCHECK_GT(requests.active_count, 0);
    DCHECK_GE(requests.active_bytes, cost);
    --requests.active_count;
    requests.active_bytes -= cost;
    const auto entry = requests.by_client.find(id);
    if (entry == requests.by_client.end()) {
        return;
    }
    auto& queue = entry->second;
    if (queue.pending.empty()) {
        requests.by_client.erase(entry);
        return;
    }
    queue.executing = false;
    ActivateNextRequest(requests, id, queue);
}

void WebSocketServer::EnqueueRequestError(ClientInfo& client,
                                          const Json& request,
                                          const char* message) {
    if (const auto id = BinaryAssetRequestId(request)) {
        auto payload = std::make_shared<const std::string>(
            AssetResponse(*id, {}, message));
        Enqueue(client, {std::move(payload), std::nullopt, 0,
                         FrameKind::BinaryControl});
    } else {
        auto payload = std::make_shared<const std::string>(
            RequestError(request, message).dump());
        Enqueue(client, {std::move(payload), std::nullopt, 0});
    }
}

void WebSocketServer::SendReplyLocked(
    ClientId id, std::shared_ptr<const std::string> message, bool binary) {
    const auto client = active_clients_.find(id);
    if (client != active_clients_.end()) {
        Enqueue(*client->second,
                {std::move(message), std::nullopt, 0,
                 binary ? FrameKind::BinaryControl : FrameKind::Text});
    }
}

void WebSocketServer::SendAssetReplyLocked(
    ClientId id, const Json& request, std::shared_ptr<const std::string> message,
    bool binary) {
    const auto target = active_clients_.find(id);
    if (target == active_clients_.end()) {
        return;
    }
    auto& client = *target->second;
    Frame frame{std::move(message), std::nullopt, 0,
                binary ? FrameKind::BinaryControl : FrameKind::Text};
    if (!AllowAssetReplyLocked(client, frame.Cost())) {
        EnqueueRequestError(client, request, kAssetBackpressure);
        return;
    }
    Enqueue(client, std::move(frame));
}

bool WebSocketServer::AllowAssetReplyLocked(
    const ClientInfo& client, size_t cost) {
    const auto limit = kControlBufferLimit - kAssetResponseNoticeReserve;
    if (cost <= kAssetResponseNoticeReserve ||
        cost <= limit - std::min(limit, client.OutstandingControlBytes())) {
        return true;
    }
    ++asset_responses_backpressured_;
    return false;
}

void WebSocketServer::EnqueueServiceCallEvent(
    ClientInfo& client, const Json& request, const char* outcome,
    std::chrono::steady_clock::time_point queued,
    std::optional<std::chrono::steady_clock::time_point> started,
    std::chrono::steady_clock::time_point finished, const Json* response) {
    if (!client.service_call_events || client.closing ||
        request.at("op") != "callService") {
        return;
    }
    const auto milliseconds = [](auto elapsed) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(elapsed)
            .count();
    };
    Json event{{"op", "serviceCallEvent"},
               {"outcome", outcome},
               {"queuedAtMs", milliseconds(queued - session_start_)},
               {"finishedAtMs", milliseconds(finished - session_start_)},
               {"queueMs", milliseconds(started.value_or(finished) - queued)}};
    if (started) {
        event["startedAtMs"] = milliseconds(*started - session_start_);
        event["executionMs"] = milliseconds(finished - *started);
    }
    const auto copy_identifier = [&](const Json& source, const char* key) {
        const auto value = source.find(key);
        const auto* identifier = value == source.end()
                                     ? nullptr
                                     : value->get_ptr<const std::string*>();
        if (value != source.end() &&
            (value->is_number() ||
             (identifier && identifier->size() <= kServiceEventIdentifierLimit))) {
            event[key] = *value;
        }
    };
    for (const auto* key : {"id", "serviceId", "callId", "service"}) {
        copy_identifier(request, key);
    }
    if (response) {
        copy_identifier(*response, "service");
    }
    Frame frame{std::make_shared<const std::string>(
                    event.dump(-1, ' ', false, Json::error_handler_t::replace)),
                std::nullopt};
    if (client.OutstandingControlBytes() + frame.Cost() > kServiceEventQueueTarget) {
        ++client.dropped_service_call_events;
        return;
    }
    Enqueue(client, std::move(frame));
}

void WebSocketServer::SendControlNotices(std::vector<ControlReply> notices) {
    for (auto& notice : notices) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!notice.on_enqueued) {
            SendReplyLocked(notice.client, std::move(notice.payload));
            continue;
        }
        const auto target = active_clients_.find(notice.client);
        if (target == active_clients_.end() || target->second->closing) {
            continue;
        }
        auto& client = *target->second;
        Frame frame{std::move(notice.payload), std::nullopt};
        Frame follow_up{std::move(notice.follow_up), std::nullopt};
        const auto cost = frame.Cost() + (follow_up.payload ? follow_up.Cost() : 0);
        const auto limit = notice.kind == PollNoticeKind::ParameterValues
                               ? kParameterNoticeBufferLimit
                               : kControlBufferLimit;
        const auto available =
            limit - std::min(limit, client.OutstandingControlBytes());
        if (cost > available) {
            if (notice.kind == PollNoticeKind::ServiceCatalog) {
                ++client.deferred_service_catalog_updates;
            } else {
                ++client.deferred_parameter_updates;
            }
            continue;
        }
        Enqueue(client, std::move(frame));
        if (follow_up.payload) {
            Enqueue(client, std::move(follow_up));
        }
        notice.on_enqueued();
    }
}

void WebSocketServer::RequestLoop(RequestQueue& requests, bool poll_control,
                                  bool service_worker) {
    using Clock = std::chrono::steady_clock;
    auto next_poll = Clock::now();
    auto& ready_clients =
        service_worker ? requests.ready_services : requests.ready_clients;
    auto& signal = service_worker ? requests.service_ready : requests.ready;
    while (running_) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto ready = [&] {
            return !running_ || !ready_clients.empty() ||
                   (poll_control &&
                    (client_cleanup_pending_ || client_catalog_pending_ ||
                     backend_events_pending_));
        };
        if (poll_control) {
            signal.wait_until(lock, next_poll, ready);
        } else {
            signal.wait(lock, ready);
        }
        if (!running_) {
            break;
        }
        if (poll_control && backend_events_pending_) {
            backend_events_pending_ = false;
            lock.unlock();
            try {
                SendControlNotices(backend_->DrainEvents());
            } catch (const std::exception& error) {
                LOG(WARNING)
                    << "Bridge control event processing failed: " << error.what();
            }
            lock.lock();
            if (!running_) {
                break;
            }
        }
        const auto now = Clock::now();
        const bool poll_due =
            poll_control && now >= next_poll &&
            (ready_clients.empty() ||
             now - next_poll >= kMaxControlPollDefer);
        const bool cleanup_due = poll_control && client_cleanup_pending_;
        const bool catalog_due = poll_control && client_catalog_pending_;
        if (poll_due || cleanup_due || catalog_due) {
            std::unordered_set<ClientId> clients;
            clients.reserve(active_clients_.size());
            for (const auto& [id, _] : active_clients_) {
                clients.insert(id);
            }
            client_cleanup_pending_ = false;
            client_catalog_pending_ = false;
            lock.unlock();
            if (cleanup_due) {
                backend_->PruneClients(clients);
            }
            if (poll_due || catalog_due) {
                try {
                    SendControlNotices(poll_due ? backend_->Poll(clients)
                                                : backend_->PollServiceCatalog(clients));
                } catch (const std::exception& error) {
                    LOG(WARNING)
                        << "Bridge control poll failed: " << error.what();
                }
                if (poll_due) {
                    next_poll = Clock::now() + std::chrono::seconds(1);
                    continue;
                }
            }
            lock.lock();
        }

        if (!running_ || ready_clients.empty()) {
            continue;
        }

        // Run one request per ready client, preserving FIFO within each client.
        const auto client_id = ready_clients.front();
        ready_clients.pop_front();
        const auto pending = requests.by_client.find(client_id);
        auto& queue = pending->second;
        auto request = std::move(queue.pending.front());
        queue.pending.pop_front();
        queue.executing = true;
        --requests.count;
        requests.bytes -= request.cost;
        ++requests.active_count;
        requests.active_bytes += request.cost;
        const auto client = active_clients_.find(client_id);
        if (client == active_clients_.end()) {
            FinishRequest(requests, client_id, request.cost);
            continue;
        }
        const auto started = Clock::now();
        if (started >= request.expires) {
            auto& expired_client = *client->second;
            ++expired_client.expired_requests;
            EnqueueRequestError(expired_client, request.message,
                                "Bridge request expired before execution");
            EnqueueServiceCallEvent(expired_client, request.message,
                                    "queueExpired", request.queued,
                                    std::nullopt, started);
            FinishRequest(requests, client_id, request.cost);
            continue;
        }
        const auto& op = request.message["op"];
        const bool fetch_asset = op == "fetchAsset";
        const bool service_call = op == "callService";
        const bool parameter_read =
            op == "getParameters" || op == "subscribeParameterUpdates";
        std::shared_ptr<std::atomic<bool>> cancelled;
        if (fetch_asset || service_call || parameter_read || op == "publish") {
            auto& signal = client->second->request_cancelled;
            if (!signal) {
                signal = std::make_shared<std::atomic<bool>>(false);
            }
            cancelled = signal;
        }
        lock.unlock();
        Json response;
        std::string binary_reply;
        std::vector<ControlReply> notices;
        try {
            if (fetch_asset) {
                const auto can_read = [this, client_id](size_t bytes) {
                    std::lock_guard<std::mutex> send_lock(mutex_);
                    const auto target = active_clients_.find(client_id);
                    return target != active_clients_.end() &&
                           AllowAssetReplyLocked(*target->second,
                                                 Frame::CostForPayload(bytes));
                };
                response = backend_->FetchAsset(request.message, *cancelled,
                                                 can_read, &binary_reply);
            } else {
                response = backend_->Handle(client_id, request.message,
                                            std::move(request.binary),
                                            request.expires, cancelled.get(),
                                            &binary_reply,
                                            &notices);
            }
        } catch (const std::exception& error) {
            LOG_EVERY_N(WARNING, 100)
                << "Bridge request failed: " << error.what();
            if (const auto asset_id = BinaryAssetRequestId(request.message)) {
                binary_reply =
                    AssetResponse(*asset_id, {}, "Invalid or failed request");
            } else {
                binary_reply.clear();
                response = {{"op", "status"},
                            {"level", 2},
                            {"message", "Invalid or failed request"}};
            }
        }
        if (cancelled && cancelled->load(std::memory_order_relaxed)) {
            lock.lock();
            FinishRequest(requests, client_id, request.cost);
            continue;
        }
        const auto finished = Clock::now();
        const bool has_binary_reply = !binary_reply.empty();
        const char* outcome = "failed";
        if (service_call) {
            if (has_binary_reply ||
                (response.is_object() &&
                 response.value("op", "") == "serviceCallResponse")) {
                outcome = "succeeded";
            } else if (response.is_object() &&
                       response.value("reason", "") == "timedOut") {
                outcome = "timedOut";
            }
        }
        std::shared_ptr<const std::string> payload;
        if (has_binary_reply) {
            payload = std::make_shared<const std::string>(std::move(binary_reply));
        } else if (!response.is_null()) {
            CorrelateReply(request.message, &response);
            payload = std::make_shared<const std::string>(
                response.dump(-1, ' ', false, Json::error_handler_t::replace));
        }
        if (payload || service_call) {
            std::lock_guard<std::mutex> send_lock(mutex_);
            if (payload && fetch_asset) {
                SendAssetReplyLocked(client_id, request.message,
                                     std::move(payload), has_binary_reply);
            } else if (payload) {
                SendReplyLocked(client_id, std::move(payload), has_binary_reply);
            }
            if (service_call) {
                const auto caller = active_clients_.find(client_id);
                if (caller != active_clients_.end()) {
                    EnqueueServiceCallEvent(*caller->second, request.message,
                                            outcome, request.queued, started,
                                            finished, &response);
                }
            }
        }
        SendControlNotices(std::move(notices));
        lock.lock();
        FinishRequest(requests, client_id, request.cost);
    }
}

bool WebSocketServer::AcceptConnection(const mg_connection* conn) const {
    const auto* request = mg_get_request_info(conn);
    if (!running_ || !request || !request->local_uri ||
        std::string_view(request->local_uri) != "/" ||
        !OffersSubprotocol(request->acceptedWebSocketSubprotocol)) {
        return false;
    }
    const auto* origin = mg_get_header(conn, "Origin");
    const bool allowed_origin =
        origin && std::find(options_.allowed_origins.begin(),
                            options_.allowed_origins.end(),
                            origin) != options_.allowed_origins.end();
    // Preserve the desktop file origin for clients that use the bearer header.
    const bool desktop_origin = origin && std::string_view(origin) == "file://";
    if (origin && !allowed_origin && !desktop_origin) {
        return false;
    }
    if (auth_token_.empty()) {
        return true;
    }
    if (const auto* header = mg_get_header(conn, "Authorization")) {
        const std::string_view supplied(header);
        constexpr std::string_view prefix = "Bearer ";
        return supplied.substr(0, prefix.size()) == prefix &&
               EqualToken(supplied.substr(prefix.size()), auth_token_);
    }
    if (!allowed_origin || !request->is_ssl || browser_token_.empty()) {
        return false;
    }
    const auto* protocols = mg_get_header(conn, "Sec-WebSocket-Protocol");
    if (!protocols) {
        return false;
    }
    std::string_view tokens(protocols);
    while (!tokens.empty()) {
        const auto end = tokens.find(',');
        auto token = tokens.substr(0, end);
        const auto first = token.find_first_not_of(" \t");
        if (first != std::string_view::npos) {
            token =
                token.substr(first, token.find_last_not_of(" \t") - first + 1);
            if (token.substr(0, kBrowserTokenPrefix.size()) ==
                    kBrowserTokenPrefix &&
                EqualToken(token.substr(kBrowserTokenPrefix.size()),
                           browser_token_)) {
                return true;
            }
        }
        if (end == std::string_view::npos) {
            break;
        }
        tokens.remove_prefix(end + 1);
    }
    return false;
}

int WebSocketServer::ConnectCallback(const mg_connection* conn,
                                     void* user_data) {
    auto* server = static_cast<WebSocketServer*>(user_data);
    if (!server->AcceptConnection(conn)) {
        return 1;
    }
    std::lock_guard<std::mutex> lock(server->mutex_);
    return server->HasConnectionSlotLocked() ? 0 : 1;
}

void WebSocketServer::ReadyCallback(mg_connection* conn, void* user_data) {
    try {
        static_cast<WebSocketServer*>(user_data)->OnReady(conn);
    } catch (const std::exception& error) {
        LOG(ERROR) << "Cannot initialize bridge connection: " << error.what();
        static_cast<WebSocketServer*>(user_data)->OnClose(conn);
        autolink_bridge_reject_ready(conn);
    }
}

int WebSocketServer::DataCallback(mg_connection* conn, int bits, char* data,
                                  size_t length, void* user_data) {
    try {
        return static_cast<WebSocketServer*>(user_data)->OnData(conn, bits,
                                                                data, length);
    } catch (const std::exception& error) {
        LOG(WARNING) << "Cannot process bridge message: " << error.what();
        return 0;
    }
}

void WebSocketServer::CloseCallback(const mg_connection* conn,
                                    void* user_data) {
    static_cast<WebSocketServer*>(user_data)->OnClose(conn);
}

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
