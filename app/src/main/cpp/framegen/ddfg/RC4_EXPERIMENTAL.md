# Experimental RC4-based DDFG backend

This is an opt-in alternate implementation for DroidDeck's DDFG engine. It vendors the standalone RC4 engine from [ZeroFG commit `fea658ff5e1eb67661ee7a942878b3cf822c9e7e`](https://github.com/hy300leosquizz-ctrl/ZeroFG/tree/fea658ff5e1eb67661ee7a942878b3cf822c9e7e/legacy/rc4), including its MIT license and third-party notices. The CMake file has local integration changes for Android sysroot header discovery and position-independent static-library linking.

## Build

The normal application build remains unchanged. For Android Gradle builds, opt in with the project property:

```sh
-PdroiddeckDdfgRc4=true
```

This forwards `-DDROIDDECK_DDFG_RC4=ON` to CMake. The property is off by default.

The host build environment must provide `glslangValidator`, `spirv-opt`, Python 3 and Vulkan headers. The backend is opt-in because shader tools are absent from some Android/Gradle build environments.

## Runtime selection

When compiled, choose **DD-FG RC4 (experimental)** in the frame-generation menu. This prototype is intentionally 2× only because RC4 interpolates phase 0.5. If RC4 cannot initialise or a format is unsupported, the engine logs the reason and keeps using the existing DDFG path. The model-3/4 synthesis path remains intact.

RC4 has stricter requirements than the current DDFG: Vulkan 1.3, enabled synchronization2, and enabled extended storage-image formats. Its own format checks can reject particular image formats. Validate visual quality and GPU timings on target devices before considering it as a default.
