# ------------------------------------------------------------------------------
# Options 
# ------------------------------------------------------------------------------

PLAT ?= LINUX
TYPE ?= DEBUG
ASAN ?= 0
TSAN ?= 0
LTO  ?= 0
# The free-threaded Python in place of the one with the GIL. For a 'make clean' in between
PY_FT ?= 0
# Built by the profile of a run: GEN builds one that writes the profile of what it plays to PGO_DIR
# as it exits, USE one laid out by it. For GCC, with a 'make clean' and a 'make python' between the two
PGO  ?=
PGO_DIR ?= $(CURDIR)/prof
# Whether a release build, too, tells the threads' stacks where it hangs or crashes
WATCHDOG ?= 0
GIT_VERSION := "$(shell git describe --always)"

# ------------------------------------------------------------------------------
# Sources 
# ------------------------------------------------------------------------------

PF_DIRS = $(sort $(dir $(wildcard ./src/*/), ./src/))
PF_SRCS = $(foreach dir,$(PF_DIRS),$(wildcard $(dir)*.c))
PF_SRC_OBJS = $(PF_SRCS:./src/%.c=./obj/%.o)
PF_ASM = $(foreach dir,$(PF_DIRS),$(wildcard $(dir)*.S))
PF_ASM_OBJS = $(PF_ASM:./src/%.S=./obj/%.o)
PF_OBJS = $(PF_SRC_OBJS) $(PF_ASM_OBJS)
PF_DEPS = $(PF_SRC_OBJS:%.o=%.d)

# ------------------------------------------------------------------------------
# Library Dependencies
# ------------------------------------------------------------------------------

GLEW_SRC = ./deps/GLEW
SDL2_SRC = ./deps/SDL2
PYTHON_SRC = ./deps/Python
OPENAL_SRC = ./deps/openal-soft
MIMALLOC_SRC = ./deps/mimalloc

# ------------------------------------------------------------------------------
# Linux
# ------------------------------------------------------------------------------

LINUX_GLEW_LIB = libGLEW.so.2.3
LINUX_SDL2_LIB = libSDL2-2.0.so.0
LINUX_PYTHON_LIB = libpython3.15$(PY_FT_INFIX)$(PY_ASAN_INFIX).so.1.0
LINUX_PYTHON_TARGET = libpython3.15$(PY_FT_INFIX).so
LINUX_OPENAL_LIB = libopenal.so.1

LINUX_MIMALLOC_DEBUG_LIB = libmimalloc$(MI_ASAN_INFIX)-debug.so.2
LINUX_MIMALLOC_RELEASE_LIB = libmimalloc$(MI_ASAN_INFIX).so.2
LINUX_MIMALLOC_LIB = $(LINUX_MIMALLOC_$(TYPE)_LIB)

LINUX_SDL2_CONFIG = --host=x86_64-pc-linux-gnu
LINUX_PYTHON_CONFIG = --host=x86_64-pc-linux-gnu
LINUX_OPENAL_OPTS = "-DALSOFT_UTILS=OFF -DALSOFT_EXAMPLES=OFF"

LINUX_CC = gcc
LINUX_BIN = ./bin/pf
LINUX_LDFLAGS = \
	-l:$(MIMALLOC_LIB) \
	-l:$(SDL2_LIB) \
	-l:$(GLEW_LIB) \
	-l:$(PYTHON_LIB) \
	-l:$(OPENAL_LIB) \
	-lGL \
	-ldl \
	-lutil \
	-Xlinker -export-dynamic \
	-Xlinker -rpath='$$ORIGIN/../lib'

LINUX_DEFS = -D_DEFAULT_SOURCE

# ------------------------------------------------------------------------------
# Windows
# ------------------------------------------------------------------------------

WINDOWS_GLEW_LIB = glew32.dll
WINDOWS_SDL2_LIB = SDL2.dll
WINDOWS_PYTHON_LIB = libpython3.15$(PY_FT_INFIX).a
WINDOWS_OPENAL_LIB = OpenAL32.dll

WINDOWS_MIMALLOC_DEBUG_LIB = mimalloc-debug.dll
WINDOWS_MIMALLOC_RELEASE_LIB = mimalloc.dll
WINDOWS_MIMALLOC_LIB = $(WINDOWS_MIMALLOC_$(TYPE)_LIB)

WINDOWS_MIMALLOC_DEBUG_LINKER_FLAG = -lmimalloc-redirect -lmimalloc-debug
WINDOWS_MIMALLOC_RELEASE_LINKER_FLAG = -lmimalloc-redirect -lmimalloc
WINDOWS_MIMALLOC_LINKER_FLAG = $(WINDOWS_MIMALLOC_$(TYPE)_LINKER_FLAG)

# From Linux it is linked by ld itself, which has no -mcrtdll
ifneq ($(OS),Windows_NT)
WINDOWS_GLEW_OPTS = "SYSTEM=linux-mingw64" LDFLAGS.EXTRA="-lucrt -nostdlib"
else
WINDOWS_GLEW_OPTS = LDFLAGS.EXTRA="-mcrtdll=ucrt -lucrt -nostdlib"
endif

WINDOWS_SDL2_CONFIG = --host=x86_64-w64-mingw32
WINDOWS_OPENAL_OPTS = \
	-DCMAKE_TOOLCHAIN_FILE=XCompile.txt \
	-DHOST=x86_64-w64-mingw32 \
	-DALSOFT_UTILS=OFF \
	-DALSOFT_EXAMPLES=OFF \
	-DCMAKE_SHARED_LINKER_FLAGS="-mcrtdll=ucrt -lucrt"
WINDOWS_MIMALLOC_OPTS = \
	-DCMAKE_SYSTEM_NAME=Windows \
	-DCMAKE_SYSTEM_PROCESSOR=x86_64 \
	-DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
	-DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ \
	-DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres \
	-DCMAKE_LINKER=x86_64-w64-wingw32-ld \
	-DCMAKE_SHARED_LINKER_FLAGS="-mcrtdll=ucrt -lucrt"

WINDOWS_CC = x86_64-w64-mingw32-gcc
WINDOWS_BIN = ./lib/pf.exe
WINDOWS_LDFLAGS = \
	$(WINDOWS_MIMALLOC_LINKER_FLAG) \
	-mcrtdll=ucrt \
	-lucrt \
	-lSDL2 \
	-lglew32 \
	-l:$(PYTHON_LIB) \
	-lversion \
	-lws2_32 \
	-lbcrypt \
	-lpathcch \
	-lOpenAL32 \
	-lopengl32 \
	-lpsapi \
	-luuid

# The headers of the C runtime it is linked to, which MinGW may not take by itself
WINDOWS_DEFS = -mcrtdll=ucrt -DPy_NO_ENABLE_SHARED $(PY_FT_DEFS)

# ------------------------------------------------------------------------------
# Platform-Agnostic
# ------------------------------------------------------------------------------

CC = $($(PLAT)_CC)
BIN = $($(PLAT)_BIN)
PLAT_LDFLAGS = $($(PLAT)_LDFLAGS)
DEFS = $($(PLAT)_DEFS) -DGIT_VERSION=\"$(GIT_VERSION)\"

GLEW_LIB = $($(PLAT)_GLEW_LIB)
SDL2_LIB = $($(PLAT)_SDL2_LIB)
PYTHON_LIB = $($(PLAT)_PYTHON_LIB)
OPENAL_LIB = $($(PLAT)_OPENAL_LIB)
MIMALLOC_LIB = $($(PLAT)_MIMALLOC_LIB)

SDL2_CONFIG = $($(PLAT)_SDL2_CONFIG)
PYTHON_CONFIG = $($(PLAT)_PYTHON_CONFIG)
PYTHON_TARGET = $($(PLAT)_PYTHON_TARGET)
GLEW_OPTS = $($(PLAT)_GLEW_OPTS)
OPENAL_OPTS = $($(PLAT)_OPENAL_OPTS)

MIMALLOC_DEBUG_OPTS = -DCMAKE_BUILD_TYPE=Debug
MIMALLOC_RELEASE_OPTS = -DCMAKE_BUILD_TYPE=Release
MIMALLOC_OPTS = $(MIMALLOC_$(TYPE)_OPTS) $($(PLAT)_MIMALLOC_OPTS) -DCMAKE_C_FLAGS=-I../include

MIMALLOC_BUILD = $(MIMALLOC_SRC)/build$(MI_ASAN_INFIX)
PYTHON_BUILD = $(PYTHON_SRC)/build$(PY_FT_INFIX)$(PY_ASAN_INFIX)
# The import system's code, which the Windows builds take as made here
PYTHON_FROZEN = frozen_modules/importlib._bootstrap.h
# Where pyconfig.h is
ifeq ($(PLAT),WINDOWS)
PYTHON_CONFIG_DIR = $(PYTHON_SRC)/PC
else
PYTHON_CONFIG_DIR = $(PYTHON_BUILD)
endif
PYTHON_CFLAGS = -g -O3 -DNDEBUG -fwrapv -fno-strict-aliasing -fno-semantic-interposition

WARNING_FLAGS = \
	-Wall \
	-Wno-missing-braces \
	-Wno-unused-function \
	-Wno-unused-variable \
	-Werror

EXTRA_DEBUG_FLAGS = -g
EXTRA_RELEASE_FLAGS = -g -DNDEBUG
EXTRA_FLAGS = $(EXTRA_$(TYPE)_FLAGS)
ifneq ($(WATCHDOG),0)
EXTRA_FLAGS += -DPF_WATCHDOG
endif

ifneq ($(ASAN),0)
ASAN_CFLAGS = -fsanitize=address
ASAN_LDFLAGS = -fsanitize=address
MI_ASAN_INFIX = -asan
MIMALLOC_OPTS += -DMI_TRACK_ASAN=ON -DMI_OVERRIDE=OFF
PY_ASAN_INFIX = -asan
PYTHON_CFLAGS = -g -O1 -fwrapv -fno-strict-aliasing
PY_ASAN_CONFIG = --without-pymalloc
endif

ifneq ($(PY_FT),0)
PY_FT_INFIX = t
PY_FT_CONFIG = --disable-gil
PY_FT_DEFS = -DPy_GIL_DISABLED=1
endif

ifneq ($(TSAN),0)
TSAN_CFLAGS = -fsanitize=thread -static-libtsan
TSAN_LDFLAGS = -fsanitize=thread -static-libtsan
endif

ifneq ($(LTO),0)
LTO_CFLAGS = -flto
LTO_LDFLAGS = -flto=auto
endif

# Counted or laid out otherwise the code has the compiler take set variables for unset: told, not an error
PGO_GEN_CFLAGS = -fprofile-generate=$(PGO_DIR) -fprofile-update=prefer-atomic -Wno-error=maybe-uninitialized
PGO_GEN_LDFLAGS = -fprofile-generate=$(PGO_DIR)
# What the run did not get to is built for speed all the same, and a source changed since only loses by it
PGO_USE_CFLAGS = -fprofile-use=$(PGO_DIR) -fprofile-correction -fprofile-partial-training \
	-Wno-missing-profile -Wno-coverage-mismatch -Wno-error=maybe-uninitialized
PGO_CFLAGS = $(PGO_$(PGO)_CFLAGS)
PGO_LDFLAGS = $(PGO_$(PGO)_LDFLAGS)

CFLAGS = \
	-I$(GLEW_SRC)/include \
	-I$(SDL2_SRC)/include \
	-I$(PYTHON_CONFIG_DIR) \
	-I$(PYTHON_SRC)/Include \
	-I$(PYTHON_SRC)/Include/internal \
	-I$(OPENAL_SRC)/include \
	-I$(MIMALLOC_SRC)/include \
	-std=c99 \
	-O3 \
	-fno-strict-aliasing \
	-fwrapv \
	$(ASAN_CFLAGS) \
	$(TSAN_CFLAGS) \
	$(WARNING_FLAGS) \
	$(LTO_CFLAGS) \
	$(PGO_CFLAGS) \
	$(EXTRA_FLAGS)

LDFLAGS = \
	-L./lib/ \
	-lm \
	-lpthread \
	-g \
	$(ASAN_LDFLAGS) \
	$(TSAN_LDFLAGS) \
	$(LTO_LDFLAGS) \
	$(PGO_LDFLAGS) \
	$(PLAT_LDFLAGS)

DEPS = \
	./lib/$(GLEW_LIB) \
	./lib/$(SDL2_LIB) \
	./lib/$(PYTHON_LIB) \
	./lib/$(OPENAL_LIB) \
	./lib/$(MIMALLOC_LIB)

ifeq ($(PLAT),WINDOWS)
DEPS += ./lib/mimalloc-redirect.dll
endif

# ------------------------------------------------------------------------------
# Targets
# ------------------------------------------------------------------------------

./lib/$(GLEW_LIB):
	mkdir -p ./lib
	make -C $(GLEW_SRC) extensions 
	make -C $(GLEW_SRC) $(GLEW_OPTS) glew.lib.shared
	cp $(GLEW_SRC)/lib/$(GLEW_LIB) $@

./lib/$(SDL2_LIB):
	mkdir -p ./lib
	mkdir -p $(SDL2_SRC)/build
	cd $(SDL2_SRC)/build \
		&& ../configure $(SDL2_CONFIG) \
		&& make
	cp $(SDL2_SRC)/build/build/.libs/$(SDL2_LIB) $@

ifeq ($(PLAT),WINDOWS)
./lib/$(PYTHON_LIB):
	mkdir -p ./lib
	mkdir -p $(PYTHON_BUILD)
	$(MAKE) -C $(PYTHON_BUILD) -f ../PC/Makefile.mingw SRCDIR=.. CC=$(CC) LIB=$(PYTHON_LIB) \
		CFLAGS="$(PYTHON_CFLAGS) $(PY_FT_DEFS) $(PGO_CFLAGS)"
	cp $(PYTHON_BUILD)/$(PYTHON_LIB) $@
else
./lib/$(PYTHON_LIB):
	mkdir -p $(PYTHON_BUILD)
	cd $(PYTHON_BUILD) \
	&& ../configure \
		$(PYTHON_CONFIG) \
		--build=x86_64-pc-linux-gnu \
		--enable-shared \
		--disable-ipv6 \
		--disable-test-modules \
		--without-ensurepip \
		--without-static-libpython \
		--without-remote-debug \
		ac_cv_func_dlopen=no \
		$(PY_FT_CONFIG) \
		$(PY_ASAN_CONFIG) \
	&& $(MAKE) $(PYTHON_TARGET) OPT="-Wall" CFLAGS="$(PYTHON_CFLAGS) $(ASAN_CFLAGS) $(PGO_CFLAGS)" LDFLAGS="$(ASAN_LDFLAGS) $(PGO_LDFLAGS)" INSTSONAME=$(PYTHON_LIB)
	cp $(PYTHON_BUILD)/$(PYTHON_TARGET) $@
	@[ "$(PY_FT)$(ASAN)" != 00 ] || cmp -s $(PYTHON_BUILD)/Python/$(PYTHON_FROZEN) $(PYTHON_SRC)/PC/$(PYTHON_FROZEN) \
		|| echo "$(PYTHON_SRC)/PC/$(PYTHON_FROZEN) is out of date: copy it from $(PYTHON_BUILD)/Python/$(PYTHON_FROZEN) for the Windows builds"
endif

./lib/$(OPENAL_LIB):
	mkdir -p $(OPENAL_SRC)/build
ifeq ($(OS),Windows_NT)
	ln -sf $(shell which windres) $(OPENAL_SRC)/build/x86_64-w64-mingw32-windres
endif
	cd $(OPENAL_SRC)/build \
		&& export PATH="$(shell pwd)/$(OPENAL_SRC)/build:$$PATH" \
		&& cmake .. $(OPENAL_OPTS) \
		-DCMAKE_CXX_FLAGS="-I. -I.. -I../include -I../alc -I../common" \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 \
		&& make 
	cp $(OPENAL_SRC)/build/$(OPENAL_LIB) $@

./lib/$(MIMALLOC_LIB):
	mkdir -p $(MIMALLOC_BUILD)
	cd $(MIMALLOC_BUILD) \
		&& export CFLAGS="-DERROR_COMMITMENT_MINIMUM=0x0000027B" \
		&& cmake .. $(MIMALLOC_OPTS) \
		&& make
	cp $(MIMALLOC_BUILD)/$(MIMALLOC_LIB) $@

./lib/mimalloc-redirect.dll: ./lib/$(MIMALLOC_LIB)
	cp $(MIMALLOC_SRC)/bin/$(notdir $@) $@

deps: $(DEPS)

# Python alone, built anew, as for a PGO that its library was not built with
python:
	rm -rf $(PYTHON_BUILD) ./lib/$(PYTHON_LIB)
	$(MAKE) ./lib/$(PYTHON_LIB)

$(PF_SRC_OBJS): ./obj/%.o: ./src/%.c
	@mkdir -p $(dir $@)
	@printf "%-8s %s\n" "[CC]" $@
	@$(CC) -MT $@ -MMD -MP -MF ./obj/$*.d $(CFLAGS) $(DEFS) -c $< -o $@

$(PF_ASM_OBJS): ./obj/%.o: ./src/%.S
	@mkdir -p $(dir $@)
	@printf "%-8s %s\n" "[AS]" $@
	@$(CC) $(CFLAGS) $(DEFS) -c $< -o $@

$(BIN): $(PF_OBJS)
	@mkdir -p ./bin
	@printf "%-8s %s\n" "[LD]" $@
	@$(CC) $^ -o $(BIN) $(LDFLAGS)
ifeq ($(OS),Windows_NT)
	@./deps/mimalloc/bin/minject.exe -f $@
	@mv ./lib/pf-mi.exe $@
endif

./obj/version.o: .FORCE
.FORCE:

-include $(PF_DEPS)

.PHONY: pf python clean run run_editor clean_deps launchers .FORCE

pf: $(BIN)

clean_deps:
	cd deps/GLEW && git clean -f -d
	cd deps/SDL2 && git clean -f -d
	cd deps/Python && git clean -f -d
	cd deps/openal-soft && git clean -f -d
	cd deps/mimalloc && git clean -f -d
	rm -rf deps/SDL2/build
	rm -rf deps/Python/build deps/Python/buildt deps/Python/build-asan deps/Python/buildt-asan
	rm -rf deps/openal-soft/build
	rm -rf deps/mimalloc/build
	rm -rf ./lib/*

clean:
	rm -rf $(PF_OBJS) $(PF_DEPS) $(BIN) 

run:
	@$(BIN) ./ ./scripts/rts/main.py

run_editor:
	@$(BIN) ./ ./scripts/editor/main.py

launchers:
ifeq ($(PLAT),WINDOWS)
	make -C launcher BIN_PATH='.\\\\lib\\\\pf.exe' SCRIPT_PATH="./scripts/rts/main.py" BIN="../demo.exe" launcher
	make -C launcher BIN_PATH='.\\\\lib\\\\pf.exe' SCRIPT_PATH="./scripts/editor/main.py" BIN="../editor.exe" launcher
else
	make -C launcher BIN_PATH=$(BIN) SCRIPT_PATH="./scripts/rts/main.py" BIN="../demo" launcher
	make -C launcher BIN_PATH=$(BIN) SCRIPT_PATH="./scripts/editor/main.py" BIN="../editor" launcher
endif

