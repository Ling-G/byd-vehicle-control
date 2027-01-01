// Included after the production decision functions by replay.py.
static int total, failed;
static void check(bool ok, const char *label)
{
    ++total;
    if (!ok) {
        ++failed;
        printf("FAIL %s\n", label);
    }
}

static void cold_reset(int samples)
{
    ms = locks = unlocks = 0;
    queue_busy = false;
    memset(&state, 0, sizeof(state));
    ble_automation_config_defaults(&state.config);
    state.config.auto_lock = state.config.auto_unlock = true;
    state.config.near_samples = samples;
    state.devices.count = 1;
    strcpy(state.devices.slots[0].mac, "phone");
    state.synced = state.config_saved = true;
    reset_session_locked();
}

static void reset(int samples)
{
    cold_reset(samples);
    // Existing crossing tests begin with a known-away phone.
    for (int t = 0; t <= 800; t += 400) {
        ms = t;
        observe_bound_rssi_locked(0, -98, "irk_hw", NULL, t);
    }
}

static void add_peer(bool car)
{
    state.devices.count = 2;
    strcpy(state.devices.slots[1].mac, "second");
    if (car) {
        strcpy(state.cars.macs[0], "second");
        state.cars.count = 1;
    } else if (ms >= 800) {
        for (int i = 2; i >= 0; --i)
            ble_presence_observe(&state.phones[1], &state.config, -98, ms - 400 * i);
    }
}

static void tick(int64_t t)
{
    assert(t >= ms);
    ms = t;
    expire_signal_locked(t);
    check_loss_lock_locked(t);
    handle_pending_trigger();
}

static void observe(int slot, int64_t t, int rssi)
{
    assert(t >= ms);
    ms = t;
    observe_bound_rssi_locked(slot, rssi, "irk_hw", NULL, t);
}

static void sample(int slot, int64_t t, int rssi)
{
    observe(slot, t, rssi);
    tick(t);
}

static void phone(int64_t t, int rssi) { sample(0, t, rssi); }

static void finish(const char *outcome, const char *reason)
{
    assert(state.auto_pending);
    ble_monitor_on_control_update(outcome, reason, false);
}

static void confirm(void) { finish("confirmed", "ble_status_confirmed"); }

static void arrival(int n, bool loss)
{
    reset(n);
    if (loss) state.config.signal_timeout_seconds = 12;
    for (int t = 1000; t <= 2000; t += 500) phone(t, -60);
    assert(unlocks == 1);
    confirm();
}

static void departure(int n, bool loss)
{
    arrival(n, loss);
    if (loss) tick(15000);
    else for (int t = 10000; t <= 11000; t += 500) phone(t, -97);
    assert(state.far_waiting || state.loss_lock_waiting);
}

// Vary the phone, signal source of the departure, and lead time before cooldown ends.
static void boundary(int slot, int step, int interval)
{
    int missed = 0, premature = 0, repeated = 0, spike_early = 0;
    for (int n = 2; n <= 3; ++n) {
        for (int loss = 0; loss <= 1; ++loss) {
            for (int i = 1; i <= 10; ++i) {
                for (int returns = 0; returns <= 1; ++returns) {
                    departure(n, loss);
                    if (slot) add_peer(false);
                    int64_t end = state.logic.next_command_ms;
                    int64_t first = end - i * step;
                    if (!loss) for (int t = 11500; t < first; t += 500) phone(t, -97);
                    sample(slot, first, -70);
                    tick(end);
                    bool early = locks > 0;
                    for (int64_t t = first + interval; t <= end + 5000; t += interval)
                        sample(slot, t, returns ? -70 : -97);
                    if (!returns) {
                        missed += locks != 1;
                        spike_early += early;
                    } else {
                        premature += early || locks != 0;
                        repeated += unlocks != 1;
                    }
                    ++total;
                    failed += returns ? (early || locks != 0 || unlocks != 1) : locks != 1 || early;
                }
            }
        }
    }
    printf("slot=%d spike: missed %d/40, early %d/40, return: premature lock %d/40, duplicate unlock %d/40\n",
           slot, missed, spike_early, premature, repeated);
}

