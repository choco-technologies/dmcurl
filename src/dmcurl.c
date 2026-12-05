#define DMOD_ENABLE_REGISTRATION ON
#include "dmod.h"
#include "dmcurl.h"
#include "dmcurl_internal.h"
#include "dmhttp.h"
#include "dmosi.h"
#include <string.h>

/* dmhttp insists on a finite deadline; libcurl's default is "none". */
#define DMCURL_DEFAULT_TIMEOUT_S    300u
#define DMCURL_MAX_TIMEOUT_S        (INT32_MAX / 1000u)
#define DMCURL_MAX_REDIRECTS        16u
#define DMCURL_READ_BLOCK           1024u
#define DMCURL_CA_MAX_BYTES         (1024u * 1024u)
#define DMCURL_TLS_HEAP_LIMIT       (512u * 1024u)

struct dmcurl_easy
{
    char*           url;
    char*           cainfo;
    dmcurl_write_fn write_function;
    void*           write_data;
    long            timeout_s;
    long            follow_location;
    long            max_redirects;
    long            fail_on_error;
    long            response_code;
    bool            busy;
};

/* One platform for the whole library; transfers only read it. */
static dmcurl_platform_t g_platform;
static bool              g_platform_set;
static int               g_running;     /* transfers in flight, guards set_platform */

#ifndef DMCURL_WITHOUT_TLS
static bool              g_tls_ready;
static dmtls_config_t    g_tls_config;
static char*             g_tls_config_path;
#endif

/* ---------------------------------------------------------------------------
 *  Platform trampolines: dmhttp's connector contract on top of dmcurl_platform_t
 * ------------------------------------------------------------------------- */

static dmtls_result_t tramp_open(void* adapter, const char* host, uint16_t port)
{
    return (dmtls_result_t)g_platform.open(adapter, host, port);
}

static void tramp_close(void* adapter)
{
    g_platform.close(adapter);
}

static dmtls_result_t tramp_send(void* adapter, const uint8_t* data, size_t size, size_t* sent)
{
    return (dmtls_result_t)g_platform.send(adapter, data, size, sent);
}

static dmtls_result_t tramp_receive(void* adapter, uint8_t* data, size_t capacity, size_t* received)
{
    return (dmtls_result_t)g_platform.receive(adapter, data, capacity, received);
}

/* The pointers a module hands to another module live in the GOT. */
static dmhttp_open_fn  const volatile open_cb    DMOD_GLOBAL_POINTER = tramp_open;
static dmhttp_close_fn const volatile close_cb   DMOD_GLOBAL_POINTER = tramp_close;
static dmtls_send_fn   const volatile send_cb    DMOD_GLOBAL_POINTER = tramp_send;
static dmtls_recv_fn   const volatile receive_cb DMOD_GLOBAL_POINTER = tramp_receive;

/* ---------------------------------------------------------------------------
 *  Helpers
 * ------------------------------------------------------------------------- */

static char* duplicate_string(const char* text)
{
    size_t length = strlen(text) + 1;
    char* copy = Dmod_Malloc(length);
    if (copy != NULL)
    {
        memcpy(copy, text, length);
    }
    return copy;
}

static void set_defaults(struct dmcurl_easy* easy)
{
    Dmod_Free(easy->url);
    Dmod_Free(easy->cainfo);
    memset(easy, 0, sizeof(*easy));
    easy->timeout_s     = DMCURL_DEFAULT_TIMEOUT_S;
    easy->max_redirects = DMCURL_MAX_REDIRECTS;
}

static int platform_is_complete(const dmcurl_platform_t* platform)
{
    return platform->adapter_create != NULL && platform->adapter_destroy != NULL
        && platform->open != NULL && platform->close != NULL
        && platform->send != NULL && platform->receive != NULL
        && platform->wait != NULL;
}

static bool url_is_https(const char* url)
{
    return strncmp(url, "https://", 8) == 0 || strncmp(url, "HTTPS://", 8) == 0;
}

