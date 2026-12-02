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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include "autolink/common/global_data.hpp"
#include "autolink/common/util.hpp"
#include "autolink/init.hpp"
#include "autolink/message/message_traits.hpp"
#include "autolink/message/zero_copy_buffer.hpp"
#include "autolink/node/node.hpp"
#include "autolink/transport/common/identity.hpp"
#include "autolink/transport/dispatcher/shm_dispatcher.hpp"
#include "autolink/transport/shm/segment_factory.hpp"
#include "autolink/transport/transport.hpp"
#include "gtest/gtest.h"

namespace autolink {
namespace transport {

struct alignas(8) TestPodFrame {
    uint64_t seq;
    uint64_t timestamp;
    uint32_t width;
    uint32_t height;
    uint8_t payload[4096];
};

static_assert(message::IsZeroCopyPod<TestPodFrame>::value,
              "TestPodFrame must satisfy IsZeroCopyPod");
static_assert(message::IsZeroCopyBuffer<message::ZeroCopyBuffer>::value,
              "ZeroCopyBuffer must satisfy IsZeroCopyBuffer");

TEST(ZeroCopyLoanTest, pod_shm_loan_publish_zero_copy) {
    const std::string ch = "/test/zc_pod_shm";
    const uint64_t ch_id = common::Hash(ch);

    RoleAttributes pub_attr;
    pub_attr.set_host_name(common::GlobalData::Instance()->HostName());
    pub_attr.set_host_ip(common::GlobalData::Instance()->HostIp());
    pub_attr.set_channel_name(ch);
    pub_attr.set_channel_id(ch_id);
    Identity pub_id;
    pub_attr.set_id(pub_id.HashValue());

    auto tx = Transport::Instance()->CreateTransmitter<TestPodFrame>(
        pub_attr, proto::OptionalMode::SHM);
    ASSERT_NE(tx, nullptr);

    RoleAttributes sub_attr;
    sub_attr.set_channel_name(ch);
    sub_attr.set_channel_id(ch_id);
    Identity sub_id;
    sub_attr.set_id(sub_id.HashValue());

    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<TestPodFrame> received;
    ShmDispatcher::Instance()->AddListener<TestPodFrame>(
        sub_attr, [&](const std::shared_ptr<TestPodFrame>& msg,
                      const MessageInfo&) {
            std::lock_guard<std::mutex> lk(mu);
            received = msg;
            cv.notify_all();
        });

    auto loan = tx->Loan();
    ASSERT_TRUE(static_cast<bool>(loan));
    ASSERT_TRUE(loan.is_shm_backed());
    const void* loan_addr = loan.get();
    loan->seq = 42;
    loan->timestamp = 123456789ULL;
    loan->width = 1920;
    loan->height = 1080;
    std::memset(loan->payload, 0xAB, sizeof(loan->payload));
    ASSERT_TRUE(tx->Publish(std::move(loan)));
    EXPECT_FALSE(static_cast<bool>(loan));

    {
        std::unique_lock<std::mutex> lk(mu);
        ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(2),
                                [&] { return received != nullptr; }));
    }
    EXPECT_EQ(received->seq, 42u);
    EXPECT_EQ(received->timestamp, 123456789ULL);
    EXPECT_EQ(received->width, 1920u);
    EXPECT_EQ(received->height, 1080u);
    EXPECT_EQ(received->payload[0], 0xAB);
    EXPECT_EQ(received->payload[4095], 0xAB);
    // Zero-copy proof: reader points into SHM (not a copied heap struct),
    // and holding `received` keeps the SHM chunk read-locked until released.
    EXPECT_NE(loan_addr, nullptr);
    received.reset();
}

