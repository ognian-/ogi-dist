#pragma once

#include <ogi/expected.hpp>
#include <ogi/index_sequence.hpp>
#include <ogi/new.hpp>
#include <ogi/resource.hpp>
#include <ogi/type_traits.hpp>

namespace ogi {

// Compile-time service dependency list. A service customizes service_traits
// to name the services which must already exist when it is constructed.
template <class... Services>
struct service_dependencies {};

// Service customization point. The default constructs a nothrow service in
// its caller-provided slot and calls stop() when one is available. A
// specialization may provide a templated construct(void*, Pack&) function to
// retrieve already-constructed dependencies through Pack::get<T>().
template <class Service>
struct service_traits {
  using dependencies = service_dependencies<>;
  static constexpr uint32_t required_capabilities = 0;

  template <class Pack>
  static Service* construct(void* storage, Pack&) noexcept {
    static_assert(
        requires { Service{}; },
        "services need a default constructor or specialized traits");
    static_assert(noexcept(Service{}),
                  "services must be nothrow constructible during commit");
    return ::new (storage) Service{};
  }

  static void stop(Service& service) noexcept {
    if constexpr (requires { service.stop(); }) {
      static_assert(noexcept(service.stop()),
                    "service stop() must be noexcept");
      service.stop();
    }
  }
};

template <class... Services>
struct service_pack_storage_tag {};

namespace detail {

template <class T, class... Ts>
inline constexpr size_t service_type_count_v =
    (size_t{0} + ... + (is_same_v<T, Ts> ? size_t{1} : size_t{0}));

template <class T, class... Ts>
consteval size_t service_type_index() {
  size_t index = 0;
  size_t result = sizeof...(Ts);
  ((is_same_v<T, Ts> ? (result = index, false) : (++index, false)), ...);
  return result;
}

template <class Service, class... Services, class... Dependencies>
consteval bool service_dependencies_present(
    service_dependencies<Dependencies...>) {
  return ((service_type_count_v<Dependencies, Services...> == 1) && ...);
}

template <class... Dependencies>
consteval bool service_dependency_list_unique(
    service_dependencies<Dependencies...>) {
  return ((service_type_count_v<Dependencies, Dependencies...> == 1) && ...);
}

template <class Service, class... Services, class... Dependencies>
consteval bool service_dependencies_precede(
    service_dependencies<Dependencies...>) {
  constexpr auto service_index = service_type_index<Service, Services...>();
  return ((service_type_index<Dependencies, Services...>() < service_index) &&
          ...);
}

template <class... Services>
consteval bool service_types_unique() {
  return ((service_type_count_v<Services, Services...> == 1) && ...);
}

template <class... Services>
consteval bool service_dependencies_complete() {
  return (service_dependencies_present<Services, Services...>(
              typename service_traits<Services>::dependencies{}) &&
          ...);
}

template <class... Services>
consteval bool service_dependency_lists_unique() {
  return (service_dependency_list_unique(
              typename service_traits<Services>::dependencies{}) &&
          ...);
}

template <class... Services>
consteval bool service_order_is_topological() {
  if constexpr (!service_dependencies_complete<Services...>()) return false;
  return (service_dependencies_precede<Services, Services...>(
              typename service_traits<Services>::dependencies{}) &&
          ...);
}

template <size_t I, class Head, class... Tail>
struct service_at_impl : service_at_impl<I - 1, Tail...> {};

template <class Head, class... Tail>
struct service_at_impl<0, Head, Tail...> {
  using type = Head;
};

template <size_t I, class... Services>
using service_at_t = typename service_at_impl<I, Services...>::type;

template <class Pack, class DependencyList>
class service_dependency_view;

template <class Pack, class... Dependencies>
class service_dependency_view<Pack, service_dependencies<Dependencies...>> {
  Pack* pack_;

 public:
  explicit service_dependency_view(Pack& pack) noexcept : pack_{&pack} {}

