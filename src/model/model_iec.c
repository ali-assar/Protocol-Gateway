/*
 * File: model_iec.c
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Builds the dynamic IEC 61850 model and starts the MMS server.
 */

#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <ctype.h>
#include <strings.h>
#include <stdbool.h>
#include <signal.h>

#include "model_iec.h"
#include "icd_parser.h"
/* includes برای کنترل نمونه‌ای حذف شد */

#include "iec61850_common.h"
#include "iec61850_server.h"
#include "iec61850_dynamic_model.h"
#include "iec61850_model.h"
#include "mms_value.h"
#include "bridges/modbus/modbus_bridge.h"
#include "bridges/spa/spa_bridge.h"
#include "bridges/iec60870/iec60870_bridge.h"

static volatile sig_atomic_t server_stop_requested = 0;

static void request_server_stop(int signum)
{
    (void)signum;
    server_stop_requested = 1;
}

typedef struct {
    char path[128];
    DAInfo info;
} DoDaEntry;

typedef struct {
    DoDaEntry* items;
   size_t count;
   size_t capacity;
   bool is_dpc;
} DoDaCollector;

typedef struct {
    ServerCtx* ctx;
    char hostLd[64];
    char hostLn[64];
    char hostLnType[64];
    DataSet* dataset;
} DataSetBuildCtx;

typedef struct {
    ServerCtx* ctx;
    size_t lnCount;
} LnBuildCtx;

typedef struct {
    LogicalNode* ln;
} LnDoBuildCtx;

static LogicalDevice* serverctx_get_ld(ServerCtx* ctx, const char* name)
{
    if (!ctx || !name)
        return NULL;
    for (size_t i = 0; i < ctx->ld_count; ++i) {
        if (strcmp(ctx->ld_cache[i].name, name) == 0)
        {
            return ctx->ld_cache[i].ld;
        }
    }
    return NULL;
}

static LogicalDevice* serverctx_register_ld(ServerCtx* ctx, const char* name)
{
    if (!ctx || !name || !*name)
        return NULL;

    LogicalDevice* existing = serverctx_get_ld(ctx, name);
    if (existing)
    {
        return existing;
    }

    LogicalDevice* ld = LogicalDevice_create(name, ctx->model);
    if (!ld)
        return NULL;

    if (ctx->ld_count < (sizeof(ctx->ld_cache) / sizeof(ctx->ld_cache[0]))) {
        strncpy(ctx->ld_cache[ctx->ld_count].name, name, sizeof(ctx->ld_cache[ctx->ld_count].name) - 1);
        ctx->ld_cache[ctx->ld_count].name[sizeof(ctx->ld_cache[ctx->ld_count].name) - 1] = '\0';
        ctx->ld_cache[ctx->ld_count].ld = ld;
        ctx->ld_count++;
    }

    return ld;
}

static void canonical_ld_name(const char* src, char dest[64])
{
    if (src && *src)
        snprintf(dest, 64, "%s", src);
    else
        snprintf(dest, 64, "LD0");
}

static void append_token(char* dest, size_t destSize, const char* token)
{
    if (!dest || destSize == 0 || !token || !*token)
        return;
    size_t len = strlen(dest);
    if (len >= destSize - 1)
        return;
    size_t remaining = destSize - len - 1;
    size_t copyLen = strlen(token);
    if (copyLen > remaining)
        copyLen = remaining;
    memcpy(dest + len, token, copyLen);
    dest[len + copyLen] = '\0';
}

/* ---------- helpers ---------- */

// model_iec.c


static void collector_reserve(DoDaCollector* col, size_t needed) {
    if (col->capacity >= needed)
        return;
    size_t newCap = col->capacity ? col->capacity * 2 : 16;
    while (newCap < needed)
        newCap *= 2;
    DoDaEntry* items = realloc(col->items, newCap * sizeof(DoDaEntry));
    if (!items) {
        fprintf(stderr, "❌ OOM while expanding DA collector\n");
        return;
    }
    col->items = items;
    col->capacity = newCap;
}

static void collector_add(DoDaCollector* col, const char* path, const DAInfo* info) {
    if (!path || !info)
        return;
    collector_reserve(col, col->count + 1);
    if (col->capacity < col->count + 1)
        return;
    DoDaEntry* entry = &col->items[col->count++];
    memset(entry, 0, sizeof(*entry));
    strncpy(entry->path, path, sizeof(entry->path) - 1);
    entry->info = *info;
}

static void collect_da_callback(const char* path, const DAInfo* info, void* ctx) {
    collector_add((DoDaCollector*)ctx, path, info);
}

static int path_depth(const char* path) {
    int depth = 0;
    if (!path) return depth;
    for (const char* p = path; *p; ++p)
        if (*p == '.') depth++;
    return depth;
}

static int compare_entries_by_depth(const void* a, const void* b) {
    const DoDaEntry* ea = (const DoDaEntry*)a;
    const DoDaEntry* eb = (const DoDaEntry*)b;
    int da = path_depth(ea->path);
    int db = path_depth(eb->path);
    if (da != db)
        return (da < db) ? -1 : 1;
    return strcmp(ea->path, eb->path);
}

static const DoDaEntry* collector_find(const DoDaCollector* col, const char* path) {
    if (!col || !path)
        return NULL;
    for (size_t i = 0; i < col->count; ++i) {
        if (strcmp(col->items[i].path, path) == 0)
            return &col->items[i];
    }
    return NULL;
}

static FunctionalConstraint fc_from_string(const char* fcStr) {
    if (!fcStr || !*fcStr)
        return IEC61850_FC_NONE;
    FunctionalConstraint fc = FunctionalConstraint_fromString(fcStr);
    if (fc == IEC61850_FC_NONE)
        fc = IEC61850_FC_ST;
    return fc;
}

