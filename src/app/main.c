/*
 * File: main.c
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Entry point that loads the ICD file, builds the model, and starts the MMS server.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <arpa/inet.h>

#include "model/icd_parser.h"
#include "model/model_iec.h"
#include "config/mapping.h"
#include "bridges/iec60870/iec60870_bridge.h"

#define DEFAULT_PORT 102

static bool parse_int_option(const char* text, int* result)
{
    char* end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno || end == text || *end || value < 0 || value > 2147483647L) return false;
    *result = (int)value;
    return true;
}

static bool serial_baud_supported(int baud)
{
    return baud == 9600 || baud == 19200 || baud == 38400 ||
           baud == 57600 || baud == 115200;
}

static bool ipv4_bind_valid(const char* bind)
{
    struct in_addr addr;
    return bind && inet_pton(AF_INET, bind, &addr) == 1;
}

static bool set_iec_number(const char* option, const char* value, Iec60870Options* o)
{
    struct { const char* name; int* field; } fields[] = {
        {"--iec101-cot-len", &o->cot_len101}, {"--iec101-ca-len", &o->ca_len101},
        {"--iec101-ioa-len", &o->ioa_len101}, {"--iec101-oa", &o->oa101},
        {"--iec101-max-asdu", &o->max_asdu101},
        {"--iec101-link-address-len", &o->link_address_len101},
        {"--iec101-ack-timeout-ms", &o->ack_timeout_ms101},
        {"--iec101-repeat-timeout-ms", &o->repeat_timeout_ms101},
        {"--iec101-link-state-timeout-ms", &o->link_state_timeout_ms101},
        {"--iec101-class1-queue", &o->class1_queue101},
        {"--iec101-class2-queue", &o->class2_queue101},
        {"--iec104-cot-len", &o->cot_len104}, {"--iec104-ca-len", &o->ca_len104},
        {"--iec104-ioa-len", &o->ioa_len104}, {"--iec104-oa", &o->oa104},
        {"--iec104-max-asdu", &o->max_asdu104},
        {"--iec104-k", &o->k104}, {"--iec104-w", &o->w104},
        {"--iec104-t0", &o->t0_104}, {"--iec104-t1", &o->t1_104},
        {"--iec104-t2", &o->t2_104}, {"--iec104-t3", &o->t3_104},
        {"--iec104-max-connections", &o->max_connections104},
        {"--iec104-high-queue", &o->high_queue104},
        {"--iec104-low-queue", &o->low_queue104},
        {"--iec104-redundancy-mode", &o->redundancy_mode104},
        {"--iec-command-timeout-ms", &o->command_timeout_ms},
        {"--iec-scan-ms", &o->scan_interval_ms},
    };
    for (size_t i = 0; i < sizeof(fields)/sizeof(fields[0]); i++)
        if (!strcmp(option, fields[i].name)) return parse_int_option(value, fields[i].field);
    return false;
}

static bool is_iec_number(const char* option)
{
    return !strncmp(option, "--iec101-", 9) || !strncmp(option, "--iec104-", 9) ||
           !strcmp(option, "--iec-command-timeout-ms") || !strcmp(option, "--iec-scan-ms");
}

static void print_usage(FILE* stream, const char* prog)
{
    fprintf(stream,
            "Usage: %s <model.cid> [tcp_port] [options]\n"
            "  -h, --help           Show this help\n"
            "  --ied NAME           Logical IED name filter\n"
            "  --ap ACCESSPOINT     Access point name\n"
            "  --fieldbus modbus|spa   Field serial protocol (default: modbus). Only one active.\n"
            "  --map CSV            Modbus IEC memory map (with --fieldbus modbus)\n"
            "  --map-spa CSV        SPA IEC memory map (with --fieldbus spa)\n"
            "  --point-map CSV      Unified fieldbus/IEC 61850/101/104 point map\n"
            "  --iec60870-map CSV   IEC 101/104 addresses for legacy fieldbus map\n"
            "  --iec104-port PORT   Enable IEC 104 server on PORT (usually 2404)\n"
            "  --iec104-bind IP     IEC 104 bind address (default 0.0.0.0)\n"
            "  --iec101-serial TTY  Enable IEC 101 slave on a separate serial port\n"
            "  --iec101-baud N      IEC 101 baud (default 9600)\n"
            "  --iec101-parity E|N|O, --iec101-data-bits 7|8, --iec101-stop-bits 1|2\n"
            "  --iec101-link-address N, --iec101-balanced\n"
            "  --iec101-link-address-len 1|2, --iec101-cot-len 1|2, --iec101-ca-len 1|2, --iec101-ioa-len 1|2|3\n"
            "  --iec101-oa N, --iec101-max-asdu N, --iec101-ack-timeout-ms N, --iec101-repeat-timeout-ms N\n"
            "  --iec101-link-state-timeout-ms N, --iec101-class1-queue N, --iec101-class2-queue N\n"
            "  --iec101-no-single-char-ack\n"
            "  --serial TTY         RS-485 serial device (used by the selected fieldbus)\n"
            "  --modbus-tcp HOST    Use Modbus TCP instead of Modbus RTU\n"
            "  --modbus-port PORT   Modbus TCP port (default 502)\n"
            "  --modbus-baud N, --modbus-parity E|N|O, --modbus-data-bits 7|8, --modbus-stop-bits 1|2\n"
            "  --modbus-poll-ms N, --modbus-timeout-ms N, --modbus-reconnect-ms N\n"
            "  --modbus-interframe-us N, --modbus-pulse-ms N, --modbus-max-failures N\n"
            "  --modbus-log-frames 0|1|2\n"
            "  --iec104-cot-len 1|2, --iec104-ca-len 1|2, --iec104-ioa-len 1|2|3\n"
            "  --iec104-oa N, --iec104-max-asdu N, --iec104-k N, --iec104-w N\n"
            "  --iec104-t0 N, --iec104-t1 N, --iec104-t2 N, --iec104-t3 N (seconds)\n"
            "  --iec104-max-connections N, --iec104-high-queue N, --iec104-low-queue N\n"
            "  --iec104-redundancy-mode 0|1, --iec-command-timeout-ms N, --iec-scan-ms N\n"
            "  --mms-bind IPv4, --mms-max-clients N, --mms-brcb-buffer N, --mms-urcb-buffer N\n"
            "  --validate           Validate CID and maps without opening listeners or fieldbus\n"
            "  Modbus serial defaults: 115200 8N1\n"
            "  SPA serial defaults:    9600 7E1 (override with --spa-baud / --spa-parity / ...)\n"
            "  --spa-baud N\n"
            "  --spa-parity E|N|O\n"
            "  --spa-data-bits 7|8\n"
            "  --spa-stop-bits 1|2\n"
            "  --spa-poll-ms N, --spa-timeout-ms N, --spa-interframe-us N\n"
            "  --spa-pulse-ms N, --spa-max-failures N\n"
            "  --spa-log-frames 0|1|2\n"
            "  GOOSE (IEC 61850-8-1):\n"
            "  --goose-iface IFACE    Ethernet NIC for GOOSE frames (e.g. eth0); requires root/CAP_NET_RAW\n"
            "  --goose-wait-mms       Do not enable GoEna at startup; MMS client enables GoCBs\n"
            "  --no-goose-model       Skip GSEControlBlock creation (workaround for large Siemens CIDs)\n",
            prog);
}

int main(int argc, char** argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        print_usage(stdout, argv[0]);
        return 0;
    }
    if (argc < 2) {
        print_usage(stderr, argv[0]);
        return 1;
    }

    const char* cid_path = argv[1];

    int tcp_port = DEFAULT_PORT;
    int argi = 2;
    if (argi < argc && argv[argi][0] != '-') {
        if (!parse_int_option(argv[argi], &tcp_port) || tcp_port < 1 || tcp_port > 65535) {
            fprintf(stderr, "Invalid MMS TCP port\n"); return 1;
        }
        argi++;
    }

    const char* ied_name = NULL;
    const char* ap_name = NULL;
    const char* map_path = NULL;
    const char* map_spa_path = NULL;
    const char* serial_path = NULL;
    const char* modbus_tcp_host = NULL;
    int modbus_tcp_port = 502;
    bool validate_only = false;
    const char* fieldbus_opt = "modbus";
    int spa_baud = 9600;
    int spa_data_bits = 7;
    int spa_stop_bits = 1;
    char spa_parity = 'E';
    int modbus_baud = 115200, modbus_data_bits = 8, modbus_stop_bits = 1;
    char modbus_parity = 'N';
    int modbus_poll_ms = 1000, modbus_timeout_ms = 500, modbus_reconnect_ms = 1000;
    int modbus_interframe_us = 10000, modbus_pulse_ms = 5000, modbus_max_failures = 20;
    int modbus_log_frames = 1;
    int spa_poll_ms = 1000, spa_timeout_ms = 500, spa_interframe_us = 10000;
    int spa_pulse_ms = 5000, spa_max_failures = 20;
    int spa_log_frames = 0;
    const char* goose_iface_opt = NULL;
    int goose_wait_mms = 0;
    int goose_model_enable = 1;
    const char* mms_bind = NULL;
    int mms_max_clients = 5;
    int mms_brcb_bytes = 65536;
    int mms_urcb_bytes = 65536;
    Iec60870Options iec60870 = {
        .baud101 = 9600, .data_bits101 = 8, .stop_bits101 = 1,
        .parity101 = 'E', .link_address101 = 1,
        .cot_len101 = 2, .ca_len101 = 2, .ioa_len101 = 3, .max_asdu101 = 249,
        .cot_len104 = 2, .ca_len104 = 2, .ioa_len104 = 3, .max_asdu104 = 249,
        .link_address_len101 = 1, .ack_timeout_ms101 = 200,
        .repeat_timeout_ms101 = 1000, .single_char_ack101 = true,
        .link_state_timeout_ms101 = 5000,
        .k104 = 12, .w104 = 8, .t0_104 = 10, .t1_104 = 15,
        .t2_104 = 10, .t3_104 = 20, .max_connections104 = 5,
        .command_timeout_ms = 10000, .scan_interval_ms = 200
    };

    while (argi < argc) {
        if (strcmp(argv[argi], "--ied") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --ied\n");
                return 1;
            }
            ied_name = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--ap") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --ap\n");
                return 1;
            }
            ap_name = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--map") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --map\n");
                return 1;
            }
            map_path = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--map-spa") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --map-spa\n");
                return 1;
            }
            map_spa_path = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--serial") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --serial\n");
                return 1;
            }
            serial_path = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--modbus-tcp") == 0) {
            if (argi + 1 >= argc) { fprintf(stderr, "Missing value for --modbus-tcp\n"); return 1; }
            modbus_tcp_host = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--modbus-port") == 0) {
            if (argi + 1 >= argc) { fprintf(stderr, "Missing value for --modbus-port\n"); return 1; }
            char* end = NULL;
            long port = strtol(argv[argi + 1], &end, 10);
            if (!end || *end || port < 1 || port > 65535) {
                fprintf(stderr, "Invalid --modbus-port\n"); return 1;
            }
            modbus_tcp_port = (int)port;
            argi += 2;
        }
        else if (strcmp(argv[argi], "--validate") == 0) {
            validate_only = true;
            argi++;
        }
        else if (strcmp(argv[argi], "--point-map") == 0 ||
                 strcmp(argv[argi], "--iec60870-map") == 0 ||
                 strcmp(argv[argi], "--iec104-port") == 0 ||
                 strcmp(argv[argi], "--iec104-bind") == 0 ||
                 strcmp(argv[argi], "--iec101-serial") == 0 ||
                 strcmp(argv[argi], "--iec101-baud") == 0 ||
                 strcmp(argv[argi], "--iec101-parity") == 0 ||
                 strcmp(argv[argi], "--iec101-data-bits") == 0 ||
                 strcmp(argv[argi], "--iec101-stop-bits") == 0 ||
                 strcmp(argv[argi], "--iec101-link-address") == 0) {
            if (argi + 1 >= argc) { fprintf(stderr, "Missing value for %s\n", argv[argi]); return 1; }
            const char* option = argv[argi];
            const char* value = argv[argi + 1];
            if (!strcmp(option, "--point-map")) iec60870.point_map = value;
            else if (!strcmp(option, "--iec60870-map")) iec60870.address_map = value;
            else if (!strcmp(option, "--iec104-port")) iec60870.port104 = atoi(value);
            else if (!strcmp(option, "--iec104-bind")) iec60870.bind_address = value;
            else if (!strcmp(option, "--iec101-serial")) iec60870.serial101 = value;
            else if (!strcmp(option, "--iec101-baud")) iec60870.baud101 = atoi(value);
            else if (!strcmp(option, "--iec101-parity")) iec60870.parity101 = value[0];
            else if (!strcmp(option, "--iec101-data-bits")) iec60870.data_bits101 = atoi(value);
            else if (!strcmp(option, "--iec101-stop-bits")) iec60870.stop_bits101 = atoi(value);
            else if (!strcmp(option, "--iec101-link-address")) iec60870.link_address101 = atoi(value);
            argi += 2;
        }
        else if (strcmp(argv[argi], "--iec101-balanced") == 0) {
            iec60870.balanced101 = true;
            argi++;
        }
        else if (strcmp(argv[argi], "--iec101-no-single-char-ack") == 0) {
            iec60870.single_char_ack101 = false;
            argi++;
        }
        else if (!strcmp(argv[argi], "--mms-bind")) {
            if (++argi >= argc) return 1;
            mms_bind = argv[argi++];
        }
        else if (!strcmp(argv[argi], "--mms-max-clients") ||
                 !strcmp(argv[argi], "--mms-brcb-buffer") ||
                 !strcmp(argv[argi], "--mms-urcb-buffer")) {
            const char* option = argv[argi++];
            int* target = !strcmp(option, "--mms-max-clients") ? &mms_max_clients :
                          !strcmp(option, "--mms-brcb-buffer") ? &mms_brcb_bytes : &mms_urcb_bytes;
            if (argi >= argc || !parse_int_option(argv[argi++], target)) {
                fprintf(stderr, "Invalid %s\n", option); return 1;
            }
        }
        else if (is_iec_number(argv[argi])) {
            if (argi + 1 >= argc || !set_iec_number(argv[argi], argv[argi + 1], &iec60870)) {
                fprintf(stderr, "Invalid or unsupported %s\n", argv[argi]); return 1;
            }
            argi += 2;
        }
        else if (strcmp(argv[argi], "--fieldbus") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --fieldbus\n");
                return 1;
            }
            fieldbus_opt = argv[argi + 1];
            argi += 2;
        }
        else if (!strcmp(argv[argi], "--modbus-parity")) {
            if (++argi >= argc || strlen(argv[argi]) != 1) return 1;
            modbus_parity = argv[argi++][0];
        }
        else if (!strncmp(argv[argi], "--modbus-", 9) ||
                 (!strncmp(argv[argi], "--spa-", 6) &&
                  strcmp(argv[argi], "--spa-baud") && strcmp(argv[argi], "--spa-parity") &&
                  strcmp(argv[argi], "--spa-data-bits") && strcmp(argv[argi], "--spa-stop-bits"))) {
            const char* option = argv[argi++];
            struct { const char* name; int* target; } fields[] = {
                {"--modbus-baud", &modbus_baud}, {"--modbus-data-bits", &modbus_data_bits},
                {"--modbus-stop-bits", &modbus_stop_bits},
                {"--modbus-poll-ms", &modbus_poll_ms}, {"--modbus-timeout-ms", &modbus_timeout_ms},
                {"--modbus-reconnect-ms", &modbus_reconnect_ms},
                {"--modbus-interframe-us", &modbus_interframe_us},
                {"--modbus-pulse-ms", &modbus_pulse_ms},
                {"--modbus-max-failures", &modbus_max_failures},
                {"--modbus-log-frames", &modbus_log_frames},
                {"--spa-poll-ms", &spa_poll_ms}, {"--spa-timeout-ms", &spa_timeout_ms},
                {"--spa-interframe-us", &spa_interframe_us},
                {"--spa-pulse-ms", &spa_pulse_ms}, {"--spa-max-failures", &spa_max_failures},
                {"--spa-log-frames", &spa_log_frames}
            };
            bool found = false;
            for (size_t i = 0; i < sizeof(fields)/sizeof(fields[0]); ++i)
                if (!strcmp(option, fields[i].name)) {
                    found = argi < argc && parse_int_option(argv[argi], fields[i].target);
                    break;
                }
            if (!found) { fprintf(stderr, "Invalid %s\n", option); return 1; }
            argi++;
        }
        else if (strcmp(argv[argi], "--spa-baud") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --spa-baud\n");
                return 1;
            }
            spa_baud = (int)strtol(argv[argi + 1], NULL, 10);
            argi += 2;
        }
        else if (strcmp(argv[argi], "--spa-parity") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --spa-parity\n");
                return 1;
            }
            const char* p = argv[argi + 1];
            if (!p[0] || p[1] != '\0') {
                fprintf(stderr, "--spa-parity must be a single character E, N, or O\n");
                return 1;
            }
            spa_parity = p[0];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--spa-data-bits") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --spa-data-bits\n");
                return 1;
            }
            spa_data_bits = (int)strtol(argv[argi + 1], NULL, 10);
            argi += 2;
        }
        else if (strcmp(argv[argi], "--spa-stop-bits") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --spa-stop-bits\n");
                return 1;
            }
            spa_stop_bits = (int)strtol(argv[argi + 1], NULL, 10);
            argi += 2;
        }
        else if (strcmp(argv[argi], "--goose-iface") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --goose-iface\n");
                return 1;
            }
            goose_iface_opt = argv[argi + 1];
            argi += 2;
        }
        else if (strcmp(argv[argi], "--goose-wait-mms") == 0) {
            goose_wait_mms = 1;
            argi += 1;
        }
        else if (strcmp(argv[argi], "--no-goose-model") == 0) {
            goose_model_enable = 0;
            argi += 1;
        }
        else {
            fprintf(stderr, "Unknown argument: %s\n", argv[argi]);
            print_usage(stderr, argv[0]);
            return 1;
        }
    }

    FieldBus fb;
    if (!strcasecmp(fieldbus_opt, "modbus"))
        fb = FIELD_BUS_MODBUS;
    else if (!strcasecmp(fieldbus_opt, "spa"))
        fb = FIELD_BUS_SPA;
    else {
        fprintf(stderr, "Invalid --fieldbus '%s' (use modbus or spa)\n", fieldbus_opt);
        return 1;
    }

    if (map_path && map_spa_path) {
        fprintf(stderr, "Use either --map (Modbus) or --map-spa (SPA), not both.\n");
        return 1;
    }
    if (iec60870.point_map && (map_path || map_spa_path || iec60870.address_map)) {
        fprintf(stderr, "--point-map cannot be combined with legacy map options\n");
        return 1;
    }
    if (iec60870.port104 < 0 || iec60870.port104 > 65535 ||
        iec60870.baud101 <= 0 || iec60870.link_address101 < 0 || iec60870.link_address101 > 65535 ||
        (iec60870.data_bits101 != 7 && iec60870.data_bits101 != 8) ||
        (iec60870.stop_bits101 != 1 && iec60870.stop_bits101 != 2) ||
        (iec60870.parity101 != 'N' && iec60870.parity101 != 'E' && iec60870.parity101 != 'O')) {
        fprintf(stderr, "Invalid IEC 101/104 port or serial settings\n");
        return 1;
    }
    if (mms_max_clients < 1 || mms_max_clients > 32 ||
        mms_brcb_bytes < 1024 || mms_brcb_bytes > 1048576 ||
        mms_urcb_bytes < 1024 || mms_urcb_bytes > 1048576 ||
        (mms_bind && !ipv4_bind_valid(mms_bind)) ||
        (iec60870.port104 && iec60870.port104 == tcp_port) ||
        (iec60870.port104 && iec60870.bind_address && !ipv4_bind_valid(iec60870.bind_address))) {
        fprintf(stderr, "Invalid MMS server settings\n"); return 1;
    }
    if ((iec60870.cot_len101 != 1 && iec60870.cot_len101 != 2) ||
        (iec60870.cot_len104 != 1 && iec60870.cot_len104 != 2) ||
        (iec60870.ca_len101 != 1 && iec60870.ca_len101 != 2) ||
        (iec60870.ca_len104 != 1 && iec60870.ca_len104 != 2) ||
        iec60870.ioa_len101 < 1 || iec60870.ioa_len101 > 3 ||
        iec60870.ioa_len104 < 1 || iec60870.ioa_len104 > 3 ||
        iec60870.link_address_len101 < 1 || iec60870.link_address_len101 > 2 ||
        iec60870.link_address101 >= (1 << (8 * iec60870.link_address_len101)) ||
        iec60870.oa101 > 255 || iec60870.oa104 > 255 ||
        (iec60870.cot_len101 == 1 && iec60870.oa101) ||
        (iec60870.cot_len104 == 1 && iec60870.oa104) ||
        iec60870.max_asdu101 < 10 || iec60870.max_asdu101 > 254 ||
        iec60870.max_asdu104 < 10 || iec60870.max_asdu104 > 249 ||
        iec60870.k104 < 1 || iec60870.k104 > 32767 ||
        iec60870.w104 < 1 || iec60870.w104 > iec60870.k104 ||
        iec60870.t0_104 < 1 || iec60870.t0_104 > 3600 ||
        iec60870.t1_104 < 1 || iec60870.t1_104 > 3600 ||
        iec60870.t2_104 < 1 || iec60870.t2_104 >= iec60870.t1_104 ||
        iec60870.t3_104 < 1 || iec60870.t3_104 > 3600 ||
        iec60870.max_connections104 < 1 ||
        iec60870.max_connections104 > 32 ||
        iec60870.ack_timeout_ms101 < 1 || iec60870.ack_timeout_ms101 > 60000 ||
        iec60870.repeat_timeout_ms101 < 1 || iec60870.repeat_timeout_ms101 > 60000 ||
        iec60870.link_state_timeout_ms101 < 1 || iec60870.link_state_timeout_ms101 > 60000 ||
        iec60870.class1_queue101 > 8192 || iec60870.class2_queue101 > 8192 ||
        iec60870.high_queue104 > 8192 || iec60870.low_queue104 > 8192 ||
        iec60870.redundancy_mode104 > 1 ||
        iec60870.command_timeout_ms < 1 || iec60870.command_timeout_ms > 3600000 ||
        iec60870.scan_interval_ms < 1 || iec60870.scan_interval_ms > 60000) {
        fprintf(stderr, "Invalid IEC 101/104 address profile or timing settings\n"); return 1;
    }
    if (iec60870.serial101 && serial_path) {
        struct stat left, right;
        if (!strcmp(iec60870.serial101, serial_path) ||
            (stat(iec60870.serial101, &left) == 0 && stat(serial_path, &right) == 0 &&
             left.st_rdev == right.st_rdev && left.st_dev == right.st_dev && left.st_ino == right.st_ino)) {
            fprintf(stderr, "IEC 101 and the fieldbus cannot share the same serial port\n");
            return 1;
        }
    }
    if (modbus_tcp_host && (!*modbus_tcp_host || fb != FIELD_BUS_MODBUS || serial_path)) {
        fprintf(stderr, "--modbus-tcp needs Modbus mode and cannot share --serial\n");
        return 1;
    }
    if (modbus_tcp_port != 502 && !modbus_tcp_host) {
        fprintf(stderr, "--modbus-port requires --modbus-tcp\n");
        return 1;
    }
    if (!serial_baud_supported(modbus_baud) || !serial_baud_supported(spa_baud) ||
        !serial_baud_supported(iec60870.baud101) ||
        (modbus_data_bits != 7 && modbus_data_bits != 8) ||
        (modbus_stop_bits != 1 && modbus_stop_bits != 2) ||
        (modbus_parity != 'N' && modbus_parity != 'E' && modbus_parity != 'O') ||
        modbus_poll_ms < 10 || modbus_poll_ms > 60000 ||
        modbus_timeout_ms < 10 || modbus_timeout_ms > 60000 ||
        modbus_reconnect_ms < 10 || modbus_reconnect_ms > 60000 ||
        modbus_interframe_us < 100 || modbus_interframe_us > 1000000 ||
        modbus_pulse_ms < 10 || modbus_pulse_ms > 3600000 ||
        modbus_max_failures < 1 || modbus_max_failures > 10000 ||
        modbus_log_frames > 2 ||
        spa_poll_ms < 10 || spa_poll_ms > 60000 ||
        spa_timeout_ms < 10 || spa_timeout_ms > 60000 ||
        spa_interframe_us < 100 || spa_interframe_us > 1000000 ||
        spa_pulse_ms < 10 || spa_pulse_ms > 3600000 ||
        spa_max_failures < 1 || spa_max_failures > 10000 ||
        spa_log_frames > 2) {
        fprintf(stderr, "Invalid Modbus or SPA transport settings\n"); return 1;
    }

    if (fb == FIELD_BUS_MODBUS && map_spa_path) {
        fprintf(stderr, "Modbus fieldbus selected; use --map for the Modbus CSV, not --map-spa.\n");
        return 1;
    }

    if (fb == FIELD_BUS_SPA && map_path) {
        fprintf(stderr, "SPA fieldbus selected; use --map-spa for the SPA CSV, not --map.\n");
        return 1;
    }

    if (fb == FIELD_BUS_SPA && !map_spa_path && !iec60870.point_map) {
        fprintf(stderr, "SPA fieldbus requires --map-spa <file> or --point-map <file>\n");
        return 1;
    }

    if (ied_name)
        icd_set_active_ied(ied_name, ap_name);

    fprintf(stderr, "dyn-io: loading SCL %s\n", cid_path);
    fflush(stderr);

    if (!icd_load(cid_path)) {
        fprintf(stderr, "❌ Failed to load CID/ICD file: %s\n", cid_path);
        return 3;
    }

    fprintf(stderr, "dyn-io: SCL parsed, building model\n");
    fflush(stderr);

    ServerCtx ctx = {0};
    ctx.mms_max_clients = mms_max_clients;
    ctx.mms_brcb_buffer_bytes = mms_brcb_bytes;
    ctx.mms_urcb_buffer_bytes = mms_urcb_bytes;
    if (mms_bind) snprintf(ctx.mms_bind, sizeof(ctx.mms_bind), "%s", mms_bind);
    ctx.fieldbus = fb;
    ctx.goose_auto_enable = true;
    ctx.goose_model_enable = goose_model_enable;
    if (getenv("DYN_IO_NO_GOOSE_MODEL"))
        ctx.goose_model_enable = false;
    if (goose_iface_opt)
        snprintf(ctx.goose_iface, sizeof(ctx.goose_iface), "%s", goose_iface_opt);
    if (goose_wait_mms)
        ctx.goose_auto_enable = false;

    if (build_model_from_icd(&ctx) != 0) {
        fprintf(stderr, "❌ Failed to build model from ICD\n");
        return 4;
    }

    if (iec60870.point_map && (serial_path || modbus_tcp_host)) {
        char errbuf[160] = {0};
        if (!iec60870_load_fieldbus_map(iec60870.point_map, &ctx.mapping,
                                         fb == FIELD_BUS_SPA ? MAP_BACKEND_SPA : MAP_BACKEND_MODBUS,
                                         errbuf, sizeof(errbuf))) {
            fprintf(stderr, "Failed to load point map: %s\n", errbuf);
            return 5;
        }
        for (size_t i = 0; i < ctx.mapping.count; ++i) {
            if ((fb == FIELD_BUS_MODBUS && ctx.mapping.rows[i].backend != MAP_BACKEND_MODBUS) ||
                (fb == FIELD_BUS_SPA && ctx.mapping.rows[i].backend != MAP_BACKEND_SPA)) {
                fprintf(stderr, "Point map fieldbus source conflicts with --fieldbus\n");
                free_mapping(&ctx.mapping);
                return 5;
            }
        }
        ctx.mapping_loaded = ctx.mapping.count > 0;
        if ((serial_path || modbus_tcp_host) && !ctx.mapping_loaded) {
            fprintf(stderr, "Point map has no enabled %s bindings. Add verified source addresses and enabled=1 rows before applying this source\n",
                    fb == FIELD_BUS_SPA ? "SPA" : "Modbus");
            free_mapping(&ctx.mapping);
            return 5;
        }
    }
    else if (fb == FIELD_BUS_MODBUS && map_path) {
        char errbuf[128] = {0};
        if (!load_mapping_csv(map_path, &ctx.mapping, errbuf, sizeof(errbuf))) {
            fprintf(stderr, "❌ Failed to load mapping CSV '%s': %s\n", map_path,
                    errbuf[0] ? errbuf : "unknown error");
            free_mapping(&ctx.mapping);
            return 5;
        }
        ctx.mapping_loaded = true;
        snprintf(ctx.mapping_source, sizeof(ctx.mapping_source), "%s", map_path);
        printf("Loaded Modbus mapping CSV '%s' with %zu entries\n", map_path, ctx.mapping.count);
    }
    else if (fb == FIELD_BUS_SPA && map_spa_path) {
        char errbuf[128] = {0};
        if (!load_spa_mapping_csv(map_spa_path, &ctx.mapping, errbuf, sizeof(errbuf))) {
            fprintf(stderr, "❌ Failed to load SPA mapping CSV '%s': %s\n", map_spa_path,
                    errbuf[0] ? errbuf : "unknown error");
            free_mapping(&ctx.mapping);
            return 5;
        }
        ctx.mapping_loaded = true;
        snprintf(ctx.mapping_source, sizeof(ctx.mapping_source), "%s", map_spa_path);
        printf("Loaded SPA mapping CSV '%s' with %zu entries\n", map_spa_path, ctx.mapping.count);
    }

    if (ctx.mapping_loaded) {
        int resolved = resolve_mapping_bindings(&ctx);
        if (resolved < 0) {
            fprintf(stderr, "❌ Failed to resolve mapping entries against model\n");
            free_mapping(&ctx.mapping);
            return 6;
        }
    }

    ctx.modbus_cfg.baudrate = modbus_baud;
    ctx.modbus_cfg.data_bits = modbus_data_bits;
    ctx.modbus_cfg.stop_bits = modbus_stop_bits;
    ctx.modbus_cfg.parity = modbus_parity;
    ctx.modbus_cfg.poll_ms = modbus_poll_ms;
    ctx.modbus_cfg.timeout_ms = modbus_timeout_ms;
    ctx.modbus_cfg.reconnect_ms = modbus_reconnect_ms;
    ctx.modbus_cfg.interframe_us = modbus_interframe_us;
    ctx.modbus_cfg.pulse_ms = modbus_pulse_ms;
    ctx.modbus_cfg.max_failures = modbus_max_failures;
    ctx.modbus_cfg.log_frames = modbus_log_frames;
    if (modbus_tcp_host) {
        if (strlen(modbus_tcp_host) >= sizeof(ctx.modbus_cfg.tcp_host)) {
            fprintf(stderr, "Modbus TCP host is too long\n");
            return 1;
        }
        snprintf(ctx.modbus_cfg.tcp_host, sizeof(ctx.modbus_cfg.tcp_host), "%s", modbus_tcp_host);
        ctx.modbus_cfg.tcp_port = modbus_tcp_port;
        ctx.modbus_cfg.tcp_enabled = true;
        ctx.modbus_cfg.enabled = true;
    }

    ctx.spa_cfg.baudrate = spa_baud;
    ctx.spa_cfg.data_bits = spa_data_bits;
    ctx.spa_cfg.stop_bits = spa_stop_bits;
    ctx.spa_cfg.parity = spa_parity;
    ctx.spa_cfg.poll_ms = spa_poll_ms;
    ctx.spa_cfg.timeout_ms = spa_timeout_ms;
    ctx.spa_cfg.interframe_us = spa_interframe_us;
    ctx.spa_cfg.pulse_ms = spa_pulse_ms;
    ctx.spa_cfg.max_failures = spa_max_failures;
    ctx.spa_cfg.log_frames = spa_log_frames;

    if (serial_path) {
        if (fb == FIELD_BUS_MODBUS) {
            snprintf(ctx.modbus_cfg.serial_path, sizeof(ctx.modbus_cfg.serial_path), "%s", serial_path);
            ctx.modbus_cfg.enabled = true;
        }
        else {
            snprintf(ctx.spa_cfg.serial_path, sizeof(ctx.spa_cfg.serial_path), "%s", serial_path);
            ctx.spa_cfg.enabled = true;
        }
    }

    if (validate_only) {
        ctx.server = IedServer_create(ctx.model);
        if (!ctx.server) {
            fprintf(stderr, "Validation: failed to create IEC 61850 model server\n");
            return 6;
        }
        Iec60870Bridge* check = NULL;
        if (iec60870.port104 || iec60870.serial101) {
            check = iec60870_bridge_create(&ctx, &iec60870);
            if (!check) {
                IedServer_destroy(ctx.server);
                return 6;
            }
            iec60870_bridge_destroy(check);
        }
        IedServer_destroy(ctx.server);
        fprintf(stderr, "Validation OK: CID and configured maps resolved\n");
        return 0;
    }


    // dump_model(ctx.model); // uncomment for debugging if you need to inspect the model tree

    int rc = start_server(&ctx, tcp_port, &iec60870);

    if (ctx.mapping_loaded)
        free_mapping(&ctx.mapping);
    if (ctx.map_bindings) {
        free(ctx.map_bindings);
        ctx.map_bindings = NULL;
        ctx.map_binding_count = 0;
    }
    return rc;
}
