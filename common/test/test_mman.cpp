#include <ogi/mman.hpp>

#include <unistd.h>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      return EXIT_FAILURE;                             \
    }                                                  \
  } while (0)

int main() {
  auto const page_size = static_cast<ogi::size_t>(sysconf(_SC_PAGESIZE));
  CHECK(page_size > 0, "page_size");

  // Linux accepts MAP_STACK but treats it as a no-op for this mapping; this is
  // intentional coverage of the portability note, not a behavior bug.
  void* mem = ogi::mmap<ogi::capi::trap_policy>(
      nullptr, page_size, {ogi::prot::read, ogi::prot::write},
      {ogi::map_flag::private_, ogi::map_flag::anon, ogi::map_flag::stack}, -1,
      0);

  auto* bytes = static_cast<ogi::byte*>(mem);
  bytes[0] = ogi::byte{0x2a};
  bytes[page_size - 1] = ogi::byte{0x11};

  char resident = 0;
  CHECK(ogi::mincore<ogi::capi::expected_policy>(mem, page_size, &resident),
        "mincore_signature_adapter");
  CHECK(ogi::madvise<ogi::capi::expected_policy>(mem, page_size,
                                                 ogi::madv::dontneed),
        "madvise_dontneed");
  CHECK(ogi::munmap<ogi::capi::expected_policy>(mem, page_size),
        "munmap");

  printf("PASS: mman\n");
  return EXIT_SUCCESS;
}
