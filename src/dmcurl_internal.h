#ifndef DMCURL_INTERNAL_H
#define DMCURL_INTERNAL_H

#include "dmcurl.h"

/* Where the CA bundle is read from when DMCURLOPT_CAINFO is not set. */
#ifndef DMCURL_DEFAULT_CA_FILE
#define DMCURL_DEFAULT_CA_FILE "/etc/ssl/cert.pem"
#endif

/**
 * Fill `platform` with the built-in platform (dmtcp + dmdns + dmrng + dmosi),
 * or zero it when the module was built without DMCURL_WITH_DMTCP, in which
 * case the application must call dmcurl_set_platform() before the first transfer.
 */
void dmcurl_net_platform(dmcurl_platform_t* platform);

#endif /* DMCURL_INTERNAL_H */
