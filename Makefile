# sloperinaGZ (C++23 freestanding native build): see docs/ARCHITECTURE.md.
#
#   make            build bin/subsdk9 and one bin/<build id>.ips per supported game
#   make patches    build only the IPS patches (host mkips)
#   make test       syntax-check Switch-only units on host, then compile and run host unit tests
#   make test-asan  the host unit tests again, built with AddressSanitizer and UndefinedBehaviorSanitizer
#   make dist       stage install trees in dist/ (atmosphere/, lichii/, exefs/, console/)
#   make clean
#
# Needs devkitA64 (DEVKITPRO set) and a host C++23 compiler (GCC 14 or newer for the tests), or ./docker-make.

# "<VERSION> (<git describe>)", or "<VERSION>" alone on its own tag v<VERSION> (as ./docker-make makes it).
ifeq ($(origin PACKAGE_VERSION), undefined)
VERSION_NUMBER       := $(shell cat VERSION 2>/dev/null || echo 0)
VERSION_DESCRIBE     := $(shell git describe --tags --always --dirty 2>/dev/null || echo unknown)
PACKAGE_VERSION      := $(if $(filter v$(VERSION_NUMBER),$(VERSION_DESCRIBE)),$(VERSION_NUMBER),$(VERSION_NUMBER) ($(VERSION_DESCRIBE)))
endif
DEVKITPRO            ?= /opt/devkitpro
TOOLS                 = $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
CC                    = $(TOOLS)gcc
CXX                   = $(TOOLS)g++
ELF2NSO               = $(DEVKITPRO)/tools/bin/elf2nso
HOSTCC               ?= gcc
HOSTCXX              ?= g++

PROGRAM_ID            = 0400486024DEC000
BUILD_IDS             = 33FA6C2C23848282A77E8B88A0A93F4887C55920 E0F3CCFAF50065AE4EA01EB5AEB13B1A45DA3348
SUBSDK                = subsdk9
NAME                  = sloperinaGZ

SRCDIR                = src
HOSTDIR               = src/host
TESTDIR               = tests
LDSCRIPT              = lib/ootgz.ld
OBJDIR                = obj
BINDIR                = bin
DISTDIR               = dist

OPTIONS              ?=
DEBUG_INFO           ?= -g
LTO                  ?=

ARCHFLAGS             = -march=armv8-a+crc+crypto -mtune=cortex-a78 -mtp=soft -fPIC $(LTO)
COMMON_FLAGS          = -O2 $(DEBUG_INFO) -Wall -Wextra -Wno-unused-parameter $(ARCHFLAGS) \
                        -fno-math-errno -fvisibility=hidden -ffunction-sections -fdata-sections \
                        -fno-asynchronous-unwind-tables -fno-unwind-tables \
                        -fno-stack-protector -fno-plt -fno-common \
                        -I$(SRCDIR) -I$(OBJDIR) -DHSS_ORDERED_AIM $(addprefix -D,$(filter-out HSS_ORDERED_AIM,$(OPTIONS)))
CFLAGS                = -std=gnu11 -MMD -MP $(COMMON_FLAGS)
CXXFLAGS              = -std=c++23 -MMD -MP $(COMMON_FLAGS) \
                        -fno-exceptions -fno-rtti -fno-threadsafe-statics -fno-use-cxa-atexit
ASFLAGS               = $(ARCHFLAGS)
LDFLAGS               = -shared -nostdlib -nostartfiles -T $(LDSCRIPT) \
                        -Wl,--gc-sections -Wl,-z,text -Wl,-z,max-page-size=0x1000 \
                        -Wl,--hash-style=sysv -Wl,-Bsymbolic -Wl,--build-id=sha1 \
                        -Wl,-init=ootgz_module_init -Wl,--exclude-libs=ALL
LDLIBS                = -lgcc

# -ffp-contract=off: a*b+c stays two roundings at every -O level and on every host (GCC fuses it into one fma
# on aarch64 at -O2 only), so the suites' hashes of drawn geometry are the same under test-asan's -O1 and on x86.
HOST_FPFLAGS          = -ffp-contract=off
HOST_CXXFLAGS         = -std=c++23 -O2 -MMD -MP -fno-math-errno $(HOST_FPFLAGS) -Wall -Wextra -Werror -Wno-unused-parameter -I$(SRCDIR) -DHSS_ORDERED_AIM
# Host unit tests: their objects live under HOST_OBJDIR, built with HOST_SANFLAGS added (test-asan sets both).
HOST_OBJDIR          ?= $(OBJDIR)
HOST_SANFLAGS        ?=
HOST_TEST_CXXFLAGS    = $(HOST_CXXFLAGS) $(HOST_SANFLAGS)

