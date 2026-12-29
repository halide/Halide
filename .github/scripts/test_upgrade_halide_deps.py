#!/usr/bin/env python3
# /// script
# requires-python = ">=3.12"
# dependencies = ["packaging>=24"]
# ///
"""Unit tests for .github/scripts/upgrade_halide_deps.py."""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from packaging.version import Version

sys.path.insert(0, str(Path(__file__).resolve().parent))
import upgrade_halide_deps as uhd

SAMPLE_ROOT_PYPROJECT = """\
[project]
name = "halide-workspace"
version = "0"

[tool.uv.workspace]
members = ["python_bindings/halide-bin"]

[tool.uv.sources]
halide-bin = { workspace = true }
halide-flatbuffers = { index = "halide" }
halide-wabt = { index = "halide" }
halide-llvm = { index = "halide" }
halide-v8 = [{ index = "halide", marker = "sys_platform == 'linux'" }]
halide-zlib = { index = "halide" }
numpy = { index = "pypi" }

[[tool.uv.index]]
name = "pypi"
url = "https://pypi.org/simple"
default = true

[[tool.uv.index]]
name = "halide"
url = "https://pypi.halide-lang.org/simple"
explicit = true
"""

SAMPLE_HALIDE_BIN_PYPROJECT = """\
[build-system]
requires = [
  "halide-flatbuffers==23.5.26",
  "halide-wabt==1.0.39; sys_platform != 'win32'",
  "scikit-build-core~=1.0.3",
  "setuptools-scm>=8.3.1",
]
build-backend = "scikit_build_core.build"

[project]
name = "halide-bin"
# Ensure strings in other sections are never touched:
description = "halide-flatbuffers==23.5.26"
"""

SAMPLE_LOCK_BEFORE = """\
version = 1

[[package]]
name = "halide-llvm"
version = "22.1.8"

[[package]]
name = "halide-llvm"
version = "23.1.6"

[[package]]
name = "halide-llvm"
version = "24.0.0.dev122887+gc01eb67c"

[[package]]
name = "halide-v8"
version = "12.4.254.21"

[[package]]
name = "halide-zlib"
version = "1.3.2"

[[package]]
name = "numpy"
version = "2.4.2"
"""

SAMPLE_LOCK_AFTER = """\
version = 1

[[package]]
name = "halide-llvm"
version = "22.1.8.post1"

[[package]]
name = "halide-llvm"
version = "23.1.8"

[[package]]
name = "halide-llvm"
version = "24.0.0.dev129371+gd3683467"

[[package]]
name = "halide-v8"
version = "12.4.254.21"

[[package]]
name = "halide-zlib"
version = "1.3.2"

[[package]]
name = "numpy"
version = "2.4.2"
"""


