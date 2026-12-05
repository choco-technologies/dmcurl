/*
 * The built-in dmcurl platform: dmdns for names, dmtcp for the stream, dmrng for
 * TLS entropy and dmosi to sleep until the stack wakes the waiting transfer.
 * dmtcp is callback driven and has no consumer-controlled receive window, so
 * every adapter owns a receive ring; bytes it cannot store would be lost after
 * being acknowledged, so an overflow fails the connection instead.
 */
#include "dmod.h"
#include "dmcurl_internal.h"
#include "dmtcp.h"
#include "dmdns.h"
#ifdef DMCURL_WITH_DMRNG
#include "dmrng.h"
#endif
#include "dmosi.h"
#include <string.h>

#ifndef DMCURL_RX_CAPACITY
#define DMCURL_RX_CAPACITY 32768u
#endif

struct adapter
{
    dmip_addr_t     ip;
    dmtcp_conn_t    conn;
    dmosi_mutex_t   lock;
    dmosi_semaphore_t ready;
    size_t          head;
    size_t          count;
    bool            started;
    bool            connected;
    bool            eof;
    bool            failed;
    uint8_t         rx[DMCURL_RX_CAPACITY];
};

static void wake(struct adapter* a)
{
    dmosi_semaphore_post(a->ready, 1);
}

static void on_established(dmtcp_conn_t conn, void* user)
{
    (void)conn;
    struct adapter* a = user;
    dmosi_mutex_lock(a->lock);
    a->connected = true;
    wake(a);
    dmosi_mutex_unlock(a->lock);
}

static void on_data(dmtcp_conn_t conn, const uint8_t* bytes, size_t n, void* user)
{
    (void)conn;
    struct adapter* a = user;
    dmosi_mutex_lock(a->lock);
    if (n == 0)
    {
        a->eof = true;
    }
    else if (n > DMCURL_RX_CAPACITY - a->count)
    {
        a->failed = true;
    }
    else
    {
        size_t tail = (a->head + a->count) % DMCURL_RX_CAPACITY;
        size_t first = DMCURL_RX_CAPACITY - tail;
        if (first > n)
        {
            first = n;
        }
        memcpy(&a->rx[tail], bytes, first);
        memcpy(&a->rx[0], bytes + first, n - first);
        a->count += n;
    }
    wake(a);
    dmosi_mutex_unlock(a->lock);
}

static void on_writable(dmtcp_conn_t conn, size_t n, void* user)
{
    (void)conn;
    (void)n;
    wake(user);
}

static void on_closed(dmtcp_conn_t conn, void* user)
{
    (void)conn;
    struct adapter* a = user;
    dmosi_mutex_lock(a->lock);
    a->conn = NULL;
    a->eof = true;
    wake(a);
    dmosi_mutex_unlock(a->lock);
}

static void on_reset(dmtcp_conn_t conn, void* user)
{
    (void)conn;
    struct adapter* a = user;
    dmosi_mutex_lock(a->lock);
    a->conn = NULL;
    a->failed = true;
    wake(a);
    dmosi_mutex_unlock(a->lock);
}

static void on_error(dmtcp_conn_t conn, int rc, void* user)
{
    (void)rc;
    on_reset(conn, user);
}

static dmtcp_established_handler_t const volatile established_cb DMOD_GLOBAL_POINTER = on_established;
static dmtcp_data_handler_t        const volatile data_cb        DMOD_GLOBAL_POINTER = on_data;
static dmtcp_writable_handler_t    const volatile writable_cb    DMOD_GLOBAL_POINTER = on_writable;
static dmtcp_closed_handler_t      const volatile closed_cb      DMOD_GLOBAL_POINTER = on_closed;
static dmtcp_reset_handler_t       const volatile reset_cb       DMOD_GLOBAL_POINTER = on_reset;
static dmtcp_error_handler_t       const volatile error_cb       DMOD_GLOBAL_POINTER = on_error;

/* ---------------------------------------------------------------------------
 *  dmcurl_platform_t
 * ------------------------------------------------------------------------- */

static void* adapter_create(void* user)
{
    (void)user;
    struct adapter* a = Dmod_Malloc(sizeof(*a));
    if (a == NULL)
    {
        return NULL;
    }
    memset(a, 0, sizeof(*a));
    a->lock  = dmosi_mutex_create(true);
    a->ready = dmosi_semaphore_create(0, 1);
    if (a->lock == NULL || a->ready == NULL)
    {
        if (a->lock != NULL)
        {
            dmosi_mutex_destroy(a->lock);
        }
        if (a->ready != NULL)
        {
            dmosi_semaphore_destroy(a->ready);
        }
        Dmod_Free(a);
        return NULL;
    }
    return a;
}

static void adapter_close(void* adapter)
{
    struct adapter* a = adapter;
    dmosi_mutex_lock(a->lock);
    if (a->conn != NULL)
    {
        dmtcp_conn_set_callbacks(a->conn, NULL, NULL);
        dmtcp_abort(a->conn);
        a->conn = NULL;
    }
    a->started = a->connected = a->eof = a->failed = false;
    a->head = a->count = 0;
    dmosi_mutex_unlock(a->lock);
}

static void adapter_destroy(void* adapter)
{
    struct adapter* a = adapter;
    adapter_close(a);
    dmosi_semaphore_destroy(a->ready);
    dmosi_mutex_destroy(a->lock);
    Dmod_Free(a);
}

/* Resolves on the first call (blocking, bounded by dmdns's own timeouts), then
 * connects and reports DMCURL_IO_WANT_READ until the handshake completes. */
