.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -std=c11
EXTRA_CFLAGS ?=
EXTRA_LDFLAGS ?=

# Project root for relative paths. Use `make` / `make -C /path/to/dyn-io-server` (paths with
# spaces are OK). Do not use `lastword $(MAKEFILE_LIST)` for paths — it breaks on spaces in dir names.
PROJECT_DIR := $(CURDIR)

CC_NATIVE ?= gcc


# libiec61850 install prefix (expects include/ + lib/ with host .so/.a for `make native`).
# Override: make IECSDK=/your/prefix
IECSDK ?= $(HOME)/libiec61850-sdk
ifeq ($(wildcard $(IECSDK)/include/iec61850_server.h),)
  IECSDK_TRY := /usr/local
  ifneq ($(wildcard $(IECSDK_TRY)/include/iec61850_server.h),)
    IECSDK := $(IECSDK_TRY)
  else
    IECSDK_TRY := $(PROJECT_DIR)/third_party/libiec61850/build/install
    ifneq ($(wildcard $(IECSDK_TRY)/include/iec61850_server.h),)
      IECSDK := $(IECSDK_TRY)
    endif
  endif
endif

IEC61850_INC_SRC := $(PROJECT_DIR)/third_party/libiec61850/src/iec61850/inc


# Quote paths so gcc sees one argument when CURDIR or IECSDK contains spaces.
INCLUDES := -I"$(IECSDK)/include"
LIB60870_ROOT := $(PROJECT_DIR)/third_party/lib60870-C
LIB60870_HOST_ARCHIVE := $(PROJECT_DIR)/build/lib60870-host/src/liblib60870.a
LIB60870_SOURCES := $(shell find "$(LIB60870_ROOT)/src" "$(LIB60870_ROOT)/config" -type f \( -name '*.c' -o -name '*.h' \))
LIB60870_INCLUDES := -I"$(LIB60870_ROOT)/config" -I"$(LIB60870_ROOT)/src/inc/api" -I"$(LIB60870_ROOT)/src/hal/inc" -I"$(LIB60870_ROOT)/src/common/inc"
INCLUDES += $(LIB60870_INCLUDES)
ifeq ($(wildcard $(IECSDK)/include/iec61850_server.h),)
  INCLUDES += -I"$(IEC61850_INC_SRC)"
endif

LIBS := -L"$(IECSDK)/lib"
ifeq ($(wildcard $(IECSDK)/lib/libiec61850.so),)
  ifeq ($(wildcard $(IECSDK)/lib/libiec61850.a),)
    LIBS += -L/usr/local/lib -L/usr/lib/x86_64-linux-gnu
  endif
endif
LIBS += -liec61850 "$(LIB60870_HOST_ARCHIVE)" -ljansson -lxml2 -lpthread -lz -lm

INCLUDES += -I/usr/include/libxml2

BIN          := iec61850_csv_server

SRC := main.c mapping.c model_iec.c icd_parser.c modbus_bridge.c spa_protocol.c spa_bridge.c iec60870_bridge.c

OUT_DIR   ?= build
OBJ       := $(patsubst %.c,$(OUT_DIR)/%.o,$(SRC))
SRC_NOXML := $(filter-out icd_parser.c,$(SRC))
OBJ_NOXML := $(patsubst %.c,$(OUT_DIR)/%.o,$(SRC_NOXML))

.PHONY: all native libiec61850-host help clean objs objs-noxml

$(LIB60870_HOST_ARCHIVE): $(LIB60870_SOURCES) $(LIB60870_ROOT)/CMakeLists.txt
	cmake --fresh -S "$(LIB60870_ROOT)" -B "$(PROJECT_DIR)/build/lib60870-host" \
		-DBUILD_EXAMPLES=OFF -DBUILD_TESTS=OFF -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE -DCMAKE_BUILD_TYPE=Release
	cmake --build "$(PROJECT_DIR)/build/lib60870-host" --target lib60870 --parallel


all: native

native: $(BIN)

help:
	@echo "dyn-io-server — libiec61850 IECSDK=$(IECSDK)"
	@echo ""
	@echo "  make / make native     Host build with $(CC_NATIVE) (Ubuntu x86_64 test binary: $(BIN))"
	@echo "                         Link: -L \$${IECSDK}/lib; if empty, also /usr/local/lib + x86_64-linux-gnu."
	@echo ""
	@echo ""
	@echo "  make IECSDK=/prefix    Force libiec61850 install prefix."
	@echo "  make CC_NATIVE=clang   Use another host compiler."
	@echo "  Usage and point-map format: docs/IEC60870.md"
	@echo ""
	@echo "  Link error -liec61850 on Ubuntu? Build & install host library first:"
	@echo '    make libiec61850-host    # installs libiec61850 into ~/libiec61850-sdk'
	@echo "    make"

# Build bundled libiec61850 for the **host** (x86_64) and install so -liec61850 resolves.
LIBIEC61850_ROOT := $(PROJECT_DIR)/third_party/libiec61850
LIBIEC61850_BUILD_HOST := $(LIBIEC61850_ROOT)/build-host
IECSDK_INSTALL_HOST ?= $(HOME)/libiec61850-sdk

libiec61850-host:
	@test -d "$(LIBIEC61850_ROOT)" || { echo "Missing $(LIBIEC61850_ROOT)"; exit 1; }
	cmake --fresh -S "$(LIBIEC61850_ROOT)" -B "$(LIBIEC61850_BUILD_HOST)" \
		-DCMAKE_INSTALL_PREFIX="$(IECSDK_INSTALL_HOST)" \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_EXAMPLES=OFF
	cmake --build "$(LIBIEC61850_BUILD_HOST)" --parallel
	cmake --install "$(LIBIEC61850_BUILD_HOST)"
	@echo ""
	@echo "Installed libiec61850 to $(IECSDK_INSTALL_HOST). Run: make"

HEADERS := $(wildcard *.h)

$(BIN): $(SRC) $(HEADERS) $(LIB60870_HOST_ARCHIVE)
	$(CC_NATIVE) $(CFLAGS) $(EXTRA_CFLAGS) $(INCLUDES) $(SRC) -o $@ $(LIBS) $(EXTRA_LDFLAGS)





objs: $(OBJ)

objs-noxml: $(OBJ_NOXML)

$(OUT_DIR)/%.o: %.c $(HEADERS) | $(OUT_DIR)
	$(CC_NATIVE) $(CFLAGS) $(EXTRA_CFLAGS) $(INCLUDES) -c $< -o $@

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

clean:
	rm -f $(BIN)
	rm -rf $(OUT_DIR)
