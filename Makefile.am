# Makefile.am - Top-level automake file for nacre

SUBDIRS = src include tests

ACLOCAL_AMFLAGS = -I m4

pkgconfigdir = $(libdir)/pkgconfig
pkgconfig_DATA = nacre.pc

EXTRA_DIST = \
    autogen.sh \
    build-aux/git-version.sh \
    scripts/build-ucrt64.sh \
    scripts/sync-unicode-tables.sh \
    scripts/test-watchdog.sh \
    README.md \
    ARCHITECTURE.md \
    CONTRIBUTING.md \
    docs/USING-NACRE.md \
    docs/pulse.c \
    TODO.md \
    NEWS \
    ChangeLog \
    AUTHORS \
    COPYING \
    .clang-format

# Keep the version file in sync with the current git state (or NACRE_VERSION
# from configure).  The recipe always runs but only rewrites the file when
# the version actually changes, so a subsequent autoreconf picks up the right
# PACKAGE_VERSION without needing to run autogen.sh first.
.PHONY: version_force
version: version_force
	@v=`"$(srcdir)/build-aux/git-version.sh" "$(srcdir)" 2>/dev/null`; \
	test -n "$$v" || v="$(NACRE_VERSION)"; \
	test -n "$$v" || v="unknown"; \
	if test "x$$v" != "x$$(cat "$(srcdir)/version" 2>/dev/null)" \
	   && test -w "$(srcdir)"; then \
	  printf '%s' "$$v" > "$(srcdir)/version"; \
	  echo "  GEN      $@ ($$v)"; \
	fi
version_force:

all-local: version

# Stamp the version file in the dist tarball so tarball builds produce the
# correct version without .git.
dist-hook:
	printf '%s' '$(NACRE_VERSION)' > "$(distdir)/version"

# Format target — runs clang-format on C/C++, shfmt on shell, dprint on Markdown.
.PHONY: format
format:
	@if command -v clang-format >/dev/null 2>&1; then \
	    echo "Formatting C/C++ with clang-format..."; \
	    find $(top_srcdir)/src $(top_srcdir)/include $(top_srcdir)/tests \
	        \( -name '*.c' -o -name '*.h' \) -print0 \
	        | xargs -0 clang-format -i; \
	else \
	    echo "clang-format not found - skipping C/C++ formatting." >&2; \
	fi
	@if command -v shfmt >/dev/null 2>&1; then \
	    echo "Formatting shell scripts with shfmt..."; \
	    find $(top_srcdir) -maxdepth 2 -name '*.sh' -print0 2>/dev/null \
	        | xargs -0 -r shfmt -w; \
	else \
	    echo "shfmt not found - skipping shell script formatting." >&2; \
	fi
	@if command -v dprint >/dev/null 2>&1; then \
	    echo "Formatting Markdown with dprint..."; \
	    find $(top_srcdir) -maxdepth 2 -name '*.md' -not -path '*/node_modules/*' -print0 \
	        | xargs -0 -r dprint fmt; \
	else \
	    echo "dprint not found - skipping Markdown formatting." >&2; \
	fi

# Bear target — produce compile_commands.json for clangd by intercepting
# the build. Cleans first so bear sees every compile invocation.
.PHONY: bear
bear:
	@command -v bear >/dev/null 2>&1 || { \
	    echo "bear not installed - install via your package manager." >&2; \
	    exit 1; \
	}
	$(MAKE) clean
	bear --output $(top_srcdir)/compile_commands.json -- $(MAKE)
