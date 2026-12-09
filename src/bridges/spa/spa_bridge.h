#pragma once

#include <stdbool.h>
#include <stdint.h>

struct ServerCtx;
struct SpaBridge;

int spa_bridge_init(struct ServerCtx* ctx);
void spa_bridge_shutdown(struct ServerCtx* ctx);
void spa_install_control_handlers(struct ServerCtx* ctx);
void spa_bridge_apply_control_models(struct SpaBridge* bridge);
bool spa_bridge_command(struct ServerCtx* ctx, const char* control_path, int32_t value);
