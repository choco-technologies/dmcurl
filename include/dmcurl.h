#ifndef DMCURL_H
#define DMCURL_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "dmod_types.h"
#include "dmcurl_defs.h"

/**
 * dmcurl - a libcurl-style "easy" interface on top of dmhttp.
 *
 * dmf-get (and anything else written against libcurl) can run on DMOD with
 * the same code: include "dmcurl_compat.h" and the curl_easy_* names resolve
 * to the functions below. The HTTP/HTTPS engine is dmhttp (framing, redirects,
 * deadlines, verified TLS through dmtls); dmcurl adds only the blocking
 * driver loop, the option/info handling and the platform glue.
 *
 * Supported options (DMCURLOPT_*): URL, WRITEFUNCTION, WRITEDATA, FOLLOWLOCATION,
 * MAXREDIRS, TIMEOUT, FAILONERROR and CAINFO. USERAGENT, NOPROGRESS, NOSIGNAL and
 * CONNECTTIMEOUT are accepted and ignored (dmhttp sends fixed request headers).
 * Info: DMCURLINFO_RESPONSE_CODE.
 */

/** Opaque easy handle. */
typedef struct dmcurl_easy* dmcurl_easy_t;

/** Result codes. The numbers are libcurl's CURLcode values. */
typedef enum
{
    DMCURLE_OK                      = 0,
    DMCURLE_UNSUPPORTED_PROTOCOL    = 1,
    DMCURLE_FAILED_INIT             = 2,
    DMCURLE_URL_MALFORMAT           = 3,
    DMCURLE_COULDNT_CONNECT         = 7,
    DMCURLE_PARTIAL_FILE            = 18,
    DMCURLE_HTTP_RETURNED_ERROR     = 22,
    DMCURLE_WRITE_ERROR             = 23,
    DMCURLE_OUT_OF_MEMORY           = 27,
    DMCURLE_OPERATION_TIMEDOUT      = 28,
    DMCURLE_SSL_CONNECT_ERROR       = 35,
    DMCURLE_ABORTED_BY_CALLBACK     = 42,
    DMCURLE_BAD_FUNCTION_ARGUMENT   = 43,
    DMCURLE_TOO_MANY_REDIRECTS      = 47,
    DMCURLE_UNKNOWN_OPTION          = 48,
    DMCURLE_SEND_ERROR              = 55,
    DMCURLE_RECV_ERROR              = 56,
    DMCURLE_PEER_FAILED_VERIFICATION = 60,
} dmcurl_code_t;

/** Options. The numbers are libcurl's CURLoption values. */
typedef enum
{
    DMCURLOPT_WRITEDATA       = 10001, /**< void*: passed to the write function */
    DMCURLOPT_URL             = 10002, /**< const char*: copied */
    DMCURLOPT_USERAGENT       = 10018, /**< accepted, ignored */
    DMCURLOPT_CAINFO          = 10065, /**< const char*: path of a PEM bundle, copied */
    DMCURLOPT_TIMEOUT         = 13,    /**< long: whole transfer, seconds (default 300) */
    DMCURLOPT_NOPROGRESS      = 43,    /**< accepted, ignored */
    DMCURLOPT_FAILONERROR     = 45,    /**< long: fail on HTTP status >= 400 */
    DMCURLOPT_FOLLOWLOCATION  = 52,    /**< long: follow HTTP redirects */
    DMCURLOPT_MAXREDIRS       = 68,    /**< long: redirect limit (capped to 16) */
    DMCURLOPT_CONNECTTIMEOUT  = 78,    /**< accepted, ignored */
    DMCURLOPT_NOSIGNAL        = 99,    /**< accepted, ignored */
    DMCURLOPT_WRITEFUNCTION   = 20011, /**< size_t (*)(void* data, size_t size, size_t nmemb, void* user) */
} dmcurl_option_t;

/** Information for dmcurl_easy_getinfo(). */
typedef enum
{
    DMCURLINFO_RESPONSE_CODE  = 0x200002, /**< long*: the final HTTP status */
} dmcurl_info_t;

/** Write callback: returns the number of bytes handled; anything else aborts the transfer. */
typedef size_t (*dmcurl_write_fn)(void* data, size_t size, size_t nmemb, void* user);

/**
 * Results of the platform callbacks. The numbers are dmtls's dmtls_result_t,
 * so a platform written against dmhttp's connector contract returns them as is.
 */
