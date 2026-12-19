# Halide for Hexagon HVX

Halide supports offloading work to Qualcomm Hexagon DSP on Qualcomm Snapdragon
845/710 devices or newer. The Hexagon DSP provides a set of 128 byte vector
instruction extensions - the Hexagon Vector eXtensions (HVX). HVX is well suited
for image processing, and Halide for Hexagon HVX will generate the appropriate
HVX vector instructions from a program authored in Halide.

Halide can be used to compile Hexagon object files directly, by using a target
such as `hexagon-32-qurt-hvx`.

Halide can also be used to offload parts of a pipeline to Hexagon using the
`hexagon` scheduling directive. To enable the `hexagon` scheduling directive,
include the `hvx` target feature in your target. The currently supported
combination of targets is to use the HVX target features with an x86 linux host
(to use the simulator) or with an ARM android target (to use Hexagon DSP
hardware). For examples of using the `hexagon` scheduling directive on both the
simulator and a Hexagon DSP, see the blur example app.

To build and run an example app using the Hexagon target,

1. Obtain and build trunk LLVM and Clang. (Earlier versions of LLVM may work but
   are not actively tested and thus not recommended.)
2. Download and install the Hexagon SDK and Hexagon Tools. Hexagon SDK 6.x is
   recommended (4.3.0+ and 5.x are also supported), with Hexagon Tools 8.4 or
   later (21.x is bundled with Hexagon SDK 6.7).
3. Build and run an example for Hexagon HVX.

## 1. Obtain and build trunk LLVM and Clang

(Follow the instructions given previously, just be sure to check out the `main`
branch.)

## 2. Download and install the Hexagon SDK and Hexagon Tools

On Linux, you can obtain Hexagon SDK 6.x from either of the following sources:

- Download a Linux release tarball (for example, `v6.7.0.0`, which bundles
  Hexagon Tools `21.0.04`) from
  https://github.com/snapdragon-toolchain/hexagon-sdk and extract it.
- Alternatively, go to https://qpm.qualcomm.com/#/main/home, download and
  install Qualcomm Package Manager 3, and use it to install Qualcomm Hexagon SDK
  6.x (or 5.x / 4.3+).

Set an environment variable pointing to the SDK installation directory:

```bash
export HEXAGON_SDK_ROOT=/location/of/hexagon-sdk
```

To build the Hexagon remote runtime or target Android devices, ensure you also
have an Android NDK installed and set `ANDROID_NDK_ROOT` (or `ANDROID_NDK_HOME`)
to its installation path. Hexagon SDK 6.x does not bundle an Android NDK; SDK
4.3.0+ and 5.x include `android-ndk-r19c` as a fallback.

```bash
export ANDROID_NDK_ROOT=/location/of/android-ndk
```

### Building the Hexagon remote runtime with CMake

Configure Halide with `-DHalide_BUILD_HEXAGON_REMOTE_RUNTIME=ON` (passing
`HEXAGON_SDK_ROOT` and `ANDROID_NDK_ROOT` either via environment variables or as
`-D` cache variables). On Hexagon SDK 6.x, the default DSP architecture is `v68`
(overridable via `-DDSP_VERSION=<arch>`, e.g. `v73`).

```bash
cmake -S . -B build -DHalide_BUILD_HEXAGON_REMOTE_RUNTIME=ON
cmake --build build --target hexagon_remote
```

## 3. Build and run an example for Hexagon HVX

In addition to running Hexagon code on device, Halide also supports running
Hexagon code on the simulator from the Hexagon Tools.

To build and run the blur example in `Halide/apps/blur` on the simulator (using
a built or prebuilt `hexagon_sim_remote`, e.g. `v68` on Hexagon SDK 6.x):

```bash
cd apps/blur
export HL_HEXAGON_TOOLS=$HEXAGON_SDK_ROOT/tools/HEXAGON_Tools/21.0.04/Tools
export HL_HEXAGON_SIM_REMOTE=/path/to/bin/v68/hexagon_sim_remote
LD_LIBRARY_PATH=/path/to/bin/host:$HL_HEXAGON_TOOLS/lib/iss:. HL_TARGET=host-hvx make test
```

The simulator defaults to `v68` when built with Hexagon SDK 6.x (or `v65` on
older SDKs without `v68`), and can be overridden with `HL_HEXAGON_SIM_CPU` (for
example, `HL_HEXAGON_SIM_CPU=v73`).

## To build and run the blur example in Halide/apps/blur on Android

To build the example for Android, ensure that you have Android NDK r19b or later
installed and that `ANDROID_NDK_ROOT` points to it.

Now build and run the blur example using the script to run it on device:

```bash
export HL_HEXAGON_TOOLS=$HEXAGON_SDK_ROOT/tools/HEXAGON_Tools/21.0.04/Tools
HL_TARGET=arm-64-android-hvx ./adb_run_on_device.sh
```
