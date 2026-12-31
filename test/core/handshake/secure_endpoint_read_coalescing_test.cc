//
//
// Copyright 2025 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
//

#include <grpc/event_engine/event_engine.h>
#include <grpc/event_engine/internal/memory_allocator_impl.h>
#include <grpc/event_engine/slice.h>
#include <grpc/event_engine/slice_buffer.h>
#include <grpc/grpc.h>
#include <grpc/slice.h>
#include <grpc/support/time.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "src/core/handshaker/security/secure_endpoint.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/extensions/receive_coalescing_extension.h"
#include "src/core/lib/event_engine/query_extensions.h"
#include "src/core/lib/experiments/config.h"
#include "src/core/lib/iomgr/endpoint.h"
#include "src/core/lib/iomgr/event_engine_shims/endpoint.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/tsi/fake_transport_security.h"
#include "src/core/tsi/transport_security.h"
#include "src/core/tsi/transport_security_interface.h"
#include "src/core/util/orphanable.h"
#include "test/core/test_util/mock_endpoint.h"
#include "test/core/test_util/test_config.h"
#include "test/core/test_util/test_memory_allocator.h"
#include "gtest/gtest.h"
#include "absl/functional/any_invocable.h"
#include "absl/status/status.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/notification.h"

using ::grpc_core::testing::TestMemoryAllocatorFactory;
using grpc_event_engine::experimental::EventEngine;
using grpc_event_engine::experimental::MockEndpointController;

namespace grpc_core {
namespace {

std::string Protect(tsi_frame_protector* protector,
                    std::string_view plaintext) {
  std::string result;
  const unsigned char* msg =
      reinterpret_cast<const unsigned char*>(plaintext.data());
  size_t msg_len = plaintext.size();
  while (msg_len > 0) {
    unsigned char buf[4096];
    size_t processed_msg_size = msg_len;
    size_t protected_buf_size = sizeof(buf);
    tsi_result res = tsi_frame_protector_protect(
        protector, msg, &processed_msg_size, buf, &protected_buf_size);
    EXPECT_EQ(res, TSI_OK);
    if (res != TSI_OK) break;
    result.append(reinterpret_cast<char*>(buf), protected_buf_size);
    msg += processed_msg_size;
    msg_len -= processed_msg_size;
  }
  size_t still_pending = 0;
  do {
    unsigned char buf[4096];
    size_t protected_buf_size = sizeof(buf);
    tsi_result res = tsi_frame_protector_protect_flush(
        protector, buf, &protected_buf_size, &still_pending);
    EXPECT_EQ(res, TSI_OK);
    if (res != TSI_OK) break;
    result.append(reinterpret_cast<char*>(buf), protected_buf_size);
  } while (still_pending > 0);
  return result;
}

class SecureEndpointReadCoalescingTest : public ::testing::Test {
 protected:
  void SetUp() override {
    engine_ = grpc_event_engine::experimental::GetDefaultEventEngine();
    mock_ctrl_ = MockEndpointController::Create(engine_);

    // Create protectors
    fake_protector_ = tsi_create_fake_frame_protector(nullptr);
    fake_protector_for_encryption_ = tsi_create_fake_frame_protector(nullptr);

    ChannelArgs args = ChannelArgs().SetObject(ResourceQuota::Default());

    grpc_endpoint* wrapped_mock_ep = mock_ctrl_->TakeCEndpoint();

    auto secure_ep_grpc = grpc_secure_endpoint_create(
        fake_protector_, nullptr, OrphanablePtr<grpc_endpoint>(wrapped_mock_ep),
        nullptr, 0, args);

    secure_ep_ = grpc_event_engine::experimental::
        grpc_take_wrapped_event_engine_endpoint(secure_ep_grpc.release());
    auto* ext = grpc_event_engine::experimental::QueryExtension<
        grpc_event_engine::experimental::ReceiveCoalescingExtension>(
        secure_ep_.get());
    ASSERT_NE(ext, nullptr);
    ext->EnableRpcReceiveCoalescing();
  }

