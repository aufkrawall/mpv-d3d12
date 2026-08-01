#ifndef MPV_COMPILER_H
#define MPV_COMPILER_H

#include <assert.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>

#define MP_EXPAND_ARGS(...) __VA_ARGS__

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 202311L
#include <stdckdint.h>
#define MP_NORETURN [[noreturn]]
#define MP_FALLTHROUGH [[fallthrough]]
#define MP_WARN_UNUSED_RESULT [[nodiscard]]
#define MP_UNUSED [[maybe_unused]]
#elif defined(__GNUC__) || defined(__clang__)
#define MP_NORETURN __attribute__((noreturn))
#define MP_FALLTHROUGH __attribute__((fallthrough))
#define MP_WARN_UNUSED_RESULT __attribute__((warn_unused_result))
#define MP_UNUSED __attribute__((unused))
#else
#define MP_NORETURN
#define MP_FALLTHROUGH do {} while (0)
#define MP_WARN_UNUSED_RESULT
#define MP_UNUSED
#endif

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ < 202311L) && !defined(thread_local)
#define thread_local _Thread_local
#endif

#ifndef __has_attribute
#define __has_attribute(x) 0
#endif

#ifndef __has_builtin
#define __has_builtin(x) 0
#endif

#if __has_attribute(nonstring)
#define MP_NONSTRING __attribute__((nonstring))
#else
#define MP_NONSTRING
#endif

#ifndef NDEBUG
#define MP_ASSERT_UNREACHABLE() (assert(!"unreachable"), abort())
#elif __has_builtin(__builtin_unreachable)
#define MP_ASSERT_UNREACHABLE() __builtin_unreachable()
#elif defined(_MSC_VER)
#define MP_ASSERT_UNREACHABLE() __assume(0)
#elif __STDC_VERSION__ >= 202311L
#include <stddef.h>
#define MP_ASSERT_UNREACHABLE() unreachable()
#else
#define MP_ASSERT_UNREACHABLE() ((void)0)
#endif

#ifdef __MINGW_PRINTF_FORMAT
#define MP_PRINTF_FORMAT __MINGW_PRINTF_FORMAT
#elif __has_attribute(format)
#define MP_PRINTF_FORMAT __printf__
#endif

#ifdef __MINGW_SCANF_FORMAT
#define MP_SCANF_FORMAT __MINGW_SCANF_FORMAT
#elif __has_attribute(format)
#define MP_SCANF_FORMAT __scanf__
#endif

#ifdef MP_PRINTF_FORMAT
#define MP_PRINTF_ATTRIBUTE(a1, a2) __attribute__((format(MP_PRINTF_FORMAT, a1, a2)))
#else
#define MP_PRINTF_ATTRIBUTE(a1, a2)
#endif

#ifdef MP_SCANF_FORMAT
#define MP_SCANF_ATTRIBUTE(a1, a2) __attribute__((format(MP_SCANF_FORMAT, a1, a2)))
#else
#define MP_SCANF_ATTRIBUTE(a1, a2)
#endif

#if defined(__STDC_VERSION_STDCKDINT_H__) && __STDC_VERSION_STDCKDINT_H__ >= 202311L
#define MP_CKD_MUL(result, a, b) ckd_mul(result, a, b)
#elif __has_builtin(__builtin_mul_overflow)
#define MP_CKD_MUL(result, a, b) __builtin_mul_overflow(a, b, result)
#else
#define MP_DEFINE_CKD_MUL_SIGNED(type, suffix, minval, maxval)             \
    static inline bool mp_ckd_mul_##suffix(type *result, type a, type b)  \
    {                                                                     \
        bool overflow = a > 0 ? (b > 0 ? a > (maxval) / b                \
                                         : b < (minval) / a)              \
                              : a < 0 ? (b > 0 ? a < (minval) / b        \
                                         : b < 0 && a < (maxval) / b)    \
                                      : false;                            \
        if (!overflow)                                                    \
            *result = a * b;                                              \
        return overflow;                                                  \
    }

#define MP_DEFINE_CKD_MUL_UNSIGNED(type, suffix, maxval)                  \
    static inline bool mp_ckd_mul_##suffix(type *result, type a, type b)  \
    {                                                                     \
        bool overflow = b && a > (maxval) / b;                            \
        if (!overflow)                                                    \
            *result = a * b;                                              \
        return overflow;                                                  \
    }

MP_DEFINE_CKD_MUL_SIGNED(char, char, CHAR_MIN, CHAR_MAX)
MP_DEFINE_CKD_MUL_SIGNED(signed char, schar, SCHAR_MIN, SCHAR_MAX)
MP_DEFINE_CKD_MUL_UNSIGNED(unsigned char, uchar, UCHAR_MAX)
MP_DEFINE_CKD_MUL_SIGNED(short, short, SHRT_MIN, SHRT_MAX)
MP_DEFINE_CKD_MUL_UNSIGNED(unsigned short, ushort, USHRT_MAX)
MP_DEFINE_CKD_MUL_SIGNED(int, int, INT_MIN, INT_MAX)
MP_DEFINE_CKD_MUL_UNSIGNED(unsigned int, uint, UINT_MAX)
MP_DEFINE_CKD_MUL_SIGNED(long, long, LONG_MIN, LONG_MAX)
MP_DEFINE_CKD_MUL_UNSIGNED(unsigned long, ulong, ULONG_MAX)
MP_DEFINE_CKD_MUL_SIGNED(long long, llong, LLONG_MIN, LLONG_MAX)
MP_DEFINE_CKD_MUL_UNSIGNED(unsigned long long, ullong, ULLONG_MAX)

#define MP_CKD_MUL(result, a, b) _Generic(*(result),                     \
    char: mp_ckd_mul_char,                                                \
    signed char: mp_ckd_mul_schar,                                       \
    unsigned char: mp_ckd_mul_uchar,                                     \
    short: mp_ckd_mul_short,                                             \
    unsigned short: mp_ckd_mul_ushort,                                   \
    int: mp_ckd_mul_int,                                                 \
    unsigned int: mp_ckd_mul_uint,                                       \
    long: mp_ckd_mul_long,                                               \
    unsigned long: mp_ckd_mul_ulong,                                     \
    long long: mp_ckd_mul_llong,                                         \
    unsigned long long: mp_ckd_mul_ullong)(result, a, b)

#undef MP_DEFINE_CKD_MUL_SIGNED
#undef MP_DEFINE_CKD_MUL_UNSIGNED
#endif

#endif
