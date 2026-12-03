#pragma once

#include <ogi/byte_callback_allocator.hpp>
#include <ogi/expected.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/storage_geometry.hpp>

namespace ogi {

// Fixed storage for a constructed prefix of possibly immovable non-CV objects. The
// callback facade is stored by value; its borrowed context outlives all owned
// allocations, including after an owner move. Constructors/destructors do not
// throw. There is no growth, element relocation, budget or allocation policy.
template<class T> class owned_object_array {
  static_assert(!is_array_v<T>);
  static_assert(is_same_v<T,remove_cv_t<T>>);
  static_assert(noexcept(static_cast<T*>(nullptr)->~T()));
  byte_callback_allocator allocator_{};
  byte* allocation_{};
  T* data_{};
  size_t size_{},capacity_{},requested_{};

  void take(owned_object_array& other) noexcept {
    allocator_=other.allocator_;allocation_=other.allocation_;data_=other.data_;
    size_=other.size_;capacity_=other.capacity_;requested_=other.requested_;
    other.allocator_={};other.allocation_=nullptr;other.data_=nullptr;
    other.size_=other.capacity_=other.requested_=0;
  }
 public:
  owned_object_array() noexcept = default;
  ~owned_object_array() noexcept {reset();}
  owned_object_array(const owned_object_array&)=delete;
  owned_object_array& operator=(const owned_object_array&)=delete;
  owned_object_array(owned_object_array&& other) noexcept {take(other);}
  owned_object_array& operator=(owned_object_array&& other) noexcept {
    if(this!=&other){reset();take(other);}return *this;
  }

  [[nodiscard]] static expected<size_t,resource_errc> allocation_bytes(size_t capacity) noexcept {
    if(!capacity)return size_t{0};
    constexpr auto padding=alignof(T)-1;
    if(capacity>(~size_t{0}-padding)/sizeof(T))
      return unexpected{resource_errc::arithmetic_overflow};
    return capacity*sizeof(T)+padding;
  }

  // Replace with an EMPTY bank. Rejection preserves every old object/address.
  // Both allocations coexist until the replacement has passed all checks; the
  // provider accounts that overlap. Fresh disjoint storage is its precondition.
  [[nodiscard]] expected<void,resource_errc> try_allocate(
      size_t capacity,byte_callback_allocator allocator) noexcept {
    const auto requested=allocation_bytes(capacity);
    if(!requested)return unexpected{requested.error()};
    if(!capacity){reset();return {};}
    if(!allocator.bound())return unexpected{resource_errc::invalid_region};
    const auto block=allocator.allocate(*requested);
    if(!block.data)return unexpected{resource_errc::capacity_exhausted};
    address_range address{};
    if(!checked_storage_range(block.data,*requested,1,1,address)){
      allocator.deallocate(block.data,*requested);
      return unexpected{resource_errc::arithmetic_overflow};
    }
    constexpr auto padding=uintptr_t(alignof(T)-1);
    auto* aligned=reinterpret_cast<T*>((address.begin+padding)&~padding);
    reset();allocator_=allocator;allocation_=block.data;data_=aligned;
    capacity_=capacity;requested_=*requested;return {};
  }

  // Only the constructed prefix is accessible. Arguments must not name the
  // destination unconstructed slot. Capacity failure invokes no constructor.
  template<class... Args>
  [[nodiscard]] expected<T*,resource_errc> try_emplace_back(Args&&... args) noexcept {
    static_assert(noexcept(T(static_cast<Args&&>(args)...)));
    if(size_==capacity_)return unexpected{resource_errc::insufficient_slots};
    auto* value=::new(static_cast<void*>(data_+size_)) T(static_cast<Args&&>(args)...);
    ++size_;return value;
  }

  // Replace one live object in place, without changing count or capacity.
  // Arguments must not alias the object being replaced or its subobjects.
  template<class... Args>
  [[nodiscard]] expected<T*,resource_errc> try_reconstruct_at(size_t index,Args&&... args) noexcept {
    static_assert(noexcept(T(static_cast<Args&&>(args)...)));
    if(index>=size_)return unexpected{resource_errc::insufficient_slots};
    auto* value=data_+index;value->~T();
    return ::new(static_cast<void*>(value)) T(static_cast<Args&&>(args)...);
  }

  void clear() noexcept {while(size_)data_[--size_].~T();}
  void reset() noexcept {
    clear();
    if(allocation_)allocator_.deallocate(allocation_,requested_);
    allocator_={};allocation_=nullptr;data_=nullptr;capacity_=requested_=0;
  }
  [[nodiscard]] size_t size() const noexcept {return size_;}
  [[nodiscard]] size_t capacity() const noexcept {return capacity_;}
  [[nodiscard]] T* data() noexcept {return data_;}
  [[nodiscard]] const T* data() const noexcept {return data_;}
  T& operator[](size_t index) noexcept {return data_[index];}
  const T& operator[](size_t index) const noexcept {return data_[index];}
};

} // namespace ogi
