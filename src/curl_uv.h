/**
 * The transport: libcurl's multi interface driven by the libuv loop, plus
 * WebSocket over the same easy handle (`curl_ws_*`).
 *
 * Everything here is transport and nothing else: no epochs, no command
 * numbers. The protocol lives in proto.c.
 */
#ifndef CDSHNC_CURL_UV_H
#define CDSHNC_CURL_UV_H

#include <stddef.h>
#include <stdio.h>

#include <curl/curl.h>
#include <uv.h>

#include "log.h"

typedef struct curlu curlu_t;
typedef struct curlu_req curlu_req_t;
typedef struct wsctx curlu_ws_t;

typedef void (*curlu_http_cb)(curlu_req_t *req, long status, const char *body, size_t len,
                              const char *error, void *ud);
typedef void (*curlu_ws_open_cb)(void *ud);
typedef void (*curlu_ws_text_cb)(void *ud, const char *data, size_t len);
typedef void (*curlu_ws_close_cb)(void *ud, int code, const char *reason);

/**
 * `max_requests` request contexts are allocated at init, each with a fixed
 * response buffer of `resp_cap` bytes. No per-request allocation happens after
 * that.
 */
int curlu_init(curlu_t **out, uv_loop_t *loop, int max_requests, int resp_cap,
               char *err, size_t errsz);
void curlu_close(curlu_t *c);

/**
 * One HTTP request. The callback fires exactly once, with `error` set on a
 * transport failure (status is then 0). `body` is NOT copied: it must stay
 * alive until the callback runs (an arena block, string literal, ...).
 */
curlu_req_t *curlu_http(curlu_t *c, const char *method, const char *url, const char *token,
                        const char *content_type, const char *body, size_t body_len,
                        curlu_http_cb cb, void *ud);
void curlu_req_free(curlu_req_t *req);

/**
 * Upload a file as the request body (streamed from `src`, `size` bytes known).
 * The answer (JSON or error body) still lands in the response buffer.
 */
curlu_req_t *curlu_upload(curlu_t *c, const char *url, const char *token, FILE *src, size_t size,
                          const char *mode, curlu_http_cb cb, void *ud);
/**
 * Download a POST answer into `dst` as it arrives. `hash_hex` (64 bytes) gets
 * the SHA-256 of the received bytes; `x_sha256` (65 bytes) the server's
 * `x-sha256` header when it sends one.
 */
curlu_req_t *curlu_download(curlu_t *c, const char *url, const char *token, FILE *dst,
                            curlu_http_cb cb, void *ud);
/** SHA-256 of the last upload/download of this request (hex, 65 bytes). */
int curlu_req_hash(curlu_req_t *req, char *out, size_t sz);
void curlu_req_x_sha256(curlu_req_t *req, char *out, size_t sz);

/* Live streams: the producer fills the request body as the data appears, the
 * consumer takes the response body as it arrives. Both may say "not now"
 * (return -1) — the transfer pauses and resumes through curlu_req_resume(). */
typedef long (*curlu_read_fn)(void *ud, char *buf, size_t cap);   /* >0 bytes, 0 EOF, <0 pause */
typedef long (*curlu_write_fn)(void *ud, const char *data, size_t len); /* >=0 accepted, <0 pause */
curlu_req_t *curlu_upload_stream(curlu_t *c, const char *url, const char *token,
                                 curlu_read_fn read_fn, void *ud,
                                 curlu_http_cb cb, void *cb_ud);
curlu_req_t *curlu_download_stream(curlu_t *c, const char *url, const char *token,
                                   curlu_write_fn write_fn, void *ud,
                                   curlu_http_cb cb, void *cb_ud);
void curlu_req_resume(curlu_req_t *req);

/** Open a WebSocket; `token` goes into Sec-WebSocket-Protocol, never the URL. */
curlu_ws_t *curlu_ws_open(curlu_t *c, const char *url, const char *token,
                          curlu_ws_open_cb on_open, curlu_ws_text_cb on_text,
                          curlu_ws_close_cb on_close, void *ud, char *err, size_t errsz);
int curlu_ws_send(curlu_ws_t *ws, const char *data, size_t len);
void curlu_ws_close(curlu_ws_t *ws);

#endif
