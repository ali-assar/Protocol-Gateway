#define _DEFAULT_SOURCE

#include "spa_bridge.h"
#include "model_iec.h"
#include "mapping.h"
#include "spa_protocol.h"

#include "iec61850_common.h"
#include "iec61850_server.h"
#include "iec61850_model.h"
#include "mms_value.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define SPA_POLL_INTERVAL_MS 1000
#define SPA_RESPONSE_TIMEOUT_MS 500
#define SPA_INTER_FRAME_DELAY_US 10000
#define SPA_MAX_CONSECUTIVE_FAILURES 20
#define SPA_CONTROL_PULSE_MS 5000

typedef struct SpaBridge {
    ServerCtx* ctx;
    int fd;
    pthread_t thread;
    bool thread_running;
    bool stop_requested;
    unsigned poll_interval_ms;
    pthread_mutex_t pending_mutex;
} SpaBridge;

static uint64_t spa_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * 1000u) + (uint64_t)(ts.tv_nsec / 1000000u);
}

static unsigned spa_tx_time_us(const ServerCtx* ctx, size_t nbytes)
{
    if (!ctx || ctx->spa_cfg.baudrate <= 0)
        return 1000;

    int data_bits = (ctx->spa_cfg.data_bits >= 7 && ctx->spa_cfg.data_bits <= 8)
                        ? ctx->spa_cfg.data_bits
                        : 7;
    int stop_bits = (ctx->spa_cfg.stop_bits == 2) ? 2 : 1;
    int parity_bits = (ctx->spa_cfg.parity == 'E' || ctx->spa_cfg.parity == 'e' ||
                       ctx->spa_cfg.parity == 'O' || ctx->spa_cfg.parity == 'o')
                          ? 1
                          : 0;

    int bits_per_char = 1 + data_bits + parity_bits + stop_bits;
    if (bits_per_char < 9)
        bits_per_char = 9;
    unsigned long total_bits = (unsigned long)bits_per_char * (unsigned long)nbytes;
    unsigned long base_us =
        (unsigned long)((1000000.0 * (double)total_bits) / (double)ctx->spa_cfg.baudrate + 0.5);
    return (unsigned)(base_us + 300);
}

static speed_t spa_baud_to_constant(int baudrate)
{
    switch (baudrate) {
        case 9600:
            return B9600;
        case 19200:
            return B19200;
        case 38400:
            return B38400;
        case 57600:
            return B57600;
        case 115200:
            return B115200;
        default:
            return 0;
    }
}

static int spa_open_serial(const char* path, int baudrate, int data_bits, int stop_bits, char parity)
{
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "SPA: failed to open serial port %s: %s\n", path, strerror(errno));
        return -1;
    }

    struct termios tty;
    memset(&tty, 0, sizeof(tty));
    tty.c_cflag = CLOCAL | CREAD;
    tty.c_iflag = 0;
    tty.c_oflag = 0;
    tty.c_lflag = 0;

    speed_t speed = spa_baud_to_constant(baudrate);
    if (speed == 0) {
        fprintf(stderr, "SPA: unsupported baudrate %d\n", baudrate);
        close(fd);
        return -1;
    }

    cfsetispeed(&tty, speed);
    cfsetospeed(&tty, speed);

    tty.c_cflag &= ~CSIZE;
    switch (data_bits) {
        case 7:
            tty.c_cflag |= CS7;
            break;
        case 8:
        default:
            tty.c_cflag |= CS8;
            break;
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
        fprintf(stderr, "SPA: tcsetattr failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    tcflush(fd, TCIOFLUSH);
    return fd;
}

static bool spa_wait_fd(int fd, int timeout_ms)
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
            return spa_wait_fd(fd, timeout_ms);
        return false;
    }
    return (ret > 0);
}

static bool spa_write_all(int fd, const uint8_t* buf, size_t len)
{
    size_t offset = 0;
    while (offset < len) {
        ssize_t w = write(fd, buf + offset, len - offset);
        if (w < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!spa_wait_fd(fd, SPA_RESPONSE_TIMEOUT_MS))
                    return false;
                continue;
            }
            return false;
        }
        offset += (size_t)w;
    }
    return true;
}

