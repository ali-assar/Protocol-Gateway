#define _DEFAULT_SOURCE

#include "modbus_bridge.h"
#include "model/model_iec.h"

#include "iec61850_common.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <sys/time.h>
#include <unistd.h>

#include "mms_value.h"

typedef struct ModbusBridge {
    ServerCtx* ctx;
   int fd;
    uint16_t transaction_id;
    uint64_t next_connect_ms;
    pthread_t thread;
    bool thread_running;
    bool stop_requested;
    unsigned poll_interval_ms;
    pthread_mutex_t pending_mutex;
} ModbusBridge;

/* Forward declarations for helpers used throughout this file */
static unsigned modbus_interframe_delay_us(const ModbusBridge* bridge);
static unsigned modbus_tx_time_us(const ServerCtx* ctx, size_t nbytes);
static uint64_t modbus_now_ms(void);
static bool modbus_control_object_uses_dpc(const ServerCtx* ctx, DataObject* control_object);
static bool modbus_dpc_command_is_on(int32_t rawValue);
static bool modbus_resolve_pending_value(const MapBinding* binding, int32_t rawValue, uint16_t* out_value);
static void modbus_schedule_pulse_reset_if_due(ModbusBridge* bridge, MapBinding* binding, uint64_t now_ms);
static unsigned modbus_next_wakeup_us(ModbusBridge* bridge, unsigned default_sleep_us);

#ifndef CTRL_LOG_ENABLED
#define CTRL_LOG_ENABLED 0
#endif
#define CTRL_LOG(...) do { if (CTRL_LOG_ENABLED) fprintf(stderr, __VA_ARGS__); } while (0)

/* Frame logging: 0=off, 1=RX, 2=RX+TX. */
static void modbus_log_frame(const char* dir, const uint8_t* buf, size_t len)
{
    if (!buf || !dir) return;
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(stderr, "[%s %ld.%03ld]", dir, (long)tv.tv_sec, (long)(tv.tv_usec/1000));
    for (size_t i = 0; i < len; ++i) fprintf(stderr, " %02X", buf[i]);
    fputc('\n', stderr);
}
#define LOG_TX(buf,len) do { if (bridge->ctx->modbus_cfg.log_frames >= 2) modbus_log_frame("TX", (buf), (len)); } while (0)

static bool write_all(int fd, const uint8_t* buf, size_t len, int timeout_ms);
static bool read_exact(int fd, uint8_t* buf, size_t len, int timeout_ms);
static bool modbus_tcp_exchange(ModbusBridge* bridge, uint8_t unit,
                                const uint8_t* request, size_t request_len,
                                uint8_t* response, size_t response_capacity,
                                size_t* response_len);

static DataObject* modbus_ensure_control_object(MapBinding* binding);
static void modbus_debug_reference(ModelNode* node, char* buf, size_t len);

typedef struct ModbusReadGroup {
    size_t first_index;
    size_t end_index;
    MbType mb_type;
    uint8_t unit;
    uint16_t start_addr;
    uint16_t quantity;
} ModbusReadGroup;

static uint16_t modbus_crc16(const uint8_t* data, size_t length)
{
    uint16_t crc = 0xFFFF;
    for (size_t pos = 0; pos < length; pos++) {
        crc ^= (uint16_t)data[pos];
        for (int i = 0; i < 8; i++) {
            if (crc & 0x0001)
                crc = (crc >> 1) ^ 0xA001;
            else
                crc >>= 1;
        }
    }
    return crc;
}

static uint64_t modbus_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000u) + (uint64_t)(ts.tv_nsec / 1000000u);
}

static bool modbus_control_object_uses_dpc(const ServerCtx* ctx, DataObject* control_object)
{
    if (!ctx || !control_object || !ctx->map_bindings)
        return false;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row)
            continue;
        if (binding->row->backend != MAP_BACKEND_MODBUS)
            continue;
        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;
        if (binding->row->cdc != CDC_DPC)
            continue;
        if (modbus_ensure_control_object(binding) == control_object)
            return true;
    }

    return false;
}

static bool modbus_dpc_command_is_on(int32_t rawValue)
{
    switch (rawValue) {
        case DBPOS_ON:
            return true;
        case DBPOS_OFF:
            return false;
        default:
            return (rawValue != 0);
    }
}

static bool modbus_resolve_pending_value(const MapBinding* binding, int32_t rawValue, uint16_t* out_value)
{
    if (!binding || !binding->row || !out_value)
        return false;

    switch (binding->row->mb_type) {
        case MB_COIL:
            if (binding->row->cdc == CDC_DPC && binding->row->bit_index >= 0) {
                bool command_on = modbus_dpc_command_is_on(rawValue);

                if (binding->row->bit_index == 0)
                    *out_value = command_on ? 1u : 0u;
                else if (binding->row->bit_index == 1)
                    *out_value = command_on ? 0u : 1u;
                else
                    *out_value = 0u;
            } else if (binding->row->cdc == CDC_SPC) {
                *out_value = (rawValue != 0) ? 1u : 0u;
            } else if (binding->row->cdc == CDC_DPC) {
                *out_value = modbus_dpc_command_is_on(rawValue) ? 1u : 0u;
            } else if (binding->row->bit_index >= 0) {
                *out_value = (uint16_t)((rawValue >> binding->row->bit_index) & 0x1);
            } else {
                *out_value = (rawValue != 0) ? 1u : 0u;
            }
            return true;
        case MB_HREG:
            *out_value = (uint16_t)rawValue;
            return true;
        default:
            return false;
    }
}

static void modbus_schedule_pulse_reset_if_due(ModbusBridge* bridge, MapBinding* binding, uint64_t now_ms)
{
    if (!bridge || !binding)
        return;

    pthread_mutex_lock(&bridge->pending_mutex);
    if (binding->pulse_active &&
        now_ms >= binding->pulse_deadline_ms &&
        !binding->pending_write) {
        binding->pending_value = binding->pulse_reset_value;
        binding->pending_write = true;
        binding->pulse_active = false;
        binding->pulse_deadline_ms = 0;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
}

static unsigned modbus_next_wakeup_us(ModbusBridge* bridge, unsigned default_sleep_us)
{
    if (!bridge || !bridge->ctx || !bridge->ctx->map_bindings)
        return default_sleep_us;

    uint64_t now_ms = modbus_now_ms();
    uint64_t best_wait_us = default_sleep_us;

    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < bridge->ctx->map_binding_count; ++i) {
        const MapBinding* binding = &bridge->ctx->map_bindings[i];
        if (!binding->pulse_active)
            continue;

        if (binding->pulse_deadline_ms <= now_ms) {
            best_wait_us = 0;
            break;
        }

        uint64_t wait_us = (binding->pulse_deadline_ms - now_ms) * 1000u;
        if (wait_us < best_wait_us)
            best_wait_us = wait_us;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);

    return (unsigned)best_wait_us;
}

