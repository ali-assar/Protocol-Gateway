#define _GNU_SOURCE
#include "iec60870_bridge.h"
#include "model/model_iec.h"
#include "bridges/modbus/modbus_bridge.h"
#include "bridges/mms/mms_source.h"

#include <cs101_information_objects.h>
#include <cs101_slave.h>
#include <cs104_slave.h>
#include <hal_serial.h>
#include <iec60870_common.h>
#include <iec60870_slave.h>
#include <link_layer_parameters.h>
#include <mms_value.h>

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define MAX_CSV_FIELDS 48
#define MAX_IEC_POINTS 4096

typedef struct {
    char status_path[160];
    char control_path[160];
    char quality_path[160];
    char timestamp_path[160];
    DataAttribute* status;
    DataAttribute* quality_attribute;
    DataAttribute* timestamp_attribute;
    int ca;
    int ioa;
    int status_type;
    int command_type;
    int source;
    int remote_point;
    bool require_select;
    uint64_t command_ticket;
    bool use101;
    bool use104;
    double scale;
    bool seen;
    double last_value;
    QualityDescriptor last_quality;
    bool retry101, retry104;
    IMasterConnection selected_connection;
    int selected_value;
    uint64_t selected_deadline_ms;
    IMasterConnection pending_connection;
    CS101_ASDU pending_request;
    double pending_target;
    uint64_t pending_deadline_ms;
} IecPoint;

typedef struct {
    Iec60870Bridge* bridge;
    DataObject* object;
    DataAttribute *control_model, *status, *quality, *timestamp;
    MmsSample last_sample;
    bool seen;
    ControlModel model;
    int remote_point, command_type, ctl_num;
    ClientConnection owner;
    uint64_t ticket;
} LocalMmsControl;

struct Iec60870Bridge {
    ServerCtx* ctx;
    Iec60870Options options;
    IecPoint* points;
    size_t count;
    CS104_Slave slave104;
    CS101_Slave slave101;
    SerialPort serial;
    pthread_mutex_t pending_mutex;
    bool mutex_ready;
    uint64_t last_poll_ms;
    int queue104_capacity;
    MmsSite* mms;
    LocalMmsControl* local_controls;
    size_t local_control_count;
    bool local_handlers_installed;
    size_t mms_routes[2][MAX_IEC_POINTS];
};

static uint64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
}

typedef struct {
    char* columns[MAX_CSV_FIELDS];
    int count;
} CsvFields;

static void trim(char* s)
{
    if (!s) return;
    char* begin = s;
    while (isspace((unsigned char)*begin)) begin++;
    if (begin != s) memmove(s, begin, strlen(begin) + 1);
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
}

static void csv_split(char* line, CsvFields* fields)
{
    memset(fields, 0, sizeof(*fields));
    char* cursor = line;
    while (fields->count < MAX_CSV_FIELDS) {
        char* item = strsep(&cursor, ",");
        if (!item) break;
        trim(item);
        fields->columns[fields->count++] = item;
    }
}

static const char* csv_get(const CsvFields* header, const CsvFields* row, const char* key)
{
    for (int i = 0; i < header->count; ++i)
        if (!strcasecmp(header->columns[i], key))
            return i < row->count ? row->columns[i] : "";
    return "";
}

static bool enabled(const char* text, bool default_value)
{
    if (!text || !*text) return default_value;
    return !strcasecmp(text, "1") || !strcasecmp(text, "true") || !strcasecmp(text, "yes");
}

static bool csv_address(const char* text, int max, int* value)
{
    if (!text || !*text || *text == '-') return false;
    errno = 0;
    char* end = NULL;
    unsigned long parsed = strtoul(text, &end, 10);
    if (errno || end == text || *end || parsed < 1 || parsed > (unsigned long)max) return false;
    *value = (int)parsed;
    return true;
}

static const char* profile_address(const CsvFields* header, const CsvFields* row,
                                   const char* specific, const char* shared)
{
    const char* value = csv_get(header, row, specific);
    return *value ? value : csv_get(header, row, shared);
}

static int source_id(const char* text)
{
    if (!strcasecmp(text, "modbus")) return 1;
    if (!strcasecmp(text, "iec61850")) return 0;
    if (!strcasecmp(text, "mms")) return 2;
    return -1;
}

static CdcType cdc_id(const char* text)
{
    if (!strcasecmp(text, "SPS")) return CDC_SPS;
    if (!strcasecmp(text, "DPS")) return CDC_DPS;
    if (!strcasecmp(text, "SPC")) return CDC_SPC;
    if (!strcasecmp(text, "DPC")) return CDC_DPC;
    if (!strcasecmp(text, "MV")) return CDC_MV;
    return CDC_UNKNOWN;
}

static MbType mb_id(const char* text)
{
    if (!strcasecmp(text, "coil")) return MB_COIL;
    if (!strcasecmp(text, "discrete_input")) return MB_DI;
    if (!strcasecmp(text, "holding_register")) return MB_HREG;
    return MB_IREG;
}

static int status_base_type(int type);

static bool append_map_row(MapTable* table, const CsvFields* header,
                           const CsvFields* row, bool command)
{
    const char* path = csv_get(header, row, command ? "iec_control_path" : "iec_status_path");
    if (!path[0]) return !command;
    MapRow map = {0};
    if (map_row_set_path(&map, path) != 0) return false;
    snprintf(map.fc, sizeof(map.fc), "%s", command ? "CO" : "ST");
    map.cdc = cdc_id(csv_get(header, row, "cdc"));
    if (map.cdc == CDC_UNKNOWN)
        map.cdc = command ? (atoi(csv_get(header, row, "command_type_id")) == C_DC_NA_1 ? CDC_DPC : CDC_SPC)
                          : (status_base_type(atoi(csv_get(header, row, "status_type_id"))) == M_DP_NA_1 ? CDC_DPC :
                             (status_base_type(atoi(csv_get(header, row, "status_type_id"))) == M_ME_NA_1 ||
                              status_base_type(atoi(csv_get(header, row, "status_type_id"))) == M_ME_NB_1 ||
                              status_base_type(atoi(csv_get(header, row, "status_type_id"))) == M_ME_NC_1 ||
                              status_base_type(atoi(csv_get(header, row, "status_type_id"))) == M_ME_ND_1) ? CDC_MV : CDC_SPS);
    map.enabled = 1;
    const char* type = csv_get(header, row, command ? "command_modbus_type" : "modbus_type");
    const char* address = csv_get(header, row, command ? "command_modbus_address" : "modbus_address");
    if (!*address) return false;
    map.mb_type = mb_id(type);
    map.mb_addr = (uint16_t)strtoul(address, NULL, 0);
    map.mb_unit = (uint8_t)strtoul(csv_get(header, row, "modbus_device_id"), NULL, 0);
    MapRow* expanded = realloc(table->rows, (table->count + 1) * sizeof(*expanded));
    if (!expanded) return false;
    table->rows = expanded;
    table->rows[table->count++] = map;
    return true;
}

bool iec60870_load_fieldbus_map(const char* path, MapTable* table,
                                 char* error, size_t error_size)
{
    FILE* file = fopen(path, "r");
    if (!file) { snprintf(error, error_size, "cannot open %s", path); return false; }
    memset(table, 0, sizeof(*table));
    char* line = NULL;
    size_t capacity = 0;
    CsvFields header;
    if (getline(&line, &capacity, file) < 0) {
        snprintf(error, error_size, "empty point map");
        fclose(file); free(line); return false;
    }
    /* Header pointers must outlive the reusable getline buffer. */
    char* header_storage = strdup(line);
    if (!header_storage) { fclose(file); free(line); return false; }
    csv_split(header_storage, &header);
    unsigned line_number = 1;
    bool okay = true;
    while (getline(&line, &capacity, file) >= 0) {
        line_number++;
        CsvFields row;
        csv_split(line, &row);
        if (!row.count || !row.columns[0][0] || row.columns[0][0] == '#') continue;
        if (!enabled(csv_get(&header, &row, "enabled"), true)) continue;
        int source = source_id(csv_get(&header, &row, "source"));
        if (source == 0 || source == 2) continue;
        if (source < 0 || !append_map_row(table, &header, &row, false) ||
            (csv_get(&header, &row, "iec_control_path")[0] &&
             !append_map_row(table, &header, &row, true))) {
            snprintf(error, error_size, "invalid source or fieldbus columns at line %u", line_number);
            okay = false; break;
        }
    }
    free(header_storage); free(line); fclose(file);
    if (!okay) free_mapping(table);
    return okay;
}