  void TearDown() override {
    secure_ep_.reset();
    tsi_frame_protector_destroy(fake_protector_for_encryption_);
  }

  std::shared_ptr<EventEngine> engine_;
  std::shared_ptr<MockEndpointController> mock_ctrl_;
  tsi_frame_protector* fake_protector_;  // owned by secure_ep_
  tsi_frame_protector* fake_protector_for_encryption_;
  std::unique_ptr<EventEngine::Endpoint> secure_ep_;
};

TEST_F(SecureEndpointReadCoalescingTest, UsesMemoryAllocatorFactoryIfProvided) {
  TestMemoryAllocatorFactory test_factory;

  ChannelArgs args =
      ChannelArgs()
          .SetObject(ResourceQuota::Default())
          .Set(GRPC_ARG_EVENT_ENGINE_USE_MEMORY_ALLOCATOR_FACTORY,
               ChannelArgs::Pointer(
                   &test_factory,
                   ChannelArgTypeTraits<TestMemoryAllocatorFactory>::VTable()));

  std::shared_ptr<MockEndpointController> custom_ctrl =
      MockEndpointController::Create(engine_);

  tsi_frame_protector* test_protector =
      tsi_create_fake_frame_protector(nullptr);
  grpc_endpoint* wrapped_mock_ep = custom_ctrl->TakeCEndpoint();

  auto secure_ep_grpc = grpc_secure_endpoint_create(
      test_protector, nullptr, OrphanablePtr<grpc_endpoint>(wrapped_mock_ep),
      nullptr, 0, args);

  auto secure_ep =
      grpc_event_engine::experimental::grpc_take_wrapped_event_engine_endpoint(
          secure_ep_grpc.release());

  auto* ext = grpc_event_engine::experimental::QueryExtension<
      grpc_event_engine::experimental::ReceiveCoalescingExtension>(
      secure_ep.get());
  ASSERT_NE(ext, nullptr);
  ext->EnableRpcReceiveCoalescing();

  EXPECT_TRUE(test_factory.create_called());
  EXPECT_TRUE(
      absl::StartsWith(test_factory.last_requested_name(), "secure_endpoint-"));

  // Verify that the endpoint actually works for basic read unprotection.
  std::string pt1 = "hello world";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);

  custom_ctrl->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs read_args;
  read_args.set_read_hint_bytes(pt1.size());

  absl::Notification read_done;
  absl::Status read_status;
  bool immediate = secure_ep->Read(
      [&](absl::Status s) {
        read_status = s;
        read_done.Notify();
      },
      &read_buffer, read_args);

  if (!immediate) read_done.WaitForNotification();

  EXPECT_TRUE(read_status.ok());
  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result, pt1);

  // Read coalescing should have allocated user facing buffers using our
  // test allocator impl.
  EXPECT_NE(test_factory.last_created_impl(), nullptr);
  EXPECT_EQ(test_factory.last_created_impl()->total_bytes_reserved(),
            pt1.size());
}

TEST_F(SecureEndpointReadCoalescingTest, ReadCoalescingSatisfiesHint) {
  std::string pt1 = "hello ";
  std::string pt2 = "world";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);
  std::string ct2 = Protect(fake_protector_for_encryption_, pt2);

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));
  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct2));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(pt1.size() + pt2.size());

  absl::Notification read_done;
  absl::Status read_status;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        read_status = s;
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) {
    read_done.WaitForNotification();
  }

  EXPECT_TRUE(read_status.ok());
  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result, pt1 + pt2);
}

