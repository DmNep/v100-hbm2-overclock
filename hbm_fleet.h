/* Per-card profiles and the guard's rules. No OS or hardware access, so the
 * same code serves Linux and Windows. */
#ifndef HBM_FLEET_H
#define HBM_FLEET_H

#include <stddef.h>

#define HBM_UUID_LEN     64
#define HBM_MAX_PROFILES 64

typedef struct {
    char uuid[HBM_UUID_LEN];
    unsigned ndiv;  /* highest NDIV that passed the test */
    int failed;     /* the guard saw trouble: do not apply until re-tested */
} hbm_profile;

typedef struct {
    hbm_profile p[HBM_MAX_PROFILES];
    size_t n;
} hbm_profiles;

/* One line of the profile file: "UUID NDIV ok|failed". Returns 0, or -1 for
 * a line that is not a valid profile (empty lines and # comments included). */
int hbm_profile_parse(const char *line, hbm_profile *out);
int hbm_profile_format(const hbm_profile *p, char *buf, size_t len);

hbm_profile *hbm_profiles_find(hbm_profiles *set, const char *uuid);
/* Adds or replaces. Returns -1 if the set is full or the UUID is invalid. */
int hbm_profiles_put(hbm_profiles *set, const char *uuid, unsigned ndiv,
                     int failed);

/* Default ceiling and boost target: the highest NDIV within +10% of stock,
 * never above the hard limit and never below stock. */
unsigned hbm_default_target(unsigned stock_ndiv);

typedef struct {
    int temp;
    long long corrected, uncorrected;
    int has_ecc;
} hbm_health;

typedef enum {
    HBM_GUARD_OK = 0,
    HBM_GUARD_HOT,
    HBM_GUARD_ECC,       /* error counters grew since the baseline */
    HBM_GUARD_ECC_GONE,  /* ECC was required and its counters disappeared */
} hbm_verdict;

hbm_verdict hbm_guard_judge(const hbm_health *base, const hbm_health *now,
                            int max_temp, int require_ecc);
const char *hbm_verdict_text(hbm_verdict v);

#endif
