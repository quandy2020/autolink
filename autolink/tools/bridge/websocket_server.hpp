/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *****************************************************************************/

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "autolink/tools/bridge/bridge_protocol.hpp"
#include "autolink/tools/bridge/control_backend.hpp"
#include "civetweb.h"

namespace autolink {
namespace tools {
namespace bridge {

class WebSocketServer
{
public:
    explicit WebSocketServer(BridgeOptions options,
                             std::unique_ptr<ControlBackend> backend = nullptr);
    ~WebSocketServer();

    WebSocketServer(const WebSocketServer&) = delete;
    WebSocketServer& operator=(const WebSocketServer&) = delete;

    bool Start();
    void Stop();

    // Returns IDs in input order. An oversized description receives ID zero.
    std::vector<ChannelId> AddChannels(std::vector<ChannelWithoutId> channels);
    void RemoveChannels(const std::vector<ChannelId>& channel_ids);
    void UpdateGraph(ConnectionGraph graph, uint64_t demand_epoch);
    void SendPendingGraphSnapshots(uint64_t demand_epoch);
    struct SampleTime {
        uint64_t timestamp_ns;
        uint64_t clock_generation = 0;
    };
    SampleTime SampleClock();
    void BroadcastTime();
    enum class ReaderState { Idle, Active, Failed };
    void UpdateReaderStatus(ChannelId id, ReaderQos qos, ReaderState state);
    // Preflight for channels whose subscribers all use the transcoded payload.
    bool ShouldTranscode(ChannelId channel_id);

    // With protobuf_alternative, reports whether a JSON subscriber is ready.
    bool BroadcastMessage(ChannelId channel_id, SampleTime time,
                          std::shared_ptr<const std::string> payload,
                          bool protobuf_alternative = false);
    struct Demand {
        std::unordered_set<ChannelId> channels;
        size_t active_clients = 0;
        bool graph = false;
        bool graph_snapshot_pending = false;
        uint64_t graph_epoch = 0;
        bool topology_changed = false;
        uint64_t revision = 0;
    };
    Demand TakeDemand();
    void NotifyTopologyChange();
    void WaitForDemandChange(uint64_t revision,
                             std::chrono::steady_clock::time_point deadline);

private:
    enum class FrameKind { Text, Graph, BinaryControl, Clock, LatestTopic };
    using InitialFrames = std::vector<std::shared_ptr<const std::string>>;

    struct InitialCatalog {
        std::shared_ptr<const std::string> server_info;
        std::vector<std::shared_ptr<const std::string>> channels;
        std::once_flag build_frames;
        std::shared_ptr<const InitialFrames> frames;

        std::shared_ptr<const InitialFrames> GetFrames();
    };

    struct Frame {
        std::shared_ptr<const std::string> payload;
        std::optional<SubscriptionId> subscription;
        uint64_t timestamp_ns = 0;
        FrameKind kind = FrameKind::Text;
        uint64_t enqueue_sequence = 0;
        uint64_t requires_controls_before = 0;

        bool IsData() const {
            return subscription.has_value() || kind == FrameKind::Clock;
        }

        static size_t CostForPayload(size_t bytes) {
            return sizeof(Frame) + bytes + 13;
        }

        size_t Cost() const {
            return CostForPayload(payload->size());
        }
    };

    struct RetainedSample {
        Frame frame;
        std::list<RetainedSample*>::iterator position;
    };

