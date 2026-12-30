#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Lock reports are independent of the control receipt. Unknown also covers
// unsupported models, placeholders and stale or contradictory observations.
enum {
    CAR_LOCK = 0x32, CAR_PRIMARY = 0x23, CAR_AUX = 0x28, CAR_UNKNOWN = -1, CAR_UNLOCKED = 0, CAR_LOCKED = 1,
    CAR_FRESH_MS = 5000, CAR_STABLE_MS = 100, CAR_PAIR_MS = 1600,
};

typedef struct {
    uintptr_t link;
    bool dk, connected;
    int lock;
    int64_t auth_at, received_at, previous_at;
    int64_t last_not_unlocked_at; // Latch locked/invalid reports between a rejection and retry.
    unsigned frames, ignored, subscriptions, write_failures;
} car_view_t;

typedef enum { CAR_UNVERIFIED, CAR_MATCH, CAR_OPPOSITE } car_verdict_t;

void ble_vehicle_reset(void);
void ble_vehicle_begin(uintptr_t link, bool dk, int64_t now);
void ble_vehicle_end(uintptr_t link);
void ble_vehicle_after(uintptr_t link, int64_t boundary);
bool ble_vehicle_feed(uintptr_t link, const uint8_t *data, size_t len, int64_t now);
// Decode only. Never arms an event or updates the live lock state.
int ble_vehicle_value(const uint8_t *data, size_t len);
void ble_vehicle_submitted(uintptr_t link, bool written);
void ble_vehicle_view(car_view_t *view);

// One authenticated press on 0x23 or the opt-in 0x28. Only an event-only 0x23
// may start high, after a quiet period and independent stable lock reports.
// All timestamps are monotonic milliseconds. No observation survives a new arm.
enum { MICRO_GAP_MS = 3500, MICRO_ACTION_MS = 10000,
       MICRO_LOCK_EARLY_MS = 120, MICRO_LOCK_RECHECK_MS = 1000,
       MICRO_FAST_SAMPLE_MS = 500, MICRO_FAST_WINDOW_MS = 100,
       MICRO_RESEND_SAMPLES = 3, MICRO_VERIFY_MS = 3200,
       MICRO_FIRST_QUIET_MS = 2000, MICRO_SUB_REPLY_MS = 500,
       MICRO_RENEW_MS = 12000, MICRO_AUX_DELAY_MS = 1500,
       MICRO_LOCK_RENEW_MS = 3000, MICRO_LOCK_HISTORY_MS = 12000 };
enum { MICRO_SUB_23 = 1, MICRO_SUB_28 = 2, MICRO_SUB_32 = 4 };
typedef enum { MICRO_SKIP_NONE, MICRO_SKIP_BASE, MICRO_SKIP_LOCK, MICRO_SKIP_START,
               MICRO_SKIP_INVALID, MICRO_SKIP_SUB, MICRO_SKIP_ORDER, MICRO_SKIP_STALE } micro_skip_t;
typedef struct {
    int64_t sent_at, last_at, released_at;
    unsigned frames;
    uint8_t level;
} micro_channel_t;
typedef enum { MICRO_RECEIPT_NONE, MICRO_RECEIPT_ACK, MICRO_RECEIPT_MISSING,
               MICRO_RECEIPT_REJECTED, MICRO_RECEIPT_FAILED } micro_receipt_t;
typedef enum { MICRO_IDLE, MICRO_LISTENING, MICRO_RECONNECTING } micro_state_t;
typedef struct {
    micro_state_t state;
    uintptr_t link;
    bool dk, subscribed, lock_sent, dropped, resumed, lock_repeated;
    bool compat28, aux_sent, aux_paused, first_event, lock_expired;
    uint8_t source, rejected, pending_sub, skipped_type;
    micro_skip_t skipped;
    micro_channel_t primary, aux;
    int64_t pending_at, lock_sent_at, started_at;
    int reason, candidate, drop_lock;
    int64_t dropped_at, drop_lock_at;
    int64_t phone_at, pressed_at, lock_at, after, second_at;
    bool claimed, fast_write, verifying, invalid_after, changed_after;
    bool resend_claimed, resend_blocked;
    uint8_t resend_samples;
    int64_t resend_sample_at;
    micro_receipt_t first_receipt;
} micro_view_t;

void ble_micro_clear(void);
bool ble_micro_listen(uintptr_t link, bool dk, int64_t phone_at, int64_t now, bool resume, bool compat28);
bool ble_micro_ready(int64_t now);
bool ble_micro_press_pending(int64_t now);
bool ble_micro_listening(uintptr_t link);
bool ble_micro_submitting(uintptr_t link, uint8_t type, int64_t now);
void ble_micro_written(uintptr_t link, int64_t now);
bool ble_micro_subscription_refused(uintptr_t link, int64_t now);
uint8_t ble_micro_due(uintptr_t link, int64_t now);
void ble_micro_submitted(uintptr_t link, uint8_t type, bool sent, int64_t now);
void ble_micro_disconnected(uintptr_t link, int reason, int64_t now);
bool ble_micro_wake_needed(uintptr_t link, uint8_t type);
void ble_micro_view(micro_view_t *out);
void ble_micro_receipt(bool resend, micro_receipt_t receipt);
bool ble_micro_resume(int64_t now, bool verify);
bool ble_micro_repeat_lock(uintptr_t link, int64_t now);
bool ble_micro_can_resend(uintptr_t link, bool lock, int64_t phone_at, int64_t now, bool claim);
car_verdict_t ble_micro_recheck(uintptr_t link, bool lock, int64_t phone_at, int64_t now, bool claim);

bool ble_vehicle_stable(const car_view_t *view, int64_t after, int64_t now);
car_verdict_t ble_vehicle_check(const car_view_t *view, uintptr_t link, bool lock,
                                int64_t after, int64_t now);
