// The level-1 command parse of the link (#756, spec 21.0); see test_level1 for why it is a
// separate env. Reuses test_garmin_link's helpers.
#define main garmin_link_main
#include "../test_garmin_link/test_main.cpp"
#undef main

int main() {
    static_assert(Board::IS_LEVEL1, "run this suite in native_v2_l1");
    UNITY_BEGIN();
    RUN_TEST(test_commands_at_the_build_level);
    return UNITY_END();
}
