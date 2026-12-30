#!/usr/bin/env bash
# Copyright 2022 gRPC authors.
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

## xDS test server/client Docker images
readonly IMAGE_REPO="us-docker.pkg.dev/grpc-testing/psm-interop"

# Select the extreme versions common to all six images in the last ten
# minor releases. Not every language ships every minor version. In particular,
# when the latest is v1.86.x, C++ has no v1.77.x, so start at v1.78.x.
select_branches() {
  if [[ -z "${LATEST_BRANCH:-}" || -z "${OLDEST_BRANCH:-}" ]]; then
    local image tags tag minor
    local -a counts=()
    local latest=-1 oldest=-1
    for image in {cpp,go,java}-{server,client}; do
      tags=$(gcloud container images list-tags "${IMAGE_REPO}/${image}" \
        --filter='tags~v1\.\d+\.x' --flatten='tags[]' --format='value(tags)') || return 1
      # Count each release at most once per image. The listing can also
      # include commit hashes and other tags on the same digest.
      while IFS= read -r tag; do
        [[ "$tag" =~ ^v1\.(0|[1-9][0-9]*)\.x$ ]] || continue
        minor=${BASH_REMATCH[1]}
        counts[minor]=$(( ${counts[minor]:-0} + 1 ))
      done < <(sort -u <<< "$tags")
    done
    for minor in "${!counts[@]}"; do
      if (( counts[minor] == 6 && minor > latest )); then
        latest=$minor
      fi
    done
    if [[ -n "${LATEST_BRANCH:-}" ]]; then
      if [[ ! "$LATEST_BRANCH" =~ ^v1\.([1-9][0-9]*)\.x$ ]]; then
        echo "Set OLDEST_BRANCH too for a custom LATEST_BRANCH" >&2
        return 1
      fi
      latest=${BASH_REMATCH[1]}
    fi
    for minor in "${!counts[@]}"; do
      if (( counts[minor] == 6 && minor >= latest - 9 && minor < latest &&
            (oldest < 0 || minor < oldest) )); then
        oldest=$minor
      fi
    done
    if (( latest < 0 )) || [[ -z "${OLDEST_BRANCH:-}" && $oldest -lt 0 ]]; then
      echo "Not enough common image tags in the release window" >&2
      return 1
    fi
    LATEST_BRANCH=${LATEST_BRANCH:-v1.$latest.x}
    OLDEST_BRANCH=${OLDEST_BRANCH:-v1.$oldest.x}
  fi
  if [[ "$LATEST_BRANCH" == "$OLDEST_BRANCH" ]]; then
    echo "LATEST_BRANCH and OLDEST_BRANCH must be distinct" >&2
    return 1
  fi
}

#######################################
# Executes the test case
# Globals:
#   TEST_DRIVER_FLAGFILE: Relative path to test driver flagfile
#   KUBE_CONTEXT: The name of kubectl context with GKE cluster access
#   TEST_XML_OUTPUT_DIR: Output directory for the test xUnit XML report
#   SERVER_IMAGE_NAME: Test server Docker image name
#   CLIENT_IMAGE_NAME: Test client Docker image name
#   GIT_COMMIT: SHA-1 of git commit being built
#   TESTING_VERSION: version branch under test: used by the framework to determine the supported PSM
#                    features.
# Arguments:
#   Test case name
# Outputs:
#   Writes the output of test execution to stdout, stderr
#   Test xUnit report to ${TEST_XML_OUTPUT_DIR}/${test_name}/sponge_log.xml
#######################################
run_test() {
  if [ "$#" -ne 6 ]; then
    echo "Usage: run_test client_lang client_branch server_lang server_branch cl-branch-fixed srv-branch-fixed" >&2
    return 1
  fi
  # Test driver usage:
  # https://github.com/grpc/psm-interop#basic-usage
  local client_lang="$1"
  local client_branch="$2"
  local server_lang="$3"
  local server_branch="$4"
  local client_branch_fixed="$5"
  local server_branch_fixed="$6"
  local server_image_name="${IMAGE_REPO}/${server_lang}-server"
  local client_image_name="${IMAGE_REPO}/${client_lang}-client"

  # A missing image fails this pair, not the rest of the matrix. Bash's
  # ${var:?} exits the entire script even when run_test is called in an if.
  local tags
  local server_image_name_tag="${server_image_name}:${server_branch}"
  local client_image_name_tag="${client_image_name}:${client_branch}"
  tags=$(gcloud_gcr_list_image_tags "$server_image_name" "$server_branch") || return 1
  if [[ -z "$tags" ]]; then
    echo "Server image not found: $server_image_name_tag" >&2
    return 1
  fi
  echo "$tags"
  tags=$(gcloud_gcr_list_image_tags "$client_image_name" "$client_branch") || return 1
  if [[ -z "$tags" ]]; then
    echo "Client image not found: $client_image_name_tag" >&2
    return 1
  fi
  echo "$tags"

  local out_dir="${TEST_XML_OUTPUT_DIR}/${client_branch_fixed}-${server_branch_fixed}/${client_lang}-${server_lang}"
  mkdir -pv "${out_dir}" || return 1
  set -x
  echo "Client branch='${client_branch}', Server branch='${server_branch}'" > "${out_dir}/sponge_log.log"
  python -m "tests.security_test" \
    --flagfile="${TEST_DRIVER_FLAGFILE}" \
    --kube_context="${KUBE_CONTEXT}" \
    --server_image="${server_image_name_tag}" \
    --client_image="${client_image_name_tag}" \
    --testing_version="${TESTING_VERSION}" \
    --nocheck_local_certs \
    --force_cleanup \
    --collect_app_logs \
    --log_dir="${out_dir}" \
    --xml_output_file="${out_dir}/sponge_log.xml" \
    |& tee -a "${out_dir}/sponge_log.log"
}