static DataAttributeType type_from_btype(const char* bType) {
    if (!bType || !*bType)
        return IEC61850_CONSTRUCTED;
    if (!strcasecmp(bType, "BOOLEAN")) return IEC61850_BOOLEAN;
    if (!strcasecmp(bType, "INT8")) return IEC61850_INT8;
    if (!strcasecmp(bType, "INT16")) return IEC61850_INT16;
    if (!strcasecmp(bType, "INT32")) return IEC61850_INT32;
    if (!strcasecmp(bType, "INT64")) return IEC61850_INT64;
    if (!strcasecmp(bType, "INT8U")) return IEC61850_INT8U;
    if (!strcasecmp(bType, "INT16U")) return IEC61850_INT16U;
    if (!strcasecmp(bType, "INT24U")) return IEC61850_INT24U;
    if (!strcasecmp(bType, "INT32U")) return IEC61850_INT32U;
    if (!strcasecmp(bType, "FLOAT32")) return IEC61850_FLOAT32;
    if (!strcasecmp(bType, "FLOAT64")) return IEC61850_FLOAT64;
    if (!strcasecmp(bType, "ENUM")) return IEC61850_ENUMERATED;
    if (!strcasecmp(bType, "DBPOS")) return IEC61850_ENUMERATED;
    if (!strcasecmp(bType, "QUALITY")) return IEC61850_QUALITY;
    if (!strcasecmp(bType, "TIMESTAMP")) return IEC61850_TIMESTAMP;
    if (!strcasecmp(bType, "CHECK")) return IEC61850_CHECK;
    if (!strcasecmp(bType, "OCTET64")) return IEC61850_OCTET_STRING_64;
    if (!strcasecmp(bType, "OCTET6")) return IEC61850_OCTET_STRING_6;
    if (!strcasecmp(bType, "OCTET8")) return IEC61850_OCTET_STRING_8;
    if (!strcasecmp(bType, "VISSTRING32")) return IEC61850_VISIBLE_STRING_32;
    if (!strcasecmp(bType, "VISSTRING64")) return IEC61850_VISIBLE_STRING_64;
    if (!strcasecmp(bType, "VISSTRING65")) return IEC61850_VISIBLE_STRING_65;
    if (!strcasecmp(bType, "VISSTRING129")) return IEC61850_VISIBLE_STRING_129;
    if (!strcasecmp(bType, "VISSTRING255")) return IEC61850_VISIBLE_STRING_255;
    if (!strcasecmp(bType, "UNICODE255")) return IEC61850_UNICODE_STRING_255;
    if (!strcasecmp(bType, "ENTRYTIME")) return IEC61850_ENTRY_TIME;
    if (!strcasecmp(bType, "OPTFlds")) return IEC61850_OPTFLDS;
    if (!strcasecmp(bType, "TRGOPS")) return IEC61850_TRGOPS;
    if (!strcasecmp(bType, "OBJREF")) return IEC61850_VISIBLE_STRING_129;
    if (!strcasecmp(bType, "STRUCT")) return IEC61850_CONSTRUCTED;
    return IEC61850_VISIBLE_STRING_255;
}


static LogicalDevice* get_or_create_ld(ServerCtx* ctx, const char* ldName) {
    if (!ctx)
        return NULL;
    char canonical[64];
    canonical_ld_name(ldName, canonical);
    LogicalDevice* ld = serverctx_get_ld(ctx, canonical);
    if (ld)
        return ld;
    return serverctx_register_ld(ctx, canonical);
}

static LogicalNode* get_or_create_ln(LogicalDevice* ld, const char* lnName) {
    LinkedList ch = ModelNode_getChildren((ModelNode*)ld);
    LogicalNode* found = NULL;
    for (LinkedList it = ch; it; it = it->next) {
        LogicalNode* ln = (LogicalNode*) it->data;
        if (!ln)
            continue;
        const char* childName = ModelNode_getName((ModelNode*)ln);
        if (!childName)
            continue;
        if (strcmp(lnName, childName) == 0) {
            found = ln;
            break;
        }
    }
    /* Children list is a snapshot; node data belongs to the IedModel — do not Memory_free LN pointers */
    LinkedList_destroyStatic(ch);
    if (found)
        return found;
    return LogicalNode_create(lnName, ld);
}

static void build_trace(const char* step)
{
    if (!step)
        return;
    fprintf(stderr, "dyn-io: %s\n", step);
    fflush(stderr);
}

static void ensure_da_path(ModelNode* doNode, const DoDaCollector* col, const DoDaEntry* entry)
{
    if (!entry)
        return;

    char partial[128];
    partial[0] = '\0';
    ModelNode* current = doNode;
    const char* cursor = entry->path;

    bool underCO = false;
    while (cursor && *cursor) {
        const char* dot = strchr(cursor, '.');
        size_t tokenLen = dot ? (size_t)(dot - cursor) : strlen(cursor);
        if (tokenLen >= sizeof(partial))
            tokenLen = sizeof(partial) - 1;
        char token[128];
        memcpy(token, cursor, tokenLen);
        token[tokenLen] = '\0';

        if (partial[0])
            append_token(partial, sizeof(partial), ".");
        append_token(partial, sizeof(partial), token);

        const DoDaEntry* meta = collector_find(col, partial);
        if (!meta)
            break;

        bool isLeaf = (dot == NULL);
        DataAttributeType attrType = IEC61850_CONSTRUCTED;
        if (!strcasecmp(meta->info.bType, "Struct"))
            attrType = IEC61850_CONSTRUCTED;
        else if (isLeaf)
            attrType = type_from_btype(meta->info.bType);

        if (col && col->is_dpc && isLeaf) {
            if (strcmp(partial, "Oper.ctlVal") == 0 || strcmp(partial, "Cancel.ctlVal") == 0)
                attrType = IEC61850_ENUMERATED;
        }

        ModelNode* next = ModelNode_getChild(current, token);
        if (!next) {
            FunctionalConstraint fc;
            if (!underCO && (strcmp(token, "Oper") == 0 || strcmp(token, "Cancel") == 0 || strcmp(token, "SBO") == 0 || strcmp(token, "SBOw") == 0))
                underCO = true;
            if (underCO)
                fc = IEC61850_FC_CO;
            else
                fc = fc_from_string(meta->info.fc);
            next = (ModelNode*) DataAttribute_create(token, current, attrType, fc, meta->info.trgOps, 0, 0);
        }

        current = next;
        if (!dot)
            break;
        cursor = dot + 1;
    }
}

