#pragma once

#include <stdbool.h>

struct ServerCtx;
struct ModbusBridge;

int modbus_bridge_init(struct ServerCtx* ctx);
void modbus_bridge_shutdown(struct ServerCtx* ctx);
void modbus_bridge_apply_control_models(struct ModbusBridge* bridge);
void modbus_install_control_handlers(struct ServerCtx* ctx);
