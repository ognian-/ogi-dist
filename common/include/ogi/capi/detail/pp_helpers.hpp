#pragma once

// Preprocessor utilities for CAPI_ENUM / CAPI_ENUM_ALIAS macros.

// ── Token pasting ────────────────────────────────────────────────────

#define CAPI_DETAIL_CAT_(a, b) a##b
#define CAPI_DETAIL_CAT(a, b) CAPI_DETAIL_CAT_(a, b)

#define CAPI_DETAIL_EXPAND(...) __VA_ARGS__

// ── Pair extraction: (CppName, CValue) ───────────────────────────────

#define CAPI_DETAIL_PAIR_FIRST_(a, b) a
#define CAPI_DETAIL_PAIR_SECOND_(a, b) b
#define CAPI_DETAIL_PAIR_FIRST(pair) \
  CAPI_DETAIL_EXPAND(CAPI_DETAIL_PAIR_FIRST_ pair)
#define CAPI_DETAIL_PAIR_SECOND(pair) \
  CAPI_DETAIL_EXPAND(CAPI_DETAIL_PAIR_SECOND_ pair)

// ── Argument counting (up to 32) ────────────────────────────────────

#define CAPI_DETAIL_NARGS(...)                                                 \
  CAPI_DETAIL_EXPAND(CAPI_DETAIL_ARG_N(                                        \
      __VA_ARGS__, 32, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, \
      17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0))

#define CAPI_DETAIL_ARG_N(_1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12,   \
                          _13, _14, _15, _16, _17, _18, _19, _20, _21, _22,    \
                          _23, _24, _25, _26, _27, _28, _29, _30, _31, _32, N, \
                          ...)                                                 \
  N

// ── FOR_EACH: apply macro(x) to each variadic arg ───────────────────

#define CAPI_DETAIL_FE_1(m, x) m(x)
#define CAPI_DETAIL_FE_2(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_1(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_3(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_2(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_4(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_3(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_5(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_4(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_6(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_5(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_7(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_6(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_8(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_7(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_9(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_8(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_10(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_9(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_11(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_10(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_12(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_11(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_13(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_12(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_14(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_13(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_15(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_14(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_16(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_15(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_17(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_16(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_18(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_17(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_19(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_18(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_20(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_19(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_21(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_20(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_22(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_21(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_23(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_22(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_24(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_23(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_25(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_24(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_26(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_25(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_27(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_26(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_28(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_27(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_29(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_28(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_30(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_29(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_31(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_30(m, __VA_ARGS__))
#define CAPI_DETAIL_FE_32(m, x, ...) \
  m(x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE_31(m, __VA_ARGS__))

#define CAPI_DETAIL_FOR_EACH(macro, ...) \
  CAPI_DETAIL_EXPAND(CAPI_DETAIL_CAT(    \
      CAPI_DETAIL_FE_, CAPI_DETAIL_NARGS(__VA_ARGS__))(macro, __VA_ARGS__))

// ── FOR_EACH1: apply macro(ctx, x) to each variadic arg ─────────────

#define CAPI_DETAIL_FE1_1(m, c, x) m(c, x)
#define CAPI_DETAIL_FE1_2(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_1(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_3(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_2(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_4(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_3(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_5(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_4(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_6(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_5(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_7(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_6(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_8(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_7(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_9(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_8(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_10(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_9(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_11(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_10(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_12(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_11(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_13(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_12(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_14(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_13(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_15(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_14(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_16(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_15(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_17(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_16(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_18(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_17(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_19(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_18(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_20(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_19(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_21(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_20(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_22(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_21(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_23(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_22(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_24(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_23(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_25(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_24(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_26(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_25(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_27(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_26(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_28(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_27(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_29(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_28(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_30(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_29(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_31(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_30(m, c, __VA_ARGS__))
#define CAPI_DETAIL_FE1_32(m, c, x, ...) \
  m(c, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE1_31(m, c, __VA_ARGS__))

#define CAPI_DETAIL_FOR_EACH1(macro, ctx, ...)                           \
  CAPI_DETAIL_EXPAND(                                                    \
      CAPI_DETAIL_CAT(CAPI_DETAIL_FE1_, CAPI_DETAIL_NARGS(__VA_ARGS__))( \
          macro, ctx, __VA_ARGS__))

// ── FOR_EACH2: apply macro(ctx1, ctx2, x) to each variadic arg ──────

#define CAPI_DETAIL_FE2_1(m, c1, c2, x) m(c1, c2, x)
#define CAPI_DETAIL_FE2_2(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_1(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_3(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_2(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_4(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_3(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_5(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_4(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_6(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_5(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_7(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_6(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_8(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_7(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_9(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_8(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_10(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_9(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_11(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_10(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_12(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_11(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_13(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_12(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_14(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_13(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_15(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_14(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_16(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_15(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_17(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_16(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_18(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_17(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_19(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_18(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_20(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_19(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_21(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_20(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_22(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_21(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_23(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_22(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_24(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_23(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_25(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_24(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_26(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_25(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_27(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_26(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_28(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_27(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_29(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_28(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_30(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_29(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_31(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_30(m, c1, c2, __VA_ARGS__))
#define CAPI_DETAIL_FE2_32(m, c1, c2, x, ...) \
  m(c1, c2, x) CAPI_DETAIL_EXPAND(CAPI_DETAIL_FE2_31(m, c1, c2, __VA_ARGS__))

#define CAPI_DETAIL_FOR_EACH2(macro, ctx1, ctx2, ...)                    \
  CAPI_DETAIL_EXPAND(                                                    \
      CAPI_DETAIL_CAT(CAPI_DETAIL_FE2_, CAPI_DETAIL_NARGS(__VA_ARGS__))( \
          macro, ctx1, ctx2, __VA_ARGS__))

// ── Enum member / switch-case generators ─────────────────────────────

// For CAPI_ENUM (paired entries)
#define CAPI_DETAIL_ENUM_MEMBER(pair) \
  CAPI_DETAIL_PAIR_FIRST(pair) = CAPI_DETAIL_PAIR_SECOND(pair),

#define CAPI_DETAIL_TO_CPP_CASE(enum_name, pair) \
  case CAPI_DETAIL_PAIR_SECOND(pair):            \
    return enum_name::CAPI_DETAIL_PAIR_FIRST(pair);

#define CAPI_DETAIL_TO_C_CASE(c_tag, enum_name, pair) \
  case enum_name::CAPI_DETAIL_PAIR_FIRST(pair):       \
    return static_cast<c_tag>(CAPI_DETAIL_PAIR_SECOND(pair));

// For CAPI_ENUM_ALIAS (single-identifier entries)
#define CAPI_DETAIL_ALIAS_MEMBER(name) name = name,

#define CAPI_DETAIL_ALIAS_TO_CPP_CASE(enum_name, name) \
  case name:                                           \
    return enum_name::name;

#define CAPI_DETAIL_ALIAS_TO_C_CASE(c_tag, enum_name, name) \
  case enum_name::name:                                     \
    return static_cast<c_tag>(name);