static void build_do_from_icd(ModelNode* doNode, const DOInfo* doInfo)
{
    if (!doNode || !doInfo)
        return;

    DoDaCollector col = {0};
    col.is_dpc = (doInfo->cdc[0] && !strcasecmp(doInfo->cdc, "DPC"));
    icd_foreach_da(doInfo->do_type_id, collect_da_callback, &col);
    if (col.count == 0) {
        free(col.items);
        return;
    }

    qsort(col.items, col.count, sizeof(DoDaEntry), compare_entries_by_depth);

    /* Ensure Oper/Cancel immediate children are created in expected order (like examples) */
    const char* oper_fields_7[] = { "ctlVal", "operTm", "origin", "ctlNum", "T", "Test", "Check" };
    const char* oper_fields_6[] = { "ctlVal",            "origin", "ctlNum", "T", "Test", "Check" };
    const char* cancel_fields_6[] = { "ctlVal", "operTm", "origin", "ctlNum", "T", "Test" };
    const char* cancel_fields_5[] = { "ctlVal",           "origin", "ctlNum", "T", "Test" };

    /* helper to create a DA child with FC=CO and type from DAInfo */
    ModelNode* create_child_fc_co(ModelNode* parent, const char* name, const DAInfo* info)
    {
        if (!parent || !name || !info) return NULL;
        ModelNode* n = ModelNode_getChild(parent, name);
        if (n) return n;
        DataAttributeType at = IEC61850_CONSTRUCTED;
        if (strcasecmp(info->bType, "Struct") != 0)
            at = type_from_btype(info->bType);
        return (ModelNode*) DataAttribute_create(name, parent, at, IEC61850_FC_CO, info->trgOps, 0, 0);
    }

    /* Ensure Oper immediate children in fixed order */
    bool has_oper = icd_da_exists(doInfo->do_type_id, "Oper.ctlVal");
    if (has_oper) {
        ModelNode* oper = ModelNode_getChild(doNode, "Oper");
        if (!oper)
            oper = (ModelNode*) DataAttribute_create("Oper", doNode, IEC61850_CONSTRUCTED, IEC61850_FC_CO, 0, 0, 0);

        bool has_operTm = icd_da_exists(doInfo->do_type_id, "Oper.operTm");
        const char** fields = has_operTm ? oper_fields_7 : oper_fields_6;
        size_t field_count = has_operTm ? 7 : 6;
        for (size_t i = 0; i < field_count; ++i) {
            char path[64];
            snprintf(path, sizeof(path), "Oper.%s", fields[i]);
            DAInfo inf;
            if (icd_find_da_info(doInfo->do_type_id, path, &inf))
                create_child_fc_co(oper, fields[i], &inf);
        }
    }

    /* Ensure Cancel immediate children in fixed order (if exists) */
    bool has_cancel = icd_da_exists(doInfo->do_type_id, "Cancel.ctlVal");
    if (has_cancel) {
        ModelNode* cancel = ModelNode_getChild(doNode, "Cancel");
        if (!cancel)
            cancel = (ModelNode*) DataAttribute_create("Cancel", doNode, IEC61850_CONSTRUCTED, IEC61850_FC_CO, 0, 0, 0);

        bool has_cancel_operTm = icd_da_exists(doInfo->do_type_id, "Cancel.operTm");
        const char** fields = has_cancel_operTm ? cancel_fields_6 : cancel_fields_5;
        size_t field_count = has_cancel_operTm ? 6 : 5;
        for (size_t i = 0; i < field_count; ++i) {
            char path[64];
            snprintf(path, sizeof(path), "Cancel.%s", fields[i]);
            DAInfo inf;
            if (icd_find_da_info(doInfo->do_type_id, path, &inf))
                create_child_fc_co(cancel, fields[i], &inf);
        }
    }

    /* Ensure SBOw immediate children in fixed order (if exists) */
    bool has_sbow = icd_da_exists(doInfo->do_type_id, "SBOw.ctlVal");
    if (has_sbow) {
        ModelNode* sbow = ModelNode_getChild(doNode, "SBOw");
        if (!sbow)
            sbow = (ModelNode*) DataAttribute_create("SBOw", doNode, IEC61850_CONSTRUCTED, IEC61850_FC_CO, 0, 0, 0);

        bool has_sbow_operTm = icd_da_exists(doInfo->do_type_id, "SBOw.operTm");
        const char** fields = has_sbow_operTm ? oper_fields_7 : oper_fields_6;
        size_t field_count = has_sbow_operTm ? 7 : 6;
        for (size_t i = 0; i < field_count; ++i) {
            char path[64];
            snprintf(path, sizeof(path), "SBOw.%s", fields[i]);
            DAInfo inf;
            if (icd_find_da_info(doInfo->do_type_id, path, &inf))
                create_child_fc_co(sbow, fields[i], &inf);
        }
    }

    for (size_t i = 0; i < col.count; ++i)
        ensure_da_path(doNode, &col, &col.items[i]);

    free(col.items);
}

static ModelNode* ensure_do_from_icd(LogicalNode* ln, const char* do_name, const DOInfo* doInfo)
{
    ModelNode* existing = ModelNode_getChild((ModelNode*)ln, do_name);
    if (existing)
        return existing;

    if (!doInfo)
    {
        fprintf(stderr, "❌ missing DO info for %s\n", do_name);
        return NULL;
    }

    DataObject* newDo = DataObject_create(do_name, (ModelNode*)ln, 0);
    if (!newDo)
    {
        fprintf(stderr, "❌ DataObject_create failed for %s\n", do_name);
        return NULL;
    }

    build_do_from_icd((ModelNode*)newDo, doInfo);
    return (ModelNode*)newDo;
}

static void do_build_callback(const char* doName, const DOInfo* info, void* ctx)
{
    if (!doName || !info || !ctx)
        return;

    LnDoBuildCtx* buildCtx = (LnDoBuildCtx*)ctx;
    ensure_do_from_icd(buildCtx->ln, doName, info);
}

