//
// Copyright 2026 gRPC authors.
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

#include "src/core/load_balancing/backend_metric_parser.h"

#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "upb/base/string_view.h"
#include "upb/mem/arena.hpp"
#include "xds/data/orca/v3/orca_load_report.upb.h"

namespace grpc_core {
namespace {

// Minimal allocator for tests: owns everything it hands out.
class TestAllocator final : public BackendMetricAllocatorInterface {
 public:
  BackendMetricData* AllocateBackendMetricData() override {
    data_ = std::make_unique<BackendMetricData>();
    return data_.get();
  }

  char* AllocateString(size_t size) override {
    strings_.push_back(std::make_unique<char[]>(size));
    return strings_.back().get();
  }

 private:
  std::unique_ptr<BackendMetricData> data_;
  std::vector<std::unique_ptr<char[]>> strings_;
};

// Builds a serialized OrcaLoadReport with `fill`, mirroring
// src/cpp/server/orca/orca_service.cc.
std::string SerializeReport(
    const std::function<void(xds_data_orca_v3_OrcaLoadReport*, upb_Arena*)>&
        fill) {
  upb::Arena arena;
  xds_data_orca_v3_OrcaLoadReport* msg =
      xds_data_orca_v3_OrcaLoadReport_new(arena.ptr());
  fill(msg, arena.ptr());
  size_t len = 0;
  char* buf =
      xds_data_orca_v3_OrcaLoadReport_serialize(msg, arena.ptr(), &len);
  return std::string(buf, len);
}

TEST(BackendMetricParserTest, ValidReportIsParsed) {
  std::string serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena* arena) {
        xds_data_orca_v3_OrcaLoadReport_set_cpu_utilization(msg, 0.5);
        xds_data_orca_v3_OrcaLoadReport_set_mem_utilization(msg, 0.25);
        xds_data_orca_v3_OrcaLoadReport_set_application_utilization(msg, 1.5);
        xds_data_orca_v3_OrcaLoadReport_set_rps_fractional(msg, 100.0);
        xds_data_orca_v3_OrcaLoadReport_set_eps(msg, 2.0);
        ASSERT_TRUE(xds_data_orca_v3_OrcaLoadReport_utilization_set(
            msg, upb_StringView_FromDataAndSize("foo", 3), 0.75, arena));
      });
  TestAllocator allocator;
  const BackendMetricData* data =
      ParseBackendMetricData(absl::string_view(serialized), &allocator);
  ASSERT_NE(data, nullptr);
  EXPECT_DOUBLE_EQ(data->cpu_utilization, 0.5);
  EXPECT_DOUBLE_EQ(data->mem_utilization, 0.25);
  // application_utilization above 1.0 is allowed by the ORCA spec and is
  // not clamped.
  EXPECT_DOUBLE_EQ(data->application_utilization, 1.5);
  EXPECT_DOUBLE_EQ(data->qps, 100.0);
  EXPECT_DOUBLE_EQ(data->eps, 2.0);
  ASSERT_EQ(data->utilization.size(), 1u);
  EXPECT_DOUBLE_EQ(data->utilization.at("foo"), 0.75);
}

TEST(BackendMetricParserTest, EmptyReportIsParsed) {
  std::string serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport*, upb_Arena*) {});
  TestAllocator allocator;
  const BackendMetricData* data =
      ParseBackendMetricData(absl::string_view(serialized), &allocator);
  ASSERT_NE(data, nullptr);
  EXPECT_DOUBLE_EQ(data->cpu_utilization, 0.0);
  EXPECT_DOUBLE_EQ(data->mem_utilization, 0.0);
  EXPECT_DOUBLE_EQ(data->qps, 0.0);
  EXPECT_TRUE(data->utilization.empty());
}

TEST(BackendMetricParserTest, NonFiniteValueIsRejected) {
  // NaN cpu_utilization.
  std::string serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena*) {
        xds_data_orca_v3_OrcaLoadReport_set_cpu_utilization(
            msg, std::numeric_limits<double>::quiet_NaN());
      });
  TestAllocator allocator;
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
  // Infinite qps.
  serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena*) {
        xds_data_orca_v3_OrcaLoadReport_set_rps_fractional(
            msg, std::numeric_limits<double>::infinity());
      });
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
  // -inf in a named metric.
  serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena* arena) {
        ASSERT_TRUE(xds_data_orca_v3_OrcaLoadReport_named_metrics_set(
            msg, upb_StringView_FromDataAndSize("foo", 3),
            -std::numeric_limits<double>::infinity(), arena));
      });
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
}

TEST(BackendMetricParserTest, NegativeValueIsRejected) {
  // Negative eps.
  std::string serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena*) {
        xds_data_orca_v3_OrcaLoadReport_set_eps(msg, -1.0);
      });
  TestAllocator allocator;
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
  // Negative mem_utilization is rejected, not clamped.
  serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena*) {
        xds_data_orca_v3_OrcaLoadReport_set_mem_utilization(msg, -0.5);
      });
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
  // Negative value in the utilization map.
  serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena* arena) {
        ASSERT_TRUE(xds_data_orca_v3_OrcaLoadReport_utilization_set(
            msg, upb_StringView_FromDataAndSize("foo", 3), -0.5, arena));
      });
  EXPECT_EQ(ParseBackendMetricData(absl::string_view(serialized), &allocator),
            nullptr);
}

TEST(BackendMetricParserTest, OutOfRangeFractionIsClamped) {
  std::string serialized = SerializeReport(
      [](xds_data_orca_v3_OrcaLoadReport* msg, upb_Arena* arena) {
        // cpu_utilization above 1.0 is allowed by the ORCA spec and is
        // not clamped; mem_utilization and utilization-map values are
        // fractions and are clamped to [0, 1].
        xds_data_orca_v3_OrcaLoadReport_set_cpu_utilization(msg, 1.5);
        xds_data_orca_v3_OrcaLoadReport_set_mem_utilization(msg, 1.5);
        ASSERT_TRUE(xds_data_orca_v3_OrcaLoadReport_utilization_set(
            msg, upb_StringView_FromDataAndSize("foo", 3), 2.0, arena));
      });
  TestAllocator allocator;
  const BackendMetricData* data =
      ParseBackendMetricData(absl::string_view(serialized), &allocator);
  ASSERT_NE(data, nullptr);
  EXPECT_DOUBLE_EQ(data->cpu_utilization, 1.5);
  EXPECT_DOUBLE_EQ(data->mem_utilization, 1.0);
  ASSERT_EQ(data->utilization.size(), 1u);
  EXPECT_DOUBLE_EQ(data->utilization.at("foo"), 1.0);
}

}  // namespace
}  // namespace grpc_core

int main(int argc, char** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
