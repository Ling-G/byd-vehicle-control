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

static micro_view_t micro;
// Suppress a held first event across automatic reconnects. This can only
// inhibit an action, never supply evidence for the next press.
static int64_t last_press_at, last_phone;

void ble_micro_clear(void)
{
    ENTER();
    micro = (micro_view_t){0};
    LEAVE();
}

void ble_micro_view(micro_view_t *out)
{
    ENTER();
    *out = micro;
    LEAVE();
}

static bool observing_link(uintptr_t link)
{
    return link && micro.state == MICRO_LISTENING && !micro.dropped && micro.link == link &&
           current.connected && current.link == link && current.dk == micro.dk;
}

bool ble_micro_listening(uintptr_t link)
{
    ENTER();
    bool active = observing_link(link);
    LEAVE();
    return active;
}

bool ble_micro_listen(uintptr_t link, bool dk, int64_t phone_at, int64_t now, bool resume, bool compat28)
{
    ENTER();
    bool ok = phone_at > 0 && link && current.link == link && current.connected &&
              current.dk == dk && now >= current.auth_at;
    if (resume) {
        ok = ok && micro.state == MICRO_RECONNECTING && micro.link != link &&
             micro.dk == dk && micro.phone_at == phone_at && micro.compat28 == compat28 &&
             now < micro.pressed_at + MICRO_ACTION_MS;
    } else ok = ok && micro.state == MICRO_IDLE;
    if (ok) {
        if (!resume) micro = (micro_view_t){.phone_at = phone_at, .dk = dk, .compat28 = compat28,
                                           .candidate = CAR_UNKNOWN, .started_at = now};
        else {
            micro.resumed = true;
            micro.second_at = now;
            micro.primary = micro.aux = (micro_channel_t){0};
            micro.dropped = micro.subscribed = micro.lock_sent = false;
            micro.aux_sent = false;
            micro.pending_sub = micro.rejected = 0;
            micro.reason = 0;
            micro.dropped_at = micro.drop_lock_at = 0;
            micro.drop_lock = CAR_UNKNOWN;
        }
        micro.link = link;
        micro.state = MICRO_LISTENING;
    }
    LEAVE();
    return ok;
}

static uint8_t sub_bit(uint8_t type)
{
    return type == CAR_PRIMARY ? MICRO_SUB_23 : type == CAR_AUX ? MICRO_SUB_28 :
           type == CAR_LOCK ? MICRO_SUB_32 : 0;
}

// Some cars keep streaming the last selected 0x28/0x32 channel across links.
// Always request lock reports. Only an explicit compatibility setting may
// introduce 0x28; a quiet or refused 0x23 must never implicitly enable it.
static bool can_request_aux(void)
{
    return micro.compat28 && !micro.aux_paused && !(micro.rejected & MICRO_SUB_28);
}

// Only the idle listener may attribute an otherwise ambiguous DK response
// to a status subscription. Never suppress a challenge or an auth failure.
bool ble_micro_submitting(uintptr_t link, uint8_t type, int64_t now)
{
    ENTER();
    bool ok = observing_link(link) && sub_bit(type) && !(micro.rejected & sub_bit(type)) &&
              (type != CAR_AUX || can_request_aux()) &&
              (micro.resumed ? type == CAR_LOCK : !micro.pressed_at);
    if (ok && micro.dk && !micro.resumed) {
        if (micro.pending_sub && now - micro.pending_at <= MICRO_SUB_REPLY_MS) ok = false;
        else {
            micro.pending_sub = type;
            micro.pending_at = 0; // armed only when the host accepts this write
        }
    }
    LEAVE();
    return ok;
}

void ble_micro_written(uintptr_t link, int64_t now)
{
    ENTER();
    if (observing_link(link) && micro.pending_sub && !micro.pending_at)
        micro.pending_at = now;
    LEAVE();
}

bool ble_micro_subscription_refused(uintptr_t link, int64_t now)
{
    ENTER();
    uint8_t type = micro.pending_sub;
    bool ok = observing_link(link) && micro.dk && !micro.resumed && !micro.pressed_at &&
              type && micro.pending_at && now >= micro.pending_at &&
              now - micro.pending_at <= MICRO_SUB_REPLY_MS;
    if (ok) {
        micro.pending_sub = 0;
        micro.rejected |= sub_bit(type);
        if (type == CAR_PRIMARY) micro.subscribed = false;
        if (type == CAR_AUX) micro.aux_sent = false;
        if (type == CAR_LOCK) micro.lock_sent = false;
        // Require two new valid lock reports before accepting any button.
        micro.after = now;
        micro.primary.released_at = micro.aux.released_at = 0;
    }
    LEAVE();
    return ok;
}

