// Check the search labels against the real queue and final write decision.
int main(void)
{
    char trace[32];
    int expected, cases = 0, errors = 0;
    while (scanf("%31s %d", trace, &expected) == 2) {
        cold_reset(1);
        state.config.near = -85;
        state.config.far = -90;
        for (int i = 0; trace[i]; ++i) {
            assert(strchr("FBN", trace[i]));
            phone(1000 + 400 * i, trace[i] == 'F' ? -97 : trace[i] == 'B' ? -87 : -62);
        }
        bool allowed = state.auto_pending && !state.auto_request.lock &&
                       ble_monitor_can_write_auto(&state.auto_request, "unlock", NULL, NULL);
        errors += allowed != expected;
        ++cases;
        printf("%-10s expected=%d allowed=%d\n", trace, expected, allowed);
    }
    assert(feof(stdin) && cases > 0);
    printf("%d development cases: %d failed\n", cases, errors);
    return errors != 0;
}
