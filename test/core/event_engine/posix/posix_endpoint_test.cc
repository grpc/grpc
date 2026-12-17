// Copyright 2022 gRPC Authors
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

#include "src/core/lib/event_engine/posix_engine/posix_endpoint.h"

#include <fcntl.h>
#include <grpc/event_engine/event_engine.h>
#include <grpc/grpc.h>
#include <grpc/impl/channel_arg_names.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <list>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "src/core/config/config_vars.h"
#include "src/core/handshaker/security/secure_endpoint.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/lib/event_engine/channel_args_endpoint_config.h"
#include "src/core/lib/event_engine/poller.h"
#include "src/core/lib/event_engine/posix_engine/event_poller.h"
#include "src/core/lib/event_engine/posix_engine/event_poller_posix_default.h"
#include "src/core/lib/event_engine/posix_engine/posix_engine.h"
#include "src/core/lib/event_engine/posix_engine/posix_engine_closure.h"
#include "src/core/lib/event_engine/posix_engine/tcp_socket_utils.h"
#include "src/core/lib/event_engine/tcp_socket_utils.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/iomgr/event_engine_shims/endpoint.h"
#include "src/core/lib/resource_quota/resource_quota.h"
#include "src/core/tsi/fake_transport_security.h"
#include "src/core/tsi/transport_security_grpc.h"
#include "src/core/util/dual_ref_counted.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/notification.h"
#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/wait_for_single_owner.h"
#include "test/core/event_engine/event_engine_test_utils.h"
#include "test/core/event_engine/posix/posix_engine_test_utils.h"
#include "test/core/event_engine/test_suite/posix/oracle_event_engine_posix.h"
#include "test/core/test_util/port.h"
#include "test/core/test_util/test_memory_allocator.h"
#include "gtest/gtest.h"
#include "absl/log/log.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_event_engine {
namespace experimental {

using ::grpc_core::testing::TestMemoryAllocatorFactory;

namespace {

using Endpoint = ::grpc_event_engine::experimental::EventEngine::Endpoint;
using Listener = ::grpc_event_engine::experimental::EventEngine::Listener;
using namespace std::chrono_literals;

constexpr int kMinMessageSize = 1024;
constexpr int kNumConnections = 10;
constexpr int kNumExchangedMessages = 100;
std::atomic<int> g_num_active_connections{0};

struct Connection {
  std::unique_ptr<EventEngine::Endpoint> client_endpoint;
  std::unique_ptr<EventEngine::Endpoint> server_endpoint;
};

std::list<Connection> CreateConnectedEndpoints(
    PosixEventPoller& poller, bool is_zero_copy_enabled, int num_connections,
    std::shared_ptr<EventEngine> posix_ee,
    std::shared_ptr<EventEngine> oracle_ee) {
  std::list<Connection> connections;
  auto memory_quota = std::make_unique<grpc_core::MemoryQuota>(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>("bar"));
  std::string target_addr = absl::StrCat(
      "ipv6:[::1]:", std::to_string(grpc_pick_unused_port_or_die()));
  auto resolved_addr = URIToResolvedAddress(target_addr);
  GRPC_CHECK_OK(resolved_addr);
  std::unique_ptr<EventEngine::Endpoint> server_endpoint;
  grpc_core::Notification* server_signal = new grpc_core::Notification();

  Listener::AcceptCallback accept_cb =
      [&server_endpoint, &server_signal](
          std::unique_ptr<Endpoint> ep,
          grpc_core::MemoryAllocator /*memory_allocator*/) {
        server_endpoint = std::move(ep);
        server_signal->Notify();
      };
  grpc_core::ChannelArgs args;
  auto quota = grpc_core::ResourceQuota::Default();
  args = args.Set(GRPC_ARG_RESOURCE_QUOTA, quota);
  if (is_zero_copy_enabled) {
    args = args.Set(GRPC_ARG_TCP_TX_ZEROCOPY_ENABLED, 1);
    args = args.Set(GRPC_ARG_TCP_TX_ZEROCOPY_SEND_BYTES_THRESHOLD,
                    kMinMessageSize);
  }
  ChannelArgsEndpointConfig config(args);
  auto listener = oracle_ee->CreateListener(
      std::move(accept_cb),
      [](absl::Status status) { ASSERT_TRUE(status.ok()); }, config,
      std::make_unique<grpc_core::MemoryQuota>(
          grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
              "bar")));
  GRPC_CHECK_OK(listener);

  EXPECT_TRUE((*listener)->Bind(*resolved_addr).ok());
  EXPECT_TRUE((*listener)->Start().ok());

  // Create client socket and connect to the target address.
  for (int i = 0; i < num_connections; ++i) {
    int client_fd = ConnectToServerOrDie(*resolved_addr);
    EventHandle* handle =
        poller.CreateHandle(poller.posix_interface().Adopt(client_fd), "test",
                            poller.CanTrackErrors());
    EXPECT_NE(handle, nullptr);
    server_signal->WaitForNotification();
    EXPECT_NE(server_endpoint, nullptr);
    ++g_num_active_connections;
    PosixTcpOptions options = TcpOptionsFromEndpointConfig(config);
    connections.push_back(Connection{
        CreatePosixEndpoint(
            handle,
            PosixEngineClosure::TestOnlyToClosure(
                [&poller](absl::Status /*status*/) {
                  if (--g_num_active_connections == 0) {
                    poller.Kick();
                  }
                }),
            posix_ee,
            options.resource_quota->memory_quota()->CreateMemoryAllocator(
                "test"),
            options),
        std::move(server_endpoint)});
    delete server_signal;
    server_signal = new grpc_core::Notification();
  }
  delete server_signal;
  return connections;
}

}  // namespace

std::string TestScenarioName(const ::testing::TestParamInfo<bool>& info) {
  return absl::StrCat("is_zero_copy_enabled_", info.param);
}

// A helper class to drive the polling of Fds. It repeatedly calls the Work(..)
// method on the poller to get pet pending events, then schedules another
// parallel Work(..) instantiation and processes these pending events. This
// continues until all Fds have orphaned themselves.
class Worker : public grpc_core::DualRefCounted<Worker> {
 public:
  Worker(std::shared_ptr<EventEngine> engine, PosixEventPoller* poller)
      : engine_(std::move(engine)), poller_(poller) {
    WeakRef().release();
  }
  void Orphaned() override { signal.Notify(); }
  void Start() {
    // Start executing Work(..).
    engine_->Run([this]() { Work(); });
  }

