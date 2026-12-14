/******************************************************************************
 * Copyright 2026 The Openbot Authors (duyongquan)
 *****************************************************************************/

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <google/protobuf/descriptor.pb.h>

#include "autolink/autolink.hpp"
#include "autolink/logger/log_rosout_bridge.hpp"
#include "autolink/message/raw_message.hpp"
#include "autolink/parameter/parameter_server.hpp"
#include "autolink/parameter/parameter_service_names.hpp"
#include "autolink/proto/proto_desc.pb.h"
#include "bridge_fixture_request.pb.h"
#include "bridge_fixture_response.pb.h"
#include "examples.pb.h"

namespace {

auto VersionedWriter(const std::shared_ptr<autolink::Node>& node,
                     const std::string& topic, const char* field_name) {
    using google::protobuf::FieldDescriptorProto;
    google::protobuf::FileDescriptorProto file;
    file.set_name("bridge_fixture_versioned.proto");
    file.set_package("autolink.examples.bridge_fixture");
    file.set_syntax("proto3");
    auto* message = file.add_message_type();
    message->set_name("Versioned");
    const auto add_field = [](auto* owner, const char* name, int number,
                              FieldDescriptorProto::Type type) {
        auto* field = owner->add_field();
        field->set_name(name);
        field->set_number(number);
        field->set_type(type);
        field->set_label(FieldDescriptorProto::LABEL_OPTIONAL);
        return field;
    };
    add_field(message, field_name, 1, FieldDescriptorProto::TYPE_STRING);

    auto* detail = message->add_nested_type();
    detail->set_name("Detail");
    add_field(detail, "counter", 1, FieldDescriptorProto::TYPE_UINT64);
    add_field(message, "detail", 2, FieldDescriptorProto::TYPE_MESSAGE)
        ->set_type_name(".autolink.examples.bridge_fixture.Versioned.Detail");
    add_field(message, "payloads", 3, FieldDescriptorProto::TYPE_BYTES)
        ->set_label(FieldDescriptorProto::LABEL_REPEATED);

    auto* labels = message->add_nested_type();
    labels->set_name("LabelsEntry");
    labels->mutable_options()->set_map_entry(true);
    add_field(labels, "key", 1, FieldDescriptorProto::TYPE_STRING);
    add_field(labels, "value", 2, FieldDescriptorProto::TYPE_INT32);
    auto* map =
        add_field(message, "labels", 4, FieldDescriptorProto::TYPE_MESSAGE);
    map->set_type_name(
        ".autolink.examples.bridge_fixture.Versioned.LabelsEntry");
    map->set_label(FieldDescriptorProto::LABEL_REPEATED);
    add_field(message, "next", 5, FieldDescriptorProto::TYPE_MESSAGE)
        ->set_type_name(".autolink.examples.bridge_fixture.Versioned");

    autolink::proto::ProtoDesc desc;
    desc.set_desc(file.SerializeAsString());
    autolink::proto::RoleAttributes attr;
    attr.set_channel_name(topic);
    attr.set_message_type("autolink.examples.bridge_fixture.Versioned");
    attr.set_proto_desc(desc.SerializeAsString());
    return node->CreateWriter<autolink::message::RawMessage>(attr);
}

}  // namespace

