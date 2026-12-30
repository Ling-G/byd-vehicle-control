#include "micro_diag.h"
#include "ble_vehicle.h"
#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
#define ENTER() portENTER_CRITICAL(&mux)
#define LEAVE() portEXIT_CRITICAL(&mux)
#else
#define ENTER() ((void)0)
#define LEAVE() ((void)0)
#endif

// One writer on the link worker plus short callbacks on the BLE host. No
// packets, addresses, credentials or phone state are kept in the result.
static diag_info_t info;
typedef struct {
    diag_result_t result;
    diag_trace_t trace;
} diag_entry_t;
_Static_assert(sizeof(diag_entry_t) <= 736, "diagnostic record size exceeds the per-run memory budget");

// The three slots are [single or blank, press one, press two]. Allocate only
// for experiments actually started. No heap work in BLE callbacks or the mux.
enum { SLOTS = 3 };
static diag_entry_t *records[DIAG_GROUPS][SLOTS], *current;
typedef struct {
    uint8_t previous[DIAG_FIELDS], baseline[DIAG_FIELDS];
} diag_sample_t;
static diag_sample_t samples[3];  // ephemeral comparison state, erased on close
static unsigned sequence;
static uintptr_t active_link;

uint8_t micro_diag_type(unsigned group, unsigned index)
{
    static const uint8_t plan[DIAG_GROUPS][DIAG_WRITES] = {
        {0}, {CAR_LOCK}, {CAR_PRIMARY}, {CAR_AUX},
        {CAR_PRIMARY, CAR_LOCK}, {CAR_AUX, CAR_LOCK},
        {CAR_PRIMARY, CAR_LOCK, CAR_AUX}, {DIAG_COMPARE}
    };
    return group < DIAG_GROUPS && index < DIAG_WRITES ? plan[group][index] : 0;
}

void micro_diag_info(diag_info_t *out)
{
    ENTER();
    *out = info;
    LEAVE();
}

void micro_diag_index(unsigned group, diag_result_t *out, unsigned prior[2])
{
    memset(out, 0, sizeof(*out));
    if (prior) prior[0] = prior[1] = 0;
    if (group >= DIAG_GROUPS) return;
    ENTER();
    unsigned slot = records[group][2] ? 2 : records[group][1] ? 1 : 0;
    if (records[group][slot]) *out = records[group][slot]->result;
    if (prior) for (unsigned i = 0; i < slot; ++i) prior[i] = records[group][i]->result.run;
    LEAVE();
}

void micro_diag_result(unsigned group, diag_result_t *out)
{
    micro_diag_index(group, out, NULL);
}

bool micro_diag_record(unsigned group, unsigned slot, diag_result_t *out, diag_trace_t *trace)
{
    if (group >= DIAG_GROUPS || slot >= SLOTS) return false;
    ENTER();
    const diag_entry_t *entry = records[group][slot];
    bool ok = entry && entry->result.outcome != DIAG_NONE &&
              !(entry == current && info.phase == DIAG_CLOSING);
    if (ok) {
        *out = entry->result;
        *trace = entry->trace;
    }
    LEAVE();
    return ok;
}

bool micro_diag_clear(void)
{
    diag_entry_t *old[DIAG_GROUPS][SLOTS];
    ENTER();
    bool ok = info.phase == DIAG_OFF;
    if (ok) {
        memcpy(old, records, sizeof(old));
        memset(records, 0, sizeof(records));
    }
    LEAVE();
    if (ok) for (unsigned g = 0; g < DIAG_GROUPS; ++g)
        for (unsigned i = 0; i < SLOTS; ++i) free(old[g][i]);
    return ok;
}

static bool can_follow(const diag_entry_t *prev, diag_trial_t trial, bool dk)
{
    if (!prev) return false;
    const diag_result_t *p = &prev->result;
    if (p->trial + 1 != trial || p->dk != dk || p->cleanup_failed || !p->cue_at) return false;
    // A drop in the first operation window can itself be useful evidence.
    return p->outcome == DIAG_HELD || (trial == DIAG_SECOND && p->outcome == DIAG_DROP &&
                                       p->drop_at >= p->cue_at);
}

