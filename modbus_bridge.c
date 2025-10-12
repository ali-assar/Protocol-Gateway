#define _DEFAULT_SOURCE

#include "modbus_bridge.h"
#include "model_iec.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

#include "mms_value.h"

#define MODBUS_POLL_INTERVAL_MS 250
#define MODBUS_RESPONSE_TIMEOUT_MS 150
#define MODBUS_INTER_FRAME_DELAY_US 1500
#define MODBUS_MAX_CONSECUTIVE_FAILURES 20

typedef struct ModbusBridge {
    ServerCtx* ctx;
   int fd;
    pthread_t thread;
    bool thread_running;
    bool stop_requested;
    unsigned poll_interval_ms;
    pthread_mutex_t pending_mutex;
} ModbusBridge;

static bool write_all(int fd, const uint8_t* buf, size_t len);
static bool read_exact(int fd, uint8_t* buf, size_t len, int timeout_ms);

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

static bool modbus_schedule_pending_write(ModbusBridge* bridge,
                                          ServerCtx* ctx,
                                          DataAttribute* target_attr,
                                          DataObject* target_object,
                                          int32_t rawValue)
{
    if (!bridge || !ctx || !ctx->map_bindings)
        return false;

    bool scheduled = false;

    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;

        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        if (target_attr && binding->attribute != target_attr)
            continue;

        if (target_object && binding->control_object != target_object)
            continue;

        uint16_t pendingVal = 0;

        switch (binding->row->mb_type) {
            case MB_COIL:
                if (binding->row->bit_index >= 0)
                    pendingVal = (uint16_t)((rawValue >> binding->row->bit_index) & 0x1);
                else
                    pendingVal = (rawValue != 0) ? 1u : 0u;
                break;
            case MB_HREG:
                pendingVal = (uint16_t)rawValue;
                break;
            default:
                continue;
        }

        binding->pending_value = pendingVal;
        binding->pending_write = true;
        scheduled = true;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);

    return scheduled;
}

static bool modbus_write_coil(ModbusBridge* bridge, const MapBinding* binding, uint16_t value)
{
    if (!bridge || bridge->fd < 0 || !binding || !binding->row)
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
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);
    if (!write_all(bridge->fd, adu, sizeof(adu)))
        return false;

    usleep(MODBUS_INTER_FRAME_DELAY_US);

    uint8_t resp[8];
    if (!read_exact(bridge->fd, resp, sizeof(resp), MODBUS_RESPONSE_TIMEOUT_MS))
        return false;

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
    if (!bridge || bridge->fd < 0 || !binding || !binding->row)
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
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);
    if (!write_all(bridge->fd, adu, sizeof(adu)))
        return false;

    usleep(MODBUS_INTER_FRAME_DELAY_US);

    uint8_t resp[8];
    if (!read_exact(bridge->fd, resp, sizeof(resp), MODBUS_RESPONSE_TIMEOUT_MS))
        return false;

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

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row)
            continue;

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
                binding->pending_write_failures == MODBUS_MAX_CONSECUTIVE_FAILURES) {
                fprintf(stderr, "⚠️  Modbus: write failure for %s (count=%u)\n",
                        binding->row->iec_path, binding->pending_write_failures);
            }
        } else {
            pthread_mutex_lock(&bridge->pending_mutex);
            binding->pending_write_failures = 0;
            pthread_mutex_unlock(&bridge->pending_mutex);
            usleep(MODBUS_INTER_FRAME_DELAY_US);
        }
    }
}

static MmsDataAccessError modbus_control_write_handler(DataAttribute* dataAttribute,
                                                       MmsValue* value,
                                                       ClientConnection connection,
                                                       void* parameter)
{
    (void)connection;
    ServerCtx* ctx = (ServerCtx*)parameter;
    if (!ctx || !ctx->modbus_bridge)
        return DATA_ACCESS_ERROR_TEMPORARILY_UNAVAILABLE;

    ModbusBridge* bridge = ctx->modbus_bridge;
    if (!bridge)
        return DATA_ACCESS_ERROR_TEMPORARILY_UNAVAILABLE;

    int32_t rawValue;
    switch (MmsValue_getType(value)) {
        case MMS_BOOLEAN:
            rawValue = MmsValue_getBoolean(value) ? 1 : 0;
            break;
        default:
            rawValue = MmsValue_toInt32(value);
            break;
    }
    bool scheduled = modbus_schedule_pending_write(bridge, ctx, dataAttribute, NULL, rawValue);

    if (!scheduled)
        return DATA_ACCESS_ERROR_TYPE_INCONSISTENT;

    return DATA_ACCESS_ERROR_SUCCESS;
}

