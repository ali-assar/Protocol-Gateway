CC      ?= gcc
CFLAGS  := -O2 -Wall -std=c11
EXTRA_CFLAGS ?=
IECSDK  ?= $(HOME)/libiec61850-sdk


INCLUDES := -I$(IECSDK)/include
LIBS     := -L$(IECSDK)/lib -liec61850 -ljansson -lxml2 -lpthread -lz
EXTRA_LDFLAGS ?=

INCLUDES += -I/usr/include/libxml2
BIN      := iec61850_csv_server

SRC      := main.c mapping.c model_iec.c icd_parser.c modbus_bridge.c

OUT_DIR  ?= build
OBJ      := $(patsubst %.c,$(OUT_DIR)/%.o,$(SRC))
SRC_NOXML := $(filter-out icd_parser.c,$(SRC))
OBJ_NOXML := $(patsubst %.c,$(OUT_DIR)/%.o,$(SRC_NOXML))

all: $(BIN)


.PHONY: objs
objs: $(OBJ)

.PHONY: objs-noxml
objs-noxml: $(OBJ_NOXML)

$(OUT_DIR)/%.o: %.c | $(OUT_DIR)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) $(INCLUDES) -c $< -o $@

$(OUT_DIR):
	mkdir -p $(OUT_DIR)
$(BIN): $(SRC)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) $(INCLUDES) $(SRC) -o $@ $(LIBS) $(EXTRA_LDFLAGS)

clean:
	rm -f $(BIN)
	rm -rf $(OUT_DIR)
