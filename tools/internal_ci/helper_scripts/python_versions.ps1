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

# AUTO-GENERATED FROM `$REPO_ROOT/templates/tools/internal_ci/helper_scripts/python_versions.ps1.inja`!!!
# To change these versions, edit `settings` in build_handwritten.yaml and run
# tools/buildgen/generate_projects.sh.

# CPython versions used by gRPC Python CI and artifact builds (Windows).
# Dot-source this file:
#   . "$PSScriptRoot\python_versions.ps1"

# Every CPython version gRPC Python supports and tests against.
$SupportedPythonVersions = @("3.10", "3.11", "3.12", "3.13", "3.14", "3.15")

$MinPythonVersion = "3.10"
$MaxPythonVersion = "3.15"

# CPython versions used to build stable ABI (abi3) wheels.
$StableAbiPythonVersions = @("3.10", "3.12")
