#!/usr/bin/env python3
"""Check that GPU-exercising tests and apps carry the CTest `gpu` label."""

from __future__ import annotations

import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

# Strip C/C++ line comments, block comments, and #include directives are kept
# intact because we want to detect `#include "gpu_context.h"`.
COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)

# Patterns in C++ sources indicating GPU scheduling, GPU target selection, or
# GPU runtime APIs.
GPU_SOURCE_RE = re.compile(
    r"\b(?:"
    r"has_gpu_feature"
    r"|evaluate_may_gpu"
    r"|gpu_tile"
    r"|gpu_blocks"
    r"|gpu_threads"
    r"|gpu_single_thread"
    r"|gpu_lanes"
    r"|Target::(?:CUDA|OpenCL|Metal|Vulkan|D3D12Compute|WebGPU)"
    r"|DeviceAPI::(?:CUDA|OpenCL|Metal|Vulkan|D3D12Compute|WebGPU|Default_GPU)"
    r"|TEST_(?:CUDA|OPENCL|METAL|VULKAN|D3D12COMPUTE|WEBGPU)"
    r"|halide_target_feature_(?:cuda|opencl|metal|vulkan|d3d12compute|webgpu)"
    r")\b"
    r"|gpu_context\.h"
    r"|gpu_object_lifetime_tracker\.h"
)

# Pure CPU, compile-only, or host-error tests that mention GPU APIs without
# requiring a GPU or gating their execution on HL_JIT_TARGET having a GPU.
CORRECTNESS_ALLOWLIST: frozenset[str] = frozenset(
    {
        "device_target_mismatch.cpp",
        "extern_device_function_with_no_target_support.cpp",
        "gpu_async_copy_errors.cpp",
        "gpu_lanes_reduction_codegen.cpp",
        "gpu_shared_vector_codegen.cpp",
        "gpu_thread_extent_under_outer_split.cpp",
        "gpu_tile_with_amx_host.cpp",
        "host_inside_gpu_loop.cpp",
        "metal_vector_too_large.cpp",
        "no_default_device.cpp",
        "target.cpp",
        "target_query.cpp",
        "thread_id_outside_block_id.cpp",
        "vulkan_bool_minmax.cpp",
        "vulkan_bool_scalar_abi.cpp",
    }
)

PERFORMANCE_ALLOWLIST: frozenset[str] = frozenset()

GENERATOR_ALLOWLIST: frozenset[str] = frozenset(
    {
        # Compiles/links cxx_mangling_gpu when CUDA is targeted, but never calls it.
        "cxx_mangling",
    }
)

APPS_ALLOWLIST: frozenset[str] = frozenset(
    {
        # Opt-in Python/PyTorch app; not part of the native C++ GPU runner bundle.
        "HelloPyTorch",
        # ONNX backend only advertises CPU in halide_as_onnx_backend.py.
        "onnx",
    }
)


def strip_comments(source: str) -> str:
    return COMMENT_RE.sub("", source)


def has_gpu_pattern(path: Path) -> bool:
    text = strip_comments(path.read_text(encoding="utf-8", errors="ignore"))
    return GPU_SOURCE_RE.search(text) is not None


def strip_cmake_comments(text: str) -> str:
    return "\n".join(re.sub(r"#.*", "", line) for line in text.splitlines())


def parse_tests_blocks(cmake_file: Path) -> tuple[set[str], set[str]]:
    """Return (all_sources, gpu_sources) parsed from tests(...) calls."""
    text = strip_cmake_comments(cmake_file.read_text(encoding="utf-8"))
    all_sources: set[str] = set()
    gpu_sources: set[str] = set()

    for match in re.finditer(r"\btests\s*\((.*?)\)", text, re.DOTALL):
        tokens = match.group(1).split()
        groups: list[str] = []
        sources: list[str] = []
        section: str | None = None
        for token in tokens:
            if token in {
                "GROUPS",
                "SOURCES",
                "ARGS",
                "EXPECT_FAILURE",
                "USE_EXIT_CODE_ONLY",
            }:
                section = token
                continue
            if section == "GROUPS":
                groups.append(token)
            elif section == "SOURCES":
                sources.append(token)
        all_sources.update(sources)
        if "gpu" in groups:
            gpu_sources.update(sources)

    return all_sources, gpu_sources


def parse_generator_aot_tests(cmake_file: Path) -> tuple[set[str], set[str]]:
    """Return (all_names, gpu_names) from _add_halide_aot_tests(...) calls."""
    text = strip_cmake_comments(cmake_file.read_text(encoding="utf-8"))
    all_names: set[str] = set()
    gpu_names: set[str] = set()
    keywords = {
        "OMIT_C_BACKEND",
        "LINK_TO_GPU",
        "ENABLE_IF",
        "GROUPS",
        "INCLUDES",
        "HALIDE_LIBRARIES",
        "HALIDE_RUNTIME",
        "DEPS",
        "SRCS",
    }

    for match in re.finditer(r"\b_add_halide_aot_tests\s*\((.*?)\)", text, re.DOTALL):
        tokens = [t.strip('"') for t in match.group(1).split()]
        if not tokens:
            continue
        name = tokens[0]
        if name.startswith("${") or name == "NAME":
            continue
        all_names.add(name)
        groups: list[str] = []
        section: str | None = None
        for token in tokens[1:]:
            if token in keywords:
                section = token
                continue
            if section == "GROUPS":
                groups.append(token)
        if "gpu" in groups:
            gpu_names.add(name)

    return all_names, gpu_names


