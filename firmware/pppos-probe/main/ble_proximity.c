#include "ble_proximity.h"

#include <ctype.h>
#include <string.h>

#include "mbedtls/aes.h"

void ble_automation_config_defaults(ble_automation_config_t *config)
{
    memset(config, 0, sizeof(*config));
    config->power_off_cmd = 0x08;
    config->close_window_cmd = 0x0c;
    config->lock_step_ms = BLE_LOCK_STEP_DEFAULT_MS;
    config->near = BLE_DEFAULT_NEAR;
    config->far = BLE_DEFAULT_FAR;
    config->cooldown_seconds = BLE_DEFAULT_COOLDOWN_SEC;
    config->signal_timeout_seconds = BLE_DEFAULT_SIGNAL_TIMEOUT_SEC;
    config->near_samples = BLE_DEFAULT_NEAR_SAMPLES;
}

bool ble_automation_enabled(const ble_automation_config_t *config)
{
    return config->auto_unlock || config->auto_lock;
}

bool ble_normalize_address(const char *input, char output[BLE_ADDR_STR_LEN + 1])
{
    if (!input) return false;
    if (input[0] == '\0') {
        output[0] = '\0';
        return true;
    }
    if (strlen(input) != BLE_ADDR_STR_LEN) return false;
    char normalized[BLE_ADDR_STR_LEN + 1];
    for (size_t i = 0; i < BLE_ADDR_STR_LEN; ++i) {
        unsigned char c = (unsigned char)input[i];
        if ((i % 3) == 2) {
            if (c != ':') return false;
            normalized[i] = ':';
        } else {
            if (!isxdigit(c)) return false;
            normalized[i] = (char)toupper(c);
        }
    }
    normalized[BLE_ADDR_STR_LEN] = '\0';
    memcpy(output, normalized, sizeof(normalized));
    return true;
}

void ble_sanitize_name(const char *input, char output[BLE_NAME_MAX_LEN + 1], bool fallback_unnamed)
{
    size_t out = 0;
    if (input) {
        const unsigned char *p = (const unsigned char *)input;
        while (*p && (*p == ' ' || *p == '\t' || *p < 32 || *p == 127)) {
            p++;
        }
        while (*p && out < BLE_NAME_MAX_LEN) {
            if (*p >= 32 && *p != 127) {
                output[out++] = (char)*p;
            }
            p++;
        }
        while (out > 0 && (output[out - 1] == ' ' || output[out - 1] == '\t')) {
            out--;
        }
        // Only drop a trailing multi-byte UTF-8 sequence if it was truncated mid-character.
        if (out > 0) {
            size_t i = out - 1;
            size_t cont = 0;
            while (i > 0 && (((unsigned char)output[i] & 0xC0) == 0x80)) {
                i--;
                cont++;
            }
            unsigned char lead = (unsigned char)output[i];
            size_t expected = 0;
            if ((lead & 0xE0) == 0xC0) expected = 1;
            else if ((lead & 0xF0) == 0xE0) expected = 2;
            else if ((lead & 0xF8) == 0xF0) expected = 3;
            else if ((lead & 0xC0) == 0x80) {
                out = i;
                expected = 0;
            }
            if (expected > 0 && cont < expected) {
                out = i;
            }
        }
    }
    output[out] = '\0';
    if (out == 0 && fallback_unnamed) {
        static const char unnamed[] = "\xe6\x9c\xaa\xe5\x91\xbd\xe5\x90\x8d\xe8\xae\xbe\xe5\xa4\x87";
        memcpy(output, unnamed, sizeof(unnamed));
    }
}

int ble_device_find(const ble_devices_t *list, const char *mac, const uint8_t *irk)
{
    for (int i = 0; i < list->count; ++i) {
        const ble_binding_t *d = &list->slots[i];
        if (!strcmp(mac, d->mac) || (irk && d->has_irk && !memcmp(irk, d->irk, BLE_IRK_LEN))) return i;
    }
    return -1;
}

