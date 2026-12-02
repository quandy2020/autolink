/******************************************************************************
 * Copyright 2025 The Openbot Authors (duyongquan)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *****************************************************************************/

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "autolink/common/types.hpp"
#include "autolink/message/message_traits.hpp"
#include "autolink/node/node_channel_impl.hpp"
#include "autolink/proto/topology_change.pb.h"
#include "autolink/scheduler/scheduler.hpp"
#include "autolink/service/service_base.hpp"
#include "autolink/service_discovery/topology_manager.hpp"
#include "autolink/transport/transmitter/hybrid_transmitter.hpp"

namespace autolink {

/**
 * @class Service
 * @brief Service handles `Request` from the Client, and send a `Response` to
 * it.
 *
 * @tparam Request the request type
 * @tparam Response the response type
 */
template <typename Request, typename Response>
class Service : public ServiceBase
{
public:
    using ServiceCallback = std::function<void(const std::shared_ptr<Request>&,
                                               std::shared_ptr<Response>&)>;
    using DeferredServiceCallback = std::function<void(
        const std::shared_ptr<Request>&, const transport::MessageInfo&)>;
    using ChangeConnection =
        typename service_discovery::Manager::ChangeConnection;

    /**
     * @brief Construct a new Service object
     *
     * @param node_name used to fill RoleAttribute when join the topology
     * @param service_name the service name we provide
     * @param service_callback reference of `ServiceCallback` object
     */
    Service(const std::string& node_name, const std::string& service_name,
            const ServiceCallback& service_callback)
        : ServiceBase(service_name),
          node_name_(node_name),
          service_callback_(service_callback),
          request_channel_(service_name + SRV_CHANNEL_REQ_SUFFIX),
          response_channel_(service_name + SRV_CHANNEL_RES_SUFFIX) {}

    /**
     * @brief Construct a new Service object
     *
     * @param node_name used to fill RoleAttribute when join the topology
     * @param service_name the service name we provide
     * @param service_callback rvalue reference of `ServiceCallback` object
     */
    Service(const std::string& node_name, const std::string& service_name,
            ServiceCallback&& service_callback)
        : ServiceBase(service_name),
          node_name_(node_name),
          service_callback_(std::move(service_callback)),
          request_channel_(service_name + SRV_CHANNEL_REQ_SUFFIX),
          response_channel_(service_name + SRV_CHANNEL_RES_SUFFIX) {}

    /**
     * @brief Construct a Service whose handler sends responses asynchronously
     *        via SendDeferredResponse() (ROS 2 deferred service pattern).
     */
    Service(const std::string& node_name, const std::string& service_name,
            DeferredServiceCallback deferred_callback)
        : ServiceBase(service_name),
          node_name_(node_name),
          deferred_service_callback_(std::move(deferred_callback)),
          request_channel_(service_name + SRV_CHANNEL_REQ_SUFFIX),
          response_channel_(service_name + SRV_CHANNEL_RES_SUFFIX) {}

    /**
     * @brief Forbid default constructing
     */
    Service() = delete;

    ~Service() {
        destroy();
    }

    /**
     * @brief Init the Service
     */
    bool Init();

    /**
     * @brief Destroy the Service
     */
    void destroy();

    /**
     * @brief Send a deferred response for a previously received request header.
     *
     * Thread-safe; may be invoked from any thread while the Service is alive.
     * Returns false if the service has been destroyed or transmission failed.
     */
    bool SendDeferredResponse(const transport::MessageInfo& request_header,
                              const std::shared_ptr<Response>& response);

private:
    /** @brief A callback generation remains alive after copied transport listeners retire. */
    struct CallbackState {
        std::recursive_mutex mutex;  ///< Closes ingress only after its current callback exits.
        Service* owner = nullptr;  ///< Guarded owner; null before queued work is drained.
    };

    void HandleRequest(const std::shared_ptr<Request>& request,
                       const transport::MessageInfo& message_info);

