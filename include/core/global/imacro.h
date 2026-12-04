/////////////////////////////////////////////////////////////////
/// Copyright 2018-2020
/// All rights reserved.
/////////////////////////////////////////////////////////////////
/// @file    imacro.h
/// @brief   defines a collection of macros used throughout whole library
/// @version 1.0
/// @author  ncjiakechong@gmail.com
/////////////////////////////////////////////////////////////////
#ifndef IMACRO_H
#define IMACRO_H

#include <algorithm>

/*
   The operating system, must be one of: (IX_OS_x)

     DARWIN   - Any Darwin system (macOS, iOS, watchOS, tvOS)
     MACOS    - macOS
     IOS      - iOS
     WATCHOS  - watchOS
     TVOS     - tvOS
     WIN32    - Win32 (Windows 2000/XP/Vista/7 and Windows Server 2003/2008)
     CYGWIN   - Cygwin
     SOLARIS  - Sun Solaris
     HPUX     - HP-UX
     LINUX    - Linux [has variants]
     FREEBSD  - FreeBSD [has variants]
     NETBSD   - NetBSD
     OPENBSD  - OpenBSD
     INTERIX  - Interix
     AIX      - AIX
     HURD     - GNU Hurd
     QNX      - QNX [has variants]
     QNX6     - QNX RTP 6.1
     LYNX     - LynxOS
     BSD4     - Any BSD 4.4 system
     UNIX     - Any UNIX BSD/SYSV system
     ANDROID  - Android platform
     HAIKU    - Haiku
     WEBOS    - LG WebOS

   The following operating systems have variants:
     LINUX    - both IX_OS_LINUX and IX_OS_ANDROID are defined when building for Android
              - only IX_OS_LINUX is defined if building for other Linux systems
     MACOS    - both IX_OS_BSD4 and IX_OS_IOS are defined when building for iOS
              - both IX_OS_BSD4 and IX_OS_MACOS are defined when building for macOS
     FREEBSD  - IX_OS_FREEBSD is defined only when building for FreeBSD with a BSD userland
              - IX_OS_FREEBSD_KERNEL is always defined on FreeBSD, even if the userland is from GNU
*/

