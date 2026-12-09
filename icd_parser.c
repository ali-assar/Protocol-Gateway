/*
 * File: icd_parser.c
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Parses SCL/ICD files and exposes data required to build the dynamic model.
 */

#include "icd_parser.h"
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <strings.h>

#include "iec61850_common.h"

typedef struct DOEntry {
    char lnType[64];
    char lnClass[32];
    char doName[64];
    char doType[64];
    char cdc[16];
    struct DOEntry* next;
} DOEntry;

typedef struct DAEntry {
    char doType[64];
    char daPath[128];  // Example: "Oper.ctlVal" or just "stVal"
    char fc[8];
    char bType[32];
    char typeId[64];
    uint8_t trgOps;
    struct DAEntry* next;
} DAEntry;

typedef struct LNEntry {
    char name[64];
    char lnClass[16];
    struct LNEntry* next;
} LNEntry;


typedef struct LNInstEntry {
    char ldInst[64];
    char prefix[64];
    char lnClass[16];
    char lnInst[16];
    char lnType[64];
    char lnName[64];
    int isLn0;
    struct LNInstEntry* next;
} LNInstEntry;
typedef struct FcdaEntry {
    char ldInst[64];
    char prefix[64];
    char lnClass[16];
    char lnInst[16];
    char doName[64];
    char daName[64];
    char fc[8];
    struct FcdaEntry* next;
} FcdaEntry;

typedef struct DataSetEntryDef {
    char ldInst[64];
    char lnName[64];
    char name[96];
    FcdaEntry* members;
    struct DataSetEntryDef* next;
} DataSetEntryDef;

typedef struct ReportEntry {
    char ldInst[64];
    char lnName[64];
    char name[64];
    char dataSet[96];
    char rptId[128];
    uint32_t confRev;
    uint32_t intgPd;
    uint32_t bufTime;
    uint16_t rptEnabledMax;
    uint8_t trgOps;
    uint8_t optFields;
    int buffered;
    struct ReportEntry* next;
} ReportEntry;

typedef struct GooseEntry {
    char ldInst[64];
    char lnName[64];
    char name[64];
    char dataSet[96];
    char appId[128];
    uint32_t confRev;
    int fixedOffs;
    int minTime;
    int maxTime;
    int has_comm_address;
    uint8_t dstMac[6];
    uint16_t vlanId;
    uint8_t vlanPriority;
    uint16_t ethAppId;
    struct GooseEntry* next;
} GooseEntry;

static DOEntry* do_list = NULL;
static DAEntry* da_list = NULL;
static LNEntry* ln_list = NULL;
static LNInstEntry* ln_instances = NULL;
static DataSetEntryDef* dataset_list = NULL;
static ReportEntry* report_list = NULL;
static GooseEntry* goose_list = NULL;
static char selected_ied_name[64] = "";
static char selected_ap_name[64] = "";

static void set_selected_ied(const char* name)
{
    if (!name || !*name)
        return;
    if (selected_ied_name[0] == '\0') {
        snprintf(selected_ied_name, sizeof(selected_ied_name), "%s", name);
        selected_ap_name[0] = '\0';
    }
}

static void set_selected_ap(const char* name)
{
    if (!name || !*name)
        return;
    if (selected_ap_name[0] == '\0')
        snprintf(selected_ap_name, sizeof(selected_ap_name), "%s", name);
}

const char* icd_get_selected_ied_name(void)
{
    return selected_ied_name;
}


static xmlNode* find_node(xmlNode* root, const char* name, const char* attr, const char* value) {
    for (xmlNode* node = root; node; node = node->next) {
        if (node->type == XML_ELEMENT_NODE && !xmlStrcmp(node->name, (const xmlChar*)name)) {
            if (attr && value) {
                xmlChar* val = xmlGetProp(node, (const xmlChar*)attr);
                if (val && !xmlStrcmp(val, (const xmlChar*)value)) {
                    xmlFree(val);
                    return node;
                }
                if (val) xmlFree(val);
            } else {
                return node;
            }
        }
    }
    return NULL;
}

static bool da_entry_exists(const char* doType, const char* daPath) {
    for (DAEntry* e = da_list; e; e = e->next) {
        if (!strcmp(e->doType, doType) && !strcmp(e->daPath, daPath))
            return true;
    }
    return false;
}

static bool xml_attr_true(xmlChar* value) {
    if (!value)
        return false;
    bool res = (!xmlStrcmp(value, (const xmlChar*)"true")) || (!xmlStrcmp(value, (const xmlChar*)"TRUE")) ||
               (!xmlStrcmp(value, (const xmlChar*)"1"));
    return res;
}

static void add_da_entry(const char* doType, const char* daPath, const char* fc,
                         const char* bType, const char* typeId, uint8_t trgOps) {
    if (!doType || !daPath)
        return;

    if (da_entry_exists(doType, daPath))
        return;

    DAEntry* e = calloc(1, sizeof(DAEntry));
    strncpy(e->doType, doType, sizeof(e->doType) - 1);
    strncpy(e->daPath, daPath, sizeof(e->daPath) - 1);
    if (fc)
        strncpy(e->fc, fc, sizeof(e->fc) - 1);
    if (bType)
        strncpy(e->bType, bType, sizeof(e->bType) - 1);
    if (typeId)
        strncpy(e->typeId, typeId, sizeof(e->typeId) - 1);
    e->trgOps = trgOps;
    e->next = da_list;
    da_list = e;
}

static void add_ln_entry(const char* name, const char* lnClass) {
    if (!name || !*name || !lnClass || !*lnClass)
        return;

    for (LNEntry* e = ln_list; e; e = e->next) {
        if (!strcmp(e->name, name))
            return;
    }

    LNEntry* e = calloc(1, sizeof(LNEntry));
    strncpy(e->name, name, sizeof(e->name) - 1);
    e->name[sizeof(e->name) - 1] = '\0';
    strncpy(e->lnClass, lnClass, sizeof(e->lnClass) - 1);
    e->lnClass[sizeof(e->lnClass) - 1] = '\0';
    e->next = ln_list;
    ln_list = e;
}

static void collect_ln_nodes(xmlNode* node) {
    for (xmlNode* cur = node; cur; cur = cur->next) {
        if (cur->type != XML_ELEMENT_NODE)
            continue;

        if (!xmlStrcmp(cur->name, (const xmlChar*)"LN") || !xmlStrcmp(cur->name, (const xmlChar*)"LN0")) {
            xmlChar* prefixAttr = xmlGetProp(cur, (const xmlChar*)"prefix");
            xmlChar* classAttr  = xmlGetProp(cur, (const xmlChar*)"lnClass");
            xmlChar* instAttr   = xmlGetProp(cur, (const xmlChar*)"inst");

            const char* prefix = prefixAttr ? (const char*)prefixAttr : "";
            const char* lnClass = classAttr ? (const char*)classAttr : "";
            const char* inst = instAttr ? (const char*)instAttr : "";

            char name[64];
            if (!xmlStrcmp(cur->name, (const xmlChar*)"LN0"))
                snprintf(name, sizeof(name), "LLN0");
            else
                snprintf(name, sizeof(name), "%s%s%s", prefix, lnClass, inst);

            add_ln_entry(name, lnClass);

            if (prefixAttr) xmlFree(prefixAttr);
            if (classAttr) xmlFree(classAttr);
            if (instAttr) xmlFree(instAttr);
        }

        if (cur->children)
            collect_ln_nodes(cur->children);
    }
}