class UpgradeHalideDepsTest(unittest.TestCase):
    def test_load_halide_index_config(self) -> None:
        url, packages, members = uhd.load_halide_index_config(SAMPLE_ROOT_PYPROJECT)
        self.assertEqual(url, "https://pypi.halide-lang.org/simple")
        self.assertEqual(
            packages,
            {
                "halide-flatbuffers",
                "halide-llvm",
                "halide-v8",
                "halide-wabt",
                "halide-zlib",
            },
        )
        self.assertEqual(members, ["python_bindings/halide-bin"])

    def test_locked_versions(self) -> None:
        packages = {"halide-llvm", "halide-v8", "halide-zlib", "halide-flatbuffers"}
        versions = uhd.locked_versions(SAMPLE_LOCK_BEFORE, packages)
        self.assertEqual(
            versions,
            {
                "halide-llvm": ("22.1.8", "23.1.6", "24.0.0.dev122887+gc01eb67c"),
                "halide-v8": ("12.4.254.21",),
                "halide-zlib": ("1.3.2",),
            },
        )

    def test_build_system_pins(self) -> None:
        packages = {"halide-flatbuffers", "halide-wabt", "halide-llvm"}
        pins = uhd.build_system_pins(SAMPLE_HALIDE_BIN_PYPROJECT, packages)
        self.assertEqual(
            pins,
            {
                "halide-flatbuffers": ("halide-flatbuffers==23.5.26", "23.5.26"),
                "halide-wabt": (
                    "halide-wabt==1.0.39; sys_platform != 'win32'",
                    "1.0.39",
                ),
            },
        )

    def test_parse_wheel_versions(self) -> None:
        html = """\
        <html><body>
          <a href="https://example.com/halide_flatbuffers-23.5.26-py3-none-win_amd64.whl#sha256=abc">halide_flatbuffers-23.5.26-py3-none-win_amd64.whl</a>
          <a href="https://example.com/halide_flatbuffers-25.12.19-py3-none-macosx_11_0_arm64.whl">halide_flatbuffers-25.12.19-py3-none-macosx_11_0_arm64.whl</a>
          <a href="https://example.com/halide_flatbuffers-26.0.0rc1-py3-none-win_amd64.whl">halide_flatbuffers-26.0.0rc1-py3-none-win_amd64.whl</a>
          <a href="https://example.com/unrelated-99.0.0-py3-none-any.whl">unrelated-99.0.0-py3-none-any.whl</a>
        </body></html>
        """
        versions = uhd.parse_wheel_versions(html, "halide-flatbuffers")
        self.assertEqual(
            versions,
            [Version("23.5.26"), Version("25.12.19"), Version("26.0.0rc1")],
        )

    def test_select_latest_version_skips_prerelease_for_final_pin(self) -> None:
        candidates = [Version("23.5.26"), Version("25.12.19"), Version("26.0.0rc1")]
        self.assertEqual(uhd.select_latest_version("23.5.26", candidates), "25.12.19")
        self.assertIsNone(uhd.select_latest_version("25.12.19", candidates))
        self.assertEqual(
            uhd.select_latest_version("25.12.19rc1", candidates), "26.0.0rc1"
        )

    def test_update_build_system_requires_preserves_formatting_and_other_sections(
        self,
    ) -> None:
        updated = uhd.update_build_system_requires_text(
            SAMPLE_HALIDE_BIN_PYPROJECT,
            {
                "halide-flatbuffers": (
                    "halide-flatbuffers==23.5.26",
                    "23.5.26",
                    "25.12.19",
                ),
                "halide-wabt": (
                    "halide-wabt==1.0.39; sys_platform != 'win32'",
                    "1.0.39",
                    "1.0.41",
                ),
            },
        )
        self.assertIn('  "halide-flatbuffers==25.12.19",', updated)
        self.assertIn("  \"halide-wabt==1.0.41; sys_platform != 'win32'\",", updated)
        # Description outside [build-system] must remain untouched.
        self.assertIn('description = "halide-flatbuffers==23.5.26"', updated)

    def test_format_pr_metadata_single_and_multi(self) -> None:
        single = [
            uhd.PackageChange(
                "halide-llvm",
                "uv.lock",
                ("22.1.8", "23.1.6", "24.0.0.dev122887+gc01eb67c"),
                ("22.1.8.post1", "23.1.8", "24.0.0.dev129371+gd3683467"),
            )
        ]
        title, body = uhd.format_pr_metadata(
            single, "https://pypi.halide-lang.org/simple"
        )
        self.assertEqual(
            title,
            "Upgrade halide-llvm to 22.1.8.post1, 23.1.8, 24.0.0.dev129371+gd3683467",
        )
        self.assertIn("| `halide-llvm` | `uv.lock` |", body)

        multi = [
            *single,
            uhd.PackageChange(
                "halide-flatbuffers",
                "python_bindings/halide-bin/pyproject.toml",
                ("23.5.26",),
                ("25.12.19",),
            ),
        ]
        title, body = uhd.format_pr_metadata(
            multi, "https://pypi.halide-lang.org/simple"
        )
        self.assertEqual(
            title, "Upgrade Halide dependencies (halide-flatbuffers, halide-llvm)"
        )
        self.assertIn("`25.12.19`", body)

    def test_upgrade_repo_end_to_end_mocked(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "pyproject.toml").write_text(
                SAMPLE_ROOT_PYPROJECT, encoding="utf-8"
            )
            (root / "uv.lock").write_text(SAMPLE_LOCK_BEFORE, encoding="utf-8")
            member_dir = root / "python_bindings" / "halide-bin"
            member_dir.mkdir(parents=True)
            (member_dir / "pyproject.toml").write_text(
                SAMPLE_HALIDE_BIN_PYPROJECT, encoding="utf-8"
            )

            recorded_cmd: list[str] = []

            def fake_run(
                cmd: list[str], **_kwargs: object
            ) -> subprocess.CompletedProcess[str]:
                recorded_cmd.extend(cmd)
                (root / "uv.lock").write_text(SAMPLE_LOCK_AFTER, encoding="utf-8")
                return subprocess.CompletedProcess(cmd, 0)

            def fake_fetch(_url: str, pkg: str) -> list[Version]:
                return {
                    "halide-flatbuffers": [Version("23.5.26"), Version("25.12.19")],
                    "halide-wabt": [Version("1.0.39"), Version("1.0.41")],
                }[pkg]

            result = uhd.upgrade_repo(root, fetch_versions=fake_fetch, run_cmd=fake_run)

            self.assertEqual(
                recorded_cmd,
                [
                    "uv",
                    "lock",
                    "--directory",
                    str(root),
                    "-P",
                    "halide-flatbuffers",
                    "-P",
                    "halide-llvm",
                    "-P",
                    "halide-v8",
                    "-P",
                    "halide-wabt",
                    "-P",
                    "halide-zlib",
                ],
            )
            self.assertTrue(result["changed"])
            self.assertTrue(result["needs_pip_ci"])
            self.assertEqual(
                result["pr_title"],
                "Upgrade Halide dependencies (halide-flatbuffers, halide-llvm, halide-wabt)",
            )
            member_after = (member_dir / "pyproject.toml").read_text(encoding="utf-8")
            self.assertIn("halide-flatbuffers==25.12.19", member_after)
            self.assertIn("halide-wabt==1.0.41; sys_platform != 'win32'", member_after)


if __name__ == "__main__":
    unittest.main()