TEST_F(SecureEndpointReadCoalescingTest, ReadLeftoversPreserved) {
  std::string pt1 = "part1";
  std::string pt2 = "part2";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);
  std::string ct2 = Protect(fake_protector_for_encryption_, pt2);

  // Trigger both frames in transport
  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));
  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct2));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(pt1.size());

  absl::Notification read_done1;
  bool immediate1 = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done1.Notify();
      },
      &read_buffer, args);

  if (!immediate1) read_done1.WaitForNotification();

  std::string result1;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result1.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result1, pt1);
  read_buffer.Clear();

  // Read again, it should use leftovers
  args.set_read_hint_bytes(pt2.size());
  absl::Notification read_done2;
  bool immediate2 = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done2.Notify();
      },
      &read_buffer, args);

  if (!immediate2) read_done2.WaitForNotification();

  std::string result2;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result2.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result2, pt2);
}

TEST_F(SecureEndpointReadCoalescingTest, StallPrevention) {
  std::string pt1 = "frame1";
  std::string pt2 = "frame2";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);
  std::string ct2 = Protect(fake_protector_for_encryption_, pt2);

  // Send both frames together (they might be processed together if read
  // coalescing is aggressive)
  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1 + ct2));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(pt1.size());

  absl::Notification read_done1;
  bool immediate1 = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done1.Notify();
      },
      &read_buffer, args);

  if (!immediate1) read_done1.WaitForNotification();

  std::string result1;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result1.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result1, pt1);
  read_buffer.Clear();

  // Now, second read. Since ciphertext is already in the secure endpoint, it
  // shouldn't stall on the transport!
  args.set_read_hint_bytes(pt2.size());
  absl::Notification read_done2;
  bool immediate2 = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done2.Notify();
      },
      &read_buffer, args);

  if (!immediate2) read_done2.WaitForNotification();

  std::string result2;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result2.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result2, pt2);
}

TEST_F(SecureEndpointReadCoalescingTest, ReadHintSmallerThanFirstFrame) {
  std::string pt1 = "hello world";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(5);  // Smaller than first frame

  absl::Notification read_done;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }

  // We should only get the first 5 bytes because that's what the hint asked
  // for.
  EXPECT_EQ(result, "hello");
}

TEST_F(SecureEndpointReadCoalescingTest, ReadHintSpansFrames) {
  std::string pt1 = "frame1";
  std::string pt2 = "frame2";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);
  std::string ct2 = Protect(fake_protector_for_encryption_, pt2);

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));
  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct2));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(pt1.size() + 2);  // Spans into second frame

  absl::Notification read_done;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }

  // We should get the full first frame, and the first two bytes of the second
  // frame because that's what the hint asked for.
  EXPECT_EQ(result, "frame1fr");
}

TEST_F(SecureEndpointReadCoalescingTest, ReadHintZero) {
  std::string pt1 = "frame1";
  std::string pt2 = "frame2";
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);
  std::string ct2 = Protect(fake_protector_for_encryption_, pt2);

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1 + ct2));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(0);

  absl::Notification read_done;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  // If a read hint of 0 is provided, the secure endpoint disables coalescing,
  // bypassing the explicit block on a specific buffer length and behaves
  // eagerly, successfully reading and unprotecting any data available.
  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result, pt1 + pt2);
}

TEST_F(SecureEndpointReadCoalescingTest, LargeFrameExceedingStagingBuffer) {
  // 10000 bytes > 8192 staging buffer
  std::string pt1(10000, 'A');
  std::string ct1 = Protect(fake_protector_for_encryption_, pt1);

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ct1));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(pt1.size());

  absl::Notification read_done;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result, pt1);
}

TEST_F(SecureEndpointReadCoalescingTest, LargeHintManySmallFrames) {
  std::vector<std::string> pts;
  std::string combined_pt;
  std::string combined_ct;

  for (int i = 0; i < 100; ++i) {
    std::string pt = "frame" + std::to_string(i);
    pts.push_back(pt);
    combined_pt += pt;
    combined_ct += Protect(fake_protector_for_encryption_, pt);
  }

  mock_ctrl_->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(combined_ct));

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(combined_pt.size());

  absl::Notification read_done;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        EXPECT_TRUE(s.ok());
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  std::string result;
  for (size_t i = 0; i < read_buffer.Count(); ++i) {
    result.append(std::string(read_buffer.RefSlice(i).as_string_view()));
  }
  EXPECT_EQ(result, combined_pt);
}

