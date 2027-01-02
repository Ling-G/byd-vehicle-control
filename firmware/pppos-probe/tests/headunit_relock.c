// Included after production decision functions by test_headunit_relock.py.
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
    // Begin with a known-away phone.
    for (int t = 0; t <= 800; t += 400) {
        ms = t;
        observe_bound_rssi_locked(0, -98, "irk_hw", NULL, t);
    }
}

static void add_car(void)
{
    state.devices.count = 2;
    strcpy(state.devices.slots[1].mac, "car");
    strcpy(state.cars.macs[0], "car");
    state.cars.count = 1;
}

static void tick(int64_t t)
{
    assert(t >= ms);
    ms = t;
    expire_signal_locked(t);
    check_loss_lock_locked(t);
    handle_pending_trigger();
}

static void sample(int slot, int64_t t, int rssi)
{
    assert(t >= ms);
    ms = t;
    observe_bound_rssi_locked(slot, rssi, "irk_hw", NULL, t);
    tick(t);
}

static void phone(int64_t t, int rssi) { sample(0, t, rssi); }

static void finish(const char *outcome, const char *reason)
{
    assert(state.auto_pending);
    ble_monitor_on_control_update(outcome, reason, false);
}

static void confirm(void) { finish("confirmed", "ble_status_confirmed"); }

static void begin_lock(void)
{
    reset(1);
    for (int t = 1000; t <= 2000; t += 500) phone(t, -60);
    assert(unlocks == 1);
    confirm();
    for (int t = 10000; t <= 11000; t += 500) phone(t, -97);
    assert(state.far_waiting);
    add_car();
    tick(32000);
    assert(locks == 1 && unlocks == 1 && state.auto_pending);
}

static void short_wake(const char *result, const char *reason, bool dedup)
{
    begin_lock();
    finish(result, reason);
    sample(1, 33500, -65);
    check(car_present_locked() && any_near_locked(), "head-unit presence still inhibits automatic lock");
    tick(79000);
    check(locks == (dedup ? 1 : 2), reason);
    check(unlocks == 1, "no head-unit unlock");
}

int main(void)
{
    short_wake("confirmed", "ble_status_confirmed", true);
    short_wake("confirmed", "vehicle_status_confirmed", true);
    short_wake("acknowledged", "ble_ack", false);
    short_wake("unconfirmed", "ble_status_mismatch", false);
    short_wake("unknown", "tx_no_ack", false);
    short_wake("blocked", "rejected", false);
    short_wake("confirmed", "other", false);

    begin_lock();
    ble_monitor_on_control_update("confirmed", "ble_status_confirmed", true);
    sample(1, 33500, -65);
    finish("acknowledged", "ble_ack");
    tick(79000);
    check(locks == 2, "intermediate status is not final confirmation");

    begin_lock();
    tick(63000);
    confirm();
    sample(1, 64000, -65);
    tick(110000);
    check(locks == 2, "late confirmation does not add cooldown");

    begin_lock();
    confirm();
    sample(1, 33500, -65);
    sample(1, 34500, -65);
    tick(80000);
    check(locks == 1, "repeated short wake samples do not rearm");

    begin_lock();
    sample(1, 33500, -65);
    confirm();
    tick(79000);
    check(locks == 2, "in-flight observation preserves existing arm");

    begin_lock();
    confirm();
    sample(1, 33500, -65);
    sample(1, 63000, -65);
    check(locks == 1 && car_present_locked(), "long-lived head unit inhibits lock");
    tick(109000);
    check(locks == 2, "head-unit visit observed after cooldown still locks");
    check(unlocks == 1, "long-lived head unit cannot unlock");

    begin_lock();
    confirm();
    state.links[0].phase = LINK_ACTIVE;
    strcpy(state.links[0].mac, state.devices.slots[1].mac);
    ms = 33500;
    observe_car_locked(1, 127, true, ms);
    tick(34000);
    state.links[0].phase = LINK_FREE;
    tick(79000);
    check(locks == 1 && unlocks == 1, "short connected wake also does not rearm");

    begin_lock();
    confirm();
    // Connected peer remains an inhibitor even with a delayed RSSI poll.
    state.links[0].phase = LINK_ACTIVE;
    strcpy(state.links[0].mac, state.devices.slots[1].mac);
    ms = 33500;
    observe_car_locked(1, 127, true, ms);
    tick(63000);
    check(locks == 1 && car_connected_locked(1), "connected head unit remains present through cooldown");
    state.links[0].phase = LINK_FREE;
    tick(80000);
    check(locks == 2 && unlocks == 1, "active link survived cooldown even without later poll");

    begin_lock();
    confirm();
    phone(33500, -60);
    check(unlocks == 1 && any_phone_near_locked(), "fresh return during original cooldown");
    phone(63000, -60);
    check(unlocks == 2, "original unlock timing unchanged");
    confirm();
    for (int t = 65000; t <= 66000; t += 500) phone(t, -97);
    tick(94000);
    check(locks == 2, "new phone departure still locks");

    begin_lock();
    confirm();
    sample(1, 33500, -65);
    state.devices.count = 3;
    strcpy(state.devices.slots[2].mac, "other");
    sample(2, 34500, -60);
    phone(35000, -60);
    sample(2, 63000, -60);
    check(unlocks == 2, "second phone triggers one arrival, not two");
    confirm();
    phone(64000, -60);
    for (int t = 65000; t <= 66000; t += 500) sample(2, t, -97);
    tick(78000);
    check(locks == 1 && any_phone_near_locked(), "remaining phone keeps lock inhibited");
    for (int t = 80000; t <= 81000; t += 500) phone(t, -97);
    tick(94000);
    check(locks == 2, "last phone departure still locks");

    begin_lock();
    confirm();
    sample(1, 33500, -65);
#ifdef HAS_MANUAL_CALLBACK
    ble_monitor_on_manual_control();
#endif
    tick(79000);
    check(locks == 2, "manual admission invalidates verified lock with present head unit");

    begin_lock();
    confirm();
#ifdef HAS_MANUAL_CALLBACK
    ble_monitor_on_manual_control();
#endif
    sample(1, 33500, -65);
    tick(79000);
    check(locks == 2, "manual admission before observation also restores baseline");

    begin_lock();
    confirm();
    phone(33500, -60);
    state.devices.slots[0].has_irk = true;
    ble_monitor_submit_boot(false, "test");
    check(state.auto_pending && state.auto_request.boot && unlocks == 2, "explicit BOOT admission unchanged");
    confirm();
    sample(1, 34000, -65);
    for (int t = 35000; t <= 36000; t += 500) phone(t, -97);
    tick(80000);
    check(locks == 2, "BOOT override followed by ordinary departure");

    begin_lock();
    confirm();
    ble_monitor_on_key_change();
    sample(1, 33500, -65);
    tick(79000);
    check(locks == 2, "settings invalidation clears lock-only guard");

    begin_lock();
    ble_monitor_on_key_change();
    confirm();
    sample(1, 33500, -65);
    tick(79000);
    check(locks == 2, "stale confirmation cannot suppress arm");

    reset(1);
    add_car();
    state.config.auto_unlock = state.logic.auto_unlock = false;
    sample(1, 1000, -65);
    tick(47000);
    check(locks == 1 && !unlocks, "car-only departure remains enabled");
    confirm();
    sample(1, 48000, -65);
    tick(94000);
    check(locks == 2 && !unlocks, "auto-lock-only mode remains unchanged");

    printf("%d/%d checks passed\n", total - failed, total);
    return failed != 0;
}
