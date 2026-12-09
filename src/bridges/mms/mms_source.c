#define _POSIX_C_SOURCE 200809L
#include "mms_source.h"

#include <iec61850_client.h>
#include <iec60870_common.h>
#include <jansson.h>
#include <sqlite3.h>

#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_IEDS 32
#define MAX_POINTS 4096
#define MAX_MEMBERS 4096
#define MAX_EVENTS 16384
#define RECOVERY_TAIL 16384
#define MAX_ENTRY_ID 64
#define MAX_CONTROL_QUEUE 16

typedef enum { COMMAND_IDLE, COMMAND_QUEUED, COMMAND_RUNNING, COMMAND_OK, COMMAND_FAILED } CommandState;

typedef struct {
    uint64_t ticket, deadline;
    int target;
    CommandState state;
    bool abandoned;
} Command;

typedef struct {
    char value[160], quality[160], timestamp[160], control[160];
    Command command;
    FunctionalConstraint fc;
    MmsPointType type;
    unsigned outputs;
    int ied;
    bool alarm;
    int value_member, quality_member, time_member;
    MmsSample current;
} RemotePoint;

typedef struct {
    MmsSite* site;
    char alias[64], host[256], rcb[160];
    int port, poll_ms, timeout_ms;
    pthread_t thread;
    bool started, used, connected, reporting, resync, gap_open, needs_gi;
    bool buffered, sequence_seen, allow_controls;
    uint16_t sequence, next_segment;
    uint32_t conf_rev;
    uint64_t last_report, gaps, reconnects, dropped;
    int member_count;
} Endpoint;

struct MmsSite {
    Endpoint ieds[MAX_IEDS];
    RemotePoint points[MAX_POINTS];
    int count, ied_count, pending_events, journal_fd;
    char *journal, *diagnostics;
    uint64_t signature, next_diagnostics, next_ticket;
    sqlite3* db;
    pthread_mutex_t lock;
    bool mutex_ready;
    atomic_bool stop;
};

static uint64_t now_ms(clockid_t clock)
{
    struct timespec time;
    clock_gettime(clock, &time);
    return (uint64_t)time.tv_sec * 1000 + (uint64_t)time.tv_nsec / 1000000;
}

static MmsSample invalid_sample(void)
{
    return (MmsSample){.time_ms = now_ms(CLOCK_REALTIME),
                       .quality = IEC60870_QUALITY_INVALID | IEC60870_QUALITY_NON_TOPICAL};
}

static bool hash_file(const char* path, uint64_t* hash)
{
    FILE* file = fopen(path, "rb");
    if (!file) return false;
    int byte;
    while ((byte = fgetc(file)) != EOF) {
        *hash ^= (unsigned char)byte;
        *hash *= UINT64_C(1099511628211);
    }
    bool okay = !ferror(file);
    fclose(file);
    return okay;
}

static bool copy_field(char* target, size_t size, const char* value, bool required)
{
    if (!value) return !required;
    if (strlen(value) >= size || (required && !*value)) return false;
    memcpy(target, value, strlen(value) + 1);
    return true;
}

static bool settings_path(json_t* root, const char* key, char** out)
{
    json_t* item = json_object_get(root, key);
    if (!item) return true;
    const char* str = json_string_value(item);
    return str && *str && (*out = strdup(str)) != NULL;
}

static bool same_file(const char* lhs, const char* rhs)
{
    struct stat a, b;
    return lhs && rhs && (!strcmp(lhs, rhs) ||
        (stat(lhs, &a) == 0 && stat(rhs, &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino));
}

MmsSite* mms_site_create(const char* config, const char* mapping)
{
    json_error_t error = {0};
    json_t* root = json_load_file(config, JSON_REJECT_DUPLICATES, &error);
    if (!root) {
        fprintf(stderr, "MMS sources: %s:%d: %s\n", config, error.line, error.text);
        return NULL;
    }
    MmsSite* site = calloc(1, sizeof(*site));
    if (!site) { json_decref(root); return NULL; }
    atomic_init(&site->stop, false);
    site->journal_fd = -1;
    if (pthread_mutex_init(&site->lock, NULL) != 0) goto invalid;
    site->mutex_ready = true;
    site->signature = UINT64_C(14695981039346656037);
    if (!hash_file(config, &site->signature) || (mapping && !hash_file(mapping, &site->signature)) ||
        !settings_path(root, "journal", &site->journal) ||
        !settings_path(root, "diagnostics", &site->diagnostics))
        goto invalid;
    if (same_file(site->journal, config) || same_file(site->journal, mapping) ||
        same_file(site->diagnostics, config) || same_file(site->diagnostics, mapping) ||
        same_file(site->journal, site->diagnostics))
        goto invalid;
    json_t* ieds = json_object_get(root, "ieds");
    if (!json_is_array(ieds) || json_array_size(ieds) == 0 || json_array_size(ieds) > MAX_IEDS)
        goto invalid;
    size_t i;
    json_t* row;
    json_array_foreach(ieds, i, row) {
        Endpoint* endpoint = &site->ieds[i];
        const char *alias, *host, *rcb = NULL;
        endpoint->port = 102; endpoint->poll_ms = 1000; endpoint->timeout_ms = 1500;
        endpoint->site = site;
        if (json_unpack(row, "{s:s,s:s,s?i,s?i,s?i,s?s}", "alias", &alias, "host", &host,
                        "port", &endpoint->port, "poll_ms", &endpoint->poll_ms,
                        "timeout_ms", &endpoint->timeout_ms, "rcb", &rcb) != 0 ||
            !copy_field(endpoint->alias, sizeof(endpoint->alias), alias, true) ||
            !copy_field(endpoint->host, sizeof(endpoint->host), host, true) ||
            !copy_field(endpoint->rcb, sizeof(endpoint->rcb), rcb, false) ||
            endpoint->port < 1 || endpoint->port > 65535 ||
            endpoint->poll_ms < 100 || endpoint->poll_ms > 60000 ||
            endpoint->timeout_ms < 100 || endpoint->timeout_ms > 10000)
            goto invalid;
        json_t* controls = json_object_get(row, "allow_controls");
        if (controls && !json_is_boolean(controls)) goto invalid;
        endpoint->allow_controls = json_is_true(controls);
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(site->ieds[j].alias, endpoint->alias) ||
                (endpoint->rcb[0] && endpoint->port == site->ieds[j].port &&
                 !strcmp(endpoint->host, site->ieds[j].host) &&
                 !strcmp(endpoint->rcb, site->ieds[j].rcb)))
                goto invalid;
        site->ied_count++;
    }
    json_decref(root);
    return site;
invalid:
    fprintf(stderr, "MMS sources: invalid or conflicting settings in %s\n", config);
    json_decref(root);
    mms_site_destroy(site);
    return NULL;
}