static int status_base_type(int type)
{
    if (type == M_ME_ND_1) return M_ME_ND_1;
    if (type >= M_SP_NA_1 && type <= M_IT_TA_1)
        return (type & 1) ? type : type - 1;
    if (type >= M_SP_TB_1 && type <= M_IT_TB_1)
        return M_SP_NA_1 + (type - M_SP_TB_1) * 2;
    return 0;
}

static bool status_type_supported(int type)
{
    return status_base_type(type) != 0;
}

static int largest_payload_size(int type)
{
    switch (status_base_type(type)) {
        case M_SP_NA_1: case M_DP_NA_1: return 8; /* value/quality + CP56Time2a */
        case M_ST_NA_1: return 9;
        case M_BO_NA_1: case M_ME_NC_1: case M_IT_NA_1: return 12;
        case M_ME_NA_1: case M_ME_NB_1: return 10;
        case M_ME_ND_1: return 2;
        default: return 12;
    }
}

static DataObject* boolean_control_object(DataAttribute* attribute)
{
    if (!attribute || DataAttribute_getType(attribute) != IEC61850_BOOLEAN) return NULL;
    ModelNode* parent = ModelNode_getParent((ModelNode*)attribute);
    if (!parent || strcmp(ModelNode_getName(parent), "Oper") ||
        strcmp(ModelNode_getName((ModelNode*)attribute), "ctlVal"))
        return NULL;
    ModelNode* object = ModelNode_getParent(parent);
    return object && object->modelType == DataObjectModelType ? (DataObject*)object : NULL;
}

static bool add_local_control(Iec60870Bridge* bridge, const char* path, int remote_point, int type)
{
    if (!bridge->ctx->server || !bridge->ctx->mms_bind[0]) return false;
    DataObject* object = boolean_control_object(serverctx_resolve_attribute(bridge->ctx, path));
    if (!object) return false;
    ModelNode* oper = ModelNode_getChild((ModelNode*)object, "Oper");
    const char* fields[] = {"origin", "ctlNum", "T", "Test", "Check"};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        if (!ModelNode_getChild(oper, fields[i])) return false;
    ModelNode* model = ModelNode_getChild((ModelNode*)object, "ctlModel");
    if (!model || model->modelType != DataAttributeModelType) return false;
    int ctl_model = IedServer_getInt32AttributeValue(bridge->ctx->server, (DataAttribute*)model);
    if (ctl_model == CONTROL_MODEL_STATUS_ONLY) ctl_model = CONTROL_MODEL_DIRECT_ENHANCED;
    if (ctl_model < CONTROL_MODEL_DIRECT_NORMAL || ctl_model > CONTROL_MODEL_SBO_ENHANCED) return false;
    for (size_t i = 0; i < bridge->local_control_count; ++i)
        if (bridge->local_controls[i].object == object) return false;
    for (size_t i = 0; i < bridge->ctx->map_binding_count; ++i) {
        const MapBinding* binding = &bridge->ctx->map_bindings[i];
        if (binding->row && !strcasecmp(binding->row->fc, "CO") &&
            (binding->control_object == object || boolean_control_object(binding->attribute) == object))
            return false;
    }
    ModelNode* status = ModelNode_getChild((ModelNode*)object, "stVal");
    ModelNode* quality = ModelNode_getChild((ModelNode*)object, "q");
    ModelNode* timestamp = ModelNode_getChild((ModelNode*)object, "t");
    if (!status || !quality || !timestamp || status->modelType != DataAttributeModelType ||
        quality->modelType != DataAttributeModelType || timestamp->modelType != DataAttributeModelType)
        return false;
    DataAttributeType status_type = DataAttribute_getType((DataAttribute*)status);
    if ((type == C_SC_NA_1 && status_type != IEC61850_BOOLEAN) ||
        (type == C_DC_NA_1 && status_type != IEC61850_CODEDENUM && status_type != IEC61850_ENUMERATED) ||
        DataAttribute_getType((DataAttribute*)quality) != IEC61850_QUALITY ||
        DataAttribute_getType((DataAttribute*)timestamp) != IEC61850_TIMESTAMP)
        return false;
    LocalMmsControl* expanded = realloc(bridge->local_controls,
        (bridge->local_control_count + 1) * sizeof(*expanded));
    if (!expanded) return false;
    bridge->local_controls = expanded;
    expanded[bridge->local_control_count++] = (LocalMmsControl){
        .bridge = bridge, .object = object, .control_model = (DataAttribute*)model,
        .status = (DataAttribute*)status, .quality = (DataAttribute*)quality,
        .timestamp = (DataAttribute*)timestamp, .model = (ControlModel)ctl_model,
        .remote_point = remote_point, .command_type = type,
    };
    return true;
}