static int map_http_error(const dmhttp_response_t* response, dmhttp_result_t result)
{
    switch (result)
    {
        case DMHTTP_ERR_ARGUMENT:  return DMCURLE_BAD_FUNCTION_ARGUMENT;
        case DMHTTP_ERR_MEMORY:    return DMCURLE_OUT_OF_MEMORY;
        case DMHTTP_ERR_URL:       return DMCURLE_URL_MALFORMAT;
        case DMHTTP_ERR_TIMEOUT:   return DMCURLE_OPERATION_TIMEDOUT;
        case DMHTTP_ERR_CANCELLED: return DMCURLE_ABORTED_BY_CALLBACK;
        case DMHTTP_ERR_REDIRECT:  return DMCURLE_TOO_MANY_REDIRECTS;
        case DMHTTP_ERR_TRUNCATED: return DMCURLE_PARTIAL_FILE;
        case DMHTTP_ERR_TRANSPORT:
            /* No status line yet: we never got a connection. */
            return response->status_code == 0 ? DMCURLE_COULDNT_CONNECT : DMCURLE_RECV_ERROR;
        case DMHTTP_ERR_TLS:
            if (response->verification_flags != 0 || response->tls_error == DMTLS_ERR_CERTIFICATE
                || response->tls_error == DMTLS_ERR_TIME)
            {
                return DMCURLE_PEER_FAILED_VERIFICATION;
            }
            if (response->tls_error == DMTLS_ERR_TIMEOUT)
            {
                return DMCURLE_OPERATION_TIMEDOUT;
            }
            return DMCURLE_SSL_CONNECT_ERROR;
        case DMHTTP_ERR_STATE:
        case DMHTTP_ERR_PROTOCOL:
        case DMHTTP_ERR_LIMIT:
        default:
            return DMCURLE_RECV_ERROR;
    }
}

/* ---------------------------------------------------------------------------
 *  TLS: one lazily created, cached trust configuration
 * ------------------------------------------------------------------------- */

#ifndef DMCURL_WITHOUT_TLS

static void tls_config_drop(void)
{
    if (g_tls_config != NULL)
    {
        dmtls_config_destroy(g_tls_config);
        g_tls_config = NULL;
    }
    Dmod_Free(g_tls_config_path);
    g_tls_config_path = NULL;
}

static uint8_t* read_whole_file(const char* path, size_t* size)
{
    void* file = Dmod_FileOpen(path, "rb");
    if (file == NULL)
    {
        return NULL;
    }
    size_t capacity = 16384;
    size_t used = 0;
    uint8_t* data = Dmod_Malloc(capacity);
    bool more = data != NULL;
    while (more)
    {
        size_t got = Dmod_FileRead(data + used, 1, capacity - used, file);
        used += got;
        more = got != 0 && used < DMCURL_CA_MAX_BYTES;
        if (more && used == capacity)
        {
            uint8_t* bigger = Dmod_Realloc(data, capacity * 2);
            if (bigger == NULL)
            {
                Dmod_Free(data);
                data = NULL;
                more = false;
            }
            else
            {
                data = bigger;
                capacity *= 2;
            }
        }
    }
    Dmod_FileClose(file);
    if (data != NULL && used == 0)
    {
        Dmod_Free(data);
        data = NULL;
    }
    *size = used;
    return data;
}

/* Returns DMCURLE_OK and the (cached) configuration for `ca_path`. */
static int tls_config_get(const char* ca_path, dmtls_config_t* config)
{
    if (g_platform.entropy == NULL)
    {
        return DMCURLE_UNSUPPORTED_PROTOCOL;
    }
    if (!g_tls_ready)
    {
        dmtls_platform_t platform;
        memset(&platform, 0, sizeof(platform));
        platform.entropy         = g_platform.entropy;
        platform.user            = g_platform.user;
        platform.heap_limit      = DMCURL_TLS_HEAP_LIMIT;
        platform.max_connections = 1;
        if (dmtls_initialize(&platform) != DMTLS_OK)
        {
            return DMCURLE_SSL_CONNECT_ERROR;
        }
        g_tls_ready = true;
    }
    if (g_tls_config != NULL && strcmp(g_tls_config_path, ca_path) == 0)
    {
        *config = g_tls_config;
        return DMCURLE_OK;
    }
    tls_config_drop();

    size_t size = 0;
    uint8_t* ca = read_whole_file(ca_path, &size);
    if (ca == NULL)
    {
        DMOD_LOG_ERROR("dmcurl: cannot read the CA bundle %s\n", ca_path);
        return DMCURLE_PEER_FAILED_VERIFICATION;
    }
    dmtls_result_t result = dmtls_config_create(ca, size, &g_tls_config);
    Dmod_Free(ca);
    if (result != DMTLS_OK)
    {
        g_tls_config = NULL;
        return DMCURLE_PEER_FAILED_VERIFICATION;
    }
    g_tls_config_path = duplicate_string(ca_path);
    if (g_tls_config_path == NULL)
    {
        tls_config_drop();
        return DMCURLE_OUT_OF_MEMORY;
    }
    *config = g_tls_config;
    return DMCURLE_OK;
}