static void compose_ln_name(bool isLn0, const char* prefix, const char* lnClass, const char* inst, char out[64])
{
    out[0] = '\0';
    if (isLn0) {
        strncpy(out, "LLN0", 63);
        out[63] = '\0';
        return;
    }
    if (prefix && *prefix)
        strncat(out, prefix, 63 - strlen(out));
    if (lnClass && *lnClass)
        strncat(out, lnClass, 63 - strlen(out));
    if (inst && *inst)
        strncat(out, inst, 63 - strlen(out));
}

static uint32_t parse_uint_attr(xmlChar* attr, uint32_t defaultValue)
{
    if (!attr)
        return defaultValue;
    uint32_t value = defaultValue;
    char* end = NULL;
    unsigned long parsed = strtoul((const char*)attr, &end, 10);
    if (end && *end == '\0')
        value = (uint32_t)parsed;
    xmlFree(attr);
    return value;
}

static uint8_t parse_trgops_node(xmlNode* node)
{
    uint8_t trgOps = 0;
    if (!node)
        return trgOps;
    xmlChar* dchgAttr = xmlGetProp(node, (const xmlChar*)"dchg");
    if (xml_attr_true(dchgAttr)) trgOps |= TRG_OPT_DATA_CHANGED;
    if (dchgAttr) xmlFree(dchgAttr);

    xmlChar* qchgAttr = xmlGetProp(node, (const xmlChar*)"qchg");
    if (xml_attr_true(qchgAttr)) trgOps |= TRG_OPT_QUALITY_CHANGED;
    if (qchgAttr) xmlFree(qchgAttr);

    xmlChar* dupdAttr = xmlGetProp(node, (const xmlChar*)"dupd");
    if (xml_attr_true(dupdAttr)) trgOps |= TRG_OPT_DATA_UPDATE;
    if (dupdAttr) xmlFree(dupdAttr);

    xmlChar* periodAttr = xmlGetProp(node, (const xmlChar*)"period");
    if (xml_attr_true(periodAttr)) trgOps |= TRG_OPT_INTEGRITY;
    if (periodAttr) xmlFree(periodAttr);

    xmlChar* giAttr = xmlGetProp(node, (const xmlChar*)"gi");
    if (xml_attr_true(giAttr)) trgOps |= TRG_OPT_GI;
    if (giAttr) xmlFree(giAttr);

    return trgOps;
}

static uint8_t parse_optfields_node(xmlNode* node)
{
    uint8_t opt = 0;
    if (!node)
        return opt;
    xmlChar* seqAttr = xmlGetProp(node, (const xmlChar*)"seqNum");
    if (xml_attr_true(seqAttr)) opt |= RPT_OPT_SEQ_NUM;
    if (seqAttr) xmlFree(seqAttr);

    xmlChar* tsAttr = xmlGetProp(node, (const xmlChar*)"timeStamp");
    if (xml_attr_true(tsAttr)) opt |= RPT_OPT_TIME_STAMP;
    if (tsAttr) xmlFree(tsAttr);

    xmlChar* rcAttr = xmlGetProp(node, (const xmlChar*)"reasonCode");
    if (xml_attr_true(rcAttr)) opt |= RPT_OPT_REASON_FOR_INCLUSION;
    if (rcAttr) xmlFree(rcAttr);

    xmlChar* dsAttr = xmlGetProp(node, (const xmlChar*)"dataSet");
    if (xml_attr_true(dsAttr)) opt |= RPT_OPT_DATA_SET;
    if (dsAttr) xmlFree(dsAttr);

    xmlChar* drAttr = xmlGetProp(node, (const xmlChar*)"dataRef");
    if (xml_attr_true(drAttr)) opt |= RPT_OPT_DATA_REFERENCE;
    if (drAttr) xmlFree(drAttr);

    xmlChar* bufAttr = xmlGetProp(node, (const xmlChar*)"bufOvfl");
    if (xml_attr_true(bufAttr)) opt |= RPT_OPT_BUFFER_OVERFLOW;
    if (bufAttr) xmlFree(bufAttr);

    xmlChar* entryAttr = xmlGetProp(node, (const xmlChar*)"entryID");
    if (xml_attr_true(entryAttr)) opt |= RPT_OPT_ENTRY_ID;
    if (entryAttr) xmlFree(entryAttr);

    xmlChar* confAttr = xmlGetProp(node, (const xmlChar*)"configRef");
    if (xml_attr_true(confAttr)) opt |= RPT_OPT_CONF_REV;
    if (confAttr) xmlFree(confAttr);

    return opt;
}

static void add_report_entry(const char* ldInst, const char* lnName, ReportEntry* entry)
{
    if (ldInst)
        snprintf(entry->ldInst, sizeof(entry->ldInst), "%s", ldInst);
    if (lnName)
        snprintf(entry->lnName, sizeof(entry->lnName), "%s", lnName);
    entry->next = report_list;
    report_list = entry;
}

static void collect_report_control(xmlNode* rcNode, const char* ldInst, const char* lnName)
{
    if (!rcNode)
        return;

    xmlChar* nameAttr = xmlGetProp(rcNode, (const xmlChar*)"name");
    if (!nameAttr)
        return;

    ReportEntry* entry = calloc(1, sizeof(ReportEntry));
    if (!entry) {
        xmlFree(nameAttr);
        return;
    }

    snprintf(entry->name, sizeof(entry->name), "%s", (const char*)nameAttr);
    xmlFree(nameAttr);

    xmlChar* dsAttr = xmlGetProp(rcNode, (const xmlChar*)"datSet");
    if (dsAttr) {
        snprintf(entry->dataSet, sizeof(entry->dataSet), "%s", (const char*)dsAttr);
        xmlFree(dsAttr);
    }

    xmlChar* rptAttr = xmlGetProp(rcNode, (const xmlChar*)"rptID");
    if (rptAttr) {
        snprintf(entry->rptId, sizeof(entry->rptId), "%s", (const char*)rptAttr);
        xmlFree(rptAttr);
    }

    xmlChar* confAttr = xmlGetProp(rcNode, (const xmlChar*)"confRev");
    entry->confRev = parse_uint_attr(confAttr, 0);

    xmlChar* bufAttr = xmlGetProp(rcNode, (const xmlChar*)"buffered");
    entry->buffered = xml_attr_true(bufAttr);
    if (bufAttr) xmlFree(bufAttr);

    xmlChar* intgAttr = xmlGetProp(rcNode, (const xmlChar*)"intgPd");
    entry->intgPd = parse_uint_attr(intgAttr, 0);

    xmlChar* bufTimeAttr = xmlGetProp(rcNode, (const xmlChar*)"bufTime");
    entry->bufTime = parse_uint_attr(bufTimeAttr, 0);
    if (entry->bufTime == 0) {
        xmlChar* bufTmAttr = xmlGetProp(rcNode, (const xmlChar*)"bufTm");
        entry->bufTime = parse_uint_attr(bufTmAttr, 0);
    }

    for (xmlNode* child = rcNode->children; child; child = child->next) {
        if (child->type != XML_ELEMENT_NODE)
            continue;
        if (xmlStrcmp(child->name, (const xmlChar*)"TrgOps") == 0)
            entry->trgOps = parse_trgops_node(child);
        else if (xmlStrcmp(child->name, (const xmlChar*)"OptFields") == 0)
            entry->optFields = parse_optfields_node(child);
        else if (xmlStrcmp(child->name, (const xmlChar*)"RptEnabled") == 0) {
            xmlChar* maxAttr = xmlGetProp(child, (const xmlChar*)"max");
            entry->rptEnabledMax = (uint16_t)parse_uint_attr(maxAttr, 0);
        }
    }

    add_report_entry(ldInst, lnName, entry);
}

