#pragma once

#include <stdbool.h>

struct ServerCtx;

int modbus_bridge_init(struct ServerCtx* ctx);
void modbus_bridge_shutdown(struct ServerCtx* ctx);