int mms_site_add(MmsSite* site, const char* alias, const char* fc, const char* value,
                 const char* quality, const char* timestamp, MmsPointType type, unsigned outputs)
{
    if (!site || site->count == MAX_POINTS || !outputs) return -1;
    int ied = 0;
    while (ied < site->ied_count && strcmp(site->ieds[ied].alias, alias)) ied++;
    if (ied == site->ied_count) return -1;
    RemotePoint* point = &site->points[site->count];
    point->alarm = !strcmp(value, "@comm_lost");
    point->fc = !strcmp(fc, "ST") ? IEC61850_FC_ST : !strcmp(fc, "MX") ? IEC61850_FC_MX : IEC61850_FC_NONE;
    if (!copy_field(point->value, sizeof(point->value), value, true) ||
        !copy_field(point->quality, sizeof(point->quality), quality, false) ||
        !copy_field(point->timestamp, sizeof(point->timestamp), timestamp, false) ||
        (point->alarm && (type != MMS_POINT_BOOL || *quality || *timestamp)) ||
        (!point->alarm && (point->fc == IEC61850_FC_NONE || !strchr(value, '/'))))
        return -1;
    point->ied = ied;
    point->type = type;
    point->outputs = outputs;
    point->value_member = point->quality_member = point->time_member = -1;
    point->current = invalid_sample();
    site->ieds[ied].used = true;
    return site->count++;
}

bool mms_site_configure_control(MmsSite* site, int index, const char* reference)
{
    if (!site || index < 0 || index >= site->count) return false;
    RemotePoint* point = &site->points[index];
    Endpoint* endpoint = &site->ieds[point->ied];
    const char* slash = strchr(reference, '/');
    if (!endpoint->allow_controls || point->alarm || !point->quality[0] || strlen(reference) >= 120 ||
        point->fc != IEC61850_FC_ST || !slash || slash == reference ||
        !strchr(slash + 1, '.') || strpbrk(reference, "$[]()") ||
        strstr(reference, ".Oper") || strstr(reference, ".SBO") ||
        strncmp(point->value, reference, (size_t)(slash - reference + 1)))
        return false;
    for (int i = 0; i < site->count; ++i) {
        RemotePoint* other = &site->points[i];
        Endpoint* peer = &site->ieds[other->ied];
        if (i != index && peer->port == endpoint->port && !strcmp(peer->host, endpoint->host) &&
            !strcmp(other->control, reference))
            return false;
    }
    return copy_field(point->control, sizeof(point->control), reference, true);
}

static bool control_ready(MmsSite* site, int index)
{
    RemotePoint* point = &site->points[index];
    Endpoint* endpoint = &site->ieds[point->ied];
    return !atomic_load(&site->stop) && endpoint->connected && !endpoint->resync &&
           point->control[0] && point->command.state == COMMAND_IDLE &&
           point->current.available &&
           !(point->current.quality & (IEC60870_QUALITY_INVALID | IEC60870_QUALITY_NON_TOPICAL |
                                      IEC60870_QUALITY_SUBSTITUTED | IEC60870_QUALITY_BLOCKED));
}

bool mms_site_control_ready(MmsSite* site, int index)
{
    if (!site || index < 0 || index >= site->count) return false;
    pthread_mutex_lock(&site->lock);
    bool ready = control_ready(site, index);
    pthread_mutex_unlock(&site->lock);
    return ready;
}

uint64_t mms_site_command(MmsSite* site, int index, int target, unsigned timeout_ms)
{
    if (!site || index < 0 || index >= site->count) return 0;
    pthread_mutex_lock(&site->lock);
    RemotePoint* point = &site->points[index];
    uint64_t ticket = 0;
    if (control_ready(site, index) && point->current.value != target &&
        (point->type == MMS_POINT_BOOL ? (target == 0 || target == 1) : (target == 1 || target == 2))) {
        int count = 0;
        for (int i = 0; i < site->count; ++i)
            count += site->points[i].command.state == COMMAND_QUEUED ||
                     site->points[i].command.state == COMMAND_RUNNING;
        if (count < MAX_CONTROL_QUEUE) {
            ticket = ++site->next_ticket;
            point->command = (Command){ .ticket = ticket, .target = target, .state = COMMAND_QUEUED,
                .deadline = now_ms(CLOCK_MONOTONIC) + timeout_ms };
        }
    }
    pthread_mutex_unlock(&site->lock);
    return ticket;
}

/* Cancel queued work. After dispatch, cancellation only stops confirmation and any further action. */
static void abandon(Command* command)
{
    if (command->state == COMMAND_RUNNING) command->abandoned = true;
    else command->state = COMMAND_IDLE;
}

int mms_site_command_result(MmsSite* site, int index, uint64_t ticket)
{
    pthread_mutex_lock(&site->lock);
    Command* command = &site->points[index].command;
    int result = -1;
    if (command->ticket == ticket && !command->abandoned) {
        if (command->state == COMMAND_OK || command->state == COMMAND_FAILED) {
            result = command->state == COMMAND_OK ? 1 : -1;
            command->state = COMMAND_IDLE;
        } else if (command->state != COMMAND_IDLE) {
            if (now_ms(CLOCK_MONOTONIC) < command->deadline) result = 0;
            else abandon(command);
        }
    }
    pthread_mutex_unlock(&site->lock);
    return result;
}

void mms_site_cancel_command(MmsSite* site, int index, uint64_t ticket)
{
    pthread_mutex_lock(&site->lock);
    Command* command = &site->points[index].command;
    if (command->ticket == ticket) abandon(command);
    pthread_mutex_unlock(&site->lock);
}

static bool exec_sql(MmsSite* site, const char* sql)
{
    int result = sqlite3_exec(site->db, sql, NULL, NULL, NULL);
    if (result != SQLITE_OK)
        fprintf(stderr, "MMS journal: %s\n", sqlite3_errmsg(site->db));
    return result == SQLITE_OK;
}

static sqlite3_stmt* statement(MmsSite* site, const char* sql)
{
    sqlite3_stmt* stmt = NULL;
    if (sqlite3_prepare_v2(site->db, sql, -1, &stmt, NULL) == SQLITE_OK) return stmt;
    fprintf(stderr, "MMS journal: %s\n", sqlite3_errmsg(site->db));
    return NULL;
}

static bool done(MmsSite* site, sqlite3_stmt* stmt)
{
    int result = sqlite3_step(stmt);
    if (result != SQLITE_DONE) fprintf(stderr, "MMS journal: %s\n", sqlite3_errmsg(site->db));
    sqlite3_finalize(stmt);
    return result == SQLITE_DONE;
}

