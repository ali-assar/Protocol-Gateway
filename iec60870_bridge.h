#pragma once

#include <stdbool.h>
#include <stddef.h>
#include "mapping.h"

struct ServerCtx;
typedef struct Iec60870Bridge Iec60870Bridge;

typedef struct {
    const char* point_map;
    const char* address_map;
    const char* bind_address;
    int port104;
    const char* serial101;
    int baud101;
    int data_bits101;
    int stop_bits101;
    char parity101;
    int link_address101;
    bool balanced101;
} Iec60870Options;

bool iec60870_load_fieldbus_map(const char* path, MapTable* table,
                                 char* error, size_t error_size);
Iec60870Bridge* iec60870_bridge_create(struct ServerCtx* ctx,
                                        const Iec60870Options* options);
bool iec60870_bridge_start(Iec60870Bridge* bridge);
void iec60870_bridge_poll(Iec60870Bridge* bridge);
void iec60870_bridge_destroy(Iec60870Bridge* bridge);
