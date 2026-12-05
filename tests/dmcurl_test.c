#define DMOD_ENABLE_REGISTRATION ON
#include "dmod_test.h"
#include "dmcurl.h"
#include "dmcurl_compat.h"
#include <string.h>

/*
 * The core runs over a scripted platform: an in-memory "server" that answers
 * the n-th connection with the n-th canned reply, a few bytes per receive so
 * every framing boundary gets split. No sockets, no network stack.
 */
#define MAX_REPLIES 4

struct script
{
    const char* replies[MAX_REPLIES];
    unsigned    reply_count;
    unsigned    opens;
    unsigned    closes;
    unsigned    waits;
    size_t      at;
    bool        fail_open;
    bool        stall;          /* never produce a byte: WANT_READ forever */
    char        request[512];
    size_t      request_len;
    char        host[64];
};

static struct script g_script;

static const char* current_reply(void)
{
    unsigned index = g_script.opens == 0 ? 0 : g_script.opens - 1;
    if (index >= g_script.reply_count)
    {
        index = g_script.reply_count - 1;
    }
    return g_script.replies[index];
}

static void* adapter_create(void* user)
{
    (void)user;
    return &g_script;
}

static void adapter_destroy(void* adapter)
{
    (void)adapter;
}

static int adapter_open(void* adapter, const char* host, uint16_t port)
{
    (void)adapter;
    (void)port;
    g_script.opens++;
    g_script.at = 0;
    strncpy(g_script.host, host, sizeof(g_script.host) - 1);
    return g_script.fail_open ? DMCURL_IO_ERROR : DMCURL_IO_OK;
}

static void adapter_close(void* adapter)
{
    (void)adapter;
    g_script.closes++;
}

static int adapter_send(void* adapter, const uint8_t* data, size_t size, size_t* sent)
{
    (void)adapter;
    size_t room = sizeof(g_script.request) - 1 - g_script.request_len;
    size_t take = size < room ? size : room;
    memcpy(&g_script.request[g_script.request_len], data, take);
    g_script.request_len += take;
    *sent = size;
    return DMCURL_IO_OK;
}

static int adapter_receive(void* adapter, uint8_t* data, size_t capacity, size_t* received)
{
    (void)adapter;
    const char* reply = current_reply();
    size_t length = strlen(reply);
    *received = 0;
    if (g_script.stall)
    {
        return DMCURL_IO_WANT_READ;
    }
    if (g_script.at < length && capacity != 0)
    {
        size_t take = length - g_script.at;
        if (take > 7)
        {
            take = 7;
        }
        if (take > capacity)
        {
            take = capacity;
        }
        memcpy(data, reply + g_script.at, take);
        g_script.at += take;
        *received = take;
    }
    return DMCURL_IO_OK;
}

static int adapter_wait(void* adapter, bool for_write, uint32_t timeout_ms)
{
    (void)adapter;
    (void)for_write;
    g_script.waits++;
    return timeout_ms == 0 ? 0 : 0;
}

typedef void* (*test_create_fn)(void*);
typedef void  (*test_destroy_fn)(void*);
typedef int   (*test_open_fn)(void*, const char*, uint16_t);
typedef void  (*test_close_fn)(void*);
typedef int   (*test_send_fn)(void*, const uint8_t*, size_t, size_t*);
typedef int   (*test_receive_fn)(void*, uint8_t*, size_t, size_t*);
typedef int   (*test_wait_fn)(void*, bool, uint32_t);

static test_create_fn  const volatile create_cb  DMOD_GLOBAL_POINTER = adapter_create;
static test_destroy_fn const volatile destroy_cb DMOD_GLOBAL_POINTER = adapter_destroy;
static test_open_fn    const volatile open_cb    DMOD_GLOBAL_POINTER = adapter_open;
static test_close_fn   const volatile close_cb   DMOD_GLOBAL_POINTER = adapter_close;
static test_send_fn    const volatile send_cb    DMOD_GLOBAL_POINTER = adapter_send;
static test_receive_fn const volatile receive_cb DMOD_GLOBAL_POINTER = adapter_receive;
static test_wait_fn    const volatile wait_cb    DMOD_GLOBAL_POINTER = adapter_wait;

/* Modules have no libc strstr. */
static bool contains(const char* text, const char* needle)
{
    size_t length = strlen(needle);
    bool found = false;
    for (size_t i = 0; !found && text[i] != '\0'; i++)
    {
        found = strncmp(&text[i], needle, length) == 0;
    }
    return found;
}

