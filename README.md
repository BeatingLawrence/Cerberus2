# Cerberus
This is the Cerberus Framework

####Dependencies:
-Boost (libboost-regex-dev on debian)
-OpenSSL (libssl-dev on debian)

#### Linux/Debian dependencies
Install the system development packages before configuring CMake:

```
sudo apt install libboost-regex-dev libssl-dev
```

The Boost.Regex linkage mode is controlled by the CMake switches documented
below.

#### Boost.Regex configuration
Cerberus uses Boost.Regex through the CMake option `CERBERUS_BOOST_REGEX_STATIC`.

When `CERBERUS_BOOST_REGEX_STATIC=ON`, which is the default, CMake compiles
Boost.Regex sources into an internal static library named
`cerberus_boost_regex_static` and links that library into `Cerberus`. In this
mode `CERBERUS_BOOST_ROOT` must point to Boost sources, not only to a directory
containing prebuilt `.lib`, `.a`, `.so`, or `.dll` files.

`CERBERUS_BOOST_ROOT` accepts either of these layouts:

```
C:/path/to/boost_1_82_0/
  boost/regex.hpp
  libs/regex/src/*.cpp
```

or:

```
C:/path/to/boost-regex-module/
  include/boost/regex.hpp
  src/*.cpp
```

Example:

```
cmake --preset msvc -DCERBERUS_BOOST_ROOT="C:/Users/lab/Documents/boost_1_82_0"
```

On MSVC, Boost.Regex is compiled as third-party code. Cerberus suppresses the
known Boost warnings for unsafe CRT names and `size_t` to `int` conversions only
on the internal Boost.Regex target; warnings for Cerberus sources are not
disabled.

When `CERBERUS_BOOST_REGEX_STATIC=OFF`, CMake does not compile Boost.Regex
sources. It calls `find_package(Boost COMPONENTS regex)` and links the external
Boost.Regex library found for the active toolchain. Use this mode when Boost is
installed and discoverable by CMake, for example through system packages on
Linux or through a toolchain-specific Boost installation.

Example:

```
cmake --preset gcc -B build/gcc-debug -DCMAKE_BUILD_TYPE=Debug -DCERBERUS_BOOST_REGEX_STATIC=OFF
```

#### Quick Start
1. Local build for the current machine:
   `cmake --preset gcc -B build/gcc-debug -DCMAKE_BUILD_TYPE=Debug -DCERBERUS_BOOST_REGEX_STATIC=OFF`
   `cmake --build build/gcc-debug --target Cerberus`
2. Local Release build for the current machine:
   `cmake --preset gcc -B build/gcc-release -DCMAKE_BUILD_TYPE=Release -DCERBERUS_BOOST_REGEX_STATIC=OFF`
   `cmake --build build/gcc-release --target Cerberus`
3. Remote ARM64 build with remote sysroot bootstrap during configure:
   `export CERBERUS_REMOTE_SSH_TARGET="user@target-host"`
   `cmake --preset gcc-remote-arm64 -B build/remote-arm64-debug -DCMAKE_BUILD_TYPE=Debug -DCERBERUS_BOOST_REGEX_STATIC=OFF`
   `cmake --build build/remote-arm64-debug --target Cerberus`
4. Remote ARM64 build with extra synced target paths:
   `export CERBERUS_REMOTE_SSH_TARGET="user@target-host"`
   `export CERBERUS_REMOTE_EXTRA_SYNC_PATHS="/usr/local;/opt/vendor"`
   `cmake --preset gcc-remote-arm64 -B build/remote-arm64-release -DCMAKE_BUILD_TYPE=Release -DCERBERUS_BOOST_REGEX_STATIC=OFF`
   `cmake --build build/remote-arm64-release --target Cerberus`

#### Development Environment Build (suggested for QTCreator)
1. Open the Cerberus project using CMakeList.txt file
2. Select a NON-QT toolchain and use only "Debug" and "Release" configurations
3. In both configurations edit as follows:
	1. Check "Cerberus" build step
	2. Uncheck "all" build step
4. Add "test" configuration starting from "Debug" template (make sure it points to a dedicated empty directory)
5. Set "cerberus-test" as single target for the test configuration
6. In Run tab add a deploy step of type "CMake Install"

#### Windows
MSVC builds use the `Ninja Multi-Config` CMake generator. Install Visual Studio or Visual Studio Build Tools
with the C++ workload, CMake, and Ninja. When building from a shell, run the commands from a Visual Studio
Developer PowerShell/Command Prompt so `cl.exe` can find the MSVC standard library and Windows SDK headers.

Configure and build:

```
cmake --preset msvc -DCERBERUS_OPENSSL_ROOT="C:/Program Files/OpenSSL-Win64" -DCERBERUS_BOOST_ROOT="C:/path/to/boost"
cmake --build --preset msvc-debug
cmake --build --preset msvc-release
```

Configure and build the test executable:

```
cmake --preset msvc-test -DCERBERUS_OPENSSL_ROOT="C:/Program Files/OpenSSL-Win64" -DCERBERUS_BOOST_ROOT="C:/path/to/boost"
cmake --build --preset msvc-test-debug
```

The test executable can then be run directly from `build/msvc-test/Debug/cerberus-test.exe`.

MSVC builds require a Win64 OpenSSL package built for MSVC. The currently tested package is
Win64 OpenSSL v3.0.20 from https://slproweb.com/products/Win32OpenSSL.html.

Set the CMake variable `CERBERUS_OPENSSL_ROOT` to the OpenSSL installation root. The directory must contain:

```
include/openssl/evp.h
lib/VC/x64/MD/libssl.lib
lib/VC/x64/MD/libcrypto.lib
```

Example:

```
-DCERBERUS_OPENSSL_ROOT=C:/Program Files/OpenSSL-Win64
```

Do not use the MinGW OpenSSL package for MSVC builds.

#### Gtest
Gtest library will be automatically fetched from internet, compiled and linked if not present in the system.
This will only happen if GOOGLETEST CMake option is set

#### File cache benchmark
Build `cerberus-test` in Release with `GOOGLETEST=ON`, then run:

```
./cerberus-test --gtest_also_run_disabled_tests --gtest_filter=FileCacheBenchmark.*
```

The opt-in benchmark writes a 4 MiB file and compares caching off/on for small
and large sequential reads, uniform random reads, and random reads with a hot
working set. After each write it performs exactly ten read passes on the same
open file, without clearing the cache between reads. Each sequential pass scans
the entire file. Input/seeds are fixed, with cache capacities of 1 MiB and 4 MiB.
It records every read time and reports the arithmetic mean of all ten reads,
including the first, plus the mean of reads 2-10 and the cached running mean.
Allocation and write times are reported separately and excluded from read means.
The report also includes total time, effective payload throughput and mean-read
speedup. Results are timing measurements, without an assumption of monotonic
improvement; a file larger than the cache can evict blocks between passes.
The same report is included in GoogleTest XML output when `--gtest_output=xml`
is enabled. Timing does not determine test success; read lengths and checksums do.
The OS page cache remains active and is warm after writing; writes use `fflush`
without `fsync`. These results compare the `File` read cache, not raw disk speed.
