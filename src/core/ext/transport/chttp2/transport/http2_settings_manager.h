//
// Copyright 2017 gRPC authors.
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

#ifndef GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_SETTINGS_MANAGER_H
#define GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_SETTINGS_MANAGER_H

#include <grpc/impl/channel_arg_names.h>
#include <grpc/support/port_platform.h>
#include <stdint.h>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "src/core/channelz/property_list.h"
#include "src/core/ext/transport/chttp2/transport/frame.h"
#include "src/core/ext/transport/chttp2/transport/http2_settings.h"
#include "src/core/ext/transport/chttp2/transport/http2_status.h"
#include "src/core/lib/channel/channel_args.h"
#include "src/core/util/ref_counted.h"
#include "src/core/util/time.h"
#include "src/core/util/useful.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

class Http2SettingsManager {
 public:
  // Only local and peer settings can be edited by the transport.
  Http2Settings& mutable_local() { return local_; }
  Http2Settings& mutable_peer() { return peer_; }

  const Http2Settings& local() const { return local_; }
  // Before the first SETTINGS ACK frame is received acked_ will hold the
  // default values.
  const Http2Settings& acked() const { return acked_; }
  const Http2Settings& peer() const { return peer_; }

  channelz::PropertyGrid ChannelzProperties() const {
    return channelz::PropertyGrid()
        .SetColumn("local", local_.ChannelzProperties())
        .SetColumn("sent", sent_.ChannelzProperties())
        .SetColumn("peer", peer_.ChannelzProperties())
        .SetColumn("acked", acked_.ChannelzProperties());
  }

  // Returns std::nullopt if we don't need to send a SETTINGS frame to the peer.
  // Returns Http2SettingsFrame if we need to send a SETTINGS frame to the
  // peer. Transport MUST send a frame returned by this function to the peer.
  // This function is not idempotent.
  std::optional<Http2SettingsFrame> MaybeSendUpdate();

  http2::Http2ErrorCode ApplyIncomingSettings(
      const std::vector<Http2SettingsFrame::Setting>& settings) {
    Http2Settings incoming_peer = peer_;
    bool seen_allow_true_binary_metadata = false;
    bool seen_allow_security_frame = false;
    for (const auto& setting : settings) {
      http2::Http2ErrorCode error =
          incoming_peer.Apply(setting.id, setting.value);
      if (GPR_UNLIKELY(error != http2::Http2ErrorCode::kNoError)) {
        return error;
      }
      if (setting.id == Http2Settings::kGrpcAllowTrueBinaryMetadataWireId) {
        seen_allow_true_binary_metadata = true;
      } else if (setting.id == Http2Settings::kGrpcAllowSecurityFrameWireId) {
        seen_allow_security_frame = true;
      }
    }
    // These gRPC-defined settings must not change value across SETTINGS frames.
    // Checking after applying all settings in this frame allows duplicate
    // entries within a single frame to take effect last-wins per RFC 9113 §6.5.
    if (seen_allow_true_binary_metadata &&
        count_updates_.allow_true_binary_metadata_update &&
        peer_.allow_true_binary_metadata() !=
            incoming_peer.allow_true_binary_metadata()) {
      return http2::Http2ErrorCode::kConnectError;
    }
    if (seen_allow_security_frame &&
        count_updates_.allow_security_frame_update &&
        peer_.allow_security_frame() != incoming_peer.allow_security_frame()) {
      return http2::Http2ErrorCode::kConnectError;
    }
    peer_ = incoming_peer;
    if (seen_allow_true_binary_metadata) {
      count_updates_.allow_true_binary_metadata_update = true;
    }
    if (seen_allow_security_frame) {
      count_updates_.allow_security_frame_update = true;
    }
    return http2::Http2ErrorCode::kNoError;
  }

  // Call when we receive an ACK from our peer.
  // This function is not idempotent.
  GRPC_MUST_USE_RESULT bool AckLastSend();

  bool IsAwaitingAck() const { return update_state_ == UpdateState::kSending; }

 private:
  struct CountUpdates {
    bool allow_true_binary_metadata_update = false;
    bool allow_security_frame_update = false;
  };
  CountUpdates count_updates_;

  enum class UpdateState : uint8_t {
    kFirst,
    kSending,
    kIdle,
  };
  UpdateState update_state_ = UpdateState::kFirst;

  // This holds a copy of the peers settings.
  Http2Settings peer_;

  // These are different sets of our settings.
  // local_  : Setting that has been changed inside our transport,
  //           but not yet sent to the peer.
  // sent_   : New settings frame is sent to the peer but we have not yet
  //           received the ACK from the peer.
  // acked_  : The settings that have already been ACKed by the peer. These
  //           settings can be enforced and any violation of these settings by a
  //           peer may cause an error.
  Http2Settings local_;
  Http2Settings sent_;
  Http2Settings acked_;
};

// Channel arg object carrying the initial HTTP/2 SETTINGS state exchanged
// during the handshake to the HTTP/2 transport.
class Http2SettingsHandshakeResult final
    : public RefCounted<Http2SettingsHandshakeResult> {
 public:
  Http2SettingsHandshakeResult(Http2SettingsManager settings,
                               Timestamp settings_sent_time)
      : settings_(std::move(settings)),
        settings_sent_time_(settings_sent_time) {}

  static absl::string_view ChannelArgName() {
    return "grpc.internal.http2.settings_handshake_result";
  }
  static int ChannelArgsCompare(const Http2SettingsHandshakeResult* a,
                                const Http2SettingsHandshakeResult* b) {
    return QsortCompare(a, b);
  }

  const Http2SettingsManager& settings() const { return settings_; }
  Timestamp settings_sent_time() const { return settings_sent_time_; }

 private:
  Http2SettingsManager settings_;
  Timestamp settings_sent_time_;
};

void InitLocalSettings(Http2Settings& settings, bool is_client);
void ReadSettingsFromChannelArgs(const ChannelArgs& channel_args,
                                 Http2Settings& local_settings, bool is_client);

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_EXT_TRANSPORT_CHTTP2_TRANSPORT_HTTP2_SETTINGS_MANAGER_H
