#pragma once

#include <stdbool.h>

struct ServerCtx;
struct SpaBridge;

int spa_bridge_init(struct ServerCtx* ctx);
void spa_bridge_shutdown(struct ServerCtx* ctx);
void spa_install_control_handlers(struct ServerCtx* ctx);
void spa_bridge_apply_control_models(struct SpaBridge* bridge);
