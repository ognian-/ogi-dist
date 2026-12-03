#pragma once
#define U333_STRING_DETAIL(x) #x
#define U333_STRING(x) U333_STRING_DETAIL(x)
namespace u333_macro {
static constexpr bool equal(const char* a,const char* b){for(unsigned n=0;;++n){if(a[n]!=b[n])return false;if(!a[n])return true;}}
#ifdef INT8_MIN
static constexpr bool had_INT8_MIN=true;
static constexpr char text_INT8_MIN[]=U333_STRING(INT8_MIN);
#else
static constexpr bool had_INT8_MIN=false;
#endif
#ifdef INT8_MAX
static constexpr bool had_INT8_MAX=true;
static constexpr char text_INT8_MAX[]=U333_STRING(INT8_MAX);
#else
static constexpr bool had_INT8_MAX=false;
#endif
#ifdef UINT8_MAX
static constexpr bool had_UINT8_MAX=true;
static constexpr char text_UINT8_MAX[]=U333_STRING(UINT8_MAX);
#else
static constexpr bool had_UINT8_MAX=false;
#endif
#ifdef INT16_MIN
static constexpr bool had_INT16_MIN=true;
static constexpr char text_INT16_MIN[]=U333_STRING(INT16_MIN);
#else
static constexpr bool had_INT16_MIN=false;
#endif
#ifdef INT16_MAX
static constexpr bool had_INT16_MAX=true;
static constexpr char text_INT16_MAX[]=U333_STRING(INT16_MAX);
#else
static constexpr bool had_INT16_MAX=false;
#endif
#ifdef UINT16_MAX
static constexpr bool had_UINT16_MAX=true;
static constexpr char text_UINT16_MAX[]=U333_STRING(UINT16_MAX);
#else
static constexpr bool had_UINT16_MAX=false;
#endif
#ifdef INT32_MIN
static constexpr bool had_INT32_MIN=true;
static constexpr char text_INT32_MIN[]=U333_STRING(INT32_MIN);
#else
static constexpr bool had_INT32_MIN=false;
#endif
#ifdef INT32_MAX
static constexpr bool had_INT32_MAX=true;
static constexpr char text_INT32_MAX[]=U333_STRING(INT32_MAX);
#else
static constexpr bool had_INT32_MAX=false;
#endif
#ifdef UINT32_MAX
static constexpr bool had_UINT32_MAX=true;
static constexpr char text_UINT32_MAX[]=U333_STRING(UINT32_MAX);
#else
static constexpr bool had_UINT32_MAX=false;
#endif
#ifdef INT64_MIN
static constexpr bool had_INT64_MIN=true;
static constexpr char text_INT64_MIN[]=U333_STRING(INT64_MIN);
#else
static constexpr bool had_INT64_MIN=false;
#endif
#ifdef INT64_MAX
static constexpr bool had_INT64_MAX=true;
static constexpr char text_INT64_MAX[]=U333_STRING(INT64_MAX);
#else
static constexpr bool had_INT64_MAX=false;
#endif
#ifdef UINT64_MAX
static constexpr bool had_UINT64_MAX=true;
static constexpr char text_UINT64_MAX[]=U333_STRING(UINT64_MAX);
#else
static constexpr bool had_UINT64_MAX=false;
#endif
#ifdef INTPTR_MIN
static constexpr bool had_INTPTR_MIN=true;
static constexpr char text_INTPTR_MIN[]=U333_STRING(INTPTR_MIN);
#else
static constexpr bool had_INTPTR_MIN=false;
#endif
#ifdef INTPTR_MAX
static constexpr bool had_INTPTR_MAX=true;
static constexpr char text_INTPTR_MAX[]=U333_STRING(INTPTR_MAX);
#else
static constexpr bool had_INTPTR_MAX=false;
#endif
#ifdef UINTPTR_MAX
static constexpr bool had_UINTPTR_MAX=true;
static constexpr char text_UINTPTR_MAX[]=U333_STRING(UINTPTR_MAX);
#else
static constexpr bool had_UINTPTR_MAX=false;
#endif
#ifdef INTMAX_MIN
static constexpr bool had_INTMAX_MIN=true;
static constexpr char text_INTMAX_MIN[]=U333_STRING(INTMAX_MIN);
#else
static constexpr bool had_INTMAX_MIN=false;
#endif
#ifdef INTMAX_MAX
static constexpr bool had_INTMAX_MAX=true;
static constexpr char text_INTMAX_MAX[]=U333_STRING(INTMAX_MAX);
#else
static constexpr bool had_INTMAX_MAX=false;
#endif
#ifdef UINTMAX_MAX
static constexpr bool had_UINTMAX_MAX=true;
static constexpr char text_UINTMAX_MAX[]=U333_STRING(UINTMAX_MAX);
#else
static constexpr bool had_UINTMAX_MAX=false;
#endif
}
