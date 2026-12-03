#include "u333_macro_capture.hpp"
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
#include <ogi/memory.hpp>
#include <ogi/chain.hpp>
#include <ogi/sanitizer.hpp>
#include "u333_macro_assert.hpp"
#include "u333_header_runtime.hpp"
// Qualify legacy names only in this TU while EVERY same-named C macro is absent.
static_assert(ogi::INT8_MIN==-128&&ogi::INT8_MAX==127&&ogi::UINT8_MAX==255);
static_assert(ogi::INT16_MIN==-32768&&ogi::INT16_MAX==32767&&ogi::UINT16_MAX==65535);
static_assert(ogi::INT32_MIN==(-2147483647-1)&&ogi::INT32_MAX==2147483647&&ogi::UINT32_MAX==4294967295ULL);
static_assert(ogi::INT64_MIN==(-9223372036854775807LL-1)&&ogi::INT64_MAX==9223372036854775807LL&&ogi::UINT64_MAX==18446744073709551615ULL);
static_assert(ogi::INTPTR_MIN==(-__INTPTR_MAX__-1)&&ogi::INTPTR_MAX==__INTPTR_MAX__&&ogi::UINTPTR_MAX==__UINTPTR_MAX__);
static_assert(ogi::INTMAX_MIN==(-__INTMAX_MAX__-1)&&ogi::INTMAX_MAX==__INTMAX_MAX__&&ogi::UINTMAX_MAX==__UINTMAX_MAX__);
bool u333_absent_first(){return u333_header::exercise();}