static int adapter_open(void* adapter, const char* host, uint16_t port)
{
    struct adapter* a = adapter;
    dmosi_mutex_lock(a->lock);
    if (!a->started)
    {
        a->started = true;
        dmip_addr_t* addresses = NULL;
        size_t count = 0;
        /* dmtcp has no IPv6 yet, so only A records are useful. */
        if (dmdns_resolve(host, dmip_family_v4, &addresses, &count, 0) != 0 || count == 0)
        {
            a->failed = true;
        }
        else
        {
            a->ip = addresses[0];
            dmtcp_conn_callbacks_t callbacks;
            memset(&callbacks, 0, sizeof(callbacks));
            callbacks.on_established = established_cb;
            callbacks.on_data        = data_cb;
            callbacks.on_writable    = writable_cb;
            callbacks.on_closed      = closed_cb;
            callbacks.on_reset       = reset_cb;
            callbacks.on_error       = error_cb;
            if (dmtcp_connect(&a->ip, port, 0, &callbacks, a, &a->conn) != 0)
            {
                a->failed = true;
            }
        }
        Dmod_Free(addresses);
    }
    int rc = a->failed ? DMCURL_IO_ERROR : a->connected ? DMCURL_IO_OK : DMCURL_IO_WANT_READ;
    dmosi_mutex_unlock(a->lock);
    return rc;
}

static int adapter_send(void* adapter, const uint8_t* bytes, size_t n, size_t* sent)
{
    struct adapter* a = adapter;
    *sent = 0;
    dmosi_mutex_lock(a->lock);
    int count = (a->failed || a->conn == NULL) ? -1 : dmtcp_send(a->conn, bytes, n);
    dmosi_mutex_unlock(a->lock);
    if (count < 0)
    {
        return DMCURL_IO_ERROR;
    }
    if (count == 0)
    {
        return DMCURL_IO_WANT_WRITE;
    }
    *sent = (size_t)count;
    return DMCURL_IO_OK;
}

static int adapter_receive(void* adapter, uint8_t* bytes, size_t n, size_t* received)
{
    struct adapter* a = adapter;
    *received = 0;
    dmosi_mutex_lock(a->lock);
    int rc = DMCURL_IO_OK;
    if (a->failed)
    {
        rc = DMCURL_IO_ERROR;
    }
    else if (a->count != 0)
    {
        if (n > a->count)
        {
            n = a->count;
        }
        size_t first = DMCURL_RX_CAPACITY - a->head;
        if (first > n)
        {
            first = n;
        }
        memcpy(bytes, &a->rx[a->head], first);
        memcpy(bytes + first, &a->rx[0], n - first);
        a->head = (a->head + n) % DMCURL_RX_CAPACITY;
        a->count -= n;
        *received = n;
    }
    else if (!a->eof)
    {
        rc = DMCURL_IO_WANT_READ;
    }
    dmosi_mutex_unlock(a->lock);
    return rc;
}

/* A coalesced callback is an edge, not a count of readable records: look at the
 * state first and only then sleep for the next notification. */
static int adapter_wait(void* adapter, bool for_write, uint32_t timeout_ms)
{
    struct adapter* a = adapter;
    dmosi_mutex_lock(a->lock);
    bool failed = a->failed;
    bool ready = a->failed || a->eof;
    if (!for_write)
    {
        ready = ready || a->count != 0;
    }
    else
    {
        ready = ready || (a->conn != NULL && dmtcp_send_space(a->conn) > 0);
    }
    dmosi_mutex_unlock(a->lock);
    if (failed)
    {
        return -1;
    }
    if (!ready && timeout_ms != 0)
    {
        dmosi_semaphore_wait(a->ready, 1, (int32_t)timeout_ms);
    }
    return 0;
}

#ifdef DMCURL_WITH_DMRNG
static int entropy_fill(void* user, uint8_t* bytes, size_t n)
{
    (void)user;
    return dmrng_fill(bytes, n);
}
#else
#define entropy_fill NULL
#endif

typedef void* (*adapter_create_fn)(void*);
typedef void  (*adapter_destroy_fn)(void*);
typedef int   (*adapter_open_fn)(void*, const char*, uint16_t);
typedef void  (*adapter_close_fn)(void*);
typedef int   (*adapter_send_fn)(void*, const uint8_t*, size_t, size_t*);
typedef int   (*adapter_receive_fn)(void*, uint8_t*, size_t, size_t*);
typedef int   (*adapter_wait_fn)(void*, bool, uint32_t);
typedef int   (*adapter_entropy_fn)(void*, uint8_t*, size_t);

static adapter_create_fn  const volatile adapter_create_cb  DMOD_GLOBAL_POINTER = adapter_create;
static adapter_destroy_fn const volatile adapter_destroy_cb DMOD_GLOBAL_POINTER = adapter_destroy;
static adapter_open_fn    const volatile open_cb            DMOD_GLOBAL_POINTER = adapter_open;
static adapter_close_fn   const volatile close_cb          DMOD_GLOBAL_POINTER = adapter_close;
static adapter_send_fn    const volatile send_cb            DMOD_GLOBAL_POINTER = adapter_send;
static adapter_receive_fn const volatile receive_cb         DMOD_GLOBAL_POINTER = adapter_receive;
static adapter_wait_fn    const volatile wait_cb            DMOD_GLOBAL_POINTER = adapter_wait;
static adapter_entropy_fn const volatile entropy_cb         DMOD_GLOBAL_POINTER = entropy_fill;

void dmcurl_net_platform(dmcurl_platform_t* platform)
{
    memset(platform, 0, sizeof(*platform));
    platform->adapter_create  = adapter_create_cb;
    platform->adapter_destroy = adapter_destroy_cb;
    platform->open            = open_cb;
    platform->close           = close_cb;
    platform->send            = send_cb;
    platform->receive         = receive_cb;
    platform->wait            = wait_cb;
    platform->entropy         = entropy_cb;
}
