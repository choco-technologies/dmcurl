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
    struct adapter* next;       /* the list of the live adapters (g_adapters) */
    dmip_addr_t     ip;
    dmtcp_conn_t    conn;
    dmosi_semaphore_t ready;
    size_t          head;
    size_t          count;
    bool            started;
    bool            connecting; /* dmtcp_connect() is running: its callbacks come before conn is known */
    bool            connected;
    bool            eof;
    bool            failed;
    uint8_t         rx[DMCURL_RX_CAPACITY];
};

/*
 * The callbacks of dmtcp run on the thread of the network stack and keep the pointer they were registered with; one of them can
 * be on its way (waiting for the lock) when the transfer closes and frees its adapter. So there is one lock for all adapters, which
 * is never destroyed, and a callback gets to an adapter only through the list of the live ones (the pointer is compared, not
 * dereferenced, until it is found there): a callback that comes after the adapter is gone finds nothing and does nothing.
 * The same goes for a callback of a connection that the adapter has already left (it was closed and the adapter is used again).
 */
static dmosi_mutex_t g_lock = NULL;
static struct adapter* g_adapters = NULL;

static bool net_lock(void)
{
    if (g_lock == NULL)
    {
        Dmod_EnterCritical();
        if (g_lock == NULL)
        {
            g_lock = dmosi_mutex_create(true);
        }
        Dmod_ExitCritical();
    }
    return g_lock != NULL && dmosi_mutex_lock(g_lock) == 0;
}

static void net_unlock(void)
{
    dmosi_mutex_unlock(g_lock);
}

/* Takes the lock and returns the adapter when it is alive and the connection is its (the lock is held then); NULL otherwise (no lock) */
static struct adapter* adapter_enter(void* user, dmtcp_conn_t conn)
{
    if (!net_lock())
    {
        return NULL;
    }
    for (struct adapter* a = g_adapters; a != NULL; a = a->next)
    {
        if (a == user)
        {
            if (a->conn == conn || a->connecting)
            {
                return a;
            }
            break;
        }
    }
    net_unlock();
    return NULL;
}

static void wake(struct adapter* a)
{
    dmosi_semaphore_post(a->ready, 1);
}

static void on_established(dmtcp_conn_t conn, void* user)
{
    struct adapter* a = adapter_enter(user, conn);
    if (a == NULL)
    {
        return;
    }
    a->connected = true;
    wake(a);
    net_unlock();
}

static void on_data(dmtcp_conn_t conn, const uint8_t* bytes, size_t n, void* user)
{
    struct adapter* a = adapter_enter(user, conn);
    if (a == NULL)
    {
        return;
    }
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
    net_unlock();
}

static void on_writable(dmtcp_conn_t conn, size_t n, void* user)
{
    (void)n;
    struct adapter* a = adapter_enter(user, conn);
    if (a == NULL)
    {
        return;
    }
    wake(a);
    net_unlock();
}

static void on_closed(dmtcp_conn_t conn, void* user)
{
    struct adapter* a = adapter_enter(user, conn);
    if (a == NULL)
    {
        return;
    }
    a->conn = NULL;
    a->eof = true;
    wake(a);
    net_unlock();
}

static void on_reset(dmtcp_conn_t conn, void* user)
{
    struct adapter* a = adapter_enter(user, conn);
    if (a == NULL)
    {
        return;
    }
    a->conn = NULL;
    a->failed = true;
    wake(a);
    net_unlock();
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
    a->ready = dmosi_semaphore_create(0, 1);
    if (a->ready == NULL || !net_lock())
    {
        if (a->ready != NULL)
        {
            dmosi_semaphore_destroy(a->ready);
        }
        Dmod_Free(a);
        return NULL;
    }
    a->next = g_adapters;
    g_adapters = a;
    net_unlock();
    return a;
}

/* Leaves the connection (the callbacks of it are not accepted any more) and ends it - outside the lock: dmtcp may be calling back */
static void adapter_close(void* adapter)
{
    struct adapter* a = adapter;
    net_lock();
    dmtcp_conn_t conn = a->conn;
    a->conn = NULL;
    a->started = a->connecting = a->connected = a->eof = a->failed = false;
    a->head = a->count = 0;
    net_unlock();
    if (conn != NULL)
    {
        dmtcp_conn_set_callbacks(conn, NULL, NULL);
        dmtcp_abort(conn);
    }
}

static void adapter_destroy(void* adapter)
{
    struct adapter* a = adapter;
    adapter_close(a);
    net_lock();
    for (struct adapter** p = &g_adapters; *p != NULL; p = &( *p )->next)
    {
        if (*p == a)
        {
            *p = a->next;
            break;
        }
    }
    net_unlock();
    dmosi_semaphore_destroy(a->ready);
    Dmod_Free(a);
}

/* Resolves on the first call (blocking, bounded by dmdns's own timeouts), then
 * connects and reports DMCURL_IO_WANT_READ until the handshake completes.
 * The name is resolved outside the lock: the answer is handled on the thread of the network stack, which may be waiting for it. */
static int adapter_open(void* adapter, const char* host, uint16_t port)
{
    struct adapter* a = adapter;
    net_lock();
    bool first = !a->started;
    a->started = true;
    net_unlock();
    if (first)
    {
        dmip_addr_t* addresses = NULL;
        size_t count = 0;
        /* dmtcp has no IPv6 yet, so only A records are useful. */
        bool resolved = dmdns_resolve(host, dmip_family_v4, &addresses, &count, 0) == 0 && count != 0;
        net_lock();
        if (!resolved)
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
            a->connecting = true;
            if (dmtcp_connect(&a->ip, port, 0, &callbacks, a, &a->conn) != 0)
            {
                a->conn = NULL;
                a->failed = true;
            }
            a->connecting = false;
        }
        net_unlock();
        Dmod_Free(addresses);
    }
    net_lock();
    int rc = a->failed ? DMCURL_IO_ERROR : a->connected ? DMCURL_IO_OK : DMCURL_IO_WANT_READ;
    net_unlock();
    return rc;
}

static int adapter_send(void* adapter, const uint8_t* bytes, size_t n, size_t* sent)
{
    struct adapter* a = adapter;
    *sent = 0;
    net_lock();
    int count = (a->failed || a->conn == NULL) ? -1 : dmtcp_send(a->conn, bytes, n);
    net_unlock();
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
    net_lock();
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
    net_unlock();
    return rc;
}

/* A coalesced callback is an edge, not a count of readable records: look at the
 * state first and only then sleep for the next notification. */
static int adapter_wait(void* adapter, bool for_write, uint32_t timeout_ms)
{
    struct adapter* a = adapter;
    net_lock();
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
    net_unlock();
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