static bool read_value(RemotePoint* point, const MmsValue* value, double* out)
{
    if (!value) return false;
    switch (MmsValue_getType(value)) {
    case MMS_BOOLEAN:
        if (point->type != MMS_POINT_BOOL) return false;
        *out = MmsValue_getBoolean(value);
        return true;
    case MMS_INTEGER:
        if (point->type == MMS_POINT_BOOL) return false;
        *out = MmsValue_toInt64(value);
        return fabs(*out) <= 9007199254740991.0;
    case MMS_UNSIGNED:
        if (point->type == MMS_POINT_BOOL) return false;
        *out = MmsValue_toUint32(value);
        return true;
    case MMS_BIT_STRING:
        if (point->type == MMS_POINT_DOUBLE) {
            if (MmsValue_getBitStringSize(value) != 2) return false;
            *out = Dbpos_fromMmsValue(value);
        } else {
            if (point->type != MMS_POINT_BITS || MmsValue_getBitStringSize(value) > 32) return false;
            *out = MmsValue_getBitStringAsInteger(value);
        }
        return true;
    case MMS_FLOAT:
        if (point->type != MMS_POINT_NUMBER) return false;
        *out = MmsValue_toDouble(value);
        return isfinite(*out);
    default:
        return false;
    }
}

static uint8_t read_quality(MmsValue* value)
{
    if (!value || MmsValue_getType(value) != MMS_BIT_STRING ||
        MmsValue_getBitStringSize(value) < 13) return IEC60870_QUALITY_INVALID;
    Quality q = Quality_fromMmsValue(value);
    uint8_t flags = IEC60870_QUALITY_GOOD;
    if ((q & 3) != QUALITY_VALIDITY_GOOD || (q & QUALITY_TEST)) flags |= IEC60870_QUALITY_INVALID;
    if (q & QUALITY_DETAIL_OVERFLOW) flags |= IEC60870_QUALITY_OVERFLOW;
    if (q & QUALITY_DETAIL_OLD_DATA) flags |= IEC60870_QUALITY_NON_TOPICAL;
    if (q & QUALITY_SOURCE_SUBSTITUTED) flags |= IEC60870_QUALITY_SUBSTITUTED;
    if (q & QUALITY_OPERATOR_BLOCKED) flags |= IEC60870_QUALITY_BLOCKED;
    return flags;
}

static bool sample_changed(MmsSample previous, MmsSample sample)
{
    return previous.available != sample.available || previous.value != sample.value ||
           previous.quality != sample.quality;
}

/* Called under the site lock. An event and its buffered report cursor share a transaction. */
static bool insert_event(MmsSite* site, int point, MmsSample sample)
{
    if (site->pending_events >= MAX_EVENTS) return false;
    sqlite3_stmt* stmt = statement(site,
        "INSERT INTO events(point,value,quality,time_ms,available,outputs,pending) VALUES(?,?,?,?,?,?,?)");
    if (!stmt) return false;
    sqlite3_bind_int(stmt, 1, point);
    sqlite3_bind_double(stmt, 2, sample.value);
    sqlite3_bind_int(stmt, 3, sample.quality);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)sample.time_ms);
    sqlite3_bind_int(stmt, 5, sample.available);
    sqlite3_bind_int(stmt, 6, (int)site->points[point].outputs);
    sqlite3_bind_int(stmt, 7, (int)site->points[point].outputs);
    if (!done(site, stmt)) return false;
    site->pending_events++;
    return true;
}

static void gap(Endpoint* endpoint, const char* reason)
{
    if (!endpoint->gap_open) {
        endpoint->gaps++;
        endpoint->gap_open = true;
        fprintf(stderr, "MMS source %s: %s; resynchronization required\n", endpoint->alias, reason);
    }
    endpoint->resync = true;
}

static void publish(Endpoint* endpoint, int i, MmsSample sample)
{
    MmsSite* site = endpoint->site;
    RemotePoint* point = &site->points[i];
    if (sample_changed(point->current, sample) && !insert_event(site, i, sample)) {
        endpoint->dropped++;
        gap(endpoint, "event queue full or journal write failed");
        return;
    }
    point->current = sample;
}

static void connection_state(Endpoint* endpoint, bool connected)
{
    MmsSite* site = endpoint->site;
    pthread_mutex_lock(&site->lock);
    if (endpoint->connected != connected) {
        fprintf(stderr, "MMS source %s: %s\n", endpoint->alias, connected ? "connected" : "disconnected");
        if (connected) endpoint->reconnects++;
    }
    endpoint->connected = connected;
    if (!connected) endpoint->reporting = false;
    for (int i = 0; i < site->count; ++i) {
        RemotePoint* point = &site->points[i];
        if (point->ied != (int)(endpoint - site->ieds)) continue;
        if (!connected && (point->command.state == COMMAND_QUEUED || point->command.state == COMMAND_RUNNING))
            point->command.state = COMMAND_FAILED;
        if (point->alarm) {
            MmsSample alarm = {.value = !connected, .time_ms = now_ms(CLOCK_REALTIME), .available = true};
            publish(endpoint, i, alarm);
        } else if (!connected) {
            MmsSample stale = point->current;
            stale.quality |= IEC60870_QUALITY_INVALID | IEC60870_QUALITY_NON_TOPICAL;
            publish(endpoint, i, stale);
            point->current = stale; /* GI must never present the old quality after a disconnect. */
        }
    }
    pthread_mutex_unlock(&site->lock);
}

static bool write_cursor(Endpoint* endpoint, MmsValue* entry)
{
    MmsSite* site = endpoint->site;
    if (!entry || MmsValue_getType(entry) != MMS_OCTET_STRING) return true;
    int size = MmsValue_getOctetStringSize(entry);
    if (size < 1 || size > MAX_ENTRY_ID) return false;
    sqlite3_stmt* stmt = statement(site, "INSERT OR REPLACE INTO cursors(ied,rev,entry) VALUES(?,?,?)");
    if (!stmt) return false;
    sqlite3_bind_int(stmt, 1, (int)(endpoint - site->ieds));
    sqlite3_bind_int64(stmt, 2, endpoint->conf_rev);
    sqlite3_bind_blob(stmt, 3, MmsValue_getOctetStringBuffer(entry), size, SQLITE_TRANSIENT);
    return done(site, stmt);
}

static MmsValue* read_cursor(Endpoint* endpoint)
{
    MmsSite* site = endpoint->site;
    MmsValue* entry = NULL;
    pthread_mutex_lock(&site->lock);
    sqlite3_stmt* stmt = statement(site, "SELECT entry FROM cursors WHERE ied=? AND rev=?");
    if (stmt) {
        sqlite3_bind_int(stmt, 1, (int)(endpoint - site->ieds));
        sqlite3_bind_int64(stmt, 2, endpoint->conf_rev);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            int size = sqlite3_column_bytes(stmt, 0);
            if (size > 0 && size <= MAX_ENTRY_ID) {
                entry = MmsValue_newOctetString(size, size);
                if (entry) MmsValue_setOctetString(entry, sqlite3_column_blob(stmt, 0), size);
            }
        }
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&site->lock);
    return entry;
}

static void clear_cursor(Endpoint* endpoint)
{
    sqlite3_stmt* stmt = statement(endpoint->site, "DELETE FROM cursors WHERE ied=?");
    if (!stmt) return;
    sqlite3_bind_int(stmt, 1, (int)(endpoint - endpoint->site->ieds));
    done(endpoint->site, stmt);
}