void ble_micro_submitted(uintptr_t link, uint8_t type, bool sent, int64_t now)
{
    ENTER();
    if (observing_link(link) && (type != CAR_AUX || can_request_aux())) {
        if (!sent && micro.pending_sub == type) micro.pending_sub = 0;
        if (!(micro.rejected & sub_bit(type))) {
            if (type == CAR_PRIMARY) {
                micro.primary.sent_at = now;
                micro.subscribed |= sent;
            } else if (type == CAR_AUX) {
                micro.aux.sent_at = now;
                micro.aux_sent |= sent;
            } else if (type == CAR_LOCK) {
                // If 0x28 is live while lock reports have stopped, never
                // displace the restored lock stream again on this link.
                // Dual-stream cars may still supply valid button edges.
                if (sent && micro.aux_sent && micro.aux.frames >= 2 &&
                    micro.aux.last_at > current.received_at &&
                    now - micro.aux.last_at <= CAR_PAIR_MS && now - current.received_at > CAR_PAIR_MS)
                    micro.aux_paused = true;
                micro.lock_sent_at = now;
                if (!micro.lock_sent && sent) {
                    micro.lock_sent = true;
                    micro.after = now;
                }
            }
        }
    }
    LEAVE();
}

// Space out subscriptions, never renew a healthy channel or a channel
// explicitly refused on this connection. A renewal cannot erase a press.
uint8_t ble_micro_due(uintptr_t link, int64_t now)
{
    ENTER();
    uint8_t type = 0;
    if (observing_link(link) && !micro.resumed && !micro.pressed_at &&
        !(micro.rejected & MICRO_SUB_32) && now - micro.lock_sent_at >= MICRO_AUX_DELAY_MS &&
        now - micro.primary.sent_at >= MICRO_AUX_DELAY_MS &&
        (!micro.aux.sent_at || now - micro.aux.sent_at >= MICRO_AUX_DELAY_MS)) {
        if (now - micro.lock_sent_at >= MICRO_LOCK_RENEW_MS &&
            (now - current.received_at > CAR_PAIR_MS ||
             !ble_vehicle_stable(&current, micro.after, now))) type = CAR_LOCK;
        else if (can_request_aux() && (!micro.aux.sent_at ||
                 (now - micro.aux.sent_at >= MICRO_RENEW_MS && now - micro.aux.last_at > MICRO_GAP_MS)))
            type = CAR_AUX;
        else if (!(micro.rejected & MICRO_SUB_23) && now - micro.primary.sent_at >= MICRO_RENEW_MS &&
                 now - micro.primary.last_at > MICRO_GAP_MS) type = CAR_PRIMARY;
    }
    LEAVE();
    return type;
}

static bool baseline(const micro_channel_t *c, int64_t now)
{
    return c->released_at > 0 && now >= c->released_at && now - c->released_at <= MICRO_GAP_MS;
}

static bool first_eligible(int64_t now)
{
    return !micro.primary.frames && now >= micro.primary.sent_at + MICRO_FIRST_QUIET_MS &&
           (last_phone != micro.phone_at || now - last_press_at >= MICRO_ACTION_MS);
}

// A consistent pair can preserve the intended direction, but only fresh
// evidence can authorize a write. Never search past an invalid/changed frame.
static bool lock_pair(const car_view_t *v, int64_t after)
{
    return v->link && v->lock != CAR_UNKNOWN &&
           v->previous_at > after && v->previous_at >= v->auth_at &&
           v->received_at - v->previous_at >= CAR_STABLE_MS &&
           v->received_at - v->previous_at <= CAR_PAIR_MS;
}

static bool lock_ready(int64_t now)
{
    return micro.lock_sent && ble_vehicle_stable(&current, micro.after, now) &&
           now - current.received_at <= CAR_PAIR_MS;
}

static bool ready_locked(int64_t now)
{
    return observing_link(micro.link) && !micro.resumed && !micro.pressed_at &&
           lock_ready(now) && ((micro.subscribed && (baseline(&micro.primary, now) || first_eligible(now))) ||
                               (micro.compat28 && micro.aux_sent && baseline(&micro.aux, now)));
}

bool ble_micro_ready(int64_t now)
{
    ENTER();
    bool ok = ready_locked(now);
    LEAVE();
    return ok;
}

// Give a qualified edge one worker turn, including a simultaneous remote
// disconnect. This only defers dispatch. It cannot authorize a command.
bool ble_micro_press_pending(int64_t now)
{
    ENTER();
    bool pending = micro.state == MICRO_LISTENING && !micro.resumed && micro.pressed_at > 0 &&
                   now >= micro.pressed_at && now - micro.pressed_at < MICRO_FAST_SAMPLE_MS;
    LEAVE();
    return pending;
}