static bool load_points(Iec60870Bridge* bridge, const char* path)
{
    FILE* file = fopen(path, "r");
    if (!file) { fprintf(stderr, "IEC 60870: cannot open %s\n", path); return false; }
    char* line = NULL;
    size_t capacity = 0;
    CsvFields header;
    if (getline(&line, &capacity, file) < 0) { fclose(file); free(line); return false; }
    char* header_storage = strdup(line);
    if (!header_storage) { fclose(file); free(line); return false; }
    csv_split(header_storage, &header);
    bool okay = true;
    unsigned line_number = 1;
    while (getline(&line, &capacity, file) >= 0) {
        line_number++;
        CsvFields row;
        csv_split(line, &row);
        if (!row.count || !row.columns[0][0] || row.columns[0][0] == '#') continue;
        if (!enabled(csv_get(&header, &row, "enabled"), true)) continue;
        if (bridge->count >= MAX_IEC_POINTS) { okay = false; break; }
        const char* status_path = csv_get(&header, &row, "iec_status_path");
        const char* control_path = csv_get(&header, &row, "iec_control_path");
        const char* local_control = csv_get(&header, &row, "local_control_path");
        const char* quality_path = csv_get(&header, &row, "iec_quality_path");
        const char* timestamp_path = csv_get(&header, &row, "iec_timestamp_path");
        const char* source_text = csv_get(&header, &row, "source");
        int source = source_id(source_text);
        if (!*source_text && bridge->options.address_map)
            source = bridge->ctx->mapping_loaded ?
                1 : 0;
        if (source < 0) {
            fprintf(stderr, "IEC 60870: unsupported source '%s' at row %u\n", source_text, line_number);
            okay = false;
            break;
        }
        if (source == 1 && !bridge->ctx->modbus_cfg.enabled)
            continue;
        int remote_point = -1;
        unsigned outputs = 0;
        if (source == 2) {
            if (bridge->options.serial101 && enabled(csv_get(&header, &row, "iec101"), true))
                outputs |= MMS_OUTPUT_101;
            if (bridge->options.port104 && enabled(csv_get(&header, &row, "iec104"), true))
                outputs |= MMS_OUTPUT_104;
            if (!outputs) continue;
            if (!bridge->mms || atoi(csv_get(&header, &row, "status_type_id")) == M_ME_ND_1 ||
                (*control_path && !bridge->options.enable_mms_controls)) {
                fprintf(stderr, "IEC 60870: invalid MMS mapping or controls not enabled at row %u\n", line_number);
                okay = false; break;
            }
            if (*control_path && (outputs & MMS_OUTPUT_104) && !bridge->options.bind_address) {
                fprintf(stderr, "IEC 60870: writable MMS rows require --iec104-bind at row %u\n", line_number);
                okay = false; break;
            }
            if (*control_path && !atoi(csv_get(&header, &row, "command_type_id"))) {
                fprintf(stderr, "IEC 60870: MMS control needs command_type_id at row %u\n", line_number);
                okay = false; break;
            }
        } else if (!bridge->ctx->server) {
            fprintf(stderr, "IEC 60870: local model required at row %u\n", line_number);
            okay = false; break;
        }
        if (*local_control && (source != 2 || !*control_path)) {
            fprintf(stderr, "IEC 60870: local_control_path requires a remote MMS control at row %u\n", line_number);
            okay = false; break;
        }
        for (int profile = 101; profile <= 104; profile += 3) {
            bool use101 = profile == 101;
            bool use104 = profile == 104;
            if (source == 2 && !(outputs & (use101 ? MMS_OUTPUT_101 : MMS_OUTPUT_104)))
                continue;
            if (!enabled(csv_get(&header, &row, profile == 101 ? "iec101" : "iec104"), true))
                continue;
            if (bridge->count >= MAX_IEC_POINTS) { okay = false; break; }
            int ca = 0, ioa = 0;
            if (!csv_address(profile_address(&header, &row, profile == 101 ? "iec101_ca" : "iec104_ca", "common_address"), 65535, &ca) ||
                !csv_address(profile_address(&header, &row, profile == 101 ? "iec101_ioa" : "iec104_ioa", "ioa"), 16777215, &ioa)) {
                fprintf(stderr, "IEC 60870: invalid CA/IOA at row %u\n", line_number);
                okay = false; break;
            }
            int status_type = atoi(csv_get(&header, &row, "status_type_id"));
            int base_status_type = status_base_type(status_type);
            int command_type = atoi(csv_get(&header, &row, "command_type_id"));
            int object_size = largest_payload_size(status_type);
            if ((bridge->options.serial101 && use101 &&
                 2 + bridge->options.cot_len101 + bridge->options.ca_len101 +
                 bridge->options.ioa_len101 + object_size > bridge->options.max_asdu101) ||
                (bridge->options.port104 && use104 &&
                 2 + bridge->options.cot_len104 + bridge->options.ca_len104 +
                 bridge->options.ioa_len104 + object_size > bridge->options.max_asdu104)) {
                fprintf(stderr, "IEC 60870: row %u exceeds configured maximum ASDU size\n", line_number);
                okay = false; break;
            }
            if ((bridge->options.serial101 && use101 &&
                 (ca >= (1 << (8 * bridge->options.ca_len101)) ||
                  ioa >= (1 << (8 * bridge->options.ioa_len101)))) ||
                (bridge->options.port104 && use104 &&
                 (ca >= (1 << (8 * bridge->options.ca_len104)) ||
                  ioa >= (1 << (8 * bridge->options.ioa_len104))))) {
                fprintf(stderr, "IEC 60870: row %u CA=%d IOA=%d exceeds enabled protocol address length\n",
                        line_number, ca, ioa);
                okay = false; break;
            }
            const char* scale_text = csv_get(&header, &row, "scale");
            double scale = *scale_text ? strtod(scale_text, NULL) : 1.0;
            if (!*status_path || strlen(status_path) >= sizeof(((IecPoint*)0)->status_path) ||
                strlen(control_path) >= sizeof(((IecPoint*)0)->control_path) ||
                strlen(quality_path) >= sizeof(((IecPoint*)0)->quality_path) ||
                strlen(timestamp_path) >= sizeof(((IecPoint*)0)->timestamp_path) ||
                ca < 1 || ca > 65535 || ioa < 1 || ioa > 16777215 ||
                !status_type_supported(status_type) || !isfinite(scale) || scale == 0 ||
                ((base_status_type == M_ME_NA_1 || base_status_type == M_ME_ND_1) &&
                 (!*scale_text || scale <= 0)) ||
                (command_type && command_type != C_SC_NA_1 && command_type != C_DC_NA_1) ||
                (command_type && (!*control_path || source == 0)) ||
                (command_type == C_SC_NA_1 && base_status_type != M_SP_NA_1) ||
                (command_type == C_DC_NA_1 && base_status_type != M_DP_NA_1)) {
                fprintf(stderr, "IEC 60870: invalid point map row %u\n", line_number);
                okay = false; break;
            }
            for (size_t i = 0; i < bridge->count; ++i) {
                IecPoint* other = &bridge->points[i];
                if (other->ca == ca && other->ioa == ioa &&
                    ((use101 && other->use101) || (use104 && other->use104))) {
                    fprintf(stderr, "IEC 60870: duplicate CA/IOA at row %u\n", line_number);
                    okay = false; break;
                }
            }
            if (!okay) break;
            IecPoint* expanded = realloc(bridge->points, (bridge->count + 1) * sizeof(*expanded));
            if (!expanded) { okay = false; break; }
            bridge->points = expanded;
            IecPoint* point = &bridge->points[bridge->count];
            memset(point, 0, sizeof(*point));
            snprintf(point->status_path, sizeof(point->status_path), "%s", status_path);
            snprintf(point->control_path, sizeof(point->control_path), "%s", control_path);
            snprintf(point->quality_path, sizeof(point->quality_path), "%s", quality_path);
            snprintf(point->timestamp_path, sizeof(point->timestamp_path), "%s", timestamp_path);
            point->ca = ca; point->ioa = ioa; point->source = source;
            point->status_type = status_type; point->command_type = command_type;
            point->use101 = use101; point->use104 = use104; point->scale = scale;
            point->remote_point = -1;
            if (source == 2) {
                MmsPointType type = base_status_type == M_SP_NA_1 ? MMS_POINT_BOOL :
                    base_status_type == M_BO_NA_1 ? MMS_POINT_BITS :
                    base_status_type == M_DP_NA_1 ? MMS_POINT_DOUBLE :
                    (base_status_type == M_ST_NA_1 ||
                     base_status_type == M_IT_NA_1) ? MMS_POINT_INTEGER : MMS_POINT_NUMBER;
                bool new_remote_point = remote_point < 0;
                if (new_remote_point)
                    remote_point = mms_site_add(bridge->mms, csv_get(&header, &row, "ied_alias"),
                        csv_get(&header, &row, "remote_fc"), status_path, quality_path, timestamp_path,
                        type, outputs);
                if (remote_point < 0) {
                    fprintf(stderr, "IEC 60870: invalid MMS source, reference or FC at row %u\n", line_number);
                    okay = false; break;
                }
                if (command_type && new_remote_point &&
                    !mms_site_configure_control(bridge->mms, remote_point, control_path)) {
                    fprintf(stderr, "IEC 60870: duplicate or unauthorized MMS control, or missing status quality at row %u\n",
                            line_number);
                    okay = false; break;
                }
                if (new_remote_point && *local_control &&
                    !add_local_control(bridge, local_control, remote_point, command_type)) {
                    fprintf(stderr, "IEC 60870: invalid or conflicting local MMS control at row %u\n", line_number);
                    okay = false; break;
                }
                point->require_select = enabled(csv_get(&header, &row, "iec_require_select"), true);
                point->remote_point = remote_point;
                bridge->mms_routes[use101 ? 0 : 1][remote_point] = ++bridge->count;
                continue;
            }
            point->status = serverctx_resolve_attribute(bridge->ctx, point->status_path);
            if (!point->status) { fprintf(stderr, "IEC 60870: unresolved %s\n", point->status_path); okay = false; break; }
            MmsValue* initial = IedServer_getAttributeValue(bridge->ctx->server, point->status);
            MmsType value_type = initial ? MmsValue_getType(initial) : MMS_DATA_ACCESS_ERROR;
            bool value_type_ok = base_status_type == M_SP_NA_1 ? value_type == MMS_BOOLEAN :
                base_status_type == M_BO_NA_1 ?
                    (value_type == MMS_BIT_STRING || value_type == MMS_INTEGER || value_type == MMS_UNSIGNED) :
                base_status_type == M_DP_NA_1 ?
                    (value_type == MMS_INTEGER || value_type == MMS_UNSIGNED ||
                     (value_type == MMS_BIT_STRING && MmsValue_getBitStringSize(initial) == 2)) :
                base_status_type == M_ST_NA_1 || base_status_type == M_IT_NA_1 ?
                    (value_type == MMS_INTEGER || value_type == MMS_UNSIGNED) :
                    (value_type == MMS_INTEGER || value_type == MMS_UNSIGNED || value_type == MMS_FLOAT);
            if (!value_type_ok) {
                fprintf(stderr, "IEC 60870: incompatible status type for %s\n", point->status_path);
                okay = false; break;
            }
            if (*quality_path) {
                point->quality_attribute = serverctx_resolve_attribute(bridge->ctx, quality_path);
                MmsValue* quality_value = point->quality_attribute ?
                    IedServer_getAttributeValue(bridge->ctx->server, point->quality_attribute) : NULL;
                if (!quality_value || MmsValue_getType(quality_value) != MMS_BIT_STRING) {
                    fprintf(stderr, "IEC 60870: incompatible quality path %s\n", quality_path);
                    okay = false; break;
                }
            }
            if (*timestamp_path) {
                point->timestamp_attribute = serverctx_resolve_attribute(bridge->ctx, timestamp_path);
                MmsValue* time_value = point->timestamp_attribute ?
                    IedServer_getAttributeValue(bridge->ctx->server, point->timestamp_attribute) : NULL;
                if (!time_value || MmsValue_getType(time_value) != MMS_UTC_TIME) {
                    fprintf(stderr, "IEC 60870: incompatible timestamp path %s\n", timestamp_path);
                    okay = false; break;
                }
            }
            if (command_type && source > 0) {
                bool found = false;
                for (size_t j = 0; j < bridge->ctx->map_binding_count; ++j) {
                    MapBinding* binding = &bridge->ctx->map_bindings[j];
                    if (binding->row && !strcmp(binding->row->iec_path, control_path) &&
                        !strcasecmp(binding->row->fc, "CO")) { found = true; break; }
                }
                if (!found) { fprintf(stderr, "IEC 60870: no control binding for %s\n", control_path); okay = false; break; }
            }
            bridge->count++;
        }
        if (!okay) break;
    }
    free(header_storage); free(line); fclose(file);
    return okay && bridge->count > 0;
}

