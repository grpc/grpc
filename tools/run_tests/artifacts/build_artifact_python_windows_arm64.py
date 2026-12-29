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
"""Cross-compile grpcio for Windows ARM64 from an x64 CPython environment.

Run at the repository root with submodules initialized, the Python build
requirements installed, and the VS x64_arm64 developer prompt active:

    python tools/run_tests/artifacts/build_artifact_python_windows_arm64.py TARGET

TARGET is the tools directory of the pythonarm64 NuGet package matching
the host Python major/minor version. Only the host interpreter is executed.
Use a short checkout path to stay within MSVC path limits. The validated
wheel goes to ARTIFACTS_OUT (default: dist).
"""

import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import sysconfig
import tempfile
import zipfile


def _check_wheel(wheel, suffix):
    """Check the extension itself, since wheel tags alone can be overridden."""
    abi = suffix.split("-")[0].lstrip(".")
    tag = f"{abi.removesuffix('t')}-{abi}-win_arm64"
    if not wheel.name.endswith(f"-{tag}.whl"):
        raise ValueError(f"Unexpected wheel tag: {wheel.name}")
    with zipfile.ZipFile(wheel) as archive:
        (metadata,) = (
            n for n in archive.namelist() if n.endswith(".dist-info/WHEEL")
        )
        tags = [
            line
            for line in archive.read(metadata).decode().splitlines()
            if line.startswith("Tag:")
        ]
        if tags != [f"Tag: {tag}"]:
            raise ValueError(f"Unexpected wheel metadata: {tags}")
        extensions = [n for n in archive.namelist() if n.endswith(".pyd")]
        if extensions != ["grpc/_cython/cygrpc" + suffix]:
            raise ValueError(f"Unexpected extensions: {extensions}")
        with archive.open(extensions[0]) as binary:
            if binary.read(2) != b"MZ":
                raise ValueError("Missing DOS header")
            binary.seek(0x3C)
            pointer = binary.read(4)
            if len(pointer) != 4:
                raise ValueError("Truncated DOS header")
            (offset,) = struct.unpack("<I", pointer)
            binary.seek(offset)
            # PE signature followed by IMAGE_FILE_MACHINE_ARM64.
            if binary.read(6) != b"PE\0\0\x64\xaa":
                raise ValueError("Expected an ARM64 PE extension")


def _write_build_config(config, work, target):
    # MSVC appends Release and the source tree to each object path. Keep
    # the temporary path short, even for deeply nested generated sources.
    config.write_text(
        "[build]\n"
        "plat_name=win-arm64\n"
        f"build_base={work / 'b'}\n"
        "[build_ext]\n"
        f"build_temp={work.name}/o\n"
        "inplace=0\n"
        f"include_dirs={target / 'include'}\n"
        f"library_dirs={target / 'libs'}\n"
        "[bdist_wheel]\n"
        "plat_name=win_arm64\n",
        encoding="utf-8",
    )


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("target", type=Path)
    target = parser.parse_args().target.resolve()
    if (
        sysconfig.get_platform() != "win-amd64"
        or sys.implementation.name != "cpython"
    ):
        parser.error("Run with x64 CPython on Windows")
    if os.getenv("VSCMD_ARG_TGT_ARCH", "").lower() != "arm64":
        parser.error("Run vcvarsall.bat x64_arm64 before building")
    host_suffix = sysconfig.get_config_var("EXT_SUFFIX")
    suffix = host_suffix.replace("win_amd64", "win_arm64")
    if suffix == host_suffix or not suffix.startswith(".cp"):
        parser.error(f"Unsupported extension suffix: {host_suffix}")
    abi = suffix.split("-")[0].removeprefix(".cp")
    for path in (target / "include/Python.h", target / f"libs/python{abi}.lib"):
        if not path.is_file():
            parser.error(f"Missing ARM64 Python development file: {path}")

    with tempfile.TemporaryDirectory(dir=".") as tmp:
        work = Path(tmp).resolve()
        config = work / "cross.cfg"
        # Put the target headers and import library before the host defaults.
        _write_build_config(config, work, target)
        env = dict(
            os.environ,
            DISTUTILS_USE_SDK="1",
            DIST_EXTRA_CONFIG=str(config),
            GRPC_PYTHON_BUILD_WITH_CYTHON="1",
            GRPC_PYTHON_OVERRIDE_EXT_SUFFIX=suffix,
        )
        subprocess.run(
            [
                sys.executable,
                "-m",
                "build",
                "--no-isolation",
                "--wheel",
                "--outdir",
                str(work),
            ],
            env=env,
            check=True,
        )
        (wheel,) = work.glob("grpcio-*.whl")
        _check_wheel(wheel, suffix)
        out = Path(os.getenv("ARTIFACTS_OUT", "dist"))
        out.mkdir(parents=True, exist_ok=True)
        shutil.copy2(wheel, out)


if __name__ == "__main__":
    main()