static bool spa_read_line(int fd, char* buf, size_t buf_sz, int timeout_ms)
{
    if (!buf || buf_sz < 2)
        return false;
    size_t pos = 0;
    uint64_t deadline = spa_now_ms() + (uint64_t)timeout_ms;

    while (pos + 1 < buf_sz) {
        if (spa_now_ms() > deadline)
            return false;
        if (!spa_wait_fd(fd, (int)(deadline - spa_now_ms()) > 0 ? (int)(deadline - spa_now_ms()) : 1))
            return false;

        uint8_t ch;
        ssize_t r = read(fd, &ch, 1);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            return false;
        }
        if (r == 0)
            continue;

        buf[pos++] = (char)ch;
        if (pos >= 2 && buf[pos - 2] == '\r' && buf[pos - 1] == '\n') {
            buf[pos] = '\0';
            return true;
        }
    }
    return false;
}

static DataObject* spa_ensure_control_object(MapBinding* binding)
{
    if (!binding)
        return NULL;

    ModelNode* node = binding->control_object ? (ModelNode*)binding->control_object
                                              : (ModelNode*)binding->attribute;

    while (node && ModelNode_getType(node) != DataObjectModelType)
        node = ModelNode_getParent(node);

    if (!node || ModelNode_getType(node) != DataObjectModelType)
        return NULL;

    if (!binding->control_object)
        binding->control_object = (DataObject*)node;

    return (DataObject*)node;
}

static DataObject* spa_resolve_control_node(ModelNode* node)
{
    while (node && ModelNode_getType(node) != DataObjectModelType)
        node = ModelNode_getParent(node);
    if (!node || ModelNode_getType(node) != DataObjectModelType)
        return NULL;
    return (DataObject*)node;
}

static DataAttribute* spa_get_ctl_model_attribute(MapBinding* binding)
{
    DataObject* control_do = spa_ensure_control_object(binding);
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

static bool spa_dpc_command_is_on(int32_t rawValue)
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

static bool spa_control_object_uses_dpc(const ServerCtx* ctx, DataObject* control_object)
{
    if (!ctx || !control_object || !ctx->map_bindings)
        return false;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_SPA)
            continue;
        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;
        if (binding->row->cdc != CDC_DPC)
            continue;
        if (spa_ensure_control_object(binding) == control_object)
            return true;
    }

    return false;
}

static bool spa_pick_command_type(const MapBinding* binding, char* cmd_out, size_t cmd_sz)
{
    const MapRow* row = binding->row;
    if (!row || !cmd_out || cmd_sz == 0)
        return false;
    cmd_out[0] = '\0';

    if (row->cdc == CDC_DPC && row->bit_index >= 0) {
        if (row->bit_index == 0 && row->spa_cmd_open[0])
            snprintf(cmd_out, cmd_sz, "%s", row->spa_cmd_open);
        else if (row->bit_index == 1 && row->spa_cmd_close[0])
            snprintf(cmd_out, cmd_sz, "%s", row->spa_cmd_close);
        else
            return false;
        return true;
    }

    if (row->spa_cmd_open[0]) {
        snprintf(cmd_out, cmd_sz, "%s", row->spa_cmd_open);
        return true;
    }
    return false;
}

static bool spa_resolve_pending_value(const MapBinding* binding, int32_t rawValue, uint16_t* out_val)
{
    if (!binding || !binding->row || !out_val)
        return false;
    const MapRow* row = binding->row;

    if (row->cdc == CDC_DPC && row->bit_index >= 0) {
        bool command_on = spa_dpc_command_is_on(rawValue);
        if (row->bit_index == 0)
            *out_val = command_on ? 1u : 0u;
        else if (row->bit_index == 1)
            *out_val = command_on ? 0u : 1u;
        else
            *out_val = 0u;
        return true;
    }
    if (row->cdc == CDC_SPC) {
        *out_val = (rawValue != 0) ? 1u : 0u;
        return true;
    }
    if (row->bit_index >= 0) {
        *out_val = (uint16_t)((rawValue >> row->bit_index) & 0x1);
        return true;
    }
    *out_val = (rawValue != 0) ? 1u : 0u;
    return true;
}

