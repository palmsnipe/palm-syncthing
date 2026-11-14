#include "retention.h"

int retention_keep(Retention *policy, uint32_t timestamp)
{
    const uint32_t day = UINT32_C(86400);
    if (policy->mode == VERSIONING_OFF) return 1;
    if (policy->mode == VERSIONING_TRASH) return timestamp == policy->newest;
    if (policy->mode == VERSIONING_SIMPLE) {
        int keep = policy->count <= policy->keep;
        if (policy->count) --policy->count;
        return keep;
    }
    const uint32_t age = policy->now > timestamp ? policy->now - timestamp : 0;
    if (age > 365 * day) return 0;
    uint32_t step = age < 3600 ? 30 : age < day ? 3600 : age < 30 * day ? day : 7 * day;
    if (policy->last_kept && timestamp - policy->last_kept < step) return 0;
    policy->last_kept = timestamp;
    return 1;
}
