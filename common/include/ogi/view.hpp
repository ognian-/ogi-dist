#pragma once

#include <ogi/locator.hpp>

namespace ogi {

template <typename>
struct interface;

template <typename>
struct storage;

template <typename T, std::meta::info I>
concept View = ^^T == I || Specialization<T, I>;

template <typename T, Locator<storage<T>> Loc = locate_own<storage<T>>>
class view : public interface<T> {
  template <typename>
  friend struct interface;

 public:
  explicit view(Loc locator) noexcept : locator_{ogi::move(locator)} {}

 private:
  [[no_unique_address]] Loc locator_;
};

}  // namespace ogi
