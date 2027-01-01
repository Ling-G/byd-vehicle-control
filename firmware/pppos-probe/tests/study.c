// A comparison harness: report misses and false grants even for ambiguous traces.
static bool can_unlock(void)
{
    return state.auto_pending && !state.auto_request.lock &&
           ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL);
}

static void setup(int n, int near)
{
    cold_reset(n);
    state.config.near = near;
    state.config.far = near - 5;
    reset_session_locked();
}

static void approach_matrix(void)
{
    const int gaps[] = {130, 265, 340, 550, 1100, 3700};
    const int near[] = {-85, -77, -65, -55};
    int cases = 0, timely = 0, missed = 0, max_delay = 0;
    for (int n = 1; n <= 3; ++n) for (int i = 0; i < 4; ++i)
    for (int j = 0; j < 6; ++j) for (int middle = 0; middle < 2; ++middle)
    for (int link = 0; link < 2; ++link) {
        setup(n, near[i]);
        const char *source = link ? "connected" : "irk_hw";
        int gap = gaps[j], hold = n == 1 ? 0 : n == 2 ? 300 : 800;
        int steps = (hold + gap - 1) / gap;
        if (steps < n - 1) steps = n - 1;
        int expected = 2000 + gap * steps;
        for (int k = -2; k <= steps + 2; ++k) {
            int t = k == -2 ? 500 : k == -1 ? 1180 : 2000 + k * gap;
            int rssi = t == 500 ? near[i] - 15 : t == 1180 ? near[i] - (middle ? 2 : 7) : near[i];
            ms = t;
            observe_bound_rssi_locked(0, rssi, source, NULL, ms);
            tick(t);
            if (unlocks) break;
        }
        ++cases;
        if (!can_unlock()) ++missed;
        else {
            timely += ms == expected;
            if (ms - expected > max_delay) max_delay = (int)ms - expected;
        }
    }
    printf("continuous arrivals=%d on-time=%d misses=%d max extra decision time=%dms\n",
           cases, timely, missed, max_delay);
    check(cases == 288 && timely == cases, "continuous arrival time");
}

static void restart_matrix(void)
{
    int cases = 0, accidental = 0, locks_after = 0;
    for (int n = 1; n <= 3; ++n) for (int jitter = 0; jitter < 3; ++jitter)
    for (int pause = 0; pause < 2; ++pause) for (int lost = 0; lost < 2; ++lost) {
        setup(n, -65);
        phone(1000, -84);
        phone(1500, -74);
        for (int t = 2000; t <= 3000; t += 500) phone(t, -62);
        assert(can_unlock());
        confirm();
        reset_session_locked();
        if (pause) {
            set_scan_pause_locked(&state.wifi_joining, true);
            ms = 15000;
            set_scan_pause_locked(&state.wifi_joining, false);
        }
        if (jitter) phone(16000, jitter == 1 ? -68 : -79);
        for (int t = 16500; t <= 18500; t += 500) phone(t, -61);
        if (state.auto_pending) confirm();
        if (lost) tick(70000);
        int again = lost ? 70500 : 20000;
        for (int t = again; t <= again + 2000; t += 500) phone(t, -61);
        if (state.auto_pending) confirm();
        tick(130000);
        ++cases;
        accidental += unlocks > 1;
        locks_after += locks > 0;
    }
    printf("near on restart=%d extra unlocks=%d cases with subsequent lock=%d\n",
           cases, accidental, locks_after);
    check(cases == 36 && !accidental, "restart without outside evidence");
    check(locks_after == cases, "do not disable independent departure locking");
}

static void at_write(int delay, int type)
{
    setup(1, -65);
    phone(100, -87);
    phone(550, -73);
    phone(1000, -62);
    assert(unlocks == 1 && state.last_event_mono_ms == 1000);
    if (type == 3) set_scan_pause_locked(&state.scan_paused, true);
    if (delay >= 350) phone(1350, type == 0 ? -60 : -76);
    if (delay >= 850) phone(1850, type == 0 ? -59 : -82);
    if (delay >= 1250) phone(2250, type == 2 ? -60 : -90);
    if (type == 0 && delay >= 1700) phone(2700, -95);
    if (type == 3) set_scan_pause_locked(&state.scan_paused, false);
    tick(1000 + delay);
}