#endif /* DMCURL_WITHOUT_TLS */

/* ---------------------------------------------------------------------------
 *  Lifecycle
 * ------------------------------------------------------------------------- */

dmod_dmcurl_api_declaration(1.0, int, _global_init, ( void ))
{
    if (!g_platform_set)
    {
        dmcurl_net_platform(&g_platform);
        g_platform_set = true;
    }
    return DMCURLE_OK;
}

dmod_dmcurl_api_declaration(1.0, void, _global_cleanup, ( void ))
{
    if (g_running != 0)
    {
        return;
    }
#ifndef DMCURL_WITHOUT_TLS
    tls_config_drop();
    if (g_tls_ready)
    {
        dmtls_shutdown();
        g_tls_ready = false;
    }
#endif
}

dmod_dmcurl_api_declaration(1.0, int, _set_platform, ( const dmcurl_platform_t* platform ))
{
    if (g_running != 0)
    {
        return DMCURLE_FAILED_INIT;
    }
    if (platform != NULL && !platform_is_complete(platform))
    {
        return DMCURLE_BAD_FUNCTION_ARGUMENT;
    }
#ifndef DMCURL_WITHOUT_TLS
    tls_config_drop();
    if (g_tls_ready)
    {
        dmtls_shutdown();
        g_tls_ready = false;
    }
#endif
    memset(&g_platform, 0, sizeof(g_platform));
    g_platform_set = platform != NULL;
    if (platform != NULL)
    {
        g_platform = *platform;
    }
    else
    {
        dmcurl_net_platform(&g_platform);
        g_platform_set = true;
    }
    return DMCURLE_OK;
}

/* ---------------------------------------------------------------------------
 *  Easy handle
 * ------------------------------------------------------------------------- */

dmod_dmcurl_api_declaration(1.0, dmcurl_easy_t, _easy_init, ( void ))
{
    dmcurl_global_init();
    struct dmcurl_easy* easy = Dmod_Malloc(sizeof(*easy));
    if (easy != NULL)
    {
        memset(easy, 0, sizeof(*easy));
        set_defaults(easy);
    }
    return easy;
}

dmod_dmcurl_api_declaration(1.0, void, _easy_cleanup, ( dmcurl_easy_t handle ))
{
    if (handle == NULL || handle->busy)
    {
        return;
    }
    Dmod_Free(handle->url);
    Dmod_Free(handle->cainfo);
    Dmod_Free(handle);
}

dmod_dmcurl_api_declaration(1.0, void, _easy_reset, ( dmcurl_easy_t handle ))
{
    if (handle != NULL && !handle->busy)
    {
        set_defaults(handle);
    }
}

static int replace_string(char** target, uintptr_t value)
{
    const char* text = (const char*)value;
    if (text == NULL)
    {
        Dmod_Free(*target);
        *target = NULL;
        return DMCURLE_OK;
    }
    char* copy = duplicate_string(text);
    if (copy == NULL)
    {
        return DMCURLE_OUT_OF_MEMORY;
    }
    Dmod_Free(*target);
    *target = copy;
    return DMCURLE_OK;
}

