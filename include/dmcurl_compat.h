#ifndef DMCURL_COMPAT_H
#define DMCURL_COMPAT_H

/**
 * libcurl's names on top of dmcurl, for code that is built both against real
 * libcurl (host tool) and against dmcurl (DMOD module):
 *
 *   #ifdef DMOD_MODULE
 *   #include "dmcurl_compat.h"
 *   #else
 *   #include <curl/curl.h>
 *   #endif
 *
 * Only the subset documented in dmcurl.h exists. The option and result numbers
 * are libcurl's own, so the two builds behave alike.
 */

#include "dmcurl.h"

typedef struct dmcurl_easy CURL;
typedef int                CURLcode;
typedef int                CURLoption;
typedef int                CURLINFO;

#define CURL_GLOBAL_DEFAULT                 0L

#define CURLE_OK                            DMCURLE_OK
#define CURLE_UNSUPPORTED_PROTOCOL          DMCURLE_UNSUPPORTED_PROTOCOL
#define CURLE_FAILED_INIT                   DMCURLE_FAILED_INIT
#define CURLE_URL_MALFORMAT                 DMCURLE_URL_MALFORMAT
#define CURLE_COULDNT_CONNECT               DMCURLE_COULDNT_CONNECT
#define CURLE_PARTIAL_FILE                  DMCURLE_PARTIAL_FILE
#define CURLE_HTTP_RETURNED_ERROR           DMCURLE_HTTP_RETURNED_ERROR
#define CURLE_WRITE_ERROR                   DMCURLE_WRITE_ERROR
#define CURLE_OUT_OF_MEMORY                 DMCURLE_OUT_OF_MEMORY
#define CURLE_OPERATION_TIMEDOUT            DMCURLE_OPERATION_TIMEDOUT
#define CURLE_SSL_CONNECT_ERROR             DMCURLE_SSL_CONNECT_ERROR
#define CURLE_ABORTED_BY_CALLBACK           DMCURLE_ABORTED_BY_CALLBACK
#define CURLE_BAD_FUNCTION_ARGUMENT         DMCURLE_BAD_FUNCTION_ARGUMENT
#define CURLE_TOO_MANY_REDIRECTS            DMCURLE_TOO_MANY_REDIRECTS
#define CURLE_UNKNOWN_OPTION                DMCURLE_UNKNOWN_OPTION
#define CURLE_SEND_ERROR                    DMCURLE_SEND_ERROR
#define CURLE_RECV_ERROR                    DMCURLE_RECV_ERROR
#define CURLE_PEER_FAILED_VERIFICATION      DMCURLE_PEER_FAILED_VERIFICATION

#define CURLOPT_WRITEDATA                   DMCURLOPT_WRITEDATA
#define CURLOPT_URL                         DMCURLOPT_URL
#define CURLOPT_USERAGENT                   DMCURLOPT_USERAGENT
#define CURLOPT_CAINFO                      DMCURLOPT_CAINFO
#define CURLOPT_TIMEOUT                     DMCURLOPT_TIMEOUT
#define CURLOPT_NOPROGRESS                  DMCURLOPT_NOPROGRESS
#define CURLOPT_FAILONERROR                 DMCURLOPT_FAILONERROR
#define CURLOPT_FOLLOWLOCATION              DMCURLOPT_FOLLOWLOCATION
#define CURLOPT_MAXREDIRS                   DMCURLOPT_MAXREDIRS
#define CURLOPT_CONNECTTIMEOUT              DMCURLOPT_CONNECTTIMEOUT
#define CURLOPT_NOSIGNAL                    DMCURLOPT_NOSIGNAL
#define CURLOPT_WRITEFUNCTION               DMCURLOPT_WRITEFUNCTION

#define CURLINFO_RESPONSE_CODE              DMCURLINFO_RESPONSE_CODE

#define curl_global_init(flags)             ((void)(flags), (CURLcode)dmcurl_global_init())
#define curl_global_cleanup()               dmcurl_global_cleanup()
#define curl_easy_init()                    dmcurl_easy_init()
#define curl_easy_cleanup(handle)           dmcurl_easy_cleanup(handle)
#define curl_easy_reset(handle)             dmcurl_easy_reset(handle)
#define curl_easy_perform(handle)           ((CURLcode)dmcurl_easy_perform(handle))
#define curl_easy_strerror(code)            dmcurl_easy_strerror((int)(code))
#define curl_easy_setopt(handle, option, value) \
    ((CURLcode)dmcurl_easy_setopt((handle), (int)(option), (uintptr_t)(value)))
#define curl_easy_getinfo(handle, info, out) \
    ((CURLcode)dmcurl_easy_getinfo((handle), (int)(info), (out)))

#endif /* DMCURL_COMPAT_H */
