# libogi

Libogi provides C++26 reflection support and a runtime foundation for explicit
allocation, storage, and execution planning. Callers can size resources before
admitting work and handle capacity exhaustion through checked operations.

## Build and install

Use CMake 3.31 or newer, Make, and a GCC compiler that supports C++26 reflection
with `-freflection`. The dependency audit reads the link commands recorded by
the Unix Makefiles generator. The example enables the compiled I/O and memory
components used by Larch3.

```sh
cmake -S . -B build -G "Unix Makefiles" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=/path/to/g++ -DCMAKE_CXX_SCAN_FOR_MODULES=OFF \
  -DOGI_BUILD_IO=ON -DOGI_BUILD_MEMORY=ON \
  -DCMAKE_INSTALL_PREFIX=/path/to/libogi-install
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build
```

Use `-DBUILD_TESTING=OFF` to build and install without the test targets. The
optional compiled components are disabled by default, so a default install is
header-only. Set `OGI_BUILD_NATURAL=ON` for bounded natural-number arithmetic.

## Use the installed package

Add the install prefix to `CMAKE_PREFIX_PATH` when configuring the consumer.

```cmake
find_package(Ogi CONFIG REQUIRED COMPONENTS core strict)
target_link_libraries(my_target PRIVATE ogi::core ogi::strict)
```

- `ogi::cppmagic` supplies the freestanding reflection support headers.
- `ogi::core` provides allocators, containers, and C API utilities.
- `ogi::threading`, `ogi::coroutine`, `ogi::executor`, and `ogi::reactor`
  provide progressively system-aware runtime facilities. `ogi::common`
  combines the executor and reactor surfaces and is the default component.
- `ogi::io`, `ogi::memory`, and `ogi::natural` provide optional compiled I/O,
  storage ownership, and arithmetic operations.
- `ogi::strict` selects the no-exceptions, no-RTTI source profile and an
  explicit platform C and compiler-helper link boundary. `ogi::hosted` selects
  the hosted C++ compatibility profile. The profiles are mutually exclusive.

## Documentation

- [Reflection and cppmagic](cppmagic/doc/USAGE.md)
- [Runtime architecture](RUNTIME-CONTRACT.md)
- [Resource planning](common/doc/RESOURCE-PLANNING.md)
- [Runtime storage](common/doc/RUNTIME-STORAGE.md)
- [Coroutine and execution interfaces](common/doc/coro/INDEX.md)
- [Planned runtime example](common/examples/planned_runtime.cpp)
- [Experimental region allocator](common/experimental/README.md)
- [Support and versioning](SUPPORT.md)

Libogi uses the [BSD 2-Clause License](LICENSE). The GCC-derived `<meta>` header
has the license and provenance described in [Third-party notices](THIRD_PARTY_NOTICES.md).
