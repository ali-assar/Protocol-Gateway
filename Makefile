.DEFAULT_GOAL := all
.DELETE_ON_ERROR:

CC_NATIVE ?= gcc
CFLAGS ?= -O2 -Wall -std=c11
EXTRA_CFLAGS ?=
EXTRA_LDFLAGS ?=

BUILD := $(CURDIR)/build
OUT_DIR ?= build
PYTHON ?= python3
BIN := iec61850_csv_server
SRC := main.c mapping.c model_iec.c icd_parser.c modbus_bridge.c spa_protocol.c \
       spa_bridge.c iec60870_bridge.c
HEADERS := $(wildcard *.h)
OBJ := $(SRC:%.c=$(OUT_DIR)/%.o)
CHECKS := tests/test_point_map_profiles.py tests/test_iec104_profile.py \
          tests/verify_iec60870_type_ids.py tests/test_modbus_tcp.py \
          tests/test_modbus_tcp_command.py

IEC61850_SOURCE := third_party/libiec61850
IEC61850_BUILD := $(BUILD)/libiec61850-host
IECSDK_INSTALL_HOST ?= $(BUILD)/iec61850-sdk
IECSDK ?= $(IECSDK_INSTALL_HOST)

IEC60870_SUBMODULE := third_party/lib60870
IEC60870_PATCH := third_party/patches/lib60870-gateway.patch
IEC60870_WORK := $(BUILD)/lib60870-source
IEC60870_SOURCE := $(IEC60870_WORK)/lib60870-C
IEC60870_STAMP := $(IEC60870_WORK)/.prepared
IEC60870_HOST := $(BUILD)/lib60870-host/src/liblib60870.a
IEC60870_FLAGS := -DBUILD_EXAMPLES=OFF -DBUILD_TESTS=OFF \
                 -DCMAKE_DISABLE_FIND_PACKAGE_OpenSSL=TRUE -DCMAKE_BUILD_TYPE=Release

TARGET_CPPFLAGS = $(if $(TARGET_INC),-I"$(TARGET_INC)" -I"$(TARGET_INC)/libxml2")
TARGET_LDFLAGS = $(if $(TARGET_LIB),-L"$(TARGET_LIB)")

iec61850_includes = -I"$(1)/include" -I"$(1)/include/libiec61850"
IEC60870_INCLUDES := -I"$(IEC60870_SOURCE)/config" -I"$(IEC60870_SOURCE)/src/inc/api" \
                     -I"$(IEC60870_SOURCE)/src/hal/inc" -I"$(IEC60870_SOURCE)/src/common/inc"
NATIVE_INCLUDES = $(call iec61850_includes,$(IECSDK)) $(IEC60870_INCLUDES) $(shell pkg-config --cflags libxml-2.0)
COMMON_LIBS := -ljansson -lxml2 -pthread -lz -lm

# Default to the pinned static library. External SDKs can provide their own link flags.
ifeq ($(IECSDK),$(IECSDK_INSTALL_HOST))
HOST_SDK := $(IECSDK_INSTALL_HOST)/lib/libiec61850.a
IEC61850_HOST_LIBS ?= "$(HOST_SDK)" "$(IECSDK_INSTALL_HOST)/lib/libhal.a"
else
IEC61850_HOST_LIBS ?= -L"$(IECSDK)/lib" -liec61850
endif

.PHONY: all native libiec61850-host help clean objs objs-noxml check FORCE

all: native
native: $(BIN)

check: $(BIN)
	@set -e; for test in $(CHECKS); do $(PYTHON) "$$test"; done

libiec61850-host: $(IECSDK_INSTALL_HOST)/lib/libiec61850.a

# Track the checked-out revision independently of submodule directory mtimes.
# Apply the gateway patch to a generated copy so the submodule stays clean.
$(IEC60870_STAMP): FORCE $(IEC60870_PATCH) Makefile
	@test -f "$(IEC60870_SUBMODULE)/lib60870-C/CMakeLists.txt" || { echo 'Run git submodule update --init --recursive'; exit 1; }
	@set -eu; \
		key="v2:$$(git -C "$(IEC60870_SUBMODULE)" rev-parse HEAD):$$(git hash-object "$(IEC60870_PATCH)")"; \
		if test -f "$@" && test "$$(cat "$@")" = "$$key"; then exit 0; fi; \
		tmp="$(IEC60870_WORK).tmp"; \
		rm -rf "$$tmp"; mkdir -p "$$tmp"; \
		git -C "$(IEC60870_SUBMODULE)" archive -o "$$tmp/upstream.tar" HEAD lib60870-C; \
		tar -xf "$$tmp/upstream.tar" -C "$$tmp"; rm "$$tmp/upstream.tar"; \
		GIT_CEILING_DIRECTORIES="$(BUILD)" git -C "$$tmp" apply --whitespace=nowarn "$(CURDIR)/$(IEC60870_PATCH)"; \
		echo "$$key" > "$$tmp/.prepared"; \
		rm -rf "$(IEC60870_WORK)"; mv "$$tmp" "$(IEC60870_WORK)"

$(IEC60870_HOST): $(IEC60870_STAMP) Makefile
	cmake --fresh -S "$(IEC60870_SOURCE)" -B "$(BUILD)/lib60870-host" \
		-DCMAKE_C_COMPILER="$(CC_NATIVE)" $(IEC60870_FLAGS)
	+cmake --build "$(BUILD)/lib60870-host" --target lib60870


$(IECSDK_INSTALL_HOST)/lib/libiec61850.a: $(wildcard $(IEC61850_SOURCE)/CMakeLists.txt) Makefile
	@test -f "$(IEC61850_SOURCE)/CMakeLists.txt" || { echo 'Run git submodule update --init --recursive'; exit 1; }
	cmake --fresh -S "$(IEC61850_SOURCE)" -B "$(IEC61850_BUILD)" \
		-DCMAKE_C_COMPILER="$(CC_NATIVE)" -DCMAKE_INSTALL_PREFIX="$(IECSDK_INSTALL_HOST)" \
		-DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release -DBUILD_EXAMPLES=OFF
	+cmake --build "$(IEC61850_BUILD)"
	cmake --install "$(IEC61850_BUILD)"

$(BIN): $(SRC) $(HEADERS) $(HOST_SDK) $(IEC60870_HOST) Makefile
	$(CC_NATIVE) $(CFLAGS) $(EXTRA_CFLAGS) $(NATIVE_INCLUDES) $(SRC) -o "$@" \
		$(IEC61850_HOST_LIBS) "$(IEC60870_HOST)" $(COMMON_LIBS) $(EXTRA_LDFLAGS)





objs: $(OBJ)
objs-noxml: $(filter-out $(OUT_DIR)/icd_parser.o,$(OBJ))

$(OUT_DIR)/%.o: %.c $(HEADERS) $(HOST_SDK) $(IEC60870_STAMP) Makefile
	@mkdir -p "$(@D)"
	$(CC_NATIVE) $(CFLAGS) $(EXTRA_CFLAGS) $(NATIVE_INCLUDES) -c "$<" -o "$@"

clean:
	rm -f "$(BIN)"
	rm -rf "$(BUILD)"

help:
	@echo 'make check             Build and run the local gateway integration checks'
	@echo 'make native            Build the Linux host gateway and pinned dependencies'
	@echo 'make libiec61850-host  Build the host SDK in build/iec61850-sdk'
	@echo 'make clean             Remove the default build directory and binaries'
	@echo 'See docs/BUILD_AND_RUN.md for build and deployment settings.'