static bool spa_schedule_pending_write(SpaBridge* bridge,
                                       ServerCtx* ctx,
                                       DataAttribute* target_attr,
                                       DataObject* target_object,
                                       int32_t rawValue)
{
    if (!bridge || !ctx || !ctx->map_bindings)
        return false;

    bool scheduled = false;
    uint64_t pulse_deadline_ms = spa_now_ms() + SPA_CONTROL_PULSE_MS;

    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;
        if (binding->row->backend != MAP_BACKEND_SPA)
            continue;
        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        if (target_attr && binding->attribute != target_attr)
            continue;

        DataObject* binding_control = spa_ensure_control_object(binding);
        if (target_object && binding_control != target_object)
            continue;

        uint16_t pendingVal = 0;
        if (!spa_resolve_pending_value(binding, rawValue, &pendingVal))
            continue;

        binding->pending_value = pendingVal;
        binding->pending_write = true;
        if ((binding->row->cdc == CDC_SPC || binding->row->cdc == CDC_DPC)) {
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

static void spa_schedule_pulse_reset_if_due(SpaBridge* bridge, MapBinding* binding, uint64_t now_ms)
{
    if (!bridge || !binding)
        return;

    pthread_mutex_lock(&bridge->pending_mutex);
    if (binding->pulse_active && now_ms >= binding->pulse_deadline_ms && !binding->pending_write) {
        binding->pending_value = binding->pulse_reset_value;
        binding->pending_write = true;
        binding->pulse_active = false;
        binding->pulse_deadline_ms = 0;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
}

static bool spa_transact(SpaBridge* bridge, const char* tx, char* rx, size_t rx_sz)
{
    if (!bridge || bridge->fd < 0 || !tx || !rx || rx_sz == 0)
        return false;

    tcflush(bridge->fd, TCIOFLUSH);
    if (!spa_write_all(bridge->fd, (const uint8_t*)tx, strlen(tx))) {
        return false;
    }
    usleep(spa_tx_time_us(bridge->ctx, strlen(tx)));
    usleep(SPA_INTER_FRAME_DELAY_US);

    if (!spa_read_line(bridge->fd, rx, rx_sz, SPA_RESPONSE_TIMEOUT_MS))
        return false;
    return true;
}

static bool spa_send_write(SpaBridge* bridge, const MapRow* row, const char* cmd_type, const char* value_str)
{
    char tx[128];
    if (spa_format_write(row->spa_slave_id,
                         row->spa_channel,
                         row->spa_category,
                         cmd_type,
                         value_str,
                         tx,
                         sizeof(tx)) < 0)
        return false;

    char rx[512];
    return spa_transact(bridge, tx, rx, sizeof(rx));
}

static void spa_reflect_control_value(ServerCtx* ctx, DataObject* control_object, int32_t rawValue)
{
    if (!ctx || !control_object || !ctx->map_bindings)
        return;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;
        if (binding->row->backend != MAP_BACKEND_SPA)
            continue;
        if (strcasecmp(binding->row->fc, "ST") != 0)
            continue;

        DataObject* binding_control = spa_ensure_control_object(binding);
        if (binding_control != control_object)
            continue;

        uint16_t reflected = 0;

        if (binding->row->bit_index >= 0) {
            reflected = (uint16_t)((rawValue >> binding->row->bit_index) & 0x1);
        } else {
            switch (binding->row->cdc) {
                case CDC_DPC:
                    reflected = (uint16_t)(rawValue & 0x3);
                    break;
                case CDC_SPC:
                case CDC_SPS:
                    reflected = (rawValue != 0) ? 1u : 0u;
                    break;
                default:
                    reflected = (uint16_t)rawValue;
                    break;
            }
        }

        fieldbus_binding_apply_uint16(ctx, binding, reflected);
    }
}

static CheckHandlerResult spa_control_check_handler(ControlAction action, void* parameter,
                                                    MmsValue* ctlVal, bool test, bool interlockCheck)
{
    (void)parameter;
    (void)ctlVal;
    (void)test;
    (void)interlockCheck;
    fprintf(stderr, "SPA: control check handler (select=%d)\n", ControlAction_isSelect(action) ? 1 : 0);
    return CONTROL_ACCEPTED;
}

static void spa_control_select_state_handler(ControlAction action, void* parameter,
                                             bool isSelected, SelectStateChangedReason reason)
{
    (void)action;
    (void)parameter;
    (void)isSelected;
    (void)reason;
}

static ControlHandlerResult spa_control_operate_handler(ControlAction action,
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
    DataObject* control_object = spa_resolve_control_node(control_node);
    if (!control_object)
        return CONTROL_RESULT_FAILED;

    SpaBridge* bridge = ctx->spa_bridge;

    int32_t rawValue;
    if (spa_control_object_uses_dpc(ctx, control_object)) {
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
        scheduled = spa_schedule_pending_write(bridge, ctx, NULL, control_object, rawValue);
    if (!scheduled && bridge)
        fprintf(stderr, "SPA: control operate scheduling failed\n");

    spa_reflect_control_value(ctx, control_object, rawValue);
    fprintf(stderr, "SPA: control operate accepted\n");
    return CONTROL_RESULT_OK;
}

static void spa_configure_ctl_model(ServerCtx* ctx, MapBinding* binding)
{
    if (!ctx || !ctx->server || !binding || !binding->row)
        return;

    int desired = -1;
    switch (binding->row->cdc) {
        case CDC_DPC:
            desired = 4;
            break;
        case CDC_SPC:
            desired = 1;
            break;
        default:
            break;
    }

    if (desired < 0)
        return;

    DataAttribute* ctlModelAttr = spa_get_ctl_model_attribute(binding);
    if (!ctlModelAttr) {
        fprintf(stderr, "SPA: ctlModel not found for %s\n", binding->row->iec_path);
        return;
    }

    DataObject* controlObject = spa_ensure_control_object(binding);
    if (!controlObject)
        return;

    int32_t currentVal = IedServer_getInt32AttributeValue(ctx->server, ctlModelAttr);
    if (currentVal == desired)
        return;

    IedServer_lockDataModel(ctx->server);
    IedServer_updateInt32AttributeValue(ctx->server, ctlModelAttr, desired);
    IedServer_updateCtlModel(ctx->server, controlObject, (ControlModel)desired);
    IedServer_unlockDataModel(ctx->server);
}

static void spa_register_control_handlers(ServerCtx* ctx)
{
    if (!ctx || !ctx->server)
        return;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;
        if (binding->row->backend != MAP_BACKEND_SPA)
            continue;
        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        DataObject* controlObject = spa_ensure_control_object(binding);

        bool control_registered = false;
        for (size_t j = 0; j < i; ++j) {
            MapBinding* prev = &ctx->map_bindings[j];
            spa_ensure_control_object(prev);
            if (controlObject && prev->control_object == controlObject && prev->control_handler_registered) {
                binding->control_handler_registered = true;
                control_registered = true;
            }
            if (control_registered)
                break;
        }

        if (controlObject && !control_registered) {
            IedServer_setPerformCheckHandler(ctx->server, controlObject, spa_control_check_handler, ctx);
            IedServer_setControlHandler(ctx->server, controlObject, spa_control_operate_handler, ctx);
            IedServer_setSelectStateChangedHandler(ctx->server, controlObject,
                                                   spa_control_select_state_handler, ctx);
            binding->control_handler_registered = true;
            spa_configure_ctl_model(ctx, binding);
            fprintf(stderr, "SPA: control handler registered for %s\n", binding->row->iec_path);
        }
    }

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_SPA || strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        DataAttribute* ctlModelAttr = spa_get_ctl_model_attribute(binding);
        if (!ctlModelAttr)
            continue;

        int32_t currentVal = IedServer_getInt32AttributeValue(ctx->server, ctlModelAttr);

        if (binding->row->cdc == CDC_DPC && currentVal != 4)
            spa_configure_ctl_model(ctx, binding);
        else if (binding->row->cdc == CDC_SPC && currentVal != 1)
            spa_configure_ctl_model(ctx, binding);
    }
}

void spa_bridge_apply_control_models(struct SpaBridge* bridge)
{
    if (!bridge || !bridge->ctx)
        return;

    for (size_t i = 0; i < bridge->ctx->map_binding_count; ++i) {
        MapBinding* binding = &bridge->ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_SPA || strcasecmp(binding->row->fc, "CO") != 0)
            continue;
        spa_configure_ctl_model(bridge->ctx, binding);
    }
}

