# Copyright 2024 gRPC authors.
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
"""Buildgen python version plugin

This parses the list of supported python versions from the yaml build file, and
creates custom strings for the minimum and maximum supported python versions.
It also validates the list of stable ABI (abi3) python versions.

Keep in sync with ExpandSupportedPythonVersions() in
tools/artifact_gen/metadata_for_wrapped_languages.cc.
"""


def _validate_stable_abi_python_versions(
    supported_python_versions, stable_abi_python_versions
):
    """Checks stable_abi_python_versions against supported_python_versions.

    A stable ABI (abi3) wheel built for CPython 3.X works on 3.X and every later
    version, so the oldest supported version always needs one. The list must
    also be in the same (ascending) order as supported_python_versions.
    """
    if not stable_abi_python_versions:
        raise ValueError(
            "settings.stable_abi_python_versions must be a non-empty list"
        )
    if stable_abi_python_versions[0] != supported_python_versions[0]:
        raise ValueError(
            "settings.stable_abi_python_versions must start with the minimum "
            "supported Python version %s" % supported_python_versions[0]
        )
    next_index = 0
    for version in stable_abi_python_versions:
        try:
            next_index = (
                supported_python_versions.index(version, next_index) + 1
            )
        except ValueError:
            raise ValueError(
                "Python %s in settings.stable_abi_python_versions is either "
                "not listed in settings.supported_python_versions or out of "
                "order" % version
            )


def mako_plugin(dictionary):
    """Expand python versions:
    - derive min_python_version and max_python_version from
      supported_python_versions
    - validate stable_abi_python_versions
    """

    settings = dictionary["settings"]

    supported_python_versions = settings["supported_python_versions"]
    settings["min_python_version"] = supported_python_versions[0]
    settings["max_python_version"] = supported_python_versions[-1]

    _validate_stable_abi_python_versions(
        supported_python_versions,
        settings.get("stable_abi_python_versions"),
    )