static void ln_instance_callback(const LNInstanceInfo* info, void* ctx)
{
    if (!info || !ctx)
        return;

    LnBuildCtx* buildCtx = (LnBuildCtx*)ctx;

    char ldName[64];
    if (info->ldInst[0])
        snprintf(ldName, sizeof(ldName), "%s", info->ldInst);
    else
        snprintf(ldName, sizeof(ldName), "LD0");

    LogicalDevice* ld = get_or_create_ld(buildCtx->ctx, ldName);
    const char* lnName = info->lnName[0] ? info->lnName : "LLN0";
    LogicalNode* ln = get_or_create_ln(ld, lnName);
    if (!ln) {
        return;
    }

    LnDoBuildCtx doCtx = { .ln = ln };
    icd_foreach_do(info->lnType, do_build_callback, &doCtx);

    buildCtx->lnCount++;
}

static void ld_precreate_callback(const LNInstanceInfo* info, void* ctx)
{
    if (!info || !ctx)
        return;
    ServerCtx* server = (ServerCtx*)ctx;
    char ldName[64];
    canonical_ld_name(info->ldInst, ldName);
    serverctx_register_ld(server, ldName);
}

/* Ensure that DA paths like "stVal" or "Oper.ctlVal" exist under the DO (without manual creation) */
static void compose_ln_from_parts(const char* prefix, const char* lnClass, const char* inst, char out[64])
{
    out[0] = '\0';
    if (prefix && *prefix)
        append_token(out, 64, prefix);
    if (lnClass && *lnClass)
        append_token(out, 64, lnClass);
    if (inst && *inst)
        append_token(out, 64, inst);
}

static void dataset_member_callback(const FCDAInfo* info, void* ctx)
{
    if (!info || !ctx)
        return;

    DataSetBuildCtx* dctx = (DataSetBuildCtx*)ctx;
    char targetLd[64];
    if (info->ldInst[0]) {
        strncpy(targetLd, info->ldInst, sizeof(targetLd) - 1);
        targetLd[sizeof(targetLd) - 1] = '\0';
    }
    else {
        strncpy(targetLd, dctx->hostLd, sizeof(targetLd) - 1);
        targetLd[sizeof(targetLd) - 1] = '\0';
    }
    if (!targetLd[0]) {
        strncpy(targetLd, "LD0", sizeof(targetLd) - 1);
        targetLd[sizeof(targetLd) - 1] = '\0';
    }

    LogicalDevice* ld = get_or_create_ld(dctx->ctx, targetLd);

    char targetLn[64];
    if (info->lnClass[0] || info->lnInst[0] || info->prefix[0]) {
        compose_ln_from_parts(info->prefix, info->lnClass, info->lnInst, targetLn);
    }
    else {
        strncpy(targetLn, dctx->hostLn, sizeof(targetLn) - 1);
        targetLn[sizeof(targetLn) - 1] = '\0';
    }
    if (!targetLn[0]) {
        strncpy(targetLn, dctx->hostLn, sizeof(targetLn) - 1);
        targetLn[sizeof(targetLn) - 1] = '\0';
    }

    LogicalNode* ln = get_or_create_ln(ld, targetLn);

    char targetLnType[64] = {0};
    if (!icd_find_ln_type_by_parts(targetLd, info->prefix, info->lnClass, info->lnInst, targetLnType))
        icd_find_ln_type_by_name(targetLd, targetLn, targetLnType);
    if (!targetLnType[0] && strcmp(targetLd, dctx->hostLd) == 0 && strcmp(targetLn, dctx->hostLn) == 0)
        snprintf(targetLnType, sizeof(targetLnType), "%s", dctx->hostLnType);

    if (info->doName[0]) {
        DOInfo di = {0};
        if (targetLnType[0] && icd_find_do_info(targetLnType, info->doName, &di))
            ensure_do_from_icd(ln, info->doName, &di);
    }

    char variable[256];
    const char* fc = info->fc[0] ? info->fc : "ST";

    char doBuf[128] = {0};
    if (info->doName[0]) {
        strncpy(doBuf, info->doName, sizeof(doBuf) - 1);
        for (char* p = doBuf; *p; ++p)
            if (*p == '.')
                *p = '$';
    }

    char daBuf[128] = {0};
    if (info->daName[0]) {
        strncpy(daBuf, info->daName, sizeof(daBuf) - 1);
        for (char* p = daBuf; *p; ++p)
            if (*p == '.')
                *p = '$';
    }

    snprintf(variable, sizeof(variable), "%s/%s$%s", targetLd, targetLn, fc);

    if (doBuf[0]) {
        strncat(variable, "$", sizeof(variable) - strlen(variable) - 1);
        strncat(variable, doBuf, sizeof(variable) - strlen(variable) - 1);
    }

    if (daBuf[0]) {
        strncat(variable, "$", sizeof(variable) - strlen(variable) - 1);
        strncat(variable, daBuf, sizeof(variable) - strlen(variable) - 1);
    }

    DataSetEntry_create(dctx->dataset, variable, -1, NULL);
}

static void dataset_callback(const char* ldInst, const char* lnName, const char* dsName, void* ctx)
{
    if (!ctx || !dsName)
        return;

    ServerCtx* server = (ServerCtx*)ctx;
    char hostLd[64];
    if (ldInst && *ldInst)
        snprintf(hostLd, sizeof(hostLd), "%s", ldInst);
    else
        snprintf(hostLd, sizeof(hostLd), "LD0");

    char hostLn[64];
    if (lnName && *lnName)
        snprintf(hostLn, sizeof(hostLn), "%s", lnName);
    else
        snprintf(hostLn, sizeof(hostLn), "LLN0");

    LogicalDevice* ld = get_or_create_ld(server, hostLd);
    LogicalNode* ln = get_or_create_ln(ld, hostLn);
    DataSet* ds = DataSet_create(dsName, ln);
    if (!ds)
        return;

    DataSetBuildCtx buildCtx;
    memset(&buildCtx, 0, sizeof(buildCtx));
    buildCtx.ctx = server;
    snprintf(buildCtx.hostLd, sizeof(buildCtx.hostLd), "%s", hostLd);
    snprintf(buildCtx.hostLn, sizeof(buildCtx.hostLn), "%s", hostLn);
    if (!icd_find_ln_type_by_name(hostLd, hostLn, buildCtx.hostLnType))
        buildCtx.hostLnType[0] = '\0';
    buildCtx.dataset = ds;

    icd_foreach_dataset_fcda(ldInst, lnName, dsName, dataset_member_callback, &buildCtx);
}