static bool read_point(Iec60870Bridge* bridge, IecPoint* point,
                       double* value, QualityDescriptor* quality, uint64_t* timestamp_ms)
{
    if (point->remote_point >= 0) {
        MmsSample sample = {0};
        bool available = mms_site_sample(bridge->mms, point->remote_point, &sample);
        *value = sample.value;
        *quality = sample.quality;
        *timestamp_ms = sample.time_ms;
        return available;
    }
    bool okay = false;
    *quality = IEC60870_QUALITY_INVALID;
    *value = 0;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    *timestamp_ms = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    IedServer_lockDataModel(bridge->ctx->server);
    MmsValue* mms = IedServer_getAttributeValue(bridge->ctx->server, point->status);
    if (mms) {
        switch (MmsValue_getType(mms)) {
            case MMS_BOOLEAN: *value = MmsValue_getBoolean(mms) ? 1 : 0; okay = true; break;
            case MMS_INTEGER: *value = MmsValue_toInt64(mms); okay = true; break;
            case MMS_UNSIGNED: *value = MmsValue_toUint32(mms); okay = true; break;
            case MMS_BIT_STRING:
                *value = status_base_type(point->status_type) == M_DP_NA_1 ?
                    (double)Dbpos_fromMmsValue(mms) : (double)MmsValue_getBitStringAsInteger(mms);
                okay = true; break;
            case MMS_FLOAT: *value = MmsValue_toFloat(mms); okay = true; break;
            default: break;
        }
    }
    if (okay && point->quality_attribute) {
        MmsValue* q_value = IedServer_getAttributeValue(bridge->ctx->server, point->quality_attribute);
        if (!q_value || MmsValue_getType(q_value) != MMS_BIT_STRING) {
            *quality = IEC60870_QUALITY_INVALID;
            okay = false;
        } else {
            Quality q = Quality_fromMmsValue(q_value);
            *quality = IEC60870_QUALITY_GOOD;
            if ((q & 3) != QUALITY_VALIDITY_GOOD) *quality |= IEC60870_QUALITY_INVALID;
            if (q & QUALITY_DETAIL_OVERFLOW) *quality |= IEC60870_QUALITY_OVERFLOW;
            if (q & QUALITY_DETAIL_OLD_DATA) *quality |= IEC60870_QUALITY_NON_TOPICAL;
            if (q & QUALITY_SOURCE_SUBSTITUTED) *quality |= IEC60870_QUALITY_SUBSTITUTED;
            if (q & QUALITY_OPERATOR_BLOCKED) *quality |= IEC60870_QUALITY_BLOCKED;
        }
    }
    if (point->timestamp_attribute) {
        MmsValue* t_value = IedServer_getAttributeValue(bridge->ctx->server, point->timestamp_attribute);
        if (t_value && MmsValue_getType(t_value) == MMS_UTC_TIME)
            *timestamp_ms = MmsValue_getUtcTimeInMs(t_value);
    }
    IedServer_unlockDataModel(bridge->ctx->server);
    if (!isfinite(*value)) okay = false;
    if (!okay) *quality = IEC60870_QUALITY_INVALID;
    else if (!point->quality_attribute) *quality = IEC60870_QUALITY_GOOD;
    return okay;
}

static InformationObject make_object(IecPoint* point, double value, QualityDescriptor quality,
                                     bool timestamped, uint64_t timestamp_ms)
{
    int base_type = status_base_type(point->status_type);
    int wire_type = point->status_type;
    if (timestamped && wire_type == base_type && base_type != M_ME_ND_1)
        wire_type = M_SP_TB_1 + (base_type - M_SP_NA_1) / 2;
    struct sCP24Time2a timestamp24_storage = {{0}};
    CP24Time2a timestamp24 = NULL;
    struct sCP56Time2a timestamp56_storage;
    CP56Time2a timestamp56 = NULL;
    if (wire_type >= M_SP_TA_1 && wire_type <= M_IT_TA_1 && !(wire_type & 1)) {
        timestamp24 = &timestamp24_storage;
        CP24Time2a_setMinute(timestamp24, (int)((timestamp_ms / 60000) % 60));
        CP24Time2a_setSecond(timestamp24, (int)((timestamp_ms / 1000) % 60));
        CP24Time2a_setMillisecond(timestamp24, (int)(timestamp_ms % 1000));
    }
    else if (wire_type >= M_SP_TB_1 && wire_type <= M_IT_TB_1)
        timestamp56 = CP56Time2a_createFromMsTimestamp(&timestamp56_storage, timestamp_ms);
    if ((base_type == M_ME_NA_1 || base_type == M_ME_ND_1) &&
        fabs(value / point->scale) > 1.0) {
        quality |= IEC60870_QUALITY_OVERFLOW;
        value = value < 0 ? -point->scale : point->scale;
    }
    switch (base_type) {
        case M_SP_NA_1:
            if (timestamp24) return (InformationObject)SinglePointWithCP24Time2a_create(NULL, point->ioa, value != 0, quality, timestamp24);
            if (timestamp56) return (InformationObject)SinglePointWithCP56Time2a_create(NULL, point->ioa, value != 0, quality, timestamp56);
            return (InformationObject)SinglePointInformation_create(NULL, point->ioa, value != 0, quality);
        case M_DP_NA_1:
            if (value < 0 || value > 3) quality |= IEC60870_QUALITY_INVALID;
            if (timestamp24) return (InformationObject)DoublePointWithCP24Time2a_create(NULL, point->ioa, value < 0 || value > 3 ? 0 : (DoublePointValue)(int)value, quality, timestamp24);
            if (timestamp56) return (InformationObject)DoublePointWithCP56Time2a_create(NULL, point->ioa, value < 0 || value > 3 ? 0 : (DoublePointValue)(int)value, quality, timestamp56);
            return (InformationObject)DoublePointInformation_create(NULL, point->ioa, value < 0 || value > 3 ? 0 : (DoublePointValue)(int)value, quality);
        case M_ST_NA_1: {
            if (value < -64 || value > 63) quality |= IEC60870_QUALITY_OVERFLOW;
            int step = value < -64 ? -64 : value > 63 ? 63 : (int)lrint(value);
            if (timestamp24) return (InformationObject)StepPositionWithCP24Time2a_create(NULL, point->ioa, step, false, quality, timestamp24);
            if (timestamp56) return (InformationObject)StepPositionWithCP56Time2a_create(NULL, point->ioa, step, false, quality, timestamp56);
            return (InformationObject)StepPositionInformation_create(NULL, point->ioa, step, false, quality);
        }
        case M_BO_NA_1: {
            if (value < 0 || value > UINT32_MAX) quality |= IEC60870_QUALITY_OVERFLOW;
            uint32_t bits = value < 0 ? 0 : value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
            if (timestamp24) return (InformationObject)Bitstring32WithCP24Time2a_createEx(NULL, point->ioa, bits, quality, timestamp24);
            if (timestamp56) return (InformationObject)Bitstring32WithCP56Time2a_createEx(NULL, point->ioa, bits, quality, timestamp56);
            return (InformationObject)BitString32_createEx(NULL, point->ioa, bits, quality);
        }
        case M_ME_NA_1:
            if (timestamp24) return (InformationObject)MeasuredValueNormalizedWithCP24Time2a_create(NULL, point->ioa, (float)(value / point->scale), quality, timestamp24);
            if (timestamp56) return (InformationObject)MeasuredValueNormalizedWithCP56Time2a_create(NULL, point->ioa, (float)(value / point->scale), quality, timestamp56);
            return (InformationObject)MeasuredValueNormalized_create(NULL, point->ioa, (float)(value / point->scale), quality);
        case M_ME_NB_1: {
            if (value < INT16_MIN || value > INT16_MAX) quality |= IEC60870_QUALITY_OVERFLOW;
            int scaled = value < INT16_MIN ? INT16_MIN : value > INT16_MAX ? INT16_MAX : (int)lrint(value);
            if (timestamp24) return (InformationObject)MeasuredValueScaledWithCP24Time2a_create(NULL, point->ioa, scaled, quality, timestamp24);
            if (timestamp56) return (InformationObject)MeasuredValueScaledWithCP56Time2a_create(NULL, point->ioa, scaled, quality, timestamp56);
            return (InformationObject)MeasuredValueScaled_create(NULL, point->ioa, scaled, quality);
        }
        case M_ME_NC_1:
            if (timestamp24) return (InformationObject)MeasuredValueShortWithCP24Time2a_create(NULL, point->ioa, (float)value, quality, timestamp24);
            if (timestamp56) return (InformationObject)MeasuredValueShortWithCP56Time2a_create(NULL, point->ioa, (float)value, quality, timestamp56);
            return (InformationObject)MeasuredValueShort_create(NULL, point->ioa, (float)value, quality);
        case M_ME_ND_1:
            return (InformationObject)MeasuredValueNormalizedWithoutQuality_create(NULL, point->ioa, (float)(value / point->scale));
        case M_IT_NA_1: {
            bool outside = value < INT32_MIN || value > INT32_MAX;
            int32_t total = value < INT32_MIN ? INT32_MIN : value > INT32_MAX ? INT32_MAX : (int32_t)llrint(value);
            BinaryCounterReading counter = BinaryCounterReading_create(NULL, total, 0, outside, false,
                                                                        (quality & IEC60870_QUALITY_INVALID) != 0);
            InformationObject object = timestamp24 ?
                (InformationObject)IntegratedTotalsWithCP24Time2a_create(NULL, point->ioa, counter, timestamp24) :
                timestamp56 ? (InformationObject)IntegratedTotalsWithCP56Time2a_create(NULL, point->ioa, counter, timestamp56) :
                (InformationObject)IntegratedTotals_create(NULL, point->ioa, counter);
            BinaryCounterReading_destroy(counter);
            return object;
        }
        default: return NULL;
    }
}