  void Wait() {
    signal.WaitForNotification();
    WeakUnref();
  }

 private:
  void Work() {
    auto result = poller_->Work(24h, [this]() {
      // Schedule next work instantiation immediately and take a Ref for
      // the next instantiation.
      Ref().release();
      engine_->Run([this]() { Work(); });
    });
    ASSERT_TRUE(result == Poller::WorkResult::kOk ||
                result == Poller::WorkResult::kKicked);
    // Corresponds to the Ref taken for the current instantiation. If the
    // result was Poller::WorkResult::kKicked, then the next work instantiation
    // would not have been scheduled and the poll_again callback would have
    // been deleted.
    Unref();
  }
  std::shared_ptr<EventEngine> engine_;
  // The poller is not owned by the Worker. Rather it is owned by the test
  // which creates the worker instance.
  PosixEventPoller* poller_;
  grpc_core::Notification signal;
};

class PosixEndpointTestBase {
 public:
  void SetUp() {
    oracle_ee_ = std::make_shared<PosixOracleEventEngine>();
    thread_pool_ =
        std::make_shared<grpc_event_engine::experimental::TestThreadPool>(
            posix_ee_.get());
    EXPECT_NE(thread_pool_, nullptr);
    poller_ = MakeDefaultPoller(thread_pool_);
    posix_ee_ = PosixEventEngine::MakeTestOnlyPosixEventEngine(poller_);
    EXPECT_NE(posix_ee_, nullptr);
    thread_pool_->ChangeCurrentEventEngine(posix_ee_.get());
    if (poller_ != nullptr) {
      LOG(INFO) << "Using poller: " << poller_->Name();
    }
  }

  void TearDown() {
    grpc_core::WaitForSingleOwner(std::move(posix_ee_));
    grpc_core::WaitForSingleOwner(std::move(oracle_ee_));
  }

  TestThreadPool* thread_pool() const { return thread_pool_.get(); }

  std::shared_ptr<EventEngine> GetPosixEE() { return posix_ee_; }

  std::shared_ptr<EventEngine> GetOracleEE() { return oracle_ee_; }

  PosixEventPoller* PosixPoller() { return poller_.get(); }

 private:
  std::shared_ptr<PosixEventPoller> poller_;
  std::shared_ptr<TestThreadPool> thread_pool_;
  std::shared_ptr<EventEngine> posix_ee_;
  std::shared_ptr<EventEngine> oracle_ee_;
};

class PosixEndpointTest : public PosixEndpointTestBase,
                          public ::testing::TestWithParam<bool> {
  void SetUp() override { PosixEndpointTestBase::SetUp(); }
  void TearDown() override { PosixEndpointTestBase::TearDown(); }
};