static void directional_checks(void)
{
    reset(1);
    phone(1000, -65);
    phone(1500, -97);
    check(ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "#2 isolated dip");
    phone(2000, -95);
    phone(2500, -96);
    check(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "left before write");
    finish("not_sent", "signal_changed");
    check(!state.retry_at_ms, "departed unlock must not retry");

    for (int loss = 0; loss <= 1; ++loss) {
        departure(2, loss);
        tick(32000);
        assert(locks == 1);
        phone(32500, -70);
        check(!ble_monitor_can_write_auto(&state.auto_request, "lock", NULL, NULL), "pending return");
        phone(33000, -68);
        check(!ble_monitor_can_submit_auto(&state.auto_request, "lock", NULL), "confirmed return");
        finish("not_sent", "signal_changed");
        check(!state.retry_at_ms, "cancelled lock must not retry");
        phone(60000, -69);
        for (int t = 63000; t <= 64000; t += 500) phone(t, -97);
        check(locks == 2, "next real departure after cancelled lock");
    }

    reset(2);
    phone(1000, -65);
    phone(41000, -64);
    check(!unlocks, "40s gap must not confirm arrival");
    phone(41500, -65);
    check(unlocks == 1, "fresh pair");
    reset(2);
    phone(1000, -75);
    phone(1299, -75);
    check(!unlocks, "300ms minimum");
    phone(1300, -75);
    check(unlocks == 1, "300ms inclusive");
}

static void retries(void)
{
    const char *failures[] = {"ble_auth_invalid", "ble_auth_timeout", "ble_connect"};
    for (int i = 0; i < 3; ++i) {
        reset(1);
        phone(1000, -65);
        tick(5500);
        finish("not_sent", failures[i]);
        phone(6499, -62);
        tick(6500);
        check(unlocks == 1, "wait for a post-delay sample");
        phone(6550, -62);
        check(unlocks == 2 && state.auto_request.deadline_us == 16000000, failures[i]);
        if (state.auto_pending) finish("not_sent", failures[i]);
        phone(9000, -61);
        check(unlocks <= (i == 2 ? 3 : 2), "bounded retry");
    }
    const char *results[] = {"not_sent", "unknown", "blocked", "acknowledged", "not_sent"};
    const char *reasons[] = {"ble_auth_fail", "ble_ctrl_no_ack", "ble_auth_invalid", "ble_ack", "ble_not_ready"};
    for (int i = 0; i < 5; ++i) {
        reset(1);
        phone(1000, -65);
        finish(results[i], reasons[i]);
        phone(2500, -60);
        check(!state.retry_at_ms && unlocks == 1, reasons[i]);
    }
    reset(1);
    phone(1000, -65);
    tick(15000);
    finish("not_sent", "ble_auth_invalid");
    check(!state.retry_at_ms, "no time for a retry");
    reset(1);
    phone(1000, -65);
    finish("not_sent", "ble_auth_invalid");
    ble_monitor_on_key_change();
    phone(2200, -60);
    check(unlocks == 1, "key change cancels retry");
}