    struct ClientInfo {
        ClientId id = 0;
        std::unordered_map<SubscriptionId, ChannelId> subscription_channels;
        bool graph_subscribed = false;
        bool graph_initialized = false;
        bool graph_delta = false;
        bool graph_paged = false;
        bool graph_queued = false;
        bool graph_snapshot_oversized = false;
        size_t graph_retry_bytes = 0;
        bool service_call_events = false;
        bool closing = false;
        std::shared_ptr<std::atomic<bool>> request_cancelled;
        std::optional<std::string> close_payload;
        std::optional<int> fragment_opcode;
        std::string fragments;
        size_t queued_data_bytes = 0;
        size_t in_flight_data_bytes = 0;
        size_t queued_control_bytes = 0;
        size_t in_flight_control_bytes = 0;
        uint64_t dropped_data = 0;
        uint64_t dropped_data_bytes = 0;
        uint64_t sent_topic_frames = 0;
        uint64_t sent_topic_bytes = 0;
        uint64_t rate_limited_topic_frames = 0;
        uint64_t oversized_topic_frames = 0;
        uint64_t skipped_json_encodes = 0;
        uint64_t skipped_topic_transcodes = 0;
        uint64_t skipped_transcodes_by_backpressure = 0;
        uint64_t coalesced_graph_frames = 0;
        uint64_t deferred_graph_frames = 0;
        uint64_t coalesced_clock_frames = 0;
        uint64_t coalesced_topic_frames = 0;
        uint64_t rejected_requests = 0;
        uint64_t expired_requests = 0;
        uint64_t dropped_service_call_events = 0;
        uint64_t deferred_parameter_updates = 0;
        uint64_t deferred_service_catalog_updates = 0;
        uint64_t next_frame_sequence = 0;
        uint64_t clock_reset_barrier = 0;
        uint64_t topic_frames_discarded_on_rewind = 0;
        std::deque<Frame> data_frames;
        std::list<Frame> latest_frames;
        std::unordered_map<SubscriptionId, std::list<Frame>::iterator>
            latest_by_subscription;
        std::optional<Frame> pending_clock;
        std::deque<Frame> control_frames;
        std::shared_ptr<const InitialFrames> initial_frames;
        size_t next_initial_frame = 0;
        std::condition_variable ready;
        std::thread sender;

        size_t OutstandingControlBytes() const {
            return queued_control_bytes + in_flight_control_bytes;
        }

        Frame* DataFront() {
            auto* front = data_frames.empty() ? nullptr : &data_frames.front();
            if (!latest_frames.empty() &&
                (!front || latest_frames.front().enqueue_sequence <
                               front->enqueue_sequence)) {
                front = &latest_frames.front();
            }
            if (pending_clock &&
                (!front || pending_clock->enqueue_sequence <
                               front->enqueue_sequence)) {
                front = &*pending_clock;
            }
            return front;
        }

        Frame PopDataFront() {
            auto frame = std::move(*DataFront());
            if (frame.kind == FrameKind::Clock) {
                pending_clock.reset();
            } else if (frame.kind == FrameKind::LatestTopic) {
                latest_by_subscription.erase(*frame.subscription);
                latest_frames.pop_front();
            } else {
                data_frames.pop_front();
            }
            queued_data_bytes -= frame.Cost();
            return frame;
        }

        void ClearDataFrames() {
            data_frames.clear();
            latest_by_subscription.clear();
            latest_frames.clear();
            pending_clock.reset();
            queued_data_bytes = 0;
        }

        void ClearFrames() {
            ClearDataFrames();
            control_frames.clear();
            initial_frames.reset();
            queued_control_bytes = 0;
            graph_queued = false;
        }
    };

    struct Subscriber {
        SubscriptionId id;
        std::chrono::milliseconds interval;
        bool latest_only = false;
        bool protobuf_alternative = false;
        uint32_t max_payload_bytes = 0;
        uint64_t requires_controls_before = 0;
        std::chrono::steady_clock::time_point next_delivery =
            std::chrono::steady_clock::time_point::min();
    };

    struct SubscriptionOptions {
        std::optional<std::chrono::milliseconds> interval;
        std::optional<bool> latest_only;
        bool protobuf_alternative = false;
        std::optional<uint32_t> max_payload_bytes;
        uint64_t requires_controls_before = 0;
    };

