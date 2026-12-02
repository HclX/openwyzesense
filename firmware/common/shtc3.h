// Sensirion SHTC3 temperature & humidity sensor frame decoding and CRC-8 (polynomial 0x31, init 0xFF).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SHTC3_I2C_ADDR 0x70u

// Sensirion CRC-8 (poly 0x31, init 0xFF): shtc3_crc8({0xBE, 0xEF}, 2) == 0x92.
uint8_t shtc3_crc8(const uint8_t *data, size_t len);

// Decodes a 6-byte RH-first SHTC3 response ([RH_hi, RH_lo, RH_crc, T_hi, T_lo, T_crc], from command 0x58E0 / 0x5C24).
// Verifies both CRC-8 bytes and writes temperature in 0.01 degC (centi_c) and humidity in 0..100 %.
bool shtc3_decode_rh_first(const uint8_t raw[6], int16_t *centi_c, uint8_t *humidity);