static void head_unit(void)
{
    // #11 uses -65/-70 and one packet. Fill unlogged samples synthetically.
    reset(1);
    add_peer(true);
    state.config.near = -65;
    state.config.far = -70;
    state.phones[0].logic.near = state.config.near;
    state.phones[0].logic.far = state.config.far;
    state.logic.cooldown_ms = 10000;
    assert(has_phone_locked(false));
    sample(1, 1000, -62);
    phone(2000, -56);
    assert(unlocks == 1);
    tick(6000);
    confirm();
    for (int t = 10000; t <= 11000; t += 500) phone(t, -80);
    phone(15000, -60);
    phone(17000, -64);
    check(unlocks == 1 && !locks, "#11 no repeat with continuously present car");
    if (state.auto_pending) confirm();
    int before_return = unlocks;
    tick(63000);
    check(locks == 1, "#11 departure when both have expired");
    if (state.auto_pending) confirm();
    phone(75000, -58);
    check(unlocks == before_return + 1, "#11 new arrival after departure");

    departure(1, false);
    tick(32000);
    assert(locks == 1);
    confirm();
    tick(90000);
    check(locks == 1, "#5 ordinary FAR then silence");
    departure(1, false);
    add_peer(true);
    tick(32000);
    confirm();
    sample(1, 33500, -65);
    tick(79000);
    check(locks == 1, "#5 short head-unit wake during lock cooldown");
    reset(1);
    add_peer(true);
    sample(1, 1000, -65);
    tick(47000);
    check(!unlocks && locks == 1, "initial head-unit departure");
}

static void other_checks(void)
{
    reset(1);
    state.config.dry_run = true;
    phone(1000, -60);
    check(!unlocks && !strcmp(state.last_event.state, "simulated"), "dry run");
    reset(1);
    phone(1000, -60);
    set_stay_locked(50000);
    check(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "stay mode");
    reset(1);
    phone(1000, -60);
    set_scan_pause_locked(&state.wifi_joining, true);
    ms = 4000;
    set_scan_pause_locked(&state.wifi_joining, false);
    check(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "stale before Wi-Fi resume");
    phone(4100, -60);
    check(ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "fresh after resume");
    bool dk = false;
    check(ble_monitor_preconnect_session(NULL, &dk) && !dk, "DK preconnect opt-in");
    state.config.dk_auto_preconnect = true;
    check(ble_monitor_preconnect_session(NULL, &dk) && dk, "DK preconnect requested");

    for (int on = 0; on < 2; ++on) for (int enable = 0; enable < 2; ++enable) {
        saved_on = on;
        auto_on = enable;
        for (int reason = ESP_RST_POWERON; reason <= ESP_RST_BROWNOUT; ++reason) {
            bool started = load_radio_settings(reason);
            bool expect = enable && reason == ESP_RST_POWERON;
            check(desired_radio == (on || expect) && started == (!on && expect), "#7 Wi-Fi power policy");
        }
    }
}

