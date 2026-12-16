# Copyright 2026 gRPC authors.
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

option(gRPC_MSVC_CONTROL_FLOW_GUARD "Enable MSVC Control Flow Guard (/guard:cf)" OFF)

if(gRPC_MSVC_CONTROL_FLOW_GUARD)
  # /guard:cf is incompatible with /ZI (Edit and Continue debug info);
  # replace /ZI with /Zi if present.
  foreach(flag_var
    CMAKE_C_FLAGS CMAKE_C_FLAGS_DEBUG CMAKE_C_FLAGS_RELEASE
    CMAKE_C_FLAGS_MINSIZEREL CMAKE_C_FLAGS_RELWITHDEBINFO
    CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE
    CMAKE_CXX_FLAGS_MINSIZEREL CMAKE_CXX_FLAGS_RELWITHDEBINFO)

    if(${flag_var} MATCHES "[/-]ZI([ \t]|$)")
      string(REGEX REPLACE "[/-]ZI([ \t]|$)" "/Zi\\1" ${flag_var} "${${flag_var}}")
    endif()
  endforeach()

  if(NOT CMAKE_C_FLAGS MATCHES "[/-]guard:cf([ \t]|$)")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /guard:cf")
  endif()
  if(NOT CMAKE_CXX_FLAGS MATCHES "[/-]guard:cf([ \t]|$)")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /guard:cf")
  endif()

  # /GUARD:CF is incompatible with incremental linking (/INCREMENTAL);
  # switch to /INCREMENTAL:NO while preserving /debug for PDB generation.
  foreach(flag_var
    CMAKE_EXE_LINKER_FLAGS CMAKE_EXE_LINKER_FLAGS_DEBUG
    CMAKE_EXE_LINKER_FLAGS_RELEASE CMAKE_EXE_LINKER_FLAGS_MINSIZEREL
    CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO
    CMAKE_SHARED_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS_DEBUG
    CMAKE_SHARED_LINKER_FLAGS_RELEASE CMAKE_SHARED_LINKER_FLAGS_MINSIZEREL
    CMAKE_SHARED_LINKER_FLAGS_RELWITHDEBINFO
    CMAKE_MODULE_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS_DEBUG
    CMAKE_MODULE_LINKER_FLAGS_RELEASE CMAKE_MODULE_LINKER_FLAGS_MINSIZEREL
    CMAKE_MODULE_LINKER_FLAGS_RELWITHDEBINFO)

    if(${flag_var} MATCHES "[/-]INCREMENTAL(:YES)?([ \t]|$)")
      string(REGEX REPLACE "[/-]INCREMENTAL(:YES)?([ \t]|$)" "/INCREMENTAL:NO\\2" ${flag_var} "${${flag_var}}")
    endif()
  endforeach()

  foreach(flag_var
    CMAKE_EXE_LINKER_FLAGS CMAKE_SHARED_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS)

    if(NOT ${flag_var} MATCHES "[/-][Gg][Uu][Aa][Rr][Dd]:[Cc][Ff]([ \t]|$)")
      set(${flag_var} "${${flag_var}} /GUARD:CF")
    endif()
    if(NOT ${flag_var} MATCHES "[/-][Dd][Yy][Nn][Aa][Mm][Ii][Cc][Bb][Aa][Ss][Ee]([ \t]|$)")
      set(${flag_var} "${${flag_var}} /DYNAMICBASE")
    endif()
  endforeach()
endif()