static uint8_t modbus_read_function_for_type(MbType mb_type)
{
    switch (mb_type) {
        case MB_COIL: return 0x01;
        case MB_DI: return 0x02;
        case MB_IREG: return 0x04;
        case MB_HREG: return 0x03;
        default: return 0x03;
    }
}

static uint16_t modbus_max_read_quantity(MbType mb_type)
{
    switch (mb_type) {
        case MB_COIL:
        case MB_DI:
            return 2000;
        case MB_IREG:
        case MB_HREG:
            return 125;
        default:
            return 1;
    }
}

static uint16_t modbus_row_zero_based_address(const MapRow* row)
{
    if (!row)
        return 0;

    return (row->mb_addr > 0) ? (uint16_t)(row->mb_addr - 1) : row->mb_addr;
}

static bool modbus_build_read_group(ServerCtx* ctx, size_t start_index, ModbusReadGroup* out_group)
{
    if (!ctx || !ctx->map_bindings || !out_group || start_index >= ctx->map_binding_count)
        return false;

    MapBinding* first = &ctx->map_bindings[start_index];
    if (!first->row || !first->attribute || first->disabled)
        return false;

    const MapRow* first_row = first->row;
    if (first_row->backend != MAP_BACKEND_MODBUS)
        return false;

    uint8_t unit = (first_row->mb_unit == 0) ? 1 : first_row->mb_unit;
    uint16_t max_quantity = modbus_max_read_quantity(first_row->mb_type);
    uint16_t start_addr = modbus_row_zero_based_address(first_row);
    uint16_t last_addr = start_addr;
    size_t end_index = start_index + 1;

    while (end_index < ctx->map_binding_count) {
        MapBinding* binding = &ctx->map_bindings[end_index];
        if (!binding->row || !binding->attribute || binding->disabled)
            break;

        const MapRow* row = binding->row;
        if (row->backend != MAP_BACKEND_MODBUS)
            break;
        uint8_t row_unit = (row->mb_unit == 0) ? 1 : row->mb_unit;
        if (row->mb_type != first_row->mb_type || row_unit != unit)
            break;

        uint16_t addr = modbus_row_zero_based_address(row);
        if (addr < start_addr || addr > (uint16_t)(last_addr + 1))
            break;

        uint16_t candidate_last = (addr > last_addr) ? addr : last_addr;
        uint32_t candidate_quantity = (uint32_t)candidate_last - start_addr + 1u;
        if (candidate_quantity > max_quantity)
            break;

        last_addr = candidate_last;
        end_index++;
    }

    out_group->first_index = start_index;
    out_group->end_index = end_index;
    out_group->mb_type = first_row->mb_type;
    out_group->unit = unit;
    out_group->start_addr = start_addr;
    out_group->quantity = (uint16_t)(last_addr - start_addr + 1u);
    return true;
}

/* Approximate time (in microseconds) to transmit N bytes on UART
 * using current serial parameters (start + data + parity + stop bits).
 * Used instead of tcdrain to avoid holding RS485 DIR high for too long. */
static unsigned modbus_tx_time_us(const ServerCtx* ctx, size_t nbytes)
{
    if (!ctx || ctx->modbus_cfg.baudrate <= 0)
        return 1000; /* fallback ~1ms */

    int data_bits = (ctx->modbus_cfg.data_bits >= 7 && ctx->modbus_cfg.data_bits <= 8)
                        ? ctx->modbus_cfg.data_bits : 8;
    int stop_bits = (ctx->modbus_cfg.stop_bits == 2) ? 2 : 1;
    int parity_bits = (ctx->modbus_cfg.parity == 'E' || ctx->modbus_cfg.parity == 'e' ||
                       ctx->modbus_cfg.parity == 'O' || ctx->modbus_cfg.parity == 'o') ? 1 : 0;

    int bits_per_char = 1 /* start */ + data_bits + parity_bits + stop_bits;
    if (bits_per_char < 9) bits_per_char = 9; /* sane min */
    unsigned long total_bits = (unsigned long)bits_per_char * (unsigned long)nbytes;
    unsigned long base_us = (unsigned long)((1000000.0 * (double)total_bits) / (double)ctx->modbus_cfg.baudrate + 0.5);

    /* Add a conservative safety margin to account for kernel buffering/timers */
    unsigned margin_us = 300; /* tweak if needed */
    return (unsigned)(base_us + margin_us);
}

/* Compute Modbus RTU T3.5 in microseconds based on baudrate.
 * For baudrates > 19200 use fixed ~1.75ms, otherwise 3.5 character times. */
static unsigned calc_t35_us_for_baud(int baud)
{
    if (baud <= 0)
        baud = 9600;
    if (baud > 19200)
        return 1750; /* us */
    /* 11 bits per character (1 start + 8 data + parity? + 1 stop).
     * Use 11 as a good approximation. */
    double char_us = (11.0 * 1000000.0) / (double)baud;
    unsigned t35 = (unsigned)(3.5 * char_us + 0.5);
    return t35;
}

static unsigned modbus_interframe_delay_us(const ModbusBridge* bridge)
{
    int baud = (bridge && bridge->ctx) ? bridge->ctx->modbus_cfg.baudrate : 9600;
    unsigned t35 = calc_t35_us_for_baud(baud);
    return bridge && bridge->ctx && bridge->ctx->modbus_cfg.interframe_us > t35 ?
           bridge->ctx->modbus_cfg.interframe_us : t35;
}

static void modbus_debug_reference(ModelNode* node, char* buf, size_t len)
{
    if (!buf || len == 0)
        return;
    if (node)
        ModelNode_getObjectReference(node, buf);
    else
        snprintf(buf, len, "(null)");
}