def check_tests_dir(
    rel_dir: str,
    allowlist: frozenset[str],
) -> list[str]:
    directory = REPO_ROOT / rel_dir
    cmake_file = directory / "CMakeLists.txt"
    all_sources, gpu_sources = parse_tests_blocks(cmake_file)
    errors: list[str] = []

    matched_files: set[str] = set()
    for src_name in sorted(all_sources):
        src_path = directory / src_name
        if src_path.is_file() and has_gpu_pattern(src_path):
            matched_files.add(src_name)
            if src_name not in gpu_sources and src_name not in allowlist:
                errors.append(
                    f"{rel_dir}/{src_name}: uses GPU APIs but is missing the `gpu` group in "
                    f"{rel_dir}/CMakeLists.txt (add `gpu` to GROUPS or allowlist in "
                    "tools/check_gpu_test_labels.py)"
                )

    for allowed in sorted(allowlist):
        if allowed in gpu_sources:
            errors.append(
                f"{rel_dir}/{allowed}: already labeled `gpu`; remove from allowlist in "
                "tools/check_gpu_test_labels.py"
            )
        elif allowed not in matched_files:
            errors.append(
                f"{rel_dir}/{allowed}: stale allowlist entry (file missing or no longer "
                "matches GPU patterns)"
            )

    return errors


def check_generator_dir() -> list[str]:
    directory = REPO_ROOT / "test" / "generator"
    cmake_file = directory / "CMakeLists.txt"
    all_names, gpu_names = parse_generator_aot_tests(cmake_file)
    errors: list[str] = []

    matched_names: set[str] = set()
    for name in sorted(all_names):
        candidates = [
            directory / f"{name}_aottest.cpp",
            directory / f"{name}_generator.cpp",
        ]
        if any(p.is_file() and has_gpu_pattern(p) for p in candidates):
            matched_names.add(name)
            if name not in gpu_names and name not in GENERATOR_ALLOWLIST:
                errors.append(
                    f"test/generator ({name}): uses GPU APIs but is missing `GROUPS ... gpu` in "
                    "test/generator/CMakeLists.txt"
                )

    for allowed in sorted(GENERATOR_ALLOWLIST):
        if allowed in gpu_names:
            errors.append(
                f"test/generator ({allowed}): already labeled `gpu`; remove from allowlist in "
                "tools/check_gpu_test_labels.py"
            )
        elif allowed not in matched_names:
            errors.append(
                f"test/generator ({allowed}): stale allowlist entry in "
                "tools/check_gpu_test_labels.py"
            )

    return errors


def check_apps() -> list[str]:
    apps_dir = REPO_ROOT / "apps"
    top_cmake = strip_cmake_comments(
        (apps_dir / "CMakeLists.txt").read_text(encoding="utf-8")
    )
    app_names = re.findall(r"\badd_app\s*\(\s*([A-Za-z0-9_]+)\s*\)", top_cmake)
    errors: list[str] = []
    matched_apps: set[str] = set()

    for app in app_names:
        app_path = apps_dir / app
        app_cmake = app_path / "CMakeLists.txt"
        if not app_cmake.is_file():
            continue
        cmake_text = strip_cmake_comments(app_cmake.read_text(encoding="utf-8"))

        is_gpu = "experimental_gpu_schedule=1" in cmake_text
        if not is_gpu:
            for src in sorted(app_path.rglob("*")):
                if (
                    src.suffix in {".c", ".cpp", ".h", ".hpp"}
                    and src.is_file()
                    and has_gpu_pattern(src)
                ):
                    is_gpu = True
                    break

        has_gpu_label = bool(
            re.search(r'\bLABELS\s+"[^"]*\bgpu\b[^"]*"', cmake_text)
            or re.search(
                r"\badd_app_test\s*\([^)]*\bLABELS\b[^)]*\bgpu\b", cmake_text, re.DOTALL
            )
        )
        has_register = (
            "halide_register_gpu_test(" in cmake_text or "add_app_test(" in cmake_text
        )

        if is_gpu:
            matched_apps.add(app)
            if app not in APPS_ALLOWLIST:
                if not has_gpu_label:
                    errors.append(
                        f"apps/{app}/CMakeLists.txt: GPU-capable app is missing `gpu` in CTest LABELS"
                    )
                if not has_register:
                    errors.append(
                        f"apps/{app}/CMakeLists.txt: GPU-capable app is missing add_app_test() or halide_register_gpu_test()"
                    )

    errors.extend(
        f"apps/{allowed}: stale allowlist entry in tools/check_gpu_test_labels.py"
        for allowed in sorted(APPS_ALLOWLIST)
        if allowed not in matched_apps
    )

    return errors


def main() -> int:
    errors: list[str] = []
    errors.extend(check_tests_dir("test/correctness", CORRECTNESS_ALLOWLIST))
    errors.extend(check_tests_dir("test/performance", PERFORMANCE_ALLOWLIST))
    errors.extend(check_generator_dir())
    errors.extend(check_apps())

    if errors:
        for err in errors:
            print(err, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