bool micro_diag_queue(unsigned group, diag_trial_t trial, bool dk, int64_t now)
{
    if (group >= DIAG_GROUPS || (unsigned)trial > DIAG_SECOND) return false;
    unsigned slot = trial == DIAG_SINGLE ? 0 : trial - DIAG_BLANK;
    diag_entry_t *old[SLOTS] = {0};
    diag_entry_t *next = calloc(1, sizeof(*next));
    if (!next) return false;
    diag_result_t *r = &next->result;
    r->trial = trial;
    r->dk = dk;
    r->start_at = now;
    next->trace.quiet_lock = CAR_UNKNOWN;
    r->primary.value = r->aux.value = r->lock.value = r->compare.value = CAR_UNKNOWN;
    ENTER();
    bool ok = !info.stopping && (!slot || can_follow(records[group][slot - 1], trial, dk)) &&
              (info.phase == DIAG_OFF || (info.phase == DIAG_PAUSE && now < info.deadline));
    if (ok) {
        if (++sequence == 0) ++sequence;
        r->run = sequence;
        active_link = 0;
        info = (diag_info_t){.phase = DIAG_QUEUED, .group = group};
        for (unsigned i = slot; i < SLOTS; ++i) {
            old[i] = records[group][i];
            records[group][i] = NULL;
        }
        current = records[group][slot] = next;
        memset(samples, 0, sizeof(samples));
    }
    LEAVE();
    if (!ok) free(next);
    for (unsigned i = slot; i < SLOTS; ++i) free(old[i]);
    return ok;
}

bool micro_diag_stop(void)
{
    ENTER();
    bool active = info.phase != DIAG_OFF;
    if (active) info.stopping = true;
    LEAVE();
    return active;
}

void micro_diag_opening(void)
{
    ENTER();
    if (info.phase == DIAG_QUEUED) info.phase = DIAG_CONNECT;
    LEAVE();
}

bool micro_diag_attach(uintptr_t link, int64_t now)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    bool ok = r && link && !active_link && !info.stopping && info.phase == DIAG_CONNECT &&
              !r->drop_at && now >= r->start_at;
    if (ok) {
        active_link = link;
        r->auth_at = now;
    }
    LEAVE();
    return ok;
}

static bool watching(uintptr_t link)
{
    return link && link == active_link && current && !info.stopping &&
           !current->result.drop_at && !current->result.refused &&
           (info.phase == DIAG_CONNECT || info.phase == DIAG_OBSERVE);
}

void micro_diag_interval(uintptr_t link, uint16_t interval)
{
    ENTER();
    if (watching(link)) current->result.interval = interval;
    LEAVE();
}

// One outstanding read at a time. On DK the untagged rejection window must
// expire before the worker hands the next status request to the host.
bool micro_diag_prepare(uintptr_t link, uint8_t type)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    bool ok = watching(link) && info.phase == DIAG_CONNECT && type &&
              r->attempted == r->submitted && micro_diag_type(info.group, r->submitted) == type;
    if (ok) ++r->attempted;
    LEAVE();
    return ok;
}

static uint16_t elapsed(const diag_result_t *r, int64_t now)
{
    int64_t ms = now - r->start_at;
    return ms > UINT16_MAX ? UINT16_MAX : (uint16_t)ms;
}

void micro_diag_written(uintptr_t link, int64_t now)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    if (watching(link) && info.phase == DIAG_CONNECT && r->attempted > r->submitted &&
        r->submitted < DIAG_WRITES && now >= r->auth_at) {
        r->sent_ms[r->submitted++] = elapsed(r, now);
        r->written = !micro_diag_type(info.group, r->submitted);
        r->write_at = now;
    }
    LEAVE();
}

static diag_channel_t *channel(diag_result_t *r, uint8_t type)
{
    return type == CAR_PRIMARY ? &r->primary : type == CAR_AUX ? &r->aux :
           type == CAR_LOCK ? &r->lock : type == DIAG_COMPARE ? &r->compare : NULL;
}