static void create_datasets(ServerCtx* ctx)
{
    if (!ctx || !ctx->model)
        return;
    icd_foreach_dataset(dataset_callback, ctx);
}

static const char* extract_dataset_name(const char* dsRef, char out[96])
{
    if (!dsRef || !*dsRef) {
        out[0] = '\0';
        return out;
    }
    /* If ref contains '$', dataset name is after the last '$' */
    const char* lastDollar = strrchr(dsRef, '$');
    if (lastDollar && *(lastDollar + 1)) {
        snprintf(out, 96, "%s", lastDollar + 1);
        return out;
    }
    /* Otherwise, assume it is already just the name */
    snprintf(out, 96, "%s", dsRef);
    return out;
}

static void report_callback(const ReportControlInfo* info, void* ctx)
{
    if (!info || !ctx)
        return;

    ServerCtx* server = (ServerCtx*)ctx;

    char ldName[64];
    canonical_ld_name(info->ldInst, ldName);
    LogicalDevice* ld = get_or_create_ld(server, ldName);
    if (!ld)
        return;

    const char* lnName = (info->lnName[0]) ? info->lnName : "LLN0";
    LogicalNode* ln = get_or_create_ln(ld, lnName);
    if (!ln)
        return;

    char dsName[96] = {0};
    const char* dataSetStr = NULL;
    if (info->dataSet[0]) {
        /* libiec61850 RCB expects dataset name (LN-local); the stack will prefix LD/LN$ internally */
        dataSetStr = extract_dataset_name(info->dataSet, dsName);
    }

    unsigned count = (info->rptEnabledMax > 0) ? info->rptEnabledMax : 1;

    for (unsigned idx = 1; idx <= count; ++idx) {
        char nameBuf[96];
        char rptIdBuf[160];

        if (count > 1)
            snprintf(nameBuf, sizeof(nameBuf), "%s%02u", info->name, idx);
        else
            snprintf(nameBuf, sizeof(nameBuf), "%s", info->name);

        const char* rptIdStr = NULL;
        if (info->rptId[0]) {
            if (count > 1) {
                snprintf(rptIdBuf, sizeof(rptIdBuf), "%s%02u", info->rptId, idx);
                rptIdStr = rptIdBuf;
            } else {
                rptIdStr = info->rptId;
            }
        }

        ReportControlBlock* rcb = ReportControlBlock_create(nameBuf,
                                                            ln,
                                                            rptIdStr,
                                                            info->buffered ? true : false,
                                                            dataSetStr,
                                                            info->confRev,
                                                            info->trgOps,
                                                            info->optFields,
                                                            info->bufTime,
                                                            info->intgPd);
        if (!rcb) {
            fprintf(stderr, "❌ Failed to create ReportControlBlock %s\n", nameBuf);
            continue;
        }
    }
}

static void create_reports(ServerCtx* ctx)
{
    if (!ctx || !ctx->model)
        return;
    icd_foreach_report(report_callback, ctx);
}

static int goose_time_ms_or_default(int t, int default_ms)
{
    return (t >= 0) ? t : default_ms;
}

/* The GoCB appID maps to the GOOSE goID on the wire (mms_goose.c: GoosePublisher_setGoID).
 * Subscribers configured from the same SCL expect goID == <GSEControl appID="...">, which for
 * Siemens is a path-like string containing '/'. It must be published verbatim; the MMS GoID is a
 * VisibleString129 so even the long Siemens paths (<=127 chars) fit. Falling back to the GoCB name
 * only when SCL provides no appID. */
static const char* goose_mms_appid(const GooseControlInfo* info)
{
    if (!info)
        return "";
    if (info->appId[0])
        return info->appId;
    return info->name;
}

static void goose_callback(const GooseControlInfo* info, void* ctx)
{
    if (!info || !ctx)
        return;

    ServerCtx* server = (ServerCtx*)ctx;

    char ldName[64];
    canonical_ld_name(info->ldInst, ldName);
    LogicalDevice* ld = get_or_create_ld(server, ldName);
    if (!ld)
        return;

    const char* lnName = (info->lnName[0]) ? info->lnName : "LLN0";
    LogicalNode* ln = get_or_create_ln(ld, lnName);
    if (!ln)
        return;

    char dsLocal[96] = {0};
    const char* dataSetStr = NULL;
    if (info->dataSet[0])
        dataSetStr = extract_dataset_name(info->dataSet, dsLocal);

    if (!dataSetStr || !dataSetStr[0]) {
        fprintf(stderr, "⚠️  GOOSE GoCB '%s': missing datSet; skipping\n", info->name);
        return;
    }

    const char* appStr = goose_mms_appid(info);
    int minTime = goose_time_ms_or_default(info->minTime, 4);
    int maxTime = goose_time_ms_or_default(info->maxTime, 1000);
    if (maxTime < minTime)
        maxTime = minTime;

    char step[256];
    snprintf(step, sizeof(step), "GOOSE creating GoCB '%s' on %s/%s", info->name, ldName, lnName);
    build_trace(step);

    GSEControlBlock* gcb = GSEControlBlock_create(info->name,
                                                  ln,
                                                  appStr,
                                                  dataSetStr,
                                                  info->confRev,
                                                  info->fixedOffs ? true : false,
                                                  minTime,
                                                  maxTime);
    if (!gcb) {
        fprintf(stderr, "❌ Failed to create GSEControlBlock %s\n", info->name);
        return;
    }

    uint8_t mac[6];
    uint16_t vlanId = 0;
    uint8_t vlanPrio = 4;
    uint16_t ethApp = 0x1000;

    if (info->has_comm_address) {
        memcpy(mac, info->dstMac, 6);
        vlanId = info->vlanId;
        vlanPrio = info->vlanPriority;
        ethApp = info->ethAppId ? info->ethAppId : 0x1000;
    }
    else {
        mac[0] = 0x01;
        mac[1] = 0x0c;
        mac[2] = 0xcd;
        mac[3] = 0x01;
        mac[4] = 0x00;
        mac[5] = 0x01;
    }

    PhyComAddress* pa = PhyComAddress_create(vlanPrio, vlanId, ethApp, mac);
    if (pa)
        GSEControlBlock_addPhyComAddress(gcb, pa);

    fprintf(stdout, "GOOSE GoCB '%s' → dataset '%s' (goID '%s', APPID 0x%04x)\n",
            info->name, dataSetStr ? dataSetStr : "(none)",
            appStr ? appStr : "", (unsigned)ethApp);
    fflush(stdout);
}

