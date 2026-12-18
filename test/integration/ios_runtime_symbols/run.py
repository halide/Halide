"""Inspect and link iOS runtime archives, then run native Simulator consumers."""

import argparse
import json
import platform
import subprocess
import sys
from pathlib import Path


SYMBOLS = (
    "halide_default_get_symbol",
    "halide_default_load_library",
    "halide_default_get_library_symbol",
    "halide_get_symbol",
    "halide_load_library",
    "halide_get_library_symbol",
    "halide_set_custom_get_symbol",
    "halide_set_custom_load_library",
    "halide_set_custom_get_library_symbol",
)


def run(*command, capture=False, timeout=600):
    print("+", *map(str, command), flush=True)
    result = subprocess.run(
        list(map(str, command)),
        check=True,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        timeout=timeout,
    )
    return result.stdout


def run_simulator(executables):
    runtimes = json.loads(
        run("xcrun", "simctl", "list", "runtimes", "-j", capture=True)
    )
    available = [
        runtime
        for runtime in runtimes["runtimes"]
        if runtime["isAvailable"]
        and runtime["identifier"].startswith("com.apple.CoreSimulator.SimRuntime.iOS-")
    ]
    if not available:
        raise RuntimeError(
            "No available iOS Simulator runtime; install one with Xcode first"
        )
    devices = json.loads(
        run("xcrun", "simctl", "list", "devices", "available", "-j", capture=True)
    )
    # An existing available device establishes compatibility with this runtime;
    # create our own device of that type rather than modifying the existing one.
    candidates = [
        (runtime, item["deviceTypeIdentifier"])
        for runtime in available
        for item in devices["devices"].get(runtime["identifier"], [])
        if item["deviceTypeIdentifier"].startswith(
            "com.apple.CoreSimulator.SimDeviceType.iPhone-"
        )
    ]
    if not candidates:
        raise RuntimeError("No available iPhone Simulator; create one with Xcode first")
    runtime, device_type = max(
        candidates, key=lambda item: tuple(map(int, item[0]["version"].split(".")))
    )
    device = run(
        "xcrun",
        "simctl",
        "create",
        "Halide runtime symbol test",
        device_type,
        runtime["identifier"],
        capture=True,
    ).strip()
    try:
        run("xcrun", "simctl", "boot", device)
        run("xcrun", "simctl", "bootstatus", device, "-b")
        for executable in executables:
            run("xcrun", "simctl", "spawn", device, executable)
    finally:
        # Delete only the device created above, even if a test or boot fails.
        run("xcrun", "simctl", "delete", device)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--halide-root", type=Path, required=True)
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    if sys.platform != "darwin":
        parser.error(
            "This test requires macOS and Xcode with iOS SDKs and a Simulator runtime"
        )
    source = Path(__file__).resolve().parent
    build = args.build_dir.resolve()
    root = args.halide_root.resolve()
    run(
        "cmake",
        "-S",
        source,
        "-B",
        build,
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DCMAKE_PREFIX_PATH={root}",
    )
    run("cmake", "--build", build)

    native_arch = {"arm64": "arm64", "x86_64": "x86_64"}[platform.machine()]
    executables = []
    for base, arch, sdk, triple in (
        ("arm-64-ios", "arm64", "iphoneos", "arm64-apple-ios13.0"),
        (
            "arm-64-ios-simulator",
            "arm64",
            "iphonesimulator",
            "arm64-apple-ios13.0-simulator",
        ),
        (
            "x86-64-ios-simulator",
            "x86_64",
            "iphonesimulator",
            "x86_64-apple-ios13.0-simulator",
        ),
    ):
        for backend in ("", "-metal"):
            archive = build / f"{base}{backend}.a"
            symbols = run("xcrun", "nm", "-arch", arch, "-gU", archive, capture=True)
            defined = {
                line.split()[-1] for line in symbols.splitlines() if line.split()
            }
            missing = [symbol for symbol in SYMBOLS if "_" + symbol not in defined]
            if missing:
                raise RuntimeError(
                    f"{archive}: missing defined exports: {', '.join(missing)}"
                )
            executable = build / f"{base}{backend}.consumer"
            # Supply Apple dependencies independently of Halide's package
            # metadata to isolate missing runtime definitions.
            run(
                "xcrun",
                "--sdk",
                sdk,
                "clang++",
                "-target",
                triple,
                "-isysroot",
                run("xcrun", "--sdk", sdk, "--show-sdk-path", capture=True).strip(),
                "-std=c++17",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-O2",
                "-I",
                root / "include",
                source / "consumer.cpp",
                archive,
                "-framework",
                "Foundation",
                "-framework",
                "Metal",
                "-o",
                executable,
            )
            if sdk == "iphonesimulator" and arch == native_arch:
                run("codesign", "--force", "--sign", "-", executable)
                executables.append(executable)
    run_simulator(executables)
    print(
        "Success! All six archives inspected and linked; native Simulator consumers passed."
    )


if __name__ == "__main__":
    main()