dmod_dmcurl_api_declaration(1.0, int, _easy_setopt, ( dmcurl_easy_t handle, int option, uintptr_t value ))
{
    if (handle == NULL || handle->busy)
    {
        return DMCURLE_BAD_FUNCTION_ARGUMENT;
    }
    switch (option)
    {
        case DMCURLOPT_URL:            return replace_string(&handle->url, value);
        case DMCURLOPT_CAINFO:         return replace_string(&handle->cainfo, value);
        case DMCURLOPT_WRITEDATA:      handle->write_data = (void*)value; return DMCURLE_OK;
        case DMCURLOPT_WRITEFUNCTION:  handle->write_function = (dmcurl_write_fn)value; return DMCURLE_OK;
        case DMCURLOPT_TIMEOUT:
            if ((long)value < 0)
            {
                return DMCURLE_BAD_FUNCTION_ARGUMENT;
            }
            handle->timeout_s = (long)value;
            return DMCURLE_OK;
        case DMCURLOPT_FOLLOWLOCATION: handle->follow_location = (long)value != 0; return DMCURLE_OK;
        case DMCURLOPT_FAILONERROR:    handle->fail_on_error = (long)value != 0; return DMCURLE_OK;
        case DMCURLOPT_MAXREDIRS:
            /* libcurl: -1 = unlimited, which dmhttp cannot do; take its maximum. */
            handle->max_redirects = ((long)value < 0 || (unsigned long)value > DMCURL_MAX_REDIRECTS)
                                        ? (long)DMCURL_MAX_REDIRECTS : (long)value;
            return DMCURLE_OK;
        case DMCURLOPT_USERAGENT:
        case DMCURLOPT_NOPROGRESS:
        case DMCURLOPT_CONNECTTIMEOUT:
        case DMCURLOPT_NOSIGNAL:
            return DMCURLE_OK;
        default:
            return DMCURLE_UNKNOWN_OPTION;
    }
}

dmod_dmcurl_api_declaration(1.0, int, _easy_getinfo, ( dmcurl_easy_t handle, int info, void* out ))
{
    if (handle == NULL || out == NULL)
    {
        return DMCURLE_BAD_FUNCTION_ARGUMENT;
    }
    if (info == DMCURLINFO_RESPONSE_CODE)
    {
        *(long*)out = handle->response_code;
        return DMCURLE_OK;
    }
    return DMCURLE_UNKNOWN_OPTION;
}

dmod_dmcurl_api_declaration(1.0, const char*, _easy_strerror, ( int code ))
{
    switch (code)
    {
        case DMCURLE_OK:                       return "No error";
        case DMCURLE_UNSUPPORTED_PROTOCOL:     return "Unsupported protocol";
        case DMCURLE_FAILED_INIT:              return "Failed initialization";
        case DMCURLE_URL_MALFORMAT:            return "URL using bad/illegal format or missing URL";
        case DMCURLE_COULDNT_CONNECT:          return "Could not connect to server";
        case DMCURLE_PARTIAL_FILE:             return "Transferred a partial file";
        case DMCURLE_HTTP_RETURNED_ERROR:      return "HTTP response code said error";
        case DMCURLE_WRITE_ERROR:              return "Failed writing received data";
        case DMCURLE_OUT_OF_MEMORY:            return "Out of memory";
        case DMCURLE_OPERATION_TIMEDOUT:       return "Timeout was reached";
        case DMCURLE_SSL_CONNECT_ERROR:        return "SSL connect error";
        case DMCURLE_ABORTED_BY_CALLBACK:      return "Operation was aborted by an application callback";
        case DMCURLE_BAD_FUNCTION_ARGUMENT:    return "A libcurl function was given a bad argument";
        case DMCURLE_TOO_MANY_REDIRECTS:       return "Number of redirects hit maximum amount";
        case DMCURLE_UNKNOWN_OPTION:           return "An unknown option was passed in to libcurl";
        case DMCURLE_SEND_ERROR:               return "Failed sending data to the peer";
        case DMCURLE_RECV_ERROR:               return "Failure when receiving data from the peer";
        case DMCURLE_PEER_FAILED_VERIFICATION: return "SSL peer certificate or SSH remote key was not OK";
        default:                               return "Unknown error";
    }
}

/* ---------------------------------------------------------------------------
 *  Transfer
 * ------------------------------------------------------------------------- */

static uint32_t remaining_ms(uint32_t started, uint32_t timeout_ms)
{
    uint32_t elapsed = dmosi_get_tick_count() - started;
    return elapsed >= timeout_ms ? 0u : timeout_ms - elapsed;
}