  template <class Service>
  Service& get() noexcept {
    static_assert(service_type_count_v<Service, Dependencies...> == 1,
                  "service construction may access only declared dependencies");
    return pack_->template get<Service>();
  }
};

}  // namespace detail

// Introspectable graph verdicts are separate from execution_context's hard
// assertions so plan tooling can diagnose a rejected graph without compiling
// a deliberately failing context instantiation.
template <class... Services>
struct service_graph_validation {
  static constexpr bool unique = detail::service_types_unique<Services...>();
  static constexpr bool dependencies_unique =
      unique && detail::service_dependency_lists_unique<Services...>();
  static constexpr bool dependencies_present =
      dependencies_unique &&
      detail::service_dependencies_complete<Services...>();
  // Requiring every dependency to precede its consumer gives construction
  // order directly and rejects every cycle: no cyclic graph has a topological
  // ordering.
  static constexpr bool topologically_ordered =
      dependencies_present &&
      detail::service_order_is_topological<Services...>();
  static constexpr bool valid =
      unique && dependencies_present && topologically_ordered;
};

// Static service graph over caller-owned storage. Validation is read-only;
// construction starts only after the complete layout and capability set have
// been accepted. Services start in template order, stop in reverse order, and
// are destroyed in reverse order. No registry nodes, RTTI, global new, or
// hidden synchronization are involved.
template <class... Services>
class execution_context {
 public:
  using storage_tag = service_pack_storage_tag<Services...>;
  static constexpr size_t service_count = sizeof...(Services);

  struct prepared_storage {
    prepared_resource_layout<storage_tag, service_count> layout{};
    resource_capabilities capabilities{};
  };

 private:
  void* services_[service_count == 0 ? 1 : service_count]{};
  size_t constructed_{};
  bool stopped_{};

  template <size_t I>
  using service_at = detail::service_at_t<I, Services...>;

  template <size_t I>
  void construct_one(const prepared_storage& prepared) noexcept {
    using service_type = service_at<I>;
    using traits = service_traits<service_type>;
    using dependency_view =
        detail::service_dependency_view<execution_context,
                                        typename traits::dependencies>;
    static_assert(
        noexcept(traits::construct(static_cast<void*>(nullptr),
                                   *static_cast<dependency_view*>(nullptr))),
        "service trait construct() must be noexcept");
    static_assert(
        is_same_v<decltype(traits::construct(
                      static_cast<void*>(nullptr),
                      *static_cast<dependency_view*>(nullptr))),
                  service_type*>,
        "service trait construct() must return the exact service pointer type");
    static_assert(
        noexcept(static_cast<service_type*>(nullptr)->~service_type()),
        "service destructor must be noexcept");
    auto const& region = prepared.layout[I];
    dependency_view dependencies{*this};
    auto* service = traits::construct(region.data(), dependencies);
    if (service != reinterpret_cast<service_type*>(region.data())) trap();
    services_[I] = service;
    ++constructed_;
  }

  template <size_t... Is>
  void construct_all(const prepared_storage& prepared,
                     index_sequence<Is...>) noexcept {
    (construct_one<Is>(prepared), ...);
  }

  template <size_t I>
  void stop_one() noexcept {
    using service_type = service_at<I>;
    static_assert(noexcept(service_traits<service_type>::stop(
                      *static_cast<service_type*>(nullptr))),
                  "service trait stop() must be noexcept");
    service_traits<service_type>::stop(
        *static_cast<service_type*>(services_[I]));
  }

  template <size_t... Is>
  void stop_all_reverse(index_sequence<Is...>) noexcept {
    (stop_one<service_count - size_t{1} - Is>(), ...);
  }

  template <size_t I>
  void destroy_one() noexcept {
    using service_type = service_at<I>;
    static_cast<service_type*>(services_[I])->~service_type();
    services_[I] = nullptr;
    --constructed_;
  }

