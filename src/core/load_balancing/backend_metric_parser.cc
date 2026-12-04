//
// Copyright 2019 gRPC authors.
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

#include <grpc/support/port_platform.h>
#include <string.h>

#include <algorithm>
#include <cmath>
#include <map>

#include "upb/base/string_view.h"
#include "upb/mem/arena.hpp"
#include "upb/message/map.h"
#include "xds/data/orca/v3/orca_load_report.upb.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

namespace {

std::map<absl::string_view, double> ParseMap(
    xds_data_orca_v3_OrcaLoadReport* msg,
    bool (*upb_next_func)(const xds_data_orca_v3_OrcaLoadReport* msg,
                          upb_StringView* key, double* val, size_t* iter),
    BackendMetricAllocatorInterface* allocator) {
  std::map<absl::string_view, double> result;
  size_t i = kUpb_Map_Begin;
  upb_StringView key_view;
  double value;
  while (upb_next_func(msg, &key_view, &value, &i)) {
    char* key = allocator->AllocateString(key_view.size);
    memcpy(key, key_view.data, key_view.size);
    result[absl::string_view(key, key_view.size)] = value;
  }
  return result;
}

// Returns true if `value` is a usable ORCA metric value: finite and
// non-negative. ORCA metrics are counts, fractions, or opaque measurements,
// so NaN, infinities, and negative values can only come from a corrupt or
// malicious report.
bool IsValidMetricValue(double value) {
  return std::isfinite(value) && value >= 0;
}

// Clamps a metric the ORCA specification defines as a fraction of available
// resources to [0, 1].
double ClampToUnitInterval(double value) {
  return std::clamp(value, 0.0, 1.0);
}

}  // namespace

const BackendMetricData* ParseBackendMetricData(
    absl::string_view serialized_load_report,
    BackendMetricAllocatorInterface* allocator) {
  upb::Arena upb_arena;
  xds_data_orca_v3_OrcaLoadReport* msg = xds_data_orca_v3_OrcaLoadReport_parse(
      serialized_load_report.data(), serialized_load_report.size(),
      upb_arena.ptr());
  if (msg == nullptr) return nullptr;
  BackendMetricData* backend_metric_data =
      allocator->AllocateBackendMetricData();
  backend_metric_data->cpu_utilization =
      xds_data_orca_v3_OrcaLoadReport_cpu_utilization(msg);
  backend_metric_data->mem_utilization =
      xds_data_orca_v3_OrcaLoadReport_mem_utilization(msg);
  backend_metric_data->application_utilization =
      xds_data_orca_v3_OrcaLoadReport_application_utilization(msg);
  backend_metric_data->qps =
      xds_data_orca_v3_OrcaLoadReport_rps_fractional(msg);
  backend_metric_data->eps = xds_data_orca_v3_OrcaLoadReport_eps(msg);
  backend_metric_data->request_cost = ParseMap(
      msg, xds_data_orca_v3_OrcaLoadReport_request_cost_next, allocator);
  backend_metric_data->utilization = ParseMap(
      msg, xds_data_orca_v3_OrcaLoadReport_utilization_next, allocator);
  backend_metric_data->named_metrics = ParseMap(
      msg, xds_data_orca_v3_OrcaLoadReport_named_metrics_next, allocator);
  // Validate the report: a report containing a non-finite or negative value
  // anywhere is ignored, exactly like an unparseable one. Both the
  // per-call path (client_channel_filter.cc) and the out-of-band path
  // (oob_backend_metric.cc) treat a null return as "ignore this report".
  if (!IsValidMetricValue(backend_metric_data->cpu_utilization) ||
      !IsValidMetricValue(backend_metric_data->mem_utilization) ||
      !IsValidMetricValue(backend_metric_data->application_utilization) ||
      !IsValidMetricValue(backend_metric_data->qps) ||
      !IsValidMetricValue(backend_metric_data->eps)) {
    return nullptr;
  }
  for (const auto& entry : backend_metric_data->request_cost) {
    if (!IsValidMetricValue(entry.second)) return nullptr;
  }
  for (const auto& entry : backend_metric_data->utilization) {
    if (!IsValidMetricValue(entry.second)) return nullptr;
  }
  for (const auto& entry : backend_metric_data->named_metrics) {
    if (!IsValidMetricValue(entry.second)) return nullptr;
  }
  // Clamp the metrics the ORCA specification defines as fractions of
  // available resources to [0, 1]. cpu_utilization and
  // application_utilization are deliberately not clamped: the
  // specification allows them to exceed 1.0 when usage passes soft limits.
  backend_metric_data->mem_utilization =
      ClampToUnitInterval(backend_metric_data->mem_utilization);
  for (auto& entry : backend_metric_data->utilization) {
    entry.second = ClampToUnitInterval(entry.second);
  }
  return backend_metric_data;
}

}  // namespace grpc_core
