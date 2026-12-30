#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BYD_DK_MAX_LEN 32
#define BYD_DK_FRAME_LEN 20
#define BYD_DK_PAYLOAD_LEN 16

typedef struct {
    uint8_t iv[16]; // Vehicle nonce followed by application nonce
    uint8_t aes_key[16], cmac_key[16];
    uint16_t counter;
} byd_dk_session_t;

typedef struct {
    size_t len;
    uint8_t frame[BYD_DK_FRAME_LEN];
} byd_dk_reassembler_t;

typedef void (*byd_dk_payload_fn)(const uint8_t payload[BYD_DK_PAYLOAD_LEN], void *arg);

extern const uint8_t byd_dk_wake_frame[7];
uint8_t byd_dk_crc8(const uint8_t *data, size_t len);
bool byd_dk_cmac(const uint8_t key[16], const uint8_t *data, size_t len, uint8_t mac[16]);
bool byd_dk_derive(byd_dk_session_t *session, const uint8_t *dk, size_t len);
void byd_dk_exchange_frame(const byd_dk_session_t *session, uint8_t slot, uint8_t frame[20]);
bool byd_dk_parse_exchange(byd_dk_session_t *session, const uint8_t *payload, size_t len,
                           uint8_t *key_state, uint8_t *crc_ok);
bool byd_dk_auth_frame(const byd_dk_session_t *session, uint8_t frame[20]);
bool byd_dk_subscribe_status(const byd_dk_session_t *session, uint8_t type, uint8_t frame[20]);
bool byd_dk_diag_status36(const byd_dk_session_t *session, uint8_t frame[20]);
bool byd_dk_control_frame(byd_dk_session_t *session, uint8_t cmd, uint8_t frame[20]);
bool byd_dk_parse_auth(const uint8_t *payload, size_t len, uint8_t *result);
bool byd_dk_parse_ack(const uint8_t *payload, size_t len, uint8_t cmd, uint8_t *result);
void byd_dk_feed(byd_dk_reassembler_t *rx, const uint8_t *data, size_t len,
                 byd_dk_payload_fn callback, void *arg);
