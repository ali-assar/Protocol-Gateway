#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct MmsSite MmsSite;

enum { MMS_OUTPUT_101 = 1, MMS_OUTPUT_104 = 2 };
typedef enum { MMS_POINT_BOOL, MMS_POINT_DOUBLE, MMS_POINT_INTEGER, MMS_POINT_NUMBER, MMS_POINT_BITS } MmsPointType;

typedef struct {
    double value;
    uint64_t time_ms;
    uint8_t quality;
    bool available;
} MmsSample;

typedef struct {
    int64_t id;
    int point;
    MmsSample sample;
} MmsEvent;

int mms_site_inventory(const char* config);
MmsSite* mms_site_create(const char* config, const char* mapping);
int mms_site_add(MmsSite* site, const char* alias, const char* fc, const char* value,
                 const char* quality, const char* timestamp, MmsPointType type, unsigned outputs);
bool mms_site_configure_control(MmsSite* site, int point, const char* reference);
bool mms_site_control_ready(MmsSite* site, int point);
uint64_t mms_site_command(MmsSite* site, int point, int target, unsigned timeout_ms);
/* Zero means pending; +1 confirmed by readback; -1 rejected, canceled or timed out. */
int mms_site_command_result(MmsSite* site, int point, uint64_t ticket);
void mms_site_cancel_command(MmsSite* site, int point, uint64_t ticket);
bool mms_site_start(MmsSite* site);
bool mms_site_sample(MmsSite* site, int point, MmsSample* sample);
bool mms_site_next(MmsSite* site, unsigned output, MmsEvent* event);
bool mms_site_handoff(MmsSite* site, int64_t id, unsigned output);
void mms_site_tick(MmsSite* site);
void mms_site_destroy(MmsSite* site);