static MmsValue* included(ClientReport report, MmsValue* values, int index)
{
    if (index < 0 || index >= MmsValue_getArraySize(values) ||
        ClientReport_getReasonForInclusion(report, index) == IEC61850_REASON_NOT_INCLUDED)
        return NULL;
    return MmsValue_getElement(values, index);
}

typedef struct { int point; MmsSample sample; } ReportUpdate;

static void receive_report(void* parameter, ClientReport report)
{
    Endpoint* endpoint = parameter;
    MmsSite* site = endpoint->site;
    pthread_mutex_lock(&site->lock);
    endpoint->last_report = now_ms(CLOCK_REALTIME);
    if (endpoint->resync || atomic_load(&site->stop)) goto finish;
    MmsValue* values = ClientReport_getDataSetValues(report);
    if (!values || MmsValue_getArraySize(values) != endpoint->member_count ||
        (ClientReport_hasConfRev(report) && ClientReport_getConfRev(report) != endpoint->conf_rev)) {
        clear_cursor(endpoint);
        gap(endpoint, "report dataset size or revision changed");
        goto finish;
    }
    if (ClientReport_hasBufOvfl(report) && ClientReport_getBufOvfl(report)) {
        endpoint->gaps++;
        endpoint->needs_gi = true;
        endpoint->sequence_seen = false;
        endpoint->next_segment = 0;
        fprintf(stderr, "MMS source %s: buffered report discontinuity; refreshing current values\n",
                endpoint->alias);
    }
    bool segmented = ClientReport_hasSubSeqNum(report);
    uint16_t segment = segmented ? ClientReport_getSubSeqNum(report) : 0;
    bool more = segmented && ClientReport_getMoreSeqmentsFollow(report);
    if (ClientReport_hasSeqNum(report)) {
        uint16_t seq = ClientReport_getSeqNum(report);
        uint16_t expected = endpoint->next_segment ? endpoint->sequence :
            (uint16_t)((endpoint->sequence + 1u) & (endpoint->buffered ? 65535u : 255u));
        if ((endpoint->sequence_seen && (seq != expected || segment != endpoint->next_segment)) ||
            (!endpoint->sequence_seen && segment != 0)) {
            clear_cursor(endpoint);
            gap(endpoint, "report sequence gap");
            goto finish;
        }
        endpoint->sequence_seen = true;
        endpoint->sequence = seq;
        endpoint->next_segment = more ? (uint16_t)(segment + 1u) : 0;
    }
    ReportUpdate updates[MAX_POINTS];
    int n = 0;
    int previous_pending = site->pending_events;
    bool okay = exec_sql(site, "BEGIN IMMEDIATE");
    for (int i = 0; okay && i < site->count; ++i) {
        RemotePoint* point = &site->points[i];
        if (point->ied != (int)(endpoint - site->ieds) || point->value_member < 0) continue;
        MmsValue* value = included(report, values, point->value_member);
        MmsValue* quality = included(report, values, point->quality_member);
        MmsValue* time = included(report, values, point->time_member);
        if (!value && !quality && !time) continue;
        MmsSample sample = point->current;
        if (value) {
            double parsed;
            sample.available = read_value(point, value, &parsed);
            if (sample.available) sample.value = parsed;
            if (!point->quality[0]) sample.quality = IEC60870_QUALITY_GOOD;
            if (!point->timestamp[0]) sample.time_ms = endpoint->last_report;
        }
        if (quality) sample.quality = read_quality(quality);
        if (time && MmsValue_getType(time) == MMS_UTC_TIME) sample.time_ms = MmsValue_getUtcTimeInMs(time);
        if (!sample.available) sample.quality |= IEC60870_QUALITY_INVALID;
        if (sample_changed(point->current, sample)) okay = insert_event(site, i, sample);
        updates[n++] = (ReportUpdate){i, sample};
    }
    if (okay && endpoint->buffered && !more) okay = write_cursor(endpoint, ClientReport_getEntryId(report));
    if (okay) okay = exec_sql(site, "COMMIT");
    if (!okay) {
        exec_sql(site, "ROLLBACK");
        site->pending_events = previous_pending;
        endpoint->dropped++;
        gap(endpoint, "could not journal complete report");
    } else {
        for (int i = 0; i < n; ++i)
            site->points[updates[i].point].current = updates[i].sample;
    }
finish:
    pthread_mutex_unlock(&site->lock);
}

static int member_index(LinkedList directory, const char* reference, FunctionalConstraint fc)
{
    if (!reference[0]) return -1;
    char expected[172];
    snprintf(expected, sizeof(expected), "%s[%s]", reference, fc == IEC61850_FC_ST ? "ST" : "MX");
    int i = 0;
    for (LinkedList item = LinkedList_getNext(directory); item; item = LinkedList_getNext(item), ++i) {
        const char* member = LinkedList_getData(item);
        if (member && !strcmp(member, expected)) return i;
    }
    return -1;
}