static void follow_up(void)
{
    // A confirmed automatic lock may be followed by a brief wake during the same cooldown.
    departure(1, false);
    tick(32000);
    confirm();
    phone(34000, -69);
    for (int t = 35000; t <= 36000; t += 500) phone(t, -97);
    tick(65000);
    check(locks == 1 && unlocks == 1, "#5 one near packet during verified lock cooldown");

    departure(1, true);
    tick(32000);
    phone(33100, -70);
    confirm();
    tick(47000);
    tick(65000);
    check(locks == 1, "#5 brief return while waiting for lock confirmation");

    departure(1, false);
    tick(32000);
    confirm();
    phone(47000, -62);
    phone(63000, -65);
    check(unlocks == 2, "sustained return after verified lock");
    confirm();
    for (int t = 71000; t <= 72000; t += 500) phone(t, -97);
    tick(94000);
    check(locks == 2, "second genuine departure");

    for (int n = 1; n <= 3; ++n) {
        reset(n);
        add_peer(false);
        for (int t = 1000; t <= 2000; t += 500) phone(t, -73);
        confirm();
        for (int t = 2700; t <= 3700; t += 500) sample(1, t, -63);
        for (int t = 32000; t <= 33000; t += 500) phone(t, -93);
        check(locks == 0 && unlocks == 1, "second phone is still near");
        for (int t = 33500; t <= 34500; t += 500) sample(1, t, -94);
        check(locks == 1 && unlocks == 1, "last phone leaves");
    }
    reset(1);
    phone(1000, -60);
    finish("not_sent", "ble_auth_invalid");
    for (int t = 1100; t <= 1900; t += 400) phone(t, -95);
    phone(2100, -95);
    check(unlocks == 1 && !state.retry_at_ms, "#10 departure blocks retry");

    reset(1);
    phone(1000, -67);
    finish("not_sent", "ble_connect");
    phone(2200, -67);
    assert(state.auto_pending);
    finish("not_sent", "ble_connect");
    phone(4200, -66);
    assert(state.auto_pending);
    finish("not_sent", "ble_connect");
    phone(7000, -68);
    check(unlocks == 3 && !state.retry_at_ms, "#2 connection retry cap");

    reset(2);
    phone(1000, -62);
    phone(5000, -63);
    check(unlocks == 1, "4s gap inclusive");
    reset(2);
    phone(1000, -62);
    phone(5001, -63);
    check(!unlocks, "4s gap exceeded");

    // A wake that actually persists beyond cooldown must still inhibit lock.
    departure(1, false);
    add_peer(true);
    tick(32000);
    confirm();
    sample(1, 33000, -65);
    sample(1, 64000, -65);
    check(locks == 1, "present head unit inhibits locking");
    tick(110000);
    check(locks == 2, "long-lived head unit can rearm");

    departure(1, false);
    tick(32000);
    finish("acknowledged", "ble_ack");
    phone(34000, -69);
    for (int t = 35000; t <= 36000; t += 500) phone(t, -97);
    tick(65000);
    check(locks == 2, "an ACK is not a verified lock");

    reset(1);
    state.config.auto_unlock = false;
    phone(1000, -60);
    for (int t = 2200; t <= 3200; t += 500) phone(t, -97);
    assert(locks == 1 && !unlocks);
    confirm();
    phone(4500, -60);
    for (int t = 5200; t <= 6200; t += 500) phone(t, -97);
    tick(34000);
    check(locks == 2, "lock-only mode preserves its own rearm policy");

    reset(1);
    state.config.auto_lock = false;
    phone(1000, -60);
    confirm();
    tick(47000);
    check(!locks, "unlock-only mode never locks on loss");

    reset(1);
    phone(1000, -62);
    ble_auto_request_t boot = state.auto_request;
    boot.boot = true;
    boot.boot_visit = state.phones[0].near_visit;
    check(!ble_monitor_can_submit_auto(&boot, "unlock", NULL), "BOOT needs a paired phone");
    state.devices.slots[0].has_irk = true;
    check(ble_monitor_can_submit_auto(&boot, "unlock", NULL), "BOOT fresh paired advertisement");
    check(!schedule_retry_locked(boot, "ble_auth_invalid", ms, true), "BOOT no extra retry");
    tick(5200);
    check(!ble_monitor_can_submit_auto(&boot, "unlock", NULL), "BOOT stale advertisement");

    reset(1);
    phone(1000, -62);
    confirm();
    reset_session_locked();
    phone(2000, -62);
    printf("Observation: 1-sample cold restart, additional unlock requests=%d\n", unlocks - 1);
}