static DataObject* modbus_ensure_control_object(MapBinding* binding)
{
    if (!binding)
        return NULL;

    ModelNode* node = binding->control_object
        ? (ModelNode*)binding->control_object
        : (ModelNode*)binding->attribute;

    while (node && ModelNode_getType(node) != DataObjectModelType)
        node = ModelNode_getParent(node);

    if (!node || ModelNode_getType(node) != DataObjectModelType)
        return NULL;

    if (!binding->control_object)
        binding->control_object = (DataObject*)node;

    return (DataObject*)node;
}

static DataObject* modbus_resolve_control_node(ModelNode* node)
{
    while (node && ModelNode_getType(node) != DataObjectModelType)
        node = ModelNode_getParent(node);
    if (!node || ModelNode_getType(node) != DataObjectModelType)
        return NULL;
    return (DataObject*)node;
}

static DataAttribute* modbus_get_ctl_model_attribute(MapBinding* binding)
{
    DataObject* control_do = modbus_ensure_control_object(binding);
    if (!control_do)
        return NULL;

    ModelNode* ctl_model_node = ModelNode_getChild((ModelNode*)control_do, "ctlModel");
    if (!ctl_model_node) {
        ModelNode* cf_node = ModelNode_getChild((ModelNode*)control_do, "CF");
        if (cf_node)
            ctl_model_node = ModelNode_getChild(cf_node, "ctlModel");
    }

    if (!ctl_model_node || ModelNode_getType(ctl_model_node) != DataAttributeModelType)
        return NULL;

    return (DataAttribute*)ctl_model_node;
}

static bool modbus_schedule_pending_write(ModbusBridge* bridge,
                                          ServerCtx* ctx,
                                          DataAttribute* target_attr,
                                          DataObject* target_object,
                                          int32_t rawValue)
{
    if (!bridge || !ctx || !ctx->map_bindings)
        return false;

    bool scheduled = false;
    uint64_t pulse_deadline_ms = modbus_now_ms() + bridge->ctx->modbus_cfg.pulse_ms;

    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;
        if (binding->row->backend != MAP_BACKEND_MODBUS)
            continue;

        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        if (target_attr && binding->attribute != target_attr)
            continue;

        DataObject* binding_control = modbus_ensure_control_object(binding);
        if (target_object && binding_control != target_object)
            continue;

        uint16_t pendingVal = 0;
        if (!modbus_resolve_pending_value(binding, rawValue, &pendingVal))
            continue;

        binding->pending_value = pendingVal;
        binding->pending_write = true;
        if (binding->row->mb_type == MB_COIL &&
            (binding->row->cdc == CDC_SPC || binding->row->cdc == CDC_DPC)) {
            binding->pulse_active = true;
            binding->pulse_reset_value = 0;
            binding->pulse_deadline_ms = pulse_deadline_ms;
        } else {
            binding->pulse_active = false;
            binding->pulse_reset_value = 0;
            binding->pulse_deadline_ms = 0;
        }
        scheduled = true;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);

    return scheduled;
}

bool modbus_bridge_command(ServerCtx* ctx, const char* control_path, int32_t value)
{
    if (!ctx || !ctx->modbus_bridge || !control_path)
        return false;
    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (binding->row && binding->attribute &&
            strcmp(binding->row->iec_path, control_path) == 0 &&
            strcasecmp(binding->row->fc, "CO") == 0)
            return modbus_schedule_pending_write(ctx->modbus_bridge, ctx,
                                                  binding->attribute, NULL, value);
    }
    return false;
}

static void modbus_update_binding_value(ServerCtx* ctx, MapBinding* binding, uint16_t rawValue)
{
    fieldbus_binding_apply_uint16(ctx, binding, rawValue);
}

static bool modbus_write_coil(ModbusBridge* bridge, const MapBinding* binding, uint16_t value)
{
    if (!bridge || !binding || !binding->row ||
        (!bridge->ctx->modbus_cfg.tcp_enabled && bridge->fd < 0))
        return false;

    const MapRow* row = binding->row;
    uint8_t unit = (row->mb_unit == 0) ? 1 : row->mb_unit;
    uint16_t address = (row->mb_addr > 0) ? (uint16_t)(row->mb_addr - 1) : row->mb_addr;

    uint8_t adu[8];
    adu[0] = unit;
    adu[1] = 0x05;
    adu[2] = (uint8_t)(address >> 8);
    adu[3] = (uint8_t)(address & 0xFF);
    uint16_t coilWord = value ? 0xFF00u : 0x0000u;
    adu[4] = (uint8_t)(coilWord >> 8);
    adu[5] = (uint8_t)(coilWord & 0xFF);
    if (bridge->ctx->modbus_cfg.tcp_enabled) {
        uint8_t response[8];
        size_t response_len = 0;
        if (!modbus_tcp_exchange(bridge, unit, adu + 1, 5,
                                 response, sizeof(response), &response_len))
            return false;
        return response_len == 5 && memcmp(response, adu + 1, 5) == 0;
    }
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);
    LOG_TX(adu, sizeof(adu));
    if (!write_all(bridge->fd, adu, sizeof(adu), bridge->ctx->modbus_cfg.timeout_ms)) {
        return false;
    }
    /* Allow the queued bytes to leave the UART before the interframe delay. */
    usleep(modbus_tx_time_us(bridge->ctx, sizeof(adu)));
    usleep(modbus_interframe_delay_us(bridge));

    uint8_t resp[8];
    if (!read_exact(bridge->fd, resp, sizeof(resp), bridge->ctx->modbus_cfg.timeout_ms))
        return false;
    if (bridge->ctx->modbus_cfg.log_frames) modbus_log_frame("RX", resp, sizeof(resp));

    if (resp[0] != unit || resp[1] != 0x05)
        return false;

    uint16_t resp_crc = (uint16_t)resp[6] | ((uint16_t)resp[7] << 8);
    if (resp_crc != modbus_crc16(resp, 6))
        return false;

    uint16_t resp_addr = (uint16_t)((resp[2] << 8) | resp[3]);
    uint16_t resp_val = (uint16_t)((resp[4] << 8) | resp[5]);

    return (resp_addr == address && resp_val == coilWord);
}