    void SendResponse(const transport::MessageInfo& message_info,
                      const std::shared_ptr<Response>& response);

    bool IsInit(void) const {
        return request_receiver_ != nullptr;
    }

    template <typename MessageT>
    static void AddTopologyDescriptor(proto::RoleAttributes* attr,
                                      std::size_t max_bytes) {
        if (max_bytes == 0) {
            return;
        }
        std::string desc;
        message::GetDescriptorString<MessageT>(attr->message_type(), &desc);
        if (desc.size() <= max_bytes) {
            attr->set_proto_desc(std::move(desc));
        }
    }

    void JoinTheTopology();
    void LeaveTheTopology();
    void OnChannelChange(const proto::ChangeMsg& change_msg);

    std::string node_name_;
    ServiceCallback service_callback_;
    DeferredServiceCallback deferred_service_callback_;

    std::function<void(const std::shared_ptr<Request>&,
                       const transport::MessageInfo&)>
        request_callback_;
    std::shared_ptr<transport::Transmitter<Response>> response_transmitter_;
    std::shared_ptr<transport::Receiver<Request>> request_receiver_;
    std::string request_channel_;
    std::string response_channel_;
    std::mutex service_handle_request_mutex_;
    std::mutex response_send_mutex_;

    proto::RoleAttributes response_writer_attr_;
    proto::RoleAttributes request_reader_attr_;
    proto::RoleAttributes server_attr_;
    service_discovery::ChannelManagerPtr channel_manager_;
    service_discovery::ServiceManagerPtr service_manager_;
    ChangeConnection change_conn_;
    std::shared_ptr<CallbackState> callback_state_;  ///< Fresh gate per service Init generation.

