#pragma once

#include <ogi/magic/atomic.hpp>

namespace ogi {

using magic::memory_order;

using magic::atomic_add_fetch;
using magic::atomic_always_lock_free;
using magic::atomic_and_fetch;
using magic::atomic_clear;
using magic::atomic_compare_exchange_strong;
using magic::atomic_compare_exchange_weak;
using magic::atomic_exchange;
using magic::atomic_fetch_add;
using magic::atomic_fetch_and;
using magic::atomic_fetch_or;
using magic::atomic_fetch_sub;
using magic::atomic_fetch_xor;
using magic::atomic_is_lock_free;
using magic::atomic_load;
using magic::atomic_or_fetch;
using magic::atomic_signal_fence;
using magic::atomic_store;
using magic::atomic_sub_fetch;
using magic::atomic_test_and_set;
using magic::atomic_thread_fence;
using magic::atomic_xor_fetch;

}  // namespace ogi
