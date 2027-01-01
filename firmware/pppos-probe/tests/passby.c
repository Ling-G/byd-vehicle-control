// All times below are relative to the initial approach request at t = 1000 ms.
enum trace { WALK, LOST, MID, REBOOT, CAR, PHONE, VETO, ACK, UNKNOWN, LOCK_DISABLED, FAR_MID, LOCK_UNKNOWN };
static void run(enum trace which, const char *name)
{
    reset(1);
    state.config.auto_lock = which != LOCK_DISABLED;
    if (which == CAR || which == PHONE) add_peer(which == CAR);
    phone(1000, -62);
    assert(unlocks == 1 && state.auto_pending);
    if (which == VETO) {
        phone(1400, -95);
        phone(1800, -97);
        assert(!ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL));
        finish("not_sent", "signal_changed");
    } else {
        assert(ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL));
        if (which == ACK) finish("acknowledged", "ble_ack");
        else if (which == UNKNOWN) finish("unknown", "ble_ctrl_no_ack");
        else confirm();
    }
    if (which == REBOOT) reset_session_locked();
    int first = -1;
    for (int t = 2000; t <= 121000; t += 100) {
        if (which != LOST && which != REBOOT && which != MID &&
            (t == 2000 || t == 2500 || t == 3000)) phone(t, -97);
        if ((which == MID || (which == FAR_MID && t > 3000)) && t % 1000 == 0)
            phone(t, -87);
        if ((which == CAR || which == PHONE) && t % 1000 == 0)
            sample(1, t, -60);
        tick(t);
        if (locks && first < 0) {
            first = t - 1000;
            assert(state.auto_pending && state.auto_request.lock);
            assert(ble_monitor_can_write_auto(&state.auto_request, "lock", NULL, NULL));
            if (which == LOCK_UNKNOWN) finish("unknown", "ble_ctrl_no_ack");
            else confirm();
        }
    }
    printf("%-32s %7d %7d %7d %16s\n", name, unlocks, locks, first, state.last_event.state);
    if (which == LOST) assert(first == 45000 && locks == 1);
    else if (which == WALK || which == ACK || which == VETO || which == UNKNOWN || which == LOCK_UNKNOWN)
        assert(first == 30000 && locks == 1);
    else assert(!locks);
}

int main(void)
{
    puts("Host simulation only. 120 s each. Injected results. Times from first enqueue, -1 = no lock.");
    puts("case                              unlocks   locks   t_ms   last simulated");
    run(WALK, "unlock confirmed, leave");
    run(LOST, "unlock confirmed, phone silent");
    run(ACK, "unlock ACK, leave");
    run(UNKNOWN, "unlock outcome unknown, leave");
    run(VETO, "unlock NOT sent, leave");
    run(CAR, "head unit stays present");
    run(PHONE, "second phone stays near");
    run(MID, "continuous -87 dBm");
    run(FAR_MID, "confirmed far, then -87 dBm");
    run(REBOOT, "monitor reset, then silence");
    run(LOCK_DISABLED, "auto-lock off");
    run(LOCK_UNKNOWN, "lock sent, no receipt");
    return 0;
}
