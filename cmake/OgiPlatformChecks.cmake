include_guard(GLOBAL)

include(CheckCXXSourceCompiles)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" AND
   NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  message(FATAL_ERROR
    "ogi::common has runtime backends only for native Linux and FreeBSD; "
    "detected '${CMAKE_SYSTEM_NAME}'. No backend is selected silently.")
endif()

set(OGI_EXPECT_LIBC "auto" CACHE STRING
  "Expected Linux libc for this native lane: auto, glibc, or musl")
set_property(CACHE OGI_EXPECT_LIBC PROPERTY STRINGS auto glibc musl)
string(TOLOWER "${OGI_EXPECT_LIBC}" _ogi_expected_libc)
if(NOT _ogi_expected_libc MATCHES "^(auto|glibc|musl)$")
  message(FATAL_ERROR
    "Unsupported OGI_EXPECT_LIBC='${OGI_EXPECT_LIBC}'; expected auto, glibc, or musl.")
endif()

execute_process(
  COMMAND "${CMAKE_CXX_COMPILER}" -dumpmachine
  OUTPUT_VARIABLE OGI_TARGET_TRIPLE
  OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE _ogi_dumpmachine_result)
if(NOT _ogi_dumpmachine_result EQUAL 0 OR OGI_TARGET_TRIPLE STREQUAL "")
  message(FATAL_ERROR
    "Unable to determine the target triple from '${CMAKE_CXX_COMPILER} -dumpmachine'.")
endif()
set(OGI_TARGET_TRIPLE "${OGI_TARGET_TRIPLE}" CACHE INTERNAL
  "Compiler target triple used by the libogi platform checks")

