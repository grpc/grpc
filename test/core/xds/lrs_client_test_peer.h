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

#ifndef GRPC_TEST_CORE_XDS_LRS_CLIENT_TEST_PEER_H
#define GRPC_TEST_CORE_XDS_LRS_CLIENT_TEST_PEER_H

#include <grpc/support/port_platform.h>

#include <set>
#include <string>

#include "src/core/util/sync.h"
#include "src/core/xds/xds_client/lrs_client.h"
#include "absl/status/status.h"
#include "absl/strings/string_view.h"

namespace grpc_core {
namespace testing {

class LrsClientTestPeer {
 public:
  explicit LrsClientTestPeer(LrsClient* lrs_client)
      : lrs_client_(lrs_client) {}

  // Calls the private LrsClient::ParseLrsResponse() with the client's
  // mutex held, as the method requires.
  absl::Status ParseLrsResponse(absl::string_view encoded_response,
                                bool* send_all_clusters,
                                std::set<std::string>* cluster_names,
                                Duration* load_reporting_interval) {
    MutexLock lock(lrs_client_->mu_);
    return lrs_client_->ParseLrsResponse(encoded_response, send_all_clusters,
                                         cluster_names,
                                         load_reporting_interval);
  }

 private:
  LrsClient* lrs_client_;
};

}  // namespace testing
}  // namespace grpc_core

#endif  // GRPC_TEST_CORE_XDS_LRS_CLIENT_TEST_PEER_H