#if defined(__APPLE__) && (defined(__GNUC__) || defined(__xlC__) || defined(__xlc__))
#  include <TargetConditionals.h>
#  if defined(TARGET_OS_MAC) && TARGET_OS_MAC
#    define IX_OS_DARWIN
#    define IX_OS_BSD4
#    ifdef __LP64__
#      define IX_OS_DARWIN64
#    else
#      define IX_OS_DARWIN32
#    endif
#    if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#      define IX_PLATFORM_UIKIT
#      if defined(TARGET_OS_WATCH) && TARGET_OS_WATCH
#        define IX_OS_WATCHOS
#      elif defined(TARGET_OS_TV) && TARGET_OS_TV
#        define IX_OS_TVOS
#      else
#        // TARGET_OS_IOS is only available in newer SDKs,
#        // so assume any other iOS-based platform is iOS for now
#        define IX_OS_IOS
#      endif
#    else
#      // TARGET_OS_OSX is only available in newer SDKs,
#      // so assume any non iOS-based platform is macOS for now
#      define IX_OS_MACOS
#    endif
#  else
#    error "has not been ported to this Apple platform"
#  endif
#elif defined(__WEBOS__)
#  define IX_OS_WEBOS
#  define IX_OS_LINUX
#elif defined(__ANDROID__) || defined(ANDROID)
#  define IX_OS_ANDROID
#  define IX_OS_LINUX
#elif defined(__CYGWIN__)
#  define IX_OS_CYGWIN
#elif !defined(SAG_COM) && (!defined(WINAPI_FAMILY) || WINAPI_FAMILY==WINAPI_FAMILY_DESKTOP_APP) && (defined(WIN64) || defined(_WIN64) || defined(__WIN64__))
#  define IX_OS_WIN32
#  define IX_OS_WIN64
#elif !defined(SAG_COM) && (defined(WIN32) || defined(_WIN32) || defined(__WIN32__) || defined(__NT__))
#    define IX_OS_WIN32
#elif defined(__sun) || defined(sun)
#  define IX_OS_SOLARIS
#elif defined(hpux) || defined(__hpux)
#  define IX_OS_HPUX
#elif defined(__native_client__)
#  define IX_OS_NACL
#elif defined(__EMSCRIPTEN__)
#  define IX_OS_WASM
#elif defined(__linux__) || defined(__linux)
#  define IX_OS_LINUX
#elif defined(__FreeBSD__) || defined(__DragonFly__) || defined(__FreeBSD_kernel__)
#  ifndef __FreeBSD_kernel__
#    define IX_OS_FREEBSD
#  endif
#  define IX_OS_FREEBSD_KERNEL
#  define IX_OS_BSD4
#elif defined(__NetBSD__)
#  define IX_OS_NETBSD
#  define IX_OS_BSD4
#elif defined(__OpenBSD__)
#  define IX_OS_OPENBSD
#  define IX_OS_BSD4
#elif defined(__INTERIX)
#  define IX_OS_INTERIX
#  define IX_OS_BSD4
#elif defined(_AIX)
#  define IX_OS_AIX
#elif defined(__Lynx__)
#  define IX_OS_LYNX
#elif defined(__GNU__)
#  define IX_OS_HURD
#elif defined(__QNXNTO__)
#  define IX_OS_QNX
#elif defined(__INTEGRITY)
#  define IX_OS_INTEGRITY
#elif defined(__rtems__)
#  define IX_OS_RTEMS
#elif defined(VXWORKS) /* there is no "real" VxWorks define - this has to be set in the mkspec! */
#  define IX_OS_VXWORKS
#elif defined(__HAIKU__)
#  define IX_OS_HAIKU
#elif defined(__MAKEDEPEND__)
#else
#  error "has not been ported to this OS"
#endif

#if defined(IX_OS_WIN32) || defined(IX_OS_WIN64)
#  define IX_OS_WINDOWS
#  define IX_OS_WIN
#endif

#if defined(IX_OS_WIN)
#  undef IX_OS_UNIX
#elif !defined(IX_OS_UNIX)
#  define IX_OS_UNIX
#endif

// Compatibility synonyms
#ifdef IX_OS_DARWIN
#define IX_OS_MAC
#endif
#ifdef IX_OS_DARWIN32
#define IX_OS_MAC32
#endif
#ifdef IX_OS_DARWIN64
#define IX_OS_MAC64
#endif
#ifdef IX_OS_MACOS
#define IX_OS_MACX
#define IX_OS_OSX
#endif

/*
   Language level
*/

// MSVC keeps __cplusplus at 199711L unless /Zc:__cplusplus is passed, so the language
// level has to be read from _MSVC_LANG there or every MSVC build silently falls back to
// the mutex-based atomics.
#if (__cplusplus >= 201103L) || (defined(_MSVC_LANG) && (_MSVC_LANG >= 201103L))
#  define IX_HAVE_CXX11
#endif

#ifndef IX_HAVE_CXX11
#  if defined(__ATOMIC_SEQ_CST)          // gcc >= 4.7, clang >= 3.1
#    define IX_HAVE_ATOMIC_BUILTIN
#  elif defined(__GNUC__) && ((__GNUC__ > 4) || ((__GNUC__ == 4) && (__GNUC_MINOR__ >= 1)))
#    define IX_HAVE_SYNC_BUILTIN
#  endif
#endif

// C++11 keywords, or what comes closest to them in C++98
#ifdef IX_HAVE_CXX11
#  define IX_NULLPTR                    nullptr
#  define IX_TYPEOF(expr)               decltype(expr)
#  define IX_CONSTEXPR                  constexpr
#  define IX_OVERRIDE                   override
#else
#  define IX_NULLPTR                    NULL
#  define IX_TYPEOF(expr)               __typeof__(expr)
#  define IX_CONSTEXPR                  const
#  define IX_OVERRIDE
#endif