static ClientReportControlBlock enable_reports(Endpoint* endpoint, IedConnection connection)
{
    IedClientError error;
    ClientReportControlBlock rcb = IedConnection_getRCBValues(connection, &error, endpoint->rcb, NULL);
    if (!rcb || error != IED_ERROR_OK) goto unavailable;
    if (ClientReportControlBlock_getRptEna(rcb)) {
        fprintf(stderr, "MMS source %s: configured report block already enabled\n", endpoint->alias);
        goto unavailable;
    }
    const char* dataset = ClientReportControlBlock_getDataSetReference(rcb);
    if (!dataset || !*dataset) goto unavailable;
    LinkedList directory = IedConnection_getDataSetDirectory(connection, &error, dataset, NULL);
    if (!directory || error != IED_ERROR_OK) {
        if (directory) LinkedList_destroy(directory);
        goto unavailable;
    }
    endpoint->member_count = LinkedList_size(directory);
    if (endpoint->member_count > MAX_MEMBERS) {
        LinkedList_destroy(directory);
        goto unavailable;
    }
    MmsSite* site = endpoint->site;
    int covered = 0;
    for (int i = 0; i < site->count; ++i) {
        RemotePoint* point = &site->points[i];
        if (point->ied != (int)(endpoint - site->ieds) || point->alarm) continue;
        point->value_member = member_index(directory, point->value, point->fc);
        point->quality_member = member_index(directory, point->quality, point->fc);
        point->time_member = member_index(directory, point->timestamp, point->fc);
        if ((point->quality[0] && point->quality_member < 0) ||
            (point->timestamp[0] && point->time_member < 0)) point->value_member = -1;
        covered += point->value_member >= 0;
    }
    LinkedList_destroy(directory);
    if (!covered) goto unavailable;

    endpoint->conf_rev = ClientReportControlBlock_getConfRev(rcb);
    endpoint->buffered = ClientReportControlBlock_isBuffered(rcb);
    endpoint->sequence_seen = false;
    endpoint->next_segment = 0;
    unsigned required = RPT_OPT_SEQ_NUM | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_CONF_REV;
    if (endpoint->buffered) required |= RPT_OPT_ENTRY_ID | RPT_OPT_BUFFER_OVERFLOW;
    unsigned fields = ClientReportControlBlock_getOptFlds(rcb);
    if ((fields & required) != required) {
        ClientReportControlBlock_setOptFlds(rcb, (int)(fields | required));
        IedConnection_setRCBValues(connection, &error, rcb, RCB_ELEMENT_OPT_FLDS, true);
        if (error != IED_ERROR_OK) goto unavailable;
    }
    bool resumed = false;
    MmsValue* cursor = endpoint->buffered ? read_cursor(endpoint) : NULL;
    if (cursor) {
        ClientReportControlBlock_setEntryId(rcb, cursor);
        IedConnection_setRCBValues(connection, &error, rcb, RCB_ELEMENT_ENTRY_ID, true);
        MmsValue_delete(cursor);
        if (error == IED_ERROR_OK) {
            resumed = true;
        } else {
            pthread_mutex_lock(&site->lock);
            clear_cursor(endpoint);
            endpoint->gaps++;
            pthread_mutex_unlock(&site->lock);
            fprintf(stderr, "MMS source %s: buffered cursor unavailable; requesting fresh snapshot\n", endpoint->alias);
        }
    }

    IedConnection_installReportHandler(connection, endpoint->rcb,
        ClientReportControlBlock_getRptId(rcb), receive_report, endpoint);
    ClientReportControlBlock_setRptEna(rcb, true);
    IedConnection_setRCBValues(connection, &error, rcb, RCB_ELEMENT_RPT_ENA, true);
    if (error != IED_ERROR_OK) {
        IedConnection_uninstallReportHandler(connection, endpoint->rcb);
        goto unavailable;
    }
    {
        IedConnection_triggerGIReport(connection, &error, endpoint->rcb);
        if (error != IED_ERROR_OK) {
            ClientReportControlBlock_setRptEna(rcb, false);
            IedConnection_setRCBValues(connection, &error, rcb, RCB_ELEMENT_RPT_ENA, true);
            IedConnection_uninstallReportHandler(connection, endpoint->rcb);
            goto unavailable;
        }
    }
    pthread_mutex_lock(&site->lock);
    endpoint->reporting = true;
    pthread_mutex_unlock(&site->lock);
    fprintf(stderr, "MMS source %s: reporting enabled for %d mapped points%s\n",
            endpoint->alias, covered, resumed ? " (buffered resume)" : "");
    return rcb;

unavailable:
    if (rcb) ClientReportControlBlock_destroy(rcb);
    fprintf(stderr, "MMS source %s: reporting unavailable; falling back to reads\n", endpoint->alias);
    return NULL;
}

static MmsValue* read_remote(IedConnection connection, RemotePoint* point, const char* reference)
{
    IedClientError error;
    MmsValue* value = IedConnection_readObject(connection, &error, reference, point->fc);
    if (error != IED_ERROR_OK) {
        MmsValue_delete(value);
        return NULL;
    }
    return value;
}

static void poll_endpoint(Endpoint* endpoint, IedConnection connection, bool reporting)
{
    MmsSite* site = endpoint->site;
    for (int i = 0; i < site->count && !atomic_load(&site->stop); ++i) {
        RemotePoint* point = &site->points[i];
        if (point->alarm || point->ied != (int)(endpoint - site->ieds) ||
            (reporting && point->value_member >= 0)) continue;
        MmsSample sample = invalid_sample();
        MmsValue* value = read_remote(connection, point, point->value);
        sample.available = read_value(point, value, &sample.value);
        MmsValue_delete(value);
        if (sample.available) {
            sample.quality = IEC60870_QUALITY_GOOD;
            if (point->quality[0]) {
                MmsValue* q = read_remote(connection, point, point->quality);
                sample.quality = read_quality(q);
                MmsValue_delete(q);
            }
            if (point->timestamp[0]) {
                MmsValue* t = read_remote(connection, point, point->timestamp);
                if (t && MmsValue_getType(t) == MMS_UTC_TIME) sample.time_ms = MmsValue_getUtcTimeInMs(t);
                else sample.quality |= IEC60870_QUALITY_INVALID;
                MmsValue_delete(t);
            }
        }
        pthread_mutex_lock(&site->lock);
        if (!sample.available) {
            sample.value = point->current.value;
            if (point->current.available) sample.time_ms = point->current.time_ms;
        }
        publish(endpoint, i, sample);
        bool resync = endpoint->resync;
        pthread_mutex_unlock(&site->lock);
        if (resync || IedConnection_getState(connection) != IED_STATE_CONNECTED) break;
    }
}

static void delay(MmsSite* site, unsigned milliseconds)
{
    while (milliseconds && !atomic_load(&site->stop)) {
        unsigned step = milliseconds > 100 ? 100 : milliseconds;
        struct timespec time = { .tv_nsec = (long)step * 1000000 };
        nanosleep(&time, NULL);
        milliseconds -= step;
    }
}

static bool command_live(MmsSite* site, const RemotePoint* point, IedConnection connection)
{
    pthread_mutex_lock(&site->lock);
    bool live = !atomic_load(&site->stop) && !site->ieds[point->ied].resync &&
        point->command.state == COMMAND_RUNNING && !point->command.abandoned &&
        now_ms(CLOCK_MONOTONIC) < point->command.deadline;
    pthread_mutex_unlock(&site->lock);
    return live && IedConnection_getState(connection) == IED_STATE_CONNECTED;
}

static bool control_readback(IedConnection connection, RemotePoint* point, double* state)
{
    MmsValue* value = read_remote(connection, point, point->value);
    MmsValue* quality = read_remote(connection, point, point->quality);
    bool good = read_value(point, value, state) &&
        !(read_quality(quality) & (IEC60870_QUALITY_INVALID | IEC60870_QUALITY_NON_TOPICAL |
                                  IEC60870_QUALITY_SUBSTITUTED | IEC60870_QUALITY_BLOCKED));
    MmsValue_delete(quality);
    MmsValue_delete(value);
    return good && (point->type == MMS_POINT_BOOL || *state == 1 || *state == 2);
}

static void control_termination(void* context, ControlObjectClient client)
{
    LastApplError error = ControlObjectClient_getLastApplError(client);
    atomic_int* termination = context;
    atomic_store(termination, error.error == CONTROL_ERROR_NO_ERROR &&
        error.addCause == ADD_CAUSE_UNKNOWN ? 1 : -1);
}

