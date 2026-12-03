#ifndef OGI_MAGIC_ABI_GLOBAL_HPP
#define OGI_MAGIC_ABI_GLOBAL_HPP

#include <new>

[[nodiscard]] void* operator new(ogi::magic::size_t size);
[[nodiscard]] void* operator new(ogi::magic::size_t size,
                                 std::align_val_t alignment);
[[nodiscard]] void* operator new(ogi::magic::size_t size,
                                 const std::nothrow_t&) noexcept;
[[nodiscard]] void* operator new(ogi::magic::size_t size,
                                 std::align_val_t alignment,
                                 const std::nothrow_t&) noexcept;

void operator delete(void* ptr) noexcept;
void operator delete(void* ptr, ogi::magic::size_t size) noexcept;
void operator delete(void* ptr, std::align_val_t alignment) noexcept;
void operator delete(void* ptr, ogi::magic::size_t size,
                     std::align_val_t alignment) noexcept;

[[nodiscard]] void* operator new[](ogi::magic::size_t size);
[[nodiscard]] void* operator new[](ogi::magic::size_t size,
                                   std::align_val_t alignment);
[[nodiscard]] void* operator new[](ogi::magic::size_t size,
                                   const std::nothrow_t&) noexcept;
[[nodiscard]] void* operator new[](ogi::magic::size_t size,
                                   std::align_val_t alignment,
                                   const std::nothrow_t&) noexcept;

void operator delete[](void* ptr) noexcept;
void operator delete[](void* ptr, ogi::magic::size_t size) noexcept;
void operator delete[](void* ptr, std::align_val_t alignment) noexcept;
void operator delete[](void* ptr, ogi::magic::size_t size,
                       std::align_val_t alignment) noexcept;

extern "C" {

int __cxa_guard_acquire(long long* guard_object);
void __cxa_guard_release(long long* guard_object) noexcept;
void __cxa_guard_abort(long long* guard_object) noexcept;

[[noreturn]] void __cxa_pure_virtual();
[[noreturn]] void __cxa_deleted_virtual();

int __cxa_thread_atexit(void (*dtor)(void*), void* obj, void* dso_handle);
int __cxa_atexit(void (*dtor)(void*), void* obj, void* dso_handle);

extern void* __dso_handle;

}  // extern "C"

#endif  // OGI_MAGIC_ABI_GLOBAL_HPP