int ble_device_put(ble_devices_t *list, const char *mac, const char *name, const uint8_t *irk)
{
    int i = ble_device_find(list, mac, irk);
    if (i < 0) {
        if (list->count >= BLE_MAX_BOUND_DEVICES) return -1;
        i = list->count++;
    }
    ble_binding_t *d = &list->slots[i];
    memcpy(d->mac, mac, sizeof(d->mac));
    if (name || !d->name[0]) ble_sanitize_name(name ? name : "已配对手机", d->name, true);
    if (irk) {
        memcpy(d->irk, irk, BLE_IRK_LEN);
        d->has_irk = 1;
    }
    return i;
}

bool ble_validate_thresholds(int near, int far, int cooldown_seconds,
                             int signal_timeout_seconds, int near_samples)
{
    return near >= -100 && near <= -20 && far >= -110 && far < near &&
           cooldown_seconds >= 5 && cooldown_seconds <= 3600 &&
           signal_timeout_seconds >= BLE_SIGNAL_TIMEOUT_MIN_SEC &&
           signal_timeout_seconds <= BLE_SIGNAL_TIMEOUT_MAX_SEC &&
           near_samples >= BLE_NEAR_SAMPLES_MIN && near_samples <= BLE_NEAR_SAMPLES_MAX;
}

bool ble_config_bind_paired(ble_automation_config_t *config, const char *address,
                            const char *name, const uint8_t irk_le[BLE_IRK_LEN], bool has_irk)
{
    char normalized[BLE_ADDR_STR_LEN + 1];
    if (!ble_normalize_address(address, normalized)) return false;
    bool changed = strcmp(config->address, normalized) != 0;
    memcpy(config->address, normalized, sizeof(normalized));
    if (normalized[0] == '\0') {
        config->name[0] = '\0';
        config->has_irk = false;
        memset(config->irk, 0, sizeof(config->irk));
    } else {
        ble_sanitize_name(name, config->name, true);
        if (has_irk && irk_le) {
            memcpy(config->irk, irk_le, BLE_IRK_LEN);
            config->has_irk = true;
        } else {
            config->has_irk = false;
            memset(config->irk, 0, sizeof(config->irk));
        }
    }
    // Mirror Android SettingsStore.bind: changing or clearing the bound device
    // disables automatic unlock/lock until explicitly re-enabled.
    if (changed || normalized[0] == '\0') {
        config->auto_unlock = false;
        config->auto_unlock_ac = false;
        config->auto_lock = false;
    }
    return true;
}

bool ble_config_bind(ble_automation_config_t *config, const char *address, const char *name)
{
    return ble_config_bind_paired(config, address, name, NULL, false);
}

bool ble_config_update(ble_automation_config_t *config, bool auto_unlock, bool auto_lock,
                       bool dry_run, int near, int far, int cooldown_seconds,
                       int signal_timeout_seconds, int near_samples)
{
    if (!ble_validate_thresholds(near, far, cooldown_seconds, signal_timeout_seconds, near_samples)) return false;
    if ((auto_unlock || auto_lock) && config->address[0] == '\0') return false;
    config->auto_unlock = auto_unlock;
    config->auto_lock = auto_lock;
    config->dry_run = dry_run;
    config->near = near;
    config->far = far;
    config->cooldown_seconds = cooldown_seconds;
    config->signal_timeout_seconds = signal_timeout_seconds;
    config->near_samples = near_samples;
    return true;
}

const char *ble_classify_address(uint8_t addr_type, const uint8_t val_le[6])
{
    // NimBLE addr types: 0 = PUBLIC, 1 = RANDOM, 2 = PUBLIC_ID, 3 = RANDOM_ID
    if (addr_type == 0 || addr_type == 2) return "public";
    if (addr_type == 3) return "static";
    uint8_t top = (uint8_t)(val_le[5] & 0xC0);
    if (top == 0xC0) return "static";
    if (top == 0x40) return "rpa";
    return "nrpa";
}

