#include "shtc3.h"

uint8_t shtc3_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0xFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x31u) : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

bool shtc3_decode_rh_first(const uint8_t raw[6], int16_t *centi_c, uint8_t *humidity)
{
    if (shtc3_crc8(raw, 2) != raw[2] || shtc3_crc8(raw + 3, 2) != raw[5]) {
        return false;
    }
    uint32_t raw_rh = ((uint32_t)raw[0] << 8) | raw[1];
    uint32_t raw_t = ((uint32_t)raw[3] << 8) | raw[4];
    uint32_t rh = (raw_rh * 100u + 32768u) >> 16;
    if (rh > 100u) {
        rh = 100u;
    }
    int32_t tc = (int32_t)((raw_t * 17500u + 32768u) >> 16) - 4500;
    *centi_c = (int16_t)tc;
    *humidity = (uint8_t)rh;
    return true;
}
