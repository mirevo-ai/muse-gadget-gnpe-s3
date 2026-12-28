/* C++ side of gnpe_h3.h: 78/esp-http3 1.6.5 (Apache-2.0).
 * Audit notes (2026-12-27): no telemetry or other-destination
 * traffic; the only socket is UDP to the configured hostname
 * (IPv4, first A record). Its Open() logs the full request path at
 * INFO, which would put signed URL queries in the serial log, so
 * its tag is held at WARN here. Certificate verification is
 * fail-closed with the single DER anchor;
 * allow_unverified_peer stays false. */
#include "gnpe_h3.h"
#include "gnpe_h3_roots.h"

#include "client/http3_async_client.h"
#include "esp_log.h"

#include <memory>
#include <string>
#include <vector>

static const char *TAG = "gnpe.h3";

struct gnpe_h3_conn {
    std::unique_ptr<Http3AsyncClient> client;
};
struct gnpe_h3_stream {
    std::unique_ptr<Http3Stream> stream;
};

extern "C" gnpe_h3_conn_t *gnpe_h3_connect(const char *host, uint16_t port,
                                           int max_streams, size_t recv_buf)
{
    /* Suppress the component's INFO path logging (signed URLs). */
    esp_log_level_set("Http3AsyncClient", ESP_LOG_WARN);
    for (size_t i = 0; i < GNPE_H3_ROOT_COUNT; i++) {
        Http3AsyncClientConfig cfg;
        cfg.hostname = host;
        cfg.port = port;
        cfg.trusted_ca_der.assign(GNPE_H3_ROOTS[i].der,
                                  GNPE_H3_ROOTS[i].der + GNPE_H3_ROOTS[i].len);
        cfg.allow_unverified_peer = false;
        /* Root trial: a wrong anchor fails the handshake fast once
         * the server flight arrives; 4s bounds a silent UDP path.
         * Worst case all roots x 4s before HTTP/1.1 fallback,
         * per origin per stream/fetch job. */
        cfg.connect_timeout_ms = 4000;
        cfg.request_timeout_ms = 30000;
        cfg.idle_timeout_ms = 60000;
        cfg.receive_buffer_size = recv_buf;
        cfg.max_concurrent_requests = (uint32_t)max_streams;
        H3CK(3, (int)i + 1, "root=%s", GNPE_H3_ROOTS[i].name);
        auto conn = std::make_unique<gnpe_h3_conn>();
        conn->client = std::make_unique<Http3AsyncClient>(cfg);
        if (conn->client->Start()) {
            H3CK(4, (int)i + 1, "root=%s", GNPE_H3_ROOTS[i].name);
            ESP_LOGI(TAG, "http3 connected (root %s)",
                     GNPE_H3_ROOTS[i].name);
            return conn.release();
        }
        /* CK05 before conn goes out of scope: if the client
         * destructor / event-loop teardown is what panics, the
         * last checkpoint stays CK05 with no following CK03. */
        H3CK(5, (int)i + 1, "root=%s", GNPE_H3_ROOTS[i].name);
        ESP_LOGW(TAG, "http3 handshake failed (root %s)",
                 GNPE_H3_ROOTS[i].name);
    }
    return nullptr;
}

extern "C" void gnpe_h3_close(gnpe_h3_conn_t *c)
{
    if (!c) return;
    if (c->client) {
        c->client->Stop();
        c->client->Disconnect();
    }
    delete c;
}

extern "C" bool gnpe_h3_connected(gnpe_h3_conn_t *c)
{
    return c && c->client && c->client->IsConnected();
}

extern "C" int gnpe_h3_rtt_ms(gnpe_h3_conn_t *c)
{
    if (!c || !c->client) return -1;
    uint32_t rtt = c->client->GetStatistics().rtt_ms;
    return rtt ? (int)rtt : -1;
}

extern "C" gnpe_h3_stream_t *gnpe_h3_open(gnpe_h3_conn_t *c, const char *path)
{
    if (!c || !c->client) return nullptr;
    Http3Request req;
    req.method = "GET";
    req.path = path;
    auto s = std::make_unique<gnpe_h3_stream>();
    s->stream = c->client->Open(req);
    if (!s->stream) return nullptr;
    return s.release();
}

extern "C" int gnpe_h3_status(gnpe_h3_stream_t *s, int timeout_ms)
{
    if (!s || !s->stream) return -1;
    return s->stream->GetStatus((uint32_t)timeout_ms);
}

extern "C" int64_t gnpe_h3_content_length(gnpe_h3_stream_t *s)
{
    if (!s || !s->stream) return -1;
    std::string v = s->stream->GetHeader("content-length");
    if (v.empty()) return -1;
    return (int64_t)strtoll(v.c_str(), nullptr, 10);
}

extern "C" int gnpe_h3_read(gnpe_h3_stream_t *s, uint8_t *buf, size_t len,
                            int timeout_ms)
{
    if (!s || !s->stream) return -1;
    return s->stream->Read(buf, len, (uint32_t)timeout_ms);
}

extern "C" int gnpe_h3_try_read(gnpe_h3_stream_t *s, uint8_t *buf, size_t len)
{
    if (!s || !s->stream) return -2;
    size_t n = 0;
    switch (s->stream->TryRead(buf, len, n)) {
    case Http3StreamReadPollResult::kData: return (int)n;
    case Http3StreamReadPollResult::kPending: return 0;
    case Http3StreamReadPollResult::kFinished: return -1;
    case Http3StreamReadPollResult::kError: return -2;
    }
    return -2;
}

extern "C" void gnpe_h3_stream_close(gnpe_h3_stream_t *s)
{
    if (!s) return;
    if (s->stream) s->stream->Close();
    delete s;
}