static bool modbus_write_single_register(ModbusBridge* bridge, const MapBinding* binding, uint16_t value)
{
    if (!bridge || !binding || !binding->row ||
        (!bridge->ctx->modbus_cfg.tcp_enabled && bridge->fd < 0))
        return false;

    const MapRow* row = binding->row;
    uint8_t unit = (row->mb_unit == 0) ? 1 : row->mb_unit;
    uint16_t address = (row->mb_addr > 0) ? (uint16_t)(row->mb_addr - 1) : row->mb_addr;

    uint8_t adu[8];
    adu[0] = unit;
    adu[1] = 0x06;
    adu[2] = (uint8_t)(address >> 8);
    adu[3] = (uint8_t)(address & 0xFF);
    adu[4] = (uint8_t)(value >> 8);
    adu[5] = (uint8_t)(value & 0xFF);
    if (bridge->ctx->modbus_cfg.tcp_enabled) {
        uint8_t response[8];
        size_t response_len = 0;
        if (!modbus_tcp_exchange(bridge, unit, adu + 1, 5,
                                 response, sizeof(response), &response_len))
            return false;
        return response_len == 5 && memcmp(response, adu + 1, 5) == 0;
    }
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);
    LOG_TX(adu, sizeof(adu));
    if (!write_all(bridge->fd, adu, sizeof(adu), bridge->ctx->modbus_cfg.timeout_ms)) {
        return false;
    }
    /* Allow the queued bytes to leave the UART before the interframe delay. */
    usleep(modbus_tx_time_us(bridge->ctx, sizeof(adu)));
    usleep(modbus_interframe_delay_us(bridge));

    uint8_t resp[8];
    if (!read_exact(bridge->fd, resp, sizeof(resp), bridge->ctx->modbus_cfg.timeout_ms))
        return false;
    if (bridge->ctx->modbus_cfg.log_frames) modbus_log_frame("RX", resp, sizeof(resp));

    if (resp[0] != unit || resp[1] != 0x06)
        return false;

    uint16_t resp_crc = (uint16_t)resp[6] | ((uint16_t)resp[7] << 8);
    if (resp_crc != modbus_crc16(resp, 6))
        return false;

    uint16_t resp_addr = (uint16_t)((resp[2] << 8) | resp[3]);
    uint16_t resp_val = (uint16_t)((resp[4] << 8) | resp[5]);

    return (resp_addr == address && resp_val == value);
}

static void modbus_process_pending_writes(ModbusBridge* bridge)
{
    if (!bridge || !bridge->ctx || !bridge->ctx->map_bindings)
        return;

    ServerCtx* ctx = bridge->ctx;
    uint64_t now_ms = modbus_now_ms();

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_MODBUS)
            continue;

        modbus_schedule_pulse_reset_if_due(bridge, binding, now_ms);

        bool should_write = false;
        uint16_t pending_value = 0;

        pthread_mutex_lock(&bridge->pending_mutex);
        if (binding->pending_write) {
            pending_value = binding->pending_value;
            binding->pending_write = false;
            should_write = true;
        }
        pthread_mutex_unlock(&bridge->pending_mutex);

        if (!should_write)
            continue;

        bool success = true;

        switch (binding->row->mb_type) {
            case MB_COIL:
                success = modbus_write_coil(bridge, binding, pending_value);
                break;
            case MB_HREG:
                success = modbus_write_single_register(bridge, binding, pending_value);
                break;
            default:
                fprintf(stderr, "⚠️  Modbus: unsupported write mapping type %d for %s\n",
                        binding->row->mb_type, binding->row->iec_path);
                success = true;
                break;
        }

        if (!success) {
            pthread_mutex_lock(&bridge->pending_mutex);
            binding->pending_write = true;
            binding->pending_value = pending_value;
            binding->pending_write_failures++;
            pthread_mutex_unlock(&bridge->pending_mutex);

            if (binding->pending_write_failures == 1 ||
                binding->pending_write_failures == bridge->ctx->modbus_cfg.max_failures) {
                fprintf(stderr, "⚠️  Modbus: write failure for %s (count=%u)\n",
                        binding->row->iec_path, binding->pending_write_failures);
            }
        } else {
            pthread_mutex_lock(&bridge->pending_mutex);
            binding->pending_write_failures = 0;
            pthread_mutex_unlock(&bridge->pending_mutex);
            usleep(bridge->ctx->modbus_cfg.interframe_us);
        }
    }
}

/* write handler path برای کنترل‌ها نیاز نیست؛ کنترل‌ها از مسیر setControlHandler می‌آیند */

static CheckHandlerResult modbus_control_check_handler(ControlAction action, void* parameter,
                                                       MmsValue* ctlVal, bool test, bool interlockCheck)
{
    (void)action;
    (void)parameter;
    (void)ctlVal;
    (void)test;
    (void)interlockCheck;

    fprintf(stderr, "ℹ️  Modbus: control check handler invoked (select=%d)\n",
            ControlAction_isSelect(action) ? 1 : 0);
    return CONTROL_ACCEPTED;
}

static void modbus_control_select_state_handler(ControlAction action, void* parameter,
                                                bool isSelected, SelectStateChangedReason reason)
{
    (void)action;
    (void)parameter;
    (void)isSelected;
    (void)reason;
}

static ControlHandlerResult modbus_control_operate_handler(ControlAction action,
                                                           void* parameter,
                                                           MmsValue* ctlVal,
                                                           bool test)
{
    ServerCtx* ctx = (ServerCtx*)parameter;
    if (!ctx)
        return CONTROL_RESULT_FAILED;

    if (test)
        return CONTROL_RESULT_OK;

    if (ControlAction_isSelect(action))
        return CONTROL_RESULT_OK;

    ModelNode* control_node = (ModelNode*)ControlAction_getControlObject(action);
    DataObject* control_object = modbus_resolve_control_node(control_node);
    if (!control_object)
        return CONTROL_RESULT_FAILED;

    ModbusBridge* bridge = ctx->modbus_bridge;
    /* operate locally even if bridge is not active */

    int32_t rawValue;
    if (modbus_control_object_uses_dpc(ctx, control_object)) {
        if (MmsValue_getType(ctlVal) == MMS_BOOLEAN)
            rawValue = MmsValue_getBoolean(ctlVal) ? DBPOS_ON : DBPOS_OFF;
        else
            rawValue = (int32_t)Dbpos_fromMmsValue(ctlVal);
    } else {
        switch (MmsValue_getType(ctlVal)) {
            case MMS_BOOLEAN:
                rawValue = MmsValue_getBoolean(ctlVal) ? 1 : 0;
                break;
            default:
                rawValue = MmsValue_toInt32(ctlVal);
                break;
        }
    }

    bool scheduled = false;
    if (bridge)
        scheduled = modbus_schedule_pending_write(bridge, ctx, NULL, control_object, rawValue);
    if (!scheduled)
        fprintf(stderr, "⚠️  Modbus: control operate scheduling failed\n");

    char objRef[192];
    modbus_debug_reference((ModelNode*)control_object, objRef, sizeof(objRef));
    CTRL_LOG("[CMD] control_operate object=%s raw=%d scheduled=%d\n",
            objRef, rawValue, scheduled ? 1 : 0);

    if (scheduled)
        fprintf(stderr, "ℹ️  Modbus: control operate accepted for %s value=%d\n",
                objRef, rawValue);
    return scheduled ? CONTROL_RESULT_OK : CONTROL_RESULT_FAILED;
}