static void add_goose_entry(GooseEntry* entry)
{
    if (!entry)
        return;
    entry->next = goose_list;
    goose_list = entry;
}

static GooseEntry* find_goose_entry(const char* ldInst, const char* cbName)
{
    if (!cbName)
        return NULL;
    for (GooseEntry* g = goose_list; g; g = g->next) {
        if (strcmp(g->name, cbName) != 0)
            continue;
        if (!ldInst || !ldInst[0]) {
            if (!g->ldInst[0])
                return g;
            continue;
        }
        if (strcmp(g->ldInst, ldInst) == 0)
            return g;
    }
    return NULL;
}

static bool parse_mac_string(const char* s, uint8_t mac[6])
{
    if (!s || !*s)
        return false;
    unsigned a, b, c, d, e, f;
    if (sscanf(s, "%02x-%02x-%02x-%02x-%02x-%02x", &a, &b, &c, &d, &e, &f) == 6)
        goto ok;
    if (sscanf(s, "%02X-%02X-%02X-%02X-%02X-%02X", &a, &b, &c, &d, &e, &f) == 6)
        goto ok;
    if (sscanf(s, "%02x:%02x:%02x:%02x:%02x:%02x", &a, &b, &c, &d, &e, &f) == 6)
        goto ok;
    if (sscanf(s, "%02X:%02X:%02X:%02X:%02X:%02X", &a, &b, &c, &d, &e, &f) == 6)
        goto ok;
    return false;
ok:
    mac[0] = (uint8_t)a;
    mac[1] = (uint8_t)b;
    mac[2] = (uint8_t)c;
    mac[3] = (uint8_t)d;
    mac[4] = (uint8_t)e;
    mac[5] = (uint8_t)f;
    return true;
}

static uint16_t parse_hex_u16_text(const char* s)
{
    if (!s || !*s)
        return 0;
    return (uint16_t)strtoul(s, NULL, 16);
}

/* Parse Communication/GSE/MinTime or MaxTime to milliseconds (Siemens: multiplier m, unit s, value = ms). */
static int parse_gse_time_ms(xmlNode* timeNode)
{
    if (!timeNode || timeNode->type != XML_ELEMENT_NODE)
        return -1;

    xmlChar* content = xmlNodeGetContent(timeNode);
    long value = content ? strtol((const char*)content, NULL, 10) : -1;
    if (content)
        xmlFree(content);
    if (value < 0)
        return -1;

    /* Siemens Communication/GSE uses small integers as milliseconds (e.g. 10, 2000). */
    if (value > 600000)
        value = 600000;
    return (int)value;
}

static void collect_goose_control(xmlNode* gseNode, const char* ldInst, const char* lnName)
{
    if (!gseNode)
        return;

    xmlChar* nameAttr = xmlGetProp(gseNode, (const xmlChar*)"name");
    if (!nameAttr)
        return;

    GooseEntry* entry = calloc(1, sizeof(GooseEntry));
    if (!entry) {
        xmlFree(nameAttr);
        return;
    }

    if (ldInst)
        snprintf(entry->ldInst, sizeof(entry->ldInst), "%s", ldInst);
    if (lnName)
        snprintf(entry->lnName, sizeof(entry->lnName), "%s", lnName);

    snprintf(entry->name, sizeof(entry->name), "%s", (const char*)nameAttr);
    xmlFree(nameAttr);

    xmlChar* dsAttr = xmlGetProp(gseNode, (const xmlChar*)"datSet");
    if (dsAttr) {
        snprintf(entry->dataSet, sizeof(entry->dataSet), "%s", (const char*)dsAttr);
        xmlFree(dsAttr);
    }

    xmlChar* appAttr = xmlGetProp(gseNode, (const xmlChar*)"appID");
    if (!appAttr)
        appAttr = xmlGetProp(gseNode, (const xmlChar*)"appId");
    if (appAttr) {
        snprintf(entry->appId, sizeof(entry->appId), "%s", (const char*)appAttr);
        xmlFree(appAttr);
    }

    xmlChar* confAttr = xmlGetProp(gseNode, (const xmlChar*)"confRev");
    entry->confRev = parse_uint_attr(confAttr, 1);

    xmlChar* fixedAttr = xmlGetProp(gseNode, (const xmlChar*)"fixedOffs");
    entry->fixedOffs = xml_attr_true(fixedAttr);
    if (fixedAttr)
        xmlFree(fixedAttr);

    /* libiec61850 uses milliseconds; -1 is replaced at MMS map time but avoid passing -1 */
    entry->minTime = 4;
    entry->maxTime = 1000;
    xmlChar* minAttr = xmlGetProp(gseNode, (const xmlChar*)"minTime");
    if (minAttr) {
        entry->minTime = (int)strtol((const char*)minAttr, NULL, 10);
        xmlFree(minAttr);
    }
    xmlChar* maxAttr = xmlGetProp(gseNode, (const xmlChar*)"maxTime");
    if (maxAttr) {
        entry->maxTime = (int)strtol((const char*)maxAttr, NULL, 10);
        xmlFree(maxAttr);
    }

    entry->has_comm_address = 0;
    entry->ethAppId = 0;
    entry->vlanId = 0;
    entry->vlanPriority = 4;
    memset(entry->dstMac, 0, sizeof(entry->dstMac));

    add_goose_entry(entry);
}

