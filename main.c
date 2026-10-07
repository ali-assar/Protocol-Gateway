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

#include "icd_parser.h"
#include "model_iec.h"
#include "mapping.h"
#include "iec60870_bridge.h"

#define DEFAULT_PORT 102

static void print_usage(const char* prog)
{
    fprintf(stderr,
            "Usage: %s <model.cid> [tcp_port] [options]\n"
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
            "  --serial TTY         RS-485 serial device (used by the selected fieldbus)\n"
            "  Modbus serial defaults: 115200 8N1\n"
            "  SPA serial defaults:    9600 7E1 (override with --spa-baud / --spa-parity / ...)\n"
            "  --spa-baud N\n"
            "  --spa-parity E|N|O\n"
            "  --spa-data-bits 7|8\n"
            "  --spa-stop-bits 1|2\n"
            "  GOOSE (IEC 61850-8-1):\n"
            "  --goose-iface IFACE    Ethernet NIC for GOOSE frames (e.g. eth0); requires root/CAP_NET_RAW\n"
            "  --goose-wait-mms       Do not enable GoEna at startup; MMS client enables GoCBs\n"
            "  --no-goose-model       Skip GSEControlBlock creation (workaround for large Siemens CIDs)\n",
            prog);
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const char* cid_path = argv[1];

    int tcp_port = DEFAULT_PORT;
    int argi = 2;
    if (argi < argc && argv[argi][0] != '-') {
        tcp_port = atoi(argv[argi]);
        argi++;
    }

    const char* ied_name = NULL;
    const char* ap_name = NULL;
    const char* map_path = NULL;
    const char* map_spa_path = NULL;
    const char* serial_path = NULL;
    const char* fieldbus_opt = "modbus";
    int spa_baud = 9600;
    int spa_data_bits = 7;
    int spa_stop_bits = 1;
    char spa_parity = 'E';
    const char* goose_iface_opt = NULL;
    int goose_wait_mms = 0;
    int goose_model_enable = 1;
    Iec60870Options iec60870 = {
        .baud101 = 9600, .data_bits101 = 8, .stop_bits101 = 1,
        .parity101 = 'E', .link_address101 = 1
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
        else if (strcmp(argv[argi], "--fieldbus") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --fieldbus\n");
                return 1;
            }
            fieldbus_opt = argv[argi + 1];
            argi += 2;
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
            print_usage(argv[0]);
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
    if (iec60870.serial101 && serial_path) {
        struct stat left, right;
        if (!strcmp(iec60870.serial101, serial_path) ||
            (stat(iec60870.serial101, &left) == 0 && stat(serial_path, &right) == 0 &&
             left.st_rdev == right.st_rdev && left.st_dev == right.st_dev && left.st_ino == right.st_ino)) {
            fprintf(stderr, "IEC 101 and the fieldbus cannot share the same serial port\n");
            return 1;
        }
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

    if (iec60870.point_map) {
        char errbuf[160] = {0};
        if (!iec60870_load_fieldbus_map(iec60870.point_map, &ctx.mapping, errbuf, sizeof(errbuf))) {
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

    ctx.modbus_cfg.baudrate = 115200;
    ctx.modbus_cfg.data_bits = 8;
    ctx.modbus_cfg.stop_bits = 1;
    ctx.modbus_cfg.parity = 'N';

    ctx.spa_cfg.baudrate = spa_baud;
    ctx.spa_cfg.data_bits = spa_data_bits;
    ctx.spa_cfg.stop_bits = spa_stop_bits;
    ctx.spa_cfg.parity = spa_parity;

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