static void create_goose_controls(ServerCtx* ctx)
{
    if (!ctx || !ctx->model || !ctx->goose_model_enable)
        return;
    build_trace("building GOOSE control blocks");
    icd_foreach_goose(goose_callback, ctx);
    build_trace("GOOSE control blocks done");
}

/* ---------- Build the dynamic model using the ICD data ---------- */

int build_model_from_icd(ServerCtx* ctx)
{
    if (!ctx)
        return -1;

    const char* iedName = icd_get_selected_ied_name();
    if (!iedName || !*iedName)
        iedName = "DYN_IED";

    build_trace("creating IedModel");
    ctx->model = IedModel_create(iedName);
    IedModel_setIedNameForDynamicModel(ctx->model, iedName);

    ctx->ld_count = 0;
    build_trace("pre-creating logical devices");
    icd_foreach_ln_instance(ld_precreate_callback, ctx);

    LnBuildCtx lnCtx = { .ctx = ctx, .lnCount = 0 };
    build_trace("building logical nodes and DOs");
    icd_foreach_ln_instance(ln_instance_callback, &lnCtx);

    char step[64];
    snprintf(step, sizeof(step), "logical nodes built: %zu", lnCtx.lnCount);
    build_trace(step);

    build_trace("creating datasets");
    create_datasets(ctx);
    build_trace("creating reports");
    create_reports(ctx);
    create_goose_controls(ctx);

    fprintf(stdout, "ICD build summary: logical-nodes=%zu\n", lnCtx.lnCount);
    fflush(stdout);

    return 0;
}

static void fb_apply_bit_uint32(bool bit_value, int bit_index, uint32_t* target)
{
    if (bit_value)
        *target |= (uint32_t)(1u << bit_index);
    else
        *target &= ~(uint32_t)(1u << bit_index);
}

static void fb_apply_bit_int64(bool bit_value, int bit_index, int64_t* target)
{
    if (bit_value)
        *target |= (int64_t)1 << bit_index;
    else
        *target &= ~((int64_t)1 << bit_index);
}

void fieldbus_binding_apply_uint16(ServerCtx* ctx, MapBinding* binding, uint16_t rawValue)
{
    if (!ctx || !ctx->server || !binding || !binding->attribute || !binding->row)
        return;

    MapRow* row = binding->row;
    DataAttribute* da = binding->attribute;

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
        case IEC61850_FLOAT32: {
            if (row->bit_index >= 0) {
                IedServer_unlockDataModel(ctx->server);
                fprintf(stderr, "⚠️  Fieldbus: bit-index mapping is not supported for FLOAT32 (%s)\n",
                        row->iec_path);
                binding->disabled = true;
                return;
            }
            IedServer_updateFloatAttributeValue(ctx->server, da, (float)rawValue);
            break;
        }
        case IEC61850_FLOAT64: {
            if (row->bit_index >= 0) {
                IedServer_unlockDataModel(ctx->server);
                fprintf(stderr, "⚠️  Fieldbus: bit-index mapping is not supported for FLOAT64 (%s)\n",
                        row->iec_path);
                binding->disabled = true;
                return;
            }
            {
                MmsValue* mv = MmsValue_newDouble((double)rawValue);
                if (mv) {
                    IedServer_updateAttributeValue(ctx->server, da, mv);
                    MmsValue_delete(mv);
                }
            }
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
                fb_apply_bit_int64(bitVal, row->bit_index, &current);
                newVal = current;
            } else {
                newVal = rawValue;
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
                fb_apply_bit_uint32(bitVal, row->bit_index, &current);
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
                fb_apply_bit_uint32(bitVal, row->bit_index, &current);
            else
                current = rawValue;
            IedServer_updateBitStringAttributeValue(ctx->server, da, current);
            break;
        }
        case IEC61850_QUALITY: {
            uint32_t current = IedServer_getBitStringAttributeValue(ctx->server, da);
            if (row->bit_index >= 0)
                fb_apply_bit_uint32(bitVal, row->bit_index, &current);
            else
                current = rawValue;
            IedServer_updateBitStringAttributeValue(ctx->server, da, current);
            break;
        }
        default:
            IedServer_unlockDataModel(ctx->server);
            fprintf(stderr, "⚠️  Fieldbus: attribute type %d not supported for %s\n",
                    type, row->iec_path);
            binding->disabled = true;
            return;
    }

    IedServer_unlockDataModel(ctx->server);
}

static void fb_trim_cpy(char* dst, size_t dstsz, const char* src)
{
    if (!dst || dstsz == 0)
        return;
    dst[0] = '\0';
    if (!src)
        return;
    while (*src && isspace((unsigned char)*src))
        src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1]))
        len--;
    size_t n = len < dstsz - 1 ? len : dstsz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void fieldbus_binding_apply_ascii_value(ServerCtx* ctx, MapBinding* binding, const char* text)
{
    if (!ctx || !binding || !binding->row || !binding->attribute || !text)
        return;

    char tmp[64];
    fb_trim_cpy(tmp, sizeof(tmp), text);
    if (!tmp[0])
        return;

    MapRow* row = binding->row;
    DataAttribute* da = binding->attribute;
    DataAttributeType type = DataAttribute_getType(da);

    /* Floating-point measurements from SPA ASCII */
    if (type == IEC61850_FLOAT32 || type == IEC61850_FLOAT64) {
        char* end = NULL;
        double dv = strtod(tmp, &end);
        if (end == tmp) {
            fprintf(stderr, "⚠️  SPA: non-numeric text '%s' for %s\n", tmp, row->iec_path);
            return;
        }
        IedServer_lockDataModel(ctx->server);
        if (type == IEC61850_FLOAT32)
            IedServer_updateFloatAttributeValue(ctx->server, da, (float)dv);
        else {
            MmsValue* mv = MmsValue_newDouble(dv);
            if (mv) {
                IedServer_updateAttributeValue(ctx->server, da, mv);
                MmsValue_delete(mv);
            }
        }
        IedServer_unlockDataModel(ctx->server);
        return;
    }

    /* Integer / enum-style */
    char* end = NULL;
    long lv = strtol(tmp, &end, 0);
    if (end == tmp) {
        if (!strcasecmp(tmp, "true") || !strcasecmp(tmp, "on"))
            lv = 1;
        else if (!strcasecmp(tmp, "false") || !strcasecmp(tmp, "off"))
            lv = 0;
        else {
            fprintf(stderr, "⚠️  SPA: cannot parse '%s' for %s\n", tmp, row->iec_path);
            return;
        }
    }

    if (lv < 0)
        lv = 0;
    if (lv > 65535)
        lv = 65535;

    fieldbus_binding_apply_uint16(ctx, binding, (uint16_t)lv);
}