TEST_P(PosixEndpointTest, ConnectExchangeBidiDataTransferTest) {
  if (PosixPoller() == nullptr) {
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  {
    auto connections = CreateConnectedEndpoints(*PosixPoller(), GetParam(), 1,
                                                GetPosixEE(), GetOracleEE());
    auto it = connections.begin();
    auto client_endpoint = std::move((*it).client_endpoint);
    auto server_endpoint = std::move((*it).server_endpoint);
    EXPECT_NE(client_endpoint, nullptr);
    EXPECT_NE(server_endpoint, nullptr);
    connections.erase(it);

    // Alternate message exchanges between client -- server and server --
    // client.
    for (int i = 0; i < kNumExchangedMessages; i++) {
      // Send from client to server and verify data read at the server.
      ASSERT_TRUE(SendValidatePayload(GetNextSendMessage(),
                                      client_endpoint.get(),
                                      server_endpoint.get())
                      .ok());
      // Send from server to client and verify data read at the client.
      ASSERT_TRUE(SendValidatePayload(GetNextSendMessage(),
                                      server_endpoint.get(),
                                      client_endpoint.get())
                      .ok());
    }
  }
  worker->Wait();
}
// TODO(ayerbea): Rcv lowat

// Create  N connections and exchange and verify random number of messages over
// each connection in parallel.
TEST_P(PosixEndpointTest, MultipleIPv6ConnectionsToOneOracleListenerTest) {
  if (PosixPoller() == nullptr) {
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  auto connections = CreateConnectedEndpoints(
      *PosixPoller(), GetParam(), kNumConnections, GetPosixEE(), GetOracleEE());
  std::vector<std::thread> threads;
  // Create one thread for each connection. For each connection, create
  // 2 more worker threads: to exchange and verify bi-directional data transfer.
  threads.reserve(kNumConnections);
  for (int i = 0; i < kNumConnections; i++) {
    // For each connection, simulate a parallel bi-directional data transfer.
    // All bi-directional transfers are run in parallel across all connections.
    auto it = connections.begin();
    auto client_endpoint = std::move((*it).client_endpoint);
    auto server_endpoint = std::move((*it).server_endpoint);
    EXPECT_NE(client_endpoint, nullptr);
    EXPECT_NE(server_endpoint, nullptr);
    connections.erase(it);
    threads.emplace_back([client_endpoint = std::move(client_endpoint),
                          server_endpoint = std::move(server_endpoint)]() {
      std::vector<std::thread> workers;
      workers.reserve(2);
      auto worker = [client_endpoint = client_endpoint.get(),
                     server_endpoint =
                         server_endpoint.get()](bool client_to_server) {
        for (int i = 0; i < kNumExchangedMessages; i++) {
          // If client_to_server is true, send from client to server and
          // verify data read at the server. Otherwise send data from server
          // to client and verify data read at client.
          if (client_to_server) {
            EXPECT_TRUE(SendValidatePayload(GetNextSendMessage(),
                                            client_endpoint, server_endpoint)
                            .ok());
          } else {
            EXPECT_TRUE(SendValidatePayload(GetNextSendMessage(),
                                            server_endpoint, client_endpoint)
                            .ok());
          }
        }
      };
      // worker[0] simulates a flow from client to server endpoint
      workers.emplace_back([&worker]() { worker(true); });
      // worker[1] simulates a flow from server to client endpoint
      workers.emplace_back([&worker]() { worker(false); });
      workers[0].join();
      workers[1].join();
    });
  }
  for (auto& t : threads) {
    t.join();
  }
  worker->Wait();
}

TEST_P(PosixEndpointTest, LargeReadHintTest) {
  if (PosixPoller() == nullptr) {
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  {
    auto connections = CreateConnectedEndpoints(*PosixPoller(), GetParam(), 1,
                                                GetPosixEE(), GetOracleEE());
    auto it = connections.begin();
    auto client_endpoint = std::move((*it).client_endpoint);
    auto server_endpoint = std::move((*it).server_endpoint);
    EXPECT_NE(client_endpoint, nullptr);
    EXPECT_NE(server_endpoint, nullptr);
    connections.erase(it);

    // 10MB message is larger than 64 * 64KB = 4MB, so it has count >
    // MAX_READ_IOVEC. If tcp_frame_size_tuning is enabled, we pass a large read
    // hint.
    std::string large_msg(10 * 1024 * 1024, 'a');
    ASSERT_TRUE(SendValidatePayload(large_msg, client_endpoint.get(),
                                    server_endpoint.get(), large_msg.size())
                    .ok());
  }
  worker->Wait();
}

// Test with zero copy enabled and disabled.
INSTANTIATE_TEST_SUITE_P(PosixEndpoint, PosixEndpointTest,
                         ::testing::ValuesIn({false, true}), &TestScenarioName);

struct PosixSecureEndpointTestParams {
  bool has_leftover_bytes;
  bool use_zero_copy_protector;
};

class PosixSecureEndpointTest
    : public PosixEndpointTestBase,
      public ::testing::TestWithParam<PosixSecureEndpointTestParams> {
 public:
  void SetUp() override {
    PosixEndpointTestBase::SetUp();
    if (GetParam().has_leftover_bytes) {
      grpc_slice leftover_slice =
          grpc_slice_from_copied_string(leftover_data_str_.c_str());
      leftover_data_.Append(
          grpc_core::Slice(grpc_core::CSliceRef(leftover_slice)));
    }
    client_zero_copy_protector_ =
        tsi_create_fake_zero_copy_grpc_protector(nullptr);
    server_zero_copy_protector_ =
        tsi_create_fake_zero_copy_grpc_protector(nullptr);
    client_protector_ = tsi_create_fake_frame_protector(nullptr);
    server_protector_ = tsi_create_fake_frame_protector(nullptr);
  }

  void TearDown() override {
    // Destroy any pre-allocated protectors that were not transferred to a
    // secure endpoint via CreateSecureEndpoint().
    if (client_protector_ != nullptr) {
      tsi_frame_protector_destroy(client_protector_);
    }
    if (server_protector_ != nullptr) {
      tsi_frame_protector_destroy(server_protector_);
    }
    if (client_zero_copy_protector_ != nullptr) {
      tsi_zero_copy_grpc_protector_destroy(client_zero_copy_protector_);
    }
    if (server_zero_copy_protector_ != nullptr) {
      tsi_zero_copy_grpc_protector_destroy(server_zero_copy_protector_);
    }
    grpc_slice_unref(encrypted_leftover_data_);
    if (test_skipped_) {
      // Manually clear slices in leftover data.
      // TODO(aananthv): Why do we need to do this?
      for (int i = 0; i < leftover_data_.Count(); i++) {
        grpc_slice_unref(leftover_data_.c_slice_at(i));
      }
    }
    leftover_data_.Clear();
    PosixEndpointTestBase::TearDown();
  }

  grpc_core::OrphanablePtr<grpc_endpoint> CreateSecureEndpoint(
      std::unique_ptr<EventEngine::Endpoint> endpoint, bool leftover,
      bool use_zero_copy_protector, bool is_client,
      grpc_core::ChannelArgs args) {
    if (leftover) {
      // SetUp() only populates leftover_data_ once, and EncryptLeftoverBytes()
      // unrefs each slice in leftover_data_ and overwrites
      // encrypted_leftover_data_. When CreateSecureEndpoint() is called across
      // multiple connections in a single test, repopulate leftover_data_,
      // ensure a server_protector_ is available to encrypt it, and unref any
      // previous encrypted_leftover_data_ slice before encrypting again.
      if (leftover_data_.Count() == 0) {
        grpc_slice leftover_slice =
            grpc_slice_from_copied_string(leftover_data_str_.c_str());
        leftover_data_.Append(
            grpc_core::Slice(grpc_core::CSliceRef(leftover_slice)));
      }
      if (server_protector_ == nullptr) {
        server_protector_ = tsi_create_fake_frame_protector(nullptr);
      }
      grpc_slice_unref(encrypted_leftover_data_);
      EncryptLeftoverBytes(&leftover_data_, server_protector_,
                           &encrypted_leftover_data_);
      leftover_data_.Clear();
    }
    // grpc_secure_endpoint_create() takes ownership of the protector passed to
    // it and destroys it when the secure endpoint is destroyed. Transfer
    // ownership of the pre-allocated member protector via std::exchange(...,
    // nullptr), and lazily allocate a fresh protector if this helper is called
    // for additional connections in the same test.
    tsi_frame_protector* protector = nullptr;
    tsi_zero_copy_grpc_protector* zero_copy_protector = nullptr;
    if (use_zero_copy_protector) {
      zero_copy_protector = std::exchange(
          is_client ? client_zero_copy_protector_ : server_zero_copy_protector_,
          nullptr);
      if (zero_copy_protector == nullptr) {
        zero_copy_protector = tsi_create_fake_zero_copy_grpc_protector(nullptr);
      }
    } else {
      protector = std::exchange(
          is_client ? client_protector_ : server_protector_, nullptr);
      if (protector == nullptr) {
        protector = tsi_create_fake_frame_protector(nullptr);
      }
    }
    // Preserve any custom GRPC_ARG_RESOURCE_QUOTA supplied by the caller (e.g.
    // to trigger memory reclamation in WriteReclaimerAndConcurrentShutdown) and
    // only fall back to the default ResourceQuota when none was provided.
    if (!args.Contains(GRPC_ARG_RESOURCE_QUOTA)) {
      auto quota = grpc_core::ResourceQuota::Default();
      args = args.Set(GRPC_ARG_RESOURCE_QUOTA, quota);
    }
    return grpc_secure_endpoint_create(
        protector, zero_copy_protector,
        grpc_core::OrphanablePtr<grpc_endpoint>(
            grpc_event_engine_endpoint_create(std::move(endpoint))),
        (leftover) ? &encrypted_leftover_data_ : nullptr, (leftover) ? 1 : 0,
        args);
  }

  std::string GetLeftoverDataStr() { return leftover_data_str_; }

 protected:
  void EncryptLeftoverBytes(grpc_core::SliceBuffer* leftover_data,
                            tsi_frame_protector* protector,
                            grpc_slice* encrypted_leftover_data) {
    tsi_result result;
    size_t still_pending_size;
    size_t total_buffer_size = 8192;
    size_t buffer_size = total_buffer_size;
    uint8_t* encrypted_buffer = static_cast<uint8_t*>(gpr_malloc(buffer_size));
    uint8_t* cur = encrypted_buffer;
    for (unsigned i = 0; i < leftover_data->Count(); i++) {
      grpc_slice unencrypted = leftover_data->c_slice_at(i);
      uint8_t* message_bytes = GRPC_SLICE_START_PTR(unencrypted);
      size_t message_size = GRPC_SLICE_LENGTH(unencrypted);
      while (message_size > 0) {
        size_t protected_buffer_size_to_send = buffer_size;
        size_t processed_message_size = message_size;
        result = tsi_frame_protector_protect(protector, message_bytes,
                                             &processed_message_size, cur,
                                             &protected_buffer_size_to_send);
        EXPECT_EQ(result, TSI_OK);
        message_bytes += processed_message_size;
        message_size -= processed_message_size;
        cur += protected_buffer_size_to_send;
        EXPECT_GE(buffer_size, protected_buffer_size_to_send);
        buffer_size -= protected_buffer_size_to_send;
      }
      grpc_slice_unref(unencrypted);
    }
    do {
      size_t protected_buffer_size_to_send = buffer_size;
      result = tsi_frame_protector_protect_flush(
          protector, cur, &protected_buffer_size_to_send, &still_pending_size);
      EXPECT_EQ(result, TSI_OK);
      cur += protected_buffer_size_to_send;
      EXPECT_GE(buffer_size, protected_buffer_size_to_send);
      buffer_size -= protected_buffer_size_to_send;
    } while (still_pending_size > 0);
    *encrypted_leftover_data = grpc_slice_from_copied_buffer(
        reinterpret_cast<const char*>(encrypted_buffer),
        total_buffer_size - buffer_size);
    gpr_free(encrypted_buffer);
  }

  tsi_frame_protector* client_protector_ = nullptr;
  tsi_zero_copy_grpc_protector* client_zero_copy_protector_ = nullptr;
  tsi_frame_protector* server_protector_ = nullptr;
  tsi_zero_copy_grpc_protector* server_zero_copy_protector_ = nullptr;
  grpc_core::SliceBuffer leftover_data_;
  grpc_slice encrypted_leftover_data_ = grpc_empty_slice();
  std::string leftover_data_str_ = "hello world 12345678900987654321";
  bool test_skipped_ = false;
};

TEST_P(PosixSecureEndpointTest, ConnectExchangeBidiDataTransferTest) {
  if (PosixPoller() == nullptr) {
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  {
    auto connections = CreateConnectedEndpoints(*PosixPoller(), true, 1,
                                                GetPosixEE(), GetOracleEE());
    auto it = connections.begin();
    auto client_endpoint = std::move((*it).client_endpoint);
    auto server_endpoint = std::move((*it).server_endpoint);
    EXPECT_NE(client_endpoint, nullptr);
    EXPECT_NE(server_endpoint, nullptr);
    grpc_core::ChannelArgs args;
    auto client_secure_endpoint = CreateSecureEndpoint(
        std::move(client_endpoint),
        /*leftover=*/GetParam().has_leftover_bytes,
        /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
        /*is_client=*/true, args);
    grpc_core::ChannelArgs server_args;
    auto server_secure_endpoint = CreateSecureEndpoint(
        std::move(server_endpoint), /*leftover=*/false,
        /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
        /*is_client=*/false, server_args);
    connections.erase(it);

    if (GetParam().has_leftover_bytes) {
      grpc_core::Notification read_done;
      SliceBuffer read_buffer;
      if (grpc_get_wrapped_event_engine_endpoint(client_secure_endpoint.get())
              ->Read(
                  [&](absl::Status status) {
                    CHECK_OK(status) << "Failed to read leftover data from "
                                        "client secure endpoint";
                    read_done.Notify();
                  },
                  &read_buffer, {})) {
        read_done.Notify();
      }
      read_done.WaitForNotification();
      EXPECT_EQ(read_buffer.Count(), 1);
      EXPECT_EQ(read_buffer.TakeFirst().as_string_view(), GetLeftoverDataStr());
    }

    // Alternate message exchanges between client -- server and server --
    // client. If we are not using the zero copy protector, we need to make sure
    // to include the secure frame header size in the number of bytes we expect
    // to read from the endpoint. For the fake frame protector, the header is 4
    // bytes.
    std::string client_msg;
    std::string server_msg;
    for (int i = 0; i < kNumExchangedMessages; i++) {
      // Send from client to server and verify data read at the server.
      client_msg = GetNextSendMessage();
      ASSERT_TRUE(
          SendValidatePayload(
              client_msg,
              grpc_get_wrapped_event_engine_endpoint(
                  client_secure_endpoint.get()),
              grpc_get_wrapped_event_engine_endpoint(
                  server_secure_endpoint.get()),
              /*read_hint_bytes=*/
              (GetParam().use_zero_copy_protector ? -1 : client_msg.size()))
              .ok());
      // Send from server to client and verify data read at the client.
      server_msg = GetNextSendMessage();
      ASSERT_TRUE(
          SendValidatePayload(
              server_msg,
              grpc_get_wrapped_event_engine_endpoint(
                  server_secure_endpoint.get()),
              grpc_get_wrapped_event_engine_endpoint(
                  client_secure_endpoint.get()),
              /*read_hint_bytes=*/
              (GetParam().use_zero_copy_protector ? -1 : server_msg.size()))
              .ok());
    }
  }
  worker->Wait();
}

TEST_P(PosixSecureEndpointTest, UsesMemoryAllocatorFactoryIfProvided) {
  if (grpc_core::IsPipelinedReadSecureEndpointEnabled()) {
    // TODO(alishananda): Implement this for pipelined read secure endpoint.
    test_skipped_ = true;
    return;
  }
  if (PosixPoller() == nullptr) {
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  {
    auto connections = CreateConnectedEndpoints(*PosixPoller(), true, 1,
                                                GetPosixEE(), GetOracleEE());
    auto it = connections.begin();
    auto client_endpoint = std::move((*it).client_endpoint);
    auto server_endpoint = std::move((*it).server_endpoint);
    EXPECT_NE(client_endpoint, nullptr);
    EXPECT_NE(server_endpoint, nullptr);

    TestMemoryAllocatorFactory test_factory;
    grpc_core::ChannelArgs args = grpc_core::ChannelArgs().Set(
        GRPC_ARG_EVENT_ENGINE_USE_MEMORY_ALLOCATOR_FACTORY,
        grpc_core::ChannelArgs::Pointer(
            &test_factory, grpc_core::ChannelArgTypeTraits<
                               TestMemoryAllocatorFactory>::VTable()));

    auto client_secure_endpoint_grpc = CreateSecureEndpoint(
        std::move(client_endpoint), /*leftover=*/GetParam().has_leftover_bytes,
        /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
        /*is_client=*/true, args);
    auto client_secure_endpoint = grpc_get_wrapped_event_engine_endpoint(
        client_secure_endpoint_grpc.get());

    EXPECT_TRUE(test_factory.create_called());
    EXPECT_TRUE(absl::StartsWith(test_factory.last_requested_name(),
                                 "secure_endpoint-"));

    grpc_core::ChannelArgs server_args = args;
    auto server_secure_endpoint_grpc = CreateSecureEndpoint(
        std::move(server_endpoint), /*leftover=*/false,
        /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
        /*is_client=*/false, server_args);
    auto server_secure_endpoint = grpc_get_wrapped_event_engine_endpoint(
        server_secure_endpoint_grpc.get());

    if (GetParam().has_leftover_bytes) {
      grpc_core::Notification read_done;
      SliceBuffer read_buffer;
      if (client_secure_endpoint->Read(
              [&](absl::Status status) {
                CHECK_OK(status) << "Failed to read leftover data from "
                                    "client secure endpoint";
                read_done.Notify();
              },
              &read_buffer, {})) {
        read_done.Notify();
      }
      read_done.WaitForNotification();
      EXPECT_EQ(read_buffer.Count(), 1);
      EXPECT_EQ(read_buffer.TakeFirst().as_string_view(), GetLeftoverDataStr());
    }

    // Exchange one message to trigger read coalescing buffer allocation.
    std::string server_msg = "hello world";
    ASSERT_TRUE(
        SendValidatePayload(
            server_msg, server_secure_endpoint, client_secure_endpoint,
            /*read_hint_bytes=*/
            (GetParam().use_zero_copy_protector ? -1 : server_msg.size()))
            .ok());
    EXPECT_NE(test_factory.last_created_impl(), nullptr);

    if (GetParam().use_zero_copy_protector) {
      // Memory allocator is not currently used for zero copy protector.
      EXPECT_EQ(test_factory.last_created_impl()->total_bytes_reserved(), 0);
    } else {
      size_t expected_bytes_reserved = server_msg.size();
      if (GetParam().has_leftover_bytes) {
        expected_bytes_reserved += GetLeftoverDataStr().size();
      }
      EXPECT_GE(test_factory.last_created_impl()->total_bytes_reserved(),
                expected_bytes_reserved);
    }
  }
  worker->Wait();
}

TEST_P(PosixSecureEndpointTest, WriteReclaimerAndConcurrentShutdown) {
  if (PosixPoller() == nullptr) {
    test_skipped_ = true;
    return;
  }
  Worker* worker = new Worker(GetPosixEE(), PosixPoller());
  worker->Start();
  {
    // Payload > STAGING_BUFFER_SIZE (8192) to trigger FlushWriteStagingBuffer()
    // and MaybePostReclaimer().
    const std::string large_msg(16384, 'x');
    // This test is intended to verify that benign memory reclamation can
    // execute concurrently with SecureEndpoint::Shutdown(). It creates multiple
    // connections to the server and sends a single message on each connection.
    // Each connection will trigger a resource quota reclamation attempt when
    // the connection is closed. The test must pass reliably across many runs to
    // verify that there are no race conditions.
    auto connections = CreateConnectedEndpoints(
        *PosixPoller(), true, kNumConnections, GetPosixEE(), GetOracleEE());
    for (auto& conn : connections) {
      auto client_endpoint = std::move(conn.client_endpoint);
      auto server_endpoint = std::move(conn.server_endpoint);
      EXPECT_NE(client_endpoint, nullptr);
      EXPECT_NE(server_endpoint, nullptr);

      auto resource_quota = grpc_core::MakeRefCounted<grpc_core::ResourceQuota>(
          "reclaimer_test_quota");
      resource_quota->memory_quota()->SetSize(1024 * 1024);
      grpc_core::ChannelArgs args = grpc_core::ChannelArgs()
                                        .SetObject(resource_quota)
                                        .SetObject(GetPosixEE());

      auto client_secure_endpoint_grpc = CreateSecureEndpoint(
          std::move(client_endpoint),
          /*leftover=*/GetParam().has_leftover_bytes,
          /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
          /*is_client=*/true, args);
      auto client_secure_endpoint = grpc_get_wrapped_event_engine_endpoint(
          client_secure_endpoint_grpc.get());

      grpc_core::ChannelArgs server_args;
      auto server_secure_endpoint_grpc = CreateSecureEndpoint(
          std::move(server_endpoint), /*leftover=*/false,
          /*use_zero_copy_protector=*/GetParam().use_zero_copy_protector,
          /*is_client=*/false, server_args);
      auto server_secure_endpoint = grpc_get_wrapped_event_engine_endpoint(
          server_secure_endpoint_grpc.get());

      if (GetParam().has_leftover_bytes) {
        grpc_core::Notification read_done;
        SliceBuffer read_buffer;
        if (client_secure_endpoint->Read(
                [&](absl::Status status) {
                  CHECK_OK(status) << "Failed to read leftover data from "
                                      "client secure endpoint";
                  read_done.Notify();
                },
                &read_buffer, {})) {
          read_done.Notify();
        }
        read_done.WaitForNotification();
        EXPECT_EQ(read_buffer.Count(), 1);
        EXPECT_EQ(read_buffer.TakeFirst().as_string_view(),
                  GetLeftoverDataStr());
      }

      ASSERT_TRUE(
          SendValidatePayload(
              large_msg, client_secure_endpoint, server_secure_endpoint,
              /*read_hint_bytes=*/
              (GetParam().use_zero_copy_protector ? -1 : large_msg.size()))
              .ok());

      // Trigger benign memory reclamation while shutting down and destroying
      // the endpoint.
      grpc_core::Notification ready;
      grpc_core::Notification reclaim_triggered;
      GetPosixEE()->Run([resource_quota, &ready, &reclaim_triggered]() {
        ready.Notify();
        resource_quota->memory_quota()->SetSize(0);
        reclaim_triggered.Notify();
      });
      ready.WaitForNotification();
      // Endpoint reset calls Shutdown and races with the resource quota
      // reclamation loop because the resource quota size has been set to zero.
      client_secure_endpoint_grpc.reset();
      reclaim_triggered.WaitForNotification();
    }
  }
  worker->Wait();
}

std::string SecureEndpointTestScenarioName(
    const ::testing::TestParamInfo<PosixSecureEndpointTestParams>& info) {
  return absl::StrCat("_has_leftover_bytes_", info.param.has_leftover_bytes,
                      "_use_zero_copy_protector_",
                      info.param.use_zero_copy_protector);
}

// Test with zero copy enabled and disabled, and using secure endpoints.
INSTANTIATE_TEST_SUITE_P(
    PosixSecureEndpoint, PosixSecureEndpointTest,
    ::testing::ValuesIn(
        {PosixSecureEndpointTestParams{.has_leftover_bytes = false,
                                       .use_zero_copy_protector = false},
         PosixSecureEndpointTestParams{.has_leftover_bytes = false,
                                       .use_zero_copy_protector = true},
         PosixSecureEndpointTestParams{.has_leftover_bytes = true,
                                       .use_zero_copy_protector = false},
         PosixSecureEndpointTestParams{.has_leftover_bytes = true,
                                       .use_zero_copy_protector = true}}),
    &SecureEndpointTestScenarioName);

namespace {
constexpr int kRcvLowatThreshold = 16 * 1024;
constexpr int kMinRcvLowatTarget = 32 * 1024;

void MakeNonBlocking(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(fcntl(fd, F_SETFL, flags | O_NONBLOCK), 0);
}

void CreateTcpSocketPair(int fds[2]) {
  int listener_fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(listener_fd, 0);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;  // Choose ephemeral port

  ASSERT_EQ(bind(listener_fd, (struct sockaddr*)&addr, sizeof(addr)), 0);
  socklen_t addrlen = sizeof(addr);
  ASSERT_EQ(getsockname(listener_fd, (struct sockaddr*)&addr, &addrlen), 0);
  ASSERT_EQ(listen(listener_fd, 1), 0);

  int client_fd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(client_fd, 0);
  MakeNonBlocking(client_fd);

  int ret = connect(client_fd, (struct sockaddr*)&addr, sizeof(addr));
  if (ret < 0) {
    ASSERT_EQ(errno, EINPROGRESS);
  }

  int server_fd = accept(listener_fd, nullptr, nullptr);
  ASSERT_GE(server_fd, 0);
  MakeNonBlocking(server_fd);

  int one = 1;
  ASSERT_EQ(setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)),
            0);
  ASSERT_EQ(setsockopt(server_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)),
            0);

  close(listener_fd);

  fds[0] = client_fd;
  fds[1] = server_fd;
}

class FakePosixEventPoller : public PosixEventPoller {
 public:
  explicit FakePosixEventPoller(bool track_errors)
      : track_errors_(track_errors) {}

  EventHandle* CreateHandle(FileDescriptor /*fd*/, absl::string_view /*name*/,
                            bool /*track_err*/) override {
    return nullptr;
  }

  bool CanTrackErrors() const override { return track_errors_; }
  std::string Name() override { return "fake_poller"; }

#ifdef GRPC_ENABLE_FORK_SUPPORT
  void HandleForkInChild() override {}
#endif

  void ResetKickState() override {}

  WorkResult Work(EventEngine::Duration /*timeout*/,
                  absl::FunctionRef<void()> /*kick_callback*/) override {
    return WorkResult::kOk;
  }

  void Kick() override {}

 private:
  bool track_errors_;
};

class FakeEventHandle : public EventHandle {
 public:
  FakeEventHandle(int fd, PosixEventPoller* poller)
      : fd_(fd), poller_(poller), on_read_(nullptr), on_error_(nullptr) {}

  FileDescriptor WrappedFd() override { return FileDescriptor(fd_, 0); }

  void OrphanHandle(PosixEngineClosure* on_done, FileDescriptor* release_fd,
                    absl::string_view /*reason*/) override {
    if (release_fd != nullptr) {
      *release_fd = FileDescriptor(fd_, 0);
    }
    if (on_done != nullptr) {
      on_done->Run();
    }
  }

  void ShutdownHandle(absl::Status why) override {
    if (on_read_ != nullptr) {
      on_read_->SetStatus(why);
      PosixEngineClosure* cb = on_read_;
      on_read_ = nullptr;
      cb->Run();
    }
  }
  void NotifyOnRead(PosixEngineClosure* on_read) override {
    on_read_ = on_read;
  }
  void NotifyOnWrite(PosixEngineClosure* /*on_write*/) override {}

  void NotifyOnError(PosixEngineClosure* on_error) override {
    on_error_ = on_error;
  }

  void SetReadable() override {}
  void SetWritable() override {}

  void SetHasError() override {
    if (on_error_ != nullptr) {
      on_error_->SetStatus(absl::CancelledError("shutdown"));
      on_error_->Run();
      on_error_ = nullptr;
    }
  }

  bool IsHandleShutdown() override { return false; }
  PosixEventPoller* Poller() override { return poller_; }

  void TriggerRead() {
    if (on_read_ != nullptr) {
      PosixEngineClosure* cb = on_read_;
      on_read_ = nullptr;
      cb->Run();
    }
  }

 private:
  int fd_;
  PosixEventPoller* poller_;
  PosixEngineClosure* on_read_;
  PosixEngineClosure* on_error_;
};

}  // namespace

TEST(PosixEndpointTest, RcvLowatTuningTest) {
  ASSERT_TRUE(grpc_core::IsTcpRcvLowatEnabled());

  int fds[2];
  CreateTcpSocketPair(fds);
  int client_fd = fds[0];
  int server_fd = fds[1];

  FakePosixEventPoller poller(/*track_errors=*/false);
  FakeEventHandle handle(client_fd, &poller);

  PosixTcpOptions options;
  options.resource_quota = grpc_core::ResourceQuota::Default();

  auto memory_quota = grpc_core::MakeMemoryQuota(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
          "test"));
  auto allocator = memory_quota->CreateMemoryAllocator("test");

  auto endpoint = CreatePosixEndpoint(&handle, nullptr, nullptr,
                                      std::move(allocator), options);

  int hint_bytes = 64 * 1024;
  EventEngine::Endpoint::ReadArgs read_args;
  read_args.set_read_hint_bytes(hint_bytes);

  SliceBuffer read_buffer;
  bool read_callback_called = false;
  auto read_cb = [&](absl::Status status) { read_callback_called = true; };

  grpc_core::ExecCtx exec_ctx;

  bool read_immediate = endpoint->Read(read_cb, &read_buffer, read_args);
  EXPECT_FALSE(read_immediate);

  handle.TriggerRead();

  int optval;
  socklen_t optlen = sizeof(optval);
  ASSERT_EQ(getsockopt(client_fd, SOL_SOCKET, SO_RCVLOWAT, &optval, &optlen),
            0);

  int expected_lowat = hint_bytes - kRcvLowatThreshold;
  EXPECT_EQ(optval, expected_lowat);

  endpoint.reset();
  close(client_fd);
  close(server_fd);
}

TEST(PosixEndpointTest, RcvLowatCappedByRxBufferTest) {
  ASSERT_TRUE(grpc_core::IsTcpRcvLowatEnabled());
  int fds[2];
  CreateTcpSocketPair(fds);
  int client_fd = fds[0];
  int server_fd = fds[1];

  int target_rcvbuf = 256 * 1024;
  ASSERT_EQ(setsockopt(client_fd, SOL_SOCKET, SO_RCVBUF, &target_rcvbuf,
                       sizeof(target_rcvbuf)),
            0);

  int actual_rcvbuf = 0;
  socklen_t optlen = sizeof(actual_rcvbuf);
  ASSERT_EQ(
      getsockopt(client_fd, SOL_SOCKET, SO_RCVBUF, &actual_rcvbuf, &optlen), 0);

  ASSERT_LT(actual_rcvbuf, 1024 * 1024);

  FakePosixEventPoller poller(/*track_errors=*/false);
  FakeEventHandle handle(client_fd, &poller);

  PosixTcpOptions options;
  options.resource_quota = grpc_core::ResourceQuota::Default();

  auto memory_quota = grpc_core::MakeMemoryQuota(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
          "test"));
  auto allocator = memory_quota->CreateMemoryAllocator("test");

  auto endpoint = CreatePosixEndpoint(&handle, nullptr, nullptr,
                                      std::move(allocator), options);

  int hint_bytes = 1024 * 1024;
  EventEngine::Endpoint::ReadArgs read_args;
  read_args.set_read_hint_bytes(hint_bytes);

  SliceBuffer read_buffer;
  bool read_callback_called = false;
  auto read_cb = [&](absl::Status status) { read_callback_called = true; };

  grpc_core::ExecCtx exec_ctx;

  bool read_immediate = endpoint->Read(read_cb, &read_buffer, read_args);
  EXPECT_FALSE(read_immediate);

  handle.TriggerRead();

  int optval;
  optlen = sizeof(optval);
  ASSERT_EQ(getsockopt(client_fd, SOL_SOCKET, SO_RCVLOWAT, &optval, &optlen),
            0);

  int expected_lowat = (actual_rcvbuf / 2) - kRcvLowatThreshold;

  if (expected_lowat < kMinRcvLowatTarget) {
    expected_lowat = 0;
  }

  EXPECT_EQ(optval, expected_lowat);
  EXPECT_LT(optval, actual_rcvbuf);

  endpoint.reset();
  close(client_fd);
  close(server_fd);
}