set(_ogi_saved_required_flags "${CMAKE_REQUIRED_FLAGS}")
set(_ogi_saved_required_definitions "${CMAKE_REQUIRED_DEFINITIONS}")
set(_ogi_saved_required_includes "${CMAKE_REQUIRED_INCLUDES}")
set(_ogi_saved_required_libraries "${CMAKE_REQUIRED_LIBRARIES}")
set(_ogi_saved_try_compile_target_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")

set(CMAKE_REQUIRED_FLAGS "${CMAKE_REQUIRED_FLAGS} -std=c++26")
set(CMAKE_REQUIRED_LIBRARIES Threads::Threads)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
endif()

function(_ogi_check_capability variable source)
  check_cxx_source_compiles("${source}" ${variable})
  set(${variable} "${${variable}}" PARENT_SCOPE)
endfunction()

set(OGI_PLATFORM_LINUX 0)
set(OGI_PLATFORM_FREEBSD 0)
set(OGI_LIBC_GLIBC 0)
set(OGI_LIBC_MUSL 0)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(OGI_PLATFORM_LINUX 1)
  _ogi_check_capability(OGI_HAVE_GLIBC [=[
    #include <features.h>
    #ifndef __GLIBC__
    #error "not glibc"
    #endif
    int main() { return 0; }
  ]=])
  if(OGI_HAVE_GLIBC)
    set(OGI_LINUX_LIBC "glibc")
    set(OGI_LIBC_GLIBC 1)
  elseif(OGI_TARGET_TRIPLE MATCHES "musl")
    set(OGI_LINUX_LIBC "musl")
    set(OGI_LIBC_MUSL 1)
  else()
    message(FATAL_ERROR
      "Linux target '${OGI_TARGET_TRIPLE}' is neither detected glibc nor an explicit musl triple.")
  endif()
  if(NOT _ogi_expected_libc STREQUAL "auto" AND
     NOT _ogi_expected_libc STREQUAL OGI_LINUX_LIBC)
    message(FATAL_ERROR
      "Native lane requested libc '${_ogi_expected_libc}', but compiler "
      "'${CMAKE_CXX_COMPILER}' targets '${OGI_LINUX_LIBC}' (${OGI_TARGET_TRIPLE}).")
  endif()
else()
  set(OGI_PLATFORM_FREEBSD 1)
  set(OGI_LINUX_LIBC "not-linux")
  if(NOT _ogi_expected_libc STREQUAL "auto")
    message(FATAL_ERROR
      "OGI_EXPECT_LIBC applies only to Linux lanes; FreeBSD requires 'auto'.")
  endif()
endif()
set(OGI_LINUX_LIBC "${OGI_LINUX_LIBC}" CACHE INTERNAL
  "Detected Linux libc family, or not-linux")

_ogi_check_capability(OGI_HAVE_PTHREAD_ATTR_SETSTACKSIZE [=[
  #include <pthread.h>
  int main() { pthread_attr_t a{}; return ::pthread_attr_setstacksize(&a, 65536); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_ATTR_SETGUARDSIZE [=[
  #include <pthread.h>
  int main() { pthread_attr_t a{}; return ::pthread_attr_setguardsize(&a, 4096); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_ATTR_SETSTACK [=[
  #include <pthread.h>
  int main() { pthread_attr_t a{}; return ::pthread_attr_setstack(&a, nullptr, 65536); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR [=[
  #include <pthread.h>
  int main() { pthread_attr_t a{}; return ::pthread_attr_setstackaddr(&a, nullptr); }
]=])
_ogi_check_capability(OGI_HAVE_CPU_SET [=[
  #include <sched.h>
  int main() { cpu_set_t s{}; CPU_ZERO(&s); CPU_SET(0, &s); return CPU_ISSET(0, &s) ? 0 : 1; }
]=])
# A toolchain may use static libraries for ordinary try-compiles. The
# declaration alone cannot establish that the consumer can link this call.
block(SCOPE_FOR VARIABLES PROPAGATE OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
  list(APPEND CMAKE_REQUIRED_LINK_OPTIONS -nodefaultlibs)
  list(APPEND CMAKE_REQUIRED_LIBRARIES gcc c)
  _ogi_check_capability(OGI_LINKS_PTHREAD_ATTR_SETAFFINITY_NP [=[
    #include <pthread.h>
    #include <sched.h>
    #if defined(__FreeBSD__)
    #include <pthread_np.h>
    #include <sys/cpuset.h>
    using native_cpu_set = cpuset_t;
    #else
    using native_cpu_set = cpu_set_t;
    #endif
    int main() {
      pthread_attr_t attr{};
      native_cpu_set cpus{};
      return ::pthread_attr_setaffinity_np(&attr, sizeof(cpus), &cpus);
    }
  ]=])
  set(OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP "${OGI_LINKS_PTHREAD_ATTR_SETAFFINITY_NP}")
endblock()
_ogi_check_capability(OGI_HAVE_PTHREAD_SETAFFINITY_NP [=[
  #include <pthread.h>
  #include <sched.h>
  int main() { cpu_set_t s{}; return ::pthread_setaffinity_np(::pthread_self(), sizeof(s), &s); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_GETAFFINITY_NP [=[
  #include <pthread.h>
  #include <sched.h>
  int main() { cpu_set_t s{}; return ::pthread_getaffinity_np(::pthread_self(), sizeof(s), &s); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_SETNAME_NP_2 [=[
  #include <pthread.h>
  int main() { return ::pthread_setname_np(::pthread_self(), "ogi-probe"); }
]=])
_ogi_check_capability(OGI_HAVE_PTHREAD_SET_NAME_NP_2 [=[
  #include <pthread.h>
  #if defined(__FreeBSD__)
  #include <pthread_np.h>
  #endif
  int main() { ::pthread_set_name_np(::pthread_self(), "ogi-probe"); return 0; }
]=])

_ogi_check_capability(OGI_HAVE_VM_BASELINE [=[
  #include <sys/mman.h>
  int main() {
    void* p = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 1;
    unsigned char resident{};
    (void)::mincore(p, 4096, &resident);
    (void)::madvise(p, 4096, MADV_NORMAL);
    (void)::mlock(p, 4096);
    (void)::munlock(p, 4096);
    return ::munmap(p, 4096);
  }
]=])

foreach(_ogi_vm_constant IN ITEMS
    MAP_STACK MAP_NORESERVE MAP_HUGETLB MAP_NOSYNC MAP_GUARD MAP_EXCL
    MAP_NOCORE MAP_PREFAULT_READ MAP_ALIGNED_SUPER MADV_FREE MADV_NOSYNC
    MADV_AUTOSYNC MADV_NOCORE MADV_CORE MADV_PROTECT)
  _ogi_check_capability(OGI_HAVE_${_ogi_vm_constant} "
    #include <sys/mman.h>
    #ifndef ${_ogi_vm_constant}
    #error \"${_ogi_vm_constant} unavailable\"
    #endif
    int main() { return static_cast<int>(${_ogi_vm_constant}) == -1; }")
endforeach()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  _ogi_check_capability(OGI_HAVE_LINUX_FUTEX [=[
    #include <linux/futex.h>
    #include <sys/syscall.h>
    #include <unistd.h>
    int main() { unsigned v{}; return static_cast<int>(::syscall(SYS_futex, &v, FUTEX_WAKE_PRIVATE, 0, nullptr, nullptr, 0)); }
  ]=])
  _ogi_check_capability(OGI_HAVE_LINUX_EPOLL_EVENTFD [=[
    #include <sys/epoll.h>
    #include <sys/eventfd.h>
    #include <unistd.h>
    int main() {
      int ep = ::epoll_create1(EPOLL_CLOEXEC);
      int ev = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
      if (ep >= 0) ::close(ep);
      if (ev >= 0) ::close(ev);
      return 0;
    }
  ]=])
  if(NOT OGI_HAVE_LINUX_FUTEX OR NOT OGI_HAVE_LINUX_EPOLL_EVENTFD)
    message(FATAL_ERROR
      "The Linux runtime requires raw futex and epoll/eventfd capabilities.")
  endif()
else()
  _ogi_check_capability(OGI_HAVE_FREEBSD_UMTX [=[
    #include <sys/types.h>
    #include <sys/umtx.h>
    int main() { unsigned v{}; return _umtx_op(&v, UMTX_OP_WAKE_PRIVATE, 0, nullptr, nullptr); }
  ]=])
  _ogi_check_capability(OGI_HAVE_FREEBSD_KQUEUE [=[
    #include <sys/event.h>
    #include <unistd.h>
    int main() { int fd = ::kqueue(); if (fd >= 0) ::close(fd); return 0; }
  ]=])
  if(NOT OGI_HAVE_FREEBSD_UMTX OR NOT OGI_HAVE_FREEBSD_KQUEUE)
    message(FATAL_ERROR
      "The FreeBSD runtime requires _umtx_op and kqueue capabilities.")
  endif()
endif()

if(NOT OGI_HAVE_VM_BASELINE OR NOT OGI_HAVE_MAP_STACK OR
   NOT OGI_HAVE_MADV_FREE OR NOT OGI_HAVE_CPU_SET)
  message(FATAL_ERROR
    "The selected runtime platform lacks required VM/CPU-set primitives "
    "(mmap family, MAP_STACK, MADV_FREE, or CPU_SET).")
endif()

option(OGI_REQUIRE_PTHREAD_ATTR_STACK_ADDRESS
  "Fail configure unless pthread_attr_setstackaddr is available" OFF)
option(OGI_REQUIRE_PTHREAD_ATTR_AFFINITY
  "Fail configure unless pthread_attr_setaffinity_np is available" OFF)
option(OGI_REQUIRE_PTHREAD_THREAD_AFFINITY
  "Fail configure unless pthread_set/getaffinity_np are available" OFF)
option(OGI_REQUIRE_PTHREAD_NAMING
  "Fail configure unless a supported two-argument pthread naming API is available" OFF)

if(OGI_REQUIRE_PTHREAD_ATTR_STACK_ADDRESS AND
   NOT OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR)
  message(FATAL_ERROR
    "OGI_REQUIRE_PTHREAD_ATTR_STACK_ADDRESS is ON, but pthread_attr_setstackaddr is unavailable.")
endif()
if(OGI_REQUIRE_PTHREAD_ATTR_AFFINITY AND
   NOT OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP)
  message(FATAL_ERROR
    "OGI_REQUIRE_PTHREAD_ATTR_AFFINITY is ON, but pthread_attr_setaffinity_np is unavailable.")
endif()
if(OGI_REQUIRE_PTHREAD_THREAD_AFFINITY AND
   (NOT OGI_HAVE_PTHREAD_SETAFFINITY_NP OR
    NOT OGI_HAVE_PTHREAD_GETAFFINITY_NP))
  message(FATAL_ERROR
    "OGI_REQUIRE_PTHREAD_THREAD_AFFINITY is ON, but live-thread affinity is unavailable.")
endif()
if(OGI_REQUIRE_PTHREAD_NAMING AND
   NOT OGI_HAVE_PTHREAD_SETNAME_NP_2 AND
   NOT OGI_HAVE_PTHREAD_SET_NAME_NP_2)
  message(FATAL_ERROR
    "OGI_REQUIRE_PTHREAD_NAMING is ON, but no supported pthread naming API is available.")
endif()

set(OGI_GENERATED_INCLUDE_DIR
  "${PROJECT_BINARY_DIR}/generated/include" CACHE INTERNAL
  "Generated libogi public include directory")
file(MAKE_DIRECTORY "${OGI_GENERATED_INCLUDE_DIR}/ogi")
configure_file(
  "${PROJECT_SOURCE_DIR}/cmake/OgiPlatformConfig.hpp.in"
  "${OGI_GENERATED_INCLUDE_DIR}/ogi/config.hpp"
  @ONLY)

message(STATUS
  "libogi platform: ${CMAKE_SYSTEM_NAME} ${OGI_TARGET_TRIPLE}; libc=${OGI_LINUX_LIBC}")
message(STATUS
  "libogi pthread capabilities: attr_stack=${OGI_HAVE_PTHREAD_ATTR_SETSTACK}; "
  "attr_stackaddr=${OGI_HAVE_PTHREAD_ATTR_SETSTACKADDR}; "
  "attr_affinity=${OGI_HAVE_PTHREAD_ATTR_SETAFFINITY_NP}; "
  "thread_affinity=${OGI_HAVE_PTHREAD_SETAFFINITY_NP}/${OGI_HAVE_PTHREAD_GETAFFINITY_NP}; "
  "naming=${OGI_HAVE_PTHREAD_SETNAME_NP_2}/${OGI_HAVE_PTHREAD_SET_NAME_NP_2}")

set(CMAKE_REQUIRED_FLAGS "${_ogi_saved_required_flags}")
set(CMAKE_REQUIRED_DEFINITIONS "${_ogi_saved_required_definitions}")
set(CMAKE_REQUIRED_INCLUDES "${_ogi_saved_required_includes}")
set(CMAKE_REQUIRED_LIBRARIES "${_ogi_saved_required_libraries}")
set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_ogi_saved_try_compile_target_type}")

unset(_ogi_dumpmachine_result)
unset(_ogi_expected_libc)
unset(_ogi_saved_required_flags)
unset(_ogi_saved_required_definitions)
unset(_ogi_saved_required_includes)
unset(_ogi_saved_required_libraries)
unset(_ogi_saved_try_compile_target_type)
unset(_ogi_vm_constant)