    struct Request {
        nlohmann::json message;
        std::string binary;
        size_t cost;
        std::chrono::steady_clock::time_point queued;
        std::chrono::steady_clock::time_point expires;
    };
    struct RequestQueue {
        struct ClientRequests {
            std::deque<Request> pending;
            bool executing = false;
        };
        std::unordered_map<ClientId, ClientRequests> by_client;
        // Each idle client with pending requests belongs to one ready queue.
        std::deque<ClientId> ready_clients;
        std::deque<ClientId> ready_services;
        size_t count = 0;
        size_t bytes = 0;
        size_t active_count = 0;
        size_t active_bytes = 0;
        std::condition_variable ready;
        std::condition_variable service_ready;

        size_t OutstandingBytes() const {
            return bytes + active_bytes;
        }

        void ClearPending() {
            by_client.clear();
            ready_clients.clear();
            ready_services.clear();
            count = 0;
            bytes = 0;
        }
    };

    struct ReaderStatus {
        ReaderQos qos;
        ReaderState state = ReaderState::Idle;
    };

    BridgeOptions options_;
    std::unique_ptr<ControlBackend> backend_;
    std::string auth_token_;
    std::string browser_token_;
    RequestQueue control_requests_;
    RequestQueue asset_requests_;
    bool client_cleanup_pending_ = false;
    bool client_catalog_pending_ = false;
    bool backend_events_pending_ = false;
    std::condition_variable senders_finished_;
    size_t active_senders_ = 0;
    uint64_t failed_frame_writes_ = 0;
    uint64_t asset_responses_backpressured_ = 0;
    std::thread control_worker_;
    std::vector<std::thread> service_workers_;
    std::thread asset_worker_;
    ClientId next_client_id_ = 1;
    mg_context* context_ = nullptr;
    std::atomic<bool> running_{false};
    std::string session_id_;
    std::chrono::steady_clock::time_point session_start_;
    bool track_clock_rewinds_ = false;

    mutable std::mutex mutex_;
    ChannelId next_channel_id_ = 1;
    std::unordered_map<ChannelId, std::shared_ptr<const std::string>> channels_;
    std::unordered_map<ChannelId, ReaderStatus> reader_status_;
    std::unordered_set<ChannelId> protobuf_alternatives_;
    std::shared_ptr<InitialCatalog> initial_catalog_;
    std::unordered_map<const mg_connection*, std::unique_ptr<ClientInfo>>
        clients_;
    // Client pointers are valid while indexed. All access holds mutex_.
    std::unordered_map<ClientId, ClientInfo*> active_clients_;
    std::unordered_map<ChannelId, std::unordered_map<ClientInfo*, Subscriber>>
        subscribers_;
    std::unordered_map<ChannelId, std::array<RetainedSample, 2>> retained_topics_;
    // Slot addresses remain stable until their channel is erased.
    std::list<RetainedSample*> retained_order_;
    size_t retained_bytes_ = 0;
    uint64_t retained_sample_evictions_ = 0;
    std::optional<uint64_t> last_clock_time_;
    uint64_t clock_generation_ = 0;
    uint64_t demand_revision_ = 0;
    bool topology_changed_ = false;
    size_t graph_subscribers_ = 0;
    uint64_t graph_demand_epoch_ = 0;
    std::condition_variable demand_changed_;
    // Serializes graph generations without holding the data queue mutex.
    std::mutex graph_mutex_;
    ConnectionGraph graph_;
    uint64_t graph_revision_ = 0;
    uint64_t graph_collected_epoch_ = 0;
    std::shared_ptr<const std::string> graph_snapshot_;

    const char* offered_subprotocols_[2] = {};
    mg_websocket_subprotocols subprotocols_{};

    bool OffersSubprotocol(const char* name) const;

