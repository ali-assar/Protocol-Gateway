#define _POSIX_C_SOURCE 200809L
#include <iec61850_dynamic_model.h>
#include <iec61850_server.h>
#include <cs101_master.h>
#include <cs101_information_objects.h>
#include <hal_serial.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void pause_ms(unsigned ms)
{
    struct timespec delay = { .tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000 };
    nanosleep(&delay, NULL);
}

static bool received(void* ctx, int address, CS101_ASDU asdu)
{
    (void)ctx;
    (void)address;
    if (CS101_ASDU_getTypeID(asdu) == M_SP_TB_1) {
        InformationObject element = CS101_ASDU_getElement(asdu, 0);
        if (!element) return false;
        SinglePointInformation point = (SinglePointInformation)element;
        printf("101 %d %d %d\n", InformationObject_getObjectAddress(element),
               SinglePointInformation_getValue(point), SinglePointInformation_getQuality(point));
        fflush(stdout);
        InformationObject_destroy(element);
    }
    return true;
}

static int serial_client(const char* path)
{
    SerialPort port = SerialPort_create(path, 9600, 8, 'N', 1);
    if (!port || !SerialPort_open(port)) return 1;
    CS101_Master master = CS101_Master_create(port, NULL, NULL, IEC60870_LINK_LAYER_UNBALANCED);
    if (!master) return 1;
    CS101_Master_getLinkLayerParameters(master)->addressLength = 1;
    CS101_Master_setASDUReceivedHandler(master, received, NULL);
    CS101_Master_addSlave(master, 1);
    for (unsigned i = 0; i < 2500; ++i) {
        CS101_Master_pollSingleSlave(master, 1);
        CS101_Master_run(master);
        pause_ms(10);
    }
    CS101_Master_destroy(master);
    SerialPort_close(port);
    SerialPort_destroy(port);
    return 0;
}

static int iod_server(int port)
{
    IedModel* model = IedModel_create("Test");
    LogicalDevice* ld = LogicalDevice_create("LD", model);
    LogicalNode* ln = LogicalNode_create("LLN0", ld);
    DataObject* object = DataObject_create("State", (ModelNode*)ln, 0);
    DataAttribute* state = DataAttribute_create("stVal", (ModelNode*)object, IEC61850_BOOLEAN,
        IEC61850_FC_ST, TRG_OPT_DATA_CHANGED, 0, 0);
    DataAttribute* time = DataAttribute_create("t", (ModelNode*)object, IEC61850_TIMESTAMP,
        IEC61850_FC_ST, TRG_OPT_DATA_CHANGED, 0, 0);
    DataAttribute* quality = DataAttribute_create("q", (ModelNode*)object, IEC61850_QUALITY,
        IEC61850_FC_ST, TRG_OPT_QUALITY_CHANGED, 0, 0);
    DataSet* dataset = DataSet_create("Events", ln);
    DataSetEntry_create(dataset, "LLN0$ST$State$stVal", -1, NULL);
    DataSetEntry_create(dataset, "LLN0$ST$State$q", -1, NULL);
    DataSetEntry_create(dataset, "LLN0$ST$State$t", -1, NULL);
    ReportControlBlock_create("Events", ln, "TestEvents", true, "Events", 1,
        TRG_OPT_DATA_CHANGED | TRG_OPT_QUALITY_CHANGED | TRG_OPT_GI,
        RPT_OPT_SEQ_NUM | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_ENTRY_ID |
        RPT_OPT_BUFFER_OVERFLOW | RPT_OPT_CONF_REV, 0, 0);
    IedServer server = IedServer_create(model);
    IedServer_setLocalIpAddress(server, "127.0.0.1");
    IedServer_updateUTCTimeAttributeValue(server, time, 1760000000000ULL);
    IedServer_start(server, port);
    if (!IedServer_isRunning(server)) return 1;
    puts("READY");
    fflush(stdout);
    char line[16];
    while (fgets(line, sizeof(line), stdin)) {
        IedServer_lockDataModel(server);
        if (line[0] == 'x') IedServer_updateQuality(server, quality, QUALITY_VALIDITY_INVALID);
        else IedServer_updateBooleanAttributeValue(server, state, line[0] == '1');
        IedServer_unlockDataModel(server);
        pause_ms(60);
    }
    IedServer_stop(server);
    IedServer_destroy(server);
    IedModel_destroy(model);
    return 0;
}

int main(int argc, char** argv)
{
    if (argc == 3 && !strcmp(argv[1], "serial")) return serial_client(argv[2]);
    if (argc == 2) return iod_server(atoi(argv[1]));
    return 1;
}
