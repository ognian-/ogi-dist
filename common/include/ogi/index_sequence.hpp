#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

template <size_t... Is>
struct index_sequence {};

template <size_t N>
using make_index_sequence = index_sequence<__integer_pack(N)...>;

}  // namespace ogi
