# Native Renderer Tests

Tests for the native `Renderer` layer under `runtime/elem/`, using GoogleTest.

- `FileStreamTests.cpp` checks how files are read from disk in parts, without any nodes.
- `LongFileTests.cpp` checks that playback stays exact far into a long file.
- `NativeRendererTests.cpp` checks the graphs the renderer builds.
- `PausedRuntimeTests.cpp` checks that nodes use the newest update after many arrive with no audio processing in between, and tests `LatestValue`.
- `PortTests.cpp` checks that nodes keep their state when the input of a `port` node changes.
- `StreamedPlaybackTests.cpp` checks that files sound the same from disk as from memory, and what happens when the disk is late.

## Building and running

// TODO: Improve these command instructions

```sh
# first time only, if you didn't clone with --recurse-submodules
git submodule update --init tests/third-party/googletest

cmake -S . -B build
cmake --build build --target native-renderer-tests
./build/tests/native-renderer-tests
```

You can also run a subset of tests with GoogleTest's `--gtest_filter`, e.g.:

```sh
./build/tests/native-renderer-tests --gtest_filter=NativeRendererSnapshotTests.*
```