/* Drives one dmhttp request to its end. `adapter` is owned by the caller. */
static int run_request(struct dmcurl_easy* easy, void* adapter, dmtls_config_t tls_config)
{
    long seconds = easy->timeout_s == 0 ? (long)DMCURL_DEFAULT_TIMEOUT_S : easy->timeout_s;
    if (seconds > (long)DMCURL_MAX_TIMEOUT_S)
    {
        seconds = (long)DMCURL_MAX_TIMEOUT_S;
    }
    uint32_t timeout_ms = (uint32_t)seconds * 1000u;

    dmhttp_options_t options;
    memset(&options, 0, sizeof(options));
    options.transport.open           = open_cb;
    options.transport.close          = close_cb;
    options.transport.stream.send    = send_cb;
    options.transport.stream.receive = receive_cb;
    options.transport.stream.user    = adapter;
    options.tls_config               = tls_config;
    options.method                   = DMHTTP_GET;
    options.timeout_ms               = timeout_ms;
    options.max_redirects            = easy->follow_location ? (uint32_t)easy->max_redirects : 0u;

    dmhttp_t request = NULL;
    dmhttp_result_t result = dmhttp_create(easy->url, &options, &request);
    if (result != DMHTTP_OK)
    {
        dmhttp_response_t none;
        memset(&none, 0, sizeof(none));
        return map_http_error(&none, result);
    }

    int code = DMCURLE_OK;
    bool headers = false;
    uint32_t started = dmosi_get_tick_count();
    result = DMHTTP_OK;
    while (result >= 0 && result != DMHTTP_DONE)
    {
        if (!headers)
        {
            result = dmhttp_step(request);
            if (result == DMHTTP_OK)
            {
                dmhttp_response_t response;
                dmhttp_response(request, &response);
                easy->response_code = (long)response.status_code;
                headers = true;
                if (easy->fail_on_error && response.status_code >= 400)
                {
                    code = DMCURLE_HTTP_RETURNED_ERROR;
                    result = DMHTTP_DONE;
                }
            }
        }
        else
        {
            uint8_t block[DMCURL_READ_BLOCK];
            size_t received = 0;
            result = dmhttp_read(request, block, sizeof(block), &received);
            if (received != 0 && easy->write_function != NULL
                && easy->write_function(block, 1, received, easy->write_data) != received)
            {
                code = DMCURLE_WRITE_ERROR;
                result = DMHTTP_DONE;
            }
        }
        if (result == DMHTTP_WANT_READ || result == DMHTTP_WANT_WRITE)
        {
            int waited = g_platform.wait(adapter, result == DMHTTP_WANT_WRITE,
                                         remaining_ms(started, timeout_ms));
            if (waited < 0)
            {
                result = DMHTTP_ERR_TRANSPORT;
            }
        }
    }

    if (code == DMCURLE_OK && result != DMHTTP_DONE)
    {
        dmhttp_response_t response;
        dmhttp_response(request, &response);
        easy->response_code = (long)response.status_code;
        code = map_http_error(&response, result);
    }
    dmhttp_destroy(request);
    return code;
}

dmod_dmcurl_api_declaration(1.0, int, _easy_perform, ( dmcurl_easy_t handle ))
{
    if (handle == NULL || handle->busy)
    {
        return DMCURLE_BAD_FUNCTION_ARGUMENT;
    }
    if (handle->url == NULL || handle->url[0] == '\0')
    {
        return DMCURLE_URL_MALFORMAT;
    }
    dmcurl_global_init();
    if (!platform_is_complete(&g_platform))
    {
        return DMCURLE_FAILED_INIT;
    }

    dmtls_config_t tls_config = NULL;
    if (url_is_https(handle->url))
    {
#ifdef DMCURL_WITHOUT_TLS
        return DMCURLE_UNSUPPORTED_PROTOCOL;
#else
        int tls = tls_config_get(handle->cainfo != NULL ? handle->cainfo : DMCURL_DEFAULT_CA_FILE,
                                 &tls_config);
        if (tls != DMCURLE_OK)
        {
            return tls;
        }
#endif
    }

    handle->response_code = 0;
    void* adapter = g_platform.adapter_create(g_platform.user);
    if (adapter == NULL)
    {
        return DMCURLE_OUT_OF_MEMORY;
    }
    handle->busy = true;
    g_running++;
    int code = run_request(handle, adapter, tls_config);
    g_running--;
    handle->busy = false;
    g_platform.adapter_destroy(adapter);
    return code;
}

/* ---------------------------------------------------------------------------
 *  Module entry points
 * ------------------------------------------------------------------------- */

/**
 * The library keeps no state before dmcurl_global_init(), so there is nothing
 * to start here; the platform and the TLS configuration are created on demand.
 */
int dmod_init(const Dmod_Config_t* Config)
{
    (void)Config;
    return 0;
}

/**
 * Drops the cached TLS configuration. Fails (and keeps the module loaded) while
 * a transfer is running.
 */
int dmod_deinit(void)
{
    if (g_running != 0)
    {
        return -1;
    }
    dmcurl_global_cleanup();
    return 0;
}
