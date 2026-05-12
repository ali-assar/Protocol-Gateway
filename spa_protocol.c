/*
 * SPA ASCII protocol helpers (ABB-style), aligned with spa-gl reference.
 */

#include "spa_protocol.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

void spa_checksum_xor_hex(const uint8_t* buf, size_t len, char hex_out[3])
{
    uint8_t acc = 0;
    if (hex_out)
        hex_out[0] = hex_out[1] = hex_out[2] = '\0';
    if (!buf || !hex_out)
        return;

    for (size_t i = 0; i < len && buf[i] != 0; i++) {
        if (buf[i] == '\r' || buf[i] == '\n' || buf[i] == '&')
            continue;
        acc ^= buf[i];
    }
    static const char* xd = "0123456789abcdef";
    hex_out[0] = xd[(acc >> 4) & 0xf];
    hex_out[1] = xd[acc & 0xf];
    hex_out[2] = '\0';
}

int spa_format_read(uint8_t slave_id,
                    const char* channel,
                    const char* category,
                    const char* data_number,
                    char* out,
                    size_t out_sz)
{
    if (!channel || !category || !data_number || !out || out_sz == 0)
        return -1;
    return snprintf(out, out_sz, ">%uR%s%s%s:XX\r\n", (unsigned)slave_id, channel, category, data_number);
}

int spa_format_write(uint8_t slave_id,
                     const char* channel,
                     const char* category,
                     const char* command_type,
                     const char* value,
                     char* out,
                     size_t out_sz)
{
    if (!channel || !category || !command_type || !value || !out || out_sz == 0)
        return -1;
    return snprintf(out, out_sz, ">%uW%s%s%s:%s:XX\r\n",
                    (unsigned)slave_id, channel, category, command_type, value);
}

static void strip_crlf(char* s)
{
    if (!s)
        return;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = '\0';
}

bool spa_parse_ack_value(const char* line,
                         uint8_t expect_slave,
                         char* value_out,
                         size_t value_out_sz,
                         bool* is_negative_ack)
{
    if (!line || !value_out || value_out_sz == 0 || !is_negative_ack)
        return false;

    *is_negative_ack = false;
    value_out[0] = '\0';

    char buf[512];
    snprintf(buf, sizeof(buf), "%s", line);
    strip_crlf(buf);

    if (buf[0] != '<')
        return false;

    char* p = buf + 1;
    char* endptr = NULL;
    long sid = strtol(p, &endptr, 10);
    if (endptr == p)
        return false;
    if ((uint8_t)sid != expect_slave)
        return false;

    if (*endptr == 'N') {
        *is_negative_ack = true;
        return true;
    }

    if (*endptr != 'A')
        return false;

    p = endptr + 1;
    if (*p != ':')
        return false;
    p++;

    char* colon2 = strchr(p, ':');
    if (!colon2) {
        /* value extends to end */
        snprintf(value_out, value_out_sz, "%s", p);
        return true;
    }

    size_t vlen = (size_t)(colon2 - p);
    if (vlen >= value_out_sz)
        vlen = value_out_sz - 1;
    memcpy(value_out, p, vlen);
    value_out[vlen] = '\0';
    return true;
}
