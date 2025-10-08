#pragma once

/*
 * File: model_iec.h
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Declarations for building the dynamic IEC 61850 model and running the server.
 */

#include "iec61850_server.h"
#include "iec61850_model.h"
#include "mapping.h"
#include <pthread.h>

typedef struct {
    MapRow* row;
    DataAttribute* attribute;
    bool disabled;
    uint32_t consecutive_failures;
} MapBinding;

struct ModbusBridge;

typedef struct ServerCtx {
    IedModel* model;
    IedServer server;
    struct {
        char name[64];
        LogicalDevice* ld;
    } ld_cache[64];
    size_t ld_count;
    MapTable mapping;
    char mapping_source[256];
    bool mapping_loaded;
    MapBinding* map_bindings;
    size_t map_binding_count;
    struct {
        char serial_path[128];
        int baudrate;
        int data_bits;
        int stop_bits;
        char parity;
        bool enabled;
    } modbus_cfg;
    struct ModbusBridge* modbus_bridge;
} ServerCtx;

int build_model_from_icd(ServerCtx* ctx);
int start_server(ServerCtx* ctx, int tcp_port);
int resolve_mapping_bindings(ServerCtx* ctx);
void dump_model(IedModel* model); // optional debug helper
