#include "dmcurl_internal.h"
#include <string.h>

/* DMCURL_WITH_DMTCP=OFF: there is no built-in platform. */
void dmcurl_net_platform(dmcurl_platform_t* platform)
{
    memset(platform, 0, sizeof(*platform));
}
