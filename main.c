/*
 * File: main.c
 * Author: Kiarash Mebadi <kiyarash.mebadi@gmail.com>
 * Company: Azarakhsh Maham Shargh
 * Description: Entry point that loads the ICD file, builds the model, and starts the MMS server.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "icd_parser.h"
#include "model_iec.h"
#include "mapping.h"

#define DEFAULT_PORT 102

int main(int argc, char** argv)
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <model.cid> [tcp_port] [--ied NAME] [--ap ACCESSPOINT] [--map CSV] [--serial TTY]\n", argv[0]);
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
    const char* serial_path = NULL;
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
        else if (strcmp(argv[argi], "--serial") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "Missing value for --serial\n");
                return 1;
            }
            serial_path = argv[argi + 1];
            argi += 2;
        }
        else {
            fprintf(stderr, "Unknown argument: %s\n", argv[argi]);
            return 1;
        }
    }

    if (ied_name)
        icd_set_active_ied(ied_name, ap_name);

    if (!icd_load(cid_path)) {
        fprintf(stderr, "❌ Failed to load CID/ICD file: %s\n", cid_path);
        return 3;
    }

    ServerCtx ctx = {0};
    if (build_model_from_icd(&ctx) != 0) {
        fprintf(stderr, "❌ Failed to build model from ICD\n");
        return 4;
    }

    if (map_path) {
        char errbuf[128] = {0};
        if (!load_mapping_csv(map_path, &ctx.mapping, errbuf, sizeof(errbuf))) {
            fprintf(stderr, "❌ Failed to load mapping CSV '%s': %s\n", map_path, errbuf[0] ? errbuf : "unknown error");
            free_mapping(&ctx.mapping);
            return 5;
        }
        ctx.mapping_loaded = true;
        snprintf(ctx.mapping_source, sizeof(ctx.mapping_source), "%s", map_path);
        printf("Loaded mapping CSV '%s' with %zu entries\n", map_path, ctx.mapping.count);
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
    if (serial_path) {
        snprintf(ctx.modbus_cfg.serial_path, sizeof(ctx.modbus_cfg.serial_path), "%s", serial_path);
        ctx.modbus_cfg.enabled = true;
    }


    // dump_model(ctx.model); // uncomment for debugging if you need to inspect the model tree

    int rc = start_server(&ctx, tcp_port);

    if (ctx.mapping_loaded)
        free_mapping(&ctx.mapping);
    if (ctx.map_bindings) {
        free(ctx.map_bindings);
        ctx.map_bindings = NULL;
        ctx.map_binding_count = 0;
    }
    return rc;
}
