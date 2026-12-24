#include "ble_vehicle.h"

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
#define ENTER() portENTER_CRITICAL(&mux)
#define LEAVE() portEXIT_CRITICAL(&mux)
#else
// Deterministic single-threaded host replay.
#define ENTER() ((void)0)
#define LEAVE() ((void)0)
#endif

// Fixed-size RAM only. Notification callbacks must not allocate, log, wait on
// the control queue or persist any bytes from the vehicle.
static car_view_t current = {.lock = CAR_UNKNOWN};

static bool lock_pair(const car_view_t *v, int64_t after)
{
    return v->link && v->lock != CAR_UNKNOWN &&
           v->previous_at > after && v->previous_at >= v->auth_at &&
           v->received_at - v->previous_at >= CAR_STABLE_MS &&
           v->received_at - v->previous_at <= CAR_PAIR_MS;
}

void ble_vehicle_begin(uintptr_t link, bool dk, int64_t now)
{
    ENTER();
    current = (car_view_t){.link = link, .connected = link != 0, .dk = dk,
                           .auth_at = now, .lock = CAR_UNKNOWN};
    LEAVE();
}

void ble_vehicle_reset(void)
{
    ble_vehicle_begin(0, false, 0);
}

void ble_vehicle_end(uintptr_t link)
{
    ENTER();
    if (current.link == link) current.connected = false;
    LEAVE();
}

void ble_vehicle_view(car_view_t *view)
{
    ENTER();
    *view = current;
    LEAVE();
}

// A reused session can already contain two good reports. A subsequent read
// or acknowledged action needs its own observations, including on the UI.
void ble_vehicle_after(uintptr_t link, int64_t boundary)
{
    ENTER();
    if (current.link == link && current.connected) {
        if (current.received_at <= boundary) {
            current.received_at = 0;
            current.lock = CAR_UNKNOWN;
        }
        if (current.previous_at <= boundary) current.previous_at = 0;
    }
    LEAVE();
}

void ble_vehicle_submitted(uintptr_t link, bool written)
{
    ENTER();
    if (current.link == link && current.connected) {
        if (written) ++current.subscriptions;
        else ++current.write_failures;
    }
    LEAVE();
}

static int decode_lock(const uint8_t *p)
{
    // All-zero sleep data can look like an otherwise valid locked report.
    if (p[1] == 0x3f || p[1] == 0x01 || p[1] == 0xff) return CAR_UNKNOWN;
    bool empty = true;
    for (size_t i = 1; i < 15; ++i) empty &= p[i] == 0;
    if (empty) return CAR_UNKNOWN;
    if (p[2] == 0x00 || p[2] == 0x10) return CAR_LOCKED;
    if (p[2] == 0x0f) return CAR_UNLOCKED;
    // 0xff may be a missing field even on cars which use it for unlock.
    return CAR_UNKNOWN;
}

bool ble_vehicle_feed(uintptr_t link, const uint8_t *p, size_t len, int64_t now)
{
    if (!p || len != 15) return false;
    if (p[0] != CAR_LOCK) return false;
    int value = decode_lock(p);
    ENTER();
    if (current.connected && current.link == link && now >= current.auth_at && now >= current.received_at) {
        ++current.frames;
        if (value != CAR_UNLOCKED) current.last_not_unlocked_at = now;
        if (value == CAR_UNKNOWN) ++current.ignored;
        if (value < 0 || current.lock != value || now - current.received_at > CAR_PAIR_MS) {
            current.previous_at = 0;
        } else if (now - current.received_at >= CAR_STABLE_MS) {
            current.previous_at = current.received_at;
        }
        current.received_at = now;
        current.lock = value;
    }
    LEAVE();
    return true;
}

bool ble_vehicle_stable(const car_view_t *v, int64_t after, int64_t now)
{
    return lock_pair(v, after) && v->received_at <= now && now - v->received_at <= CAR_FRESH_MS;
}

car_verdict_t ble_vehicle_check(const car_view_t *v, uintptr_t link, bool lock, int64_t after, int64_t now)
{
    if (!link || v->link != link || !v->connected || after < v->auth_at ||
        !ble_vehicle_stable(v, after, now) || now - v->received_at > CAR_PAIR_MS)
        return CAR_UNVERIFIED;
    return v->lock == (int)lock ? CAR_MATCH : CAR_OPPOSITE;
}