static CheckHandlerResult modbus_control_check_handler(ControlAction action, void* parameter,
                                                       MmsValue* ctlVal, bool test, bool interlockCheck)
{
    (void)action;
    (void)parameter;
    (void)ctlVal;
    (void)test;
    (void)interlockCheck;
    return CONTROL_ACCEPTED;
}

static ControlHandlerResult modbus_control_operate_handler(ControlAction action,
                                                           void* parameter,
                                                           MmsValue* ctlVal,
                                                           bool test)
{
    ServerCtx* ctx = (ServerCtx*)parameter;
    if (!ctx || !ctx->modbus_bridge)
        return CONTROL_RESULT_FAILED;

    if (test)
        return CONTROL_RESULT_OK;

    if (ControlAction_isSelect(action))
        return CONTROL_RESULT_OK;

    DataObject* control_object = ControlAction_getControlObject(action);
    if (!control_object)
        return CONTROL_RESULT_FAILED;

    ModbusBridge* bridge = ctx->modbus_bridge;

    int32_t rawValue;
    switch (MmsValue_getType(ctlVal)) {
        case MMS_BOOLEAN:
            rawValue = MmsValue_getBoolean(ctlVal) ? 1 : 0;
            break;
        default:
            rawValue = MmsValue_toInt32(ctlVal);
            break;
    }

    bool scheduled = modbus_schedule_pending_write(bridge, ctx, NULL, control_object, rawValue);
    return scheduled ? CONTROL_RESULT_OK : CONTROL_RESULT_FAILED;
}

static void modbus_configure_ctl_model(ModbusBridge* bridge, MapBinding* binding)
{
    if (!bridge || !binding || !binding->control_object || !bridge->ctx || !bridge->ctx->server)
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

    const char* dpcName = binding->row ? binding->row->do_name : NULL;
    if (!dpcName || !*dpcName)
        return;

    ModelNode* lnNode = (ModelNode*)binding->control_object;
    while (lnNode && ModelNode_getType(lnNode) != LogicalNodeModelType)
        lnNode = ModelNode_getParent(lnNode);
    if (!lnNode)
        return;

    ModelNode* cfNode = ModelNode_getChild(lnNode, "CF");
    if (!cfNode) {
        fprintf(stderr, "⚠️  Modbus: CF container missing for %s\n", binding->row->iec_path);
        return;
    }

    ModelNode* cfDpcNode = ModelNode_getChild(cfNode, dpcName);
    if (!cfDpcNode) {
        fprintf(stderr, "⚠️  Modbus: CF branch %s missing for %s\n", dpcName, binding->row->iec_path);
        return;
    }

    ModelNode* ctlModelNode = ModelNode_getChild(cfDpcNode, "ctlModel");
    if (!ctlModelNode || ModelNode_getType(ctlModelNode) != DataAttributeModelType) {
        fprintf(stderr, "⚠️  Modbus: ctlModel not found for %s\n", binding->row->iec_path);
        return;
    }

    DataAttribute* ctlModelAttr = (DataAttribute*)ctlModelNode;

    IedServer_lockDataModel(bridge->ctx->server);
    IedServer_updateInt32AttributeValue(bridge->ctx->server, ctlModelAttr, desired);
    IedServer_unlockDataModel(bridge->ctx->server);
    fprintf(stderr, "ℹ️  Modbus: ctlModel for %s set to %d\n",
            binding->row->iec_path, desired);
}