static void modbus_configure_ctl_model(ServerCtx* ctx, MapBinding* binding)
{
    if (!ctx || !ctx->server || !binding || !binding->row)
        return;

    int desired = -1;
    switch (binding->row->cdc) {
        case CDC_DPC:
            desired = 4; /* sbo-with-enhanced-security */
            break;
        case CDC_SPC:
            desired = 1; /* direct-with-normal-security */
            break;
        default:
            break;
    }

    if (desired < 0)
        return;

    DataAttribute* ctlModelAttr = modbus_get_ctl_model_attribute(binding);
    if (!ctlModelAttr) {
        fprintf(stderr, "⚠️  Modbus: ctlModel not found for %s\n", binding->row ? binding->row->iec_path : "(unknown)");
        return;
    }

    DataObject* controlObject = modbus_ensure_control_object(binding);
    if (!controlObject) {
        fprintf(stderr, "⚠️  Modbus: control object not resolved for %s\n",
                binding->row ? binding->row->iec_path : "(unknown)");
        return;
    }

    int32_t currentVal = IedServer_getInt32AttributeValue(ctx->server, ctlModelAttr);
    if (currentVal == desired)
        return;

    IedServer_lockDataModel(ctx->server);
    IedServer_updateInt32AttributeValue(ctx->server, ctlModelAttr, desired);
    IedServer_updateCtlModel(ctx->server, controlObject, (ControlModel)desired);
    IedServer_unlockDataModel(ctx->server);
    fprintf(stderr, "ℹ️  Modbus: ctlModel for %s set to %d\n",
            binding->row->iec_path, desired);
}

static void modbus_register_control_handlers(ModbusBridge* bridge, ServerCtx* ctx)
{
    if (!ctx || !ctx->server)
        return;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;
        if (binding->row->backend != MAP_BACKEND_MODBUS)
            continue;

        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        DataObject* controlObject = modbus_ensure_control_object(binding);

        bool control_registered = false;
        for (size_t j = 0; j < i; ++j) {
            MapBinding* prev = &ctx->map_bindings[j];
            modbus_ensure_control_object(prev);
            if (controlObject && prev->control_object == controlObject && prev->control_handler_registered) {
                binding->control_handler_registered = true;
                control_registered = true;
            }
            if (control_registered)
                break;
        }

        if (controlObject && !control_registered) {
            IedServer_setPerformCheckHandler(ctx->server, controlObject,
                                             modbus_control_check_handler, ctx);
            IedServer_setControlHandler(ctx->server, controlObject,
                                        modbus_control_operate_handler, ctx);
            IedServer_setSelectStateChangedHandler(ctx->server, controlObject,
                                                   modbus_control_select_state_handler, ctx);
            binding->control_handler_registered = true;
            modbus_configure_ctl_model(ctx, binding);
            fprintf(stderr, "ℹ️  Modbus: control handler registered for %s\n",
                    binding->row->iec_path);
        }
    }

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_MODBUS ||
            strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        DataAttribute* ctlModelAttr = modbus_get_ctl_model_attribute(binding);
        if (!ctlModelAttr)
            continue;

        int32_t currentVal = IedServer_getInt32AttributeValue(ctx->server, ctlModelAttr);

        if (binding->row->cdc == CDC_DPC && currentVal != 4) {
            modbus_configure_ctl_model(ctx, binding);
        }
        else if (binding->row->cdc == CDC_SPC && currentVal != 1) {
            modbus_configure_ctl_model(ctx, binding);
        }
    }
}

void modbus_bridge_apply_control_models(ModbusBridge* bridge)
{
    if (!bridge || !bridge->ctx)
        return;

    for (size_t i = 0; i < bridge->ctx->map_binding_count; ++i) {
        MapBinding* binding = &bridge->ctx->map_bindings[i];
        if (!binding->row || strcasecmp(binding->row->fc, "CO") != 0)
            continue;
        modbus_configure_ctl_model(bridge->ctx, binding);
    }
}

void modbus_install_control_handlers(ServerCtx* ctx)
{
    if (!ctx)
        return;

    modbus_register_control_handlers(ctx->modbus_bridge, ctx);
}

static speed_t baud_to_constant(int baudrate)
{
    switch (baudrate) {
        case 9600: return B9600;
        case 19200: return B19200;
        case 38400: return B38400;
        case 57600: return B57600;
        case 115200: return B115200;
        default: return 0;
    }
}

