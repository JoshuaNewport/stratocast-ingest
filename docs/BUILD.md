# Building StratoCast Ingest

## Prerequisites

- C++17 compiler (GCC 8+ or Clang 7+), CMake 3.21+ for presets (3.16+ without)
- Linux (tested on Ubuntu/Debian)

| Library | Used by | Debian/Ubuntu package |
| --- | --- | --- |
| zlib | all | `zlib1g-dev` |
| libcurl | L2, L3, MRMS | `libcurl4-openssl-dev` |
| bzip2 | L2, L3 | `libbz2-dev` |
| SQLite 3 | L2, L3, MRMS | `libsqlite3-dev` |
| nlohmann/json | L2, L3 | `nlohmann-json3-dev` |
| AWS SDK for C++ (`s3`, `core`; L3 also `sqs`) | L2, L3 | build from source, below |
| ecCodes (optional) | MRMS | `libeccodes-dev` |

```bash
sudo apt-get install build-essential cmake libcurl4-openssl-dev libbz2-dev \
    zlib1g-dev libsqlite3-dev nlohmann-json3-dev libeccodes-dev
```

### AWS SDK for C++

```bash
git clone --recurse-submodules https://github.com/aws/aws-sdk-cpp.git
cmake -S aws-sdk-cpp -B aws-sdk-cpp/build -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_ONLY="s3;sqs;core" -DBUILD_SHARED_LIBS=ON -DENABLE_TESTING=OFF \
      -DCMAKE_INSTALL_PREFIX=/usr/local
cmake --build aws-sdk-cpp/build -j"$(nproc)"
sudo cmake --install aws-sdk-cpp/build
```

Without root access, install it under your home directory instead:
`cmake --install aws-sdk-cpp/build --prefix ~/.local/aws-sdk-cpp`.

The build looks for the SDK in this order: any `-DCMAKE_PREFIX_PATH`
you pass, `$AWS_SDK_ROOT` if set, `~/.local/aws-sdk-cpp` if it exists,
then the system prefixes (`/usr/local`, `/usr`). The plain presets work
in all of these cases.

## Presets

| Preset | Build type | Notes |
| --- | --- | --- |
| `release` | Release | `-O3`, LTO, `-march=native` |
| `dev` | RelWithDebInfo | tests on, no LTO |
| `asan` | Debug | AddressSanitizer + UBSan, tests on |
| `aws` | Release | like `release` with `-march=x86-64-v3` for AWS hosts |

```bash
cmake --preset release && cmake --build --preset release
cmake --preset dev && cmake --build --preset dev && ctest --preset dev
```

## Output layout

Each preset builds into `build/<preset>`. All five executables go to one
flat folder, and test executables to their own:

```
build/release/bin/     stratocast-l2  stratocast-l3  stratocast-mrms  l2-convert  l3-convert
build/release/tests/   test executables (with ENABLE_TESTING=ON)
```

## Options

| Option | Default | Meaning |
| --- | --- | --- |
| `SCI_BUILD_L2` | `ON` | Level II library, `stratocast-l2`, `l2-convert` |
| `SCI_BUILD_L3` | `ON` | Level III library, `stratocast-l3`, `l3-convert` |
| `SCI_BUILD_MRMS` | `ON` | `stratocast-mrms`; silently skipped when ecCodes is missing, needs L3 |
| `ENABLE_TESTING` | `OFF` | build and register the tests (`ctest`) |
| `SCI_MARCH` | `native` | value for `-march=`; empty or `OFF` omits it |
| `SCI_ENABLE_LTO` | `ON` | link-time optimisation when the toolchain supports it |
| `SCI_ENABLE_ASAN` | `OFF` | AddressSanitizer + UBSan |

Release builds default to `-O3 -DNDEBUG`; tests are always compiled without
`NDEBUG` so their `assert`s run.
