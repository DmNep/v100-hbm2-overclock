#include "hbm_fleet.h"
#include "hbm_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } \
} while (0)

#define UUID "GPU-0f1e2d3c-aaaa-bbbb-cccc-0123456789ab"

static void test_profile_round_trip(void)
{
    hbm_profile in = { UUID, 71, 0 }, out;
    char line[128];
    CHECK(!hbm_profile_format(&in, line, sizeof line));
    CHECK(!hbm_profile_parse(line, &out));
    CHECK(!strcmp(out.uuid, UUID) && out.ndiv == 71 && !out.failed);
    CHECK(!hbm_profile_parse(UUID " 68 failed\n", &out) && out.failed);
}

static void test_bad_lines_are_rejected(void)
{
    hbm_profile out;
    CHECK(hbm_profile_parse("", &out));
    CHECK(hbm_profile_parse("# comment\n", &out));
    CHECK(hbm_profile_parse(UUID " 200 ok\n", &out));
    CHECK(hbm_profile_parse(UUID " 71 maybe\n", &out));
    CHECK(hbm_profile_parse(UUID " 71 ok junk\n", &out));
    CHECK(hbm_profile_parse("GPU-;reboot 71 ok\n", &out));
}

static void test_put_replaces(void)
{
    static hbm_profiles set;
    CHECK(!hbm_profiles_put(&set, UUID, 71, 0));
    CHECK(!hbm_profiles_put(&set, UUID, 68, 1));
    CHECK(set.n == 1);
    CHECK(hbm_profiles_find(&set, UUID)->ndiv == 68);
    CHECK(hbm_profiles_put(&set, "nonsense", 68, 0));
}

static void test_default_target_stays_within_ten_percent(void)
{
    CHECK(hbm_default_target(65) == NDIV_DEFAULT_MAX);
    CHECK(hbm_default_target(60) == 66);
    CHECK(hbm_default_target(82) == 82); /* V100S: no headroom */
}

static void test_guard(void)
{
    hbm_health base = { 40, 1, 0, 1 }, now = base;
    CHECK(hbm_guard_judge(&base, &now, 80, 1) == HBM_GUARD_OK);
    now.temp = 81;
    CHECK(hbm_guard_judge(&base, &now, 80, 1) == HBM_GUARD_HOT);
    now = base;
    now.corrected = 2;
    CHECK(hbm_guard_judge(&base, &now, 80, 1) == HBM_GUARD_ECC);
    CHECK(hbm_guard_judge(&base, &now, 80, 0) == HBM_GUARD_OK);
    now = base;
    now.uncorrected = 1;
    CHECK(hbm_guard_judge(&base, &now, 80, 1) == HBM_GUARD_ECC);
    now = base;
    now.has_ecc = 0;
    CHECK(hbm_guard_judge(&base, &now, 80, 1) == HBM_GUARD_ECC_GONE);
}

int main(void)
{
    test_profile_round_trip();
    test_bad_lines_are_rejected();
    test_put_replaces();
    test_default_target_stays_within_ten_percent();
    test_guard();
    puts("fleet tests passed");
    return 0;
}
