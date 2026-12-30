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
"""Tests for Windows ARM64 artifact checks, runnable on any platform."""

import configparser
from pathlib import Path
import struct
import tempfile
import unittest
import zipfile

import build_artifact_python_windows_arm64 as builder


class WheelTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.wheel = Path(temp.name) / "grpcio-1.0-cp312-cp312-win_arm64.whl"
        self.suffix = ".cp312-win_arm64.pyd"

    def _write_wheel(
        self, machine, extra_extension=False, platform="win_arm64"
    ):
        header = bytearray(128)
        header[:2] = b"MZ"
        struct.pack_into("<I", header, 0x3C, len(header))
        header.extend(struct.pack("<4sH", b"PE\0\0", machine))
        with zipfile.ZipFile(self.wheel, "w") as archive:
            archive.writestr(
                "grpcio-1.0.dist-info/WHEEL", f"Tag: cp312-cp312-{platform}\n"
            )
            archive.writestr("grpc/_cython/cygrpc" + self.suffix, header)
            if extra_extension:
                archive.writestr("grpc/_cython/cygrpc.cp312-win_amd64.pyd", b"")

    def test_arm64(self):
        self._write_wheel(0xAA64)
        builder._check_wheel(self.wheel, self.suffix)

    def test_renamed_x64_binary(self):
        self._write_wheel(0x8664)
        with self.assertRaisesRegex(ValueError, "ARM64 PE"):
            builder._check_wheel(self.wheel, self.suffix)

    def test_mixed_build_directory(self):
        self._write_wheel(0xAA64, extra_extension=True)
        with self.assertRaisesRegex(ValueError, "extensions"):
            builder._check_wheel(self.wheel, self.suffix)

    def test_wrong_abi(self):
        self._write_wheel(0xAA64)
        with self.assertRaisesRegex(ValueError, "wheel tag"):
            builder._check_wheel(self.wheel, ".cp313-win_arm64.pyd")

    def test_mislabeled_metadata(self):
        self._write_wheel(0xAA64, platform="win_amd64")
        with self.assertRaisesRegex(ValueError, "metadata"):
            builder._check_wheel(self.wheel, self.suffix)


class BuildConfigTest(unittest.TestCase):
    def test_build_outputs_are_isolated(self):
        with tempfile.TemporaryDirectory() as temp:
            work = Path(temp).resolve()
            config = work / "cross.cfg"
            builder._write_build_config(config, work, Path("target"))

            parsed = configparser.ConfigParser()
            parsed.read(config)
            build_base = Path(parsed["build"]["build_base"])

            self.assertTrue(build_base.is_absolute())
            self.assertEqual(build_base, work / "b")
            temp_dir = Path(parsed["build_ext"]["build_temp"])
            self.assertEqual(work.parent / temp_dir, work / "o")
            self.assertEqual(parsed["build"]["plat_name"], "win-arm64")
            self.assertEqual(parsed["bdist_wheel"]["plat_name"], "win_arm64")


if __name__ == "__main__":
    unittest.main()