static int open_serial_port(const char* path, int baudrate, int data_bits, int stop_bits, char parity)
{
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "❌ Modbus: failed to open serial port %s: %s\n", path, strerror(errno));
        return -1;
    }

    struct termios tty;
    if (tcgetattr(fd, &tty) != 0) {
        fprintf(stderr, "❌ Modbus: tcgetattr failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    memset(&tty, 0, sizeof(tty));
    tty.c_cflag = CLOCAL | CREAD;
    tty.c_iflag = 0;
    tty.c_oflag = 0;
    tty.c_lflag = 0;

    speed_t speed = baud_to_constant(baudrate);
    if (speed == 0) {
        fprintf(stderr, "❌ Modbus: unsupported baudrate %d\n", baudrate);
        close(fd);
        return -1;
    }

    cfsetispeed(&tty, speed);
    cfsetospeed(&tty, speed);

    tty.c_cflag &= ~CSIZE;
    switch (data_bits) {
        case 7: tty.c_cflag |= CS7; break;
        case 8: default: tty.c_cflag |= CS8; break;
    }

    if (stop_bits == 2)
        tty.c_cflag |= CSTOPB;
    else
        tty.c_cflag &= ~CSTOPB;

    switch (parity) {
        case 'E':
        case 'e':
            tty.c_cflag |= PARENB;
            tty.c_cflag &= ~PARODD;
            break;
        case 'O':
        case 'o':
            tty.c_cflag |= PARENB;
            tty.c_cflag |= PARODD;
            break;
        default:
            tty.c_cflag &= ~PARENB;
            break;
    }

#ifdef CRTSCTS
    tty.c_cflag &= ~CRTSCTS;
#endif
    tty.c_cc[VMIN] = 0;
    tty.c_cc[VTIME] = 0;

    if (tcsetattr(fd, TCSANOW, &tty) != 0) {
        fprintf(stderr, "❌ Modbus: tcsetattr failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    tcflush(fd, TCIOFLUSH);
    return fd;
}

static bool wait_for_fd(int fd, int timeout_ms)
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    int ret = select(fd + 1, &set, NULL, NULL, &tv);
    if (ret < 0) {
        if (errno == EINTR)
            return wait_for_fd(fd, timeout_ms);
        return false;
    }
    return (ret > 0);
}

static bool write_all(int fd, const uint8_t* buf, size_t len, int timeout_ms)
{
    size_t offset = 0;
    while (offset < len) {
        ssize_t written = write(fd, buf + offset, len - offset);
        if (written < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait_for_fd(fd, timeout_ms))
                    return false;
                continue;
            }
            return false;
        }
        offset += (size_t)written;
    }
    return true;
}

static bool read_exact(int fd, uint8_t* buf, size_t len, int timeout_ms)
{
    size_t offset = 0;
    while (offset < len) {
        if (!wait_for_fd(fd, timeout_ms))
            return false;
        ssize_t rd = read(fd, buf + offset, len - offset);
        if (rd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return false;
        }
        if (rd == 0)
            continue;
        offset += (size_t)rd;
    }
    return true;
}

static bool tcp_wait(int fd, bool writable, int timeout_ms)
{
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(fd, &fds);
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    int rc;
    do {
        rc = select(fd + 1, writable ? NULL : &fds, writable ? &fds : NULL, NULL, &tv);
    } while (rc < 0 && errno == EINTR);
    return rc > 0;
}

static bool tcp_transfer(int fd, uint8_t* bytes, size_t len, bool sending, int timeout_ms)
{
    size_t done = 0;
    while (done < len) {
        if (!tcp_wait(fd, sending, timeout_ms)) return false;
        ssize_t n = sending ? send(fd, bytes + done, len - done, MSG_NOSIGNAL)
                            : recv(fd, bytes + done, len - done, 0);
        if (n > 0) { done += (size_t)n; continue; }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return false;
    }
    return true;
}

static bool modbus_tcp_connect(ModbusBridge* bridge)
{
    if (bridge->fd >= 0) return true;
    uint64_t now = modbus_now_ms();
    if (now < bridge->next_connect_ms) return false;
    bridge->next_connect_ms = now + bridge->ctx->modbus_cfg.reconnect_ms;

    char port[8];
    snprintf(port, sizeof(port), "%d", bridge->ctx->modbus_cfg.tcp_port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM };
    struct addrinfo* addresses = NULL;
    if (getaddrinfo(bridge->ctx->modbus_cfg.tcp_host, port, &hints, &addresses) != 0)
        return false;
    for (struct addrinfo* ai = addresses; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int flags = fcntl(fd, F_GETFL, 0);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) { close(fd); continue; }
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS && tcp_wait(fd, true, bridge->ctx->modbus_cfg.timeout_ms)) {
            int error = 0;
            socklen_t length = sizeof(error);
            rc = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 && error == 0 ? 0 : -1;
        }
        if (rc == 0) { bridge->fd = fd; break; }
        close(fd);
    }
    freeaddrinfo(addresses);
    if (bridge->fd >= 0)
        fprintf(stderr, "Modbus TCP: connected to %s:%d\n",
                bridge->ctx->modbus_cfg.tcp_host, bridge->ctx->modbus_cfg.tcp_port);
    return bridge->fd >= 0;
}

static bool modbus_tcp_exchange(ModbusBridge* bridge, uint8_t unit,
                                const uint8_t* request, size_t request_len,
                                uint8_t* response, size_t response_capacity,
                                size_t* response_len)
{
    if (!modbus_tcp_connect(bridge) || !request || !response || !response_len ||
        request_len < 1 || request_len > 253) return false;
    uint16_t tid = ++bridge->transaction_id;
    uint16_t length = (uint16_t)(request_len + 1);
    uint8_t header[7] = { (uint8_t)(tid >> 8), (uint8_t)tid, 0, 0,
                          (uint8_t)(length >> 8), (uint8_t)length, unit };
    if (bridge->ctx->modbus_cfg.log_frames >= 2) {
        uint8_t frame[264];
        memcpy(frame, header, sizeof(header));
        memcpy(frame + sizeof(header), request, request_len);
        modbus_log_frame("TCP TX", frame, sizeof(header) + request_len);
    }
    uint8_t received[7];
    bool ok = tcp_transfer(bridge->fd, header, sizeof(header), true, bridge->ctx->modbus_cfg.timeout_ms) &&
              tcp_transfer(bridge->fd, (uint8_t*)request, request_len, true, bridge->ctx->modbus_cfg.timeout_ms) &&
              tcp_transfer(bridge->fd, received, sizeof(received), false, bridge->ctx->modbus_cfg.timeout_ms);
    size_t body_len = ok ? (size_t)(((unsigned)received[4] << 8) | received[5]) : 0;
    ok = ok && received[0] == header[0] && received[1] == header[1] &&
         received[2] == 0 && received[3] == 0 && received[6] == unit &&
         body_len >= 2 && body_len <= response_capacity + 1;
    if (ok) ok = tcp_transfer(bridge->fd, response, body_len - 1, false, bridge->ctx->modbus_cfg.timeout_ms);
    if (ok && bridge->ctx->modbus_cfg.log_frames) {
        uint8_t frame[264];
        memcpy(frame, received, sizeof(received));
        memcpy(frame + sizeof(received), response, body_len - 1);
        modbus_log_frame("TCP RX", frame, sizeof(received) + body_len - 1);
    }
    if (ok && (response[0] & 0x80)) {
        fprintf(stderr, "Modbus TCP: exception function=0x%02x code=%u\n",
                response[0], body_len > 2 ? response[1] : 0);
        ok = false;
    }
    if (ok) ok = response[0] == request[0];
    if (ok) { *response_len = body_len - 1; return true; }
    fprintf(stderr, "Modbus TCP: exchange failed; reconnecting\n");
    close(bridge->fd);
    bridge->fd = -1;
    bridge->next_connect_ms = modbus_now_ms() + bridge->ctx->modbus_cfg.reconnect_ms;
    return false;
}