void spa_install_control_handlers(ServerCtx* ctx)
{
    if (!ctx)
        return;
    spa_register_control_handlers(ctx);
}

static void spa_process_pending_writes(SpaBridge* bridge)
{
    if (!bridge || !bridge->ctx || !bridge->ctx->map_bindings)
        return;

    ServerCtx* ctx = bridge->ctx;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || binding->row->backend != MAP_BACKEND_SPA)
            continue;

        spa_schedule_pulse_reset_if_due(bridge, binding, spa_now_ms());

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

        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        char cmd_type[16];
        if (!spa_pick_command_type(binding, cmd_type, sizeof(cmd_type))) {
            fprintf(stderr, "SPA: missing spa_cmd_open/spa_cmd_close for %s\n", binding->row->iec_path);
            continue;
        }

        char valstr[32];
        snprintf(valstr, sizeof(valstr), "%u", (unsigned)pending_value);

        bool ok = spa_send_write(bridge, binding->row, cmd_type, valstr);
        if (!ok) {
            pthread_mutex_lock(&bridge->pending_mutex);
            binding->pending_write_failures++;
            pthread_mutex_unlock(&bridge->pending_mutex);
            fprintf(stderr, "SPA: write failed for %s\n", binding->row->iec_path);
        } else {
            pthread_mutex_lock(&bridge->pending_mutex);
            binding->pending_write_failures = 0;
            pthread_mutex_unlock(&bridge->pending_mutex);
            usleep(SPA_INTER_FRAME_DELAY_US);
        }
    }
}