static DataAttribute* resolve_attribute_for_row(ServerCtx* ctx, MapRow* row)
{
    if (!ctx || !row)
        return NULL;

    const char* ldName = (row->ld[0]) ? row->ld : "LD0";
    LogicalDevice* ld = serverctx_get_ld(ctx, ldName);
    if (!ld) {
        fprintf(stderr, "⚠️  mapping skip: LD '%s' not found for %s\n", ldName, row->iec_path);
        return NULL;
    }

    if (!row->ln[0]) {
        fprintf(stderr, "⚠️  mapping skip: LN missing for %s\n", row->iec_path);
        return NULL;
    }

    ModelNode* lnNode = ModelNode_getChild((ModelNode*)ld, row->ln);
    if (!lnNode) {
        fprintf(stderr, "⚠️  mapping skip: LN '%s' not found under LD '%s' (%s)\n", row->ln, ldName, row->iec_path);
        return NULL;
    }

    if (!row->do_name[0]) {
        fprintf(stderr, "⚠️  mapping skip: DO missing for %s\n", row->iec_path);
        return NULL;
    }

    ModelNode* doNode = ModelNode_getChild(lnNode, row->do_name);
    if (!doNode) {
        fprintf(stderr, "⚠️  mapping skip: DO '%s' not found in %s/%s\n", row->do_name, ldName, row->ln);
        return NULL;
    }

    if (!row->da_path[0]) {
        fprintf(stderr, "⚠️  mapping skip: DA path missing for %s\n", row->iec_path);
        return NULL;
    }

    char pathCopy[sizeof(row->da_path)];
    snprintf(pathCopy, sizeof(pathCopy), "%s", row->da_path);
    char* saveptr = NULL;
    char* token = strtok_r(pathCopy, ".", &saveptr);
    ModelNode* current = doNode;

    while (token) {
        current = ModelNode_getChild(current, token);
        if (!current) {
            fprintf(stderr, "⚠️  mapping skip: component '%s' missing in DA path %s (%s)\n",
                    token, row->da_path, row->iec_path);
            return NULL;
        }
        token = strtok_r(NULL, ".", &saveptr);
    }

    if (!current || ModelNode_getType(current) != DataAttributeModelType) {
        fprintf(stderr, "⚠️  mapping skip: resolved node is not a DataAttribute for %s\n", row->iec_path);
        return NULL;
    }

    return (DataAttribute*)current;
}

DataAttribute* serverctx_resolve_attribute(ServerCtx* ctx, const char* path)
{
    MapRow row = {0};
    if (map_row_set_path(&row, path) != 0)
        return NULL;
    return resolve_attribute_for_row(ctx, &row);
}

int resolve_mapping_bindings(ServerCtx* ctx)
{
    if (!ctx)
        return -1;

    if (ctx->map_bindings) {
        free(ctx->map_bindings);
        ctx->map_bindings = NULL;
        ctx->map_binding_count = 0;
    }

    if (!ctx->mapping_loaded || !ctx->mapping.rows || ctx->mapping.count == 0)
        return 0;

    ctx->map_bindings = calloc(ctx->mapping.count, sizeof(MapBinding));
    if (!ctx->map_bindings) {
        fprintf(stderr, "❌ OOM while allocating mapping bindings\n");
        return -1;
    }

    size_t resolved = 0;
    for (size_t i = 0; i < ctx->mapping.count; ++i) {
        MapRow* row = &ctx->mapping.rows[i];
        DataAttribute* attr = resolve_attribute_for_row(ctx, row);
        if (!attr)
            continue;

        MapBinding* binding = &ctx->map_bindings[resolved];
        binding->row = row;
        binding->attribute = attr;
        binding->disabled = false;
        binding->consecutive_failures = 0;
        binding->dpc_master = NULL;
        binding->dpc_cached_value = 0;
        binding->dpc_cache_valid = false;
        binding->pending_write = false;
        binding->pending_value = 0;
        binding->pending_write_failures = 0;
        binding->pulse_active = false;
        binding->pulse_reset_value = 0;
        binding->pulse_deadline_ms = 0;
        binding->write_handler_registered = false;
        binding->control_object = NULL;
        binding->control_handler_registered = false;

        if (row->cdc == CDC_DPC) {
            MapBinding* master = NULL;
            for (size_t j = 0; j < resolved; ++j) {
                MapBinding* other = &ctx->map_bindings[j];
                if (other->attribute == attr && other->row && other->row->cdc == CDC_DPC) {
                    master = other->dpc_master ? other->dpc_master : other;
                    break;
                }
            }
            if (master)
                binding->dpc_master = master;
            else
                binding->dpc_master = binding;
        }

        if (strcasecmp(row->fc, "CO") == 0) {
            ModelNode* node = (ModelNode*)binding->attribute;
            while (node) {
                ModelNode* parent = ModelNode_getParent(node);
                if (!parent)
                    break;
                if (ModelNode_getType(parent) == DataObjectModelType) {
                    binding->control_object = (DataObject*)parent;
                    break;
                }
                node = parent;
            }
        }

        resolved++;
    }

    ctx->map_binding_count = resolved;

    if (resolved == 0) {
        free(ctx->map_bindings);
        ctx->map_bindings = NULL;
        fprintf(stderr, "⚠️  no mapping entries resolved; fieldbus bridge will be idle\n");
        return 0;
    }

    if (resolved < ctx->mapping.count) {
        fprintf(stderr, "ℹ️  mapping bindings: resolved %zu/%zu entries\n", resolved, ctx->mapping.count);
    } else {
        fprintf(stdout, "Mapping bindings resolved: %zu entries\n", resolved);
    }

    return (int)resolved;
}

