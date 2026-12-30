#include "byd_legacy_crypto.h"

#include <string.h>

#include "byd_legacy_frames.h"
#include "ble_vehicle.h"

// Legacy BLE Diffie-Hellman parameters matching the KA frame below:
//   g = 0x0773 (ka[5..6]), p = 0xFE27 (ka[9..10]), A = g^a mod p = 0xEC4A (ka[13..14]).
#define BYD_LEGACY_DH_GEN UINT16_C(0x0773)
#define BYD_LEGACY_DH_MOD UINT16_C(0xFE27)
#define BYD_LEGACY_DH_EXP UINT16_C(0xB0EC)
#define BYD_LEGACY_DH_PUB UINT16_C(0xEC4A)

const uint8_t byd_legacy_ka[20] = {
    0x5a, 0xa5, 0xd0, 0x3b, 0xfb, 0x07, 0x73, 0x32, 0xaf, 0xfe,
    0x27, 0x3c, 0x54, 0xec, 0x4a, 0xff, 0xff, 0xdb, 0xf5, 0xfa,
};

static uint32_t read_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_be32(uint8_t *p, uint32_t word)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(word >> (24 - i * 8));
}

static void write_le32(uint8_t *p, uint32_t word)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(word >> (i * 8));
}

static uint32_t crc32_be16(uint16_t value)
{
    uint8_t buf[2] = {(uint8_t)(value >> 8), (uint8_t)value};
    return byd_crc32(buf, sizeof(buf));
}

static uint16_t modpow_u16(uint16_t base, uint16_t exp, uint16_t mod)
{
    // (mod - 1)^2 = 65062^2 = 4,233,063,844 < UINT32_MAX, so 32-bit products cannot overflow.
    uint32_t result = 1;
    uint32_t factor = (uint32_t)base % mod;
    while (exp) {
        if (exp & 1u) result = (result * factor) % mod;
        factor = (factor * factor) % mod;
        exp >>= 1;
    }
    return (uint16_t)result;
}

void byd_legacy_derive_seed(uint16_t g2, uint8_t seed[16])
{
    uint16_t shared = modpow_u16(g2, BYD_LEGACY_DH_EXP, BYD_LEGACY_DH_MOD);
    write_le32(seed, crc32_be16(shared));
    write_le32(seed + 4, crc32_be16((uint16_t)(BYD_LEGACY_DH_GEN ^ BYD_LEGACY_DH_MOD)));
    write_le32(seed + 8, crc32_be16(BYD_LEGACY_DH_PUB));
    write_le32(seed + 12, crc32_be16(g2));
}

static void tea_encrypt(uint32_t *a, uint32_t *b, const uint32_t key[4])
{
    uint32_t sum = 0;
    for (unsigned i = 0; i < 4; ++i) {
        sum += UINT32_C(0x9e3779b9);
        *a += ((*b << 4) + key[0]) ^ (*b + sum) ^ ((*b >> 5) + key[1]);
        *b += ((*a << 4) + key[2]) ^ (*a + sum) ^ ((*a >> 5) + key[3]);
    }
}

void byd_transform16(const uint8_t in[16], const uint8_t seed[16], uint8_t out[16])
{
    uint32_t key[4];
    for (unsigned i = 0; i < 4; ++i) key[i] = read_le32(seed + i * 4);
    uint32_t a = ~read_be32(in), b = ~read_be32(in + 4);
    tea_encrypt(&a, &b, key);
    uint32_t c = a ^ read_be32(in + 8), d = b ^ read_be32(in + 12);
    tea_encrypt(&c, &d, key);
    write_be32(out, a);
    write_be32(out + 4, b);
    write_be32(out + 8, c);
    write_be32(out + 12, d);
}

static void seal_frame(uint8_t out[20], const uint8_t seed[16])
{
    out[0] = 0x5b;
    out[1] = 0xb5;
    out[17] = byd_crc8(out, 17);
    out[18] = 0xf5;
    out[19] = 0xfa;
    byd_transform16(out + 2, seed, out + 2);
}

void byd_build_uid_frame(const uint8_t uid11[11], const uint8_t seed[16], uint8_t out[20])
{
    out[2] = 0xe1;
    memcpy(out + 3, uid11, 11);
    memset(out + 14, 0xff, 3);
    seal_frame(out, seed);
}

void byd_build_pwd_frame(const uint8_t pwd14[14], const uint8_t seed[16], uint8_t out[20])
{
    out[2] = 0xe2;
    memcpy(out + 3, pwd14, 14);
    seal_frame(out, seed);
}