int main(int argc, char** argv) {
    using autolink::examples::Chatter;
    using autolink::examples::bridge_fixture::Request;
    using autolink::examples::bridge_fixture::Response;

    if (argc != 2 || std::string(argv[1]).empty()) {
        std::cerr << "Usage: " << argv[0] << " PREFIX\n";
        return 2;
    }
    if (!autolink::Init(argv[0])) {
        return 1;
    }

    const std::string prefix = argv[1];
    auto node = autolink::CreateNode(prefix);
    if (!node) {
        return 1;
    }
    autolink::ParameterServer parameters(node);
    auto telemetry = node->CreateWriter<Chatter>(prefix + "/telemetry");
    if (!telemetry) {
        return 1;
    }
    std::atomic<bool> peer_sample_received{false};
    std::atomic<bool> peer_service_received{false};
    const auto echo_message =
        [telemetry, &peer_sample_received](const std::shared_ptr<const Chatter>& message) {
            if (message->content() == "bridge-peer-during-service") {
                peer_sample_received = true;
            }
            telemetry->Write(*message);
        };
    auto echo = node->CreateReader<Chatter>(prefix + "/incoming", echo_message);
    auto auxiliary_echo =
        node->CreateReader<Chatter>(prefix + "/incoming_aux", echo_message);
    std::shared_ptr<autolink::Writer<Chatter>> conflicting_writer;
    std::atomic<bool> legacy_read_active{false};
    std::shared_ptr<autolink::Node> legacy_node;
    std::shared_ptr<autolink::Service<autolink::proto::ParamName,
                                     autolink::proto::Param>> legacy_get;
    std::shared_ptr<autolink::Service<autolink::proto::NodeName,
                                     autolink::proto::Params>> legacy_list;
    std::shared_ptr<autolink::Node> nested_node;
    std::unique_ptr<autolink::ParameterServer> nested_parameters;
    const auto convert = [&](const std::shared_ptr<Request>& request,
                             std::shared_ptr<Response>& response) {
        if (request->label() == "bridge-scheduling-probe") {
            std::this_thread::sleep_for(std::chrono::milliseconds(450));
        }
        if (request->label() == "bridge-parameter-events") {
            parameters.SetParameter(autolink::Parameter("fixture_value", 8));
            parameters.SetParameter(autolink::Parameter("fixture_value", 7));
            parameters.UnsetParameter("fixture_value");
            parameters.SetParameter(autolink::Parameter("fixture_value", 7));
        }
        if (request->label() == "bridge-publication-conflict-on") {
            conflicting_writer = node->CreateWriter<Chatter>(prefix + "/uploaded");
        } else if (request->label() == "bridge-publication-conflict-off") {
            conflicting_writer.reset();
        }
        response->set_copied_key(request->request_key());
        response->set_echoed_label(request->label());
        if (request->label() == "bridge-service-isolation") {
            peer_sample_received = false;
            peer_service_received = false;
            parameters.SetParameter(autolink::Parameter("fixture_value", 8));
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::milliseconds(750);
            while ((!peer_sample_received.load() || !peer_service_received.load()) &&
                   std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            response->set_echoed_label(
                peer_sample_received.load() && peer_service_received.load()
                    ? "peer-received" : "peer-blocked");
            parameters.SetParameter(autolink::Parameter("fixture_value", 7));
        }
        if (request->label() == "bridge-nested-parameters-on") {
            nested_node = autolink::CreateNode(prefix + "/nested");
            if (!nested_node) {
                return;
            }
            nested_parameters =
                std::make_unique<autolink::ParameterServer>(nested_node);
            parameters.SetParameter(autolink::Parameter("nested/value", 17));
            nested_parameters->SetParameter(autolink::Parameter("value", 29));
        } else if (request->label() == "bridge-nested-parameters-off") {
            parameters.UnsetParameter("nested/value");
            nested_parameters.reset();
            nested_node.reset();
        } else if (request->label() == "bridge-legacy-poll-on") {
            legacy_node = autolink::CreateNode(prefix + "_legacy");
            if (!legacy_node) {
                return;
            }
            legacy_get = legacy_node->CreateService<autolink::proto::ParamName,
                                                    autolink::proto::Param>(
                autolink::FixParameterServiceName(
                    legacy_node->Name(), autolink::GET_PARAMETER_SERVICE_NAME),
                [&](const auto& key, auto& value) {
                    legacy_read_active = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(850));
                    value->set_name(key->value());
                    value->set_type(autolink::proto::INT);
                    value->set_int_value(7);
                    legacy_read_active = false;
                });
            legacy_list = legacy_node->CreateService<autolink::proto::NodeName,
                                                     autolink::proto::Params>(
                autolink::FixParameterServiceName(
                    legacy_node->Name(), autolink::LIST_PARAMETERS_SERVICE_NAME),
                [](const auto&, auto&) {});
        } else if (request->label() == "bridge-legacy-poll-probe") {
            response->set_echoed_label(legacy_read_active.load() ? "active" : "idle");
        } else if (request->label() == "bridge-legacy-poll-off") {
            legacy_list.reset();
            legacy_get.reset();
            legacy_node.reset();
        }
    };
    auto service =
        node->CreateService<Request, Response>(prefix + "/convert", convert);
    auto quick = node->CreateService<Request, Response>(
        prefix + "/quick",
        [&peer_service_received](const auto& request, auto& response) {
            peer_service_received = true;
            response->set_copied_key(request->request_key());
            response->set_echoed_label(request->label());
        });
    auto older =
        VersionedWriter(node, prefix + "/version_older", "older_value");
    auto newer =
        VersionedWriter(node, prefix + "/version_newer", "newer_value");
    auto raw =
        node->CreateWriter<autolink::message::RawMessage>(prefix + "/raw");
    auto caller_node = autolink::CreateNode(prefix + "_caller");
    if (!caller_node) {
        return 1;
    }
    auto caller =
        caller_node->CreateClient<Request, Response>(prefix + "/convert");
    auto other_caller =
        caller_node->CreateClient<Request, Response>(prefix + "/convert");
    if (!echo || !auxiliary_echo || !service || !quick || !older || !newer || !raw ||
        !caller || !other_caller) {
        return 1;
    }

    parameters.SetParameter(autolink::Parameter("fixture_value", 7));
    parameters.SetParameter(
        autolink::Parameter("fixture_large", std::string(300 * 1024, 'x')));
    parameters.SetParameter(autolink::Parameter("remove_service", false));
    parameters.SetParameter(autolink::Parameter("hidden_value", 99));
    std::cout << "Bridge fixture ready\n" << std::flush;
    Chatter heartbeat;
    heartbeat.set_content("bridge fixture");
    // Both revisions carry the same wire values with different field 1 names.
    const autolink::message::RawMessage versioned(
        std::string("\x0a\x01v"
                    "\x12\x02\x08\x2a"
                    "\x1a\x01\xff"
                    "\x22\x08\x0a\x04left\x10\x07"));
    const autolink::message::RawMessage raw_sample(
        std::string("\0\xff\x80", 3));
    while (autolink::OK()) {
        autolink::Parameter restart_service;
        if (service &&
            parameters.GetParameter("restart_service", &restart_service) &&
            restart_service.AsBool()) {
            parameters.UnsetParameter("restart_service");
            service.reset();
            service = node->CreateService<Request, Response>(prefix + "/convert",
                                                              convert);
        }
        autolink::Parameter remove_service;
        if (parameters.GetParameter("remove_service", &remove_service)) {
            if (service && remove_service.AsBool()) {
                service.reset();
                other_caller.reset();
            } else if (!service && !remove_service.AsBool()) {
                caller.reset();
            }
        }
        telemetry->Write(heartbeat);
        older->Write(versioned);
        newer->Write(versioned);
        raw->Write(raw_sample);
        autolink::logger::BroadcastLogToRosout(1, prefix,
                                               "bridge fixture log \x01", 123);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return 0;
}
