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

#include "src/core/ext/transport/chttp2/transport/transport_common.h"

#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/time.h>

#include <algorithm>
#include <cstdint>
#include <string>

#include "src/core/lib/channel/channel_args.h"
#include "src/core/telemetry/call_tracer.h"
#include "src/core/util/shared_bit_gen.h"
#include "src/core/util/string.h"
#include "src/core/util/time.h"
#include "absl/functional/function_ref.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

namespace {

Http2KeepaliveDefaults g_client_keepalive_defaults = {
    /*keepalive_time=*/Duration::Infinity(),
    /*keepalive_timeout=*/Duration::Seconds(20),
    /*keepalive_permit_without_calls=*/false};

Http2KeepaliveDefaults g_server_keepalive_defaults = {
    /*keepalive_time=*/Duration::Hours(2),
    /*keepalive_timeout=*/Duration::Seconds(20),
    /*keepalive_permit_without_calls=*/false};

Http2KeepaliveDefaults& MutableHttp2KeepaliveDefaults(const bool is_client) {
  return is_client ? g_client_keepalive_defaults : g_server_keepalive_defaults;
}

}  // namespace

Duration TarpitDuration(const int min_tarpit_duration_ms,
                        const int max_tarpit_duration_ms) {
  if (min_tarpit_duration_ms > max_tarpit_duration_ms) {
    return Duration::Milliseconds(min_tarpit_duration_ms);
  }
  return Duration::Milliseconds(absl::LogUniform<int>(
      SharedBitGen(), min_tarpit_duration_ms, max_tarpit_duration_ms));
}

Http2KeepaliveDefaults GetHttp2KeepaliveDefaults(const bool is_client) {
  return MutableHttp2KeepaliveDefaults(is_client);
}

void TestOnlySetHttp2KeepaliveDefaults(const Http2KeepaliveDefaults& defaults,
                                       const bool is_client) {
  MutableHttp2KeepaliveDefaults(is_client) = defaults;
}

void SetHttp2KeepaliveDefaultsFromChannelArgs(
    const ChannelArgs& new_default_args, const bool is_client) {
  Http2KeepaliveDefaults& defaults = MutableHttp2KeepaliveDefaults(is_client);
  defaults.keepalive_time = std::max(
      Duration::Milliseconds(1),
      new_default_args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIME_MS)
          .value_or(defaults.keepalive_time));
  defaults.keepalive_timeout = std::max(
      Duration::Zero(),
      new_default_args.GetDurationFromIntMillis(GRPC_ARG_KEEPALIVE_TIMEOUT_MS)
          .value_or(defaults.keepalive_timeout));
  defaults.keepalive_permit_without_calls =
      new_default_args.GetBool(GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS)
          .value_or(defaults.keepalive_permit_without_calls);
}

HttpAnnotation::HttpAnnotation(Type type, gpr_timespec time)
    : CallTracerAnnotationInterface::Annotation(
          CallTracerAnnotationInterface::AnnotationType::kHttpTransport),
      type_(type),
      time_(time) {}

std::string HttpAnnotation::ToString() const {
  std::string s = "HttpAnnotation type: ";
  switch (type_) {
    case Type::kStart:
      absl::StrAppend(&s, "Start");
      break;
    case Type::kHeadWritten:
      absl::StrAppend(&s, "HeadWritten");
      break;
    case Type::kEnd:
      absl::StrAppend(&s, "End");
      break;
    default:
      absl::StrAppend(&s, "Unknown");
  }
  absl::StrAppend(&s, " time: ", gpr_format_timespec(time_));
  if (transport_stats_.has_value()) {
    absl::StrAppend(&s, " transport:[", transport_stats_->ToString(), "]");
  }
  if (stream_stats_.has_value()) {
    absl::StrAppend(&s, " stream:[", stream_stats_->ToString(), "]");
  }
  return s;
}

void HttpAnnotation::ForEachKeyValue(
    absl::FunctionRef<void(absl::string_view, ValueType)> f) const {
  f("type", static_cast<int64_t>(type_));
  f("time_sec", static_cast<int64_t>(time_.tv_sec));
  f("time_nsec", static_cast<int64_t>(time_.tv_nsec));
  if (write_stats_.has_value()) {
    f("target_write_size",
      static_cast<int64_t>(write_stats_->target_write_size));
  }
}

}  // namespace grpc_core