TEST_F(SecureEndpointReadCoalescingTest, TransportReadError) {
  mock_ctrl_->NoMoreReads();

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  EventEngine::Endpoint::ReadArgs args;

  absl::Notification read_done;
  absl::Status read_status;
  bool immediate = secure_ep_->Read(
      [&](absl::Status s) {
        read_status = s;
        read_done.Notify();
      },
      &read_buffer, args);

  if (!immediate) read_done.WaitForNotification();

  // We should get some kind of error from the NoMoreReads emulation
  EXPECT_FALSE(read_status.ok());
}

// A wrapped-endpoint controller whose reads always complete inline.
class InlineReadController final
    : public grpc_event_engine::experimental::BaseMockEndpointController {
 public:
  explicit InlineReadController(std::string data) : data_(std::move(data)) {}

  bool Read(absl::AnyInvocable<void(absl::Status)> /*on_read*/,
            grpc_event_engine::experimental::SliceBuffer* buffer,
            EventEngine::Endpoint::ReadArgs /*args*/) override {
    buffer->Append(
        grpc_event_engine::experimental::Slice::FromCopiedString(data_));
    return true;
  }

  bool Write(absl::AnyInvocable<void(absl::Status)> /*on_writable*/,
             grpc_event_engine::experimental::SliceBuffer* data,
             EventEngine::Endpoint::WriteArgs /*args*/) override {
    data->Clear();
    return true;
  }

 private:
  const std::string data_;
};

// A frame header that the fake frame protector rejects.
constexpr std::string_view kInvalidFrame("\0\0\0\0", 4);

TEST_F(SecureEndpointReadCoalescingTest, LeftoverUnprotectErrorIsReported) {
  ChannelArgs args =
      ChannelArgs().SetObject(ResourceQuota::Default()).SetObject(engine_);
  std::shared_ptr<MockEndpointController> ctrl =
      MockEndpointController::Create(engine_);
  grpc_slice leftover =
      grpc_slice_from_copied_buffer(kInvalidFrame.data(), kInvalidFrame.size());
  auto secure_ep_grpc = grpc_secure_endpoint_create(
      tsi_create_fake_frame_protector(nullptr), nullptr,
      OrphanablePtr<grpc_endpoint>(ctrl->TakeCEndpoint()), &leftover, 1, args);
  grpc_slice_unref(leftover);
  auto secure_ep =
      grpc_event_engine::experimental::grpc_take_wrapped_event_engine_endpoint(
          secure_ep_grpc.release());

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  absl::Notification read_done;
  absl::Status read_status;
  bool immediate = secure_ep->Read(
      [&](absl::Status s) {
        read_status = std::move(s);
        read_done.Notify();
      },
      &read_buffer, EventEngine::Endpoint::ReadArgs());

  EXPECT_FALSE(immediate);
  read_done.WaitForNotification();
  EXPECT_FALSE(read_status.ok());
  EXPECT_EQ(read_buffer.Length(), 0u);
}

TEST_F(SecureEndpointReadCoalescingTest, InlineReadUnprotectErrorIsReported) {
  ChannelArgs args =
      ChannelArgs().SetObject(ResourceQuota::Default()).SetObject(engine_);
  auto secure_ep_grpc = grpc_secure_endpoint_create(
      tsi_create_fake_frame_protector(nullptr), nullptr,
      OrphanablePtr<grpc_endpoint>(
          grpc_event_engine::experimental::grpc_event_engine_endpoint_create(
              std::make_unique<grpc_event_engine::experimental::MockEndpoint>(
                  std::make_shared<InlineReadController>(
                      std::string(kInvalidFrame))))),
      nullptr, 0, args);
  auto secure_ep =
      grpc_event_engine::experimental::grpc_take_wrapped_event_engine_endpoint(
          secure_ep_grpc.release());

  grpc_event_engine::experimental::SliceBuffer read_buffer;
  absl::Notification read_done;
  absl::Status read_status;
  bool immediate = secure_ep->Read(
      [&](absl::Status s) {
        read_status = std::move(s);
        read_done.Notify();
      },
      &read_buffer, EventEngine::Endpoint::ReadArgs());

  EXPECT_FALSE(immediate);
  read_done.WaitForNotification();
  EXPECT_FALSE(read_status.ok());
  EXPECT_EQ(read_buffer.Length(), 0u);
}

