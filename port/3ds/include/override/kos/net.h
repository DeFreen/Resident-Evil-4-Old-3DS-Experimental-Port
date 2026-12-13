/* 3DS: no Dreamcast network stack; only the checksum helpers the game uses. */
#ifndef RE4DC_3DS_KOS_NET_H
#define RE4DC_3DS_KOS_NET_H
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
uint32_t net_crc32le(const uint8_t *data, int size);
uint32_t net_crc32be(const uint8_t *data, int size);
uint16_t net_crc16ccitt(const uint8_t *data, int size, uint16_t start);
#ifdef __cplusplus
}
#endif
#endif