static void attach_goose_communication(xmlNode* root)
{
    if (!root || !selected_ied_name[0])
        return;

    xmlNode* comm = find_node(root->children, "Communication", NULL, NULL);
    if (!comm)
        return;

    for (xmlNode* sn = comm->children; sn; sn = sn->next) {
        if (sn->type != XML_ELEMENT_NODE || xmlStrcmp(sn->name, (const xmlChar*)"SubNetwork") != 0)
            continue;

        for (xmlNode* cap = sn->children; cap; cap = cap->next) {
            if (cap->type != XML_ELEMENT_NODE || xmlStrcmp(cap->name, (const xmlChar*)"ConnectedAP") != 0)
                continue;

            xmlChar* iedAttr = xmlGetProp(cap, (const xmlChar*)"iedName");
            const char* iedName = iedAttr ? (const char*)iedAttr : "";
            if (!iedName[0] || strcmp(iedName, selected_ied_name) != 0) {
                if (iedAttr)
                    xmlFree(iedAttr);
                continue;
            }
            if (iedAttr)
                xmlFree(iedAttr);

            xmlChar* apAttr = xmlGetProp(cap, (const xmlChar*)"apName");
            const char* apName = apAttr ? (const char*)apAttr : "";
            if (selected_ap_name[0] && (!apName[0] || strcmp(apName, selected_ap_name) != 0)) {
                if (apAttr)
                    xmlFree(apAttr);
                continue;
            }
            if (apAttr)
                xmlFree(apAttr);

            for (xmlNode* gse = cap->children; gse; gse = gse->next) {
                if (gse->type != XML_ELEMENT_NODE || xmlStrcmp(gse->name, (const xmlChar*)"GSE") != 0)
                    continue;

                xmlChar* ldInstAttr = xmlGetProp(gse, (const xmlChar*)"ldInst");
                xmlChar* cbAttr = xmlGetProp(gse, (const xmlChar*)"cbName");
                const char* ldInstStr = ldInstAttr ? (const char*)ldInstAttr : "";
                const char* cbNameStr = cbAttr ? (const char*)cbAttr : "";
                GooseEntry* ge = find_goose_entry(ldInstStr, cbNameStr);
                if (ldInstAttr)
                    xmlFree(ldInstAttr);
                if (cbAttr)
                    xmlFree(cbAttr);
                if (!ge)
                    continue;

                for (xmlNode* gseChild = gse->children; gseChild; gseChild = gseChild->next) {
                    if (gseChild->type != XML_ELEMENT_NODE)
                        continue;
                    if (xmlStrcmp(gseChild->name, (const xmlChar*)"MinTime") == 0) {
                        int t = parse_gse_time_ms(gseChild);
                        if (t >= 0)
                            ge->minTime = t;
                    }
                    else if (xmlStrcmp(gseChild->name, (const xmlChar*)"MaxTime") == 0) {
                        int t = parse_gse_time_ms(gseChild);
                        if (t >= 0)
                            ge->maxTime = t;
                    }
                }

                for (xmlNode* addr = gse->children; addr; addr = addr->next) {
                    if (addr->type != XML_ELEMENT_NODE || xmlStrcmp(addr->name, (const xmlChar*)"Address") != 0)
                        continue;

                    for (xmlNode* p = addr->children; p; p = p->next) {
                        if (p->type != XML_ELEMENT_NODE || xmlStrcmp(p->name, (const xmlChar*)"P") != 0)
                            continue;

                        xmlChar* typAttr = xmlGetProp(p, (const xmlChar*)"type");
                        xmlChar* content = xmlNodeGetContent(p);
                        const char* typ = typAttr ? (const char*)typAttr : "";
                        const char* txt = content ? (const char*)content : "";

                        if (!strcasecmp(typ, "MAC-Address") || !strcasecmp(typ, "MAC-ADDRESS")) {
                            if (parse_mac_string(txt, ge->dstMac))
                                ge->has_comm_address = 1;
                        }
                        else if (!strcasecmp(typ, "APPID")) {
                            ge->ethAppId = parse_hex_u16_text(txt);
                            ge->has_comm_address = 1;
                        }
                        else if (!strcasecmp(typ, "VLAN-ID")) {
                            ge->vlanId = parse_hex_u16_text(txt);
                            ge->has_comm_address = 1;
                        }
                        else if (!strcasecmp(typ, "VLAN-PRIORITY")) {
                            ge->vlanPriority = (uint8_t)(strtoul(txt, NULL, 10) & 0xff);
                            ge->has_comm_address = 1;
                        }

                        if (typAttr)
                            xmlFree(typAttr);
                        if (content)
                            xmlFree(content);
                    }
                }
            }
        }
    }
}

static void register_ln_instance(const char* ldInst, bool isLn0, const char* prefix,
        const char* lnClass, const char* inst, const char* lnType, const char* lnName)
{
    if (!lnName)
        return;

    LNInstEntry* e = (LNInstEntry*)calloc(1, sizeof(LNInstEntry));
    if (!e)
        return;

    if (ldInst) {
        if ((uintptr_t)ldInst < 0x1000) {
            fprintf(stderr, "❌ register_ln_instance: ldInst pointer 0x%zx is invalid (lnName=%s)\n",
                    (size_t)(uintptr_t)ldInst, lnName ? lnName : "(null)");
            return;
        }
        snprintf(e->ldInst, sizeof(e->ldInst), "%s", ldInst);
    }
    if (prefix)
        snprintf(e->prefix, sizeof(e->prefix), "%s", prefix);
    if (lnClass)
        snprintf(e->lnClass, sizeof(e->lnClass), "%s", lnClass);
    if (inst)
        snprintf(e->lnInst, sizeof(e->lnInst), "%s", inst);
    if (lnType)
        snprintf(e->lnType, sizeof(e->lnType), "%s", lnType);
    snprintf(e->lnName, sizeof(e->lnName), "%s", lnName);
    e->isLn0 = isLn0 ? 1 : 0;

    e->next = ln_instances;
    ln_instances = e;
}

static DataSetEntryDef* dataset_create(const char* ldInst, const char* lnName, const char* dsName)
{
    DataSetEntryDef* ds = calloc(1, sizeof(DataSetEntryDef));
    if (!ds)
        return NULL;
    if (ldInst) snprintf(ds->ldInst, sizeof(ds->ldInst), "%s", ldInst);
    if (lnName) snprintf(ds->lnName, sizeof(ds->lnName), "%s", lnName);
    if (dsName) snprintf(ds->name, sizeof(ds->name), "%s", dsName);
    ds->next = dataset_list;
    dataset_list = ds;
    return ds;
}

static void dataset_add_fcda(DataSetEntryDef* ds, const char* ldInst, const char* prefix,
        const char* lnClass, const char* lnInst, const char* doName, const char* daName, const char* fc)
{
    if (!ds)
        return;
    FcdaEntry* entry = calloc(1, sizeof(FcdaEntry));
    if (!entry)
        return;
    if (ldInst) snprintf(entry->ldInst, sizeof(entry->ldInst), "%s", ldInst);
    if (prefix) snprintf(entry->prefix, sizeof(entry->prefix), "%s", prefix);
    if (lnClass) snprintf(entry->lnClass, sizeof(entry->lnClass), "%s", lnClass);
    if (lnInst) snprintf(entry->lnInst, sizeof(entry->lnInst), "%s", lnInst);
    if (doName) snprintf(entry->doName, sizeof(entry->doName), "%s", doName);
    if (daName) snprintf(entry->daName, sizeof(entry->daName), "%s", daName);
    if (fc) snprintf(entry->fc, sizeof(entry->fc), "%s", fc);
    entry->next = ds->members;
    ds->members = entry;
}