struct DelayState {
  std::atomic<bool> called{false};
  absl::Notification entered;
  absl::Notification resume;
  int64_t delay_ms = 5;
};

struct DelayedFrameProtector {
  tsi_frame_protector base;
  tsi_frame_protector* inner;
  std::shared_ptr<DelayState>* state;
};
static_assert(std::is_standard_layout<DelayedFrameProtector>::value);

tsi_result DelayedProtect(tsi_frame_protector* self,
                          const unsigned char* unprotected_bytes,
                          size_t* unprotected_bytes_size,
                          unsigned char* protected_output_frames,
                          size_t* protected_output_frames_size) {
  auto* impl = reinterpret_cast<DelayedFrameProtector*>(self);
  return tsi_frame_protector_protect(
      impl->inner, unprotected_bytes, unprotected_bytes_size,
      protected_output_frames, protected_output_frames_size);
}

tsi_result DelayedProtectFlush(tsi_frame_protector* self,
                               unsigned char* protected_output_frames,
                               size_t* protected_output_frames_size,
                               size_t* still_pending_size) {
  auto* impl = reinterpret_cast<DelayedFrameProtector*>(self);
  return tsi_frame_protector_protect_flush(impl->inner, protected_output_frames,
                                           protected_output_frames_size,
                                           still_pending_size);
}

tsi_result DelayedUnprotect(tsi_frame_protector* self,
                            const unsigned char* protected_frames_bytes,
                            size_t* protected_frames_bytes_size,
                            unsigned char* unprotected_bytes,
                            size_t* unprotected_bytes_size) {
  auto* impl = reinterpret_cast<DelayedFrameProtector*>(self);
  if (protected_frames_bytes_size != nullptr &&
      *protected_frames_bytes_size > 0 &&
      !(*impl->state)->called.exchange(true)) {
    (*impl->state)->entered.Notify();
    (*impl->state)->resume.WaitForNotification();
    gpr_sleep_until(gpr_time_add(
        gpr_now(GPR_CLOCK_MONOTONIC),
        gpr_time_from_millis((*impl->state)->delay_ms, GPR_TIMESPAN)));
  }
  return tsi_frame_protector_unprotect(
      impl->inner, protected_frames_bytes, protected_frames_bytes_size,
      unprotected_bytes, unprotected_bytes_size);
}

void DelayedDestroy(tsi_frame_protector* self) {
  auto* impl = reinterpret_cast<DelayedFrameProtector*>(self);
  tsi_frame_protector_destroy(impl->inner);
  delete impl->state;
  delete impl;
}

const tsi_frame_protector_vtable kDelayedFrameProtectorVtable = {
    DelayedProtect,
    DelayedProtectFlush,
    DelayedUnprotect,
    DelayedDestroy,
};

tsi_frame_protector* CreateDelayedFrameProtector(
    tsi_frame_protector* inner, std::shared_ptr<DelayState> state) {
  auto* impl = new DelayedFrameProtector;
  impl->base.vtable = &kDelayedFrameProtectorVtable;
  impl->inner = inner;
  impl->state = new std::shared_ptr<DelayState>(std::move(state));
  return &impl->base;
}

