// Fixed-point exploration of the actual single-phone transition and write filter.
// See the state projection and proof obligations in arrival.md.
enum { HOLD = 800, K = 3, BASE = 10000, CAP = 2 * 2 * 3 * 3 * (K + 1) * (HOLD + 1) };
_Static_assert(BLE_PROXIMITY_HOLD_MS == HOLD && BLE_PROXIMITY_HOLD_2_MS == 300 &&
               BLE_PROXIMITY_MIN_SAMPLES == K && BLE_NEAR_SAMPLES_MAX == K &&
               BLE_NEAR_GAP_MS == 4000, "Revisit abstraction when thresholds change");
static bool visited[CAP];
static ble_presence_t todo[CAP];
static unsigned count;

static void enqueue(ble_presence_t p)
{
    ble_proximity_logic_t *s = &p.logic;
    int age = s->samples ? (int)(p.timeout_base_ms - s->since_ms) : 0;
    if (age > HOLD) age = HOLD;
    if (s->samples > K) s->samples = K;
    int key = ((p.visible * 2 + p.seen_outside) * 3 + s->stable) * 3 + s->candidate;
    key = (key * (K + 1) + s->samples) * (HOLD + 1) + age;
    assert(age >= 0 && key >= 0 && key < CAP);
    if (visited[key]) return;
    visited[key] = true;
    p.timeout_base_ms = p.last_seen_ms = BASE;
    s->since_ms = BASE - age;
    todo[count++] = p;
}

static void prove(int n)
{
    cold_reset(n);
    assert(!state.phones[0].seen_outside);
    memset(visited, 0, sizeof(visited));
    count = 0;
    const ble_presence_t initial = state.phones[0];
    enqueue(initial);
    unsigned long long transitions = 0;
    for (unsigned i = 0; i < count; ++i) {
        ble_presence_t a = todo[i], b = a;
        ble_proximity_logic_t s = a.logic;
        // A loss drops candidates. A reboot returns to the initial state.
        b.visible = false;
        ble_proximity_signal_lost(&b.logic);
        enqueue(b);
        enqueue(initial);
        transitions += 2;
        // Property of the production filter for a fresh non-BOOT first attempt.
        state.phones[0] = a;
        bool reverse = s.candidate == BLE_CROSSING_FAR && s.samples >= 2 && BASE - s.since_ms >= 300;
        bool want = a.visible && a.seen_outside && s.stable == BLE_CROSSING_NEAR && !reverse;
        ble_auto_request_t request = { .device = 0 };
        assert((matching_phone_locked(&request, BASE, 0) == 0) == want);
        assert(!a.visible || !phone_can_arrive_locked(&a) || a.seen_outside);

        // Active gap saturates at 800. A longer wall gap splits at 4000.
        for (int dt = 0; dt <= HOLD; ++dt) for (int long_gap = 0; long_gap <= 1; ++long_gap) {
            int rssi[] = { state.config.far, state.config.far + 1, state.config.near };
            for (int zone = 0; zone < 3; ++zone) {
                b = a;
                if (long_gap) b.last_seen_ms -= 4001;
                int t = BASE + dt;
                bool started_far = a.visible && s.candidate == BLE_CROSSING_FAR;
                bool split = !long_gap && started_far && s.stable == BLE_CROSSING_NONE &&
                             zone != 2 && t - s.since_ms >= 300;
                bool confirmed = zone == 0 && started_far && s.samples >= 2 && t - s.since_ms >= 800;
                ble_presence_observe(&b, &state.config, rssi[zone], t);
                assert(b.seen_outside == (a.seen_outside || split || confirmed));
                // Transparency: changing the history bit cannot alter NEAR timing.
                bool reaches = zone == 2 && (s.stable == BLE_CROSSING_NEAR || n == 1 ||
                    (!long_gap && s.candidate == BLE_CROSSING_NEAR && s.samples + 1 >= n &&
                     t - s.since_ms >= (n == 2 ? 300 : 800)));
                assert((b.logic.stable == BLE_CROSSING_NEAR) ==
                       (reaches || (s.stable == BLE_CROSSING_NEAR && !confirmed)));
                enqueue(b);
                ++transitions;
            }
        }
    }
    printf("near=%d reachable=%u transitions=%llu invariant=PASS\n", n, count, transitions);
}

static void check_phone_sets(void)
{
    // Project each of four fresh slots to missing, cold, away, receding, eligible, car.
    int sets = 0;
    for (int code = 0; code < 6 * 6 * 6 * 6; ++code) {
        cold_reset(1);
        state.devices.count = 4;
        int tmp = code, first = -1;
        for (int i = 0; i < 4; ++i, tmp /= 6) {
            int kind = tmp % 6;
            snprintf(state.devices.slots[i].mac, BLE_ADDR_STR_LEN + 1, "slot%d", i);
            if (kind == 5) strcpy(state.cars.macs[state.cars.count++], state.devices.slots[i].mac);
            ble_presence_t *p = &state.phones[i];
            p->visible = kind != 0;
            p->seen_outside = kind != 1;
            p->logic.stable = kind == 2 ? BLE_CROSSING_FAR : BLE_CROSSING_NEAR;
            p->last_seen_ms = p->timeout_base_ms = BASE;
            if (kind == 3) {
                p->logic.candidate = BLE_CROSSING_FAR;
                p->logic.samples = 2;
                p->logic.since_ms = BASE - 300;
            }
            if (kind == 4 && first < 0) first = i;
        }
        ble_auto_request_t r = { .device = 0 };
        assert(matching_phone_locked(&r, BASE, 0) == first);
        ++sets;
    }
    printf("four-slot first-write classes=%d invariant=PASS\n", sets);
}

int main(void)
{
    for (int n = 1; n <= 3; ++n) prove(n);
    check_phone_sets();
    return 0;
}
