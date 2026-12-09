#define _POSIX_C_SOURCE 200809L
#include <iec61850_dynamic_model.h>
#include <iec61850_cdc.h>
#include <iec61850_client.h>
#include <stdatomic.h>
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

typedef struct {
    int ioa, target, phase;
} SerialCommand;

static bool received(void* ctx, int address, CS101_ASDU asdu)
{
    SerialCommand* command = ctx;
    (void)address;
    if (command && CS101_ASDU_getTypeID(asdu) == C_SC_NA_1) {
        InformationObject element = CS101_ASDU_getElement(asdu, 0);
        if (!element) return false;
        int cot = CS101_ASDU_getCOT(asdu);
        bool selected = SingleCommand_isSelect((SingleCommand)element);
        if (InformationObject_getObjectAddress(element) == command->ioa) {
            if (CS101_ASDU_isNegative(asdu)) command->phase = -1;
            else if (cot == CS101_COT_ACTIVATION_CON && selected && command->phase == 1) command->phase = 2;
            else if (cot == CS101_COT_ACTIVATION_TERMINATION && !selected && command->phase == 3) command->phase = 4;
        }
        InformationObject_destroy(element);
    }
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

static int serial_client(const char* path, SerialCommand* command)
{
    SerialPort port = SerialPort_create(path, 9600, 8, 'N', 1);
    if (!port || !SerialPort_open(port)) return 1;
    CS101_Master master = CS101_Master_create(port, NULL, NULL, IEC60870_LINK_LAYER_UNBALANCED);
    if (!master) return 1;
    CS101_Master_getLinkLayerParameters(master)->addressLength = 1;
    CS101_Master_setASDUReceivedHandler(master, received, command);
    CS101_Master_addSlave(master, 1);
    for (unsigned i = 0; i < 2500; ++i) {
        CS101_Master_run(master);
        if (command && (command->phase < 0 || command->phase == 4)) break;
        if (command && ((i >= 30 && command->phase == 0) || command->phase == 2) &&
            CS101_Master_isChannelReady(master, 1)) {
            bool select = command->phase == 0;
            InformationObject object = (InformationObject)SingleCommand_create(NULL, command->ioa,
                command->target != 0, select, 0);
            command->phase = select ? 1 : 3;
            CS101_Master_useSlaveAddress(master, 1);
            CS101_Master_sendProcessCommand(master, CS101_COT_ACTIVATION, 1, object);
            InformationObject_destroy(object);
        } else CS101_Master_pollSingleSlave(master, 1);
        pause_ms(10);
    }
    CS101_Master_destroy(master);
    SerialPort_close(port);
    SerialPort_destroy(port);
    if (command) printf("101 command result %d\n", command->phase);
    return command && command->phase != 4 ? 1 : 0;
}

typedef struct {
    IedServer server;
    DataAttribute* state;
    atomic_int policy;
    bool double_point;
} Simulation;

static ControlHandlerResult operate(ControlAction action, void* context, MmsValue* value, bool test)
{
    (void)action;
    Simulation* simulation = context;
    int policy = atomic_load(&simulation->policy);
    if (test || policy == 1 || MmsValue_getType(value) != MMS_BOOLEAN) return CONTROL_RESULT_FAILED;
    if (policy != 2) {
        bool on = MmsValue_getBoolean(value);
        if (simulation->double_point)
            IedServer_updateDbposValue(simulation->server, simulation->state, on ? DBPOS_ON : DBPOS_OFF);
        else IedServer_updateBooleanAttributeValue(simulation->server, simulation->state, on);
    }
    return CONTROL_RESULT_OK;
}

static void terminate_control(void* context, ControlObjectClient control)
{
    LastApplError error = ControlObjectClient_getLastApplError(control);
    atomic_int* result = context;
    atomic_store(result, error.error == CONTROL_ERROR_NO_ERROR && error.addCause == ADD_CAUSE_UNKNOWN ? 1 : -1);
}

static int mms_client(int port, const char* reference, bool value)
{
    IedConnection client = IedConnection_create();
    IedClientError error;
    IedConnection_setConnectTimeout(client, 2000);
    IedConnection_setRequestTimeout(client, 9000);
    IedConnection_connect(client, &error, "127.0.0.1", port);
    ControlObjectClient control = error == IED_ERROR_OK ?
        ControlObjectClient_create(reference, client) : NULL;
    bool accepted = false;
    if (control) {
        MmsValue* arg = MmsValue_newBoolean(value);
        ControlModel model = ControlObjectClient_getControlModel(control);
        bool enhanced = model == CONTROL_MODEL_DIRECT_ENHANCED || model == CONTROL_MODEL_SBO_ENHANCED;
        atomic_int termination;
        atomic_init(&termination, 0);
        if (enhanced) ControlObjectClient_setCommandTerminationHandler(control, terminate_control, &termination);
        bool selected = model == CONTROL_MODEL_SBO_NORMAL ? ControlObjectClient_select(control) :
            model == CONTROL_MODEL_SBO_ENHANCED ? ControlObjectClient_selectWithValue(control, arg) : true;
        accepted = selected && ControlObjectClient_operate(control, arg, 0);
        if (accepted && enhanced) {
            for (int i = 0; i < 400 && !atomic_load(&termination); ++i) pause_ms(20);
            accepted = atomic_load(&termination) == 1;
        }
        MmsValue_delete(arg);
        ControlObjectClient_destroy(control);
    }
    IedConnection_destroy(client);
    puts(accepted ? "MMS command accepted" : "MMS command rejected");
    return accepted ? 0 : 1;
}

static int iod_server(int port, int model_type)
{
    IedModel* model = IedModel_create("Test");
    LogicalDevice* ld = LogicalDevice_create("LD", model);
    LogicalNode* ln = LogicalNode_create("LLN0", ld);
    DataObject* object = CDC_SPC_create("State", (ModelNode*)ln, 0, model_type);
    DataAttribute* state = (DataAttribute*)ModelNode_getChild((ModelNode*)object, "stVal");
    DataAttribute* time = (DataAttribute*)ModelNode_getChild((ModelNode*)object, "t");
    DataAttribute* quality = (DataAttribute*)ModelNode_getChild((ModelNode*)object, "q");
    DataSet* dataset = DataSet_create("Events", ln);
    DataSetEntry_create(dataset, "LLN0$ST$State$stVal", -1, NULL);
    DataSetEntry_create(dataset, "LLN0$ST$State$q", -1, NULL);
    DataSetEntry_create(dataset, "LLN0$ST$State$t", -1, NULL);
    DataObject* double_object = NULL;
    if (model_type == CDC_CTL_MODEL_SBO_ENHANCED) {
        double_object = CDC_DPC_create("DoubleState", (ModelNode*)ln, 0, model_type);
        DataSetEntry_create(dataset, "LLN0$ST$DoubleState$stVal", -1, NULL);
        DataSetEntry_create(dataset, "LLN0$ST$DoubleState$q", -1, NULL);
    }
    ReportControlBlock_create("Events", ln, "TestEvents", true, "Events", 1,
        TRG_OPT_DATA_CHANGED | TRG_OPT_QUALITY_CHANGED | TRG_OPT_GI,
        RPT_OPT_SEQ_NUM | RPT_OPT_REASON_FOR_INCLUSION | RPT_OPT_ENTRY_ID |
        RPT_OPT_BUFFER_OVERFLOW | RPT_OPT_CONF_REV, 0, 0);
    IedServer server = IedServer_create(model);
    Simulation simulation = {.server = server, .state = state};
    atomic_init(&simulation.policy, 0);
    IedServer_setControlHandler(server, object, operate, &simulation);
    Simulation double_sim = {.server = server, .double_point = true};
    atomic_init(&double_sim.policy, 0);
    if (double_object) {
        double_sim.state = (DataAttribute*)ModelNode_getChild((ModelNode*)double_object, "stVal");
        IedServer_updateDbposValue(server, double_sim.state, DBPOS_OFF);
        IedServer_setControlHandler(server, double_object, operate, &double_sim);
    }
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
        else if (line[0] == 'q') IedServer_updateQuality(server, quality, QUALITY_VALIDITY_GOOD);
        else if (line[0] == 'r') atomic_store(&simulation.policy, 1);
        else if (line[0] == 'n') atomic_store(&simulation.policy, 2);
        else if (line[0] == 'a') atomic_store(&simulation.policy, 0);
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
    if (argc == 3 && !strcmp(argv[1], "serial")) return serial_client(argv[2], NULL);
    if (argc == 5 && !strcmp(argv[1], "serial-command")) {
        SerialCommand command = {.ioa = atoi(argv[3]), .target = atoi(argv[4])};
        return serial_client(argv[2], &command);
    }
    if (argc == 5 && !strcmp(argv[1], "mms")) return mms_client(atoi(argv[2]), argv[3], atoi(argv[4]) != 0);
    if (argc == 2 || argc == 3)
        return iod_server(atoi(argv[1]), argc == 3 ? atoi(argv[2]) : CDC_CTL_MODEL_DIRECT_NORMAL);
    return 1;
}