/*
   Compiler checks
*/

// GCC at least major.minor; Clang passes for GCC 4.2, as which it reports itself
#if defined(__GNUC__) && defined(__GNUC_MINOR__)
#  define IX_GNUC_PREREQ(major, minor)  (((__GNUC__ << 16) + __GNUC_MINOR__) >= (((major) << 16) + (minor)))
#else
#  define IX_GNUC_PREREQ(major, minor)  0
#endif

// Whether __attribute__((x)) is supported; always 0 on compilers that cannot tell, such as GCC < 5
#if defined(__has_attribute)
#  define IX_HAS_ATTRIBUTE(x)           __has_attribute(x)
#else
#  define IX_HAS_ATTRIBUTE(x)           0
#endif

/*
   Symbol visibility and function names
*/

#if defined(_MSC_VER)
#  define IX_DECL_EXPORT                __declspec(dllexport)
#  define IX_DECL_IMPORT                __declspec(dllimport)
#  define IX_FUNC_INFO                  __FUNCSIG__
#elif defined(__GNUC__)
#  define IX_DECL_EXPORT                __attribute__((visibility("default")))
#  define IX_DECL_IMPORT                __attribute__((visibility("default")))
#  define IX_FUNC_INFO                  __PRETTY_FUNCTION__
#else
#  define IX_DECL_EXPORT
#  define IX_DECL_IMPORT
#  define IX_FUNC_INFO                  __FUNCTION__
#endif

/*
   Function, variable and type attributes. Each one expands to nothing where the compiler lacks
   it, except IX_GCC_WEAKREF, which stays undefined because a weak reference cannot be emulated.

     IX_GCC_PRINTF_ATTR(a,b)    argument a is a printf format for the arguments from b on
     IX_GCC_SENTINEL            the variable arguments end with a null pointer
     IX_GCC_NORETURN            the function never returns
     IX_GCC_UNUSED              the function, variable or parameter may go unused
     IX_GCC_DESTRUCTOR          the function runs when the process terminates
     IX_GCC_PURE                the result depends only on the arguments and global state
     IX_GCC_CONST               the result depends only on the arguments, a stricter IX_GCC_PURE
     IX_GCC_DEPRECATED          any use draws a warning
     IX_GCC_PACKED              the structure is packed in memory
     IX_GCC_MALLOC              the result points to new memory, like the one of malloc()
     IX_GCC_ALLOC_SIZE(x)       argument x is the size of the memory returned
     IX_GCC_ALLOC_SIZE2(x,y)    the memory returned is argument x times argument y bytes
     IX_GCC_WEAKREF(x)          a weak reference to symbol x
     IX_ALWAYS_INLINE           inlined even where the optimizer would not
     IX_FALLTHROUGH()           the switch case falls through on purpose
*/

#if defined(__GNUC__)
#  if defined(__MINGW32__)
     // libintl redefines printf, which breaks the plain name; the workaround only covers cygwin
#    define IX_GCC_PRINTF_ATTR(a, b)    __attribute__((format(__printf__, a, b)))
#  else
#    define IX_GCC_PRINTF_ATTR(a, b)    __attribute__((format(printf, a, b)))
#  endif
#  define IX_GCC_NORETURN               __attribute__((noreturn))
#  define IX_GCC_UNUSED                 __attribute__((unused))
#  define IX_GCC_DESTRUCTOR             __attribute__((destructor))
#  define IX_GCC_PURE                   __attribute__((pure))
#  define IX_GCC_CONST                  __attribute__((const))
#  define IX_GCC_DEPRECATED             __attribute__((deprecated))
#  define IX_GCC_PACKED                 __attribute__((packed))
#  define IX_GCC_MALLOC                 __attribute__((malloc))
#  define IX_ALWAYS_INLINE              __attribute__((always_inline)) inline
#else
#  define IX_GCC_PRINTF_ATTR(a, b)
#  define IX_GCC_NORETURN
#  define IX_GCC_UNUSED
#  define IX_GCC_DESTRUCTOR
#  define IX_GCC_PURE
#  define IX_GCC_CONST
#  define IX_GCC_DEPRECATED
#  define IX_GCC_PACKED
#  define IX_GCC_MALLOC
#  if defined(_MSC_VER)
#    define IX_ALWAYS_INLINE            __forceinline
#  else
#    define IX_ALWAYS_INLINE            inline
#  endif
#endif

