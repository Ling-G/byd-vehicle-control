#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Each run, including a blank, owns exactly one authenticated read-only link.
enum { DIAG_GROUPS = 8, DIAG_WRITES = 3, DIAG_SETTLE_MS = 800, DIAG_QUIET_MS = 3000,
       DIAG_PRESS_MS = 8000, DIAG_RELEASE_MS = 4000, DIAG_PAUSE_MS = 60000,
       DIAG_NOTICE = 0x25, DIAG_COMPARE = 0x36, DIAG_FIELDS = 14, DIAG_OTHERS = 6 };
typedef enum { DIAG_SINGLE, DIAG_BLANK, DIAG_FIRST, DIAG_SECOND } diag_trial_t;
enum { DIAG_QUIET, DIAG_ACTION, DIAG_REST, DIAG_WINDOWS };
typedef enum { DIAG_OFF, DIAG_QUEUED, DIAG_CONNECT, DIAG_OBSERVE, DIAG_CLOSING, DIAG_PAUSE } diag_phase_t;
typedef enum { DIAG_NONE, DIAG_HELD, DIAG_DROP, DIAG_CANCELLED, DIAG_OPEN_FAILED,
               DIAG_WRITE_FAILED, DIAG_REFUSED, DIAG_AUTH_LOST, DIAG_LOST, DIAG_CLEANUP } diag_outcome_t;

typedef struct {
    unsigned frames, invalid;
    int value;                 // -1 unknown, 0/1 only. Never a trigger.
    int64_t last_at, high_at, edge_at, fall_at;
} diag_channel_t;

// Only counts, changed bit masks and relative times are retained. No payloads.
typedef struct {
    uint8_t frames[DIAG_WINDOWS], wake[DIAG_WINDOWS];
    uint8_t changes[DIAG_WINDOWS][DIAG_FIELDS], bits[DIAG_WINDOWS][DIAG_FIELDS];
    uint16_t first_wake_ms, first_change_ms, returned;
    uint8_t gaps;
} diag_diff_t;

typedef struct {
    uint16_t frames, first_ms, last_ms, first_after_ms;
    uint8_t type, count[DIAG_WINDOWS];
} diag_notice_t;

typedef struct {
    diag_diff_t primary, aux, compare;
    diag_notice_t notice, other[DIAG_OTHERS];
    uint8_t lock_samples[DIAG_WINDOWS];
    int8_t quiet_lock;
    uint16_t quiet_lock_age;
    uint16_t overflow;
} diag_trace_t;

typedef struct {
    unsigned run;
    diag_trial_t trial;
    bool dk, written, refused, cleanup_failed;
    uint8_t attempted, submitted;
    uint16_t sent_ms[DIAG_WRITES];
    diag_outcome_t outcome;
    int reason;
    uint16_t interval;         // 1.25 ms units
    int64_t start_at, auth_at, write_at, cue_at, end_at, drop_at;
    diag_channel_t primary, aux, lock, compare;
    unsigned notices;
} diag_result_t;

typedef struct {
    diag_phase_t phase;
    unsigned group;
    bool stopping;
    int64_t deadline;
} diag_info_t;

uint8_t micro_diag_type(unsigned group, unsigned index);
void micro_diag_info(diag_info_t *out);
void micro_diag_result(unsigned group, diag_result_t *out);
void micro_diag_index(unsigned group, diag_result_t *out, unsigned prior[2]);
bool micro_diag_record(unsigned group, unsigned slot, diag_result_t *out, diag_trace_t *trace);
bool micro_diag_clear(void);
bool micro_diag_queue(unsigned group, diag_trial_t trial, bool dk, int64_t now);
bool micro_diag_prepare(uintptr_t link, uint8_t type);
bool micro_diag_stop(void);
void micro_diag_opening(void);
bool micro_diag_attach(uintptr_t link, int64_t now);
void micro_diag_interval(uintptr_t link, uint16_t interval);
void micro_diag_written(uintptr_t link, int64_t now);
bool micro_diag_refused(uintptr_t link, int64_t now);
bool micro_diag_observe(uintptr_t link, int64_t now);
bool micro_diag_feed(uintptr_t link, const uint8_t *frame, size_t len, int64_t now);
void micro_diag_disconnected(uintptr_t link, int reason, int64_t now);
void micro_diag_freeze(diag_outcome_t outcome, int64_t now);
void micro_diag_pause(bool closed, int64_t now);
void micro_diag_release(void);
