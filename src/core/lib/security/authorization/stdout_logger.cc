// Copyright 2023 gRPC authors.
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

#include "src/core/lib/security/authorization/stdout_logger.h"

#include <grpc/grpc_audit_logging.h>
#include <grpc/support/json.h>
#include <grpc/support/port_platform.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>

#include "src/core/util/grpc_check.h"
#include "src/core/util/json/json.h"
#include "src/core/util/json/json_writer.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

namespace grpc_core {
namespace experimental {

namespace {

constexpr absl::string_view kName = "stdout_logger";

// U+FFFD REPLACEMENT CHARACTER, encoded as UTF-8.
constexpr absl::string_view kReplacementCharacter = "\xef\xbf\xbd";

// Returns a copy of `input` in which each maximal subpart of an ill-formed
// UTF-8 sequence (invalid lead or continuation bytes, truncated sequences,
// overlong encodings, surrogates, and code points above U+10FFFF) is replaced
// with U+FFFD, as recommended by the Unicode Standard, Section 3.9. Valid
// UTF-8, including all ASCII, is copied unchanged so that JsonDump can apply
// the JSON escaping. This is needed because JsonDump silently truncates a
// string at the first invalid UTF-8 sequence and does not reject overlong
// encodings, both of which could be used to hide or alter logged values.
std::string SanitizeUtf8(absl::string_view input) {
  std::string output;
  output.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    const uint8_t lead = static_cast<uint8_t>(input[i]);
    if (lead < 0x80) {
      output.push_back(input[i]);
      ++i;
      continue;
    }
    // Determine the sequence length and the valid range of the second byte
    // for this lead byte (Unicode Standard, Table 3-7).
    size_t length;
    uint8_t second_min = 0x80;
    uint8_t second_max = 0xbf;
    if (lead >= 0xc2 && lead <= 0xdf) {
      length = 2;
    } else if (lead >= 0xe0 && lead <= 0xef) {
      length = 3;
      if (lead == 0xe0) second_min = 0xa0;  // Overlong.
      if (lead == 0xed) second_max = 0x9f;  // Surrogates.
    } else if (lead >= 0xf0 && lead <= 0xf4) {
      length = 4;
      if (lead == 0xf0) second_min = 0x90;  // Overlong.
      if (lead == 0xf4) second_max = 0x8f;  // Above U+10FFFF.
    } else {
      // Continuation byte without a lead byte, or a lead byte that can only
      // start an overlong or out-of-range sequence (0xc0, 0xc1, 0xf5-0xff).
      output.append(kReplacementCharacter.data(), kReplacementCharacter.size());
      ++i;
      continue;
    }
    size_t consumed = 1;
    while (consumed < length && i + consumed < input.size()) {
      const uint8_t c = static_cast<uint8_t>(input[i + consumed]);
      const uint8_t min = consumed == 1 ? second_min : 0x80;
      const uint8_t max = consumed == 1 ? second_max : 0xbf;
      if (c < min || c > max) break;
      ++consumed;
    }
    if (consumed == length) {
      output.append(input.data() + i, length);
    } else {
      output.append(kReplacementCharacter.data(), kReplacementCharacter.size());
    }
    i += consumed;
  }
  return output;
}

}  // namespace

void StdoutAuditLogger::Log(const AuditContext& context) {
  std::string log = JsonDump(Json::FromObject({
      {"grpc_audit_log",
       Json::FromObject({
           {"timestamp", Json::FromString(absl::FormatTime(absl::Now()))},
           {"rpc_method", Json::FromString(SanitizeUtf8(context.rpc_method()))},
           {"principal", Json::FromString(SanitizeUtf8(context.principal()))},
           {"policy_name",
            Json::FromString(SanitizeUtf8(context.policy_name()))},
           {"matched_rule",
            Json::FromString(SanitizeUtf8(context.matched_rule()))},
           {"authorized", Json::FromBool(context.authorized())},
       })},
  }));
  log.push_back('\n');
  std::fputs(log.c_str(), stdout);
}

absl::string_view StdoutAuditLoggerFactory::Config::name() const {
  return kName;
}

std::string StdoutAuditLoggerFactory::Config::ToString() const { return "{}"; }

absl::string_view StdoutAuditLoggerFactory::name() const { return kName; }

absl::StatusOr<std::shared_ptr<const AuditLoggerFactory::Config>>
StdoutAuditLoggerFactory::ParseAuditLoggerConfig(const Json&) {
  return std::make_shared<StdoutAuditLoggerFactory::Config>();
}

std::unique_ptr<AuditLogger> StdoutAuditLoggerFactory::CreateAuditLogger(
    std::shared_ptr<const AuditLoggerFactory::Config> config) {
  // Sanity check.
  GRPC_CHECK(config != nullptr);
  GRPC_CHECK_EQ(config->name(), name());
  return std::make_unique<StdoutAuditLogger>();
}

}  // namespace experimental
}  // namespace grpc_core
