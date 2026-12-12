dnl configure.ac - Autoconf configuration for nacre
dnl Process this file with autoconf to produce a configure script.

AC_PREREQ([2.69])
AC_INIT([nacre],
        m4_esyscmd_s([cat version 2>/dev/null || echo "0.0.0-unknown"]),
        [thomasc1971@hotmail.com])
AC_CONFIG_SRCDIR([src/msg.c])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIR([m4])

AM_INIT_AUTOMAKE([1.14 foreign subdir-objects -Wall -Werror])
AM_SILENT_RULES([yes])

AC_CANONICAL_HOST

dnl Recompute the version at configure time so a rebuild after new commits
dnl picks up the current version without needing to re-run autoreconf. Falls
dnl back to PACKAGE_VERSION (set at autoreconf time via m4_esyscmd_s above)
dnl for tarball builds where build-aux/git-version.sh has nothing to read.
NACRE_VERSION=`"$srcdir/build-aux/git-version.sh" "$srcdir" 2>/dev/null`
AS_IF([test -z "$NACRE_VERSION"],
      [NACRE_VERSION="$PACKAGE_VERSION"])
AC_SUBST([NACRE_VERSION])
AC_MSG_NOTICE([nacre version: $NACRE_VERSION])

dnl Derive the automake VERSION (and thus the dist tarball name and the
dnl PACKAGE_VERSION/VERSION macros in config.h) from the version recomputed
dnl above, not the one baked into configure by autoreconf.  Without this,
dnl `make dist` after a tag still names the tarball with the autoreconf-time
dnl version, so shipping a new release requires re-running autogen.sh.
PACKAGE_VERSION="$NACRE_VERSION"
VERSION="$NACRE_VERSION"

dnl Detect target platform
case "$host_os" in
  mingw*|msys*) host_windows=yes ;;
  *)            host_windows=no ;;
esac
AM_CONDITIONAL([HOST_WINDOWS], [test "x$host_windows" = "xyes"])

dnl Check for programs
user_cflags="$CFLAGS"
AC_PROG_CC
AC_PROG_RANLIB
AM_PROG_AR

dnl Optional: tmux for end-to-end terminal tests (`make check-tmux`)
AC_CHECK_PROG([TMUX], [tmux], [yes], [no])
AM_CONDITIONAL([HAVE_TMUX], [test "x$TMUX" = "xyes"])

dnl Sanitizer runtime flags for a sanitized build, empty otherwise.  nacre
dnl installs a static archive only, so a program linking it must link the
dnl sanitizer runtime itself: there is no shared object to record the
dnl dependency in.  nacre.pc exports these in its Libs line, so
dnl `pkg-config --libs nacre` yields a link line that works against the
dnl archive actually installed.
NACRE_SANITIZER_FLAGS=""
AC_SUBST([NACRE_SANITIZER_FLAGS])

dnl Build mode selection (--enable-release > --enable-debug > default ASan)
AC_ARG_ENABLE([debug],
  [AS_HELP_STRING([--enable-debug],
    [unsanitized debug build (-O0 -g3, no ASan)])],
  [enable_debug=$enableval],
  [enable_debug=no])

AC_ARG_ENABLE([release],
  [AS_HELP_STRING([--enable-release],
    [optimized release build (-O3 -DNDEBUG)])],
  [enable_release=$enableval],
  [enable_release=no])

if test "x$enable_release" = "xyes"; then
  CFLAGS="-O3 -DNDEBUG"
  AC_MSG_NOTICE([Release mode: CFLAGS set to -O3 -DNDEBUG])
elif test "x$enable_debug" = "xyes"; then
  CFLAGS="-O0 -g3"
  AC_MSG_NOTICE([Debug mode: CFLAGS set to -O0 -g3])
elif test "x$user_cflags" = "x"; then
  dnl ASan/UBSan is not available on Windows/MinGW. Fall back to
  dnl unsanitized debug when building natively on Windows (MinGW
  dnl does not ship libasan/libubsan).
  if test "x$host_windows" = "xyes"; then
    CFLAGS="-O1 -g3 -fno-omit-frame-pointer -fno-common"
    AC_MSG_NOTICE([Debug mode (no ASan on Windows): CFLAGS=$CFLAGS])
  else
    NACRE_SANITIZER_FLAGS="-fsanitize=address,undefined"
    CFLAGS="-O1 -g3 -fno-omit-frame-pointer -fno-common $NACRE_SANITIZER_FLAGS -fno-sanitize-recover=undefined"
    LDFLAGS="$NACRE_SANITIZER_FLAGS $LDFLAGS"
    AC_MSG_NOTICE([ASan+UBSan mode (default): CFLAGS=$CFLAGS])
  fi
fi

dnl Check for header files
AC_CHECK_HEADERS([stdlib.h string.h])

dnl Check for typedefs and structures
AC_TYPE_SIZE_T

dnl Platform-specific socket libraries (for select() on Windows)
case "$host_os" in
    mingw*|msys*)
        SOCKET_LIBS="-lws2_32"
        ;;
    *)
        SOCKET_LIBS=""
        ;;
esac
AC_SUBST([SOCKET_LIBS])

AC_DEFINE_UNQUOTED([NACRE_VERSION], ["$NACRE_VERSION"], [Version string])

dnl Output files
AC_CONFIG_FILES([
    Makefile
    src/Makefile
    include/Makefile
    tests/Makefile
    nacre.pc
])

AC_OUTPUT
