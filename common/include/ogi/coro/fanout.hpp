#pragma once

#include <ogi/type_traits.hpp>

namespace ogi {

// Exception-capturing first-wins fanout waits for every child for lifetime
// safety. The caller may then choose whether any child failure dominates, or
// whether a successfully committed winner dominates loser failures. The
// default is the conservative all-children policy used historically.
enum class fanout_error_policy : uint8_t {
  any_child_error,
  winner_over_loser_error,
};

struct fanout_options {
  fanout_error_policy errors{fanout_error_policy::any_child_error};
};

}  // namespace ogi
