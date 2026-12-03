#pragma once

#include <meta>

#include <ogi/type_traits.hpp>

namespace ogi {

// ── core language concepts ──────────────────────────────────────────

template <class T, class U>
concept SameAs = is_same_v<T, U>;

template <class From, class To>
concept ConvertibleTo = is_convertible_v<From, To> &&
                        requires(From (&f)()) { static_cast<To>(f()); };

template <class T, class... Args>
concept ConstructibleFrom = is_constructible_v<T, Args...>;

template <class T>
concept DefaultInitializable = is_constructible_v<T> && requires { T{}; };

// ── additional concepts ──────────────────────────────────────────

template <typename T>
concept Structural = requires { []<T>() {}; };

template <typename T>
concept TemplateInstantiation = has_template_arguments(^^T);

template <typename T, std::meta::info Tmp>
concept Specialization = TemplateInstantiation<T> and template_of(^^T) == Tmp;

template <typename T>
concept Enum = is_enum_v<T>;

}  // namespace ogi