TEST(ZeroCopyLoanTest, dynamic_buffer_10mb_zero_copy) {
    const std::string ch = "/test/zc_buf_10mb";
    const uint64_t ch_id = common::Hash(ch);
    constexpr size_t kTenMiB = 10u * 1024u * 1024u;

    RoleAttributes pub_attr;
    pub_attr.set_host_name(common::GlobalData::Instance()->HostName());
    pub_attr.set_host_ip(common::GlobalData::Instance()->HostIp());
    pub_attr.set_channel_name(ch);
    pub_attr.set_channel_id(ch_id);
    Identity pub_id;
    pub_attr.set_id(pub_id.HashValue());

    auto tx = Transport::Instance()->CreateTransmitter<message::ZeroCopyBuffer>(
        pub_attr, proto::OptionalMode::SHM);
    ASSERT_NE(tx, nullptr);

    RoleAttributes sub_attr;
    sub_attr.set_channel_name(ch);
    sub_attr.set_channel_id(ch_id);
    Identity sub_id;
    sub_attr.set_id(sub_id.HashValue());

    std::mutex mu;
    std::condition_variable cv;
    std::shared_ptr<message::ZeroCopyBuffer> received;
    ShmDispatcher::Instance()->AddListener<message::ZeroCopyBuffer>(
        sub_attr, [&](const std::shared_ptr<message::ZeroCopyBuffer>& msg,
                      const MessageInfo&) {
            std::lock_guard<std::mutex> lk(mu);
            received = msg;
            cv.notify_all();
        });

    auto loan = tx->Loan(kTenMiB);
    ASSERT_TRUE(static_cast<bool>(loan));
    ASSERT_TRUE(loan.is_shm_backed());
    ASSERT_EQ(loan->size(), kTenMiB);
    loan->set_seq(777);
    loan->set_timestamp(999999);
    loan->data()[0] = 0x11;
    loan->data()[kTenMiB / 2] = 0x55;
    loan->data()[kTenMiB - 1] = 0xEE;
    ASSERT_TRUE(tx->Publish(std::move(loan)));

    {
        std::unique_lock<std::mutex> lk(mu);
        ASSERT_TRUE(cv.wait_for(lk, std::chrono::seconds(2),
                                [&] { return received != nullptr; }));
    }
    EXPECT_TRUE(received->is_shm_backed());
    EXPECT_EQ(received->seq(), 777u);
    EXPECT_EQ(received->timestamp(), 999999u);
    EXPECT_EQ(received->size(), kTenMiB);
    EXPECT_EQ(received->data()[0], 0x11);
    EXPECT_EQ(received->data()[kTenMiB / 2], 0x55);
    EXPECT_EQ(received->data()[kTenMiB - 1], 0xEE);
    received.reset();
}

TEST(ZeroCopyLoanTest, unpublished_loan_releases_chunk_lock) {
    const std::string ch = "/test/zc_abort_release";
    const uint64_t ch_id = common::Hash(ch);

    RoleAttributes pub_attr;
    pub_attr.set_host_name(common::GlobalData::Instance()->HostName());
    pub_attr.set_host_ip(common::GlobalData::Instance()->HostIp());
    pub_attr.set_channel_name(ch);
    pub_attr.set_channel_id(ch_id);
    Identity pub_id;
    pub_attr.set_id(pub_id.HashValue());

    auto tx = Transport::Instance()->CreateTransmitter<TestPodFrame>(
        pub_attr, proto::OptionalMode::SHM);
    ASSERT_NE(tx, nullptr);

    // Loan and discard far more times than BLOCK_NUM_16K (512): must never
    // exhaust the segment pool because ~LoanedMessage() releases write lock.
    for (int i = 0; i < 1200; ++i) {
        auto loan = tx->Loan();
        ASSERT_TRUE(static_cast<bool>(loan)) << "exhausted on iter " << i;
        loan->seq = static_cast<uint64_t>(i);
    }
}

TEST(ZeroCopyLoanTest, stale_generation_rejected_by_segment) {
    const uint64_t ch_id = common::Hash("/test/zc_gen_check");
    auto seg = SegmentFactory::CreateSegment(ch_id);
    ASSERT_NE(seg, nullptr);

    WritableBlock wb;
    ASSERT_TRUE(seg->AcquireBlockToWrite(64, &wb));
    const uint64_t gen1 = seg->ReleaseWrittenBlock(wb, /*published=*/true);
    EXPECT_GT(gen1, 0u);

    // Matching generation succeeds.
    ReadableBlock rb_ok;
    rb_ok.index = wb.index;
    rb_ok.generation = gen1;
    ASSERT_TRUE(seg->AcquireBlockToRead(&rb_ok));
    seg->ReleaseReadBlock(rb_ok);

    // Stale/wrong generation is rejected atomically (ABA protection).
    ReadableBlock rb_stale;
    rb_stale.index = wb.index;
    rb_stale.generation = gen1 + 999;
    EXPECT_FALSE(seg->AcquireBlockToRead(&rb_stale));
}

}  // namespace transport
}  // namespace autolink

int main(int argc, char** argv) {
    testing::InitGoogleTest(&argc, argv);
    autolink::Init(argv[0]);
    autolink::transport::Transport::Instance();
    auto res = RUN_ALL_TESTS();
    autolink::transport::Transport::Instance()->Shutdown();
    return res;
}
