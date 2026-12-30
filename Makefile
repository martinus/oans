# Version from git, falling back to a shipped `version` file (release tarballs
# have no .git) and then "unknown", so the build never fails for lack of it.
ifndef VERSION
VERSION := $(shell git describe --abbrev=4 --dirty --always --tags 2>/dev/null)
ifeq ($(VERSION),)
VERSION := $(shell cat version 2>/dev/null)
endif
ifeq ($(VERSION),)
VERSION := unknown
endif
endif

CC ?= gcc
# The default flags a packager's CFLAGS replace: warnings and debug info. What
# the build needs whatever the caller passes (the C dialect, the dependency
# files) is added by the `override CFLAGS +=` below, so a distro build (rpm's
# %{optflags}, dpkg-buildflags) still compiles as gnu11.
CFLAGS ?= -Wall -Wextra -Wno-unused-parameter -ggdb \
	-Werror=strict-prototypes
PKG_CONFIG ?= pkg-config

# Which flag variables the caller set (a packager's CFLAGS, say), taken before
# the `override +=`s below make every origin "override". See .build-flags-stamp.
FLAGS_FROM_CALLER := $(foreach v,CFLAGS CPPFLAGS HARDENING OPT,$(if $(filter-out \
	undefined file default,$(firstword $(origin $(v)))),$(v)))

# Extra warnings the tree is already clean under. Not every compiler knows every
# flag (-Wduplicated-cond, -Wduplicated-branches, -Wlogical-op and
# -Wjump-misses-init are GCC-only), and clang turns an unknown -W into an error
# once -Werror is on, so probe each against $(CC) and keep what it accepts.
# Assigned with := so the probes run once, not on every CFLAGS expansion.
cc-option = $(shell $(CC) -Werror $(1) -E -x c /dev/null >/dev/null 2>&1 && echo $(1))
WARN_EXTRA := $(foreach w,-Wundef -Wvla -Wstrict-overflow=2 \
	-Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wjump-misses-init \
	-Wold-style-definition -Wmissing-include-dirs \
	-Wmissing-prototypes -Wmissing-variable-declarations,$(call cc-option,$(w)))

# src/fiemap.c embeds a variable-sized `struct fiemap` ahead of its extent array
# - the layout the ioctl wants, and a deliberate GNU extension under -std=gnu11.
# clang diagnoses it, gcc does not. Probe the *positive* flag (gcc rejects it) so
# only clang is handed the -Wno- form instead of gcc carrying a dead option.
WARN_EXTRA += $(if $(call cc-option,-Wgnu-variable-sized-type-not-at-end),\
	-Wno-gnu-variable-sized-type-not-at-end)

# make WERROR=1 to make any warning fatal. CI builds this way so a warning can
# never land silently, and so does `scripts/verify.sh`. Only an affirmative
# value turns it on: `ifdef` was true for WERROR=0 as well. `override` is
# load-bearing in the release block below (see the comment there), and
# scripts/lint-build-flags.py checks both halves of this.
ifneq ($(filter 1 yes true,$(WERROR)),)
	override CFLAGS += -Werror
endif

MANPAGE    = docs/man/oans.8
COMPLETION = completion/zsh/_oans

