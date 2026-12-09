#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "config/mapping.h"

struct ServerCtx;
typedef struct Iec60870Bridge Iec60870Bridge;

typedef struct {
    const char* point_map;
    const char* address_map;
    const char* mms_sources;
    bool enable_mms_controls;
    const char* bind_address;
    int port104;
    const char* serial101;
    int baud101;
    int data_bits101;
    int stop_bits101;
    char parity101;
    int link_address101;
    bool balanced101;
    int cot_len101, ca_len101, ioa_len101, oa101, max_asdu101;
    int cot_len104, ca_len104, ioa_len104, oa104, max_asdu104;
    int link_address_len101, ack_timeout_ms101, repeat_timeout_ms101;
    bool single_char_ack101;
    int k104, w104, t0_104, t1_104, t2_104, t3_104;
    int max_connections104;
    int link_state_timeout_ms101, class1_queue101, class2_queue101;
    int high_queue104, low_queue104, redundancy_mode104;
    int command_timeout_ms, scan_interval_ms;
} Iec60870Options;

bool iec60870_load_fieldbus_map(const char* path, MapTable* table,
                                 char* error, size_t error_size);
Iec60870Bridge* iec60870_bridge_create(struct ServerCtx* ctx,
                                        const Iec60870Options* options);
bool iec60870_bridge_start(Iec60870Bridge* bridge);
void iec60870_bridge_poll(Iec60870Bridge* bridge);
void iec60870_bridge_destroy(Iec60870Bridge* bridge);