static CS101_ASDU sample_asdu(Iec60870Bridge* bridge, IecPoint* point, bool is101,
                              CS101_CauseOfTransmission cot, int oa,
                              double value, QualityDescriptor quality, uint64_t timestamp_ms)
{
    CS101_AppLayerParameters parameters = is101 ? CS101_Slave_getAppLayerParameters(bridge->slave101)
                                               : CS104_Slave_getAppLayerParameters(bridge->slave104);
    if (!parameters) return NULL;
    CS101_ASDU asdu = CS101_ASDU_create(parameters, false, cot, oa, point->ca, false, false);
    if (!asdu) return NULL;
    InformationObject object = make_object(point, value, quality, cot == CS101_COT_SPONTANEOUS, timestamp_ms);
    if (!object || !CS101_ASDU_addInformationObject(asdu, object)) {
        if (object) InformationObject_destroy(object);
        CS101_ASDU_destroy(asdu);
        return NULL;
    }
    InformationObject_destroy(object);
    return asdu;
}

static CS101_ASDU point_asdu(Iec60870Bridge* bridge, IecPoint* point, bool is101,
                            CS101_CauseOfTransmission cot, int oa)
{
    double value;
    QualityDescriptor quality;
    uint64_t timestamp_ms;
    bool available = read_point(bridge, point, &value, &quality, &timestamp_ms);
    if (!available && status_base_type(point->status_type) == M_ME_ND_1) return NULL;
    return sample_asdu(bridge, point, is101, cot, oa, value, quality, timestamp_ms);
}

static bool interrogation(void* parameter, IMasterConnection connection, CS101_ASDU request, uint8_t qoi)
{
    Iec60870Bridge* bridge = parameter;
    bool is101 = bridge->slave101 &&
        IMasterConnection_getApplicationLayerParameters(connection) == CS101_Slave_getAppLayerParameters(bridge->slave101);
    int ca = CS101_ASDU_getCA(request);
    fprintf(stderr, "IEC %s: GI received CA=%d QOI=%u\n", is101 ? "101" : "104", ca, qoi);
    if (qoi != 20) {
        fprintf(stderr, "IEC %s: GI CA=%d rejected (only station QOI=20 is supported)\n",
                is101 ? "101" : "104", ca);
        IMasterConnection_sendACT_CON(connection, request, true);
        return true;
    }
    bool found_ca = false;
    for (size_t i = 0; i < bridge->count; ++i)
        if (bridge->points[i].ca == ca &&
            (is101 ? bridge->points[i].use101 : bridge->points[i].use104)) found_ca = true;
    if (!found_ca) {
        fprintf(stderr, "IEC %s: GI CA=%d rejected (no mapped points)\n",
                is101 ? "101" : "104", ca);
        CS101_ASDU_setCOT(request, CS101_COT_UNKNOWN_CA);
        CS101_ASDU_setNegative(request, true);
        IMasterConnection_sendASDU(connection, request);
        return true;
    }
    IMasterConnection_sendACT_CON(connection, request, false);
    bool all_sent = true;
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (point->ca != ca || (is101 ? !point->use101 : !point->use104)) continue;
        CS101_ASDU response = point_asdu(bridge, point, is101,
                                         CS101_COT_INTERROGATED_BY_STATION, CS101_ASDU_getOA(request));
        if (response) {
            if (!IMasterConnection_sendASDU(connection, response)) all_sent = false;
            CS101_ASDU_destroy(response);
        } else all_sent = false;
        if (!all_sent) break;
    }
    if (!all_sent) CS101_ASDU_setNegative(request, true);
    IMasterConnection_sendACT_TERM(connection, request);
    fprintf(stderr, "IEC %s: GI CA=%d %s; ACT_TERM sent\n",
            is101 ? "101" : "104", ca, all_sent ? "complete" : "incomplete");
    return true;
}

static bool read_handler(void* parameter, IMasterConnection connection, CS101_ASDU request, int ioa)
{
    Iec60870Bridge* bridge = parameter;
    bool is101 = bridge->slave101 &&
        IMasterConnection_getApplicationLayerParameters(connection) == CS101_Slave_getAppLayerParameters(bridge->slave101);
    fprintf(stderr, "IEC %s: read received CA=%d IOA=%d\n", is101 ? "101" : "104",
            CS101_ASDU_getCA(request), ioa);
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (point->ca != CS101_ASDU_getCA(request) || point->ioa != ioa ||
            (is101 ? !point->use101 : !point->use104)) continue;
        CS101_ASDU response = point_asdu(bridge, point, is101, CS101_COT_REQUEST, CS101_ASDU_getOA(request));
        if (response) {
            bool sent = IMasterConnection_sendASDU(connection, response);
            fprintf(stderr, "IEC %s: read CA=%d IOA=%d %s\n", is101 ? "101" : "104",
                    point->ca, ioa, sent ? "response sent" : "response send failed");
            CS101_ASDU_destroy(response);
        }
        return true;
    }
    fprintf(stderr, "IEC %s: read CA=%d IOA=%d rejected (unmapped)\n",
            is101 ? "101" : "104", CS101_ASDU_getCA(request), ioa);
    CS101_ASDU_setCOT(request, CS101_COT_UNKNOWN_IOA);
    CS101_ASDU_setNegative(request, true);
    IMasterConnection_sendASDU(connection, request);
    return true;
}