static bool execute_control(Endpoint* endpoint, RemotePoint* point, IedConnection connection, int target)
{
    MmsSite* site = endpoint->site;
    double initial;
    /* An explicit, fresh upstream read is required before any operate. */
    if (!command_live(site, point, connection) ||
        !control_readback(connection, point, &initial) || initial == target ||
        !command_live(site, point, connection)) return false;

    ControlObjectClient client = ControlObjectClient_create(point->control, connection);
    if (!client) return false;
    bool success = false, selected = false, dispatched = false;
    MmsValue* value = NULL;
    atomic_int termination;
    atomic_init(&termination, 0);
    ControlModel model = ControlObjectClient_getControlModel(client);
    if (model < CONTROL_MODEL_DIRECT_NORMAL || model > CONTROL_MODEL_SBO_ENHANCED ||
        ControlObjectClient_getCtlValType(client) != MMS_BOOLEAN ||
        !command_live(site, point, connection)) goto done;

    bool enhanced = model == CONTROL_MODEL_DIRECT_ENHANCED || model == CONTROL_MODEL_SBO_ENHANCED;
    bool sbo = model == CONTROL_MODEL_SBO_NORMAL || model == CONTROL_MODEL_SBO_ENHANCED;
    value = MmsValue_newBoolean(point->type == MMS_POINT_BOOL ? target != 0 : target == 2);
    if (!value) goto done;
    ControlObjectClient_setOrigin(client, "protocol-gateway", CONTROL_ORCAT_REMOTE_CONTROL);
    ControlObjectClient_setInterlockCheck(client, true);
    ControlObjectClient_setSynchroCheck(client, true);
    if (enhanced) ControlObjectClient_setCommandTerminationHandler(client, control_termination, &termination);
    if (sbo) {
        selected = enhanced ? ControlObjectClient_selectWithValue(client, value) :
                              ControlObjectClient_select(client);
        if (!selected) goto done;
    }
    if (!command_live(site, point, connection)) goto done;
    dispatched = true;
    if (!ControlObjectClient_operate(client, value, 0)) goto done;
    if (enhanced) {
        while (!atomic_load(&termination) && command_live(site, point, connection)) delay(site, 20);
        if (atomic_load(&termination) != 1) goto done;
    }
    while (command_live(site, point, connection)) {
        double feedback;
        if (control_readback(connection, point, &feedback) && feedback == target &&
            command_live(site, point, connection)) {
            success = true;
            break;
        }
        delay(site, 100);
    }
done:
    if (selected && !dispatched && IedConnection_getState(connection) == IED_STATE_CONNECTED)
        ControlObjectClient_cancel(client);
    ControlObjectClient_destroy(client);
    MmsValue_delete(value);
    if (dispatched && !success) {
        /* Do not let a late termination on this association confirm a newer command. */
        pthread_mutex_lock(&site->lock);
        endpoint->resync = true;
        pthread_mutex_unlock(&site->lock);
    }
    return success;
}

static void service_control(Endpoint* endpoint, IedConnection connection)
{
    MmsSite* site = endpoint->site;
    int ied = (int)(endpoint - site->ieds);
    RemotePoint* next = NULL;
    pthread_mutex_lock(&site->lock);
    for (int i = 0; i < site->count; ++i) {
        RemotePoint* point = &site->points[i];
        if (point->ied != ied || point->command.state != COMMAND_QUEUED) continue;
        if (point->command.deadline <= now_ms(CLOCK_MONOTONIC) || endpoint->resync) {
            point->command.state = COMMAND_FAILED;
            continue;
        }
        if (!next || point->command.ticket < next->command.ticket) next = point;
    }
    int target = 0;
    if (next) {
        next->command.state = COMMAND_RUNNING;
        target = next->command.target;
    }
    pthread_mutex_unlock(&site->lock);
    if (!next) return;
    bool success = execute_control(endpoint, next, connection, target);
    pthread_mutex_lock(&site->lock);
    next->command.state = next->command.abandoned ? COMMAND_IDLE : success ? COMMAND_OK : COMMAND_FAILED;
    pthread_mutex_unlock(&site->lock);
    fprintf(stderr, "MMS source %s: command %s %s\n", endpoint->alias, next->control,
            success ? "confirmed by readback" : "rejected or not confirmed");
}

static void* endpoint_main(void* arg)
{
    Endpoint* endpoint = arg;
    MmsSite* site = endpoint->site;
    unsigned backoff = 1000;
    connection_state(endpoint, false);
    while (!atomic_load(&site->stop)) {
        IedConnection connection = IedConnection_create();
        if (!connection) { delay(site, backoff); continue; }
        IedConnection_setConnectTimeout(connection, endpoint->timeout_ms);
        IedConnection_setRequestTimeout(connection, endpoint->timeout_ms);
        IedClientError error;
        IedConnection_connect(connection, &error, endpoint->host, endpoint->port);
        if (error != IED_ERROR_OK) {
            IedConnection_destroy(connection);
            delay(site, backoff);
            backoff = backoff < 15000 ? backoff * 2 : 30000;
            continue;
        }
        pthread_mutex_lock(&site->lock);
        endpoint->resync = false;
        pthread_mutex_unlock(&site->lock);
        connection_state(endpoint, true);
        uint64_t connected_at = now_ms(CLOCK_MONOTONIC);
        ClientReportControlBlock rcb = endpoint->rcb[0] ? enable_reports(endpoint, connection) : NULL;
        uint64_t next_poll = 0;
        while (!atomic_load(&site->stop) && IedConnection_getState(connection) == IED_STATE_CONNECTED) {
            service_control(endpoint, connection);
            uint64_t now = now_ms(CLOCK_MONOTONIC);
            if (now >= next_poll) {
                poll_endpoint(endpoint, connection, rcb != NULL);
                next_poll = now + (unsigned)endpoint->poll_ms;
            }
            pthread_mutex_lock(&site->lock);
            bool resync = endpoint->resync;
            bool request_gi = endpoint->needs_gi;
            endpoint->needs_gi = false;
            if (!resync && now_ms(CLOCK_MONOTONIC) - connected_at >= 10000) endpoint->gap_open = false;
            pthread_mutex_unlock(&site->lock);
            if (resync) break;
            if (rcb && request_gi) {
                IedConnection_triggerGIReport(connection, &error, endpoint->rcb);
                if (error != IED_ERROR_OK) break;
            }
            delay(site, 50);
        }
        if (rcb) {
            if (IedConnection_getState(connection) == IED_STATE_CONNECTED) {
                ClientReportControlBlock_setRptEna(rcb, false);
                IedConnection_setRCBValues(connection, &error, rcb, RCB_ELEMENT_RPT_ENA, true);
            }
            IedConnection_uninstallReportHandler(connection, endpoint->rcb);
            ClientReportControlBlock_destroy(rcb);
        }
        IedConnection_destroy(connection);
        if (!atomic_load(&site->stop)) connection_state(endpoint, false);
        if (now_ms(CLOCK_MONOTONIC) - connected_at >= 10000) backoff = 1000;
        delay(site, backoff);
        backoff = backoff < 15000 ? backoff * 2 : 30000;
    }
    return NULL;
}

