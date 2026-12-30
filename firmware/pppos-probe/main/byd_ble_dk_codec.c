#include "byd_ble_dk_codec.h"
#include "ble_vehicle.h"

#include <string.h>
#include "mbedtls/aes.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

const uint8_t byd_dk_wake_frame[7] = {0x5a, 0xa5, 0xd5, 0, 0, 0xf5, 0xfa};

uint8_t byd_dk_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;
    while (len--) {
        crc ^= *data++;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (uint8_t)((crc << 1) ^ ((crc & 0x80) ? 0x07 : 0));
        }
    }
    return crc;
}

static void double_block(uint8_t block[16])
{
    unsigned reduce = block[0] & 0x80;
    for (size_t i = 0; i < 15; ++i) block[i] = (block[i] << 1) | (block[i + 1] >> 7);
    block[15] = (block[15] << 1) ^ (reduce ? 0x87 : 0);
}

bool byd_dk_cmac(const uint8_t key[16], const uint8_t *data, size_t len, uint8_t mac[16])
{
    mbedtls_aes_context aes;
    uint8_t subkey[16] = {0}, chain[16] = {0}, block[16] = {0};
    mbedtls_aes_init(&aes);
    int rc = mbedtls_aes_setkey_enc(&aes, key, 128);
    if (!rc) rc = mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block, subkey);
    double_block(subkey);
    while (!rc && len > 16) {
        for (size_t i = 0; i < 16; ++i) block[i] = chain[i] ^ data[i];
        rc = mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block, chain);
        data += 16;
        len -= 16;
    }
    if (!rc) {
        memset(block, 0, sizeof(block));
        if (len) memcpy(block, data, len);
        if (len < 16) {
            block[len] = 0x80;
            double_block(subkey);
        }
        for (size_t i = 0; i < 16; ++i) block[i] ^= chain[i] ^ subkey[i];
        rc = mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, block, mac);
    }
    mbedtls_aes_free(&aes);
    mbedtls_platform_zeroize(subkey, sizeof(subkey));
    mbedtls_platform_zeroize(chain, sizeof(chain));
    mbedtls_platform_zeroize(block, sizeof(block));
    return rc == 0;
}

bool byd_dk_derive(byd_dk_session_t *session, const uint8_t *dk, size_t len)
{
    if (!len || len > BYD_DK_MAX_LEN) return false;
    uint8_t input[BYD_DK_MAX_LEN + 16], digest[32];
    memcpy(input, dk, len);
    memcpy(input + len, session->iv, sizeof(session->iv));
    int rc = mbedtls_sha256(input, len + sizeof(session->iv), digest, 0);
    if (!rc) {
        memcpy(session->aes_key, digest, 16);
        memcpy(session->cmac_key, digest + 16, 16);
    }
    mbedtls_platform_zeroize(input, sizeof(input));
    mbedtls_platform_zeroize(digest, sizeof(digest));
    return rc == 0;
}

void byd_dk_exchange_frame(const byd_dk_session_t *session, uint8_t slot, uint8_t frame[20])
{
    frame[0] = 0x5a;
    frame[1] = 0xa5;
    frame[2] = 0xd6;
    memcpy(frame + 3, session->iv + 8, 8);
    frame[11] = slot;
    memset(frame + 12, 0xff, 5);
    frame[17] = byd_dk_crc8(frame, 17);
    frame[18] = 0xf5;
    frame[19] = 0xfa;
}

bool byd_dk_parse_exchange(byd_dk_session_t *session, const uint8_t *p, size_t len,
                           uint8_t *key_state, uint8_t *crc_ok)
{
    if (len < 12 || p[0] != 0x2a || p[1] != 0xd6) return false;
    *key_state = p[2];
    *crc_ok = p[11];
    memcpy(session->iv, p + 3, 8);
    return true;
}

static bool seal(const byd_dk_session_t *session, uint8_t plain[16], uint8_t frame[20])
{
    uint8_t mac[16], iv[16];
    if (!byd_dk_cmac(session->cmac_key, plain, 12, mac)) {
        mbedtls_platform_zeroize(mac, sizeof(mac));
        return false;
    }
    memcpy(plain + 12, mac, 4);
    memcpy(iv, session->iv, sizeof(iv));
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int rc = mbedtls_aes_setkey_enc(&aes, session->aes_key, 128);
    if (!rc) rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, 16, iv, plain, frame + 2);
    mbedtls_aes_free(&aes);
    mbedtls_platform_zeroize(mac, sizeof(mac));
    mbedtls_platform_zeroize(iv, sizeof(iv));
    mbedtls_platform_zeroize(plain, 16);
    frame[0] = 0x5b;
    frame[1] = 0xb5;
    frame[18] = 0xf5;
    frame[19] = 0xfa;
    return rc == 0;
}

bool byd_dk_auth_frame(const byd_dk_session_t *session, uint8_t frame[20])
{
    uint8_t plain[16];
    memset(plain, 0xff, 12);
    plain[0] = 0xd8;
    return seal(session, plain, frame);
}

static bool make_status_request(const byd_dk_session_t *session, uint8_t type, uint8_t frame[20])
{
    uint8_t plain[16] = {0xd2, 1, 4, type, 0};
    memset(plain + 5, 0xff, 7);
    return seal(session, plain, frame);
}

bool byd_dk_subscribe_status(const byd_dk_session_t *session, uint8_t type, uint8_t frame[20])
{
    if (type != CAR_PRIMARY && type != CAR_AUX && type != CAR_LOCK) return false;
    return make_status_request(session, type, frame);
}

bool byd_dk_diag_status36(const byd_dk_session_t *session, uint8_t frame[20])
{
    return make_status_request(session, 0x36, frame);
}

bool byd_dk_control_frame(byd_dk_session_t *session, uint8_t cmd, uint8_t frame[20])
{
    uint8_t plain[16];
    uint16_t next = session->counter == UINT16_MAX ? 1 : session->counter + 1;
    memset(plain, 0xff, 12);
    plain[0] = 0xe5;
    plain[1] = cmd;
    plain[2] = next >> 8;
    plain[3] = next;
    if (cmd == 0x03) plain[4] = 0;
    if (!seal(session, plain, frame)) return false;
    session->counter = next;
    return true;
}

bool byd_dk_parse_auth(const uint8_t *p, size_t len, uint8_t *result)
{
    if (len < 3 || p[0] != 0x2b || p[1] != 0xd8) return false;
    *result = p[2];
    return true;
}

bool byd_dk_parse_ack(const uint8_t *p, size_t len, uint8_t cmd, uint8_t *result)
{
    if (len < 4 || p[0] != 0x24 || p[1] != 0xe5 || p[2] != cmd) return false;
    *result = p[3];
    return true;
}

void byd_dk_feed(byd_dk_reassembler_t *rx, const uint8_t *data, size_t len,
                 byd_dk_payload_fn callback, void *arg)
{
    while (len--) {
        rx->frame[rx->len++] = *data++;
        if (rx->len < sizeof(rx->frame)) continue;
        const uint8_t *f = rx->frame;
        bool header = (f[0] == 0xa5 && f[1] == 0x5a) || (f[0] == 0xb5 && f[1] == 0x5b);
        if (header && f[18] == 0xf5 && f[19] == 0xfa && byd_dk_crc8(f, 17) == f[17]) {
            callback(f + 2, arg); // Preserve byte 17 as the Python reference does.
            rx->len = 0;
        } else {
            memmove(rx->frame, rx->frame + 1, --rx->len);
        }
    }
}
