#pragma once

// Pillar headers (dependency order):
//   error.hpp
//   resource.hpp
//   enum.hpp
//   varargs.hpp
//   callback.hpp
//   convert.hpp
//   dispatch.hpp (P2996 only)

#include <ogi/capi/error.hpp>
#include <ogi/capi/resource.hpp>
#include <ogi/capi/enum.hpp>
#include <ogi/capi/varargs.hpp>
#include <ogi/capi/callback.hpp>
#include <ogi/capi/convert.hpp>

#if __has_include(<meta>)
#include <ogi/capi/dispatch.hpp>
#endif