#ifndef GPR_APPLE
TEST(PosixEndpointTest, RcvLowatWakeupBehaviorTest) {
  ASSERT_TRUE(grpc_core::IsTcpRcvLowatEnabled());
  int fds[2];
  CreateTcpSocketPair(fds);
  int client_fd = fds[0];
  int server_fd = fds[1];

  FakePosixEventPoller poller(/*track_errors=*/false);
  FakeEventHandle handle(client_fd, &poller);

  PosixTcpOptions options;
  options.resource_quota = grpc_core::ResourceQuota::Default();

  auto memory_quota = grpc_core::MakeMemoryQuota(
      grpc_core::MakeRefCounted<grpc_core::channelz::ResourceQuotaNode>(
          "test"));
  auto allocator = memory_quota->CreateMemoryAllocator("test");

  auto endpoint = CreatePosixEndpoint(&handle, nullptr, nullptr,
                                      std::move(allocator), options);

  // Determine the capped rcv_lowat_max for this socket.
  int rcvbuf = 0;
  socklen_t optlen = sizeof(rcvbuf);
  ASSERT_EQ(getsockopt(client_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, &optlen), 0);
  int rcv_lowat_max = rcvbuf / 2;

  // We want to read 3 * rcv_lowat_max.
  int total_bytes_to_read = 3 * rcv_lowat_max;
  EventEngine::Endpoint::ReadArgs read_args;
  read_args.set_read_hint_bytes(total_bytes_to_read);

  SliceBuffer read_buffer;
  auto read_cb = [&](absl::Status status) {};

  grpc_core::ExecCtx exec_ctx;

  // 1. Start the read (registers interest, doesn't read yet).
  bool read_immediate = endpoint->Read(read_cb, &read_buffer, read_args);
  EXPECT_FALSE(read_immediate);

  // 2. Write first chunk (rcv_lowat_max) to trigger SO_RCVLOWAT calculation.
  std::string chunk(rcv_lowat_max, 'a');
  ASSERT_EQ(write(server_fd, chunk.data(), chunk.size()), chunk.size());
  handle.TriggerRead();

  // The endpoint should have set SO_RCVLOWAT to (remaining - 16KB).
  int expected_lowat = rcv_lowat_max - kRcvLowatThreshold;
  if (expected_lowat < kMinRcvLowatTarget) {
    expected_lowat = 0;
  }

  // Verify the value was set.
  int optval = 0;
  optlen = sizeof(optval);
  ASSERT_EQ(getsockopt(client_fd, SOL_SOCKET, SO_RCVLOWAT, &optval, &optlen),
            0);
  EXPECT_EQ(optval, expected_lowat);

  if (expected_lowat > 0) {
    // 3. Write less than lowat threshold and verify socket is not readable.
    int partial_write = expected_lowat - 1;
    std::string partial_chunk(partial_write, 'b');
    ASSERT_EQ(write(server_fd, partial_chunk.data(), partial_chunk.size()),
              partial_chunk.size());

    struct pollfd pfd;
    pfd.fd = client_fd;
    pfd.events = POLLIN;
    EXPECT_EQ(poll(&pfd, 1, 0), 0);  // 0 timeout -> Should not be readable.

    // 4. Write the 1 missing byte and verify socket IS readable now.
    ASSERT_EQ(write(server_fd, "c", 1), 1);
    EXPECT_EQ(poll(&pfd, 1, 0), 1);  // Should BE readable.
    EXPECT_TRUE(pfd.revents & POLLIN);

    // 5. Call TriggerRead to consume the data. Since remaining is still
    // rcv_lowat_max + 16KB, the lowat value should still be expected_lowat.
    handle.TriggerRead();
    optval = 0;
    optlen = sizeof(optval);
    ASSERT_EQ(getsockopt(client_fd, SOL_SOCKET, SO_RCVLOWAT, &optval, &optlen),
              0);
    EXPECT_EQ(optval, expected_lowat);
  }

  endpoint.reset();
  close(client_fd);
  close(server_fd);
}
#endif  // GPR_APPLE