static void sparse_and_stale(void)
{
    arrival(1, false);
    for (int t = 7000; t <= 72000; t += 5000) phone(t, -97);
    check(locks == 1, "sparse weak packets still confirm departure");

    for (int slot = 0; slot < 2; ++slot) {
        departure(2, false);
        if (slot) add_peer(false);
        tick(32000);
        assert(locks == 1);
        sample(slot, 32500, -62);
        check(!ble_monitor_can_write_auto(&state.auto_request, "lock", NULL, NULL), "pause lock on possible return");
        finish("not_sent", "signal_changed");
        tick(36500);
        check(locks == 1, "do not retry within confirmation window");
        tick(36501);
        check(locks == 2 && state.auto_request.deadline_us == 47000000 &&
              ble_monitor_can_write_auto(&state.auto_request, "lock", NULL, NULL), "isolated spike must not consume lock retry");

        reset(1);
        if (slot) add_peer(false);
        phone(1000, -65);
        for (int t = 1500; t <= 2500; t += 500) phone(t, -97);
        sample(slot, 2600, -65);
        check(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL), "never reuse stale unlock");
        finish("not_sent", "signal_changed");
        sample(slot, 30000, -62);
        check(unlocks == 1, "new approach still observes cooldown");
        sample(slot, 31000, -62);
        check(unlocks == 2 && state.auto_request.device == slot &&
              state.auto_request.retries == 0, "fresh approach after unsent unlock");
    }

    reset(1);
    phone(1000, -62);
    finish("not_sent", "ble_auth_invalid");
    phone(2100, -97);
    check(unlocks == 1, "weak packet cannot authorize unlock retry");
    phone(2500, -61);
    check(unlocks == 2, "strong packet authorizes retry");

    for (int unsent = 0; unsent < 2; ++unsent) {
        reset(1);
        phone(1000, -65);
        if (unsent) finish("not_sent", "ble_not_ready");
        else finish("unknown", "ble_ctrl_no_ack");
        for (int t = 10000; t <= 11000; t += 500) phone(t, -97);
        phone(12000, -65);
        phone(32000, -65);
        check(unlocks == 1 + unsent, "return with departure pending respects delivery state");
    }
}

static void queue_checks(void)
{
    reset(1);
    add_peer(false);
    observe(0, 1000, -64);
    for (int t = 1500; t <= 2500; t += 500) observe(0, t, -96);
    sample(1, 2600, -64);
    check(!unlocks, "departure and new arrival before worker runs invalidate old unlock");
    sample(1, 31000, -61);
    check(unlocks == 1 && state.auto_request.device == 1, "new arrival recovers after queue delay");

    departure(2, false);
    add_peer(false);
    observe(0, 32000, -96);
    observe(1, 32100, -60);
    sample(1, 32600, -61);
    check(!locks && unlocks == 1, "return before admission cancels pending lock");

    reset(1);
    queue_busy = true;
    phone(1000, -60);
    check(!unlocks && state.retry_at_ms == 2000, "busy queue defers approach");
    queue_busy = false;
    phone(2100, -97);
    check(!unlocks, "busy queue retry ignores new weak packet");
    phone(2200, -65);
    check(unlocks == 1 && state.auto_request.retries == 1, "busy queue retry on fresh near sample");

    departure(2, true);
    queue_busy = true;
    tick(32000);
    queue_busy = false;
    phone(32500, -66);
    phone(33000, -62);
    check(!locks && !state.retry_at_ms && unlocks == 1, "return while queue full cancels loss lock");

    departure(2, false);
    tick(32000);
    phone(32500, -62);
    finish("not_sent", "signal_changed");
    tick(47000);
    check(locks == 1 && !state.retry_at_ms, "stale candidate never extends original lock deadline");

    reset(1);
    add_peer(false);
    phone(1000, -60);
    sample(1, 1100, -60);
    tick(1200);
    finish("not_sent", "ble_connect");
    phone(2300, -60);
    assert(state.auto_pending && state.auto_request.device == 0);
    for (int t = 2400; t <= 3400; t += 500) phone(t, -97);
    check(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL),
          "second phone's old sample cannot authorize an in-flight retry");
    finish("not_sent", "signal_changed");
    sample(1, 5500, -62);
    check(unlocks == 3 && state.auto_request.device == 1 &&
          ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL),
          "fresh second phone may authorize the next retry");

    reset(1);
    add_peer(true);
    state.config.dry_run = true;
    sample(1, 1000, -65);
    phone(2000, -60);
    for (int t = 5000; t <= 6000; t += 500) phone(t, -97);
    phone(36000, -64);
    check(!unlocks && state.last_event_mono_ms == 2000, "dry run suppresses repeat while head unit stays present");
}

int main(void)
{
    boundary(0, 50, 500);
    boundary(1, 37, 613);
    directional_checks();
    retries();
    head_unit();
    other_checks();
    follow_up();
    sparse_and_stale();
    queue_checks();
    printf("%d checks: %d failed\n", total, failed);
    return failed != 0;
}