NSO_DIRS              = platform game render app features
CXXSRC                = $(foreach d,$(NSO_DIRS),$(wildcard $(SRCDIR)/$(d)/*.cpp) $(wildcard $(SRCDIR)/$(d)/*/*.cpp))
CSRC                  = $(SRCDIR)/third_party/zstd_stream.c $(wildcard $(SRCDIR)/game/generated/*.c)
SSRC                  = $(wildcard $(SRCDIR)/platform/*.S)

OBJS                  = $(patsubst $(SRCDIR)/%.S,$(OBJDIR)/%.o,$(SSRC)) \
                        $(patsubst $(SRCDIR)/%.c,$(OBJDIR)/%.o,$(CSRC)) \
                        $(patsubst $(SRCDIR)/%.cpp,$(OBJDIR)/%.o,$(CXXSRC))

PATCHES               = $(addprefix $(BINDIR)/,$(addsuffix .ips,$(BUILD_IDS)))
TEST_SRCS             = $(wildcard $(TESTDIR)/test_*.cpp)
TEST_BINS             = $(patsubst $(TESTDIR)/%.cpp,$(HOST_OBJDIR)/tests/%,$(TEST_SRCS))

all: $(BINDIR)/$(SUBSDK) $(PATCHES)

patches: $(PATCHES)

# Each is rewritten only when its text changes, so a unit is rebuilt only when what it includes changed: a new
# PACKAGE_VERSION rebuilds the units that include build_version.hpp (core/version.hpp), not the whole tree.
$(OBJDIR)/build_version.hpp: VERSION FORCE
	@mkdir -p $(@D)
	@{ printf '#pragma once\n'; \
	  printf 'inline constexpr const char kBuildVersion[] = "%s";\n' "$(PACKAGE_VERSION)"; } > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@; rm -f $@.tmp

$(OBJDIR)/build_info.hpp: FORCE | $(OBJDIR)/build_version.hpp
	@mkdir -p $(@D)
	@d=$$(LC_ALL=C date +%-d); \
	case $$d in 11|12|13) o=th;; *1) o=st;; *2) o=nd;; *3) o=rd;; *) o=th;; esac; \
	{ printf '#pragma once\n'; \
	  printf '#include "core/version.hpp"\n'; \
	  printf 'inline constexpr const char* kBuildWhen = "%s%s %s";\n' "$$d" "$$o" "$$(LC_ALL=C date +'%B, %Y')"; } > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@; rm -f $@.tmp
FORCE:

$(OBJDIR)/%.o: $(SRCDIR)/%.cpp | $(OBJDIR)/build_info.hpp
	@mkdir -p $(@D)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJDIR)/third_party/%.o: $(SRCDIR)/third_party/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -I$(SRCDIR)/third_party -include $(SRCDIR)/third_party/zstd_shim.h -c $< -o $@

$(OBJDIR)/game/generated/%.o: $(SRCDIR)/game/generated/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJDIR)/%.o: $(SRCDIR)/%.S
	@mkdir -p $(@D)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BINDIR)/ootgz.elf: $(OBJS) $(LDSCRIPT) | $(BINDIR)
	$(CXX) $(ARCHFLAGS) $(LDFLAGS) -o $@ $(filter %.o,$^) $(LDLIBS)
	@# Reject non-empty .init_array (all globals must be constinit + explicit init()).
	@init_sz=$$($(TOOLS)readelf -S -W $@ | awk '$$2==".init_array" {print $$6}'); \
	if [ -n "$$init_sz" ] && [ "$$((0x$$init_sz))" -ne 0 ]; then \
	  echo "error: non-empty .init_array (0x$$init_sz bytes) — use constinit + explicit init()"; \
	  rm -f $@; exit 1; \
	fi
	@# Reject .data objects of 4 KiB or more (a non-zero default member initializer keeps a global out of .bss).
	@big=$$($(TOOLS)nm -S -C $@ | awk '($$3=="d" || $$3=="D") && substr($$2, 1, length($$2) - 3) !~ /^0*$$/ {print $$2, $$4}'); \
	if [ -n "$$big" ]; then echo "error: .data objects of 4 KiB or more (zero-initialise them to keep them in .bss):"; echo "$$big"; rm -f $@; exit 1; fi
	@# Reject undefined symbols the game's loader cannot resolve.
	@missing=$$($(TOOLS)readelf --dyn-syms -W $@ | awk '$$7=="UND" && $$8!="" {print $$8}' | LC_ALL=C sort -u | LC_ALL=C comm -23 - lib/imports.txt); \
	if [ -n "$$missing" ]; then echo "error: not defined, and not a known import (lib/imports.txt):"; echo "$$missing"; rm -f $@; exit 1; fi

$(BINDIR)/$(SUBSDK): $(BINDIR)/ootgz.elf
	$(ELF2NSO) $< $@

$(OBJDIR)/host/mkips: $(HOSTDIR)/mkips.cpp
	@mkdir -p $(@D)
	$(HOSTCXX) $(HOST_CXXFLAGS) -o $@ $<

$(PATCHES): $(OBJDIR)/host/mkips | $(BINDIR)
	$(OBJDIR)/host/mkips $@

# Switch-only units (render/gpu/, nvn_hook, runtime, platform/ Horizon glue) are not linked into the
# host tests; derive HOST_LIB_SRCS by excluding them so new features are host-built automatically.
NSO_ONLY_SRCS         = $(addprefix $(SRCDIR)/, \
                        platform/fs.cpp platform/got.cpp platform/input.cpp \
                        platform/log.cpp platform/memory.cpp platform/runtime.cpp \
                        platform/svc.cpp platform/swkbd.cpp platform/time.cpp \
                        game/romfs.cpp game/zstd.cpp \
                        render/nvn_hook.cpp render/gpu/gpu_atlas.cpp \
                        render/gpu/gpu_context.cpp render/gpu/gpu_draw.cpp \
                        render/gpu/gpu_hud.cpp render/gpu/gpu_input_display.cpp \
                        render/gpu/gpu_menu.cpp render/gpu/gpu_overlay3d.cpp \
                        render/gpu/gpu_shapes.cpp \
                        app/runtime.cpp)
HOST_LIB_SRCS         = $(filter-out $(NSO_ONLY_SRCS),$(CXXSRC)) \
                        $(wildcard $(TESTDIR)/fakes/*.cpp)
HOST_GEN_SRCS         = $(wildcard $(SRCDIR)/game/generated/*.c)
HOST_LIB_OBJS         = $(patsubst %.cpp,$(HOST_OBJDIR)/host_lib/%.o,$(HOST_LIB_SRCS)) \
                        $(patsubst %.c,$(HOST_OBJDIR)/host_lib/%.o,$(HOST_GEN_SRCS))
HOST_LIB_ARCHIVE      = $(HOST_OBJDIR)/host_lib/libhost.a
# Switch-only units whose logic a suite tests on the host against fakes of what they call (the SDK,
# the IPC transport, the GOT): built like the host library, linked only into the suite named here.
HOST_SEAM_OBJS        = $(HOST_OBJDIR)/host_lib/$(SRCDIR)/platform/fs.o
$(HOST_OBJDIR)/tests/test_fs_adapter: $(HOST_OBJDIR)/host_lib/$(SRCDIR)/platform/fs.o
.SECONDARY: $(HOST_LIB_OBJS) $(HOST_SEAM_OBJS)

$(HOST_OBJDIR)/host_lib/%.o: %.c
	@mkdir -p $(@D)
	$(HOSTCC) -std=gnu11 -O2 -MMD -MP $(HOST_FPFLAGS) -Wall -Wextra -Wno-unused-parameter $(HOST_SANFLAGS) -I$(SRCDIR) -c $< -o $@

$(HOST_OBJDIR)/host_lib/%.o: %.cpp
	@mkdir -p $(@D)
	$(HOSTCXX) $(HOST_TEST_CXXFLAGS) -I$(TESTDIR) -c $< -o $@

$(HOST_LIB_ARCHIVE): $(HOST_LIB_OBJS)
	@mkdir -p $(@D)
	@rm -f $@
	ar rcs $@ $^

# A suite's own seam objects (prerequisites above) come before the library, so they take precedence.
$(HOST_OBJDIR)/tests/%: $(TESTDIR)/%.cpp $(HOST_LIB_ARCHIVE)
	@mkdir -p $(@D)
	$(HOSTCXX) $(HOST_TEST_CXXFLAGS) -I$(TESTDIR) -o $@ $< $(filter $(HOST_SEAM_OBJS),$^) $(HOST_LIB_ARCHIVE)

# Syntax-check Switch-only units on host so `make test` still catches broken includes/signatures.
NSO_SYNTAX_STAMPS     = $(patsubst $(SRCDIR)/%.cpp,$(OBJDIR)/host_syntax/%.ok,$(NSO_ONLY_SRCS))

$(OBJDIR)/host_syntax/%.ok: $(SRCDIR)/%.cpp | $(OBJDIR)/build_info.hpp
	@mkdir -p $(@D)
	$(HOSTCXX) $(HOST_CXXFLAGS) -I$(OBJDIR) -MF $(@:.ok=.d) -MT $@ -fsyntax-only $< && touch $@

syntax-check: $(NSO_SYNTAX_STAMPS)

# Enforce architecture layer boundaries (docs/ARCHITECTURE.md §1.3).
check-layers:
	@fail=0; \
	hits=$$(grep -rnE '#include "platform/(svc|got|nn_sdk)\.hpp"' $(SRCDIR)/features/ || true); \
	if [ -n "$$hits" ]; then echo "layer violation (features -> platform/{svc,got,nn_sdk}):"; echo "$$hits"; fail=1; fi; \
	hits=$$(grep -rnE '#include "(app|features)/' $(SRCDIR)/core/ $(SRCDIR)/platform/ $(SRCDIR)/game/ $(SRCDIR)/render/ || true); \
	if [ -n "$$hits" ]; then echo "layer violation (lower layer -> app/features):"; echo "$$hits"; fail=1; fi; \
	hits=$$(grep -rnE '#include "render/' $(SRCDIR)/core/ $(SRCDIR)/platform/ $(SRCDIR)/game/ || true); \
	if [ -n "$$hits" ]; then echo "layer violation (core/platform/game -> render):"; echo "$$hits"; fail=1; fi; \
	hits=$$(grep -rnE '#include "(platform|game|render|app|features)/' $(SRCDIR)/core/ || true); \
	if [ -n "$$hits" ]; then echo "layer violation (core -> non-core):"; echo "$$hits"; fail=1; fi; \
	exit $$fail

# lang/template.json is what tools/lang_template.py makes of the sources: a menu text added, changed or
# removed without regenerating it fails here.
check-lang:
	@mkdir -p $(OBJDIR)/lang
	@python3 tools/lang_template.py $(OBJDIR)/lang/template.json >/dev/null
	@cmp -s $(OBJDIR)/lang/template.json lang/template.json || { \
	  echo "lang/template.json differs from what the sources make: run python3 tools/lang_template.py"; \
	  diff lang/template.json $(OBJDIR)/lang/template.json | head -40; exit 1; }

test: check-layers check-lang $(NSO_SYNTAX_STAMPS) test-run

# Builds and runs every suite (TEST_BINS), stopping at the first that fails.
test-run: $(TEST_BINS)
	@for t in $(TEST_BINS); do echo "=== $$t ==="; $$t || exit 1; done

# The suites built in their own object tree with AddressSanitizer and UndefinedBehaviorSanitizer; any
# finding stops the suite with an error. GCC's null, nonnull-attribute and returns-nonnull-attribute
# checks make a global's address non-constant (builds.hpp's static_asserts fail), so they are left out;
# ASan still stops on a null access. float-cast-overflow (not part of GCC's "undefined") catches a float
# converted to an integer type that can't hold it, which gives different results on aarch64 and x86-64.
ASAN_FLAGS            = -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined,float-cast-overflow \
                        -fno-sanitize=null,nonnull-attribute,returns-nonnull-attribute -fno-sanitize-recover=all
test-asan:
	@ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=print_stacktrace=1 \
	  $(MAKE) --no-print-directory test-run HOST_OBJDIR=$(OBJDIR)/asan HOST_SANFLAGS="$(ASAN_FLAGS)"

$(OBJDIR) $(BINDIR):
	mkdir -p $@

dist: all
	rm -rf $(DISTDIR)
	mkdir -p $(DISTDIR)/atmosphere/contents/$(PROGRAM_ID)/exefs \
	         $(DISTDIR)/atmosphere/exefs_patches/$(NAME) \
	         $(DISTDIR)/lichii/load/$(PROGRAM_ID)/$(NAME)/exefs $(DISTDIR)/exefs \
	         $(DISTDIR)/console/exefs
	cp $(BINDIR)/$(SUBSDK) $(DISTDIR)/atmosphere/contents/$(PROGRAM_ID)/exefs/
	cp $(PATCHES) $(DISTDIR)/atmosphere/exefs_patches/$(NAME)/
	cp $(BINDIR)/$(SUBSDK) $(PATCHES) $(DISTDIR)/lichii/load/$(PROGRAM_ID)/$(NAME)/exefs/
	cp $(BINDIR)/$(SUBSDK) $(PATCHES) $(DISTDIR)/exefs/
	cp $(BINDIR)/$(SUBSDK) $(DISTDIR)/console/exefs/subsdk1
	cp $(PATCHES) $(DISTDIR)/console/exefs/
	mkdir -p $(DISTDIR)/sd/$(NAME)/lang && cp lang/template.json $(DISTDIR)/sd/$(NAME)/lang/

clean:
	rm -rf $(OBJDIR) $(BINDIR) $(DISTDIR)

.PHONY: all patches test test-run test-asan syntax-check check-layers check-lang dist clean FORCE

-include $(OBJS:.o=.d) $(HOST_LIB_OBJS:.o=.d) $(HOST_SEAM_OBJS:.o=.d) $(TEST_BINS:=.d) $(NSO_SYNTAX_STAMPS:.ok=.d) \
         $(OBJDIR)/host/mkips.d
