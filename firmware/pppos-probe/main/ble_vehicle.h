#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Lock reports are independent of the control receipt. Unknown also covers
// unsupported models, placeholders and stale or contradictory observations.
enum {
    CAR_LOCK = 0x32, CAR_UNKNOWN = -1, CAR_UNLOCKED = 0, CAR_LOCKED = 1,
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
void ble_vehicle_submitted(uintptr_t link, bool written);
void ble_vehicle_view(car_view_t *view);

bool ble_vehicle_stable(const car_view_t *view, int64_t after, int64_t now);
car_verdict_t ble_vehicle_check(const car_view_t *view, uintptr_t link, bool lock,
                                int64_t after, int64_t now);