# All C sources live under src/, and all of them belong to the binary: the unit
# suite lives under tests/unit/ instead, so this glob needs no exception.
CFILES  := $(sort $(wildcard src/*.c))
OBJECTS := $(CFILES:.c=.o)
DEPENDS := $(CFILES:.c=.d)

# The unit suite, whose sources are under tests/unit/. TEST_INLINED are the ones
# a test #includes to reach a `static` function; they must not *also* be linked,
# or every symbol in them is defined twice. Everything else the suite needs is
# an ordinary object it shares with the binary.
TEST_INLINED := filerec.c file_scan.c progress.c find_dupes.c dbfile_core.c \
		dbfile_schema.c dbfile_store.c dbfile_load.c dbfile_groups.c \
		dbfile_history.c dbfile_maint.c dbfile_report.c dbfile_scan.c \
		dedupe_load.c \
		hash-tree.c results-tree.c fiemap.c \
		glob.c csum.c interrupt.c longpath.c storage.c prune.c scan_roots.c u128set.c \
		range_set.c row_state.c \
		priority.c \
		progress_tty.c progress_json.c progress_printer.c \
		fs_lock.c scan_walk.c hash_core.c scan_hash.c run_dedupe.c \
		dedupe_plan.c dedupe_queue.c \
		dedupe.c dedupe_io.c cli.c report.c scan_config.c hashfile_admin.c \
		dedupe_driver.c dedupe_report.c scan_stats.c layout_copy.c
TEST_SKIP    := $(addprefix src/,$(TEST_INLINED:.c=.o)) src/oans.o
TEST_LINKED  := $(filter-out $(TEST_SKIP),$(OBJECTS))
TEST_SOURCES := $(sort $(wildcard tests/unit/tu_*.c)) tests/unit/main.c
TEST_OBJECTS := $(TEST_SOURCES:.c=.o)
TEST_DEPENDS := $(TEST_SOURCES:.c=.d)

EXTRA_CFLAGS = $(shell $(PKG_CONFIG) --cflags glib-2.0,sqlite3,blkid,mount,uuid,libbsd)
EXTRA_LIBS   = $(shell $(PKG_CONFIG) --libs glib-2.0,sqlite3,blkid,mount,uuid)

# The ownership checks (src/ownership.h): who may touch a filerec, a group, a
# batch; poison on free. On in the DEBUG and SANITIZE builds and in the unit
# suite's own objects (below), off in a release build, where they compile to
# nothing.
OWNERSHIP_CHECKS = -DOANS_OWNERSHIP_CHECKS

ifdef DEBUG
	# We link the system libsqlite3, so SQLITE_* build defines don't apply here.
	DEBUG_FLAGS = -ggdb3 -fsanitize=address -fno-omit-frame-pointer -O0 \
		-DDEBUG_BUILD -fsanitize-address-use-after-scope \
		$(OWNERSHIP_CHECKS)
else ifdef SANITIZE
	# Sanitizer build, e.g. `make SANITIZE=address,undefined CC=clang`. The
	# flags land in CFLAGS, which the link rules also use, so -fsanitize
	# instruments and links in one shot. -fno-sanitize-recover=all makes UBSAN
	# *abort* on a finding (it only logs by default) so the test suites catch
	# it; ASAN aborts already. -O1 keeps stacks readable while staying fast
	# enough for the integration suite. No release hardening here: FORTIFY's
	# interceptors clash with ASAN's and only warn under these options.
	DEBUG_FLAGS = -ggdb3 -O1 -fno-omit-frame-pointer \
		-fsanitize=$(SANITIZE) -fno-sanitize-recover=all \
		-DSANITIZER_BUILD $(OWNERSHIP_CHECKS)
	# Env for running the instrumented `./test` and `./oans`: abort on any
	# finding (so a suite fails on it), print UBSAN stacks, and point
	# LeakSanitizer at the suppressions for GLib's cached idle-thread residue
	# (the same library false positive tests/valgrind.supp filters). Prepended
	# by the `test`/`integration` rules; empty (a no-op) in a non-sanitized build.
	SANITIZE_RUN = \
		ASAN_OPTIONS=abort_on_error=1:detect_leaks=1:detect_stack_use_after_return=1:strict_string_checks=1 \
		UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
		LSAN_OPTIONS=suppressions=$(CURDIR)/tests/lsan.supp

	# ThreadSanitizer needs the GLib annotations (src/tsan.h explains why),
	# -include'd rather than #include'd so they sit ahead of every
	# translation unit without touching any call site.
	ifneq (,$(findstring thread,$(SANITIZE)))
		DEBUG_FLAGS += -include $(CURDIR)/src/tsan.h
		SANITIZE_RUN += \
			TSAN_OPTIONS=suppressions=$(CURDIR)/tests/tsan.supp:halt_on_error=0:second_deadlock_stack=1
	endif
else
	# Release hardening (needs optimization, hence not in the debug build).
	# Override with HARDENING= to disable.
	HARDENING ?= -D_FORTIFY_SOURCE=2 -fstack-protector-strong -fstack-clash-protection
	# `override`, and it is load-bearing. WERROR=1 does `override CFLAGS +=`
	# above, and once a variable carries that origin GNU make *ignores* every
	# later ordinary assignment to it - so a plain `CFLAGS +=` here vanished
	# whenever WERROR was set, with no warning. CI sets WERROR=1 for every job,
	# so every check this project runs was building -O0 while what ships is
	# -O2: the sanitizer legs, valgrind and the mutation sweep were all
	# measuring code the release never executes. Verified by DW_AT_producer,
	# which records what the compiler actually did rather than what the
	# makefile appears to say.
	#
	# OPT for the one caller that wants less: scripts/mutate/mutate.py passes
	# OPT=-O0 HARDENING= to its lanes. Appended after the caller's CFLAGS, a
	# literal -O2 here beat the adapter's -O0, and every mutant compiled at -O2
	# with FORTIFY (mutation-testing.md).
	OPT ?= -O2
	override CFLAGS += $(OPT) $(HARDENING)
	LIBRARY_FLAGS += -Wl,-z,relro -Wl,-z,now
endif

override CFLAGS += -std=gnu11 -MMD -MP $(WARN_EXTRA) -D_FILE_OFFSET_BITS=64 -D_GNU_SOURCE \
	-DVERSTRING=\"$(VERSION)\" $(EXTRA_CFLAGS) $(DEBUG_FLAGS)
LIBRARY_FLAGS += -Wl,--as-needed -latomic -lm $(EXTRA_LIBS)

# make C=1 to check with sparse.
ifdef C
	CC = sparse -D__CHECKER__ -D__CHECK_ENDIAN__ -Wbitwise \
		-Wuninitialized -Wshadow -Wundef
endif

DESTDIR ?= /
PREFIX  ?= /usr/local
BINDIR  = $(PREFIX)/bin
MANDIR  = $(PREFIX)/share/man/man8
ZSHDIR  = $(PREFIX)/share/zsh/site-functions
UNITDIR ?= $(PREFIX)/lib/systemd/system

all: oans

-include $(DEPENDS) $(TEST_DEPENDS)

# Rebuild the version-stamped object when the version *string* changes, not only
# when its source does. A release is just a tag plus a man-page bump, so `make`
# would otherwise leave the previous VERSTRING baked into src/report.o and
# `oans --version` would report the old version on an otherwise-current build.
# The stamp records $(VERSION) and is rewritten only when it actually changes
# (the cmp guard), so it never churns the build otherwise. VERSTRING is used
# only in src/report.c (print_version()), which tests/unit/tu_report.c
# includes; if another source uses it, add its objects here too.
.PHONY: force-version
.version-stamp: force-version
	@printf '%s\n' '$(VERSION)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(VERSION)' > $@

src/report.o tests/unit/tu_report.o: .version-stamp

# Test hooks (#295, src/test_hooks.h): the DUPEREMOVE_* variables the test
# suites steer a run with. On by default; `make TEST_HOOKS=0` builds oans
# without them. Only oans's own objects get the flag: the unit suite #includes
# the sources and always has them. The stamp rebuilds every object when the
# value changes, as .version-stamp does for the version.
TEST_HOOKS ?= 1
# private: not inherited by prerequisites, or .build-flags-stamp would record
# it when a src/ object reaches the stamp first and not when a unit object does.
$(OBJECTS): private override CPPFLAGS += -DOANS_TEST_HOOKS=$(TEST_HOOKS)
$(OBJECTS): .test-hooks-stamp
.test-hooks-stamp: force-version
	@printf '%s\n' '$(TEST_HOOKS)' | cmp -s - $@ 2>/dev/null || printf '%s\n' '$(TEST_HOOKS)' > $@

# The flags the objects were compiled with, so that changing them rebuilds the
# objects: leftovers of `make SANITIZE=...` used to stay, and fail the link or
# whatever reads them. -Werror and the version string change no code and are
# left out. The second line says whether this is the default build, the one
# scripts/lint-arch.py's ratchet is taken from; it skips any other.
BUILD_NOT_DEFAULT = $(strip $(if $(DEBUG),DEBUG) $(if $(SANITIZE),SANITIZE) \
	$(if $(C),C) $(if $(filter-out 1,$(TEST_HOOKS)),TEST_HOOKS) \
	$(FLAGS_FROM_CALLER))
BUILD_STAMP = '$(CC) $(filter-out -Werror -DVERSTRING=%,$(CFLAGS) $(CPPFLAGS))' \
	'$(or $(BUILD_NOT_DEFAULT),default)'
$(OBJECTS): .build-flags-stamp
.build-flags-stamp: force-version
	@printf '%s\n' $(BUILD_STAMP) | cmp -s - $@ 2>/dev/null || printf '%s\n' $(BUILD_STAMP) > $@

# oans is the only program: src/oans.c has main(), the rest is its library.
oans: $(OBJECTS)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(OBJECTS) -o $@ $(LIBRARY_FLAGS)

# C unit tests: one translation unit per subject, so that changing one source
# rebuilds one of them rather than all of them. That is what a mutation sweep
# pays for - measured, a mutant went from 1.44 s of compiling to about 0.35 s,
# because scripts/mutate/mutate.py reuses a lane across mutants and make can
# then do an incremental build inside it.
#
# TEST_INLINED are the sources a test #includes to reach a `static` function.
# They must not *also* be linked: every symbol in them would be defined twice.
# Everything else the suite needs is an ordinary object, shared with the binary.
#
# The suite's own objects always have the ownership checks, whatever the build:
# a unit test that trips one is how each check is known to work. The sources a
# test #includes (TEST_INLINED, the model and the dedupe phase among them) get
# them with it; the linked objects stay as the build made them, so a check
# belongs in a source the suite #includes. A struct a check adds to must keep
# its layout either way (de_owner, results-tree.h). One line: mutate.py reads
# the recipe out of `make --dry-run` (mutation-testing.md).
tests/unit/%.o: tests/unit/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(OWNERSHIP_CHECKS) -Isrc -Itests/unit -c $< -o $@

# Compiled with the build's flags, so rebuilt when they change, as $(OBJECTS)
# are: after a release build, `make DEBUG=1 test-build` linked the release
# unit objects against ASAN src/ objects.
$(TEST_OBJECTS): .build-flags-stamp

#
# Building and running are separate targets because a harness that reads the
# exit status has to tell the two apart. scripts/mutate/mutate.py builds a
# mutated tree and then runs the suite; with one command doing both, a mutant
# the tests caught would exit nonzero at the *build* step and be reported as
# one the compiler refused - crediting the compiler with protection the tests
# provided, which is the direction that tool must never be wrong in.
# `make test` is unchanged for everyone else.
.PHONY: test-build
test-build: $(TEST_OBJECTS) $(TEST_LINKED)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) $(TEST_OBJECTS) $(TEST_LINKED) \
		-o test $(LIBRARY_FLAGS)

# OANS_UNIT_DIR is where the suite finds its golden files; without it, the
# suite looks beside the binary (which is how mutate.py's lanes run it).
.PHONY: test
test: test-build
	$(SANITIZE_RUN) OANS_UNIT_DIR=$(CURDIR)/tests/unit ./test

# End-to-end suite (Python stdlib unittest). Dedupe cases need a reflink fs;
# override the scratch dir with DUPEREMOVE_TEST_DIR=/path.
#
# Worker processes for the suite - tests/run.py's -j, see `tests/run.py --help`.
# Not make's own -j; TEST_JOBS=1 is the sequential fallback.
TEST_JOBS ?= auto
# TEST_DURATIONS=N also prints each phase's wall time and the N slowest tests.
TEST_DURATIONS ?=
TEST_RUN_ARGS = -j $(TEST_JOBS) $(if $(TEST_DURATIONS),--durations=$(TEST_DURATIONS))
.PHONY: integration
integration: oans
	$(SANITIZE_RUN) DUPEREMOVE=./oans python3 tests/run.py $(TEST_RUN_ARGS)

# Many runs over random changing trees against one with a fresh hashfile. The
# block search has known limits that cost it 1.5% of the trees (find-dupes.md),
# so the partial half allows some; before #469 it was 9%.
.PHONY: fresh-sweep
fresh-sweep: oans
	python3 scripts/fresh-sweep.py -n 400
	python3 scripts/fresh-sweep.py -n 200 --grow
	python3 scripts/fresh-sweep.py -n 400 --partial --lost-ok 5

# Same end-to-end suite, but every oans invocation runs under valgrind memcheck
# (via tests/valgrind-wrap.sh). Findings go to per-pid logs; a non-empty log
# means a real error/leak, so we fail if any survived. ~7x slower than plain
# `integration` - opt-in, not part of `check`. Needs valgrind installed.
VGLOGDIR = $(CURDIR)/.vglogs
.PHONY: integration-valgrind
# TEST_SHARD=I/N runs only that slice, so CI can spread this leg (~90% of the
# job's wall time) over parallel runners. Unset runs everything. A test took up
# to 65 s on a CI runner, so one counts as hung later than in a plain run.
integration-valgrind: export OANS_TEST_TIMEOUT ?= 300
# Memcheck is bound by the CPU, unlike the suite itself: a worker per core, for
# the extent-layout tests too (tests/run.py --serial-jobs).
VG_JOBS ?= $(shell n=$$(nproc); [ $$n -gt 8 ] || n=8; echo $$n)
integration-valgrind: oans
	@command -v valgrind >/dev/null 2>&1 || { echo "valgrind not installed"; exit 1; }
	rm -rf $(VGLOGDIR) && mkdir -p $(VGLOGDIR)
	OANS_VG_LOGDIR=$(VGLOGDIR) DUPEREMOVE=tests/valgrind-wrap.sh python3 tests/run.py \
		-j $(VG_JOBS) --serial-jobs $(VG_JOBS) \
		$(if $(TEST_DURATIONS),--durations=$(TEST_DURATIONS)) \
		$(if $(TEST_SHARD),--shard $(TEST_SHARD))
	@if find $(VGLOGDIR) -type f -size +0c | grep -q .; then \
		echo "=== valgrind reported errors/leaks ==="; \
		find $(VGLOGDIR) -type f -size +0c -exec cat {} +; \
		exit 1; \
	fi; \
	echo "valgrind: no findings"

# Source invariants that a compiler cannot express, each with its own waiver
# syntax (see the scripts):
#   longpath (#117) - no syscall may take a scanned file's path as a single
#     argument, or it silently ENAMETOOLONGs and the file is dropped;
#   escape (#202) - no scanned file's name may be printed unescaped, or a
#     crafted name rewrites the terminal.
#
# Plus one invariant about the tree rather than the sources: mutate_core.py is
# vendored from unordered_dense, where its test suite lives, so a local edit
# here would leave this repository running something nothing tests.
# Every header compiles on its own, so what a file includes is what it uses and
# a header can move without its includers' include order holding it up.
# -fsyntax-only, minus the dependency-file flags, which would write a "-.d".
# Twice, without and with the ownership checks: they change what a header uses.
# -U, since a DEBUG or SANITIZE build's CFLAGS already defines the macro.
.PHONY: check-headers
check-headers:
	@status=0; for h in src/*.h; do for o in -UOANS_OWNERSHIP_CHECKS $(OWNERSHIP_CHECKS); do \
		printf '#include "%s"\n' "$$(basename $$h)" | \
		$(CC) $(CPPFLAGS) $(filter-out -MMD -MP,$(CFLAGS)) $$o -Werror -Isrc \
			-fsyntax-only -x c - || { echo "$$h is not self-contained $$o"; status=1; }; \
	done; done; exit $$status

.PHONY: lint
lint: check-headers
	@python3 scripts/lint-longpath.py
	@python3 scripts/lint-escape.py
	@python3 scripts/lint-test-hooks.py
	@python3 scripts/test_lint_escape.py
	@python3 scripts/test_bench.py
	@python3 scripts/test_live_block_capture.py
	@python3 scripts/lint-build-flags.py
	@python3 scripts/lint-options.py
	@python3 scripts/test_lint_options.py
	@python3 scripts/lint-test-registry.py
	@python3 scripts/lint-mutate-core.py
	@python3 scripts/mutate/test_report.py
	@python3 scripts/mutate/test_mutate.py
	@python3 scripts/mutate/test_sweep.py
	@python3 scripts/test_agent_timing.py
	@python3 scripts/test_gates.py
	@python3 scripts/lint-agent-files.py
	@python3 scripts/lint-arch.py --check-doc docs/architecture.md

# Replay the known bugs in scripts/mutate/bugs/ and fail if any survives - the
# check that says the tests would still notice #147, #159, #186, #187, #191 and
# #202. Each bug file names the source it mutates on its own first line, so
# this has nothing to know. scripts/mutate/replay.py runs every block of every
# file through one pool of lanes. Not in `check`: it is minutes rather than
# seconds, and it is what the CI `mutation` jobs run, each MUTATE_SHARD=I/N.
.PHONY: mutation-replay
mutation-replay:
	python3 scripts/mutate/replay.py $(if $(MUTATE_SHARD),--shard $(MUTATE_SHARD)) $(MUTATE_ARGS)

# The architecture ratchet (.claude/rules/architecture.md): src/ against the
# layer map in scripts/layers.txt, with today's violations listed in
# scripts/arch-violations.txt and scripts/statics.allow. It reads the objects
# with nm, so it needs the default build, hence `oans` and not `lint`. Any
# other build (DEBUG, SANITIZE, TEST_HOOKS=0, the caller's CFLAGS) links
# different symbols, so the script skips it, saying so, as .build-flags-stamp
# records; LINT_ARCH_REQUIRED=1 (CI, verify.sh) makes that skip a failure.
# The self-test compiles its own fixture with $(CC).
.PHONY: lint-arch
lint-arch: oans
	@python3 scripts/lint-arch.py
	@CC="$(CC)" python3 scripts/test_lint_arch.py

.PHONY: check
check: lint lint-arch test integration

# Everything CI runs, in one command. Each leg rebuilds from scratch on purpose:
# the sanitizer builds use incompatible flags, and a stale object from a previous
# leg fails to link (undefined __ubsan_handle_* / __tsan_* symbols). Ordered
# fastest-failing first, so a plain compile error costs seconds rather than the
# whole run (~7 min with -j on 16 cores; TSAN and valgrind are most of it).
#
# Sanitizer legs must go through make, not a bare `python3 tests/run.py`: the
# SANITIZE_RUN above is what exports the ASAN/UBSAN/LSAN/TSAN options, and
# without them TSAN runs with no suppressions and reports GLib's internals as
# races. Use SAN_CC= to override the sanitizer compiler (clang by default; gcc
# has no ThreadSanitizer support for this configuration).
SAN_CC ?= clang

.PHONY: check-all
check-all:
	@command -v $(SAN_CC) >/dev/null 2>&1 || \
		{ echo "check-all needs $(SAN_CC) for the sanitizer legs (override with SAN_CC=)"; exit 1; }
	@command -v valgrind >/dev/null 2>&1 || { echo "check-all needs valgrind"; exit 1; }
	@echo "=== [1/5] build + lint + unit + integration + sweep ==="
	$(MAKE) clean && $(MAKE) check && $(MAKE) fresh-sweep
	@echo "=== [2/5] AddressSanitizer ==="
	$(MAKE) clean && $(MAKE) integration SANITIZE=address CC=$(SAN_CC)
	@echo "=== [3/5] UndefinedBehaviorSanitizer ==="
	$(MAKE) clean && $(MAKE) integration SANITIZE=undefined CC=$(SAN_CC)
	@echo "=== [4/5] ThreadSanitizer ==="
	$(MAKE) clean && $(MAKE) integration SANITIZE=thread CC=$(SAN_CC)
	@echo "=== [5/5] valgrind memcheck ==="
	$(MAKE) clean && $(MAKE) integration-valgrind
	@echo
	@echo "check-all: all 5 legs passed"

# oans 1.15.0 and older installed `duperemove` and `duperemove.8` as links to
# oans. Remove such a leftover link, and only that: a real duperemove (a file,
# or a link pointing elsewhere) in the same prefix stays.
OLD_LINKS = $(DESTDIR)$(BINDIR)/duperemove=oans \
	    $(DESTDIR)$(MANDIR)/duperemove.8=oans.8
define remove_old_links
	@for l in $(OLD_LINKS); do \
		f=$${l%=*}; \
		if [ -L "$$f" ] && [ "$$(readlink "$$f")" = "$${l#*=}" ]; then \
			echo "removing the old link $$f"; rm -f "$$f"; \
		fi; \
	done
endef

# Install oans, the man page and the zsh completion. `install -D` creates the
# target directories. No `duperemove` name: that stays the real duperemove's.
install: oans $(MANPAGE) $(COMPLETION)
	install -D -m 0755 oans $(DESTDIR)$(BINDIR)/oans
	install -D -m 0644 $(MANPAGE) $(DESTDIR)$(MANDIR)/oans.8
	install -D -m 0644 $(COMPLETION) $(DESTDIR)$(ZSHDIR)/_oans
	$(remove_old_links)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/oans
	rm -f $(DESTDIR)$(MANDIR)/oans.8
	$(remove_old_links)
	rm -f $(DESTDIR)$(ZSHDIR)/_oans

# Optional: the systemd@ template units for scheduled dedupe (see
# systemd/README.md). Not part of `install` so it never assumes systemd.
# ExecStart is rewritten to the real install path ($(BINDIR)/oans).
install-systemd:
	install -d $(DESTDIR)$(UNITDIR)
	sed 's|/usr/bin/oans|$(BINDIR)/oans|' systemd/oans@.service \
		> $(DESTDIR)$(UNITDIR)/oans@.service
	install -m 0644 systemd/oans@.timer $(DESTDIR)$(UNITDIR)/oans@.timer

uninstall-systemd:
	rm -f $(DESTDIR)$(UNITDIR)/oans@.service $(DESTDIR)$(UNITDIR)/oans@.timer

# The layer graph in docs/architecture.md is generated from scripts/layers.txt,
# the includes in src/ and the violation lists; `make lint` fails when it is
# stale. Needs no build and no pandoc.
.PHONY: arch-doc
arch-doc:
	@python3 scripts/lint-arch.py --write-doc docs/architecture.md

# The man page is committed, so building and installing never need pandoc;
# `make doc` regenerates it from the markdown source (for maintainers).
# Prefer a pandoc on PATH, else the one `make pandoc` drops in .pandoc/.
PANDOC = $(or $(shell command -v pandoc 2>/dev/null),$(wildcard $(CURDIR)/.pandoc/pandoc))

.PHONY: doc
doc: arch-doc
	@test -n "$(PANDOC)" || { echo "No pandoc found. Run 'make pandoc' to fetch a prebuilt one, or install it (see CONTRIBUTING.md)."; exit 1; }
	$(PANDOC) --standalone docs/man/oans.md --to man -o $(MANPAGE)

# Fetch a prebuilt pandoc from PyPI's pypandoc_binary wheel into .pandoc/.
# Works where GitHub release downloads are blocked but PyPI is reachable (e.g.
# CI sandboxes). `make doc` then picks it up automatically; nothing to install.
# Pinned so the fetched pandoc (and thus the .8 it generates) is reproducible
# rather than drifting to whatever is newest; this wheel carries pandoc 3.9.
PYPANDOC_VERSION = 1.17
.PHONY: pandoc
pandoc:
	@mkdir -p .pandoc
	pip download pypandoc_binary==$(PYPANDOC_VERSION) --no-deps -d .pandoc
	@cd .pandoc && unzip -o -q pypandoc_binary-*.whl && cp -f pypandoc/files/pandoc pandoc && chmod +x pandoc
	@echo "Fetched $$(.pandoc/pandoc --version | head -1) -> .pandoc/pandoc"

DIST         = oans-$(VERSION)
DIST_TARBALL = $(DIST).tar.gz
DIST_SOURCES = $(CFILES) $(sort $(wildcard src/*.h)) LICENSE Makefile \
	README.md docs/man/oans.md docs/nas-quickstart.md $(MANPAGE) $(COMPLETION) \
	systemd/oans@.service systemd/oans@.timer systemd/README.md

# Source tarball with the resolved version embedded, so tarball builds (no
# .git) still report it. --parents keeps the src/, docs/, completion/ layout.
tarball: clean $(DIST_SOURCES)
	tmp=$$(mktemp -d) && mkdir -p "$$tmp/$(DIST)" && \
	cp --parents $(DIST_SOURCES) "$$tmp/$(DIST)" && \
	echo '$(VERSION)' > "$$tmp/$(DIST)/version" && \
	tar -C "$$tmp" -zcf $(DIST_TARBALL) $(DIST) && \
	rm -fr "$$tmp"

clean:
	rm -f $(OBJECTS) $(DEPENDS) $(TEST_OBJECTS) $(TEST_DEPENDS) oans test test.d $(DIST_TARBALL) .version-stamp .test-hooks-stamp .build-flags-stamp *~