#define DMCURL_IO_OK          0   /**< progress made (or the operation is complete) */
#define DMCURL_IO_WANT_READ   1   /**< no progress; retry once the adapter is readable */
#define DMCURL_IO_WANT_WRITE  2   /**< no progress; retry once the adapter is writable */
#define DMCURL_IO_ERROR     (-8)  /**< the transport failed */

/**
 * What dmcurl needs from the system to move bytes.
 *
 * The built-in platform (dmtcp + dmdns + dmrng + dmosi) is compiled in unless
 * the module was built with DMCURL_WITH_DMTCP=OFF; dmcurl_set_platform()
 * replaces it, which is how the host tests run the same core over BSD sockets.
 *
 * `open`, `close`, `send` and `receive` are dmhttp's connector contract (see
 * dmhttp's docs/api.md) with the adapter returned by `adapter_create` as the
 * first argument:
 *  - open(adapter, host, port) starts or advances name resolution and the TCP
 *    connect; DMCURL_IO_OK once connected. It is repeated after WANT_*.
 *  - close(adapter) cancels pending work and releases the stream; it is called
 *    once per attempted open, and a redirect may open the same adapter again.
 *  - send/receive never block: OK reports a positive byte count (receive OK
 *    with 0 bytes is EOF), WANT_* reports no progress.
 *  - wait(adapter, for_write, timeout_ms) blocks until the adapter can make
 *    progress in that direction or the timeout elapses: 0 = ready or timed out
 *    (dmcurl re-checks its own deadline), negative = the adapter failed.
 *
 * Callbacks stored in this structure must be GOT-safe in a module (see
 * DMOD_GLOBAL_POINTER). `entropy` fills the buffer with strong entropy and
 * returns 0; it is only used for HTTPS and may be NULL for an HTTP-only platform.
 */
typedef struct
{
    void* (*adapter_create)(void* user);
    void  (*adapter_destroy)(void* adapter);
    int   (*open)(void* adapter, const char* host, uint16_t port);
    void  (*close)(void* adapter);
    int   (*send)(void* adapter, const uint8_t* data, size_t size, size_t* sent);
    int   (*receive)(void* adapter, uint8_t* data, size_t capacity, size_t* received);
    int   (*wait)(void* adapter, bool for_write, uint32_t timeout_ms);
    int   (*entropy)(void* user, uint8_t* data, size_t size);
    void* user;
} dmcurl_platform_t;

/** Library lifecycle. libcurl-compatible: init may be called any number of times. */
dmod_dmcurl_api(1.0, int,  _global_init,    ( void ));
dmod_dmcurl_api(1.0, void, _global_cleanup, ( void ));

/**
 * Replace the platform. NULL restores the built-in one. The structure is copied.
 * Returns 0, or DMCURLE_BAD_FUNCTION_ARGUMENT if a required callback is missing,
 * or DMCURLE_FAILED_INIT while a transfer is running. Changing the platform
 * drops the cached TLS configuration.
 */
dmod_dmcurl_api(1.0, int, _set_platform, ( const dmcurl_platform_t* platform ));

/** Create an easy handle (NULL on allocation failure). */
dmod_dmcurl_api(1.0, dmcurl_easy_t, _easy_init, ( void ));

/** Destroy a handle. Safe with NULL. */
dmod_dmcurl_api(1.0, void, _easy_cleanup, ( dmcurl_easy_t handle ));

/** Reset every option to its default. */
dmod_dmcurl_api(1.0, void, _easy_reset, ( dmcurl_easy_t handle ));

/**
 * Set an option. `value` carries a long, a pointer or a function pointer
 * (uintptr_t holds all of them on every DMOD target); dmcurl_compat.h's
 * curl_easy_setopt() casts for you.
 */
dmod_dmcurl_api(1.0, int, _easy_setopt, ( dmcurl_easy_t handle, int option, uintptr_t value ));

/** Read information about the last transfer; `out` points at the type documented for `info`. */
dmod_dmcurl_api(1.0, int, _easy_getinfo, ( dmcurl_easy_t handle, int info, void* out ));

/** Run the transfer, blocking until it finishes, fails or times out. */
dmod_dmcurl_api(1.0, int, _easy_perform, ( dmcurl_easy_t handle ));

/** Static, human readable description of a result code. */
dmod_dmcurl_api(1.0, const char*, _easy_strerror, ( int code ));

#endif /* DMCURL_H */
