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

#include "autolink/parameter/parameter_client.hpp"

#include <memory>
#include <thread>
#include <vector>

#include "autolink/autolink.hpp"
#include "autolink/init.hpp"
#include "autolink/message/protobuf_factory.hpp"
#include "autolink/parameter/parameter_server.hpp"
#include "autolink/parameter/parameter_service_names.hpp"
#include "gtest/gtest.h"

namespace autolink {

class ParameterClientTest : public ::testing::Test
{
protected:
    ParameterClientTest() {
        autolink::Init("parameter_client_test");
        SetState(STATE_INITIALIZED);
        node_ = CreateNode("parameter_server");
    }

    virtual void SetUp() {
        // Called before every TEST_F(ParameterClientTest, *)
        ps_.reset(new ParameterServer(node_));
        pc_.reset(new ParameterClient(node_, "parameter_server"));
    }

    virtual void TearDown() {
        // Called after every TEST_F(ParameterClientTest, *)
        ps_.reset();
        pc_.reset();
    }

protected:
    std::shared_ptr<Node> node_;
    std::unique_ptr<ParameterServer> ps_;
    std::unique_ptr<ParameterClient> pc_;
};

TEST_F(ParameterClientTest, set_parameter) {
    EXPECT_TRUE(pc_->SetParameter(Parameter("int", 1)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    ps_.reset();
    EXPECT_FALSE(pc_->SetParameter(Parameter("int", 1)));
}

TEST_F(ParameterClientTest, get_parameter) {
    ps_->SetParameter(Parameter("int", 1));
    Parameter parameter;
    EXPECT_TRUE(pc_->GetParameter("int", &parameter));
    EXPECT_EQ("int", parameter.Name());
    EXPECT_EQ(1, parameter.AsInt64());
    EXPECT_FALSE(pc_->GetParameter("double", &parameter));

    ps_.reset();
    EXPECT_FALSE(pc_->GetParameter("int", &parameter));
}

TEST_F(ParameterClientTest, list_parameter) {
    ps_->SetParameter(Parameter("int", 1));
    std::vector<Parameter> parameters;
    EXPECT_TRUE(pc_->ListParameters(&parameters));
    EXPECT_EQ(1, parameters.size());
    EXPECT_EQ("int", parameters[0].Name());
    EXPECT_EQ(1, parameters[0].AsInt64());

    ps_.reset();
    EXPECT_FALSE(pc_->ListParameters(&parameters));
}

TEST_F(ParameterClientTest, snapshot_version_survives_deletion_and_restart) {
    const auto get = node_->CreateClient<proto::ParamName, proto::Param>(
        FixParameterServiceName(node_->Name(), GET_PARAMETER_SERVICE_NAME));
    const auto list = node_->CreateClient<proto::NodeName, proto::Params>(
        FixParameterServiceName(node_->Name(), LIST_PARAMETERS_SERVICE_NAME));
    ASSERT_TRUE(get);
    ASSERT_TRUE(list);
    proto::ParamName key;
    key.set_value("int");
    proto::NodeName node_name;
    node_name.set_value(node_->Name());

    ps_->SetParameter(Parameter("int", 1));
    const auto first = get->SendRequest(key);
    ASSERT_TRUE(first && first->has_version());
    EXPECT_NE(first->version().writer_id(), 0u);
    EXPECT_EQ(first->int_value(), 1);

    ASSERT_TRUE(pc_->SetParameter(Parameter("int", 2)));
    const auto updated = list->SendRequest(node_name);
    ASSERT_TRUE(updated && updated->has_version());
    EXPECT_EQ(updated->version().writer_id(), first->version().writer_id());
    EXPECT_EQ(updated->version().revision(), first->version().revision() + 1);
    ASSERT_EQ(updated->param_size(), 1);
    EXPECT_EQ(updated->param(0).int_value(), 2);

    ps_->UnsetParameter("int");
    ps_->UnsetParameter("int");
    const auto missing = get->SendRequest(key);
    ASSERT_TRUE(missing && missing->has_version());
    EXPECT_TRUE(missing->name().empty());
    EXPECT_EQ(missing->version().revision(), updated->version().revision() + 1);

    ps_.reset();
    ps_ = std::make_unique<ParameterServer>(node_);
    const auto restarted = list->SendRequest(node_name);
    ASSERT_TRUE(restarted && restarted->has_version());
    EXPECT_NE(restarted->version().writer_id(), first->version().writer_id());
    EXPECT_EQ(restarted->version().revision(), 0u);
}

}  // namespace autolink