static bool read_modbus_response(int fd, uint8_t expected_unit, uint8_t expected_func,
                                 uint8_t* payload, size_t payload_capacity, size_t* payload_len,
                                 int timeout_ms, unsigned log_frames)
{
    uint8_t header[3];
    if (!read_exact(fd, header, sizeof(header), timeout_ms))
        return false;

    if (header[0] != expected_unit) {
        fprintf(stderr, "⚠️  Modbus: unexpected unit id %u (expected %u)\n", header[0], expected_unit);
        return false;
    }

    if ((header[1] & 0x80) != 0) {
        uint8_t exception_code;
        if (!read_exact(fd, &exception_code, 1, timeout_ms))
            return false;
        uint8_t crc_buf[2];
        if (!read_exact(fd, crc_buf, 2, timeout_ms))
            return false;
        fprintf(stderr, "⚠️  Modbus: exception response func=0x%02X code=0x%02X\n", header[1], exception_code);
        return false;
    }

    if (header[1] != expected_func) {
        fprintf(stderr, "⚠️  Modbus: unexpected function 0x%02X (expected 0x%02X)\n", header[1], expected_func);
        return false;
    }

    uint8_t byte_count = header[2];
    if (byte_count > payload_capacity) {
        fprintf(stderr, "⚠️  Modbus: payload too large (%u)\n", byte_count);
        return false;
    }

    if (!read_exact(fd, payload, byte_count, timeout_ms))
        return false;

    uint8_t crc_buf[2];
    if (!read_exact(fd, crc_buf, 2, timeout_ms))
        return false;

    if (log_frames) {
        uint8_t frame[3 + 256 + 2];
        size_t flen = 0;
        frame[flen++] = header[0];
        frame[flen++] = header[1];
        frame[flen++] = header[2];
        memcpy(&frame[flen], payload, byte_count); flen += byte_count;
        frame[flen++] = crc_buf[0];
        frame[flen++] = crc_buf[1];
        modbus_log_frame("RX", frame, flen);
    }

    uint8_t verify_buf[256];
    verify_buf[0] = header[0];
    verify_buf[1] = header[1];
    verify_buf[2] = header[2];
    memcpy(&verify_buf[3], payload, byte_count);
    uint16_t expected_crc = modbus_crc16(verify_buf, 3 + byte_count);
    uint16_t received_crc = (uint16_t)crc_buf[0] | ((uint16_t)crc_buf[1] << 8);

    if (expected_crc != received_crc) {
        fprintf(stderr, "⚠️  Modbus: CRC mismatch (expected 0x%04X got 0x%04X)\n",
                expected_crc, received_crc);
        return false;
    }

    *payload_len = byte_count;
    return true;
}

static bool modbus_read_range(ModbusBridge* bridge, MbType mb_type, uint8_t unit,
                              uint16_t start_addr, uint16_t quantity, uint16_t* outValues)
{
    if (!bridge || !outValues || quantity == 0)
        return false;

    uint8_t func = modbus_read_function_for_type(mb_type);

    uint8_t adu[8];
    adu[0] = unit;
    adu[1] = func;
    adu[2] = (uint8_t)(start_addr >> 8);
    adu[3] = (uint8_t)(start_addr & 0xFF);
    adu[4] = (uint8_t)(quantity >> 8);
    adu[5] = (uint8_t)(quantity & 0xFF);
    if (bridge->ctx->modbus_cfg.tcp_enabled) {
        uint8_t response[256];
        size_t response_len = 0;
        if (!modbus_tcp_exchange(bridge, unit, adu + 1, 5,
                                 response, sizeof(response), &response_len) ||
            response_len < 2 || response[1] != (uint8_t)((func <= 2) ?
                ((quantity + 7u) / 8u) : (quantity * 2u)) ||
            response_len != (size_t)response[1] + 2)
            return false;
        for (uint16_t i = 0; i < quantity; ++i) {
            outValues[i] = func <= 2 ?
                (uint16_t)((response[2 + i / 8u] >> (i % 8u)) & 1u) :
                (uint16_t)((response[2 + i * 2u] << 8) | response[3 + i * 2u]);
        }
        return true;
    }
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);
    LOG_TX(adu, sizeof(adu));
    if (!write_all(bridge->fd, adu, sizeof(adu), bridge->ctx->modbus_cfg.timeout_ms)) {
        return false;
    }
    /* Allow the queued bytes to leave the UART before the interframe delay. */
    usleep(modbus_tx_time_us(bridge->ctx, sizeof(adu)));
    usleep(modbus_interframe_delay_us(bridge));

    uint8_t payload[256];
    size_t payload_len = 0;
    if (!read_modbus_response(bridge->fd, unit, func, payload, sizeof(payload), &payload_len,
                              bridge->ctx->modbus_cfg.timeout_ms, bridge->ctx->modbus_cfg.log_frames))
        return false;

    if (func == 0x01 || func == 0x02) {
        size_t expected_bytes = (size_t)((quantity + 7u) / 8u);
        if (payload_len < expected_bytes)
            return false;

        for (uint16_t i = 0; i < quantity; ++i) {
            size_t byte_index = i / 8u;
            uint8_t bit_mask = (uint8_t)(1u << (i % 8u));
            outValues[i] = (payload[byte_index] & bit_mask) ? 1u : 0u;
        }
    } else {
        size_t expected_bytes = (size_t)quantity * 2u;
        if (payload_len < expected_bytes)
            return false;

        for (uint16_t i = 0; i < quantity; ++i) {
            size_t offset = (size_t)i * 2u;
            outValues[i] = (uint16_t)((payload[offset] << 8) | payload[offset + 1]);
        }
    }

    return true;
}

static void apply_modbus_value(ModbusBridge* bridge, MapBinding* binding, uint16_t rawValue)
{
    if (!bridge || !bridge->ctx)
        return;

    modbus_update_binding_value(bridge->ctx, binding, rawValue);
}

