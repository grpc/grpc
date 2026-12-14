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

#include "src/core/xds/grpc/xds_side_channel.h"

#include <utility>

#include "src/core/lib/debug/trace.h"

namespace grpc_core {

XdsSideChannel::XdsSideChannel(GrpcXdsServerTarget server,
                               RefCountedPtr<XdsTransport> transport)
    : server_(std::move(server)), transport_(std::move(transport)) {
  GRPC_TRACE_LOG(xds_client, INFO) << "creating xDS side channel " << this
                                   << " for server " << server_.server_uri();
}

XdsSideChannel::~XdsSideChannel() {
  GRPC_TRACE_LOG(xds_client, INFO) << "destroying xDS side channel " << this
                                   << " for server " << server_.server_uri();
}

}  // namespace grpc_core