    std::atomic<bool> inited_{false};  ///< Publishes worker shutdown without a volatile data race.
    void Enqueue(std::function<void()>&& task);
    void Process();
    std::thread thread_;
    std::mutex queue_mutex_;
    std::condition_variable condition_;
    std::deque<std::function<void()>> tasks_;
};

template <typename Request, typename Response>
void Service<Request, Response>::destroy() {
    if (callback_state_) {
        std::lock_guard<std::recursive_mutex> lock(callback_state_->mutex);
        callback_state_->owner = nullptr;
    }
    if (!inited_.exchange(false)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lg(queue_mutex_);
        this->tasks_.clear();
    }
    condition_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    // An admitted worker may still send its response. Leaving first disables
    // clients' matching response listeners before that worker can complete.
    LeaveTheTopology();
    if (service_manager_) {
        service_manager_->Leave(server_attr_, proto::RoleType::ROLE_SERVER);
        service_manager_.reset();
    }
    request_receiver_.reset();
    {
        std::lock_guard<std::mutex> send_lk(response_send_mutex_);
        response_transmitter_.reset();
        channel_manager_ = nullptr;
    }
}

template <typename Request, typename Response>
inline void Service<Request, Response>::Enqueue(std::function<void()>&& task) {
    std::lock_guard<std::mutex> lg(queue_mutex_);
    tasks_.emplace_back(std::move(task));
    condition_.notify_one();
}

template <typename Request, typename Response>
void Service<Request, Response>::Process() {
    while (!autolink::IsShutdown()) {
        std::unique_lock<std::mutex> ul(queue_mutex_);
        condition_.wait(ul,
                        [this]() { return !inited_ || !this->tasks_.empty(); });
        if (!inited_) {
            break;
        }
        if (!tasks_.empty()) {
            auto task = std::move(tasks_.front());
            tasks_.pop_front();
            ul.unlock();
            task();
        }
    }
}

template <typename Request, typename Response>
bool Service<Request, Response>::Init() {
    if (IsInit()) {
        return true;
    }
    proto::RoleAttributes role;
    role.set_host_name(common::GlobalData::Instance()->HostName());
    role.set_host_ip(common::GlobalData::Instance()->HostIp());
    role.set_process_id(common::GlobalData::Instance()->ProcessId());
    role.set_node_name(node_name_);
    role.set_channel_name(response_channel_);
    auto channel_id = common::GlobalData::RegisterChannel(response_channel_);
    role.set_channel_id(channel_id);
    role.set_message_type(message::MessageType<Response>());
    role.mutable_qos_profile()->CopyFrom(
        transport::QosProfileConf::QOS_PROFILE_SERVICES_DEFAULT);
    auto transport = transport::Transport::Instance();
    response_transmitter_ =
        transport->CreateTransmitter<Response>(role,
                                               proto::OptionalMode::HYBRID);
    if (response_transmitter_ == nullptr) {
        AERROR << " Create response pub failed.";
        return false;
    }
    if (auto hybrid = std::dynamic_pointer_cast<
            transport::HybridTransmitter<Response>>(response_transmitter_)) {
        hybrid->SetFallbackShmOnNoPeer(true);
    }
    response_writer_attr_.CopyFrom(role);
    response_writer_attr_.set_id(response_transmitter_->id().HashValue());

    callback_state_ = std::make_shared<CallbackState>();
    callback_state_->owner = this;
    request_callback_ = [state = callback_state_](
        const std::shared_ptr<Request>& request,
        const transport::MessageInfo& message_info) {
        std::lock_guard<std::recursive_mutex> lock(state->mutex);
        if (state->owner == nullptr) return;
        auto* owner = state->owner;
        // destroy() closes this gate before clearing the queue and joining the
        // sole worker. An admitted queued task cannot outlive that join.
        owner->Enqueue([owner, request, message_info] {
            owner->HandleRequest(request, message_info);
        });
    };

    role.set_channel_name(request_channel_);
    channel_id = common::GlobalData::RegisterChannel(request_channel_);
    role.set_channel_id(channel_id);
    role.set_message_type(message::MessageType<Request>());
    request_receiver_ = transport->CreateReceiver<Request>(
        role,
        [callback = request_callback_](const std::shared_ptr<Request>& request,
            const transport::MessageInfo& message_info,
            const proto::RoleAttributes& reader_attr) {
            (void)reader_attr;
            callback(request, message_info);
        },
        proto::OptionalMode::HYBRID);
    if (request_receiver_ == nullptr) {
        AERROR << " Create request sub failed." << request_channel_;
        std::lock_guard<std::recursive_mutex> lock(callback_state_->mutex);
        callback_state_->owner = nullptr;
        response_transmitter_.reset();
        return false;
    }
    request_reader_attr_.CopyFrom(role);
    request_reader_attr_.set_id(request_receiver_->id().HashValue());

    auto* topology = service_discovery::TopologyManager::Instance();
    channel_manager_ = topology->channel_manager();
    // Keep descriptors on the discovery roles. DDS discovery retains its
    // compact type-name-only announcements for late joiners.
    const auto descriptor_limit = topology->ServiceDescriptorLimit();
    AddTopologyDescriptor<Request>(&request_reader_attr_, descriptor_limit);
    AddTopologyDescriptor<Response>(&response_writer_attr_, descriptor_limit);
    JoinTheTopology();

    inited_ = true;
    thread_ = std::thread(&Service<Request, Response>::Process, this);

    server_attr_.set_host_name(role.host_name());
    server_attr_.set_host_ip(role.host_ip());
    server_attr_.set_process_id(role.process_id());
    server_attr_.set_node_name(node_name_);
    server_attr_.set_node_id(common::GlobalData::RegisterNode(node_name_));
    server_attr_.set_service_name(service_name_);
    server_attr_.set_service_id(common::GlobalData::RegisterService(service_name_));
    server_attr_.set_id(response_writer_attr_.id());
    service_manager_ = topology->service_manager();
    if (service_manager_) {
        service_manager_->Join(server_attr_, proto::RoleType::ROLE_SERVER);
    }
    return true;
}

template <typename Request, typename Response>
void Service<Request, Response>::JoinTheTopology() {
    change_conn_ = channel_manager_->AddChangeListener(
        [state = callback_state_](const proto::ChangeMsg& change) {
            std::lock_guard<std::recursive_mutex> lock(state->mutex);
            if (state->owner != nullptr) state->owner->OnChannelChange(change);
        });

    std::vector<proto::RoleAttributes> readers;
    channel_manager_->GetReadersOfChannel(response_channel_, &readers);
    for (auto& reader : readers) {
        response_transmitter_->Enable(reader);
    }
    channel_manager_->Join(response_writer_attr_, proto::RoleType::ROLE_WRITER,
                           message::HasSerializer<Response>::value);

    // Wildcard-enable request_receiver_ once so newly created cross-process
    // clients can send requests immediately without waiting for per-client
    // topology JOIN propagation (and without registering N listeners for N
    // clients).
    request_receiver_->Enable();
    channel_manager_->Join(request_reader_attr_, proto::RoleType::ROLE_READER,
                           message::HasSerializer<Request>::value);
}

template <typename Request, typename Response>
void Service<Request, Response>::LeaveTheTopology() {
    if (channel_manager_ == nullptr) {
        return;
    }
    channel_manager_->RemoveChangeListener(change_conn_);
    channel_manager_->Leave(response_writer_attr_,
                            proto::RoleType::ROLE_WRITER);
    channel_manager_->Leave(request_reader_attr_, proto::RoleType::ROLE_READER);
}

template <typename Request, typename Response>
void Service<Request, Response>::OnChannelChange(
    const proto::ChangeMsg& change_msg) {
    const auto& peer = change_msg.role_attr();
    const auto operate_type = change_msg.operate_type();

    if (peer.channel_name() == response_channel_ &&
        change_msg.role_type() == proto::RoleType::ROLE_READER) {
        if (operate_type == proto::OperateType::OPT_JOIN) {
            response_transmitter_->Enable(peer);
        } else {
            response_transmitter_->Disable(peer);
        }
        return;
    }
}

template <typename Request, typename Response>
void Service<Request, Response>::HandleRequest(
    const std::shared_ptr<Request>& request,
    const transport::MessageInfo& message_info) {
    if (!IsInit()) {
        return;
    }
    ADEBUG << "handling request:" << request_channel_;
    if (deferred_service_callback_) {
        deferred_service_callback_(request, message_info);
        return;
    }
    std::lock_guard<std::mutex> lk(service_handle_request_mutex_);
    auto response = std::make_shared<Response>();
    service_callback_(request, response);
    transport::MessageInfo msg_info(message_info);
    msg_info.set_sender_id(response_transmitter_->id());
    SendResponse(msg_info, response);
}

template <typename Request, typename Response>
bool Service<Request, Response>::SendDeferredResponse(
    const transport::MessageInfo& request_header,
    const std::shared_ptr<Response>& response) {
    if (!response) {
        return false;
    }
    std::lock_guard<std::mutex> send_lk(response_send_mutex_);
    if (!inited_.load(std::memory_order_acquire) ||
        response_transmitter_ == nullptr) {
        return false;
    }
    transport::MessageInfo msg_info(request_header);
    msg_info.set_sender_id(response_transmitter_->id());
    if (!response_transmitter_->Transmit(response, msg_info)) {
        AWARN << "SendDeferredResponse failed (no peer or transport error) "
                 "channel="
              << response_channel_;
        return false;
    }
    return true;
}

template <typename Request, typename Response>
void Service<Request, Response>::SendResponse(
    const transport::MessageInfo& message_info,
    const std::shared_ptr<Response>& response) {
    std::lock_guard<std::mutex> send_lk(response_send_mutex_);
    if (!IsInit() || response_transmitter_ == nullptr) {
        return;
    }
    if (!response_transmitter_->Transmit(response, message_info)) {
        AWARN << "SendResponse failed (no peer or transport error) channel="
              << response_channel_;
    }
}

}  // namespace autolink
