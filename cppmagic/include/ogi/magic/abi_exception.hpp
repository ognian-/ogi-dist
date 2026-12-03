#ifndef OGI_MAGIC_ABI_EXCEPTION_HPP
#define OGI_MAGIC_ABI_EXCEPTION_HPP

#include <ogi/magic/cstddef.hpp>
#include <ogi/magic/abi_exception_base.hpp>

namespace std {

class bad_exception : public exception {
 public:
  ~bad_exception() noexcept override;
  const char* what() const noexcept override;
};

class bad_alloc : public exception {
 public:
  ~bad_alloc() noexcept override;
  const char* what() const noexcept override;
};

class bad_array_new_length : public bad_alloc {
 public:
  ~bad_array_new_length() noexcept override;
  const char* what() const noexcept override;
};

using terminate_handler = void (*)();

[[noreturn]] void terminate() noexcept;
terminate_handler set_terminate(terminate_handler f) noexcept;
terminate_handler get_terminate() noexcept;

int uncaught_exceptions() noexcept;

// Match libstdc++'s ABI: the public std::exception_ptr name is a using-declared
// class from std::__exception_ptr, so functions taking it mangle to the same
// symbols provided by libstdc++ even though libogi builds with -nostdinc++.
namespace __exception_ptr {
class exception_ptr;
}

using __exception_ptr::exception_ptr;

exception_ptr current_exception() noexcept;
[[noreturn]] void rethrow_exception(exception_ptr p);

namespace __exception_ptr {

using std::rethrow_exception;  // ADL compatibility with libstdc++.

class exception_ptr {
  void* _M_exception_object;

  explicit exception_ptr(void* p) noexcept : _M_exception_object(p) {
    if (_M_exception_object) _M_addref();
  }

  void _M_addref() noexcept;
  void _M_release() noexcept;

  friend exception_ptr std::current_exception() noexcept;
  friend void std::rethrow_exception(exception_ptr);

 public:
  exception_ptr() noexcept : _M_exception_object(nullptr) {}
  exception_ptr(decltype(nullptr)) noexcept : _M_exception_object(nullptr) {}

  exception_ptr(const exception_ptr& other) noexcept
      : _M_exception_object(other._M_exception_object) {
    if (_M_exception_object) _M_addref();
  }

  exception_ptr(exception_ptr&& other) noexcept
      : _M_exception_object(other._M_exception_object) {
    other._M_exception_object = nullptr;
  }

  ~exception_ptr() noexcept {
    if (_M_exception_object) _M_release();
  }

  exception_ptr& operator=(const exception_ptr& other) noexcept {
    exception_ptr(other).swap(*this);
    return *this;
  }

  exception_ptr& operator=(exception_ptr&& other) noexcept {
    exception_ptr(static_cast<exception_ptr&&>(other)).swap(*this);
    return *this;
  }

  exception_ptr& operator=(decltype(nullptr)) noexcept {
    exception_ptr(nullptr).swap(*this);
    return *this;
  }

  explicit operator bool() const noexcept { return _M_exception_object; }

  void swap(exception_ptr& other) noexcept {
    void* tmp = _M_exception_object;
    _M_exception_object = other._M_exception_object;
    other._M_exception_object = tmp;
  }

  friend bool operator==(const exception_ptr& a,
                         const exception_ptr& b) noexcept {
    return a._M_exception_object == b._M_exception_object;
  }
};

inline void swap(exception_ptr& a, exception_ptr& b) noexcept { a.swap(b); }

}  // namespace __exception_ptr

using __exception_ptr::swap;

template <class E>
exception_ptr make_exception_ptr(E e) noexcept {
#if __has_feature(cxx_exceptions) || defined(__EXCEPTIONS)
  try {
    throw e;
  } catch (...) {
    return current_exception();
  }
#else
  return exception_ptr();
#endif
}

class nested_exception {
 public:
  nested_exception() noexcept : ptr_(current_exception()) {}
  nested_exception(const nested_exception&) noexcept = default;
  nested_exception& operator=(const nested_exception&) noexcept = default;
  virtual ~nested_exception() noexcept;

  [[noreturn]] void rethrow_nested() const;

  exception_ptr nested_ptr() const noexcept { return ptr_; }

 private:
  exception_ptr ptr_;
};

}  // namespace std

extern "C" {

void* __cxa_allocate_exception(ogi::magic::size_t thrown_size) noexcept;
void __cxa_free_exception(void* thrown_exception) noexcept;

[[noreturn]] void __cxa_throw(void* thrown_exception, void* tinfo,
                              void (*dest)(void*));

void* __cxa_begin_catch(void* exception_object) noexcept;
void __cxa_end_catch();
[[noreturn]] void __cxa_rethrow();

int __cxa_uncaught_exceptions() noexcept;

[[noreturn]] void __cxa_call_terminate(void* exception) noexcept;

char* __cxa_demangle(const char* mangled_name, char* output_buffer,
                     ogi::magic::size_t* length, int* status);

}  // extern "C"

#endif  // OGI_MAGIC_ABI_EXCEPTION_HPP
