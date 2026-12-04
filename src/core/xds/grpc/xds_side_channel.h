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

#ifndef GRPC_SRC_CORE_XDS_GRPC_XDS_SIDE_CHANNEL_H
#define GRPC_SRC_CORE_XDS_GRPC_XDS_SIDE_CHANNEL_H

#include "src/core/util/ref_counted_ptr.h"
#include "src/core/util/unique_type_name.h"
#include "src/core/xds/grpc/blackboard.h"
#include "src/core/xds/grpc/xds_server_grpc.h"
#include "src/core/xds/xds_client/xds_transport.h"

namespace grpc_core {

// A persistent gRPC side channel to a server configured via a GrpcService
// (gRFC A102), used by xDS HTTP filters that talk to an external service
// (e.g., ext_proc). It is stored in the Blackboard, keyed by the server's
// key, so that it is shared across data plane RPCs and config updates.
class XdsSideChannel final : public Blackboard::Entry {
 public:
  static UniqueTypeName Type() {
    return GRPC_UNIQUE_TYPE_NAME_HERE("xds_side_channel");
  }

  XdsSideChannel(GrpcXdsServerTarget server,
                 RefCountedPtr<XdsTransport> transport);
  ~XdsSideChannel() override;

  const GrpcXdsServerTarget& server() const { return server_; }
  RefCountedPtr<XdsTransport> transport() const { return transport_; }

 private:
  GrpcXdsServerTarget server_;
  RefCountedPtr<XdsTransport> transport_;
};

}  // namespace grpc_core

#endif  // GRPC_SRC_CORE_XDS_GRPC_XDS_SIDE_CHANNEL_H
