# FovuRundur checks

The standalone test covers the projection at 70–140° on 4:3 through 32:9
displays, with centered and offset reticles. It checks edge proportions,
horizontal coverage and the sampling order required by Classic.

```sh
c++ -std=c++14 tests/fovurundur/projection.cpp -o obj/projection-test
obj/projection-test
```

The integration checks use the generated [Blood](../realtime-lighting/README.md)
and [Duke](../rednukem-rendering/README.md) rooms and SDL input drivers.
They require the corresponding executable, game data, SDL2 development files,
a C compiler, Python with Pillow and an X11 display or macOS desktop.

```sh
python3 tests/fovurundur/run.py blood --assets /path/to/blood --renderer classic
python3 tests/fovurundur/run.py duke --assets /path/to/duke3d --renderer opengl
```

Each game also supports `--renderer vulkan` and, on macOS, `--renderer metal`.
Use `--validation` with the Vulkan validation layer or Metal API validation.
At 120° the runner checks default Off, changes in the center and on both
sides, unchanged opaque HUD regions, exact restoration after disabling,
and saving the enabled preference. It prints the directory containing the
screenshots, difference image, logs, settings and results.
