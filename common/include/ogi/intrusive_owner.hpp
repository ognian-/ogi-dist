#pragma once

namespace ogi {

// One strong reference to consumer-owned intrusive storage. Policy declares
// static bool try_retain(T*) noexcept and static void release(T*) noexcept;
// the latter consumes one reference, including final disposal. Both receive
// nonnull pointers only. T may remain incomplete beside those declarations.
//
// There is no allocation, control block, default count/provider policy or weak
// reference. The payload's provider/release context outlives all strong owners.
// A live source reference anchors sharing. Count synchronization belongs to
// Policy; concurrent handle mutation and lifecycle reentry are excluded.
// Read-only get() observation from final release may inspect cleared slots.
template<class T,class Policy> class intrusive_owner {
  T* pointer_{};
  static_assert(noexcept(Policy::try_retain(static_cast<T*>(nullptr))));
  static_assert(noexcept(Policy::release(static_cast<T*>(nullptr))));

 public:
  intrusive_owner() noexcept = default;
  ~intrusive_owner() noexcept {clear();}
  intrusive_owner(const intrusive_owner&)=delete;
  intrusive_owner& operator=(const intrusive_owner&)=delete;
  intrusive_owner(intrusive_owner&& other) noexcept:pointer_{other.release()}{}
  intrusive_owner& operator=(intrusive_owner&& other) noexcept {
    if(this!=&other){
      auto* incoming=other.release();
      clear();pointer_=incoming;
    }
    return *this;
  }

  [[nodiscard]] T* get() const noexcept {return pointer_;}
  [[nodiscard]] T* operator->() const noexcept {return pointer_;}
  [[nodiscard]] T& operator*() const noexcept {return *pointer_;}
  explicit operator bool() const noexcept {return pointer_!=nullptr;}

  // Remove the owning slot before possible final destruction. Empty/repeated
  // clear performs no policy call.
  void clear() noexcept {
    auto* old=release();
    if(old)Policy::release(old);
  }

  // Consume the caller's already-owned reference, with no retain. For an
  // equal pointer the caller must still supply a SEPARATE owned reference.
  void reset_adopt(T* incoming) noexcept {clear();pointer_=incoming;}

  // Transfer exactly this reference to the caller, without a policy call.
  [[nodiscard]] T* release() noexcept {
    auto* old=pointer_;pointer_=nullptr;return old;
  }

  // Acquisition precedes replacement; refusal preserves both handles. Equal
  // pointers are a no-op. An empty source successfully clears this handle.
  [[nodiscard]] bool try_share_from(const intrusive_owner& source) noexcept {
    auto* incoming=source.pointer_;
    if(pointer_==incoming)return true;
    if(incoming&&!Policy::try_retain(incoming))return false;
    clear();pointer_=incoming;return true;
  }
};

} // namespace ogi
