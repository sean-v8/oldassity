# Building Oldassity

Oldassity is developed and tested primarily on Ubuntu Linux.

## Dependencies

Install the system build dependencies:

```sh
sudo apt install build-essential cmake git pkg-config \
    libgtk2.0-dev libasound2-dev libjack-jackd2-dev \
    uuid-dev libmpg123-dev libportmidi-dev libx11-dev libzstd-dev
```

Additional dependencies are managed by Conan 2. With `uv` installed,
create an isolated Python environment from the repository root:

```sh
uv venv --python 3.12 build/conan/env
uv pip install --python build/conan/env/bin/python 'conan>=2,<3'
```

## Build

From the repository root:

```sh
source build/conan/env/bin/activate
export CMAKE_POLICY_VERSION_MINIMUM=3.5

cmake -S . -B build -G "Unix Makefiles" \
    -DCMAKE_BUILD_TYPE=Release \
    -Doldassity_use_libmpg123=system

cmake --build build --parallel
```

Linux builds prefer system PortMidi when installed. For an existing build
directory that cached Conan PortMidi, add `-Doldassity_use_midi=system`
to the configure command. Nyquist selects GNU C17 for its own C sources.

## Tests

To include tests, add `-Doldassity_has_tests=ON` when configuring and rebuild.
With no X11 or Wayland display, the journal test uses a virtual X display.
Install the helpers on Ubuntu with `sudo apt install xvfb xauth`. For a test
run with an isolated profile, close Oldassity and run:

```bash
(
    set -e
    export XAUTHORITY="${XAUTHORITY:-$HOME/.Xauthority}"
    profile=$(mktemp -d)
    trap 'rm -rf -- "$profile"' EXIT
    export HOME="$profile" XDG_CONFIG_HOME="$profile/config"
    export XDG_CACHE_HOME="$profile/cache" XDG_DATA_HOME="$profile/data"
    export XDG_STATE_HOME="$profile/state"
    ctest --test-dir build --output-on-failure --no-tests=error --timeout 900
)
```

## Install

```sh
sudo cmake --install build
```

Launch with:

```sh
oldassity
```

CMake options use the `oldassity_` prefix. An initial configure also
accepts legacy `audacity_` cache values. When both names are set, the
Oldassity value wins. Use a fresh build directory when switching from
the old target names. The application target is `Oldassity`.

On Linux, use `OLDASSITY_PATH` for extra resource directories and
`OLDASSITY_MODULES_PATH` for extra module directories. Existing
`AUDACITY_PATH` and `AUDACITY_MODULES_PATH` entries are still searched.
The macOS launcher also understands `OLDASSITY_PRESERVE_LIBRARY_PATH`
and its older `AUDACITY_` spelling.

## Rebuild

For subsequent builds:

```sh
source build/conan/env/bin/activate
export CMAKE_POLICY_VERSION_MINIMUM=3.5
cmake --build build --parallel
sudo cmake --install build
```