/* Collects the body. */
struct sink
{
    char   data[512];
    size_t size;
    size_t calls;
    size_t fail_after;      /* 0 = never */
};

static size_t sink_write(void* data, size_t size, size_t nmemb, void* user)
{
    struct sink* sink = user;
    size_t bytes = size * nmemb;
    sink->calls++;
    if (sink->fail_after != 0 && sink->calls >= sink->fail_after)
    {
        return 0;
    }
    if (bytes > sizeof(sink->data) - 1 - sink->size)
    {
        return 0;
    }
    memcpy(&sink->data[sink->size], data, bytes);
    sink->size += bytes;
    sink->data[sink->size] = '\0';
    return bytes;
}

static dmcurl_write_fn const volatile write_cb DMOD_GLOBAL_POINTER = sink_write;

static CURL*       g_curl;
static struct sink g_sink;

static void use_platform(void)
{
    dmcurl_platform_t platform;
    memset(&platform, 0, sizeof(platform));
    platform.adapter_create  = create_cb;
    platform.adapter_destroy = destroy_cb;
    platform.open            = open_cb;
    platform.close           = close_cb;
    platform.send            = send_cb;
    platform.receive         = receive_cb;
    platform.wait            = wait_cb;
    dmcurl_set_platform(&platform);
}

static void script(unsigned count, const char* first, const char* second)
{
    memset(&g_script, 0, sizeof(g_script));
    memset(&g_sink, 0, sizeof(g_sink));
    g_script.replies[0] = first;
    g_script.replies[1] = second;
    g_script.reply_count = count;
}

static void configure(const char* url)
{
    curl_easy_setopt(g_curl, CURLOPT_URL, url);
    curl_easy_setopt(g_curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(g_curl, CURLOPT_WRITEDATA, &g_sink);
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 5L);
}

void dmod_test_setup(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    use_platform();
    g_curl = curl_easy_init();
}

void dmod_test_teardown(void)
{
    curl_easy_cleanup(g_curl);
    g_curl = NULL;
    dmcurl_set_platform(NULL);
    curl_global_cleanup();
}

DMOD_TEST_STEP(init_and_cleanup)
{
    DMOD_TEST_EXPECT_NOT_NULL(g_curl);
    dmcurl_easy_cleanup(NULL);
}

DMOD_TEST_STEP(options)
{
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(g_curl, CURLOPT_URL, "http://example.test/a"), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(g_curl, CURLOPT_USERAGENT, "dmf-get/1.0"), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, -1L), CURLE_BAD_FUNCTION_ARGUMENT);
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(g_curl, 123456, 1L), CURLE_UNKNOWN_OPTION);
    DMOD_TEST_EXPECT_EQ(curl_easy_setopt(NULL, CURLOPT_URL, "x"), CURLE_BAD_FUNCTION_ARGUMENT);
    long code = -1;
    DMOD_TEST_EXPECT_EQ(curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(code, 0);
    DMOD_TEST_EXPECT_EQ(curl_easy_getinfo(g_curl, 1, &code), CURLE_UNKNOWN_OPTION);
}

DMOD_TEST_STEP(strerror_is_never_null)
{
    DMOD_TEST_EXPECT_NOT_NULL(curl_easy_strerror(CURLE_OK));
    DMOD_TEST_EXPECT_NOT_NULL(curl_easy_strerror(CURLE_OPERATION_TIMEDOUT));
    DMOD_TEST_EXPECT_NOT_NULL(curl_easy_strerror(9999));
}

DMOD_TEST_STEP(platform_must_be_complete)
{
    dmcurl_platform_t incomplete;
    memset(&incomplete, 0, sizeof(incomplete));
    DMOD_TEST_EXPECT_EQ(dmcurl_set_platform(&incomplete), DMCURLE_BAD_FUNCTION_ARGUMENT);
}

DMOD_TEST_STEP(perform_without_url)
{
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_URL_MALFORMAT);
}

DMOD_TEST_STEP(get_with_content_length)
{
    script(1, "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nhello world", NULL);
    configure("http://example.test/file.txt");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    long code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    DMOD_TEST_EXPECT_EQ(code, 200);
    DMOD_TEST_EXPECT_EQ(strcmp(g_sink.data, "hello world"), 0);
    DMOD_TEST_EXPECT_EQ(strcmp(g_script.host, "example.test"), 0);
    DMOD_TEST_EXPECT_TRUE(contains(g_script.request, "GET /file.txt HTTP/1.1"));
    DMOD_TEST_EXPECT_EQ(g_script.closes, g_script.opens);
}