// When local enqueues do not wake workers, the poller queues its next poll on
// its own thread before the closure for a single ready event, and the closure
// runs first. If the closure blocks, another worker must still poll, so that
// other connections are served.
TEST(PosixEndpointTest,
     PollingContinuesWhileReadCallbackBlocksWithoutLocalWakeups) {
  grpc_core::ConfigVars::Overrides overrides;
  overrides.event_engine_skip_local_wakeups = true;
  grpc_core::ConfigVars::SetOverrides(overrides);
  PosixEventEngine::Options options;
  // One thread runs the blocked callback and one runs TimerManager. The idle
  // third one must be woken to take over polling.
  options.reserve_threads = 3;
  auto engine = PosixEventEngine::MakePosixEventEngine(options);
  grpc_core::ConfigVars::Reset();
  int blocked_fds[2];
  int other_fds[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, blocked_fds),
            0);
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, other_fds), 0);
  auto resource_quota = grpc_core::ResourceQuota::Default();
  auto memory_quota = resource_quota->memory_quota();
  const ChannelArgsEndpointConfig config(
      grpc_core::ChannelArgs().SetObject(resource_quota));
  auto blocked = engine->CreatePosixEndpointFromFd(
      blocked_fds[0], config, memory_quota->CreateMemoryAllocator("blocked"));
  ASSERT_TRUE(blocked.ok()) << blocked.status();
  auto other = engine->CreatePosixEndpointFromFd(
      other_fds[0], config, memory_quota->CreateMemoryAllocator("other"));
  ASSERT_TRUE(other.ok()) << other.status();
  SliceBuffer blocked_buffer;
  SliceBuffer other_buffer;
  EventEngine::Endpoint::ReadArgs args;
  args.set_read_hint_bytes(1);
  grpc_core::Notification blocked_started;
  grpc_core::Notification blocked_done;
  grpc_core::Notification other_read;
  ASSERT_FALSE((*blocked)->Read(
      [&](absl::Status status) {
        EXPECT_TRUE(status.ok()) << status;
        blocked_started.Notify();
        absl::SleepFor(absl::Seconds(3));
        blocked_done.Notify();
      },
      &blocked_buffer, args));
  ASSERT_FALSE((*other)->Read(
      [&](absl::Status status) {
        EXPECT_TRUE(status.ok()) << status;
        other_read.Notify();
      },
      &other_buffer, args));
  ASSERT_EQ(write(blocked_fds[1], "x", 1), 1);
  blocked_started.WaitForNotification();
  const absl::Time start = absl::Now();
  ASSERT_EQ(write(other_fds[1], "y", 1), 1);
  other_read.WaitForNotification();
  EXPECT_LT(absl::Now() - start, absl::Seconds(1));
  blocked_done.WaitForNotification();
  blocked->reset();
  other->reset();
  close(blocked_fds[1]);
  close(other_fds[1]);
}

}  // namespace experimental
}  // namespace grpc_event_engine

int main(int argc, char** argv) {
  setenv("GRPC_EXPERIMENTS", "tcp_rcv_lowat,tcp_frame_size_tuning", 1);
  ::testing::InitGoogleTest(&argc, argv);
  auto poll_strategy = grpc_core::ConfigVars::Get().PollStrategy();
  auto strings = absl::StrSplit(poll_strategy, ',');
  if (std::find(strings.begin(), strings.end(), "none") != strings.end()) {
    // Skip the test entirely if poll strategy is none.
    return 0;
  }
  // TODO(ctiller): EventEngine temporarily needs grpc to be initialized first
  // until we clear out the iomgr shutdown code.
  grpc_init();
  int r = RUN_ALL_TESTS();
  grpc_shutdown();
  return r;
}