static void spa_poll_one_binding(SpaBridge* bridge, MapBinding* binding)
{
    if (!bridge || !binding->row || !binding->attribute || binding->disabled)
        return;

    const MapRow* row = binding->row;
    char tx[128];
    if (spa_format_read(row->spa_slave_id,
                        row->spa_channel,
                        row->spa_category,
                        row->spa_data_number,
                        tx,
                        sizeof(tx)) < 0)
        return;

    char rx[512];
    if (!spa_transact(bridge, tx, rx, sizeof(rx))) {
        binding->consecutive_failures++;
        if (binding->consecutive_failures == 1 ||
            binding->consecutive_failures == SPA_MAX_CONSECUTIVE_FAILURES) {
            fprintf(stderr, "SPA: read failure for %s (count=%u)\n",
                    row->iec_path, binding->consecutive_failures);
        }
        if (binding->consecutive_failures >= SPA_MAX_CONSECUTIVE_FAILURES) {
            binding->disabled = true;
            fprintf(stderr, "SPA: disabling mapping %s after repeated failures\n", row->iec_path);
        }
        return;
    }

    binding->consecutive_failures = 0;

    bool is_nack = false;
    char valbuf[256];
    if (!spa_parse_ack_value(rx, row->spa_slave_id, valbuf, sizeof(valbuf), &is_nack)) {
        fprintf(stderr, "SPA: malformed response for %s\n", row->iec_path);
        return;
    }

    if (is_nack) {
        fprintf(stderr, "SPA: device NACK for %s\n", row->iec_path);
        return;
    }

    DataAttributeType dt = DataAttribute_getType(binding->attribute);
    if (dt == IEC61850_FLOAT32 || dt == IEC61850_FLOAT64) {
        fieldbus_binding_apply_ascii_value(bridge->ctx, binding, valbuf);
    } else {
        char* end = NULL;
        long lv = strtol(valbuf, &end, 0);
        if (end == valbuf) {
            fieldbus_binding_apply_ascii_value(bridge->ctx, binding, valbuf);
        } else {
            if (lv < 0)
                lv = 0;
            if (lv > 65535)
                lv = 65535;
            fieldbus_binding_apply_uint16(bridge->ctx, binding, (uint16_t)lv);
        }
    }
}