bool ble_rpa_matches_irk(const uint8_t rpa_le[6], const uint8_t irk_le[BLE_IRK_LEN])
{
    if (!rpa_le || !irk_le) return false;
    // RPA requires top two bits of MSB (val[5]) == 01.
    if ((rpa_le[5] & 0xC0) != 0x40) return false;

    uint8_t key_be[16];
    for (size_t i = 0; i < 16; ++i) {
        key_be[i] = irk_le[15 - i];
    }
    uint8_t plain_be[16] = {0};
    plain_be[13] = rpa_le[5];
    plain_be[14] = rpa_le[4];
    plain_be[15] = rpa_le[3];

    uint8_t cipher_be[16];
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    bool matched = false;
    if (mbedtls_aes_setkey_enc(&aes, key_be, 128) == 0 &&
            mbedtls_aes_crypt_ecb(&aes, MBEDTLS_AES_ENCRYPT, plain_be, cipher_be) == 0) {
        matched = (cipher_be[13] == rpa_le[2] &&
                   cipher_be[14] == rpa_le[1] &&
                   cipher_be[15] == rpa_le[0]);
    }
    mbedtls_aes_free(&aes);
    memset(key_be, 0, sizeof(key_be));
    return matched;
}

void ble_proximity_init(ble_proximity_logic_t *logic, int near, int far,
                        int cooldown_seconds, bool auto_unlock, bool auto_lock,
                        int near_samples)
{
    memset(logic, 0, sizeof(*logic));
    logic->near = near;
    logic->far = far;
    if (near_samples < BLE_NEAR_SAMPLES_MIN) near_samples = BLE_NEAR_SAMPLES_MIN;
    if (near_samples > BLE_NEAR_SAMPLES_MAX) near_samples = BLE_NEAR_SAMPLES_MAX;
    logic->near_samples = near_samples;
    logic->cooldown_ms = (int64_t)cooldown_seconds * 1000;
    logic->auto_unlock = auto_unlock;
    logic->auto_lock = auto_lock;
}

void ble_proximity_reset_candidate(ble_proximity_logic_t *logic)
{
    logic->candidate = BLE_CROSSING_NONE;
    logic->samples = 0;
}

ble_crossing_t ble_proximity_observe(ble_proximity_logic_t *logic, int rssi, int64_t now_ms)
{
    ble_crossing_t zone = rssi >= logic->near ? BLE_CROSSING_NEAR
                        : rssi <= logic->far ? BLE_CROSSING_FAR
                        : BLE_CROSSING_NONE;
    if (zone == BLE_CROSSING_NONE || zone == logic->stable) {
        ble_proximity_reset_candidate(logic);
        return BLE_CROSSING_NONE;
    }
    if (zone != logic->candidate) {
        logic->candidate = zone;
        logic->samples = 1;
        logic->since_ms = now_ms;
    } else if (logic->samples < BLE_PROXIMITY_MIN_SAMPLES) {
        logic->samples++;
    }
    int min_samples = (zone == BLE_CROSSING_NEAR) ? logic->near_samples : BLE_PROXIMITY_MIN_SAMPLES;
    if (min_samples < BLE_NEAR_SAMPLES_MIN) min_samples = BLE_NEAR_SAMPLES_MIN;
    int64_t hold_ms = (zone == BLE_CROSSING_NEAR)
                    ? (min_samples <= 1 ? 0 : (min_samples == 2 ? BLE_PROXIMITY_HOLD_2_MS : BLE_PROXIMITY_HOLD_MS))
                    : BLE_PROXIMITY_HOLD_MS;
    bool enabled = zone == BLE_CROSSING_NEAR ? logic->auto_unlock : logic->auto_lock;
    if (logic->samples < min_samples ||
            now_ms - logic->since_ms < hold_ms ||
            (enabled && now_ms < logic->next_command_ms)) {
        return BLE_CROSSING_NONE;
    }
    logic->previous = logic->stable;
    logic->stable = zone;
    ble_proximity_reset_candidate(logic);
    if (logic->previous == BLE_CROSSING_NONE && zone == BLE_CROSSING_FAR) {
        return BLE_CROSSING_NONE;
    }
    if (!enabled) {
        return BLE_CROSSING_NONE;
    }
    logic->next_command_ms = now_ms + logic->cooldown_ms;
    return zone;
}

