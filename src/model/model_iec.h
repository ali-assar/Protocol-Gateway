#pragma once

/*
 * File: model_iec.h
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Declarations for building the dynamic IEC 61850 model and running the server.
 */

#include "iec61850_server.h"
#include "iec61850_model.h"
#include "config/mapping.h"
#include "bridges/iec60870/iec60870_bridge.h"
#include <pthread.h>

typedef struct MapBinding {
    MapRow* row;
    DataAttribute* attribute;
    bool disabled;
    uint32_t consecutive_failures;
    struct MapBinding* dpc_master;
    uint8_t dpc_cached_value;
    bool dpc_cache_valid;
    bool pending_write;
    uint16_t pending_value;
    uint32_t pending_write_failures;
    bool pulse_active;
    uint16_t pulse_reset_value;
    uint64_t pulse_deadline_ms;
    bool write_handler_registered;
    DataObject* control_object;
    bool control_handler_registered;
} MapBinding;

struct ModbusBridge;
struct SpaBridge;

typedef enum {
    FIELD_BUS_NONE = 0,
    FIELD_BUS_MODBUS,
    FIELD_BUS_SPA,
} FieldBus;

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
        char tcp_host[256];
        int tcp_port;
        bool tcp_enabled;
        int baudrate;
        int data_bits;
        int stop_bits;
        char parity;
        unsigned poll_ms, timeout_ms, reconnect_ms, interframe_us, pulse_ms, max_failures;
        unsigned log_frames;
        bool enabled;
    } modbus_cfg;
    struct ModbusBridge* modbus_bridge;

    FieldBus fieldbus;
    struct {
        char serial_path[128];
        int baudrate;
        int data_bits;
        int stop_bits;
        char parity;
        unsigned poll_ms, timeout_ms, interframe_us, pulse_ms, max_failures;
        unsigned log_frames;
        bool enabled;
    } spa_cfg;
    struct SpaBridge* spa_bridge;

    char mms_bind[64];
    int mms_max_clients;
    int mms_brcb_buffer_bytes;
    int mms_urcb_buffer_bytes;

    /** Ethernet interface name for L2 GOOSE TX (e.g. "eth0"). Empty = do not configure GOOSE wire I/O. */
    char goose_iface[64];
    /** If true and goose_iface set, call IedServer_enableGoosePublishing so GoEna=true without MMS client */
    bool goose_auto_enable;
    /** If false, skip GSEControlBlock_create (MMS/Modbus only; use --no-goose-model on small targets). */
    bool goose_model_enable;
} ServerCtx;

int build_model_from_icd(ServerCtx* ctx);
int start_server(ServerCtx* ctx, int tcp_port, const Iec60870Options* iec60870_options);
int resolve_mapping_bindings(ServerCtx* ctx);
DataAttribute* serverctx_resolve_attribute(ServerCtx* ctx, const char* path);
void dump_model(IedModel* model); // optional debug helper

void fieldbus_binding_apply_uint16(ServerCtx* ctx, MapBinding* binding, uint16_t rawValue);
void fieldbus_binding_apply_ascii_value(ServerCtx* ctx, MapBinding* binding, const char* text);
