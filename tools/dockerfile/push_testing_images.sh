#!/bin/bash
# Copyright 2016 gRPC authors.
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
#
# Builds selected testing docker images and pushes them to artifact registry.
# NOTE: These images are not intended to be used by gRPC end users,
# they simply provide an easily reproducible environment for running gRPC
# tests.

set -e

cd $(dirname $0)/../..

# Recognized env variables that can be used as params.
#  LOCAL_ONLY_MODE: if set (e.g. LOCAL_ONLY_MODE=true), script will only operate locally and it won't query artifact registry and won't upload to it.
#  CHECK_MODE: if set, the script will check that all the .current_version files are up-to-date (used by sanity tests).
#  SKIP_UPLOAD: if set, script won't push docker images it built to artifact registry.
#  HOST_ARCH_ONLY: if set, script will build docker images with the same architecture as the machine running the script.
#  ALWAYS_BUILD: if set, script will build docker images all the time.
#  KEEP_GOING: if set, script will not stop in case of docker error
#  MAX_CONCURRENCY: if set, specifies the number of concurrent docker builds (default: 8)
#  DOCKER_BUILD_ATTEMPTS: if set, specifies the max number of 'docker build' attempts per image, to retry transient failures (default: 1)

MAX_CONCURRENCY=${MAX_CONCURRENCY:-8}
DOCKER_BUILD_ATTEMPTS=${DOCKER_BUILD_ATTEMPTS:-1}
if ! [[ "${DOCKER_BUILD_ATTEMPTS}" =~ ^[1-9][0-9]*$ ]]; then
  echo "Error: DOCKER_BUILD_ATTEMPTS must be a positive integer, got '${DOCKER_BUILD_ATTEMPTS}'." >&2
  exit 1
fi

# How to configure docker before running this script for the first time:
# Configure docker:
# $ gcloud auth configure-docker us-docker.pkg.dev
# Login with gcloud:
# $ gcloud auth login

# Various check that the environment is setup correctly.
# The environment checks are skipped when running as a sanity check on CI.
if [ "${CHECK_MODE}" == "" ]
then
  # Check that docker is installed and sudoless docker works.
  docker run --rm debian:11 bash -c 'echo "sudoless docker run works!"' || \
      (echo "Error: docker not installed or sudoless docker doesn't work?" && exit 1)

  if [ "${HOST_ARCH_ONLY}" == "" ]; then
    # Some of the images we build are for arm64 architecture and the easiest
    # way of allowing them to build locally on x64 machine is to use
    # qemu binfmt-misc hook that automatically runs arm64 binaries under
    # an emulator.
    # Perform a check that "qemu-user-static" with binfmt-misc hook
    # is installed, to give an early warning (otherwise building arm64 images won't work)
    docker run --rm --platform=linux/arm64 arm64v8/debian:11 bash -c 'echo "able to run arm64 docker images with an emulator!"' || \
        (echo "Error: can't run arm64 images under an emulator. Have you run 'sudo apt-get install qemu-user-static'?" && exit 1)
  fi
fi

ARTIFACT_REGISTRY_PREFIX=us-docker.pkg.dev/grpc-testing/testing-images-public