TEST_F(SecureEndpointReadCoalescingTest, PartialReadCancelledOnDestroy) {
  const std::string chunk = Protect(fake_protector_for_encryption_, "hello");
  for (int i = 0; i < 10; ++i) {
    auto delay_state = std::make_shared<DelayState>();
    auto ctrl = MockEndpointController::Create(engine_);
    ChannelArgs args =
        ChannelArgs().SetObject(ResourceQuota::Default()).SetObject(engine_);
    auto secure_ep_grpc = grpc_secure_endpoint_create(
        CreateDelayedFrameProtector(tsi_create_fake_frame_protector(nullptr),
                                    delay_state),
        nullptr, OrphanablePtr<grpc_endpoint>(ctrl->TakeCEndpoint()), nullptr,
        0, args);
    auto secure_ep = grpc_event_engine::experimental::
        grpc_take_wrapped_event_engine_endpoint(secure_ep_grpc.release());
    auto* ext = grpc_event_engine::experimental::QueryExtension<
        grpc_event_engine::experimental::ReceiveCoalescingExtension>(
        secure_ep.get());
    ASSERT_NE(ext, nullptr);
    ext->EnableRpcReceiveCoalescing();

    grpc_event_engine::experimental::SliceBuffer read_buffer;
    EventEngine::Endpoint::ReadArgs read_args;
    read_args.set_read_hint_bytes(100);
    absl::Notification read_done;
    absl::Status read_status;
    bool immediate = secure_ep->Read(
        [&](absl::Status s) {
          read_status = std::move(s);
          read_done.Notify();
        },
        &read_buffer, read_args);
    ASSERT_FALSE(immediate);

    ctrl->TriggerReadEvent(
        grpc_event_engine::experimental::Slice::FromCopiedString(chunk));
    ctrl.reset();

    delay_state->entered.WaitForNotification();
    delay_state->resume.Notify();
    secure_ep.reset();

    read_done.WaitForNotification();
    EXPECT_TRUE(delay_state->called.load());
    EXPECT_FALSE(read_status.ok());
    EXPECT_EQ(read_buffer.Length(), 0u);
  }
}

TEST_F(SecureEndpointReadCoalescingTest,
       WrappedEndpointReleasedInReadCallback) {
  auto ctrl = MockEndpointController::Create(engine_);
  std::weak_ptr<MockEndpointController> weak_ctrl = ctrl;
  ChannelArgs args =
      ChannelArgs().SetObject(ResourceQuota::Default()).SetObject(engine_);
  auto secure_ep_grpc = grpc_secure_endpoint_create(
      tsi_create_fake_frame_protector(nullptr), nullptr,
      OrphanablePtr<grpc_endpoint>(ctrl->TakeCEndpoint()), nullptr, 0, args);
  auto secure_ep =
      grpc_event_engine::experimental::grpc_take_wrapped_event_engine_endpoint(
          secure_ep_grpc.release());

  const std::string plaintext = "hello";
  const std::string ciphertext =
      Protect(fake_protector_for_encryption_, plaintext);
  grpc_event_engine::experimental::SliceBuffer read_buffer;
  absl::Notification ctrl_released;
  absl::Notification read_done;
  absl::Status read_status;
  bool released_in_callback = false;
  bool immediate = secure_ep->Read(
      [&](absl::Status s) {
        ctrl_released.WaitForNotification();
        read_status = std::move(s);
        secure_ep.reset();
        released_in_callback = weak_ctrl.expired();
        read_done.Notify();
      },
      &read_buffer, EventEngine::Endpoint::ReadArgs());
  ASSERT_FALSE(immediate);

  ctrl->TriggerReadEvent(
      grpc_event_engine::experimental::Slice::FromCopiedString(ciphertext));
  ctrl.reset();
  ctrl_released.Notify();

  read_done.WaitForNotification();
  EXPECT_TRUE(read_status.ok());
  EXPECT_TRUE(released_in_callback);
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  grpc_core::ForceEnableExperiment("secure_endpoint_read_coalescing", true);
  grpc::testing::TestEnvironment env(&argc, argv);
  ::testing::InitGoogleTest(&argc, argv);
  grpc_init();
  int ret = RUN_ALL_TESTS();
  grpc_shutdown();
  return ret;
}