  template <size_t... Is>
  void destroy_all_reverse(index_sequence<Is...>) noexcept {
    (destroy_one<service_count - size_t{1} - Is>(), ...);
  }

  static constexpr uint32_t capability_mask() noexcept {
    return (uint32_t{0} | ... |
            service_traits<Services>::required_capabilities);
  }

  [[nodiscard]] static constexpr expected<resource_layout<service_count>,
                                          resource_errc>
  make_layout() noexcept {
    resource_layout<service_count> layout{};
    size_t index = 0;
    bool ok = true;
    resource_errc error = resource_errc::unsupported_resource;
    auto append = [&]<class Service>() constexpr {
      if (!ok) return;
      auto result = layout.try_append(static_cast<uint32_t>(index + 1),
                                      resource_memory_kind::metadata,
                                      sizeof(Service), alignof(Service));
      if (!result) {
        ok = false;
        error = result.error();
      }
      ++index;
    };
    (append.template operator()<Services>(), ...);
    if (!ok) return unexpected{error};
    auto counts = layout.try_add_counts(service_count, 0, 0, 0);
    if (!counts) return unexpected{counts.error()};
    return layout;
  }

 public:
  static_assert(service_graph_validation<Services...>::unique,
                "execution_context service types must be unique");
  static_assert(service_graph_validation<Services...>::dependencies_unique,
                "execution_context dependency lists must be unique");
  static_assert(service_graph_validation<Services...>::dependencies_present,
                "execution_context dependency is missing or duplicated");
  static_assert(service_graph_validation<Services...>::topologically_ordered,
                "execution_context dependencies must precede consumers; cycles "
                "are invalid");

  [[nodiscard]] static constexpr expected<resource_requirements, resource_errc>
  requirements() noexcept {
    auto layout = make_layout();
    if (!layout) return unexpected{layout.error()};
    return layout->requirements();
  }

  [[nodiscard]] static constexpr expected<prepared_storage, resource_errc>
  try_prepare(borrowed_region<storage_tag> region,
              resource_capabilities capabilities =
                  resource_capabilities::all()) noexcept {
    auto layout = make_layout();
    if (!layout) return unexpected{layout.error()};
    auto capability_check = capabilities.validate(layout->requirements());
    if (!capability_check) return unexpected{capability_check.error()};
    if ((capability_mask() & ~capabilities.mask) != 0)
      return unexpected{resource_errc::unsupported_resource};
    auto bound = layout->try_bind(region);
    if (!bound) return unexpected{bound.error()};
    return prepared_storage{*bound, capabilities};
  }

  explicit execution_context(const prepared_storage& prepared) noexcept {
    if constexpr (service_count != 0)
      construct_all(prepared, make_index_sequence<service_count>{});
  }

  ~execution_context() noexcept {
    stop();
    if constexpr (service_count != 0)
      destroy_all_reverse(make_index_sequence<service_count>{});
    if (constructed_ != 0) trap();
  }

  execution_context(execution_context const&) = delete;
  execution_context& operator=(execution_context const&) = delete;
  execution_context(execution_context&&) = delete;
  execution_context& operator=(execution_context&&) = delete;

  void stop() noexcept {
    if (stopped_) return;
    if constexpr (service_count != 0)
      stop_all_reverse(make_index_sequence<service_count>{});
    stopped_ = true;
  }

  [[nodiscard]] bool stopped() const noexcept { return stopped_; }

  template <class Service>
  Service& get() noexcept {
    constexpr auto index = detail::service_type_index<Service, Services...>();
    static_assert(index < service_count, "service is not in this context");
    if (index >= constructed_ || services_[index] == nullptr) trap();
    return *static_cast<Service*>(services_[index]);
  }

  template <class Service>
  const Service& get() const noexcept {
    return const_cast<execution_context*>(this)->template get<Service>();
  }
};

template <class... Services>
using static_service_pack = execution_context<Services...>;

}  // namespace ogi