# all dockerfile definitions we use for testing and for which we push an image to the registry
ALL_DOCKERFILE_DIRS=(
  tools/dockerfile/test/*
  tools/dockerfile/grpc_artifact_*
  tools/dockerfile/interoptest/*
  tools/dockerfile/distribtest/*
  third_party/rake-compiler-dock/*
)

# These Docker directories contain obsolete images that cannot be built.
# They are excluded from build processes, but the Dockerfiles are retained for archival purposes.
EXCLUDE_DIRS=(
  tools/dockerfile/distribtest/csharp_debian11_x64
  tools/dockerfile/distribtest/csharp_dotnet31_x64
  tools/dockerfile/distribtest/csharp_dotnet5_x64
  tools/dockerfile/interoptest/grpc_interop_go1.8
  tools/dockerfile/interoptest/grpc_interop_go1.11
  tools/dockerfile/interoptest/grpc_interop_go1.16 # uses debian bullseye
  tools/dockerfile/test/csharp_debian11_arm64
  tools/dockerfile/test/csharp_debian11_x64
)

# a list of docker directories that are based on ARM64 base images
ARM_DOCKERFILE_DIRS=(
  tools/dockerfile/distribtest/python_alpine_aarch64
  tools/dockerfile/distribtest/python_python310_bookworm_aarch64
  tools/dockerfile/grpc_artifact_python_manylinux2014_aarch64
  tools/dockerfile/grpc_artifact_python_musllinux_1_2_aarch64
  tools/dockerfile/test/bazel_arm64
  tools/dockerfile/test/php8_debian12_arm64
  tools/dockerfile/test/python_debian13_default_arm64
  tools/dockerfile/test/ruby_debian12_arm64
)

CHECK_FAILED=""

if [ "${CHECK_MODE}" != "" ]
then
  # Check that there are no stale .current_version files (for which the corresponding
  # dockerfile_dir doesn't exist anymore).
  for CURRENTVERSION_FILE in $(find tools/ third_party/rake-compiler-dock -name '*.current_version')
  do
    DOCKERFILE_DIR="$(echo ${CURRENTVERSION_FILE} | sed 's/.current_version$//')"
    if [ ! -e "${DOCKERFILE_DIR}/Dockerfile" ]
    then
       echo "Found that ${DOCKERFILE_DIR} has '.current_version' file but there is no corresponding Dockerfile."
       echo "Should the ${CURRENTVERSION_FILE} file be deleted?"
       CHECK_FAILED=true
    fi
  done
fi

# Create a directory for storing logs
mkdir -p reports

FAILED_DIR=$(mktemp -d)

# Function to build and push a single Docker image
process_dockerfile() {
  local DOCKERFILE_DIR=$1
  local DOCKER_IMAGE_NAME=$(basename $DOCKERFILE_DIR)
  local DOCKER_IMAGE_TAG=$(sha1sum $DOCKERFILE_DIR/Dockerfile | cut -f1 -d\ )

  echo "* Visiting ${DOCKERFILE_DIR}"

  # if HOST_ARCH_ONLY is set, skip if the docker image's arthiecture doesn't match with the host architecture
  if [ "${HOST_ARCH_ONLY}" != "" ]; then
    [[ "$(uname -m)" == aarch64 ]] && local is_host_arm=1 || local is_host_arm=0
    local is_docker_for_arm=0
    local ARM_DOCKERFILE_DIR_ITEM
    for ARM_DOCKERFILE_DIR_ITEM in "${ARM_DOCKERFILE_DIRS[@]}"; do
      if [ "$DOCKERFILE_DIR" == "$ARM_DOCKERFILE_DIR_ITEM" ]; then
        is_docker_for_arm=1
        break
      fi
    done
    if [ "$is_host_arm" != "$is_docker_for_arm" ]; then
      echo "Skipped due to the different architecture:" ${DOCKER_IMAGE_NAME}
      return 0
    fi
  fi

  if [[ -z "${LOCAL_ONLY_MODE}" && -z "${ALWAYS_BUILD}" ]]
  then
    # value obtained here corresponds to the "RepoDigests" from "docker image inspect", but without the need to actually pull the image
    local DOCKER_IMAGE_DIGEST_REMOTE=$(gcloud artifacts docker images describe "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}" --format=json | jq -r '.image_summary.digest')

    if [ "${DOCKER_IMAGE_DIGEST_REMOTE}" != "" ]
    then
      # skip building the image if it already exists in the destination registry
      echo "Docker image ${DOCKER_IMAGE_NAME} already exists in artifact registry at the right version (tag ${DOCKER_IMAGE_TAG})."

      local VERSION_FILE_OUT_OF_DATE=""
      grep "^${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}@${DOCKER_IMAGE_DIGEST_REMOTE}$" ${DOCKERFILE_DIR}.current_version >/dev/null || VERSION_FILE_OUT_OF_DATE="true"

      if [ "${VERSION_FILE_OUT_OF_DATE}" == "" ]
      then
        echo "Version file for ${DOCKER_IMAGE_NAME} is in sync with info from artifact registry."
        return 0
      fi

      if [ "${CHECK_MODE}" != "" ]
      then
        echo "CHECK FAILED: Version file ${DOCKERFILE_DIR}.current_version is not in sync with info from artifact registry."
        echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/CHECK_FAILED_${DOCKER_IMAGE_NAME}"
        return 1
      fi

      # update info on what we consider to be the current version of the docker image (which will be used to run tests)
      # we consider the sha256 image digest info from the artifact registry to be the canonical one
      echo -n "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}@${DOCKER_IMAGE_DIGEST_REMOTE}" >${DOCKERFILE_DIR}.current_version

      return 0
    fi

    if [ "${CHECK_MODE}" != "" ]
    then
      echo "CHECK FAILED: Docker image ${DOCKER_IMAGE_NAME} not found in artifact registry."
      echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/CHECK_FAILED_${DOCKER_IMAGE_NAME}"
      return 1
    fi

  else
    echo "Skipped querying artifact registry (running in local-only mode)."
  fi

  # if the .current_version file doesn't exist or it doesn't contain the right SHA checksum,
  # it is out of date and we will need to rebuild the docker image locally.
  local LOCAL_BUILD_REQUIRED=""
  grep "^${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}@sha256:.*$" ${DOCKERFILE_DIR}.current_version >/dev/null || LOCAL_BUILD_REQUIRED=true

  # If the current version file has contains SHA checksum, but not the remote image digest,
  # it means the locally-built image hasn't been pushed to artifact registry yet.
  local DIGEST_MISSING_IN_CURRENT_VERSION_FILE=""
  grep "^${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}$" ${DOCKERFILE_DIR}.current_version >/dev/null && DIGEST_MISSING_IN_CURRENT_VERSION_FILE=true

  if [ "${LOCAL_BUILD_REQUIRED}" == "" ]
  then
    if [ "${ALWAYS_BUILD}" == "" ]; then
      echo "Dockerfile for ${DOCKER_IMAGE_NAME} hasn't changed. Will skip 'docker build'."
      return 0
    else
      echo "Dockerfile for ${DOCKER_IMAGE_NAME} hasn't changed but will do 'docker build' anyway."
    fi
  fi

  if [ "${CHECK_MODE}" != "" ] && [ "${DIGEST_MISSING_IN_CURRENT_VERSION_FILE}" != "" ]
  then
    echo "CHECK FAILED: Dockerfile for ${DOCKER_IMAGE_NAME} has changed and was built locally, but looks like it hasn't been pushed."
    echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/CHECK_FAILED_${DOCKER_IMAGE_NAME}"
    return 1
  fi
  if [ "${CHECK_MODE}" != "" ]
  then
    echo "CHECK FAILED: Dockerfile for ${DOCKER_IMAGE_NAME} has changed, but the ${DOCKERFILE_DIR}.current_version is not up to date."
    echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/CHECK_FAILED_${DOCKER_IMAGE_NAME}"
    return 1
  fi

  echo "Running 'docker build' for ${DOCKER_IMAGE_NAME}"
  echo "=========="
  # Building a docker image with two tags;
  # - one for image identification based on Dockerfile hash
  # - one to exclude it from the GCP Vulnerability Scanner
  # Failed builds are retried (up to DOCKER_BUILD_ATTEMPTS) with exponential
  # backoff (30s, 60s, ..., capped at 300s) to ride out transient network
  # errors (e.g. apt mirror timeouts).
  local docker_exit_code
  local backoff_seconds=30
  local attempt=1
  local cache_flags=()
  if [ -n "${ALWAYS_BUILD}" ]; then
    cache_flags=(--no-cache --pull)
  fi
  while true; do
    docker_exit_code=0
    docker build \
      "${cache_flags[@]}" \
      -t "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}" \
      -t "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:infrastructure-public-image-${DOCKER_IMAGE_TAG}" \
      "${DOCKERFILE_DIR}" || docker_exit_code=$?
    # Don't retry on success, on the last attempt, when interrupted by a signal
    # (exit code >= 128) or when another build has already stopped the run.
    if [ "${docker_exit_code}" -eq 0 ] \
        || [ "${attempt}" -ge "${DOCKER_BUILD_ATTEMPTS}" ] \
        || [ "${docker_exit_code}" -ge 128 ] \
        || [ -e "${FAILED_DIR}/STOP" ]; then
      break
    fi
    echo "'docker build' for ${DOCKER_IMAGE_NAME} failed (attempt ${attempt}/${DOCKER_BUILD_ATTEMPTS}, exit code ${docker_exit_code}), retrying in ${backoff_seconds}s..."
    sleep "${backoff_seconds}"
    if [ -e "${FAILED_DIR}/STOP" ]; then
      break
    fi
    # Reuse the layers built by the previous attempt so that only the failed
    # step runs again. Keep --pull: if the base image changed (or the previous
    # pull failed), stale cached layers are invalidated.
    if [ -n "${ALWAYS_BUILD}" ]; then
      cache_flags=(--pull)
    fi
    backoff_seconds=$((backoff_seconds * 2))
    if [ "${backoff_seconds}" -gt 300 ]; then
      backoff_seconds=300
    fi
    attempt=$((attempt + 1))
  done
  if [ "${docker_exit_code}" -ne 0 ]; then
    if [ -z "${KEEP_GOING}" ]; then
      touch "${FAILED_DIR}/STOP"
      echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/FATAL_${DOCKER_IMAGE_NAME}"
      exit "${docker_exit_code}"
    else
      echo "${DOCKER_IMAGE_NAME}" > "${FAILED_DIR}/${DOCKER_IMAGE_NAME}"
      return 1
    fi
  fi
  echo "=========="

  # After building the docker image locally, we don't know the image's RepoDigest (which is distinct from image's "Id" digest) yet
  # so we can only update the .current_version file with the image tag (which will be enough for running tests under docker locally).
  # The .current_version file will be updated with both tag and SHA256 repo digest later, once we actually push it.
  # See b/278226801 for context.
  echo -n "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}" >${DOCKERFILE_DIR}.current_version

  if [ "${SKIP_UPLOAD}" == "" ] && [ "${LOCAL_ONLY_MODE}" == "" ]
  then
    docker push ${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}
    docker push ${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:infrastructure-public-image-${DOCKER_IMAGE_TAG}

    # After successful push, the image's RepoDigest info will become available in "docker image inspect",
    # so we update the .current_version file with the repo digest.
    local DOCKER_IMAGE_DIGEST_REMOTE_AFTER_PUSH=$(docker image inspect "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}" | jq -e -r ".[0].RepoDigests[] | select(contains(\"${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}@\"))" | sed 's/^.*@sha256:/sha256:/')
    echo -n "${ARTIFACT_REGISTRY_PREFIX}/${DOCKER_IMAGE_NAME}:${DOCKER_IMAGE_TAG}@${DOCKER_IMAGE_DIGEST_REMOTE_AFTER_PUSH}" >${DOCKERFILE_DIR}.current_version
  fi
}

# Run builds in parallel
for DOCKERFILE_DIR in "${ALL_DOCKERFILE_DIRS[@]}"
do
  if [ -e "${FAILED_DIR}/STOP" ]; then
    break
  fi

  # Only process directories
  if [ ! -d "${DOCKERFILE_DIR}" ]; then
    continue
  fi

  # Check if it contains Dockerfile
  if [ ! -e "${DOCKERFILE_DIR}/Dockerfile" ]; then
    continue
  fi

  # Skip if DOCKERFILE_DIR is in EXCLUDE_DIRS
  exclude=false
  for exclude_dir in "${EXCLUDE_DIRS[@]}"; do
    if [[ "$DOCKERFILE_DIR" == "$exclude_dir" ]]; then
      exclude=true
      break
    fi
  done
  if $exclude; then
    continue
  fi

  DOCKER_IMAGE_NAME=$(basename "$DOCKERFILE_DIR")
  LOG_FILE="reports/${DOCKERFILE_DIR}/sponge_log.log"

  mkdir -p "reports/${DOCKERFILE_DIR}"

  echo "Starting build for ${DOCKER_IMAGE_NAME} (Logs: ${LOG_FILE})..."

  (
    set -e
    START_TIME=$SECONDS
    if process_dockerfile "${DOCKERFILE_DIR}" > "${LOG_FILE}" 2>&1; then
      echo "SUCCESS: Build for ${DOCKER_IMAGE_NAME} finished (took $((SECONDS - START_TIME))s)."
    else
      echo "FAILED: Build for ${DOCKER_IMAGE_NAME} failed (took $((SECONDS - START_TIME))s)! (Check ${LOG_FILE})"
      if [ -z "${KEEP_GOING}" ]; then
        touch "${FAILED_DIR}/STOP"
      fi
    fi
  ) &

  # Limit concurrency
  while [ $(jobs -p | wc -l) -ge "$MAX_CONCURRENCY" ]; do
    if [ -e "${FAILED_DIR}/STOP" ]; then
      break 2
    fi
    sleep 1
  done
done

# Wait for all background jobs to finish
wait

failed_docker_list=()
if [ -d "${FAILED_DIR}" ]; then
  for failed_file in "${FAILED_DIR}"/*; do
    if [ -e "$failed_file" ]; then
      filename=$(basename "$failed_file")
      if [[ "$filename" == "STOP" ]]; then
        continue
      fi
      if [[ $filename == CHECK_FAILED_* ]]; then
        CHECK_FAILED=true
      else
        failed_docker_list+=("${filename#FATAL_}")
      fi
    fi
  done
  rm -rf "${FAILED_DIR}"
fi

if [ ${#failed_docker_list[@]} -gt 0 ]; then
  echo "Failed docker list"
  echo "=================="
  for item in "${failed_docker_list[@]}"; do
    echo "- $item"
  done
  echo "=================="
  exit 1
fi

if [ "${CHECK_MODE}" != "" ]
then
    # Check that dockerimage_current_versions.bzl is up to date.
    CHECK_MODE="${CHECK_MODE}" tools/bazelify_tests/generate_dockerimage_current_versions_bzl.sh || CHECK_FAILED=true
else
    # Regenerate dockerimage_current_versions.bzl
    tools/bazelify_tests/generate_dockerimage_current_versions_bzl.sh
fi

if [ "${CHECK_FAILED}" != "" ]
then
  echo "ERROR: Some checks have failed."
  exit 1
fi

echo "All done."