bool ble_presence_receding(const ble_presence_t *p)
{
    // Both timestamps advance equally during a scan pause.
    return p->logic.candidate == BLE_CROSSING_FAR && p->logic.samples >= 2 &&
           p->timeout_base_ms - p->logic.since_ms >= BLE_PROXIMITY_HOLD_2_MS;
}

static bool outside_before_near(const ble_presence_t *p, int rssi, int64_t now)
{
    // The first approach may cross the middle band before three FAR reports.
    return p->logic.stable == BLE_CROSSING_NONE && p->logic.candidate == BLE_CROSSING_FAR &&
           rssi < p->logic.near && now - p->last_seen_ms <= BLE_NEAR_GAP_MS &&
           now - p->logic.since_ms >= BLE_PROXIMITY_HOLD_2_MS;
}

void ble_presence_observe(ble_presence_t *p, const ble_automation_config_t *cfg, int rssi, int64_t now)
{
    // Physical presence must keep changing even when the shared command
    // cooldown or a pending vehicle command prevents another action.
    if (!p->visible) ble_proximity_init(&p->logic, cfg->near, cfg->far, 0, false, false, cfg->near_samples);
    else if (p->logic.candidate == BLE_CROSSING_NEAR && now - p->last_seen_ms > BLE_NEAR_GAP_MS)
        ble_proximity_reset_candidate(&p->logic);
    if (outside_before_near(p, rssi, now)) p->seen_outside = true;
    p->visible = true;
    p->last_seen_ms = p->timeout_base_ms = now;
    p->rssi = rssi;
    bool was_near = p->logic.stable == BLE_CROSSING_NEAR;
    ble_proximity_observe(&p->logic, rssi, now);
    if (p->logic.stable == BLE_CROSSING_FAR) p->seen_outside = true;
    if (!was_near && p->logic.stable == BLE_CROSSING_NEAR) ++p->near_visit;
}

bool ble_any_near(const ble_presence_t *phones, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        if (phones[i].logic.stable == BLE_CROSSING_NEAR) return true;
    return false;
}

void ble_proximity_retry_before_command(ble_proximity_logic_t *logic, ble_crossing_t event, int64_t now_ms)
{
    if (logic->stable != event) return;
    logic->stable = logic->previous;
    ble_proximity_reset_candidate(logic);
    logic->next_command_ms = now_ms + BLE_PROXIMITY_RETRY_MS;
}

int64_t ble_proximity_cooldown_seconds(const ble_proximity_logic_t *logic, int64_t now_ms)
{
    if (logic->next_command_ms <= now_ms) return 0;
    return (logic->next_command_ms - now_ms + 999) / 1000;
}

bool ble_proximity_handled(const ble_proximity_logic_t *logic, ble_crossing_t zone)
{
    return zone != BLE_CROSSING_NONE && logic->stable == zone;
}

void ble_proximity_signal_lost(ble_proximity_logic_t *logic)
{
    logic->stable = BLE_CROSSING_NONE;
    logic->previous = BLE_CROSSING_NONE;
    ble_proximity_reset_candidate(logic);
}

