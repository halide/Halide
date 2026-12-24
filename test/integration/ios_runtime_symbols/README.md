# iOS runtime symbol loaders

This regression requires macOS, Xcode selected with `xcode-select`, the iOS
device and Simulator SDKs, an installed available iOS Simulator runtime, Python
3, CMake 3.28+, Ninja, and an installed Halide built with ARM and x86 backends.
From the repository root, run:

```sh
python3 test/integration/ios_runtime_symbols/run.py \
    --halide-root "$PWD/install" --build-dir "$PWD/build-ios-runtime-symbols"
```

The test generates six standalone runtime archives: Host and Metal for ARM64
device, ARM64 Simulator, and x86-64 Simulator. For each archive it checks all
nine loader exports with `xcrun nm -arch <arch> -gU` and links an executable
that uses the defaults, dispatch functions, and custom-handler setters. Apple
framework dependencies are supplied explicitly. Missing SDKs, backends, or
Simulator runtimes fail the test rather than silently reducing coverage.

The native Simulator Host and Metal executables are ad-hoc signed and run with
`simctl spawn` on a newly created Simulator, which is deleted afterward. They
check global and handle lookup of `malloc`, `load_library(nullptr)`, null-handle
lookup, unavailable symbols and libraries, custom dispatch, and handler
restoration. Success requires six successful archive inspections and executable
links, plus `Success!` from both native Simulator consumers. The other Simulator
architecture is link-checked, not executed.

Device executables are link-checked without provisioning or signing. Executing
on physical hardware is a manual check: rename `main` in `consumer.cpp` to
`run_loader_test`, add that source and one matching generated archive to a
provisioned iOS application, and call `run_loader_test` from the app. Verify
`Success!` and a zero return value. Test Host and Metal separately. Do not treat
successful archive creation as a successful final link.

These APIs use Darwin's loader subject to iOS code-signing and dynamic-loading
restrictions; this test does not compile JIT code or load an unsigned library.