bool micro_diag_refused(uintptr_t link, int64_t now)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    const diag_channel_t *c = r && r->submitted ? channel(r, micro_diag_type(info.group, r->submitted - 1)) : NULL;
    bool refused = c && watching(link) && r->dk && r->attempted == r->submitted &&
                   now >= r->write_at && now - r->write_at <= MICRO_SUB_REPLY_MS &&
                   c->last_at < r->write_at;
    if (refused) r->refused = true;
    LEAVE();
    return refused;
}

bool micro_diag_observe(uintptr_t link, int64_t now)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    bool ok = info.phase == DIAG_CONNECT && watching(link) && !r->refused &&
              (info.group == 0 || r->written);
    if (ok) {
        info.phase = DIAG_OBSERVE;
        r->cue_at = now + DIAG_QUIET_MS;
        info.deadline = r->cue_at + DIAG_PRESS_MS;
    }
    LEAVE();
    return ok;
}

static void count8(uint8_t *v)
{
    if (*v < UINT8_MAX) ++*v;
}

// The blank uses exactly the same timing without a press prompt. Reports
// during subscription setup count towards totals, never the quiet reference.
static int window_at(const diag_result_t *r, int64_t now)
{
    if (!r->cue_at || now < r->cue_at - DIAG_QUIET_MS) return -1;
    if (now < r->cue_at) return DIAG_QUIET;
    return now < r->cue_at + DIAG_PRESS_MS - DIAG_RELEASE_MS ? DIAG_ACTION : DIAG_REST;
}

static void note_type(diag_entry_t *e, uint8_t type, int window, uint16_t ms)
{
    diag_notice_t *n = NULL;
    if (type == DIAG_NOTICE) {
        n = &e->trace.notice;
    } else {
        for (unsigned i = 0; i < DIAG_OTHERS; ++i) {
            diag_notice_t *other = &e->trace.other[i];
            if (!other->frames || other->type == type) { n = other; break; }
        }
    }
    if (!n) {
        if (e->trace.overflow < UINT16_MAX) ++e->trace.overflow;
        return;
    }
    if (n->frames && ms < n->last_ms) return;
    if (type == DIAG_NOTICE) ++e->result.notices;
    n->type = type;
    if (!n->frames) n->first_ms = ms;
    if (n->frames < UINT16_MAX) ++n->frames;
    n->last_ms = ms;
    if (window >= 0) count8(&n->count[window]);
    if (window >= DIAG_ACTION && !n->first_after_ms) n->first_after_ms = ms;
}

static void note_changes(diag_entry_t *e, const uint8_t *p, int w, bool adjacent, uint16_t ms)
{
    if (w < 0) return;
    unsigned i = p[0] == CAR_PRIMARY ? 0 : p[0] == CAR_AUX ? 1 : 2;
    diag_diff_t *d = i == 0 ? &e->trace.primary : i == 1 ? &e->trace.aux : &e->trace.compare;
    diag_sample_t *s = &samples[i];
    bool seen = d->frames[0] || d->frames[1] || d->frames[2];
    count8(&d->frames[w]);
    if (seen && !adjacent) count8(&d->gaps);
    if (adjacent && seen) {
        // A readiness transition is a clue only. 0x36 has a different field
        // layout and never supplies a switch level or a wake indication.
        if (p[0] != DIAG_COMPARE) {
            unsigned second = p[0] == CAR_PRIMARY ? 3 : 11;
            if ((s->previous[1] == 0xff || s->previous[second - 1] == 0xff) &&
                p[2] != 0xff && p[second] != 0xff) {
                count8(&d->wake[w]);
                if (w != DIAG_QUIET && !d->first_wake_ms) d->first_wake_ms = ms;
            }
        }
        for (unsigned j = 0; j < DIAG_FIELDS; ++j) {
            uint8_t delta = s->previous[j] ^ p[j + 1];
            if (!delta) continue;
            count8(&d->changes[w][j]);
            d->bits[w][j] |= delta;
            if (w != DIAG_QUIET && !d->first_change_ms) d->first_change_ms = ms;
            if (w != DIAG_QUIET && d->frames[DIAG_QUIET] && p[j + 1] == s->baseline[j])
                d->returned |= 1u << j;
        }
    }
    memcpy(s->previous, p + 1, DIAG_FIELDS);
    if (w == DIAG_QUIET) memcpy(s->baseline, p + 1, DIAG_FIELDS);
}