static bool command_handler(void* parameter, IMasterConnection connection, CS101_ASDU request)
{
    Iec60870Bridge* bridge = parameter;
    bool is101 = bridge->slave101 &&
        IMasterConnection_getApplicationLayerParameters(connection) == CS101_Slave_getAppLayerParameters(bridge->slave101);
    int type = CS101_ASDU_getTypeID(request);
    if (type != C_SC_NA_1 && type != C_DC_NA_1) {
        fprintf(stderr, "IEC %s: ASDU type=%d rejected (unsupported command type)\n",
                is101 ? "101" : "104", type);
        CS101_ASDU_setCOT(request, CS101_COT_UNKNOWN_TYPE_ID);
        CS101_ASDU_setNegative(request, true);
        IMasterConnection_sendASDU(connection, request);
        return true;
    }
    if (CS101_ASDU_getCOT(request) != CS101_COT_ACTIVATION ||
        CS101_ASDU_getNumberOfElements(request) != 1) {
        fprintf(stderr, "IEC %s: command type=%d CA=%d rejected (COT=%d elements=%d)\n",
                is101 ? "101" : "104", type, CS101_ASDU_getCA(request),
                CS101_ASDU_getCOT(request), CS101_ASDU_getNumberOfElements(request));
        CS101_ASDU_setCOT(request, CS101_COT_UNKNOWN_COT);
        CS101_ASDU_setNegative(request, true);
        IMasterConnection_sendASDU(connection, request);
        return true;
    }
    InformationObject object = CS101_ASDU_getElement(request, 0);
    if (!object) return true;
    int ioa = InformationObject_getObjectAddress(object);
    bool select = type == C_SC_NA_1 ? SingleCommand_isSelect((SingleCommand)object)
                                    : DoubleCommand_isSelect((DoubleCommand)object);
    int value = type == C_SC_NA_1 ? (SingleCommand_getState((SingleCommand)object) ? 1 : 0)
                                  : (int)DoubleCommand_getState((DoubleCommand)object);
    fprintf(stderr, "IEC %s: command received type=%d CA=%d IOA=%d value=%d select=%d test=%d\n",
            is101 ? "101" : "104", type, CS101_ASDU_getCA(request), ioa, value,
            select, CS101_ASDU_isTest(request));
    if (CS101_ASDU_isTest(request) || (type == C_DC_NA_1 && (value < 1 || value > 2))) {
        fprintf(stderr, "IEC %s: command CA=%d IOA=%d rejected (test or invalid double-point value)\n",
                is101 ? "101" : "104", CS101_ASDU_getCA(request), ioa);
        InformationObject_destroy(object);
        IMasterConnection_sendACT_CON(connection, request, true);
        return true;
    }
    bool accepted = false;
    bool known = false;
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (point->ca != CS101_ASDU_getCA(request) || point->ioa != ioa ||
            point->command_type != type || !point->control_path[0] ||
            (is101 ? !point->use101 : !point->use104)) continue;
        known = true;
        pthread_mutex_lock(&bridge->pending_mutex);
        if (point->selected_connection && monotonic_ms() >= point->selected_deadline_ms)
            point->selected_connection = NULL;
        bool same_selection = point->selected_connection == connection &&
                              point->selected_value == value;
        if (!point->pending_request) {
            if (select) {
                bool ready = point->source == 1 ? bridge->ctx->modbus_bridge != NULL :
                    mms_site_control_ready(bridge->mms, point->remote_point);
                accepted = ready && (!point->selected_connection || same_selection);
                if (accepted) {
                    point->selected_connection = connection;
                    point->selected_value = value;
                    point->selected_deadline_ms = monotonic_ms() + 5000;
                }
            }
            else {
                CS101_ASDU clone = CS101_ASDU_clone(request, NULL);
                bool selection_ok = point->selected_connection ? same_selection : !point->require_select;
                if (clone && selection_ok) {
                    if (point->source == 1)
                        accepted = modbus_bridge_command(bridge->ctx, point->control_path, value);
                    else if (point->source == 2) {
                        point->command_ticket = mms_site_command(bridge->mms, point->remote_point,
                            value, (unsigned)bridge->options.command_timeout_ms);
                        accepted = point->command_ticket != 0;
                    }
                    if (accepted) {
                        point->selected_connection = NULL;
                        point->pending_request = clone;
                        point->pending_connection = connection;
                        point->pending_target = value;
                        point->pending_deadline_ms = monotonic_ms() + bridge->options.command_timeout_ms;
                    } else CS101_ASDU_destroy(clone);
                }
                else if (clone) CS101_ASDU_destroy(clone);
            }
        }
        pthread_mutex_unlock(&bridge->pending_mutex);
        break;
    }
    InformationObject_destroy(object);
    if (!known) {
        fprintf(stderr, "IEC %s: command CA=%d IOA=%d rejected (no writable mapping for type=%d)\n",
                is101 ? "101" : "104", CS101_ASDU_getCA(request), ioa, type);
        CS101_ASDU_setCOT(request, CS101_COT_UNKNOWN_IOA);
        CS101_ASDU_setNegative(request, true);
        IMasterConnection_sendASDU(connection, request);
        return true;
    }
    fprintf(stderr, "IEC %s: command CA=%d IOA=%d %s %s; sending %s ACT_CON\n",
            is101 ? "101" : "104", CS101_ASDU_getCA(request), ioa,
            select ? "select" : "execute", accepted ? "accepted" : "rejected",
            accepted ? "positive" : "negative");
    IMasterConnection_sendACT_CON(connection, request, !accepted);
    /* ACT_TERM follows confirmed feedback (or a negative timeout), not enqueue. */
    return true;
}

static void connection_event(void* parameter, IMasterConnection connection,
                             CS104_PeerConnectionEvent event)
{
    const char* label = event == CS104_CON_EVENT_CONNECTION_OPENED ? "connected" :
                        event == CS104_CON_EVENT_ACTIVATED ? "STARTDT activated" :
                        event == CS104_CON_EVENT_DEACTIVATED ? "deactivated" : "disconnected";
    fprintf(stderr, "IEC 104: client %s\n", label);
    if (event != CS104_CON_EVENT_CONNECTION_CLOSED &&
        event != CS104_CON_EVENT_DEACTIVATED) return;
    Iec60870Bridge* bridge = parameter;
    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (point->pending_connection == connection) {
            if (point->remote_point >= 0)
                mms_site_cancel_command(bridge->mms, point->remote_point, point->command_ticket);
            CS101_ASDU_destroy(point->pending_request);
            point->pending_request = NULL;
            point->pending_connection = NULL;
        }
        if (point->selected_connection == connection) point->selected_connection = NULL;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
}

static void serial_link_state(void* parameter, int address, LinkLayerState state)
{
    (void)address;
    if (state != LL_STATE_ERROR && state != LL_STATE_IDLE) return;
    Iec60870Bridge* bridge = parameter;
    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (!point->use101) continue;
        point->selected_connection = NULL;
        if (!point->pending_request) continue;
        if (point->remote_point >= 0)
            mms_site_cancel_command(bridge->mms, point->remote_point, point->command_ticket);
        CS101_ASDU_destroy(point->pending_request);
        point->pending_request = NULL;
        point->pending_connection = NULL;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
}

Iec60870Bridge* iec60870_bridge_create(ServerCtx* ctx, const Iec60870Options* options)
{
    if (!options || (!options->port104 && !options->serial101)) return NULL;
    const char* map = options->point_map ? options->point_map : options->address_map;
    if (!map) { fprintf(stderr, "IEC 60870: --point-map or --iec60870-map is required\n"); return NULL; }
    Iec60870Bridge* bridge = calloc(1, sizeof(*bridge));
    if (!bridge) return NULL;
    bridge->ctx = ctx;
    bridge->options = *options;
    if (pthread_mutex_init(&bridge->pending_mutex, NULL) != 0) { free(bridge); return NULL; }
    bridge->mutex_ready = true;
    if (options->mms_sources) {
        if (options->redundancy_mode104) {
            fprintf(stderr, "MMS sources require IEC 104 single redundancy-group mode\n");
            iec60870_bridge_destroy(bridge);
            return NULL;
        }
        bridge->mms = mms_site_create(options->mms_sources, map);
        if (!bridge->mms) { iec60870_bridge_destroy(bridge); return NULL; }
    }
    if (!load_points(bridge, map)) { iec60870_bridge_destroy(bridge); return NULL; }
    bool remote = false;
    for (size_t i = 0; i < bridge->count; ++i) remote |= bridge->points[i].remote_point >= 0;
    if (bridge->mms && !remote) {
        fprintf(stderr, "IEC 60870: no enabled MMS source rows for configured outputs\n");
        iec60870_bridge_destroy(bridge);
        return NULL;
    }
    return bridge;
}