const char *ble_proximity_signal_detail(const ble_proximity_logic_t *logic, int rssi, int64_t now_ms)
{
    ble_crossing_t zone = rssi >= logic->near ? BLE_CROSSING_NEAR
                        : rssi <= logic->far ? BLE_CROSSING_FAR
                        : BLE_CROSSING_NONE;
    if (zone == BLE_CROSSING_NONE) return "between_thresholds";
    if (zone == BLE_CROSSING_NEAR && !logic->auto_unlock) return "auto_unlock_off";
    if (zone == BLE_CROSSING_FAR && !logic->auto_lock) return "auto_lock_off";
    if (ble_proximity_cooldown_seconds(logic, now_ms) > 0) return "cooldown";
    if (ble_proximity_handled(logic, zone)) {
        return zone == BLE_CROSSING_NEAR ? "handled_near" : "handled_far";
    }
    return zone == BLE_CROSSING_NEAR ? "confirming_near" : "confirming_far";
}

void ble_scan_recovery_reset(ble_scan_recovery_t *recovery)
{
    recovery->started_at_ms = -1;
    recovery->seen_at_ms = -1;
}

void ble_scan_recovery_started(ble_scan_recovery_t *recovery, int64_t now_ms)
{
    recovery->started_at_ms = now_ms;
}

void ble_scan_recovery_seen(ble_scan_recovery_t *recovery, int64_t now_ms)
{
    recovery->seen_at_ms = now_ms;
}

bool ble_scan_recovery_missing(const ble_scan_recovery_t *recovery, int64_t now_ms, int64_t timeout_ms)
{
    if (timeout_ms <= 0) timeout_ms = BLE_SCAN_SIGNAL_TIMEOUT_MS;
    return recovery->seen_at_ms < 0 || now_ms - recovery->seen_at_ms >= timeout_ms;
}

bool ble_scan_recovery_restart_due(const ble_scan_recovery_t *recovery, int64_t now_ms)
{
    if (recovery->started_at_ms < 0) return false;
    int64_t last = recovery->started_at_ms > recovery->seen_at_ms
                 ? recovery->started_at_ms : recovery->seen_at_ms;
    return now_ms - last >= BLE_SCAN_RESTART_AFTER_MS;
}

static ble_crossing_t hold_signal(ble_proximity_logic_t *logic, int rssi, int64_t t)
{
    if (ble_proximity_observe(logic, rssi, t) != BLE_CROSSING_NONE) return BLE_CROSSING_NONE;
    if (ble_proximity_observe(logic, rssi, t + 400) != BLE_CROSSING_NONE) return BLE_CROSSING_NONE;
    return ble_proximity_observe(logic, rssi, t + 900);
}