static MmsSample row_sample(sqlite3_stmt* stmt, int start)
{
    return (MmsSample){
        .value = sqlite3_column_double(stmt, start),
        .quality = (uint8_t)sqlite3_column_int(stmt, start + 1),
        .time_ms = (uint64_t)sqlite3_column_int64(stmt, start + 2),
        .available = sqlite3_column_int(stmt, start + 3) != 0,
    };
}

static bool open_journal(MmsSite* site)
{
    const char* path = site->journal ? site->journal : ":memory:";
    if (site->journal) {
        site->journal_fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        struct stat info;
        if (site->journal_fd < 0 || fstat(site->journal_fd, &info) != 0 ||
            !S_ISREG(info.st_mode) || same_file(path, site->diagnostics) ||
            flock(site->journal_fd, LOCK_EX | LOCK_NB) != 0) {
            fprintf(stderr, "MMS journal: cannot exclusively open %s\n", path);
            return false;
        }
    }
    if (sqlite3_open_v2(path, &site->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                        SQLITE_OPEN_NOFOLLOW, NULL) != SQLITE_OK) {
        fprintf(stderr, "MMS journal: cannot open %s\n", path);
        return false;
    }
    sqlite3_busy_timeout(site->db, 250);
    if (!exec_sql(site, "PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL;"
            "CREATE TABLE IF NOT EXISTS meta(signature TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS events(id INTEGER PRIMARY KEY,point INTEGER NOT NULL,"
            " value REAL NOT NULL,quality INTEGER NOT NULL,time_ms INTEGER NOT NULL,"
            " available INTEGER NOT NULL,outputs INTEGER NOT NULL,pending INTEGER NOT NULL);"
            "CREATE INDEX IF NOT EXISTS next101 ON events(id) WHERE (pending & 1) != 0;"
            "CREATE INDEX IF NOT EXISTS next104 ON events(id) WHERE (pending & 2) != 0;"
            "CREATE INDEX IF NOT EXISTS dispatched ON events(id) WHERE pending=0;"
            "CREATE TABLE IF NOT EXISTS cursors(ied INTEGER PRIMARY KEY,rev INTEGER NOT NULL,entry BLOB NOT NULL);"))
        return false;
    char signature[24];
    snprintf(signature, sizeof(signature), "%016" PRIx64, site->signature);
    sqlite3_stmt* stmt = statement(site, "SELECT signature FROM meta");
    if (!stmt) return false;
    int result = sqlite3_step(stmt);
    bool match = result == SQLITE_ROW && sqlite3_column_text(stmt, 0) &&
                 !strcmp((const char*)sqlite3_column_text(stmt, 0), signature);
    sqlite3_finalize(stmt);
    if (result == SQLITE_DONE) {
        stmt = statement(site, "INSERT INTO meta(signature) VALUES(?)");
        if (!stmt) return false;
        sqlite3_bind_text(stmt, 1, signature, -1, SQLITE_TRANSIENT);
        if (!done(site, stmt)) return false;
    } else if (!match) {
        fprintf(stderr, "MMS journal: configuration changed; archive it and choose a new journal\n");
        return false;
    }
    stmt = statement(site, "SELECT point,value,quality,time_ms,available FROM events"
                          " WHERE id IN (SELECT MAX(id) FROM events GROUP BY point)");
    if (!stmt) return false;
    while ((result = sqlite3_step(stmt)) == SQLITE_ROW) {
        int point = sqlite3_column_int(stmt, 0);
        if (point < 0 || point >= site->count) { sqlite3_finalize(stmt); return false; }
        site->points[point].current = row_sample(stmt, 1);
        site->points[point].current.quality |= IEC60870_QUALITY_INVALID | IEC60870_QUALITY_NON_TOPICAL;
    }
    sqlite3_finalize(stmt);
    if (result != SQLITE_DONE) return false;
    /* Handoff to a library queue isn't a wire acknowledgment. Replay the bounded tail. */
    if (!exec_sql(site, "UPDATE events SET pending=outputs WHERE pending != outputs;")) return false;
    stmt = statement(site, "SELECT COUNT(*) FROM events WHERE pending != 0");
    if (!stmt) return false;
    result = sqlite3_step(stmt);
    if (result == SQLITE_ROW) site->pending_events = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    return result == SQLITE_ROW;
}

bool mms_site_start(MmsSite* site)
{
    if (!site || !site->count) return false;
    for (int i = 0; i < site->count; ++i) {
        site->signature ^= site->points[i].outputs;
        site->signature *= UINT64_C(1099511628211);
    }
    if (!open_journal(site)) return false;
    for (int i = 0; i < site->ied_count; ++i) {
        Endpoint* endpoint = &site->ieds[i];
        if (!endpoint->used) continue;
        if (pthread_create(&endpoint->thread, NULL, endpoint_main, endpoint) != 0) return false;
        endpoint->started = true;
    }
    return true;
}

bool mms_site_sample(MmsSite* site, int point, MmsSample* sample)
{
    if (!site || point < 0 || point >= site->count) return false;
    pthread_mutex_lock(&site->lock);
    *sample = site->points[point].current;
    pthread_mutex_unlock(&site->lock);
    return sample->available;
}

bool mms_site_next(MmsSite* site, unsigned output, MmsEvent* event)
{
    if (!site || !site->db) return false;
    pthread_mutex_lock(&site->lock);
    const char* query = output == MMS_OUTPUT_101 ?
        "SELECT id,point,value,quality,time_ms,available FROM events WHERE (pending & 1) != 0 ORDER BY id LIMIT 1" :
        "SELECT id,point,value,quality,time_ms,available FROM events WHERE (pending & 2) != 0 ORDER BY id LIMIT 1";
    sqlite3_stmt* stmt = statement(site, query);
    bool found = stmt && sqlite3_step(stmt) == SQLITE_ROW;
    if (found) {
        event->id = sqlite3_column_int64(stmt, 0);
        event->point = sqlite3_column_int(stmt, 1);
        event->sample = row_sample(stmt, 2);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&site->lock);
    return found;
}

