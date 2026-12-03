#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(expr, name)                              \
  do {                                                 \
    if (!(expr)) {                                     \
      fprintf(stderr, "FAIL: %s (%s)\n", name, #expr); \
      exit(EXIT_FAILURE);                              \
    }                                                  \
  } while (0)

#if defined(__linux__)

struct sparse_probe {
  bool mapped;
  int map_errno;
  bool initial_nonresident;
  bool touched_resident;
  bool middle_stayed_sparse;
  bool dontneed_released;
};

struct huge_probe {
  bool usable;
  int map_errno;
  long nr_hugepages;
  long hugepage_kb;
};

static bool page_resident(void* addr, long page_size, bool* out) noexcept {
  unsigned char vec = 0;
  if (::mincore(addr, static_cast<size_t>(page_size), &vec) != 0) return false;
  *out = (vec & 1) != 0;
  return true;
}

static sparse_probe probe_sparse_mapping(size_t map_size, int flags,
                                         long page_size) noexcept {
  sparse_probe result{};
  void* mem = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE,
                     flags, -1, 0);
  if (mem == MAP_FAILED) {
    result.map_errno = errno;
    return result;
  }
  result.mapped = true;

  auto* bytes = static_cast<char*>(mem);
  char* first = bytes;
  char* middle = bytes + map_size / 2;
  char* last = bytes + map_size - static_cast<size_t>(page_size);

  bool first_resident = true;
  bool middle_resident = true;
  bool last_resident = true;
  CHECK(page_resident(first, page_size, &first_resident), "mincore_first");
  CHECK(page_resident(middle, page_size, &middle_resident), "mincore_middle");
  CHECK(page_resident(last, page_size, &last_resident), "mincore_last");
  result.initial_nonresident =
      !first_resident && !middle_resident && !last_resident;

  first[0] = 1;
  last[0] = 2;
  CHECK(page_resident(first, page_size, &first_resident),
        "mincore_first_touched");
  CHECK(page_resident(middle, page_size, &middle_resident),
        "mincore_middle_after_touch");
  CHECK(page_resident(last, page_size, &last_resident),
        "mincore_last_touched");
  result.touched_resident = first_resident && last_resident;
  result.middle_stayed_sparse = !middle_resident;

  CHECK(::madvise(first, static_cast<size_t>(page_size), MADV_DONTNEED) == 0,
        "madvise_first_dontneed");
  CHECK(::madvise(last, static_cast<size_t>(page_size), MADV_DONTNEED) == 0,
        "madvise_last_dontneed");
  CHECK(page_resident(first, page_size, &first_resident),
        "mincore_first_after_dontneed");
  CHECK(page_resident(last, page_size, &last_resident),
        "mincore_last_after_dontneed");
  result.dontneed_released = !first_resident && !last_resident;

  CHECK(::munmap(mem, map_size) == 0, "munmap_sparse_probe");
  return result;
}

static long read_long_file(const char* path) noexcept {
  FILE* f = ::fopen(path, "r");
  if (!f) return -1;
  long value = -1;
  if (::fscanf(f, "%ld", &value) != 1) value = -1;
  ::fclose(f);
  return value;
}

static long read_hugepage_kb() noexcept {
  FILE* f = ::fopen("/proc/meminfo", "r");
  if (!f) return 2048;
  char line[256];
  long kb = 2048;
  while (::fgets(line, sizeof(line), f)) {
    long value = 0;
    if (::sscanf(line, "Hugepagesize: %ld kB", &value) == 1) {
      kb = value;
      break;
    }
  }
  ::fclose(f);
  return kb;
}

static huge_probe probe_huge_pages() noexcept {
  huge_probe result{};
  result.nr_hugepages = read_long_file("/proc/sys/vm/nr_hugepages");
  result.hugepage_kb = read_hugepage_kb();

#ifdef MAP_HUGETLB
  size_t const map_size = static_cast<size_t>(result.hugepage_kb) * 1024;
  void* mem = ::mmap(nullptr, map_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB, -1, 0);
  if (mem == MAP_FAILED) {
    result.map_errno = errno;
    return result;
  }
  static_cast<char*>(mem)[0] = 1;
  result.usable = true;
  CHECK(::munmap(mem, map_size) == 0, "munmap_huge_probe");
#else
  result.map_errno = ENOSYS;
#endif
  return result;
}

#endif

int main() {
#if defined(__linux__)
  long const page_size = ::sysconf(_SC_PAGESIZE);
  CHECK(page_size > 0, "page_size");

  int const actual_flags = MAP_PRIVATE | MAP_ANONYMOUS;
  auto const actual_sparse =
      probe_sparse_mapping(size_t{1} << 40, actual_flags, page_size);
  auto const noreserve_sparse =
      probe_sparse_mapping(size_t{1} << 30, actual_flags | MAP_NORESERVE,
                           page_size);
  bool const commits_on_fault =
      actual_sparse.mapped && actual_sparse.initial_nonresident &&
      actual_sparse.touched_resident && actual_sparse.middle_stayed_sparse &&
      actual_sparse.dontneed_released;

  printf("actual_sparse_map_size_bytes=%llu\n",
         static_cast<unsigned long long>(size_t{1} << 40));
  printf("actual_sparse_map_mapped=%s\n",
         actual_sparse.mapped ? "yes" : "no");
  printf("actual_sparse_map_mmap_errno=%d\n", actual_sparse.map_errno);
  printf("actual_sparse_map_initial_nonresident=%s\n",
         actual_sparse.initial_nonresident ? "yes" : "no");
  printf("actual_sparse_map_touched_resident=%s\n",
         actual_sparse.touched_resident ? "yes" : "no");
  printf("actual_sparse_map_middle_stayed_sparse=%s\n",
         actual_sparse.middle_stayed_sparse ? "yes" : "no");
  printf("actual_sparse_map_dontneed_released=%s\n",
         actual_sparse.dontneed_released ? "yes" : "no");
  printf("commits_on_fault=%s\n", commits_on_fault ? "yes" : "no");
  printf("noreserve_sparse_map_mapped=%s\n",
         noreserve_sparse.mapped ? "yes" : "no");
  printf("noreserve_sparse_map_mmap_errno=%d\n", noreserve_sparse.map_errno);
  printf("noreserve_sparse_map_initial_nonresident=%s\n",
         noreserve_sparse.initial_nonresident ? "yes" : "no");
  printf("noreserve_sparse_map_middle_stayed_sparse=%s\n",
         noreserve_sparse.middle_stayed_sparse ? "yes" : "no");
  printf("noreserve_sparse_map_dontneed_released=%s\n",
         noreserve_sparse.dontneed_released ? "yes" : "no");

  auto const huge = probe_huge_pages();
  printf("huge_pages_nr_hugepages=%ld\n", huge.nr_hugepages);
  printf("huge_pages_size_kb=%ld\n", huge.hugepage_kb);
  printf("huge_pages_mmap_errno=%d\n", huge.map_errno);
  printf("large_pages_usable=%s\n", huge.usable ? "yes" : "no");
  printf("PASS: linux_host_capabilities\n");
#else
  printf("PASS: linux_host_capabilities_skipped_non_linux\n");
#endif

  return EXIT_SUCCESS;
}