static void process_ln_for_datasets(xmlNode* lnNode, const char* ldInst)
{
    bool isLn0 = (xmlStrcmp(lnNode->name, (const xmlChar*)"LN0") == 0);
    xmlChar* prefixAttr = xmlGetProp(lnNode, (const xmlChar*)"prefix");
    xmlChar* classAttr  = xmlGetProp(lnNode, (const xmlChar*)"lnClass");
    xmlChar* instAttr   = xmlGetProp(lnNode, (const xmlChar*)"inst");

    const char* prefix = prefixAttr ? (const char*)prefixAttr : "";
    const char* lnClass = classAttr ? (const char*)classAttr : "";
    const char* inst = instAttr ? (const char*)instAttr : "";

    char lnName[64];
    compose_ln_name(isLn0, prefix, lnClass, inst, lnName);

    xmlChar* lnTypeAttr = xmlGetProp(lnNode, (const xmlChar*)"lnType");
    const char* lnTypeId = lnTypeAttr ? (const char*)lnTypeAttr : "";

    register_ln_instance(ldInst, isLn0, prefix, lnClass, inst, lnTypeId, lnName);

    if (lnTypeAttr) xmlFree(lnTypeAttr);

    for (xmlNode* child = lnNode->children; child; child = child->next) {
        if (child->type != XML_ELEMENT_NODE)
            continue;

        if (xmlStrcmp(child->name, (const xmlChar*)"DataSet") == 0) {
            xmlChar* dsNameAttr = xmlGetProp(child, (const xmlChar*)"name");
            if (!dsNameAttr)
                continue;
            DataSetEntryDef* ds = dataset_create(ldInst ? ldInst : "", lnName, (const char*)dsNameAttr);
            for (xmlNode* fcda = child->children; fcda; fcda = fcda->next) {
                if (fcda->type != XML_ELEMENT_NODE)
                    continue;
                if (xmlStrcmp(fcda->name, (const xmlChar*)"FCDA") != 0)
                    continue;
                xmlChar* ldAttr = xmlGetProp(fcda, (const xmlChar*)"ldInst");
                xmlChar* prefixAttrFc = xmlGetProp(fcda, (const xmlChar*)"prefix");
                xmlChar* lcAttr = xmlGetProp(fcda, (const xmlChar*)"lnClass");
                xmlChar* liAttr = xmlGetProp(fcda, (const xmlChar*)"lnInst");
                xmlChar* doAttr = xmlGetProp(fcda, (const xmlChar*)"doName");
                xmlChar* daAttr = xmlGetProp(fcda, (const xmlChar*)"daName");
                xmlChar* fcAttr = xmlGetProp(fcda, (const xmlChar*)"fc");
                dataset_add_fcda(ds,
                    ldAttr ? (const char*)ldAttr : "",
                    prefixAttrFc ? (const char*)prefixAttrFc : "",
                    lcAttr ? (const char*)lcAttr : "",
                    liAttr ? (const char*)liAttr : "",
                    doAttr ? (const char*)doAttr : "",
                    daAttr ? (const char*)daAttr : "",
                    fcAttr ? (const char*)fcAttr : "");
                if (ldAttr) xmlFree(ldAttr);
                if (prefixAttrFc) xmlFree(prefixAttrFc);
                if (lcAttr) xmlFree(lcAttr);
                if (liAttr) xmlFree(liAttr);
                if (doAttr) xmlFree(doAttr);
                if (daAttr) xmlFree(daAttr);
                if (fcAttr) xmlFree(fcAttr);
            }
            xmlFree(dsNameAttr);
        }
        else if (xmlStrcmp(child->name, (const xmlChar*)"ReportControl") == 0) {
            collect_report_control(child, ldInst, lnName);
        }
        else if (xmlStrcmp(child->name, (const xmlChar*)"GSEControl") == 0) {
            collect_goose_control(child, ldInst, lnName);
        }
    }

    if (prefixAttr) xmlFree(prefixAttr);
    if (classAttr) xmlFree(classAttr);
    if (instAttr) xmlFree(instAttr);
}

static xmlNode* find_active_ied(xmlNode* root)
{
    if (!root)
        return NULL;

    bool hadPreference = (selected_ied_name[0] != '\0');
    char requested[64] = {0};
    if (hadPreference)
        snprintf(requested, sizeof(requested), "%s", selected_ied_name);

    xmlNode* firstMatch = NULL;
    for (xmlNode* ied = root->children; ied; ied = ied->next) {
        if (ied->type != XML_ELEMENT_NODE)
            continue;
        if (xmlStrcmp(ied->name, (const xmlChar*)"IED") != 0)
            continue;

        xmlChar* nameAttr = xmlGetProp(ied, (const xmlChar*)"name");
        const char* name = nameAttr ? (const char*)nameAttr : "";
        if (!firstMatch && name && *name)
            firstMatch = ied;

        if (!selected_ied_name[0] && name && *name)
            set_selected_ied(name);

        if (selected_ied_name[0] && name && *name && strcmp(selected_ied_name, name) == 0) {
            if (nameAttr) xmlFree(nameAttr);
            return ied;
        }
        if (nameAttr) xmlFree(nameAttr);
    }

    if (firstMatch) {
        xmlChar* nameAttr = xmlGetProp(firstMatch, (const xmlChar*)"name");
        const char* fallback = nameAttr ? (const char*)nameAttr : "";
        if (fallback && *fallback) {
            if (hadPreference && strcmp(requested, fallback) != 0)
                fprintf(stderr, "Requested IED '%s' not found. Using '%s'.\n", requested, fallback);
            snprintf(selected_ied_name, sizeof(selected_ied_name), "%s", fallback);
            selected_ap_name[0] = '\0';
        }
        if (nameAttr) xmlFree(nameAttr);
    } else if (hadPreference) {
        fprintf(stderr, "Requested IED '%s' not found in SCL file.\n", requested);
        selected_ied_name[0] = '\0';
    }

    return firstMatch;
}

static void process_access_point(xmlNode* ap)
{
    for (xmlNode* server = ap->children; server; server = server->next) {
        if (server->type != XML_ELEMENT_NODE)
            continue;
        if (xmlStrcmp(server->name, (const xmlChar*)"Server") != 0)
            continue;
        for (xmlNode* ld = server->children; ld; ld = ld->next) {
            if (ld->type != XML_ELEMENT_NODE)
                continue;
            if (xmlStrcmp(ld->name, (const xmlChar*)"LDevice") != 0)
                continue;
            xmlChar* instAttr = xmlGetProp(ld, (const xmlChar*)"inst");
            const char* ldInst = instAttr ? (const char*)instAttr : "";
            for (xmlNode* ln = ld->children; ln; ln = ln->next) {
                if (ln->type != XML_ELEMENT_NODE)
                    continue;
                if (xmlStrcmp(ln->name, (const xmlChar*)"LN") == 0 ||
                    xmlStrcmp(ln->name, (const xmlChar*)"LN0") == 0)
                    process_ln_for_datasets(ln, ldInst);
            }
            if (instAttr) xmlFree(instAttr);
        }
    }
}

static void collect_dataset_nodes(xmlNode* iedNode)
{
    if (!iedNode)
        return;

    bool hadPreference = (selected_ap_name[0] != '\0');
    char requested[64] = {0};
    if (hadPreference)
        snprintf(requested, sizeof(requested), "%s", selected_ap_name);

    xmlNode* firstAp = NULL;
    char firstApName[64] = {0};

    for (xmlNode* ap = iedNode->children; ap; ap = ap->next) {
        if (ap->type != XML_ELEMENT_NODE)
            continue;
        if (xmlStrcmp(ap->name, (const xmlChar*)"AccessPoint") != 0)
            continue;

        xmlChar* apNameAttr = xmlGetProp(ap, (const xmlChar*)"name");
        const char* apName = apNameAttr ? (const char*)apNameAttr : "";
        if (!firstAp) {
            firstAp = ap;
            if (apName && *apName)
                snprintf(firstApName, sizeof(firstApName), "%s", apName);
            else
                firstApName[0] = '\0';
        }

        if (!selected_ap_name[0] && apName && *apName)
            set_selected_ap(apName);

        bool apMatches = (!selected_ap_name[0]) ||
                         (apName && *apName && strcmp(selected_ap_name, apName) == 0);
        if (apNameAttr) xmlFree(apNameAttr);

        if (!apMatches)
            continue;

        process_access_point(ap);
        return;
    }

    if (firstAp) {
        if (hadPreference && strcmp(requested, firstApName) != 0) {
            const char* fallbackLabel = firstApName[0] ? firstApName : "<unnamed>";
            fprintf(stderr, "Requested AccessPoint '%s' not found. Using '%s'.\n", requested, fallbackLabel);
        }
        snprintf(selected_ap_name, sizeof(selected_ap_name), "%s", firstApName);
        process_access_point(firstAp);
    } else if (hadPreference) {
        fprintf(stderr, "Requested AccessPoint '%s' not found in IED '%s'.\n", requested, selected_ied_name);
        selected_ap_name[0] = '\0';
    }
}


