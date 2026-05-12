#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

/* SPA ASCII framing (ABB-style), aligned with spa-gl Go reference */

void spa_checksum_xor_hex(const uint8_t* buf, size_t len, char hex_out[3]);

int spa_format_read(uint8_t slave_id,
                    const char* channel,
                    const char* category,
                    const char* data_number,
                    char* out,
                    size_t out_sz);

int spa_format_write(uint8_t slave_id,
                     const char* channel,
                     const char* category,
                     const char* command_type,
                     const char* value,
                     char* out,
                     size_t out_sz);

/*
 * Parse one CRLF-terminated SPA response line.
 * On positive ACK (<idA:...) copies ASCII payload field into value_out (first value segment).
 * Returns true if parsed successfully.
 */
bool spa_parse_ack_value(const char* line,
                         uint8_t expect_slave,
                         char* value_out,
                         size_t value_out_sz,
                         bool* is_negative_ack);
