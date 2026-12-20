# Browser renderer regression test

Activate Emscripten 4.0.23 before running the test. It also needs Node.js, `playwright-core`, and Chromium. [Browser build setup](../../website/browser/README.md#build)

```sh
tests/webgl/backend-test.sh
tests/webgl/backend-test.sh --webgpu
```

Set `CHROMIUM_BIN` to use an installed Chromium executable and `PLAYWRIGHT_MODULE` to the module path if `playwright-core` is installed outside Node's normal lookup path. The runner serves its temporary files on loopback with the isolation headers WebAssembly threads need and runs headless Chromium with SwiftShader.

The test uses the game's WebGL 2 or WebGPU renderer on a worker with synthetic geometry. It checks ambient occlusion, voxel instance IDs, point lighting, shadows from visible and off-camera geometry, the world stencil and viewport, preservation of HUD pixels and alpha, effect bypass, combined effects, resizing, and canvas presentation. It needs no game data.