static bool make_status_request(const uint8_t seed[16], uint8_t type, uint8_t out[20])
{
    out[2] = 0xd2;
    out[3] = 1;
    out[4] = 4;
    out[5] = type;
    out[6] = 0;
    memset(out + 7, 0xff, 10);
    seal_frame(out, seed);
    return true;
}

bool byd_legacy_subscribe_status(const uint8_t seed[16], uint8_t type, uint8_t out[20])
{
    if (type != CAR_PRIMARY && type != CAR_AUX && type != CAR_LOCK) return false;
    return make_status_request(seed, type, out);
}

bool byd_legacy_diag_status36(const uint8_t seed[16], uint8_t out[20])
{
    return make_status_request(seed, 0x36, out);
}

void byd_build_ctrl_frame(uint8_t cmd, uint16_t counter, const uint8_t uid11[11],
                          const uint8_t pwd14[14], const uint8_t seed[16], uint8_t out[20])
{
    out[2] = 0xe5;
    out[3] = cmd;
    out[4] = (uint8_t)(counter >> 8);
    out[5] = (uint8_t)counter;
    out[6] = cmd == 0x03 ? 0 : 0xff;
    memset(out + 7, 0xff, 6);
    uint8_t credentials[25];
    memcpy(credentials, uid11, 11);
    memcpy(credentials + 11, pwd14, 14);
    write_be32(out + 13, byd_crc32(credentials, sizeof(credentials)));
    memset(credentials, 0, sizeof(credentials));
    seal_frame(out, seed);
}

bool byd_legacy_selftest(void)
{
    static const uint8_t text[] = "123456789";
    static const struct {
        uint16_t g2;
        uint8_t seed[16];
    } vectors[] = {
        {0x0000, {0xff, 0x12, 0xd9, 0x41, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0xff, 0x12, 0xd9, 0x41}},
        {0x0001, {0x69, 0x22, 0xde, 0x36, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0x69, 0x22, 0xde, 0x36}},
        {0x0002, {0x38, 0x3a, 0x09, 0x6d, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0xd3, 0x73, 0xd7, 0xaf}},
        {0x8001, {0x50, 0x3e, 0xd0, 0xd4, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0x22, 0xba, 0x5d, 0x0d}},
        {0xfe27, {0xff, 0x12, 0xd9, 0x41, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0xa7, 0x6b, 0xec, 0x6e}},
        {0xffff, {0x45, 0xc7, 0xb4, 0x9b, 0xe6, 0xdd, 0xa1, 0xe8, 0x91, 0x06, 0x1b, 0x25, 0x00, 0x00, 0xff, 0xff}},
    };
    uint8_t seed[16], input[16], result[16], frame[20];
    if (byd_crc8(text, sizeof(text) - 1) != 0xf4 ||
            byd_crc32(text, sizeof(text) - 1) != UINT32_C(0xcbf43926) ||
            byd_crc8(byd_legacy_ka, 17) != byd_legacy_ka[17] ||
            modpow_u16(BYD_LEGACY_DH_GEN, BYD_LEGACY_DH_EXP, BYD_LEGACY_DH_MOD) != BYD_LEGACY_DH_PUB) {
        return false;
    }
    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); ++i) {
        byd_legacy_derive_seed(vectors[i].g2, seed);
        if (memcmp(seed, vectors[i].seed, sizeof(seed)) != 0) return false;
    }
    for (uint8_t i = 0; i < 16; ++i) input[i] = i + 1;
    byd_transform16(input, input, result);
    static const uint8_t expected_tx[16] = {
        0x8a, 0x4a, 0xc4, 0xd1, 0x46, 0x4d, 0x19, 0x9d,
        0x48, 0x09, 0x95, 0x2e, 0x3b, 0x81, 0xb6, 0xb7,
    };
    if (memcmp(result, expected_tx, sizeof(result)) != 0) return false;
    static const uint8_t uid_zero[] = "00000000000";
    static const uint8_t expected_uid[20] = {
        0x5b, 0xb5, 0xdd, 0x0b, 0xef, 0x08, 0x5d, 0x2c, 0xf5, 0x68,
        0xe8, 0x54, 0xef, 0x6b, 0xdb, 0xeb, 0x99, 0xba, 0xf5, 0xfa,
    };
    byd_legacy_derive_seed(0x8001, seed);
    byd_build_uid_frame(uid_zero, seed, frame);
    return memcmp(frame, expected_uid, sizeof(frame)) == 0;
}
