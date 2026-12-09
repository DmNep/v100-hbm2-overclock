#include "hbm_fleet.h"
#include "hbm_core.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

/* nvidia-smi prints "GPU-xxxxxxxx-...". */
static int valid_uuid(const char *s)
{
    size_t n = strlen(s);
    if (n < 5 || n >= HBM_UUID_LEN || strncmp(s, "GPU-", 4))
        return 0;
    for (size_t i = 4; i < n; i++)
        if (!isxdigit((unsigned char)s[i]) && s[i] != '-')
            return 0;
    return 1;
}

int hbm_profile_parse(const char *line, hbm_profile *out)
{
    char uuid[HBM_UUID_LEN], state[8], extra;
    unsigned ndiv;
    if (sscanf(line, " %63s %u %7s %c", uuid, &ndiv, state, &extra) != 3)
        return -1;
    if (!valid_uuid(uuid) || ndiv < 60 || ndiv > NDIV_HARD_MAX)
        return -1;
    if (strcmp(state, "ok") && strcmp(state, "failed"))
        return -1;
    strcpy(out->uuid, uuid);
    out->ndiv = ndiv;
    out->failed = state[0] == 'f';
    return 0;
}

int hbm_profile_format(const hbm_profile *p, char *buf, size_t len)
{
    int n = snprintf(buf, len, "%s %u %s\n", p->uuid, p->ndiv,
                     p->failed ? "failed" : "ok");
    return n > 0 && (size_t)n < len ? 0 : -1;
}

hbm_profile *hbm_profiles_find(hbm_profiles *set, const char *uuid)
{
    for (size_t i = 0; i < set->n; i++)
        if (!strcmp(set->p[i].uuid, uuid))
            return &set->p[i];
    return NULL;
}

int hbm_profiles_put(hbm_profiles *set, const char *uuid, unsigned ndiv,
                     int failed)
{
    if (!valid_uuid(uuid))
        return -1;
    hbm_profile *p = hbm_profiles_find(set, uuid);
    if (!p) {
        if (set->n == HBM_MAX_PROFILES)
            return -1;
        p = &set->p[set->n++];
        strcpy(p->uuid, uuid);
    }
    p->ndiv = ndiv;
    p->failed = failed;
    return 0;
}

unsigned hbm_default_target(unsigned stock_ndiv)
{
    unsigned t = stock_ndiv * 11 / 10;
    if (t > NDIV_HARD_MAX)
        t = NDIV_HARD_MAX;
    return t < stock_ndiv ? stock_ndiv : t;
}

hbm_verdict hbm_guard_judge(const hbm_health *base, const hbm_health *now,
                            int max_temp, int require_ecc)
{
    if (now->temp > max_temp)
        return HBM_GUARD_HOT;
    if (require_ecc) {
        if (!now->has_ecc || !base->has_ecc)
            return HBM_GUARD_ECC_GONE;
        if (now->corrected > base->corrected ||
            now->uncorrected > base->uncorrected)
            return HBM_GUARD_ECC;
    }
    return HBM_GUARD_OK;
}

const char *hbm_verdict_text(hbm_verdict v)
{
    switch (v) {
    case HBM_GUARD_OK:       return "healthy";
    case HBM_GUARD_HOT:      return "HBM above the temperature limit";
    case HBM_GUARD_ECC:      return "new ECC errors";
    case HBM_GUARD_ECC_GONE: return "no ECC counters";
    }
    return "unknown";
}