static ControlHandlerResult local_mms_operate(ControlAction action, void* parameter,
                                             MmsValue* value, bool test)
{
    LocalMmsControl* control = parameter;
    Iec60870Bridge* bridge = control->bridge;
    if (test || !value || MmsValue_getType(value) != MMS_BOOLEAN) return CONTROL_RESULT_FAILED;
    ClientConnection connection = ControlAction_getClientConnection(action);
    if (!connection) return CONTROL_RESULT_FAILED;
    int ctl_num = ControlAction_getCtlNum(action);
    ControlHandlerResult result = CONTROL_RESULT_FAILED;
    pthread_mutex_lock(&bridge->pending_mutex);
    if (control->ticket && (connection != control->owner || ctl_num != control->ctl_num)) {
        ControlAction_setAddCause(action, ADD_CAUSE_COMMAND_ALREADY_IN_EXECUTION);
    } else {
        if (!control->ticket) {
            bool on = MmsValue_getBoolean(value);
            int target = control->command_type == C_DC_NA_1 ? (on ? 2 : 1) : (on ? 1 : 0);
            control->ticket = mms_site_command(bridge->mms, control->remote_point, target,
                                               (unsigned)bridge->options.command_timeout_ms);
            control->owner = connection;
            control->ctl_num = ctl_num;
        }
        if (control->ticket) {
            int state = mms_site_command_result(bridge->mms, control->remote_point, control->ticket);
            result = state > 0 ? CONTROL_RESULT_OK : state < 0 ? CONTROL_RESULT_FAILED : CONTROL_RESULT_WAITING;
            if (state) control->ticket = 0;
        }
        if (result == CONTROL_RESULT_FAILED) ControlAction_setAddCause(action, ADD_CAUSE_BLOCKED_BY_PROCESS);
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
    return result;
}

static void mirror_local_readback(Iec60870Bridge* bridge)
{
    for (size_t i = 0; i < bridge->local_control_count; ++i) {
        LocalMmsControl* control = &bridge->local_controls[i];
        MmsSample sample = {0};
        mms_site_sample(bridge->mms, control->remote_point, &sample);
        MmsSample old = control->last_sample;
        if (control->seen && old.available == sample.available && old.value == sample.value &&
            old.quality == sample.quality && old.time_ms == sample.time_ms) continue;
        Quality quality = sample.available && !(sample.quality & IEC60870_QUALITY_INVALID) ?
            QUALITY_VALIDITY_GOOD : QUALITY_VALIDITY_INVALID;
        if (sample.quality & IEC60870_QUALITY_NON_TOPICAL) quality |= QUALITY_DETAIL_OLD_DATA;
        if (sample.quality & IEC60870_QUALITY_SUBSTITUTED) quality |= QUALITY_SOURCE_SUBSTITUTED;
        if (sample.quality & IEC60870_QUALITY_BLOCKED) quality |= QUALITY_OPERATOR_BLOCKED;
        IedServer server = bridge->ctx->server;
        IedServer_lockDataModel(server);
        if (sample.available) {
            if (control->command_type == C_SC_NA_1)
                IedServer_updateBooleanAttributeValue(server, control->status, sample.value != 0);
            else if (sample.value >= 0 && sample.value <= 3) {
                if (DataAttribute_getType(control->status) == IEC61850_CODEDENUM)
                    IedServer_updateDbposValue(server, control->status, (Dbpos)(int)sample.value);
                else IedServer_updateInt32AttributeValue(server, control->status, (int)sample.value);
            }
            IedServer_updateUTCTimeAttributeValue(server, control->timestamp, sample.time_ms);
        }
        IedServer_updateQuality(server, control->quality, quality);
        IedServer_unlockDataModel(server);
        control->last_sample = sample;
        control->seen = true;
    }
}

static void local_mms_connection(IedServer server, ClientConnection connection, bool connected, void* parameter)
{
    (void)server;
    if (connected) return;
    Iec60870Bridge* bridge = parameter;
    pthread_mutex_lock(&bridge->pending_mutex);
    for (size_t i = 0; i < bridge->local_control_count; ++i) {
        LocalMmsControl* control = &bridge->local_controls[i];
        if (!control->ticket || control->owner != connection) continue;
        mms_site_cancel_command(bridge->mms, control->remote_point, control->ticket);
        control->ticket = 0;
        control->owner = NULL;
    }
    pthread_mutex_unlock(&bridge->pending_mutex);
}

bool iec60870_bridge_start(Iec60870Bridge* bridge)
{
    if (!bridge) return true;
    if (bridge->options.port104) {
        int queue_size = (int)bridge->count + 16;
        if (queue_size < 128) queue_size = 128;
        bridge->queue104_capacity = bridge->options.low_queue104 ? bridge->options.low_queue104 : queue_size;
        bridge->slave104 = CS104_Slave_create(
            bridge->queue104_capacity,
            bridge->options.high_queue104 ? bridge->options.high_queue104 : queue_size);
        if (!bridge->slave104) return false;
        CS101_AppLayerParameters app104 = CS104_Slave_getAppLayerParameters(bridge->slave104);
        app104->sizeOfCOT = bridge->options.cot_len104;
        app104->sizeOfCA = bridge->options.ca_len104;
        app104->sizeOfIOA = bridge->options.ioa_len104;
        app104->originatorAddress = bridge->options.oa104;
        app104->maxSizeOfASDU = bridge->options.max_asdu104;
        CS104_APCIParameters apci = CS104_Slave_getConnectionParameters(bridge->slave104);
        apci->k = bridge->options.k104; apci->w = bridge->options.w104;
        apci->t0 = bridge->options.t0_104; apci->t1 = bridge->options.t1_104;
        apci->t2 = bridge->options.t2_104; apci->t3 = bridge->options.t3_104;
        CS104_Slave_setMaxOpenConnections(bridge->slave104, bridge->options.max_connections104);
        CS104_Slave_setServerMode(bridge->slave104,
            bridge->options.redundancy_mode104 ? CS104_MODE_CONNECTION_IS_REDUNDANCY_GROUP :
                                                 CS104_MODE_SINGLE_REDUNDANCY_GROUP);
        CS104_Slave_setLocalAddress(bridge->slave104, bridge->options.bind_address ? bridge->options.bind_address : "0.0.0.0");
        CS104_Slave_setLocalPort(bridge->slave104, bridge->options.port104);
        CS104_Slave_setInterrogationHandler(bridge->slave104, interrogation, bridge);
        CS104_Slave_setReadHandler(bridge->slave104, read_handler, bridge);
        CS104_Slave_setASDUHandler(bridge->slave104, command_handler, bridge);
        CS104_Slave_setConnectionEventHandler(bridge->slave104, connection_event, bridge);
        CS104_Slave_start(bridge->slave104);
        if (!CS104_Slave_isRunning(bridge->slave104)) {
            fprintf(stderr, "IEC 104: failed to listen on %s:%d\n",
                    bridge->options.bind_address ? bridge->options.bind_address : "0.0.0.0",
                    bridge->options.port104);
            return false;
        }
        size_t enabled_points = 0;
        for (size_t i = 0; i < bridge->count; ++i)
            if (bridge->points[i].use104) enabled_points++;
        fprintf(stderr, "IEC 104: listening on %s:%d; mapped points=%zu\n",
                bridge->options.bind_address ? bridge->options.bind_address : "0.0.0.0",
                bridge->options.port104, enabled_points);
    }
    if (bridge->options.serial101) {
        bridge->serial = SerialPort_create(bridge->options.serial101, bridge->options.baud101,
                                           bridge->options.data_bits101, bridge->options.parity101,
                                           bridge->options.stop_bits101);
        if (!bridge->serial || !SerialPort_open(bridge->serial)) return false;
        int queue_size = (int)bridge->count + 16;
        if (queue_size < 64) queue_size = 64;
        struct sLinkLayerParameters link101 = {
            .addressLength = bridge->options.link_address_len101,
            .timeoutForAck = bridge->options.ack_timeout_ms101,
            .timeoutRepeat = bridge->options.repeat_timeout_ms101,
            .timeoutLinkState = bridge->options.link_state_timeout_ms101,
            .useSingleCharACK = bridge->options.single_char_ack101
        };
        struct sCS101_AppLayerParameters app101 = {
            .sizeOfTypeId = 1, .sizeOfVSQ = 1,
            .sizeOfCOT = bridge->options.cot_len101,
            .originatorAddress = bridge->options.oa101,
            .sizeOfCA = bridge->options.ca_len101,
            .sizeOfIOA = bridge->options.ioa_len101,
            .maxSizeOfASDU = bridge->options.max_asdu101
        };
        bridge->slave101 = CS101_Slave_createEx(bridge->serial, &link101, &app101,
                                                bridge->options.balanced101 ? IEC60870_LINK_LAYER_BALANCED
                                                                             : IEC60870_LINK_LAYER_UNBALANCED,
                                                bridge->options.class1_queue101 ? bridge->options.class1_queue101 : queue_size,
                                                bridge->options.class2_queue101 ? bridge->options.class2_queue101 : queue_size);
        if (!bridge->slave101) return false;
        CS101_Slave_setLinkLayerAddress(bridge->slave101, bridge->options.link_address101);
        CS101_Slave_setLinkLayerAddressOtherStation(bridge->slave101, bridge->options.link_address101);
        CS101_Slave_setInterrogationHandler(bridge->slave101, interrogation, bridge);
        CS101_Slave_setReadHandler(bridge->slave101, read_handler, bridge);
        CS101_Slave_setASDUHandler(bridge->slave101, command_handler, bridge);
        CS101_Slave_setLinkLayerStateChanged(bridge->slave101, serial_link_state, bridge);
        CS101_Slave_start(bridge->slave101);
    }
    if (bridge->mms && !mms_site_start(bridge->mms)) return false;
    if (bridge->local_control_count) {
        for (size_t i = 0; i < bridge->local_control_count; ++i) {
            LocalMmsControl* control = &bridge->local_controls[i];
            IedServer_updateInt32AttributeValue(bridge->ctx->server, control->control_model, control->model);
            IedServer_updateCtlModel(bridge->ctx->server, control->object, control->model);
            IedServer_setControlHandler(bridge->ctx->server, control->object, local_mms_operate, control);
        }
        IedServer_setConnectionIndicationHandler(bridge->ctx->server, local_mms_connection, bridge);
        bridge->local_handlers_installed = true;
        mirror_local_readback(bridge);
    }
    return true;
}

static void flush_mms_events(Iec60870Bridge* bridge, bool is101)
{
    if (is101 ? !bridge->slave101 : !bridge->slave104) return;
    unsigned output = is101 ? MMS_OUTPUT_101 : MMS_OUTPUT_104;
    for (unsigned i = 0; i < 64; ++i) {
        if (is101 ? CS101_Slave_isClass1QueueFull(bridge->slave101) :
            CS104_Slave_getNumberOfQueueEntries(bridge->slave104, NULL) >= bridge->queue104_capacity)
            break;
        MmsEvent event;
        if (!mms_site_next(bridge->mms, output, &event)) break;
        if (event.point < 0 || event.point >= MAX_IEC_POINTS) break;
        size_t route = bridge->mms_routes[is101 ? 0 : 1][event.point];
        if (!route || route > bridge->count) break;
        IecPoint* point = &bridge->points[route - 1];
        CS101_ASDU asdu = sample_asdu(bridge, point, is101, CS101_COT_SPONTANEOUS,
            is101 ? bridge->options.oa101 : bridge->options.oa104,
            event.sample.value, event.sample.quality, event.sample.time_ms);
        if (!asdu) break;
        if (is101) CS101_Slave_enqueueUserDataClass1(bridge->slave101, asdu);
        else CS104_Slave_enqueueASDU(bridge->slave104, asdu);
        CS101_ASDU_destroy(asdu);
        if (!mms_site_handoff(bridge->mms, event.id, output)) break;
    }
}

/* The library ACT_TERM helper always clears the negative flag. */
static void terminate_command(IecPoint* point, bool success)
{
    CS101_ASDU_setCOT(point->pending_request, CS101_COT_ACTIVATION_TERMINATION);
    CS101_ASDU_setNegative(point->pending_request, !success);
    IMasterConnection_sendASDU(point->pending_connection, point->pending_request);
    CS101_ASDU_destroy(point->pending_request);
    point->pending_request = NULL;
    point->pending_connection = NULL;
    point->command_ticket = 0;
}

void iec60870_bridge_poll(Iec60870Bridge* bridge)
{
    if (!bridge) return;
    if (bridge->mms) {
        flush_mms_events(bridge, true);
        flush_mms_events(bridge, false);
        mms_site_tick(bridge->mms);
        mirror_local_readback(bridge);
    }
    uint64_t now_ms = monotonic_ms();
    if (now_ms - bridge->last_poll_ms < (uint64_t)bridge->options.scan_interval_ms) return;
    bridge->last_poll_ms = now_ms;
    for (size_t i = 0; i < bridge->count; ++i) {
        IecPoint* point = &bridge->points[i];
        if (point->remote_point >= 0) {
            pthread_mutex_lock(&bridge->pending_mutex);
            if (point->pending_request) {
                int result = mms_site_command_result(bridge->mms, point->remote_point, point->command_ticket);
                if (result) terminate_command(point, result > 0);
            }
            pthread_mutex_unlock(&bridge->pending_mutex);
            continue;
        }
        double value;
        QualityDescriptor quality;
        uint64_t timestamp_ms;
        read_point(bridge, point, &value, &quality, &timestamp_ms);
        pthread_mutex_lock(&bridge->pending_mutex);
        if (point->pending_request &&
            ((point->seen && point->last_value != value && value == point->pending_target &&
              !(quality & IEC60870_QUALITY_INVALID)) ||
             monotonic_ms() >= point->pending_deadline_ms)) {
            bool success = point->seen && point->last_value != value &&
                           value == point->pending_target && !(quality & IEC60870_QUALITY_INVALID);
            fprintf(stderr, "IEC 60870: command CA=%d IOA=%d %s; sending %s ACT_TERM\n",
                    point->ca, point->ioa, success ? "readback confirmed" : "feedback timeout",
                    success ? "positive" : "negative");
            terminate_command(point, success);
        }
        pthread_mutex_unlock(&bridge->pending_mutex);
        bool changed = !point->seen || point->last_value != value || point->last_quality != quality;
        if (!changed && !point->retry101 && !point->retry104) continue;
        bool first = !point->seen;
        point->seen = true;
        point->last_value = value;
        point->last_quality = quality;
        if (first) continue;
        if ((changed || point->retry104) && point->use104 && bridge->slave104) {
            if (bridge->mms && CS104_Slave_getNumberOfQueueEntries(bridge->slave104, NULL) >= bridge->queue104_capacity)
                point->retry104 = true;
            else {
                CS101_ASDU asdu = point_asdu(bridge, point, false, CS101_COT_SPONTANEOUS, bridge->options.oa104);
                if (asdu) { CS104_Slave_enqueueASDU(bridge->slave104, asdu); CS101_ASDU_destroy(asdu); }
                point->retry104 = false;
            }
        }
        if ((changed || point->retry101) && point->use101 && bridge->slave101) {
            if (CS101_Slave_isClass1QueueFull(bridge->slave101)) point->retry101 = true;
            else {
                CS101_ASDU asdu = point_asdu(bridge, point, true, CS101_COT_SPONTANEOUS, bridge->options.oa101);
                if (asdu) { CS101_Slave_enqueueUserDataClass1(bridge->slave101, asdu); CS101_ASDU_destroy(asdu); point->retry101 = false; }
                else point->retry101 = true;
            }
        }
    }
}

void iec60870_bridge_destroy(Iec60870Bridge* bridge)
{
    if (!bridge) return;
    if (bridge->local_handlers_installed) {
        IedServer_setConnectionIndicationHandler(bridge->ctx->server, NULL, NULL);
        for (size_t i = 0; i < bridge->local_control_count; ++i)
            IedServer_setControlHandler(bridge->ctx->server, bridge->local_controls[i].object, NULL, NULL);
    }
    if (bridge->slave101) { CS101_Slave_stop(bridge->slave101); CS101_Slave_destroy(bridge->slave101); }
    if (bridge->serial) { SerialPort_close(bridge->serial); SerialPort_destroy(bridge->serial); }
    if (bridge->slave104) { CS104_Slave_stop(bridge->slave104); CS104_Slave_destroy(bridge->slave104); }
    for (size_t i = 0; i < bridge->count; ++i)
        if (bridge->points[i].pending_request) CS101_ASDU_destroy(bridge->points[i].pending_request);
    mms_site_destroy(bridge->mms);
    if (bridge->mutex_ready) pthread_mutex_destroy(&bridge->pending_mutex);
    free(bridge->local_controls);
    free(bridge->points);
    free(bridge);
}