static void collect_da_type(xmlNode* templates, const char* doTypeId, const char* daTypeId,
                            const char* prefix, const char* inheritedFc, uint8_t inheritedTrgOps);

static void collect_do_type(xmlNode* templates, const char* doTypeId, const char* prefix) {
    if (!templates || !doTypeId)
        return;

    xmlNode* doTypeNode = find_node(templates->children, "DOType", "id", doTypeId);
    if (!doTypeNode)
        return;

    for (xmlNode* child = doTypeNode->children; child; child = child->next) {
        if (child->type != XML_ELEMENT_NODE)
            continue;

        if (xmlStrcmp(child->name, (const xmlChar*)"DA") == 0) {
            xmlChar* nameAttr = xmlGetProp(child, (const xmlChar*)"name");
            xmlChar* fcAttr   = xmlGetProp(child, (const xmlChar*)"fc");
            xmlChar* bTypeAttr= xmlGetProp(child, (const xmlChar*)"bType");
            xmlChar* typeAttr = xmlGetProp(child, (const xmlChar*)"type");
            xmlChar* dchgAttr = xmlGetProp(child, (const xmlChar*)"dchg");
            xmlChar* qchgAttr = xmlGetProp(child, (const xmlChar*)"qchg");
            xmlChar* dupdAttr = xmlGetProp(child, (const xmlChar*)"dupd");

            if (!nameAttr || !bTypeAttr) {
                if (nameAttr) xmlFree(nameAttr);
                if (fcAttr) xmlFree(fcAttr);
                if (bTypeAttr) xmlFree(bTypeAttr);
                if (typeAttr) xmlFree(typeAttr);
                if (dchgAttr) xmlFree(dchgAttr);
                if (qchgAttr) xmlFree(qchgAttr);
                if (dupdAttr) xmlFree(dupdAttr);
                continue;
            }

            char path[256];
            const char* nameStr = (const char*)nameAttr;
            if (prefix && prefix[0])
                snprintf(path, sizeof(path), "%s.%s", prefix, nameStr);
            else
                snprintf(path, sizeof(path), "%s", nameStr);

            const char* fcStr = fcAttr ? (const char*)fcAttr : NULL;
            const char* bTypeStr = (const char*)bTypeAttr;
            uint8_t trgOps = 0;
            if (xml_attr_true(dchgAttr)) trgOps |= TRG_OPT_DATA_CHANGED;
            if (xml_attr_true(qchgAttr)) trgOps |= TRG_OPT_QUALITY_CHANGED;
            if (xml_attr_true(dupdAttr)) trgOps |= TRG_OPT_DATA_UPDATE;

            const char* typeStr = typeAttr ? (const char*)typeAttr : NULL;

            add_da_entry(doTypeId, path, fcStr, bTypeStr, typeStr, trgOps);

            if (typeAttr)
                collect_da_type(templates, doTypeId, (const char*)typeAttr, path, fcStr, trgOps);

            xmlFree(nameAttr);
            if (fcAttr) xmlFree(fcAttr);
            xmlFree(bTypeAttr);
            if (typeAttr) xmlFree(typeAttr);
            if (dchgAttr) xmlFree(dchgAttr);
            if (qchgAttr) xmlFree(qchgAttr);
            if (dupdAttr) xmlFree(dupdAttr);
        }
        else if (xmlStrcmp(child->name, (const xmlChar*)"SDO") == 0) {
            xmlChar* nameAttr = xmlGetProp(child, (const xmlChar*)"name");
            xmlChar* typeAttr = xmlGetProp(child, (const xmlChar*)"type");
            if (!nameAttr || !typeAttr) {
                if (nameAttr) xmlFree(nameAttr);
                if (typeAttr) xmlFree(typeAttr);
                continue;
            }

            char path[256];
            const char* nameStr = (const char*)nameAttr;
            if (prefix && prefix[0])
                snprintf(path, sizeof(path), "%s.%s", prefix, nameStr);
            else
                snprintf(path, sizeof(path), "%s", nameStr);

            collect_do_type(templates, (const char*)typeAttr, path);

            xmlFree(nameAttr);
            xmlFree(typeAttr);
        }
    }
}

static void collect_da_type(xmlNode* templates, const char* doTypeId, const char* daTypeId,
                            const char* prefix, const char* inheritedFc, uint8_t inheritedTrgOps)
{
    if (!templates || !daTypeId)
        return;

    xmlNode* daTypeNode = find_node(templates->children, "DAType", "id", daTypeId);
    if (!daTypeNode)
        return;

    for (xmlNode* child = daTypeNode->children; child; child = child->next) {
        if (child->type != XML_ELEMENT_NODE)
            continue;

        if (xmlStrcmp(child->name, (const xmlChar*)"BDA") != 0 &&
            xmlStrcmp(child->name, (const xmlChar*)"DA")  != 0)
            continue;

        xmlChar* nameAttr = xmlGetProp(child, (const xmlChar*)"name");
        xmlChar* fcAttr   = xmlGetProp(child, (const xmlChar*)"fc");
        xmlChar* bTypeAttr= xmlGetProp(child, (const xmlChar*)"bType");
        xmlChar* typeAttr = xmlGetProp(child, (const xmlChar*)"type");
        xmlChar* dchgAttr = xmlGetProp(child, (const xmlChar*)"dchg");
        xmlChar* qchgAttr = xmlGetProp(child, (const xmlChar*)"qchg");
        xmlChar* dupdAttr = xmlGetProp(child, (const xmlChar*)"dupd");

        if (!nameAttr) {
            if (fcAttr) xmlFree(fcAttr);
            if (bTypeAttr) xmlFree(bTypeAttr);
            if (typeAttr) xmlFree(typeAttr);
            if (dchgAttr) xmlFree(dchgAttr);
            if (qchgAttr) xmlFree(qchgAttr);
            if (dupdAttr) xmlFree(dupdAttr);
            continue;
        }

        char path[256];
        const char* nameStr = (const char*)nameAttr;
        if (prefix && prefix[0])
            snprintf(path, sizeof(path), "%s.%s", prefix, nameStr);
        else
            snprintf(path, sizeof(path), "%s", nameStr);

        const char* fcStr = fcAttr ? (const char*)fcAttr : inheritedFc;
        const char* bTypeStr = bTypeAttr ? (const char*)bTypeAttr : NULL;
        uint8_t trgOps = inheritedTrgOps;
        if (dchgAttr || qchgAttr || dupdAttr) {
            trgOps = 0;
            if (xml_attr_true(dchgAttr)) trgOps |= TRG_OPT_DATA_CHANGED;
            if (xml_attr_true(qchgAttr)) trgOps |= TRG_OPT_QUALITY_CHANGED;
            if (xml_attr_true(dupdAttr)) trgOps |= TRG_OPT_DATA_UPDATE;
        }

        const char* typeStr = typeAttr ? (const char*)typeAttr : NULL;

        add_da_entry(doTypeId, path, fcStr, bTypeStr, typeStr, trgOps);

        if (typeAttr)
            collect_da_type(templates, doTypeId, (const char*)typeAttr, path, fcStr, trgOps);

        xmlFree(nameAttr);
        if (fcAttr) xmlFree(fcAttr);
        if (bTypeAttr) xmlFree(bTypeAttr);
        if (typeAttr) xmlFree(typeAttr);
        if (dchgAttr) xmlFree(dchgAttr);
        if (qchgAttr) xmlFree(qchgAttr);
        if (dupdAttr) xmlFree(dupdAttr);
    }
}

