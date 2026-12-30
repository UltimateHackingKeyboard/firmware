#include "tests.h"
#include "timer.h"
#include "lufa/HIDClassCommon.h"
#include "secondary_role_driver.h"
#include "test_suite/test_input_machine.h"

// Each test sets the clock this long before the uint32 wrap-around, so its timeouts and delays cross the wrap.
// The warp itself is a jump of the clock; timestamps remembered before it are stale, not wrapped.
// A warm-up tap refreshes the stale USB report window estimate, which may hold the first report back by up to
// USB_REPORT_WINDOW_MAX_AHEAD_MS, and the settle delay lets that pass before the test proper.
#define SETTLE_MS 1400
#define WARMUP_MS 120
#define WRAP_IN_MS (WARMUP_MS + SETTLE_MS + 100)

static bool warpNearWrap(void) {
    uint32_t before = Timer_GetCurrentTime();
    Timer_WarpToWrapAround(WRAP_IN_MS);
    InputMachine_ShiftSchedule(Timer_GetCurrentTime() - before);
    return true;
}

#define WARP_NEAR_WRAP() \
    TEST_SET_ACTION("y", "y"), \
    TEST_CALL(warpNearWrap), \
    TEST_PRESS______("y"), \
    TEST_DELAY__(WARMUP_MS / 2), \
    TEST_RELEASE__U("y"), \
    TEST_DELAY__(WARMUP_MS / 2), \
    TEST_EXPECT__________("y"), \
    TEST_EXPECT__________(""), \
    TEST_DELAY__(SETTLE_MS)

// Press before the wrap, release after it
static const test_action_t test_tap_across_wrap[] = {
    TEST_SET_ACTION("u", "u"),
    WARP_NEAR_WRAP(),
    TEST_PRESS______("u"),
    TEST_DELAY__(200),
    TEST_EXPECT__________("u"),
    TEST_RELEASE__U("u"),
    TEST_DELAY__(60),
    TEST_EXPECT__________(""),
    TEST_END()
};

// First tap before the wrap, second after it; keystrokeDelay throttles reports across the wrap
static const test_action_t test_keystroke_delay_across_wrap[] = {
    TEST_SET_CONFIG("keystrokeDelay 20"),
    TEST_SET_ACTION("u", "u"),
    WARP_NEAR_WRAP(),
    TEST_PRESS______("u"),
    TEST_DELAY__(60),
    TEST_RELEASE__U("u"),
    TEST_DELAY__(60),
    TEST_PRESS______("u"),
    TEST_DELAY__(60),
    TEST_RELEASE__U("u"),
    TEST_DELAY__(60),
    TEST_EXPECT__________("u"),
    TEST_EXPECT__________(""),
    TEST_EXPECT__________("u"),
    TEST_EXPECT__________(""),
    TEST_END()
};

// Secondary role resolved by its timeout, which expires after the wrap
static const test_action_t test_secondary_role_timeout_across_wrap[] = {
    TEST_SET_CONFIG("secondaryRole.defaultStrategy advanced"),
    TEST_SET_CONFIG("secondaryRole.advanced.timeout 350"),
    TEST_SET_CONFIG("secondaryRole.advanced.timeoutAction secondary"),
    TEST_SET_SECONDARY_ROLE("u", HID_KEYBOARD_SC_U, SecondaryRole_LeftShift),
    WARP_NEAR_WRAP(),
    TEST_PRESS______("u"),
    TEST_DELAY__(500),
    TEST_EXPECT__________("LS"),
    TEST_RELEASE__U("u"),
    TEST_DELAY__(60),
    TEST_EXPECT__________(""),
    TEST_END()
};

// Macro sleeps from before the wrap until after it
static const test_action_t test_macro_delay_across_wrap[] = {
    TEST_SET_MACRO("u", "delayUntil 300\n"
                        "tapKey n"),
    WARP_NEAR_WRAP(),
    TEST_PRESS______("u"),
    TEST_DELAY__(60),
    TEST_RELEASE__U("u"),
    TEST_DELAY__(400),
    TEST_EXPECT__________("n"),
    TEST_EXPECT__________(""),
    TEST_END()
};

static const test_t clock_wrap_tests[] = {
    { .name = "tap_across_wrap", .actions = test_tap_across_wrap },
    { .name = "keystroke_delay_across_wrap", .actions = test_keystroke_delay_across_wrap },
    { .name = "secondary_role_timeout_across_wrap", .actions = test_secondary_role_timeout_across_wrap },
    { .name = "macro_delay_across_wrap", .actions = test_macro_delay_across_wrap },
};

const test_module_t TestModule_ClockWrap = {
    .name = "ClockWrap",
    .tests = clock_wrap_tests,
    .testCount = sizeof(clock_wrap_tests) / sizeof(clock_wrap_tests[0])
};
