#pragma once

namespace ogi {

// ── intrusive_stack ────────────────────────────────────────────────
//
// Non-owning singly-linked LIFO stack where the "next" pointer is a
// member of the stored node type `T` chosen by the non-type template
// parameter `Next`.  Callers retain ownership of the node storage —
// nodes typically live on coroutine frames, inside stop_callback
// RAII objects, or in other caller-owned regions — and the stack
// only manages the head pointer and the push/pop/drain/reverse/
// erase transitions on that pointer.
//
// Usage:
//
//   struct waiter_node {
//     std::coroutine_handle<> handle;
//     waiter_node* next;
//   };
//
//   intrusive_stack<waiter_node, &waiter_node::next> waiters;
//   waiters.push(&frame_node);
//   if (!waiters.empty()) waiters.pop()->handle.resume();
//   auto* all = waiters.drain();
//
// Operations are O(1) except `erase` and `reverse`, which are O(n).
// All operations are `noexcept`.  The class is non-copyable and
// non-movable; callers typically hold an instance as a class member
// protected by an external lock (spinlock or pthread mutex).
//
// Design notes.
//
// (1) The primitive is NOT atomic.  Callers that hold the head
//     pointer under a spinlock (async_semaphore, async_barrier,
//     async_latch, channel<T>, stop_state) call into the stack
//     while holding their lock, exactly as the hand-rolled
//     equivalents did.  Callers whose head pointer is multiplexed
//     into an atomic state word (async_event::state_) cannot use the
//     stack instance at all, because the low bits of the uintptr_t
//     encode a non-pointer sentinel.  async_mutex uses a separate
//     fair FIFO queue protected by its own short spinlock rather
//     than this LIFO stack.
//
// (2) `push()` overwrites `node->*Next` unconditionally.  The
//     caller must not care about the prior value of that slot;
//     this matches the hand-rolled "node.next = list; list = &node;"
//     idiom at every call site.
//
// (3) `drain()` returns the old head and empties the stack in one
//     step — the common "detach under the lock, walk outside the
//     lock" pattern.  It is distinct from iterating `pop()` in a
//     loop, which also works but requires the caller to carry the
//     loop state.
//
// (4) `reverse()` is a static template member for call sites such
//     as execution_context::reverse_destroy that operate on a raw
//     head pointer, not on an `intrusive_stack` instance.  Exposing
//     it as a static member keeps the `Next` template parameter bound
//     by the usual `intrusive_stack<T, &T::next>::reverse(head)`
//     syntax without forcing the caller to manage a temporary
//     instance just for the one call.
//
// (5) `erase()` scans the list and unlinks the first occurrence
//     that matches `node` by pointer identity.  Used by
//     `stop_callback`'s destructor to deregister a specific
//     callback from the middle of the list — the only migration
//     site that needs arbitrary removal.  O(n) in the list length.

template <class T, T* T::*Next>
class intrusive_stack {
  T* head_{nullptr};

 public:
  constexpr intrusive_stack() noexcept = default;

  intrusive_stack(intrusive_stack const&) = delete;
  intrusive_stack& operator=(intrusive_stack const&) = delete;

  bool empty() const noexcept { return head_ == nullptr; }

  // Push a node at the head.  Overwrites `node->*Next`.
  void push(T* node) noexcept {
    node->*Next = head_;
    head_ = node;
  }

  // Pop the head node, or return nullptr if empty.
  T* pop() noexcept {
    T* node = head_;
    if (node) head_ = node->*Next;
    return node;
  }

  // Detach the whole list at once.  Returns the previous head and
  // leaves the stack empty.
  T* drain() noexcept {
    T* old = head_;
    head_ = nullptr;
    return old;
  }

  // Remove the first occurrence of `node` by pointer identity.
  // Returns true if the node was found and unlinked.  O(n).
  bool erase(T* node) noexcept {
    T** pp = &head_;
    while (*pp) {
      if (*pp == node) {
        *pp = (*pp)->*Next;
        return true;
      }
      pp = &((*pp)->*Next);
    }
    return false;
  }

  // Reverse an independently-detached list (one that does not live
  // inside any `intrusive_stack` instance) and return the new head.
  // Static because callers such as execution_context::reverse_destroy operate
  // on a raw head pointer.  O(n).
  static T* reverse(T* list) noexcept {
    T* prev = nullptr;
    while (list) {
      T* next = list->*Next;
      list->*Next = prev;
      prev = list;
      list = next;
    }
    return prev;
  }
};

}  // namespace ogi
