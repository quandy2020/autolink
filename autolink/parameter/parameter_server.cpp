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
#include "autolink/parameter/parameter_server.hpp"

#include "autolink/common/log.hpp"
#include "autolink/node/node.hpp"
#include "autolink/parameter/parameter_service_names.hpp"
#include "autolink/transport/qos/qos_profile_conf.hpp"

namespace autolink {

ParameterServer::ParameterServer(const std::shared_ptr<Node>& node)
    : node_(node) {
    auto name = node_->Name();
    proto::RoleAttributes events;
    events.set_channel_name(ParameterEventChannel(name));
    *events.mutable_qos_profile() =
        transport::QosProfileConf::QOS_PROFILE_PARAM_EVENT;
    events.mutable_qos_profile()->set_depth(PARAMETER_EVENT_QUEUE_DEPTH);
    event_writer_ = node_->CreateWriter<proto::ParameterEvent>(events);
    get_parameter_service_ = node_->CreateService<ParamName, Param>(
        FixParameterServiceName(name, GET_PARAMETER_SERVICE_NAME),
        [this](const std::shared_ptr<ParamName>& request,
               std::shared_ptr<Param>& response) {
            std::lock_guard<std::mutex> lock(param_map_mutex_);
            if (param_map_.find(request->value()) != param_map_.end()) {
                response->CopyFrom(param_map_[request->value()]);
            } else {
                AINFO << "GetParameterService: [" << request->value()
                      << "] not set";
            }
            if (event_writer_) {
                FillVersion(response->mutable_version());
            }
        });

    set_parameter_service_ = node_->CreateService<Param, BoolResult>(
        FixParameterServiceName(name, SET_PARAMETER_SERVICE_NAME),
        [this](const std::shared_ptr<Param>& request,
               std::shared_ptr<BoolResult>& response) {
            SetParameterProto(*request);
            response->set_value(true);
        });

    unset_parameter_service_ = node_->CreateService<ParamName, BoolResult>(
        FixParameterServiceName(name, UNSET_PARAMETER_SERVICE_NAME),
        [this](const std::shared_ptr<ParamName>& request,
               std::shared_ptr<BoolResult>& response) {
            if (!request->value().empty()) {
                UnsetParameter(request->value());
                response->set_value(true);
            }
        });

    list_parameters_service_ = node_->CreateService<NodeName, Params>(
        FixParameterServiceName(name, LIST_PARAMETERS_SERVICE_NAME),
        [this](const std::shared_ptr<NodeName>& request,
               std::shared_ptr<Params>& response) {
            std::lock_guard<std::mutex> lock(param_map_mutex_);
            for (auto& item : param_map_) {
                auto param = response->add_param();
                param->CopyFrom(item.second);
            }
            if (event_writer_) {
                FillVersion(response->mutable_version());
            }
        });
}

void ParameterServer::FillVersion(proto::ParameterVersion* version) const {
    version->set_writer_id(event_writer_->GetWriterId());
    version->set_revision(revision_);
}

void ParameterServer::SetParameter(const Parameter& parameter) {
    SetParameterProto(parameter.ToProtoParam());
}

void ParameterServer::SetParameterProto(const Param& parameter) {
    std::lock_guard<std::mutex> lock(param_map_mutex_);
    auto& stored = param_map_[parameter.name()];
    stored = parameter;
    stored.clear_version();
    ++revision_;
    // Keep publication in the same order as concurrent parameter mutations.
    if (event_writer_ && stored.ByteSizeLong() < MAX_PARAMETER_EVENT_BYTES) {
        proto::ParameterEvent event;
        *event.mutable_updated() = stored;
        FillVersion(event.mutable_version());
        if (event.ByteSizeLong() <= MAX_PARAMETER_EVENT_BYTES) {
            event_writer_->Write(event);
        }
    }
}

void ParameterServer::UnsetParameter(const std::string& parameter_name) {
    std::lock_guard<std::mutex> lock(param_map_mutex_);
    if (!param_map_.erase(parameter_name)) {
        return;
    }
    ++revision_;
    if (event_writer_ && parameter_name.size() < MAX_PARAMETER_EVENT_BYTES) {
        proto::ParameterEvent event;
        event.mutable_removed()->set_value(parameter_name);
        FillVersion(event.mutable_version());
        if (event.ByteSizeLong() <= MAX_PARAMETER_EVENT_BYTES) {
            event_writer_->Write(event);
        }
    }
}

bool ParameterServer::GetParameter(const std::string& parameter_name,
                                   Parameter* parameter) {
    std::lock_guard<std::mutex> lock(param_map_mutex_);
    auto ite = param_map_.find(parameter_name);
    if (ite == param_map_.end()) {
        return false;
    }
    parameter->FromProtoParam(ite->second);
    return true;
}

void ParameterServer::ListParameters(std::vector<Parameter>* parameters) {
    std::lock_guard<std::mutex> lock(param_map_mutex_);
    for (auto& item : param_map_) {
        Parameter parameter;
        parameter.FromProtoParam(item.second);
        parameters->emplace_back(parameter);
    }
}

}  // namespace autolink
