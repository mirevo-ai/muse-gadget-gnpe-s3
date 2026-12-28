/* Thin C wrapper over 78/esp-http3 (Apache-2.0, QUIC/HTTP/3 client,
 * fetched from the ESP Component Registry at build time; see NOTICE).
 * The component is C++17 with no C API, so gnpe_face.c talks to this
 * header and gnpe_h3.cc does the C++ side.
 *
 * The component takes exactly one DER trust anchor per connection
 * (no bundle), so connect tries the short root list in
 * gnpe_h3_roots.h in order and keeps the first that handshakes.
 * A host chaining to any other root fails here and the caller falls
 * back to HTTP/1.1 (full esp_crt_bundle), so this list
 * only gates the HTTP/3 fast path, never correctness.
 * No credentials, cookies or token are sent. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gnpe_h3_conn gnpe_h3_conn_t;
typedef struct gnpe_h3_stream gnpe_h3_stream_t;

/* DIAGNOSTIC BUILD ONLY (2026-12-28, QUIC reboot hunt): numbered
 * checkpoints CK01..CK12 from stream start to the first ring
 * frame. Each emits one serial line (number + root name / status /
 * byte counts / heap / stack high-water mark -- never a URL, query
 * or hostname) and records the last number in RTC no-init memory,
 * which survives a panic reboot, so the next boot can report where
 * the previous one died even without a serial capture. Set
 * GNPE_H3_DIAG to 0 (or drop the H3CK call sites) for a permanent
 * build; this is not part of the release firmware. */
#define GNPE_H3_DIAG 1
void gnpe_h3ck(int ck, int root_try, const char *fmt, ...);
void gnpe_h3ck_boot_report(void);
#if GNPE_H3_DIAG
#define H3CK(ck, root_try, ...) gnpe_h3ck((ck), (root_try), __VA_ARGS__)
#else
#define H3CK(ck, root_try, ...) do { } while (0)
#endif

/* Connect (QUIC handshake) to host:port. max_streams bounds the
 * advertised stream limit and, with recv_buf, the connection
 * flow-control window (recv_buf x max_streams); recv_buf is also
 * each stream's receive ring and its flow-control window.
 * NULL on failure (no root handshaked / no QUIC / DNS / timeout). */
gnpe_h3_conn_t *gnpe_h3_connect(const char *host, uint16_t port,
                                int max_streams, size_t recv_buf);
void gnpe_h3_close(gnpe_h3_conn_t *c);
bool gnpe_h3_connected(gnpe_h3_conn_t *c);
int gnpe_h3_rtt_ms(gnpe_h3_conn_t *c);   /* -1 if unknown */

/* Open a GET stream for path (path + query). Does not wait for
 * headers; gnpe_h3_status does. NULL on failure. */
gnpe_h3_stream_t *gnpe_h3_open(gnpe_h3_conn_t *c, const char *path);
/* HTTP status, or -1 on error/timeout. */
int gnpe_h3_status(gnpe_h3_stream_t *s, int timeout_ms);
/* Content-Length from headers, -1 if absent. Call after status. */
int64_t gnpe_h3_content_length(gnpe_h3_stream_t *s);
/* Blocking read: >0 bytes, 0 = end of body, -1 = error/timeout. */
int gnpe_h3_read(gnpe_h3_stream_t *s, uint8_t *buf, size_t len,
                 int timeout_ms);
/* Polling read: >0 bytes, 0 = nothing yet, -1 = end of body,
 * -2 = error. For the parallel prefetch pump. */
int gnpe_h3_try_read(gnpe_h3_stream_t *s, uint8_t *buf, size_t len);
void gnpe_h3_stream_close(gnpe_h3_stream_t *s);

#ifdef __cplusplus
}
#endif