    // Call with mutex_ held. Socket I/O runs only in the client's sender.
    bool Enqueue(ClientInfo& client, Frame frame);
    SampleTime SampleClockLocked();
    bool EnqueueTopic(ClientInfo& client, const Subscriber& subscriber,
                      const Frame& sample);
    bool CanFitTopicFrame(const ClientInfo& client) const;
    void DropRetainedSample(RetainedSample& retained);
    void ReplaceRetainedSample(RetainedSample& retained, Frame sample);
    void EnqueueRequestError(ClientInfo& client, const nlohmann::json& request,
                             const char* message);
    void EnqueueServiceCallEvent(
        ClientInfo& client, const nlohmann::json& request, const char* outcome,
        std::chrono::steady_clock::time_point queued,
        std::optional<std::chrono::steady_clock::time_point> started,
        std::chrono::steady_clock::time_point finished,
        const nlohmann::json* response = nullptr);
    void MarkClientClosing(ClientInfo& client);
    const char* AddSubscription(
        ClientInfo& client, ChannelId channel, SubscriptionId id,
        const SubscriptionOptions& options);
    void RemoveSubscriber(ClientInfo& client, ChannelId channel);
    void NotifyDemandChange();
    std::shared_ptr<const std::string> GraphSnapshot(
        const ConnectionGraph& graph);
    static bool GraphSnapshotReady(const ClientInfo& client);
    void DropQueuedGraph(ClientInfo& client);
    void EnqueueGraph(ClientInfo& client,
                      const std::shared_ptr<const std::string>& payload,
                      bool snapshot);
    void DropUnsubscribedFrames(ClientInfo& client);
    void UpdatePendingSamples(ClientInfo& client, const Subscriber& subscription,
                              bool keep_latest);
    bool DropLatestFrame(ClientInfo& client, SubscriptionId id);
    void HandleSubscriptions(ClientInfo& client, const nlohmann::json& request,
                             bool subscribe);
    void HandleGraphSubscription(ClientInfo& client,
                                 const nlohmann::json& request, bool subscribe);
    bool SendGraphPage(mg_connection* conn, const nlohmann::json& request);
    void BroadcastTextLocked(const std::shared_ptr<const std::string>& payload);
    std::shared_ptr<InitialCatalog> GetInitialCatalogLocked();
    void SendLoop(mg_connection* conn, ClientInfo& client);
    void RequestLoop(RequestQueue& requests, bool poll_control,
                     bool service_worker = false);
    void CancelRequests(RequestQueue& requests, ClientId client);
    void ActivateNextRequest(RequestQueue& requests, ClientId id,
                             const RequestQueue::ClientRequests& queue);
    void FinishRequest(RequestQueue& requests, ClientId id, size_t cost);
    void SendControlNotices(std::vector<ControlReply> notices);
    void SendReplyLocked(ClientId client,
                         std::shared_ptr<const std::string> message,
                         bool binary = false);
    void SendAssetReplyLocked(ClientId id, const nlohmann::json& request,
                              std::shared_ptr<const std::string> message,
                              bool binary);
    bool AllowAssetReplyLocked(const ClientInfo& client, size_t cost);
    void QueueRequest(ClientInfo& client, nlohmann::json message,
                      std::string binary, size_t cost);
    bool AcceptConnection(const mg_connection* conn) const;
    bool HasConnectionSlotLocked() const;
    bool CloseWithReply(const mg_connection* conn, std::string payload);
    void OnReady(mg_connection* conn);
    void OnClose(const mg_connection* conn);
    bool OnData(mg_connection* conn, int bits, const char* data,
                size_t data_len);
    bool OnMessage(mg_connection* conn, int opcode, const char* data,
                   size_t data_len, std::string& assembled);

    static int ConnectCallback(const mg_connection* conn, void* user_data);
    static void ReadyCallback(mg_connection* conn, void* user_data);
    static int DataCallback(mg_connection* conn, int bits, char* data,
                            size_t data_len, void* user_data);
    static void CloseCallback(const mg_connection* conn, void* user_data);
};

}  // namespace bridge
}  // namespace tools
}  // namespace autolink
