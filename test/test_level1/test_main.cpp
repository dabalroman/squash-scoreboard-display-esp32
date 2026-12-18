// The level-1 branches of the squash / sport tests (#756, spec 21.0). native_v1 / native_v2 build
// at level 2, so those branches are dead there; this suite runs them in native_v2_l1 only.
// The tests live in test_garmin_views (their level-2 halves run there); reused, not copied.
#define main garmin_views_main
#include "../test_garmin_views/test_main.cpp"
#undef main

int main(int, char **) {
    static_assert(Board::IS_LEVEL1, "run this suite in native_v2_l1");
    UNITY_BEGIN();
    RUN_TEST(test_level1_keys_and_steps);
    RUN_TEST(test_level1_next_pair_round_robin);
    RUN_TEST(test_level1_sports);
    RUN_TEST(test_level1_keys_through_the_squash_mode);
    RUN_TEST(test_level1_final_playing);
    RUN_TEST(test_level1_screen_free);
    return UNITY_END();
}
