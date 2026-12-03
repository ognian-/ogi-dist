#ifndef OGI_MAGIC_ABI_TYPEINFO_HPP
#define OGI_MAGIC_ABI_TYPEINFO_HPP

#include <typeinfo>
#include <ogi/magic/abi_exception.hpp>

namespace std {

class bad_cast : public exception {
 public:
  ~bad_cast() noexcept override;
  const char* what() const noexcept override;
};

class bad_typeid : public exception {
 public:
  ~bad_typeid() noexcept override;
  const char* what() const noexcept override;
};

}  // namespace std

namespace __cxxabiv1 {

class __fundamental_type_info : public std::type_info {
 public:
  ~__fundamental_type_info() override;
};

class __class_type_info : public std::type_info {
 public:
  ~__class_type_info() override;
};

class __si_class_type_info : public __class_type_info {
 public:
  ~__si_class_type_info() override;

  const __class_type_info* __base_type;
};

struct __base_class_type_info {
  const __class_type_info* __base_type;
  long __offset_flags;

  enum __offset_flags_masks {
    __virtual_mask = 0x1,
    __public_mask = 0x2,
    __offset_shift = 8
  };
};

class __vmi_class_type_info : public __class_type_info {
 public:
  ~__vmi_class_type_info() override;

  unsigned int __flags;
  unsigned int __base_count;
  __base_class_type_info __base_info[1];

  enum __flags_masks {
    __non_diamond_repeat_mask = 0x1,
    __diamond_shaped_mask = 0x2
  };
};

class __pbase_type_info : public std::type_info {
 public:
  ~__pbase_type_info() override;

  unsigned int __flags;
  const std::type_info* __pointee;

  enum __masks {
    __const_mask = 0x01,
    __volatile_mask = 0x02,
    __restrict_mask = 0x04,
    __incomplete_mask = 0x08,
    __incomplete_class_mask = 0x10,
    __transaction_safe_mask = 0x20,
    __noexcept_mask = 0x40
  };
};

class __pointer_type_info : public __pbase_type_info {
 public:
  ~__pointer_type_info() override;
};

class __pointer_to_member_type_info : public __pbase_type_info {
 public:
  ~__pointer_to_member_type_info() override;

  const __class_type_info* __context;
};

class __enum_type_info : public std::type_info {
 public:
  ~__enum_type_info() override;
};

}  // namespace __cxxabiv1

namespace abi = __cxxabiv1;

extern "C" {

void* __dynamic_cast(const void* src_ptr,
                     const __cxxabiv1::__class_type_info* src_type,
                     const __cxxabiv1::__class_type_info* dst_type,
                     long src2dst_offset);

}  // extern "C"

#endif  // OGI_MAGIC_ABI_TYPEINFO_HPP