bool micro_diag_feed(uintptr_t link, const uint8_t *frame, size_t len, int64_t now)
{
    if (!frame || len != DIAG_FIELDS + 1) return false;
    uint8_t type = frame[0];
    // Never capture or consume version, handshake, authentication, command
    // responses or uninitialised frames. DK's transport CRC was stripped.
    if (!type || type == 0xff || (type >= 0x20 && type <= 0x22) || type == 0x24 ||
        type == 0x2a || type == 0x2b) return false;
    ENTER();
    bool matched = link && link == active_link;
    diag_result_t *r = current ? &current->result : NULL;
    if (watching(link) && now >= r->auth_at && (!info.deadline || now < info.deadline)) {
        int w = window_at(r, now);
        diag_channel_t *c = channel(r, type);
        if (!c) {
            // For 0x25 and all other unsolicited types read no payload bytes.
            note_type(current, type, w, elapsed(r, now));
        } else if (now >= c->last_at) {
            // Coalesced notifications can have the same millisecond stamp.
            // Compare their fields, but retain strict times for switch edges.
            bool adjacent = c->frames && now - c->last_at <= MICRO_GAP_MS;
            if (type != CAR_LOCK) note_changes(current, frame, w, adjacent, elapsed(r, now));
            int value = type == DIAG_COMPARE ? CAR_UNKNOWN : ble_vehicle_value(frame, len);
            if (type == CAR_LOCK && w >= 0) {
                count8(&current->trace.lock_samples[w]);
                if (w == DIAG_QUIET) {
                    current->trace.quiet_lock = value;
                    current->trace.quiet_lock_age = (uint16_t)(r->cue_at - now);
                }
            }
            ++c->frames;
            if (type != DIAG_COMPARE && value == CAR_UNKNOWN) ++c->invalid;
            bool spaced = adjacent && now > c->last_at;
            if ((type == CAR_PRIMARY || type == CAR_AUX) && w >= DIAG_ACTION) {
                if (value == 1 && !c->high_at) c->high_at = now;
                if (value == 1 && !c->edge_at && spaced && c->value == 0) c->edge_at = now;
                if (value == 0 && !c->fall_at && c->high_at && spaced && c->value == 1) c->fall_at = now;
            }
            c->last_at = now;
            c->value = value;
        }
    }
    LEAVE();
    return matched;
}

void micro_diag_disconnected(uintptr_t link, int reason, int64_t now)
{
    ENTER();
    diag_result_t *r = current ? &current->result : NULL;
    // DIAG_CONNECT starts only after the previous session has closed.
    bool opening = !active_link && info.phase == DIAG_CONNECT;
    if (r && link && (opening || watching(link)) && !r->drop_at && !info.stopping &&
        now >= r->start_at && (!info.deadline || now < info.deadline)) {
        r->reason = reason;
        r->drop_at = now;
    }
    LEAVE();
}

// Freeze before deliberately closing the link. A local close is never a
// vehicle disconnect, and a disconnect alone can never count as a button.
void micro_diag_freeze(diag_outcome_t outcome, int64_t now)
{
    ENTER();
    diag_result_t *r = &current->result;
    r->outcome = info.stopping ? DIAG_CANCELLED : r->refused ? DIAG_REFUSED :
                 r->drop_at ? DIAG_DROP : outcome;
    r->end_at = r->drop_at ? r->drop_at : now;
    info.phase = DIAG_CLOSING;
    info.deadline = 0;
    active_link = 0;
    memset(samples, 0, sizeof(samples));
    LEAVE();
}

void micro_diag_pause(bool closed, int64_t now)
{
    ENTER();
    current->result.cleanup_failed = !closed;
    info.phase = DIAG_PAUSE;
    info.deadline = now + DIAG_PAUSE_MS;
    LEAVE();
}

void micro_diag_release(void)
{
    ENTER();
    info = (diag_info_t){0};
    active_link = 0;
    current = NULL;
    LEAVE();
}
