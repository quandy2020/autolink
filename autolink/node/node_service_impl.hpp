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

#include <memory>
#include <string>

#include "autolink/service/client.hpp"
#include "autolink/service/service.hpp"

namespace autolink {

class Node;

/**
 * @class NodeServiceImpl
 * @brief The implementation for Node to create Objects connected by Param.
 * e.g. Param Server and Client
 */
class NodeServiceImpl
{
public:
    friend class Node;

    /**
     * @brief Construct a new Node Service Impl object
     *
     * @param node_name node name
     */
    explicit NodeServiceImpl(const std::string& node_name)
        : node_name_(node_name) {}

    /**
     * @brief Forbid default-constructor
     */
    NodeServiceImpl() = delete;

    /**
     * @brief Destroy the Node Service Impl object
     *
     */
    ~NodeServiceImpl() {}

private:
    template <typename Request, typename Response>
    auto CreateService(
        const std::string& service_name,
        const typename Service<Request, Response>::ServiceCallback&
            service_callback) ->
        typename std::shared_ptr<Service<Request, Response>>;

    template <typename Request, typename Response>
    auto CreateDeferredService(
        const std::string& service_name,
        const typename Service<Request, Response>::DeferredServiceCallback&
            deferred_callback) ->
        typename std::shared_ptr<Service<Request, Response>>;

    template <typename Request, typename Response>
    auto CreateClient(const std::string& service_name) ->
        typename std::shared_ptr<Client<Request, Response>>;

    std::string node_name_;
};

template <typename Request, typename Response>
auto NodeServiceImpl::CreateService(
    const std::string& service_name,
    const typename Service<Request, Response>::ServiceCallback&
        service_callback) ->
    typename std::shared_ptr<Service<Request, Response>> {
    auto service_ptr = std::make_shared<Service<Request, Response>>(
        node_name_, service_name, service_callback);
    RETURN_VAL_IF(!service_ptr->Init(), nullptr);

    return service_ptr;
}

template <typename Request, typename Response>
auto NodeServiceImpl::CreateDeferredService(
    const std::string& service_name,
    const typename Service<Request, Response>::DeferredServiceCallback&
        deferred_callback) ->
    typename std::shared_ptr<Service<Request, Response>> {
    auto service_ptr = std::make_shared<Service<Request, Response>>(
        node_name_, service_name, deferred_callback);
    RETURN_VAL_IF(!service_ptr->Init(), nullptr);

    return service_ptr;
}

template <typename Request, typename Response>
auto NodeServiceImpl::CreateClient(const std::string& service_name) ->
    typename std::shared_ptr<Client<Request, Response>> {
    auto client_ptr =
        std::make_shared<Client<Request, Response>>(node_name_, service_name);
    client_ptr->track_service_client_ = true;
    RETURN_VAL_IF(!client_ptr->Init(), nullptr);
    return client_ptr;
}

}  // namespace autolink