static void* spa_thread_main(void* arg)
{
    SpaBridge* bridge = (SpaBridge*)arg;
    ServerCtx* ctx = bridge->ctx;
    unsigned default_sleep_us = bridge->poll_interval_ms * 1000;

    while (!bridge->stop_requested) {
        spa_bridge_apply_control_models(bridge);
        spa_process_pending_writes(bridge);

        if (!ctx->map_bindings || ctx->map_binding_count == 0) {
            usleep(default_sleep_us);
            continue;
        }

        for (size_t i = 0; i < ctx->map_binding_count; ++i) {
            if (bridge->stop_requested)
                break;

            MapBinding* binding = &ctx->map_bindings[i];
            if (!binding->row || binding->row->backend != MAP_BACKEND_SPA || binding->disabled)
                continue;

            /* Control (CO) rows use MMS operate → SPA write; avoid cyclic read on ctlVal mappings */
            if (strcasecmp(binding->row->fc, "CO") == 0)
                continue;

            spa_poll_one_binding(bridge, binding);
            usleep(SPA_INTER_FRAME_DELAY_US);
        }

        usleep(default_sleep_us);
    }

    return NULL;
}

int spa_bridge_init(ServerCtx* ctx)
{
    if (!ctx)
        return -1;

    if (ctx->spa_bridge)
        return 0;

    if (!ctx->spa_cfg.enabled) {
        fprintf(stdout, "SPA bridge: serial port not configured; skipping\n");
        return 0;
    }

    if (!ctx->spa_cfg.serial_path[0]) {
        fprintf(stderr, "SPA bridge enabled but serial path missing\n");
        return -1;
    }

    if (!ctx->map_bindings || ctx->map_binding_count == 0) {
        fprintf(stderr, "SPA bridge enabled but no mapping bindings are available\n");
        return -1;
    }

    SpaBridge* bridge = calloc(1, sizeof(SpaBridge));
    if (!bridge) {
        fprintf(stderr, "SPA: OOM while creating bridge\n");
        return -1;
    }

    if (pthread_mutex_init(&bridge->pending_mutex, NULL) != 0) {
        free(bridge);
        return -1;
    }

    bridge->ctx = ctx;
    bridge->poll_interval_ms = SPA_POLL_INTERVAL_MS;
    bridge->fd = spa_open_serial(ctx->spa_cfg.serial_path,
                                 ctx->spa_cfg.baudrate,
                                 ctx->spa_cfg.data_bits,
                                 ctx->spa_cfg.stop_bits,
                                 ctx->spa_cfg.parity);
    if (bridge->fd < 0) {
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        return -1;
    }

    ctx->spa_bridge = bridge;
    spa_register_control_handlers(ctx);

    if (pthread_create(&bridge->thread, NULL, spa_thread_main, bridge) != 0) {
        fprintf(stderr, "SPA: failed to start polling thread: %s\n", strerror(errno));
        close(bridge->fd);
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        ctx->spa_bridge = NULL;
        return -1;
    }

    bridge->thread_running = true;
    fprintf(stdout, "SPA bridge: started on %s @ %d baud (%d%c%d)\n",
            ctx->spa_cfg.serial_path,
            ctx->spa_cfg.baudrate,
            ctx->spa_cfg.data_bits,
            ctx->spa_cfg.parity,
            ctx->spa_cfg.stop_bits);
    return 0;
}

void spa_bridge_shutdown(ServerCtx* ctx)
{
    if (!ctx || !ctx->spa_bridge)
        return;

    SpaBridge* bridge = ctx->spa_bridge;
    bridge->stop_requested = true;

    if (bridge->thread_running) {
        pthread_join(bridge->thread, NULL);
        bridge->thread_running = false;
    }

    if (bridge->fd >= 0)
        close(bridge->fd);

    pthread_mutex_destroy(&bridge->pending_mutex);
    free(bridge);
    ctx->spa_bridge = NULL;
}