static void* modbus_thread_main(void* arg)
{
    ModbusBridge* bridge = (ModbusBridge*)arg;
    ServerCtx* ctx = bridge->ctx;
    unsigned default_sleep_us = bridge->poll_interval_ms * 1000;

    while (!bridge->stop_requested) {
        modbus_bridge_apply_control_models(bridge);

        modbus_process_pending_writes(bridge);

        if (!ctx->map_bindings || ctx->map_binding_count == 0) {
            usleep(modbus_next_wakeup_us(bridge, default_sleep_us));
            continue;
        }

        for (size_t i = 0; i < ctx->map_binding_count; ++i) {
            MapBinding* binding = &ctx->map_bindings[i];
            if (binding->row && binding->row->cdc == CDC_DPC && binding->dpc_master == binding)
                binding->dpc_cache_valid = false;
        }

        for (size_t i = 0; i < ctx->map_binding_count;) {
            if (bridge->stop_requested)
                break;

            MapBinding* binding = &ctx->map_bindings[i];
            if (!binding->row || !binding->attribute || binding->disabled) {
                i++;
                continue;
            }

            /* CO (control) mappings are polled too, since many devices
             * expose ctlVal as readable coils for readback/state. */
            ModbusReadGroup group;
            if (!modbus_build_read_group(ctx, i, &group)) {
                i++;
                continue;
            }

            uint16_t* values = calloc(group.quantity, sizeof(uint16_t));
            if (!values) {
                fprintf(stderr, "❌ Modbus: OOM while allocating read buffer (qty=%u)\n", group.quantity);
                break;
            }

            bool success = modbus_read_range(bridge, group.mb_type, group.unit,
                                             group.start_addr, group.quantity, values);

            for (size_t j = group.first_index; j < group.end_index; ++j) {
                MapBinding* current = &ctx->map_bindings[j];
                if (!current->row || !current->attribute || current->disabled)
                    continue;

                if (!success) {
                    current->consecutive_failures++;
                    if (current->consecutive_failures == 1 ||
                        current->consecutive_failures % bridge->ctx->modbus_cfg.max_failures == 0) {
                        fprintf(stderr, "⚠️  Modbus: read failure for %s (count=%u)\n",
                                current->row->iec_path, current->consecutive_failures);
                    }
                    if (!ctx->modbus_cfg.tcp_enabled &&
                        current->consecutive_failures >= bridge->ctx->modbus_cfg.max_failures) {
                        current->disabled = true;
                        fprintf(stderr, "⚠️  Modbus: disabling mapping %s after repeated failures\n",
                                current->row->iec_path);
                    }
                    continue;
                }

                current->consecutive_failures = 0;

                uint16_t addr = modbus_row_zero_based_address(current->row);
                uint16_t offset = (uint16_t)(addr - group.start_addr);
                if (offset < group.quantity)
                    apply_modbus_value(bridge, current, values[offset]);
            }

            free(values);
            usleep(bridge->ctx->modbus_cfg.interframe_us);
            i = group.end_index;
        }

        usleep(modbus_next_wakeup_us(bridge, default_sleep_us));
    }

    return NULL;
}

int modbus_bridge_init(ServerCtx* ctx)
{
    if (!ctx)
        return -1;

    if (ctx->modbus_bridge) {
        return 0;
    }

    if (!ctx->modbus_cfg.enabled) {
        fprintf(stdout, "Modbus bridge: transport not configured; skipping\n");
        return 0;
    }

    if (!ctx->modbus_cfg.tcp_enabled && !ctx->modbus_cfg.serial_path[0]) {
        fprintf(stderr, "⚠️  Modbus bridge enabled but serial path missing\n");
        return -1;
    }

    if (!ctx->map_bindings || ctx->map_binding_count == 0) {
        fprintf(stderr, "⚠️  Modbus bridge enabled but no mapping bindings are available\n");
        return -1;
    }

    ModbusBridge* bridge = calloc(1, sizeof(ModbusBridge));
    if (!bridge) {
        fprintf(stderr, "❌ Modbus: OOM while creating bridge\n");
        return -1;
    }

    if (pthread_mutex_init(&bridge->pending_mutex, NULL) != 0) {
        fprintf(stderr, "❌ Modbus: failed to initialize mutex\n");
        free(bridge);
        return -1;
    }

    bridge->ctx = ctx;
    bridge->poll_interval_ms = ctx->modbus_cfg.poll_ms;
    bridge->fd = ctx->modbus_cfg.tcp_enabled ? -1 : open_serial_port(ctx->modbus_cfg.serial_path,
                                  ctx->modbus_cfg.baudrate,
                                  ctx->modbus_cfg.data_bits,
                                  ctx->modbus_cfg.stop_bits,
                                  ctx->modbus_cfg.parity);
    if (bridge->fd < 0 && !ctx->modbus_cfg.tcp_enabled) {
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        return -1;
    }

    ctx->modbus_bridge = bridge;
    modbus_register_control_handlers(bridge, ctx);

    if (pthread_create(&bridge->thread, NULL, modbus_thread_main, bridge) != 0) {
        fprintf(stderr, "❌ Modbus: failed to start polling thread: %s\n", strerror(errno));
        close(bridge->fd);
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        ctx->modbus_bridge = NULL;
        return -1;
    }

    bridge->thread_running = true;

    if (ctx->modbus_cfg.tcp_enabled)
        fprintf(stdout, "Modbus TCP bridge: starting for %s:%d\n",
                ctx->modbus_cfg.tcp_host, ctx->modbus_cfg.tcp_port);
    else
        fprintf(stdout, "Modbus bridge: started on %s @ %d baud\n",
                ctx->modbus_cfg.serial_path, ctx->modbus_cfg.baudrate);
    return 0;
}

void modbus_bridge_shutdown(ServerCtx* ctx)
{
    if (!ctx || !ctx->modbus_bridge)
        return;

    ModbusBridge* bridge = ctx->modbus_bridge;
    bridge->stop_requested = true;

    if (bridge->thread_running) {
        pthread_join(bridge->thread, NULL);
        bridge->thread_running = false;
    }

    if (bridge->fd >= 0)
        close(bridge->fd);

    pthread_mutex_destroy(&bridge->pending_mutex);
    free(bridge);
    ctx->modbus_bridge = NULL;
}