static void modbus_register_control_handlers(ModbusBridge* bridge)
{
    if (!bridge || !bridge->ctx || !bridge->ctx->server)
        return;

    ServerCtx* ctx = bridge->ctx;

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->row || !binding->attribute)
            continue;

        if (binding->write_handler_registered)
            continue;

        if (strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        bool attr_registered = false;
        bool control_registered = false;
        for (size_t j = 0; j < i; ++j) {
            MapBinding* prev = &ctx->map_bindings[j];
            if (prev->attribute == binding->attribute && prev->write_handler_registered) {
                binding->write_handler_registered = true;
                attr_registered = true;
            }
            if (prev->control_object == binding->control_object && prev->control_handler_registered) {
                binding->control_handler_registered = true;
                control_registered = true;
            }
            if (attr_registered && control_registered)
                break;
        }

        if (!attr_registered) {
            IedServer_handleWriteAccess(ctx->server, binding->attribute,
                                        modbus_control_write_handler, ctx);
            binding->write_handler_registered = true;
        }

        if (binding->control_object && !control_registered) {
            IedServer_setPerformCheckHandler(ctx->server, binding->control_object,
                                             modbus_control_check_handler, ctx);
            IedServer_setControlHandler(ctx->server, binding->control_object,
                                        modbus_control_operate_handler, ctx);
            binding->control_handler_registered = true;
            modbus_configure_ctl_model(bridge, binding);
        }
    }

    for (size_t i = 0; i < ctx->map_binding_count; ++i) {
        MapBinding* binding = &ctx->map_bindings[i];
        if (!binding->control_object || strcasecmp(binding->row->fc, "CO") != 0)
            continue;

        ModelNode* cfNode = ModelNode_getChild((ModelNode*)binding->control_object, "CF");
        if (!cfNode)
            continue;

        ModelNode* ctlModelNode = ModelNode_getChild(cfNode, "ctlModel");
        if (!ctlModelNode || ModelNode_getType(ctlModelNode) != DataAttributeModelType)
            continue;

        DataAttribute* ctlModelAttr = (DataAttribute*)ctlModelNode;

        int32_t currentVal = IedServer_getInt32AttributeValue(ctx->server, ctlModelAttr);

        if (binding->row->cdc == CDC_DPC && currentVal != 4) {
            modbus_configure_ctl_model(bridge, binding);
        }
        else if (binding->row->cdc == CDC_SPC && currentVal != 1) {
            modbus_configure_ctl_model(bridge, binding);
        }
    }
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