bool ble_proximity_self_check(void)
{
    ble_proximity_logic_t logic;

    // 1. Approach -> cooldown -> depart -> cooldown -> approach (3-sample mode)
    ble_proximity_init(&logic, -70, -82, 30, true, true, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NEAR) return false;
    if (ble_proximity_observe(&logic, -52, 12000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_cooldown_seconds(&logic, 12000) != 20) return false;
    if (hold_signal(&logic, -87, 33000) != BLE_CROSSING_FAR) return false;
    if (ble_proximity_observe(&logic, -52, 34000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 35000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 64000) != BLE_CROSSING_NEAR) return false;

    // 2. Startup far suppression then near triggers
    ble_proximity_init(&logic, -70, -82, 5, true, true, 3);
    if (hold_signal(&logic, -87, 1000) != BLE_CROSSING_NONE) return false;
    if (hold_signal(&logic, -52, 3000) != BLE_CROSSING_NEAR) return false;

    // 3. Pre-command retry preserves previous state and enforces 5s delay
    ble_proximity_init(&logic, -70, -82, 30, true, true, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NEAR) return false;
    ble_proximity_retry_before_command(&logic, BLE_CROSSING_NEAR, 3000);
    if (ble_proximity_observe(&logic, -52, 4000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 5000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 7999) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 8000) != BLE_CROSSING_NEAR) return false;

    // 4. Far retry before command
    ble_proximity_init(&logic, -70, -82, 5, true, true, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NEAR) return false;
    if (hold_signal(&logic, -87, 8000) != BLE_CROSSING_FAR) return false;
    ble_proximity_retry_before_command(&logic, BLE_CROSSING_FAR, 10000);
    if (ble_proximity_observe(&logic, -87, 11000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -87, 12000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -87, 15000) != BLE_CROSSING_FAR) return false;

    // 5. Jitter resets candidate samples
    ble_proximity_init(&logic, -70, -82, 5, true, true, 3);
    if (ble_proximity_observe(&logic, -52, 1000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -75, 1400) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 1800) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 2200) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 2700) != BLE_CROSSING_NEAR) return false;
    if (ble_proximity_observe(&logic, -75, 2900) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -52, 3000) != BLE_CROSSING_NONE) return false;

    // 6. Signal loss rearms handled state while preserving cooldown
    ble_proximity_init(&logic, -70, -82, 30, true, true, 3);
    if (hold_signal(&logic, -53, 1000) != BLE_CROSSING_NEAR) return false;
    ble_proximity_signal_lost(&logic);
    if (ble_proximity_handled(&logic, BLE_CROSSING_NEAR)) return false;
    if (hold_signal(&logic, -53, 5000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -53, 31899) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -53, 31900) != BLE_CROSSING_NEAR) return false;

    // 7. Independent unlock-only / lock-only / neither switches
    ble_proximity_init(&logic, -70, -82, 30, false, true, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NONE) return false;
    if (hold_signal(&logic, -87, 3000) != BLE_CROSSING_FAR) return false;
    ble_proximity_init(&logic, -70, -82, 5, true, false, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NEAR) return false;
    if (hold_signal(&logic, -87, 3000) != BLE_CROSSING_NONE) return false;
    if (hold_signal(&logic, -52, 8000) != BLE_CROSSING_NEAR) return false;
    ble_proximity_init(&logic, -70, -82, 5, false, false, 3);
    if (hold_signal(&logic, -52, 1000) != BLE_CROSSING_NONE) return false;
    if (hold_signal(&logic, -87, 3000) != BLE_CROSSING_NONE) return false;

    // 8. Scan recovery timing (1s restart, configurable signal timeout)
    ble_scan_recovery_t recovery;
    ble_scan_recovery_reset(&recovery);
    if (ble_scan_recovery_restart_due(&recovery, 90000)) return false;
    ble_scan_recovery_started(&recovery, 0);
    if (!ble_scan_recovery_missing(&recovery, 500, BLE_SCAN_SIGNAL_TIMEOUT_MS) || ble_scan_recovery_restart_due(&recovery, 999)) return false;
    if (!ble_scan_recovery_restart_due(&recovery, 1000)) return false;
    ble_scan_recovery_seen(&recovery, 2500);
    if (ble_scan_recovery_missing(&recovery, 14499, BLE_SCAN_SIGNAL_TIMEOUT_MS)) return false;
    if (!ble_scan_recovery_missing(&recovery, 14500, BLE_SCAN_SIGNAL_TIMEOUT_MS)) return false;
    if (ble_scan_recovery_missing(&recovery, 47499, 45000)) return false;
    if (!ble_scan_recovery_missing(&recovery, 47500, 45000)) return false;

    // 9. Config validation, UTF-8 name sanitization, and bind reset
    ble_automation_config_t cfg;
    ble_automation_config_defaults(&cfg);
    if (cfg.near_samples != BLE_DEFAULT_NEAR_SAMPLES) return false;
    if (ble_config_update(&cfg, true, false, false, -60, -82, 30, 45, 1)) return false;
    if (ble_config_bind(&cfg, "invalid", "car")) return false;
    if (!ble_config_bind(&cfg, "aa:bb:cc:dd:ee:ff", " \xe6\xaf\x94\xe4\xba\x9a\xe8\xbf\xaa ")) return false;
    if (strcmp(cfg.address, "AA:BB:CC:DD:EE:FF") != 0) return false;
    if (strcmp(cfg.name, "\xe6\xaf\x94\xe4\xba\x9a\xe8\xbf\xaa") != 0) return false;
    if (!ble_config_update(&cfg, true, true, true, -65, -85, 20, 45, 2)) return false;
    if (cfg.near_samples != 2) return false;
    if (ble_config_update(&cfg, true, true, false, -85, -85, 20, 45, 1)) return false;
    if (ble_config_update(&cfg, true, true, false, -65, -85, 4, 45, 1)) return false;
    if (ble_config_update(&cfg, true, true, false, -65, -85, 20, 7, 1)) return false;
    if (ble_config_update(&cfg, true, true, false, -65, -85, 20, 45, 0)) return false;
    if (ble_config_update(&cfg, true, true, false, -65, -85, 20, 45, 4)) return false;
    if (!ble_config_bind(&cfg, "11:22:33:44:55:66", "")) return false;
    if (cfg.auto_unlock || cfg.auto_lock) return false;
    if (strcmp(cfg.name, "\xe6\x9c\xaa\xe5\x91\xbd\xe5\x90\x8d\xe8\xae\xbe\xe5\xa4\x87") != 0) return false;

    // 10. Bluetooth Core Spec v5.3 Vol 3 Part H Appendix D.7 RPA ah(IRK, prand) test vector
    static const uint8_t irk_le[16] = {
        0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,
        0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec
    };
    static const uint8_t rpa_ok[6] = { 0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70 };
    static const uint8_t rpa_bad_hash[6] = { 0xab, 0xfb, 0x0d, 0x94, 0x81, 0x70 };
    static const uint8_t static_addr[6] = { 0xaa, 0xfb, 0x0d, 0x94, 0x81, 0xd0 };
    static const uint8_t nrpa_addr[6] = { 0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x0f };
    if (!ble_rpa_matches_irk(rpa_ok, irk_le)) return false;
    if (ble_rpa_matches_irk(rpa_bad_hash, irk_le)) return false;
    if (ble_rpa_matches_irk(static_addr, irk_le)) return false;
    if (strcmp(ble_classify_address(0, rpa_ok), "public") != 0) return false;
    if (strcmp(ble_classify_address(1, static_addr), "static") != 0) return false;
    if (strcmp(ble_classify_address(1, rpa_ok), "rpa") != 0) return false;
    if (strcmp(ble_classify_address(1, nrpa_addr), "nrpa") != 0) return false;

    // 11. Instant 1-sample near unlock while keeping 3-sample + 800ms far lock
    ble_proximity_init(&logic, -98, -105, 30, true, true, 1);
    if (ble_proximity_observe(&logic, -95, 1000) != BLE_CROSSING_NEAR) return false;
    if (ble_proximity_observe(&logic, -85, 2000) != BLE_CROSSING_NONE) return false;
    // Far lock still requires 3 samples and 800ms hold after cooldown
    if (ble_proximity_observe(&logic, -106, 32000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -106, 32400) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -106, 32900) != BLE_CROSSING_FAR) return false;
    // Cooldown still blocks instant near unlock until elapsed
    if (ble_proximity_observe(&logic, -95, 62899) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -95, 62900) != BLE_CROSSING_NEAR) return false;
    // Signal loss rearms 1-sample unlock (after cooldown)
    ble_proximity_signal_lost(&logic);
    if (ble_proximity_observe(&logic, -95, 92900) != BLE_CROSSING_NEAR) return false;

    // 12. 2-sample near unlock requires 2 samples and 300ms hold
    ble_proximity_init(&logic, -90, -102, 5, true, false, 2);
    if (ble_proximity_observe(&logic, -88, 1000) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -88, 1200) != BLE_CROSSING_NONE) return false;
    if (ble_proximity_observe(&logic, -88, 1300) != BLE_CROSSING_NEAR) return false;

    return true;
}