/* ---------- Server bootstrap and processing loop ---------- */


int start_server(ServerCtx* ctx, int tcp_port, const Iec60870Options* iec60870_options) {
    IedServerConfig server_config = IedServerConfig_create();
    if (!server_config) return -1;
    IedServerConfig_setMaxMmsConnections(server_config, ctx->mms_max_clients);
    IedServerConfig_setReportBufferSize(server_config, ctx->mms_brcb_buffer_bytes);
    IedServerConfig_setReportBufferSizeForURCBs(server_config, ctx->mms_urcb_buffer_bytes);
    ctx->server = IedServer_createWithConfig(ctx->model, NULL, server_config);
    IedServerConfig_destroy(server_config);
    if (!ctx->server) return -1;
    if (ctx->mms_bind[0]) IedServer_setLocalIpAddress(ctx->server, ctx->mms_bind);
    IedServer_setServerIdentity(ctx->server, "Dyn-CSV+ICD", "Protocol Gateway", "v0.3");

    modbus_install_control_handlers(ctx);

    if (ctx->goose_iface[0]) {
        IedServer_setGooseInterfaceId(ctx->server, ctx->goose_iface);
        fprintf(stdout, "GOOSE: Ethernet interface '%s'\n", ctx->goose_iface);
    }

    IedServer_startThreadless(ctx->server, tcp_port);

    if (!IedServer_isRunning(ctx->server)) {
        fprintf(stderr, "❌ Failed to start MMS server on port %d\n", tcp_port);
        IedServer_destroy(ctx->server);
        ctx->server = NULL;
        return -1;
    }

    if (ctx->goose_iface[0] && ctx->goose_auto_enable) {
        IedServer_enableGoosePublishing(ctx->server);
        fprintf(stdout, "GOOSE: publishing enabled (GoEna on all GoCBs)\n");
    }
    else if (ctx->goose_iface[0] && !ctx->goose_auto_enable) {
        fprintf(stdout,
                "GOOSE: interface set; GoCBs stay disabled until an MMS client enables them (GoEna)\n");
    }

    if (ctx->fieldbus == FIELD_BUS_MODBUS && ctx->modbus_cfg.enabled) {
        if (modbus_bridge_init(ctx) != 0) {
            fprintf(stderr, "⚠️  Modbus bridge initialization failed; continuing without Modbus polling\n");
            ctx->modbus_cfg.enabled = false;
        }
        else if (ctx->modbus_bridge) {
            modbus_bridge_apply_control_models(ctx->modbus_bridge);
        }
    }
    else if (ctx->fieldbus == FIELD_BUS_SPA && ctx->spa_cfg.enabled) {
        if (spa_bridge_init(ctx) != 0) {
            fprintf(stderr, "⚠️  SPA bridge initialization failed; continuing without SPA polling\n");
            ctx->spa_cfg.enabled = false;
        }
        else if (ctx->spa_bridge) {
            spa_bridge_apply_control_models(ctx->spa_bridge);
        }
    }

    Iec60870Bridge* iec_bridge = NULL;
    if (iec60870_options && (iec60870_options->port104 || iec60870_options->serial101)) {
        iec_bridge = iec60870_bridge_create(ctx, iec60870_options);
        if (!iec_bridge || !iec60870_bridge_start(iec_bridge)) {
            fprintf(stderr, "IEC 101/104 startup failed\n");
            iec60870_bridge_destroy(iec_bridge);
            modbus_bridge_shutdown(ctx);
            spa_bridge_shutdown(ctx);
            IedServer_stopThreadless(ctx->server);
            IedServer_destroy(ctx->server);
            ctx->server = NULL;
            return -1;
        }
    }

    signal(SIGINT, request_server_stop);
    signal(SIGTERM, request_server_stop);
    printf("✅ MMS server listening on TCP %d ...\n", tcp_port);
    while (!server_stop_requested) {
        IedServer_processIncomingData(ctx->server);
        IedServer_performPeriodicTasks(ctx->server);
        iec60870_bridge_poll(iec_bridge);
        usleep(50 * 1000);
    }
    iec60870_bridge_destroy(iec_bridge);
    modbus_bridge_shutdown(ctx);
    spa_bridge_shutdown(ctx);
    IedServer_stopThreadless(ctx->server);
    IedServer_destroy(ctx->server);
    ctx->server = NULL;
    return 0;
}

/* ---------- Debug helper: dump the model tree ---------- */

/* Print the model tree so it can be compared with IEDScout */
static void dump_indent(int n){ while(n--) fputc(' ', stdout); }

static void dump_node(ModelNode* n, int depth) {
    dump_indent(depth);
    const char* name = ModelNode_getName(n);
    printf("%s", name ? name : "(null)");

    LinkedList ch = ModelNode_getChildren(n);
    int childCount = 0;
    for (LinkedList it = ch; it; it = it->next)
        childCount++;
    printf("  [children=%d]", childCount);

  //  if (ModelNode_getNodeType(n) == ModelNodeType_DataAttribute) {
        /* Uncomment to show FC of data attributes */
 //       FunctionalConstraint fc = DataAttribute_getFunctionalConstraint((DataAttribute*)n);
  //      printf("  [DA FC=%d]", (int)fc);
//    }
// For compatibility with older libiec61850 versions:
    printf("  [DA or DO]\n");
    putchar('\n');

    for (LinkedList it = ch; it; it = it->next)
        dump_node((ModelNode*)it->data, depth + 2);
}

void dump_model(IedModel* m){
    printf("===== MODEL DUMP =====\n");
    dump_node((ModelNode*)m, 0);
    printf("======================\n");
}

/* Call from main if you need to inspect the model: dump_model(ctx->model); */