static void parse_icd(xmlDocPtr doc) {
    xmlNode* root = xmlDocGetRootElement(doc);
    xmlNode* templates = find_node(root->children, "DataTypeTemplates", NULL, NULL);
    if (!templates) return;

    // LNodeType → DOType
    for (xmlNode* ln = templates->children; ln; ln = ln->next) {
        if (ln->type != XML_ELEMENT_NODE) continue;
        if (xmlStrcmp(ln->name, (const xmlChar*)"LNodeType") != 0) continue;

        xmlChar* lnClassAttr = xmlGetProp(ln, (const xmlChar*)"lnClass");
        xmlChar* lnTypeAttr  = xmlGetProp(ln, (const xmlChar*)"id");
        const char* lnClass = lnClassAttr ? (const char*)lnClassAttr : NULL;
        const char* lnTypeId = lnTypeAttr ? (const char*)lnTypeAttr : NULL;

        for (xmlNode* doNode = ln->children; doNode; doNode = doNode->next) {
            if (doNode->type != XML_ELEMENT_NODE || xmlStrcmp(doNode->name, (const xmlChar*)"DO") != 0) continue;
            xmlChar* doNameAttr = xmlGetProp(doNode, (const xmlChar*)"name");
            xmlChar* doTypeAttr = xmlGetProp(doNode, (const xmlChar*)"type");

            const char* doName = doNameAttr ? (const char*)doNameAttr : NULL;
            const char* doType = doTypeAttr ? (const char*)doTypeAttr : NULL;

            // Look up the DOType to determine the CDC
            xmlNode* doTypeNode = find_node(templates->children, "DOType", "id", doType);
            if (!doTypeNode) continue;
            xmlChar* cdcAttr = xmlGetProp(doTypeNode, (const xmlChar*)"cdc");
            const char* cdc = cdcAttr ? (const char*)cdcAttr : NULL;

            DOEntry* e = calloc(1, sizeof(DOEntry));
            if (lnTypeId)
                strncpy(e->lnType, lnTypeId, sizeof(e->lnType)-1);
            if (lnClass)
                strncpy(e->lnClass, lnClass, sizeof(e->lnClass)-1);
            if (doName)
                strncpy(e->doName, doName, sizeof(e->doName)-1);
            if (doType)
                strncpy(e->doType, doType, sizeof(e->doType)-1);
            if (cdc)
                strncpy(e->cdc, cdc, sizeof(e->cdc)-1);
            e->next = do_list;
            do_list = e;

            collect_do_type(templates, doType, NULL);

            if (cdcAttr) xmlFree(cdcAttr);
            if (doNameAttr) xmlFree(doNameAttr);
            if (doTypeAttr) xmlFree(doTypeAttr);
        }

        if (lnClassAttr) xmlFree(lnClassAttr);
        if (lnTypeAttr) xmlFree(lnTypeAttr);
    }

    xmlNode* activeIed = find_active_ied(root);
    if (!activeIed) {
        fprintf(stderr, "No IED definition found in SCL file.\n");
        return;
    }

    collect_ln_nodes(activeIed);
    collect_dataset_nodes(activeIed);
    attach_goose_communication(root);
}

bool icd_load(const char* path) {
    icd_unload();
    xmlInitParser();
    fprintf(stderr, "dyn-io: reading XML\n");
    fflush(stderr);
    xmlDoc* doc = xmlReadFile(path, NULL, XML_PARSE_NONET);
    if (!doc)
        return false;
    fprintf(stderr, "dyn-io: parsing SCL structures\n");
    fflush(stderr);
    parse_icd(doc);
    xmlFreeDoc(doc);
    fprintf(stderr, "dyn-io: SCL parse done\n");
    fflush(stderr);
    return true;
}

bool icd_find_do_info(const char* lnTypeId, const char* do_name, DOInfo* out) {
    if (!lnTypeId || !do_name || !out)
        return false;

    for (DOEntry* e = do_list; e; e = e->next) {
        if (!strcmp(e->lnType, lnTypeId) && !strcmp(e->doName, do_name)) {
            snprintf(out->do_type_id, sizeof(out->do_type_id), "%s", e->doType);
            snprintf(out->cdc, sizeof(out->cdc), "%s", e->cdc);
            return true;
        }
    }
    return false;
}

bool icd_find_da_info(const char* do_type_id, const char* da_path, DAInfo* out) {
    for (DAEntry* e = da_list; e; e = e->next) {
        if (!strcmp(e->doType, do_type_id) && !strcmp(e->daPath, da_path)) {
            strncpy(out->fc, e->fc, sizeof(out->fc));
            strncpy(out->bType, e->bType, sizeof(out->bType));
            strncpy(out->typeId, e->typeId, sizeof(out->typeId));
            out->trgOps = e->trgOps;
            return true;
        }
    }
    return false;
}

bool icd_da_exists(const char* do_type_id, const char* da_path) {
    for (DAEntry* e = da_list; e; e = e->next) {
        if (!strcmp(e->doType, do_type_id) && !strcmp(e->daPath, da_path))
            return true;
    }
    return false;
}

void icd_foreach_da(const char* do_type_id,
                    void (*callback)(const char* path, const DAInfo* info, void* ctx),
                    void* ctx)
{
    if (!do_type_id || !callback)
        return;

    for (DAEntry* e = da_list; e; e = e->next) {
        if (strcmp(e->doType, do_type_id) != 0)
            continue;

        DAInfo info = {0};
        strncpy(info.fc, e->fc, sizeof(info.fc));
        strncpy(info.bType, e->bType, sizeof(info.bType));
        strncpy(info.typeId, e->typeId, sizeof(info.typeId));
        info.trgOps = e->trgOps;
        callback(e->daPath, &info, ctx);
    }
}

void icd_foreach_do(const char* lnTypeId,
                    void (*callback)(const char* doName, const DOInfo* info, void* ctx),
                    void* ctx)
{
    if (!lnTypeId || !callback)
        return;

    for (DOEntry* e = do_list; e; e = e->next) {
        if (strcmp(e->lnType, lnTypeId) != 0)
            continue;

        DOInfo info = {0};
        snprintf(info.do_type_id, sizeof(info.do_type_id), "%s", e->doType);
        snprintf(info.cdc, sizeof(info.cdc), "%s", e->cdc);
        callback(e->doName, &info, ctx);
    }
}

void icd_foreach_ln_instance(void (*callback)(const LNInstanceInfo* info, void* ctx),
                             void* ctx)
{
    if (!callback)
        return;

    for (LNInstEntry* e = ln_instances; e; e = e->next) {
        LNInstanceInfo info = {0};
        snprintf(info.ldInst, sizeof(info.ldInst), "%s", e->ldInst);
        snprintf(info.prefix, sizeof(info.prefix), "%s", e->prefix);
        snprintf(info.lnClass, sizeof(info.lnClass), "%s", e->lnClass);
        snprintf(info.lnInst, sizeof(info.lnInst), "%s", e->lnInst);
        snprintf(info.lnType, sizeof(info.lnType), "%s", e->lnType);
        snprintf(info.lnName, sizeof(info.lnName), "%s", e->lnName);
        info.isLn0 = e->isLn0;
        callback(&info, ctx);
    }
}