static void paired_traces(void)
{
    const char *names[] = {"late divergence", "early reversal", "same prefix then recovery", "scan paused"};
    const int delays[] = {100, 1000, 2000};
    const int expected[][3] = {{1, 1, 0}, {1, 0, 0}, {1, 0, 1}, {1, 1, 1}};
    for (int type = 0; type < 4; ++type) {
        bool ok = true;
        printf("%s, write at +100/1000/2000ms:", names[type]);
        for (int i = 0; i < 3; ++i) {
            at_write(delays[i], type);
            printf(" %d", can_unlock());
            ok &= can_unlock() == expected[type][i];
        }
        puts("");
        check(ok, names[type]);
    }
    at_write(1000, 2);
    if (!can_unlock()) {
        finish("not_sent", "signal_changed");
        phone(2250, -60);
        if (unlocks == 1) phone(3000, -60);
        printf("recovery after veto: second queue at +%lldms relative to first write, allowed=%d\n",
               (long long)(state.last_event_mono_ms - 2000), can_unlock());
        check(can_unlock() && state.last_event_mono_ms == 2250 &&
              state.auto_request.deadline_us == 16000000, "fresh recovery keeps the original deadline");
    }
    at_write(1000, 1);
    bool grant = can_unlock();
    if (grant) confirm();
    else finish("not_sent", "signal_changed");
    phone(2400, -90);
    tick(33000);
    printf("early reversal, write=%d later lock requests=%d\n", grant, locks);
}

static void ambiguities(void)
{
    setup(1, -65);
    phone(90000, -61);
    printf("cold, first packet already near (restart OR real arrival), write=%d\n", can_unlock());
    setup(1, -65);
    phone(1000, -82);
    phone(1120, -62);
    printf("cold, only one far packet then near, write=%d\n", can_unlock());
    setup(1, -65);
    phone(500, -90);
    phone(1000, -67);
    phone(1500, -62);
    printf("far, middle, near (walk-up OR pass OR indoor fade), write=%d\n", can_unlock());
    // The same BLE observation history with and without an independent gesture.
    setup(1, -65);
    state.config.auto_unlock = false;
    state.devices.slots[0].has_irk = true;
    phone(500, -90);
    phone(1000, -67);
    phone(1500, -62);
    bool before = can_unlock();
    ble_monitor_submit_boot(false, "test");
    printf("explicit action, no request=%d request with paired phone=%d\n", before, can_unlock());
    assert(!before && can_unlock());
}

static void edge_cases(void)
{
    setup(1, -65);
    state.devices.slots[0].has_irk = true;
    phone(1000, -60);
    check(!unlocks, "cold phone does not trigger an automatic command");
    if (!state.auto_pending) {
        ble_monitor_submit_boot(false, "test");
        check(can_unlock() && state.auto_request.boot, "explicit BOOT after restart");
        confirm();
        for (int t = 35000; t <= 36000; t += 500) phone(t, -95);
        check(locks == 1, "departure lock after explicit BOOT");
    }

    for (int gap = 299; gap <= 300; ++gap) {
        setup(1, -65);
        phone(100, -70);
        phone(100 + gap, -66);
        phone(600, -65);
        check(can_unlock() == (gap == 300), "300ms outside boundary");
    }
    for (int gap = 4000; gap <= 4001; ++gap) {
        setup(1, -65);
        phone(100, -72);
        phone(100 + gap, -66);
        phone(5000, -65);
        check(can_unlock() == (gap == 4000), "4s outside boundary");
    }
    setup(1, -65);
    state.config.auto_lock = false;
    phone(1000, -62);
    for (int t = 2000; t <= 3000; t += 500) phone(t, -92);
    phone(3500, -65);
    check(can_unlock() && state.last_event_mono_ms == 3500, "unlock-only mode after confirmed departure");

    setup(1, -65);
    phone(1000, -62);
    if (state.auto_pending) confirm();
    for (int t = 2000; t <= 3000; t += 500) phone(t, -92);
    check(locks == 1, "combined mode preserves independent departure lock");
    if (state.auto_pending) confirm();
    phone(3500, -65);
    phone(32999, -65);
    check(!unlocks, "real intervening lock preserves cooldown");
    phone(33000, -62);
    check(can_unlock() && state.last_event_mono_ms == 33000, "fresh return after real lock cooldown");

    setup(1, -65);
    add_peer(false);
    phone(1000, -62);
    sample(1, 1100, -80);
    sample(1, 1500, -70);
    sample(1, 2000, -60);
    check(can_unlock() && state.auto_request.device == 1, "second phone qualifies independently");
    sample(1, 2400, -85);
    sample(1, 2700, -86);
    check(!can_unlock(), "unqualified cold phone cannot rescue a reversal");
    set_scan_pause_locked(&state.scan_paused, true);
    ms = 3700;
    set_scan_pause_locked(&state.scan_paused, false);
    check(!can_unlock(), "scan pause cannot erase reversal");

    at_write(1000, 1);
    phone(2200, -95);
    check(!can_unlock(), "confirmed departure cancels old command");
    setup(1, -65);
    phone(100, -90);
    phone(500, -75);
    phone(1000, -62);
    phone(1200, -79);
    phone(1210, -80);
    tick(3000);
    check(can_unlock(), "two packets in one burst plus silence are not a retreat");
}

int main(void)
{
    approach_matrix();
    restart_matrix();
    paired_traces();
    ambiguities();
    edge_cases();
    printf("%d study checks: %d failed\n", total, failed);
    return failed != 0;
}
