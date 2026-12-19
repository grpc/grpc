# Copyright 2018 gRPC authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

cdef extern from *:
    """
    static inline int _grpc_enable_fork_support_default() {
    #ifdef GRPC_ENABLE_FORK_SUPPORT
    #ifdef GRPC_ENABLE_FORK_SUPPORT_DEFAULT
      return (GRPC_ENABLE_FORK_SUPPORT_DEFAULT) ? 1 : 0;
    #else
      return 1;
    #endif
    #else
      return 0;
    #endif
    }
    """
    bint _grpc_enable_fork_support_default() noexcept nogil


cdef void __prefork() noexcept nogil


cdef void __postfork_parent() noexcept nogil


cdef void __postfork_child() noexcept nogil
