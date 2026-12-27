#include "../main/light_policy.h"
#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)

// Freestanding host executable: returns the failed source line, or zero.
int mainCRTStartup(void)
{
    CHECK(light_is_on(true, 216)); // Nominal 7k with the bathroom light on.
    CHECK(light_is_on(true, 446));
    CHECK(light_is_on(true, 600));
    CHECK(!light_is_on(true, 601));
    CHECK(!light_is_on(true, 1229));
    CHECK(!light_is_on(true, 1545)); // Nominal 88k in hallway light.
    CHECK(!light_is_on(true, 2301));
    CHECK(!light_is_on(false, 216)); // Stale bright reading on ADC failure.
    CHECK(!light_is_on(true, -1));
    CHECK(light_is_on(true, 216)); // No hysteresis or stored dark state.
    return 0;
}