static bool write_all(int fd, const uint8_t* buf, size_t len)
{
    size_t offset = 0;
    while (offset < len) {
        ssize_t written = write(fd, buf + offset, len - offset);
        if (written < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (!wait_for_fd(fd, MODBUS_RESPONSE_TIMEOUT_MS))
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

static bool read_modbus_response(int fd, uint8_t expected_unit, uint8_t expected_func,
                                 uint8_t* payload, size_t payload_capacity, size_t* payload_len)
{
    uint8_t header[3];
    if (!read_exact(fd, header, sizeof(header), MODBUS_RESPONSE_TIMEOUT_MS))
        return false;

    if (header[0] != expected_unit) {
        fprintf(stderr, "⚠️  Modbus: unexpected unit id %u (expected %u)\n", header[0], expected_unit);
        return false;
    }

    if ((header[1] & 0x80) != 0) {
        uint8_t exception_code;
        if (!read_exact(fd, &exception_code, 1, MODBUS_RESPONSE_TIMEOUT_MS))
            return false;
        uint8_t crc_buf[2];
        if (!read_exact(fd, crc_buf, 2, MODBUS_RESPONSE_TIMEOUT_MS))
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

    if (!read_exact(fd, payload, byte_count, MODBUS_RESPONSE_TIMEOUT_MS))
        return false;

    uint8_t crc_buf[2];
    if (!read_exact(fd, crc_buf, 2, MODBUS_RESPONSE_TIMEOUT_MS))
        return false;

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

static bool modbus_read_single(ModbusBridge* bridge, const MapBinding* binding, uint16_t* outValue)
{
    const MapRow* row = binding->row;
    uint8_t unit = (row->mb_unit == 0) ? 1 : row->mb_unit;
    uint8_t func = 0x03;
    switch (row->mb_type) {
        case MB_COIL: func = 0x01; break;
        case MB_DI: func = 0x02; break;
        case MB_IREG: func = 0x04; break;
        case MB_HREG: func = 0x03; break;
    }

    uint16_t address = (row->mb_addr > 0) ? (uint16_t)(row->mb_addr - 1) : row->mb_addr;

    uint8_t adu[8];
    adu[0] = unit;
    adu[1] = func;
    adu[2] = (uint8_t)(address >> 8);
    adu[3] = (uint8_t)(address & 0xFF);
    adu[4] = 0x00;
    adu[5] = 0x01; /* quantity = 1 */
    uint16_t crc = modbus_crc16(adu, 6);
    adu[6] = (uint8_t)(crc & 0xFF);
    adu[7] = (uint8_t)((crc >> 8) & 0xFF);

    tcflush(bridge->fd, TCIOFLUSH);

    if (!write_all(bridge->fd, adu, sizeof(adu)))
        return false;

    usleep(MODBUS_INTER_FRAME_DELAY_US);

    uint8_t payload[8];
    size_t payload_len = 0;
    if (!read_modbus_response(bridge->fd, unit, func, payload, sizeof(payload), &payload_len))
        return false;

    if (func == 0x01 || func == 0x02) {
        if (payload_len < 1)
            return false;
        *outValue = (uint16_t)(payload[0] & 0x01);
    } else {
        if (payload_len < 2)
            return false;
        *outValue = (uint16_t)((payload[0] << 8) | payload[1]);
    }

    return true;
}

static void apply_bit_update_uint32(bool bit_value, int bit_index, uint32_t* target)
{
    if (bit_value)
        *target |= (uint32_t)(1u << bit_index);
    else
        *target &= ~(uint32_t)(1u << bit_index);
}

static void apply_bit_update_int64(bool bit_value, int bit_index, int64_t* target)
{
    if (bit_value)
        *target |= (int64_t)1 << bit_index;
    else
        *target &= ~((int64_t)1 << bit_index);
}

static void apply_modbus_value(ModbusBridge* bridge, MapBinding* binding, uint16_t rawValue)
{
    ServerCtx* ctx = bridge->ctx;
    DataAttribute* da = binding->attribute;
    MapRow* row = binding->row;

    if (!ctx || !ctx->server || !da)
        return;

    bool bitVal = (rawValue & 0x1) != 0;

    if (row->cdc == CDC_DPC) {
        MapBinding* master = (binding->dpc_master) ? binding->dpc_master : binding;
        IedServer_lockDataModel(ctx->server);

        uint32_t current;
        if (master->dpc_cache_valid) {
            current = master->dpc_cached_value & 0x3;
        } else {
            current = 0;
            MmsValue* existing = IedServer_getAttributeValue(ctx->server, da);
            if (existing)
                current = (uint32_t)(MmsValue_toInt32(existing) & 0x3);
            master->dpc_cached_value = (uint8_t)(current & 0x3);
            master->dpc_cache_valid = true;
        }

        if (row->bit_index >= 0) {
            if (bitVal)
                current |= (uint32_t)(1u << row->bit_index);
            else
                current &= ~(uint32_t)(1u << row->bit_index);
        } else {
            current = (uint32_t)(rawValue & 0x3);
        }
        master->dpc_cached_value = (uint8_t)(current & 0x3);
        IedServer_updateDbposValue(ctx->server, da, (Dbpos)(master->dpc_cached_value));
        IedServer_updateInt32AttributeValue(ctx->server, da, master->dpc_cached_value);
        IedServer_unlockDataModel(ctx->server);
        return;
    }

    IedServer_lockDataModel(ctx->server);
    DataAttributeType type = DataAttribute_getType(da);

    switch (type) {
        case IEC61850_BOOLEAN: {
            bool newVal = (row->bit_index >= 0) ? bitVal : (rawValue != 0);
            IedServer_updateBooleanAttributeValue(ctx->server, da, newVal);
            break;
        }
        case IEC61850_INT8:
        case IEC61850_INT16:
        case IEC61850_INT32:
        case IEC61850_ENUMERATED: {
            int32_t newVal;
            if (row->bit_index >= 0) {
                int32_t current = IedServer_getInt32AttributeValue(ctx->server, da);
                if (bitVal)
                    current |= (1 << row->bit_index);
                else
                    current &= ~(1 << row->bit_index);
                newVal = current;
            } else {
                newVal = (int16_t)rawValue;
            }
            if (row->cdc == CDC_DPC && row->bit_index < 0) {
                if (newVal >= 0 && newVal <= 3)
                    IedServer_updateDbposValue(ctx->server, da, (Dbpos)newVal);
                else
                    IedServer_updateInt32AttributeValue(ctx->server, da, newVal);
            } else {
                IedServer_updateInt32AttributeValue(ctx->server, da, newVal);
            }
            break;
        }
        case IEC61850_INT64: {
            int64_t newVal;
            if (row->bit_index >= 0) {
                int64_t current = IedServer_getInt64AttributeValue(ctx->server, da);
                apply_bit_update_int64(bitVal, row->bit_index, &current);
                newVal = current;
            } else {
                newVal = (int16_t)rawValue;
            }
            IedServer_updateInt64AttributeValue(ctx->server, da, newVal);
            break;
        }
        case IEC61850_INT8U:
        case IEC61850_INT16U:
        case IEC61850_INT24U:
        case IEC61850_INT32U: {
            uint32_t newVal;
            if (row->bit_index >= 0) {
                uint32_t current = IedServer_getUInt32AttributeValue(ctx->server, da);
                apply_bit_update_uint32(bitVal, row->bit_index, &current);
                newVal = current;
            } else {
                newVal = rawValue;
            }
            IedServer_updateUnsignedAttributeValue(ctx->server, da, newVal);
            break;
        }
        case IEC61850_GENERIC_BITSTRING: {
            uint32_t current = IedServer_getBitStringAttributeValue(ctx->server, da);
            if (row->bit_index >= 0)
                apply_bit_update_uint32(bitVal, row->bit_index, &current);
            else
                current = rawValue;
            IedServer_updateBitStringAttributeValue(ctx->server, da, current);
            break;
        }
        case IEC61850_QUALITY: {
            uint32_t current = IedServer_getBitStringAttributeValue(ctx->server, da);
            if (row->bit_index >= 0)
                apply_bit_update_uint32(bitVal, row->bit_index, &current);
            else
                current = rawValue;
            IedServer_updateBitStringAttributeValue(ctx->server, da, current);
            break;
        }
        default:
            IedServer_unlockDataModel(ctx->server);
            fprintf(stderr, "⚠️  Modbus: attribute type %d not supported for %s\n",
                    type, row->iec_path);
            binding->disabled = true;
            return;
    }

    IedServer_unlockDataModel(ctx->server);
}

static void* modbus_thread_main(void* arg)
{
    ModbusBridge* bridge = (ModbusBridge*)arg;
    ServerCtx* ctx = bridge->ctx;
    unsigned sleep_us = bridge->poll_interval_ms * 1000;

    while (!bridge->stop_requested) {
        modbus_process_pending_writes(bridge);

        if (!ctx->map_bindings || ctx->map_binding_count == 0) {
            usleep(sleep_us);
            continue;
        }

        for (size_t i = 0; i < ctx->map_binding_count; ++i) {
            MapBinding* binding = &ctx->map_bindings[i];
            if (binding->row && binding->row->cdc == CDC_DPC && binding->dpc_master == binding)
                binding->dpc_cache_valid = false;
        }

        for (size_t i = 0; i < ctx->map_binding_count; ++i) {
            if (bridge->stop_requested)
                break;

            MapBinding* binding = &ctx->map_bindings[i];
            if (!binding->row || !binding->attribute || binding->disabled)
                continue;

            uint16_t value = 0;
            if (!modbus_read_single(bridge, binding, &value)) {
                binding->consecutive_failures++;
                if (binding->consecutive_failures == 1 || binding->consecutive_failures == MODBUS_MAX_CONSECUTIVE_FAILURES)
                    fprintf(stderr, "⚠️  Modbus: read failure for %s (count=%u)\n",
                            binding->row->iec_path, binding->consecutive_failures);
                if (binding->consecutive_failures >= MODBUS_MAX_CONSECUTIVE_FAILURES) {
                    binding->disabled = true;
                    fprintf(stderr, "⚠️  Modbus: disabling mapping %s after repeated failures\n",
                            binding->row->iec_path);
                }
                usleep(MODBUS_INTER_FRAME_DELAY_US);
                continue;
            }

            binding->consecutive_failures = 0;
            apply_modbus_value(bridge, binding, value);
            usleep(MODBUS_INTER_FRAME_DELAY_US);
        }

        usleep(sleep_us);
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
        fprintf(stdout, "Modbus bridge: serial port not configured; skipping\n");
        return 0;
    }

    if (!ctx->modbus_cfg.serial_path[0]) {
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
    bridge->poll_interval_ms = MODBUS_POLL_INTERVAL_MS;
    bridge->fd = open_serial_port(ctx->modbus_cfg.serial_path,
                                  ctx->modbus_cfg.baudrate,
                                  ctx->modbus_cfg.data_bits,
                                  ctx->modbus_cfg.stop_bits,
                                  ctx->modbus_cfg.parity);
    if (bridge->fd < 0) {
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        return -1;
    }

    ctx->modbus_bridge = bridge;
    modbus_register_control_handlers(bridge);

    if (pthread_create(&bridge->thread, NULL, modbus_thread_main, bridge) != 0) {
        fprintf(stderr, "❌ Modbus: failed to start polling thread: %s\n", strerror(errno));
        close(bridge->fd);
        pthread_mutex_destroy(&bridge->pending_mutex);
        free(bridge);
        ctx->modbus_bridge = NULL;
        return -1;
    }

    bridge->thread_running = true;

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
