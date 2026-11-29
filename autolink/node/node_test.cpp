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

#include "autolink/node/node.hpp"

#include <algorithm>
#include <vector>

#include <google/protobuf/descriptor.h>
#include <google/protobuf/descriptor.pb.h>

#include "autolink/autolink.hpp"
#include "autolink/common/types.hpp"
#include "autolink/init.hpp"
#include "autolink/node/reader.hpp"
#include "autolink/node/writer.hpp"
#include "autolink/proto/parameter.pb.h"
#include "autolink/proto/proto_desc.pb.h"
#include "autolink/proto/unit_test.pb.h"
#include "autolink/service_discovery/topology_manager.hpp"
#include "gtest/gtest.h"

namespace autolink {

using autolink::proto::Chatter;

TEST(NodeTest, cases) {
    auto node = CreateNode("node_test");
    EXPECT_EQ(node->Name(), "node_test");

    proto::RoleAttributes attr;
    attr.set_channel_name("/node_test_channel");
    auto channel_id = common::GlobalData::RegisterChannel(attr.channel_name());
    attr.set_channel_id(channel_id);
    attr.mutable_qos_profile()->set_depth(10);

    auto reader = node->CreateReader<Chatter>(attr);
    EXPECT_TRUE(node->GetReader<Chatter>(attr.channel_name()));

    auto writer = node->CreateWriter<Chatter>(attr);
    auto server = node->CreateService<Chatter, Chatter>(
        "node_test_server", [](const std::shared_ptr<Chatter>& request,
                               std::shared_ptr<Chatter>& response) {
            AINFO << "server: I am server";
            static uint64_t id = 0;
            ++id;
            response->set_seq(id);
            response->set_timestamp(0);
        });
    auto client = node->CreateClient<Chatter, Chatter>("node_test_server");
    auto chatter_msg = std::make_shared<Chatter>();
    chatter_msg->set_seq(0);
    chatter_msg->set_timestamp(0);
    auto res = client->SendRequest(chatter_msg);
    EXPECT_EQ(res->seq(), 1);

    node->Observe();
    node->ClearData();
}

TEST(NodeTest, ServiceRegistrationFollowsServerLifetime) {
    auto node = CreateNode("service_lifetime_test");
    ASSERT_NE(node, nullptr);
    auto manager =
        service_discovery::TopologyManager::Instance()->service_manager();
    const std::string name = "service_lifetime_test_call";
    auto create_server = [&] {
        return node->CreateService<Chatter, proto::BoolResult>(
            name, [](const std::shared_ptr<Chatter>&,
                     std::shared_ptr<proto::BoolResult>& response) {
                response->set_value(true);
            });
    };
    auto old_server = create_server();
    ASSERT_NE(old_server, nullptr);
    EXPECT_TRUE(manager->HasService(name));
    auto replacement = create_server();
    ASSERT_NE(replacement, nullptr);

    old_server->destroy();
    EXPECT_TRUE(manager->HasService(name));
    replacement->destroy();
    EXPECT_FALSE(manager->HasService(name));

    EXPECT_NE(create_server(), nullptr);
    EXPECT_FALSE(manager->HasService(name));
}

TEST(NodeTest, ServiceEndpointsAdvertiseTheirOwnSchemas) {
    auto* topology = service_discovery::TopologyManager::Instance();
    if (topology->ServiceDescriptorLimit() == 0) {
        GTEST_SKIP() << "The selected discovery backend does not publish "
                        "service schemas";
    }
    auto node = CreateNode("service_descriptor_test");
    ASSERT_NE(node, nullptr);

    const std::string name = "service_descriptor_test_call";
    auto server = node->CreateService<Chatter, proto::BoolResult>(
        name, [](const std::shared_ptr<Chatter>&,
                 std::shared_ptr<proto::BoolResult>& response) {
            response->set_value(true);
        });
    ASSERT_NE(server, nullptr);

    std::vector<proto::RoleAttributes> request_readers, response_writers;
    topology->channel_manager()->GetReadersOfChannel(
        name + SRV_CHANNEL_REQ_SUFFIX, &request_readers);
    topology->channel_manager()->GetWritersOfChannel(
        name + SRV_CHANNEL_RES_SUFFIX, &response_writers);
    auto expect_schema = [&](const auto& roles, const auto* descriptor) {
        const auto role =
            std::find_if(roles.begin(), roles.end(), [&](const auto& entry) {
                return entry.node_name() == node->Name() &&
                       entry.process_id() ==
                           common::GlobalData::Instance()->ProcessId();
            });
        ASSERT_NE(role, roles.end());
        EXPECT_EQ(role->message_type(), descriptor->full_name());
        ASSERT_FALSE(role->proto_desc().empty());
        proto::ProtoDesc wrapped;
        ASSERT_TRUE(wrapped.ParseFromString(role->proto_desc()));
        google::protobuf::FileDescriptorProto file;
        ASSERT_TRUE(file.ParseFromString(wrapped.desc()));
        EXPECT_EQ(file.name(), descriptor->file()->name());
    };
    expect_schema(request_readers, Chatter::descriptor());
    expect_schema(response_writers, proto::BoolResult::descriptor());
}

}  // namespace autolink

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    autolink::Init(argv[0]);
    return RUN_ALL_TESTS();
}
