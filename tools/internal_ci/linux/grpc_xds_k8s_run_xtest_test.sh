#!/usr/bin/env bash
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

# Offline regression tests for the shared cross-language and cross-branch runner.
set -euo pipefail
source "$(dirname "$0")/grpc_xds_k8s_run_xtest.sh"

gcloud() {
  local image=${4##*/}
  [[ "$image" != "${unavailable:-}" ]] || return 1
  printf '%s\n' master v1.101.x-preview v1.7.x v1.76.x v1.78.x v1.80.x v1.86.x
  if [[ "$image" != cpp-* ]]; then
    printf '%s\n' v1.77.x v1.79.x v1.87.x
  fi
  # A duplicated tag must not count for another missing image.
  if [[ "$image" != java-client ]]; then
    printf '%s\n' v1.88.x
  fi
  if [[ "$image" == cpp-server ]]; then
    printf '%s\n' v1.88.x
  fi
}

unset LATEST_BRANCH OLDEST_BRANCH
select_branches
[[ "$LATEST_BRANCH" == v1.86.x && "$OLDEST_BRANCH" == v1.78.x ]]

LATEST_BRANCH=v1.85.x
unset OLDEST_BRANCH
select_branches
[[ "$OLDEST_BRANCH" == v1.76.x ]]

unset LATEST_BRANCH
OLDEST_BRANCH=v1.80.x
select_branches
[[ "$LATEST_BRANCH" == v1.86.x && "$OLDEST_BRANCH" == v1.80.x ]]

# Explicit overrides require no registry discovery; errors must not silently
# select a different release if discovery is requested.
unavailable=java-client
select_branches
unset LATEST_BRANCH OLDEST_BRANCH
if select_branches; then exit 1; fi
unset unavailable
LATEST_BRANCH=v1.7.x
if select_branches; then exit 1; fi

# A bad pair must return to the caller rather than exit the whole shell.
gcloud_gcr_list_image_tags() {
  [[ "$1" != */go-server ]] || return 1
  if [[ "$2" != absent ]]; then echo "$2"; fi
}
if run_test cpp master cpp absent master oldest; then exit 1; fi
if run_test cpp absent java master oldest master; then exit 1; fi
if run_test cpp master go master master master; then exit 1; fi

echo 'Cross-test branch and image checks passed'