DMOD_TEST_STEP(get_chunked)
{
    script(1, "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", NULL);
    configure("http://example.test/chunked");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(strcmp(g_sink.data, "hello world"), 0);
}

DMOD_TEST_STEP(redirect_is_followed_on_request)
{
    script(2, "HTTP/1.1 302 Found\r\nLocation: /final\r\nContent-Length: 0\r\n\r\n",
              "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    configure("http://example.test/start");
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L);
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(strcmp(g_sink.data, "ok"), 0);
    DMOD_TEST_EXPECT_EQ(g_script.opens, 2);
    DMOD_TEST_EXPECT_EQ(g_script.closes, 2);
    long code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    DMOD_TEST_EXPECT_EQ(code, 200);
}

DMOD_TEST_STEP(redirect_is_not_followed_by_default)
{
    script(2, "HTTP/1.1 302 Found\r\nLocation: /final\r\nContent-Length: 3\r\n\r\nmov",
              "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
    configure("http://example.test/start");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    long code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    DMOD_TEST_EXPECT_EQ(code, 302);
    DMOD_TEST_EXPECT_EQ(g_script.opens, 1);
}

DMOD_TEST_STEP(redirect_loop_hits_the_limit)
{
    script(1, "HTTP/1.1 302 Found\r\nLocation: /again\r\nContent-Length: 0\r\n\r\n", NULL);
    configure("http://example.test/loop");
    curl_easy_setopt(g_curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(g_curl, CURLOPT_MAXREDIRS, 3L);
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_TOO_MANY_REDIRECTS);
}

DMOD_TEST_STEP(http_error_status_is_data_by_default)
{
    script(1, "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\nno", NULL);
    configure("http://example.test/missing");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    long code = 0;
    curl_easy_getinfo(g_curl, CURLINFO_RESPONSE_CODE, &code);
    DMOD_TEST_EXPECT_EQ(code, 404);
    DMOD_TEST_EXPECT_EQ(strcmp(g_sink.data, "no"), 0);
}

DMOD_TEST_STEP(failonerror_stops_before_the_body)
{
    script(1, "HTTP/1.1 404 Not Found\r\nContent-Length: 2\r\n\r\nno", NULL);
    configure("http://example.test/missing");
    curl_easy_setopt(g_curl, CURLOPT_FAILONERROR, 1L);
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_HTTP_RETURNED_ERROR);
    DMOD_TEST_EXPECT_EQ(g_sink.size, 0);
    DMOD_TEST_EXPECT_EQ(g_script.closes, g_script.opens);
}

DMOD_TEST_STEP(write_callback_can_abort)
{
    script(1, "HTTP/1.1 200 OK\r\nContent-Length: 11\r\n\r\nhello world", NULL);
    configure("http://example.test/file.txt");
    g_sink.fail_after = 1;
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_WRITE_ERROR);
    DMOD_TEST_EXPECT_EQ(g_script.closes, g_script.opens);
}

DMOD_TEST_STEP(connect_failure)
{
    script(1, "", NULL);
    g_script.fail_open = true;
    configure("http://example.test/");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_COULDNT_CONNECT);
    DMOD_TEST_EXPECT_EQ(g_script.closes, g_script.opens);
}

DMOD_TEST_STEP(truncated_body)
{
    script(1, "HTTP/1.1 200 OK\r\nContent-Length: 50\r\n\r\nshort", NULL);
    configure("http://example.test/");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_PARTIAL_FILE);
}

DMOD_TEST_STEP(unreachable_peer_times_out)
{
    script(1, "", NULL);
    g_script.stall = true;
    configure("http://example.test/");
    curl_easy_setopt(g_curl, CURLOPT_TIMEOUT, 1L);
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OPERATION_TIMEDOUT);
    DMOD_TEST_EXPECT_EQ(g_script.closes, g_script.opens);
}

DMOD_TEST_STEP(bad_url)
{
    script(1, "", NULL);
    configure("ftp://example.test/");
    DMOD_TEST_EXPECT_NE(curl_easy_perform(g_curl), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(g_script.opens, 0);
}

DMOD_TEST_STEP(handle_is_reusable)
{
    script(1, "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx", NULL);
    configure("http://example.test/1");
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    memset(&g_sink, 0, sizeof(g_sink));
    g_script.opens = g_script.closes = 0;
    DMOD_TEST_EXPECT_EQ(curl_easy_perform(g_curl), CURLE_OK);
    DMOD_TEST_EXPECT_EQ(strcmp(g_sink.data, "x"), 0);
}