// 0x28 is periodic: a high first sample or a release on the other channel
// cannot qualify it. 0x23 can also be silent until a real button event.
static void observe_switch(const uint8_t *p, int64_t now)
{
    bool primary = p[0] == CAR_PRIMARY;
    micro_channel_t *c = primary ? &micro.primary : &micro.aux;
    if (!(primary ? micro.subscribed : (micro.compat28 && micro.aux_sent)) || micro.resumed ||
        now < c->last_at || now < c->sent_at) return;
    bool first = primary && first_eligible(now);
    bool edge = baseline(c, now) && now > c->released_at;
    bool held = c->frames && c->level == 1;
    unsigned index = primary ? 7 : 14;
    bool data = ble_vehicle_value(p, 15) != CAR_UNKNOWN;
    ++c->frames;
    c->level = p[index];
    c->last_at = now;
    if (micro.pressed_at) return; // Keep last levels for diagnostics only.
    c->released_at = 0;
    if (data && c->level == 0) {
        c->released_at = now;
        return;
    }
    if (held && c->level == 1) return;
    micro.skipped_type = p[0];
    if (!data || c->level != 1) micro.skipped = MICRO_SKIP_INVALID;
    else if (!edge && !first) micro.skipped = primary && c->frames == 1 ? MICRO_SKIP_START : MICRO_SKIP_BASE;
    else if (!micro.lock_sent) micro.skipped = MICRO_SKIP_SUB;
    else if (!lock_pair(&current, micro.after)) micro.skipped = MICRO_SKIP_LOCK;
    else if (now <= current.received_at) micro.skipped = MICRO_SKIP_ORDER;
    else if (now - current.received_at > MICRO_LOCK_HISTORY_MS) micro.skipped = MICRO_SKIP_STALE;
    else {
        micro.skipped = MICRO_SKIP_NONE;
        micro.source = p[0];
        micro.first_event = first;
        micro.pending_sub = 0;
        last_phone = micro.phone_at;
        last_press_at = now;
        micro.pressed_at = now;
        micro.lock_at = current.received_at;
        micro.lock_expired = now - current.received_at > CAR_PAIR_MS;
        micro.candidate = current.lock;
    }
}

bool ble_micro_wake_needed(uintptr_t link, uint8_t type)
{
    ENTER();
    bool wake = observing_link(link) && micro.pressed_at &&
                (type == CAR_PRIMARY || (type == CAR_AUX && micro.aux_sent) || (type == CAR_LOCK && micro.resumed));
    LEAVE();
    return wake;
}

void ble_micro_disconnected(uintptr_t link, int reason, int64_t now)
{
    ENTER();
    if (observing_link(link) && now >= micro.pressed_at) {
        micro.dropped = true;
        micro.reason = reason;
        micro.dropped_at = now;
        micro.drop_lock_at = current.received_at;
        micro.drop_lock = current.lock;
    }
    LEAVE();
}

void ble_micro_receipt(bool resend, micro_receipt_t receipt)
{
    ENTER();
    if (!resend && micro.claimed) micro.first_receipt = receipt;
    LEAVE();
}

static bool valid_press(int64_t now)
{
    return micro.pressed_at > 0 && micro.candidate != CAR_UNKNOWN && !micro.changed_after &&
           !(micro.lock_expired && micro.invalid_after) &&
           now >= micro.pressed_at && now - micro.pressed_at < MICRO_ACTION_MS;
}

bool ble_micro_resume(int64_t now, bool verify)
{
    ENTER();
    // Stale pairs need a new authenticated link even if the old link stayed up.
    bool refreshed = micro.lock_expired && !verify && !current.connected && current.link == micro.link;
    bool ok = micro.state == MICRO_LISTENING && (micro.dropped || refreshed) && !micro.resumed &&
              valid_press(now) && (verify ? micro.claimed && micro.fast_write : !micro.claimed);
    if (ok) {
        micro.verifying = verify;
        micro.state = MICRO_RECONNECTING;
    }
    LEAVE();
    return ok;
}