#if IX_GNUC_PREREQ(4, 0)
#  define IX_GCC_SENTINEL               __attribute__((sentinel))
#else
#  define IX_GCC_SENTINEL
#endif

#if IX_GNUC_PREREQ(4, 3) || IX_HAS_ATTRIBUTE(alloc_size)
#  define IX_GCC_ALLOC_SIZE(x)          __attribute__((alloc_size(x)))
#  define IX_GCC_ALLOC_SIZE2(x, y)      __attribute__((alloc_size(x, y)))
#else
#  define IX_GCC_ALLOC_SIZE(x)
#  define IX_GCC_ALLOC_SIZE2(x, y)
#endif

#if IX_GNUC_PREREQ(4, 2) && defined(__ELF__)
#  define IX_GCC_WEAKREF(x)             __attribute__((weakref(#x)))
#endif

#if IX_HAS_ATTRIBUTE(fallthrough)
#  define IX_FALLTHROUGH()              __attribute__((fallthrough))
#else
#  define IX_FALLTHROUGH()              (void)0
#endif

/*
   Lock annotations, checked by Clang's -Wthread-safety; other compilers ignore them
*/

#if defined(__clang__)
#  define IX_THREAD_ANNOTATION(x)       __attribute__((x))
#else
#  define IX_THREAD_ANNOTATION(x)
#endif
#define IX_CAPABILITY(x)                IX_THREAD_ANNOTATION(capability(x))
#define IX_SCOPED_CAPABILITY            IX_THREAD_ANNOTATION(scoped_lockable)
#define IX_GUARDED_BY(x)                IX_THREAD_ANNOTATION(guarded_by(x))
#define IX_REQUIRES(...)                IX_THREAD_ANNOTATION(requires_capability(__VA_ARGS__))
#define IX_ACQUIRE(...)                 IX_THREAD_ANNOTATION(acquire_capability(__VA_ARGS__))
#define IX_RELEASE(...)                 IX_THREAD_ANNOTATION(release_capability(__VA_ARGS__))
#define IX_EXCLUDES(...)                IX_THREAD_ANNOTATION(locks_excluded(__VA_ARGS__))
#define IX_NO_THREAD_SAFETY_ANALYSIS    IX_THREAD_ANNOTATION(no_thread_safety_analysis)

/*
   General helpers
*/

/** Avoid "unused parameter" warnings */
#define IX_UNUSED(x) (void)x

// Pastes the arguments together after expanding them
#define IX_GLUE(a, b)                   IX_GLUE_IMPL(a, b)
#define IX_GLUE_IMPL(a, b)              a ## b

// Compile-time assertions; the msg of IX_CVERIFY has to fit into an identifier
#define IX_CVERIFY(expr, msg) typedef char IX_GLUE(compiler_verify_, msg) [(expr) ? (+1) : (-1)] IX_GCC_UNUSED
#ifdef IX_HAVE_CXX11
#  define IX_COMPILER_VERIFY(exp)       static_assert((exp), #exp)
#else
#  define IX_COMPILER_VERIFY(exp)       IX_CVERIFY((exp), __LINE__)
#endif

/* Some classes do not permit copies to be made of an object. These
 * classes contains a private copy constructor and assignment
 * operator to disable copying (the compiler gives an error message).
 */
#define IX_DISABLE_COPY(Class) \
    Class(const Class &); \
    Class &operator=(const Class &);

#endif // IMACRO_H