bool mms_site_handoff(MmsSite* site, int64_t id, unsigned output)
{
    pthread_mutex_lock(&site->lock);
    sqlite3_stmt* stmt = statement(site, "SELECT pending FROM events WHERE id=?");
    unsigned pending = 0;
    if (stmt) {
        sqlite3_bind_int64(stmt, 1, id);
        if (sqlite3_step(stmt) == SQLITE_ROW) pending = (unsigned)sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    bool okay = false;
    if (pending & output) {
        stmt = statement(site, "UPDATE events SET pending=? WHERE id=?");
        if (stmt) {
            unsigned remaining = pending & ~output;
            sqlite3_bind_int(stmt, 1, (int)remaining);
            sqlite3_bind_int64(stmt, 2, id);
            okay = done(site, stmt);
            if (okay && !remaining) site->pending_events--;
        }
    }
    pthread_mutex_unlock(&site->lock);
    return okay;
}

void mms_site_tick(MmsSite* site)
{
    if (!site || !site->db) return;
    uint64_t now = now_ms(CLOCK_MONOTONIC);
    if (now < site->next_diagnostics) return;
    site->next_diagnostics = now + 1000;
    pthread_mutex_lock(&site->lock);
    sqlite3_stmt* prune = site->journal ? statement(site, "DELETE FROM events WHERE pending=0 AND id <"
                                      " (SELECT id FROM events WHERE pending=0 ORDER BY id DESC LIMIT 1 OFFSET ?)") : NULL;
    if (!site->journal) exec_sql(site, "DELETE FROM events WHERE pending=0");
    if (prune) {
        sqlite3_bind_int(prune, 1, RECOVERY_TAIL - 1);
        done(site, prune);
    }
    json_t* report = site->diagnostics ? json_object() : NULL;
    if (report) {
        json_t* ieds = json_object();
        json_object_set_new(report, "ieds", ieds);
        json_object_set_new(report, "queued_events", json_integer(site->pending_events));
        for (int i = 0; i < site->ied_count; ++i) {
            Endpoint* ied = &site->ieds[i];
            int stale = 0;
            for (int j = 0; j < site->count; ++j)
                if (site->points[j].ied == i && !site->points[j].alarm &&
                    (site->points[j].current.quality & IEC60870_QUALITY_NON_TOPICAL)) stale++;
            json_object_set_new(ieds, ied->alias,
                json_pack("{s:b,s:b,s:I,s:i,s:I,s:I,s:I}", "connected", ied->connected,
                          "reporting", ied->reporting, "last_report_ms", (json_int_t)ied->last_report,
                          "stale_points", stale, "report_gaps", (json_int_t)ied->gaps,
                          "dropped_events", (json_int_t)ied->dropped,
                          "connections", (json_int_t)ied->reconnects));
        }
    }
    pthread_mutex_unlock(&site->lock);
    if (report) {
        char* path = malloc(strlen(site->diagnostics) + sizeof(".XXXXXX"));
        if (path) {
            sprintf(path, "%s.XXXXXX", site->diagnostics);
            int fd = mkstemp(path);
            if (fd >= 0) {
                bool okay = json_dumpfd(report, fd, JSON_INDENT(2)) == 0;
                if (close(fd) != 0) okay = false;
                if (!okay || rename(path, site->diagnostics) != 0) unlink(path);
            }
            free(path);
        }
        json_decref(report);
    }
}

void mms_site_destroy(MmsSite* site)
{
    if (!site) return;
    atomic_store(&site->stop, true);
    for (int i = 0; i < site->ied_count; ++i)
        if (site->ieds[i].started) pthread_join(site->ieds[i].thread, NULL);
    if (site->db) sqlite3_close(site->db);
    if (site->journal_fd >= 0) close(site->journal_fd);
    if (site->mutex_ready) pthread_mutex_destroy(&site->lock);
    free(site->journal);
    free(site->diagnostics);
    free(site);
}

static int compare_names(const void* a, const void* b)
{
    return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static bool inventory_device(IedConnection connection, const char* domain, const char* alias, int* count)
{
    IedClientError error;
    LinkedList variables = IedConnection_getLogicalDeviceVariables(connection, &error, domain);
    if (!variables || error != IED_ERROR_OK) {
        if (variables) LinkedList_destroy(variables);
        return false;
    }
    int size = LinkedList_size(variables);
    if (size > 65536) { LinkedList_destroy(variables); return false; }
    const char** names = calloc((size_t)size + 1, sizeof(*names));
    if (!names) { LinkedList_destroy(variables); return false; }
    int names_count = 0;
    for (LinkedList item = LinkedList_getNext(variables); item; item = LinkedList_getNext(item)) {
        const char* name = LinkedList_getData(item);
        if (name) names[names_count++] = name;
    }
    qsort(names, (size_t)names_count, sizeof(*names), compare_names);
    bool okay = true;
    for (int i = 0; i < names_count; ++i) {
        const char* name = names[i];
        const char* fc = strchr(name, '$');
        if (!fc || (strncmp(fc, "$ST$", 4) && strncmp(fc, "$MX$", 4))) continue;
        const char* leaf = strrchr(fc + 4, '$');
        if (!leaf || !strcmp(leaf, "$q") || !strcmp(leaf, "$t")) continue;
        size_t length = strlen(name);
        if (i + 1 < names_count && !strncmp(name, names[i + 1], length) && names[i + 1][length] == '$')
            continue;
        char reference[160];
        int n = snprintf(reference, sizeof(reference), "%s/%.*s.%s", domain, (int)(fc - name),
                         name, fc + 4);
        if (n < 0 || (size_t)n >= sizeof(reference) || strpbrk(reference, ",\r\n\"")) continue;
        for (char* ch = reference; *ch; ++ch) if (*ch == '$') *ch = '.';
        if (*count == MAX_POINTS) { okay = false; break; }
        if (printf("%s,mms,%s,%.2s,,,,0,1,0\n", reference, alias, fc + 1) < 0) {
            okay = false; break;
        }
        (*count)++;
    }
    free(names);
    LinkedList_destroy(variables);
    return okay;
}

int mms_site_inventory(const char* config)
{
    MmsSite* site = mms_site_create(config, NULL);
    if (!site) return 1;
    puts("iec_status_path,source,ied_alias,remote_fc,common_address,ioa,status_type_id,iec101,iec104,enabled");
    bool okay = true;
    int count = 0;
    for (int i = 0; i < site->ied_count; ++i) {
        Endpoint* endpoint = &site->ieds[i];
        IedConnection connection = IedConnection_create();
        if (!connection) { okay = false; break; }
        IedConnection_setConnectTimeout(connection, endpoint->timeout_ms);
        IedConnection_setRequestTimeout(connection, endpoint->timeout_ms);
        IedClientError error;
        IedConnection_connect(connection, &error, endpoint->host, endpoint->port);
        LinkedList devices = error == IED_ERROR_OK ? IedConnection_getLogicalDeviceList(connection, &error) : NULL;
        bool listed = devices && error == IED_ERROR_OK && !strpbrk(endpoint->alias, ",\r\n\"");
        if (listed) {
            for (LinkedList entry = LinkedList_getNext(devices); entry; entry = LinkedList_getNext(entry)) {
                const char* device = LinkedList_getData(entry);
                if (device && !inventory_device(connection, device, endpoint->alias, &count))
                    listed = false;
                if (count == MAX_POINTS) break;
            }
        }
        if (devices) LinkedList_destroy(devices);
        IedConnection_destroy(connection);
        if (!listed) {
            fprintf(stderr, "MMS inventory: incomplete browse for %s\n", endpoint->alias);
            okay = false;
        }
        if (count == MAX_POINTS) {
            fprintf(stderr, "MMS inventory: reached %d candidate points\n", MAX_POINTS);
            okay = false;
            break;
        }
    }
    mms_site_destroy(site);
    return okay && !ferror(stdout) ? 0 : 1;
}
