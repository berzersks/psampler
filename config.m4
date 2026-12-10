PHP_ARG_ENABLE(psampler, whether to enable psampler support,
[  --enable-psampler           Enable psampler support])

PHP_ARG_ENABLE([psampler-swoole-bridge], [whether to enable the optional Swoole Buffer bridge],
  [AS_HELP_STRING([--disable-psampler-swoole-bridge], [Disable native Swoole Buffer integration])], [yes], [no])
PHP_ARG_ENABLE([psampler-swoole-static], [whether to require direct Swoole read ABI linkage],
  [AS_HELP_STRING([--enable-psampler-swoole-static], [Require Swoole read ABI symbols at link time (normally unnecessary on ELF)])], [no], [no])

PHP_ARG_WITH([psampler-amd], [for the frozen native AMD package],
  [AS_HELP_STRING([--with-psampler-amd=DIR], [Enable experimental AMD from the approved package])], [no], [no])
AC_ARG_VAR([PSAMPLER_AMD_PACKAGE], [Default AMD package directory for static PHP build wrappers])

if test "$PHP_PSAMPLER" != "no"; then
  if test "${with_psampler_amd+set}" != set && test -n "$PSAMPLER_AMD_PACKAGE"; then
    PHP_PSAMPLER_AMD="$PSAMPLER_AMD_PACKAGE"
  fi
  if test "$PHP_PSAMPLER_AMD" != "no"; then
    if test "$ext_shared" = "yes"; then
      AC_MSG_ERROR([native AMD requires psampler built into PHP. Configure PHP sources with --enable-psampler --with-psampler-amd=DIR])
    fi
    AS_CASE([$host_os:$host_cpu], [linux*:x86_64], [],
      [AC_MSG_ERROR([the approved native AMD package requires Linux x86-64])])
    AC_PATH_PROG([PSAMPLER_AMD_SHA256], [sha256sum])
    if test -z "$PSAMPLER_AMD_SHA256"; then
      AC_MSG_ERROR([sha256sum is required to verify the native AMD package])
    fi

    psampler_amd_root=$(cd -- "$PHP_PSAMPLER_AMD" 2>/dev/null && pwd -P)
    AS_CASE([$psampler_amd_root], [""|*[[!A-Za-z0-9/_.-]]*],
      [AC_MSG_ERROR([use an absolute package path with letters, digits, /, _, . or -])])
    AC_MSG_CHECKING([the approved native AMD package 53762aede5c8])
    psampler_amd_manifest=$("$PSAMPLER_AMD_SHA256" "$psampler_amd_root/SHA256SUMS" 2>/dev/null)
    if test "${psampler_amd_manifest%% *}" != be9e1ff555f293e83fb3db3edd88f810ca3d5822e4be349fd4b95e91d80f240d ||
        ! (cd "$psampler_amd_root" && "$PSAMPLER_AMD_SHA256" --check --strict --quiet SHA256SUMS); then
      AC_MSG_ERROR([the native AMD package failed the approved manifest check])
    fi
    AC_MSG_RESULT([verified])
    PHP_REQUIRE_CXX()
    AC_PATH_PROG([PSAMPLER_AMD_PYTHON], [python3])
    if test -z "$PSAMPLER_AMD_PYTHON"; then
      AC_MSG_ERROR([python3 is required at build time to embed the native AMD assets])
    fi
    PSAMPLER_AMD_ARCHIVE="$ac_pwd/ext/psampler/.amd-embedded-build/libamd_embedded.a"
    PSAMPLER_AMD_PACKAGE_ROOT="$psampler_amd_root"
    PHP_SUBST([PSAMPLER_AMD_ARCHIVE])
    PHP_SUBST([PSAMPLER_AMD_PACKAGE_ROOT])
    PHP_SUBST([PSAMPLER_AMD_PYTHON])
    PHP_ADD_INCLUDE([$psampler_amd_root/include])
    AC_DEFINE([PSAMPLER_HAVE_NATIVE_AMD], [1], [Enable the frozen native AMD in psampler])

    EXTRA_LIBS="$PSAMPLER_AMD_ARCHIVE $EXTRA_LIBS"
    PHP_EVAL_LIBLINE([-pthread -lstdc++ -lm])
  fi

  if test "$PHP_PSAMPLER_SWOOLE_BRIDGE" != "no"; then
    AC_DEFINE([PSAMPLER_SWOOLE_BRIDGE], [1], [Enable optional native Swoole Buffer bridge])
    if test "$PHP_PSAMPLER_SWOOLE_STATIC" = "yes"; then
      AC_DEFINE([PSAMPLER_SWOOLE_STATIC], [1], [Require directly linked Swoole read ABI symbols])
    fi
  elif test "$PHP_PSAMPLER_SWOOLE_STATIC" = "yes"; then
    AC_MSG_ERROR([--enable-psampler-swoole-static requires the Swoole bridge])
  fi
  AC_CACHE_CHECK([for Linux timerfd support], [psampler_cv_timerfd], [
    AC_LINK_IFELSE([AC_LANG_PROGRAM([[
#if !defined(__linux__)
# error Linux timerfd is unavailable
#endif
#include <sys/timerfd.h>
    ]], [[
      struct itimerspec value = {0};
      int fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
      return fd < 0 || timerfd_settime(fd, TFD_TIMER_ABSTIME, &value, 0);
    ]])], [psampler_cv_timerfd=yes], [psampler_cv_timerfd=no])
  ])
  if test "$psampler_cv_timerfd" = "yes"; then
    AC_DEFINE([PSAMPLER_HAVE_TIMERFD], [1], [Linux timerfd is available])
  fi

  dnl PHP_NEW_EXTENSION defines COMPILE_DL_PSAMPLER only for shared builds.
  dnl Runtime ZEND_MOD_OPTIONAL orders MINIT without a mandatory link dependency.
  dnl PHP_ADD_EXTENSION_DEP would reject static psampler + shared Swoole.
  if test "$ext_shared" = "yes"; then
    PHP_NEW_EXTENSION(psampler, psampler.c byte_buffer.c binary_buffer.c swoole_bridge.c pcm_core.c pcm_buffer.c pcm_analyzer.c monotonic_timerfd.c acoustic_fingerprint.c acoustic_fingerprint_spectrum.c fingerprint_database.c, $ext_shared, , [-fno-math-errno])
  else
    PHP_NEW_EXTENSION(psampler, psampler.c byte_buffer.c binary_buffer.c swoole_bridge.c pcm_core.c pcm_buffer.c monotonic_timerfd.c acoustic_fingerprint.c acoustic_fingerprint_spectrum.c fingerprint_database.c, $ext_shared, , [-fno-math-errno])
    PHP_ADD_SOURCES([$ext_dir], [pcm_analyzer.c], [-O3 -fno-fast-math])
  fi
  if test "$PHP_PSAMPLER_AMD" != "no"; then
    PHP_ADD_MAKEFILE_FRAGMENT([$ext_srcdir/amd-embedded/Makefile.frag])
  fi
  PHP_INSTALL_HEADERS([ext/psampler], [psampler_native.h psampler_binary.h])
fi