bool icd_find_ln_type_by_name(const char* ldInst, const char* lnName, char lnTypeOut[64])
{
    if (!lnName || !lnTypeOut)
        return false;

    for (LNInstEntry* e = ln_instances; e; e = e->next) {
        if (ldInst && *ldInst && strcmp(e->ldInst, ldInst) != 0)
            continue;
        if (strcmp(e->lnName, lnName) == 0) {
            snprintf(lnTypeOut, 64, "%s", e->lnType);
            return true;
        }
    }
    return false;
}

bool icd_find_ln_type_by_parts(const char* ldInst, const char* prefix, const char* lnClass, const char* lnInst, char lnTypeOut[64])
{
    if (!lnTypeOut)
        return false;

    for (LNInstEntry* e = ln_instances; e; e = e->next) {
        if (ldInst && *ldInst && strcmp(e->ldInst, ldInst) != 0)
            continue;
        if (prefix && *prefix) {
            if (strcmp(e->prefix, prefix) != 0)
                continue;
        } else if (e->prefix[0]) {
            continue;
        }
        if (lnClass && *lnClass) {
            if (strcmp(e->lnClass, lnClass) != 0)
                continue;
        }
        if (lnInst && *lnInst) {
            if (strcmp(e->lnInst, lnInst) != 0)
                continue;
        } else if (e->lnInst[0]) {
            continue;
        }
        snprintf(lnTypeOut, 64, "%s", e->lnType);
        return true;
    }
    return false;
}

void icd_foreach_dataset(void (*callback)(const char* ldInst, const char* lnName, const char* dsName, void* ctx),
                        void* ctx)
{
    if (!callback)
        return;
    for (DataSetEntryDef* ds = dataset_list; ds; ds = ds->next) {
        callback(ds->ldInst, ds->lnName, ds->name, ctx);
    }
}

void icd_foreach_dataset_fcda(const char* ldInst, const char* lnName, const char* dsName,
                              void (*callback)(const FCDAInfo* info, void* ctx),
                              void* ctx)
{
    if (!callback)
        return;
    for (DataSetEntryDef* ds = dataset_list; ds; ds = ds->next) {
        if (ldInst && *ldInst && strcmp(ds->ldInst, ldInst) != 0)
            continue;
        if (lnName && *lnName && strcmp(ds->lnName, lnName) != 0)
            continue;
        if (dsName && *dsName && strcmp(ds->name, dsName) != 0)
            continue;
        for (FcdaEntry* fcda = ds->members; fcda; fcda = fcda->next) {
            FCDAInfo info = {0};
            snprintf(info.ldInst, sizeof(info.ldInst), "%s", fcda->ldInst);
            snprintf(info.prefix, sizeof(info.prefix), "%s", fcda->prefix);
            snprintf(info.lnClass, sizeof(info.lnClass), "%s", fcda->lnClass);
            snprintf(info.lnInst, sizeof(info.lnInst), "%s", fcda->lnInst);
            snprintf(info.doName, sizeof(info.doName), "%s", fcda->doName);
            snprintf(info.daName, sizeof(info.daName), "%s", fcda->daName);
            snprintf(info.fc, sizeof(info.fc), "%s", fcda->fc);
            callback(&info, ctx);
        }
    }
}

bool icd_lookup_ln_class(const char* ln_name, char out[16]) {
    if (!ln_name || !out)
        return false;

    for (LNEntry* e = ln_list; e; e = e->next) {
        if (!strcmp(e->name, ln_name)) {
            strncpy(out, e->lnClass, 15);
            out[15] = '\0';
            return true;
        }
    }
    return false;
}

void icd_foreach_report(void (*callback)(const ReportControlInfo* info, void* ctx), void* ctx)
{
    if (!callback)
        return;

    for (ReportEntry* e = report_list; e; e = e->next) {
        ReportControlInfo info = {0};
        snprintf(info.ldInst, sizeof(info.ldInst), "%s", e->ldInst);
        snprintf(info.lnName, sizeof(info.lnName), "%s", e->lnName);
        snprintf(info.name, sizeof(info.name), "%s", e->name);
        snprintf(info.dataSet, sizeof(info.dataSet), "%s", e->dataSet);
        snprintf(info.rptId, sizeof(info.rptId), "%s", e->rptId);
        info.confRev = e->confRev;
        info.intgPd = e->intgPd;
        info.bufTime = e->bufTime;
        info.rptEnabledMax = e->rptEnabledMax;
        info.trgOps = e->trgOps;
        info.optFields = e->optFields;
        info.buffered = e->buffered;
        callback(&info, ctx);
    }
}

void icd_foreach_goose(void (*callback)(const GooseControlInfo* info, void* ctx), void* ctx)
{
    if (!callback)
        return;

    for (GooseEntry* e = goose_list; e; e = e->next) {
        GooseControlInfo info = {0};
        snprintf(info.ldInst, sizeof(info.ldInst), "%s", e->ldInst);
        snprintf(info.lnName, sizeof(info.lnName), "%s", e->lnName);
        snprintf(info.name, sizeof(info.name), "%s", e->name);
        snprintf(info.dataSet, sizeof(info.dataSet), "%s", e->dataSet);
        snprintf(info.appId, sizeof(info.appId), "%s", e->appId);
        info.confRev = e->confRev;
        info.fixedOffs = e->fixedOffs;
        info.minTime = e->minTime;
        info.maxTime = e->maxTime;
        info.has_comm_address = e->has_comm_address;
        memcpy(info.dstMac, e->dstMac, 6);
        info.vlanId = e->vlanId;
        info.vlanPriority = e->vlanPriority;
        info.ethAppId = e->ethAppId;
        callback(&info, ctx);
    }
}

bool icd_set_active_ied(const char* name, const char* accessPoint)
{
    if (!name || !*name)
        return false;

    snprintf(selected_ied_name, sizeof(selected_ied_name), "%s", name);
    if (accessPoint && *accessPoint)
        snprintf(selected_ap_name, sizeof(selected_ap_name), "%s", accessPoint);
    else
        selected_ap_name[0] = '\0';
    return true;
}

void icd_unload() {
    while (do_list) {
        DOEntry* tmp = do_list;
        do_list = do_list->next;
        free(tmp);
    }
    while (da_list) {
        DAEntry* tmp = da_list;
        da_list = da_list->next;
        free(tmp);
    }
    while (ln_list) {
        LNEntry* tmp = ln_list;
        ln_list = ln_list->next;
        free(tmp);
    }
    while (ln_instances) {
        LNInstEntry* tmp = ln_instances;
        ln_instances = ln_instances->next;
        free(tmp);
    }
    while (dataset_list) {
        DataSetEntryDef* ds = dataset_list;
        dataset_list = dataset_list->next;
        FcdaEntry* fcda = ds->members;
        while (fcda) {
            FcdaEntry* ftmp = fcda;
            fcda = fcda->next;
            free(ftmp);
        }
        free(ds);
    }
    while (report_list) {
        ReportEntry* r = report_list;
        report_list = report_list->next;
        free(r);
    }
    while (goose_list) {
        GooseEntry* g = goose_list;
        goose_list = goose_list->next;
        free(g);
    }
}