bool ble_micro_repeat_lock(uintptr_t link, int64_t now)
{
    ENTER();
    bool retry = observing_link(link) && micro.resumed && !micro.lock_repeated &&
        micro.lock_sent && current.received_at <= micro.after &&
        now >= micro.second_at + MICRO_LOCK_RECHECK_MS && valid_press(now);
    if (retry) micro.lock_repeated = true;
    LEAVE();
    return retry;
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

int ble_vehicle_value(const uint8_t *p, size_t len)
{
    if (!p || len != 15) return CAR_UNKNOWN;
    if (p[0] == CAR_LOCK) return decode_lock(p);
    if (p[0] != CAR_PRIMARY && p[0] != CAR_AUX) return CAR_UNKNOWN;
    unsigned index = p[0] == CAR_PRIMARY ? 7 : 14;
    if (p[index] > 1) return CAR_UNKNOWN;
    for (unsigned i = 1; i < 15; ++i)
        if (i != index && p[i] != 0 && p[i] != 0xff) return p[index];
    return CAR_UNKNOWN;
}

// One contradictory report, including before the new subscription, vetoes
// the retry permanently. Only spaced reports on the new link count toward it.
static void observe_after_press(uintptr_t link, int value, int64_t now)
{
    if (!micro.pressed_at || micro.resend_claimed) return;
    if (micro.state == MICRO_RECONNECTING && value != micro.candidate) {
        if (micro.verifying) micro.resend_blocked = true;
        else micro.changed_after = true;
    }
    if (!observing_link(link)) return;
    if (!micro.claimed) {
        if (value == CAR_UNKNOWN) micro.invalid_after = true;
        else if (value != micro.candidate) micro.changed_after = true;
        return;
    }
    if (value != micro.candidate) micro.resend_blocked = true;
    if (!micro.verifying || !micro.resumed || !micro.lock_sent || now <= micro.after ||
        micro.resend_blocked) return;
    int64_t gap = now - micro.resend_sample_at;
    if (gap > CAR_PAIR_MS) micro.resend_samples = 0;
    if (!micro.resend_samples || gap >= CAR_STABLE_MS) {
        if (micro.resend_samples < MICRO_RESEND_SAMPLES) ++micro.resend_samples;
        micro.resend_sample_at = now;
    }
}

bool ble_vehicle_feed(uintptr_t link, const uint8_t *p, size_t len, int64_t now)
{
    if (!p || len != 15) return false;
    if (p[0] == CAR_PRIMARY || p[0] == CAR_AUX) {
        ENTER();
        bool observing = observing_link(link);
        if (observing) {
            if (micro.pending_sub == p[0]) micro.pending_sub = 0;
            observe_switch(p, now);
        }
        LEAVE();
        return observing;
    }
    if (p[0] != CAR_LOCK) return false;
    int value = decode_lock(p);
    ENTER();
    if (current.connected && current.link == link && now >= current.auth_at && now >= current.received_at) {
        if (observing_link(link) && micro.pending_sub == CAR_LOCK) micro.pending_sub = 0;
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
        observe_after_press(link, value, now);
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

// The worker previews, then the BLE host independently consumes the claim
// immediately before writing. No retry can change the original direction.
car_verdict_t ble_micro_recheck(uintptr_t link, bool lock, int64_t phone_at, int64_t now, bool claim)
{
    ENTER();
    car_verdict_t result = CAR_UNVERIFIED;
    if (observing_link(link) && phone_at == micro.phone_at && valid_press(now) &&
        !micro.claimed && micro.lock_sent && (!micro.lock_expired || micro.resumed) &&
        lock == (micro.candidate == CAR_UNLOCKED)) {
        bool fast = !micro.resumed && !micro.invalid_after &&
                    now - micro.pressed_at < MICRO_FAST_WINDOW_MS &&
                    now - micro.lock_at <= MICRO_FAST_SAMPLE_MS;
        int64_t after = micro.resumed || fast ? micro.after : micro.pressed_at;
        result = ble_vehicle_check(&current, link, !lock, after, now);
        if (claim && result == CAR_MATCH) {
            micro.claimed = true;
            micro.fast_write = fast;
        }
    }
    LEAVE();
    return result;
}

bool ble_micro_can_resend(uintptr_t link, bool lock, int64_t phone_at, int64_t now, bool claim)
{
    ENTER();
    bool ok = observing_link(link) && micro.verifying && micro.resumed && micro.claimed &&
        micro.fast_write && !micro.resend_claimed && !micro.resend_blocked && micro.lock_sent &&
        (micro.first_receipt == MICRO_RECEIPT_ACK || micro.first_receipt == MICRO_RECEIPT_MISSING) &&
        !micro.invalid_after && phone_at > 0 && phone_at == micro.phone_at && valid_press(now) &&
        now >= micro.second_at && now - micro.second_at < MICRO_VERIFY_MS &&
        lock == (micro.candidate == CAR_UNLOCKED) && micro.resend_samples >= MICRO_RESEND_SAMPLES &&
        now >= micro.resend_sample_at && now - micro.resend_sample_at <= MICRO_FAST_SAMPLE_MS &&
        ble_vehicle_check(&current, link, !lock, micro.after, now) == CAR_MATCH;
    if (ok && claim) micro.resend_claimed = true;
    LEAVE();
    return ok;
}
