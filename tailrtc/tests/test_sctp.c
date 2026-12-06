#include "tailrtc_internal.h"
#include "test_common.h"

#include <stdlib.h>
#include <string.h>

typedef struct pkt_slot_s {
    uint8_t data[1500];
    size_t len;
} pkt_slot_t;

#define WIRE_CAP 1024u

typedef struct wire_queue_s {
    pkt_slot_t pkts[WIRE_CAP];
    uint32_t head;
    uint32_t tail;
    int drop_every_n;
    int tx_counter;
    int dropped_count;
    int want_write_count;
} wire_queue_t;

typedef struct endpoint_ctx_s {
    wire_queue_t *tx_wire;
    int dc_open_count;
    char dc_label[64];
    uint16_t dc_stream_id;

    int msg_count;
    size_t last_msg_len;
    uint8_t last_msg[TAILRTC_SCTP_MAX_MSG_SIZE];
    const uint8_t *expected_80k;
    int saw_80k;
    int saw_80k_match;
    int saw_sentinel;
    int sentinel_after_80k;
    char ordered_log[16][16];
    int ordered_log_count;
} endpoint_ctx_t;

typedef struct sctp_ep_s {
    wire_queue_t *wire;
    endpoint_ctx_t *ctx;
    tailrtc_sctp_t *sctp;
} sctp_ep_t;

static int wire_send_cb(void *ctx, const uint8_t *buf, size_t len)
{
    endpoint_ctx_t *ep = (endpoint_ctx_t *)ctx;
    wire_queue_t *q = ep->tx_wire;
    if (q->want_write_count > 0) {
        q->want_write_count--;
        return 0; /* simulated DTLS WANT_WRITE / EAGAIN */
    }
    q->tx_counter++;
    if (q->drop_every_n > 0 && (q->tx_counter % q->drop_every_n) == 0) {
        q->dropped_count++;
        return (int)len; /* simulated network drop */
    }
    if ((q->head - q->tail) >= WIRE_CAP || len > sizeof(q->pkts[0].data)) {
        return -1;
    }
    pkt_slot_t *s = &q->pkts[q->head % WIRE_CAP];
    memcpy(s->data, buf, len);
    s->len = len;
    q->head++;
    return (int)len;
}

static void on_dc_open_cb(void *ctx, uint16_t stream_id, const char *label)
{
    endpoint_ctx_t *ep = (endpoint_ctx_t *)ctx;
    ep->dc_open_count++;
    ep->dc_stream_id = stream_id;
    size_t n = strlen(label);
    if (n >= sizeof(ep->dc_label)) n = sizeof(ep->dc_label) - 1u;
    memcpy(ep->dc_label, label, n);
    ep->dc_label[n] = '\0';
}

static void on_dc_msg_cb(void *ctx, uint16_t stream_id, uint32_t ppid,
                         const uint8_t *data, size_t len)
{
    (void)stream_id;
    (void)ppid;
    endpoint_ctx_t *ep = (endpoint_ctx_t *)ctx;
    ep->msg_count++;
    ep->last_msg_len = len;
    if (len <= sizeof(ep->last_msg) && len > 0) {
        memcpy(ep->last_msg, data, len);
    }
    if (ep->ordered_log_count < 16 && len < sizeof(ep->ordered_log[0])) {
        memcpy(ep->ordered_log[ep->ordered_log_count], data, len);
        ep->ordered_log[ep->ordered_log_count][len] = '\0';
        ep->ordered_log_count++;
    }
    if (len == 81920u) {
        ep->saw_80k = 1;
        if (ep->expected_80k && memcmp(data, ep->expected_80k, 81920u) == 0) {
            ep->saw_80k_match = 1;
        }
    } else if (len == 14u && memcmp(data, "ORDER_SENTINEL", 14) == 0) {
        ep->saw_sentinel = 1;
        if (ep->saw_80k) {
            ep->sentinel_after_80k = 1;
        }
    }
}

static void sctp_ep_init(sctp_ep_t *ep, int is_client)
{
    ep->wire = (wire_queue_t *)calloc(1, sizeof(*ep->wire));
    ep->ctx = (endpoint_ctx_t *)calloc(1, sizeof(*ep->ctx));
    CHECK(ep->wire != NULL && ep->ctx != NULL);
    ep->ctx->tx_wire = ep->wire;

    tailrtc_sctp_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.local_port = 5000;
    cfg.remote_port = 5000;
    cfg.is_client = is_client;
    cfg.cb_ctx = ep->ctx;
    cfg.send_cb = wire_send_cb;
    cfg.on_dc_open = on_dc_open_cb;
    cfg.on_dc_message = on_dc_msg_cb;

    ep->sctp = tailrtc_sctp_create(&cfg);
    CHECK(ep->sctp != NULL);
}

static void sctp_ep_destroy(sctp_ep_t *ep)
{
    tailrtc_sctp_destroy(ep->sctp);
    free(ep->wire);
    free(ep->ctx);
}

static void pump_wires(tailrtc_sctp_t *a, wire_queue_t *a_to_b,
                       tailrtc_sctp_t *b, wire_queue_t *b_to_a,
                       uint64_t *now_ms, int steps)
{
    for (int s = 0; s < steps; s++) {
        int progressed = 0;
        while (a_to_b->tail != a_to_b->head) {
            pkt_slot_t *p = &a_to_b->pkts[a_to_b->tail % WIRE_CAP];
            a_to_b->tail++;
            CHECK(tailrtc_sctp_feed_packet(b, p->data, p->len, *now_ms) == 0);
            progressed = 1;
        }
        while (b_to_a->tail != b_to_a->head) {
            pkt_slot_t *p = &b_to_a->pkts[b_to_a->tail % WIRE_CAP];
            b_to_a->tail++;
            CHECK(tailrtc_sctp_feed_packet(a, p->data, p->len, *now_ms) == 0);
            progressed = 1;
        }
        if (!progressed) {
            *now_ms += 25ULL;
        }
        tailrtc_sctp_tick(a, *now_ms);
        tailrtc_sctp_tick(b, *now_ms);
    }
}

static void test_crc32c(void)
{
    /* RFC 3309 / Castagnoli standard check vector */
    const uint8_t vec[] = "123456789";
    uint32_t crc = tailrtc_crc32c(vec, 9u);
    CHECK(crc == 0xE3069283u);
    CHECK(tailrtc_crc32c((const uint8_t *)"", 0u) == 0x00000000u);
}

static void test_malformed_packets(tailrtc_sctp_t *srv)
{
    uint64_t now = 1000ULL;
    /* Too short */
    uint8_t tiny[8] = {0};
    CHECK(tailrtc_sctp_feed_packet(srv, NULL, 16, now) < 0);
    CHECK(tailrtc_sctp_feed_packet(srv, tiny, sizeof(tiny), now) < 0);

    /* Bad CRC */
    uint8_t bad_crc[32];
    memset(bad_crc, 0, sizeof(bad_crc));
    bad_crc[12] = 1; /* INIT */
    bad_crc[15] = 20;
    CHECK(tailrtc_sctp_feed_packet(srv, bad_crc, sizeof(bad_crc), now) == -2);

    /* Valid CRC but truncated chunk length (clen = 2 < 4) */
    uint8_t trunc[16];
    memset(trunc, 0, sizeof(trunc));
    trunc[12] = 1;
    trunc[14] = 0;
    trunc[15] = 2; /* invalid chunk length */
    uint32_t crc = tailrtc_crc32c(trunc, sizeof(trunc));
    trunc[8] = (uint8_t)(crc & 0xFFu);
    trunc[9] = (uint8_t)((crc >> 8) & 0xFFu);
    trunc[10] = (uint8_t)((crc >> 16) & 0xFFu);
    trunc[11] = (uint8_t)((crc >> 24) & 0xFFu);
    CHECK(tailrtc_sctp_feed_packet(srv, trunc, sizeof(trunc), now) == -3);

    /* Valid CRC but chunk length > packet length */
    memset(trunc, 0, sizeof(trunc));
    trunc[12] = 1;
    trunc[14] = 0x01;
    trunc[15] = 0x00; /* 256 > 4 */
    crc = tailrtc_crc32c(trunc, sizeof(trunc));
    trunc[8] = (uint8_t)(crc & 0xFFu);
    trunc[9] = (uint8_t)((crc >> 8) & 0xFFu);
    trunc[10] = (uint8_t)((crc >> 16) & 0xFFu);
    trunc[11] = (uint8_t)((crc >> 24) & 0xFFu);
    CHECK(tailrtc_sctp_feed_packet(srv, trunc, sizeof(trunc), now) == -3);
}

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static size_t build_raw_sctp_pkt(uint8_t *out, size_t cap, uint32_t vtag,
                                 const uint8_t *chunk, size_t chunk_len)
{
    CHECK(12u + chunk_len <= cap);
    put_be16(out + 0u, 5000u);
    put_be16(out + 2u, 5000u);
    put_be32(out + 4u, vtag);
    memset(out + 8u, 0, 4u);
    memcpy(out + 12u, chunk, chunk_len);
    size_t total = 12u + chunk_len;
    uint32_t crc = tailrtc_crc32c(out, total);
    out[8]  = (uint8_t)(crc & 0xFFu);
    out[9]  = (uint8_t)((crc >> 8) & 0xFFu);
    out[10] = (uint8_t)((crc >> 16) & 0xFFu);
    out[11] = (uint8_t)((crc >> 24) & 0xFFu);
    return total;
}

static size_t build_data_pkt(uint8_t *out, size_t cap, uint32_t vtag,
                             uint32_t tsn, uint16_t stream_id, uint16_t stream_seq,
                             uint32_t ppid, uint8_t flags,
                             const uint8_t *payload, size_t payload_len)
{
    uint8_t chunk[16 + 256];
    size_t clen = 16u + payload_len;
    size_t padded = (clen + 3u) & ~3u;
    CHECK(padded <= sizeof(chunk));
    memset(chunk, 0, padded);
    chunk[0] = 0u; /* DATA */
    chunk[1] = flags;
    put_be16(chunk + 2u, (uint16_t)clen);
    put_be32(chunk + 4u, tsn);
    put_be16(chunk + 8u, stream_id);
    put_be16(chunk + 10u, stream_seq);
    put_be32(chunk + 12u, ppid);
    if (payload_len > 0) {
        memcpy(chunk + 16u, payload, payload_len);
    }
    return build_raw_sctp_pkt(out, cap, vtag, chunk, padded);
}

/* Performs a synthetic INIT -> INIT-ACK -> COOKIE-ECHO handshake with a caller-chosen
 * peer_init_tsn, returning the server's verification tag and cookie. */
static void handshake_synthetic_peer(tailrtc_sctp_t *server, wire_queue_t *s_to_c,
                                     uint32_t peer_vtag, uint32_t peer_init_tsn,
                                     uint64_t now_ms, uint32_t *out_server_vtag,
                                     uint8_t out_cookie[48], int complete_handshake)
{
    uint8_t init_chunk[20];
    memset(init_chunk, 0, sizeof(init_chunk));
    init_chunk[0] = 1u; /* INIT */
    put_be16(init_chunk + 2u, 20u);
    put_be32(init_chunk + 4u, peer_vtag);
    put_be32(init_chunk + 8u, 262144u);
    put_be16(init_chunk + 12u, 64u);
    put_be16(init_chunk + 14u, 64u);
    put_be32(init_chunk + 16u, peer_init_tsn);

    uint8_t pkt[256];
    size_t plen = build_raw_sctp_pkt(pkt, sizeof(pkt), 0u, init_chunk, sizeof(init_chunk));
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 1u);

    pkt_slot_t *ack = &s_to_c->pkts[s_to_c->tail % WIRE_CAP];
    s_to_c->tail++;
    CHECK(ack->len >= 12u + 24u + 48u);
    CHECK(ack->data[12] == 2u); /* INIT-ACK */
    uint32_t srv_vtag = get_be32(ack->data + 12u + 4u);
    CHECK(srv_vtag != 0u);
    if (out_server_vtag) {
        *out_server_vtag = srv_vtag;
    }
    if (out_cookie) {
        memcpy(out_cookie, ack->data + 12u + 24u, 48u);
    }

    if (complete_handshake) {
        uint8_t ce_chunk[4 + 48];
        ce_chunk[0] = 10u; /* COOKIE-ECHO */
        ce_chunk[1] = 0u;
        put_be16(ce_chunk + 2u, (uint16_t)sizeof(ce_chunk));
        memcpy(ce_chunk + 4u, ack->data + 12u + 24u, 48u);
        plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, ce_chunk, sizeof(ce_chunk));
        CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms + 5ULL) == 0);
        CHECK(tailrtc_sctp_is_established(server) == 1);
        /* Drain COOKIE-ACK */
        s_to_c->tail = s_to_c->head;
    }
}

static void test_cookie_echo_adversarial(void)
{
    sctp_ep_t srv;
    sctp_ep_init(&srv, 0);

    uint64_t t0 = 100000ULL;
    uint32_t srv_vtag = 0;
    uint8_t cookie[48];
    handshake_synthetic_peer(srv.sctp, srv.wire, 0x12345678u, 1000u, t0, &srv_vtag, cookie, 0);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);

    uint8_t ce_chunk[4 + 48];
    uint8_t pkt[256];

    /* 1. Wrong outer verification tag */
    ce_chunk[0] = 10u; ce_chunk[1] = 0u; put_be16(ce_chunk + 2u, sizeof(ce_chunk));
    memcpy(ce_chunk + 4u, cookie, 48u);
    size_t plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag ^ 0x1u, ce_chunk, sizeof(ce_chunk));
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 + 10ULL) == -4);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);

    /* 2. Tampered cookie body (bit flip in peer_rwnd) */
    memcpy(ce_chunk + 4u, cookie, 48u);
    ce_chunk[4u + 20u] ^= 0x01u;
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, ce_chunk, sizeof(ce_chunk));
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 + 10ULL) == -4);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);

    /* 3. Tampered HMAC-SHA256 tag */
    memcpy(ce_chunk + 4u, cookie, 48u);
    ce_chunk[4u + 40u] ^= 0x80u;
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, ce_chunk, sizeof(ce_chunk));
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 + 10ULL) == -4);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);

    /* 4. Expired cookie (> 60s) and pre-timestamp cookie (now_ms < cookie_ts) */
    memcpy(ce_chunk + 4u, cookie, 48u);
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, ce_chunk, sizeof(ce_chunk));
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 + 60001ULL) == -4);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 - 1ULL) == -4);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 0);

    /* 5. Valid cookie within 60s window succeeds */
    CHECK(tailrtc_sctp_feed_packet(srv.sctp, pkt, plen, t0 + 59999ULL) == 0);
    CHECK(tailrtc_sctp_is_established(srv.sctp) == 1);

    sctp_ep_destroy(&srv);
}

static void test_fragment_mismatch_sack_hb_and_tsn_wrap(void)
{
    sctp_ep_t srv;
    sctp_ep_init(&srv, 0);
    tailrtc_sctp_t *server = srv.sctp;
    wire_queue_t *s_to_c = srv.wire;
    endpoint_ctx_t *s_ctx = srv.ctx;

    uint64_t now_ms = 5000ULL;
    uint32_t srv_vtag = 0;
    /* Start peer initial TSN at 0xFFFFFFFE to verify 32-bit TSN wraparound! */
    handshake_synthetic_peer(server, s_to_c, 0xCAFEBABEu, 0xFFFFFFFEu, now_ms, &srv_vtag, NULL, 1);

    uint8_t pkt[1500];
    size_t plen;

    /* 1. 32-bit TSN wraparound (0xFFFFFFFE -> 0x00000002) with out-of-order arrival */
    const uint32_t wrap_tsns[5] = {0xFFFFFFFEu, 0xFFFFFFFFu, 0x00000000u, 0x00000001u, 0x00000002u};
    const char *wrap_msgs[5] = {"M0", "M1", "M2", "M3", "M4"};
    /* Feed out-of-order: M1, M3, M4, then M0, then M2 */
    const int order[5] = {1, 3, 4, 0, 2};
    for (int i = 0; i < 5; i++) {
        int k = order[i];
        plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, wrap_tsns[k],
                              0u, (uint16_t)k, 51u, 0x03u,
                              (const uint8_t *)wrap_msgs[k], 2u);
        CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    }
    CHECK(s_ctx->ordered_log_count == 5);
    for (int i = 0; i < 5; i++) {
        CHECK(strcmp(s_ctx->ordered_log[i], wrap_msgs[i]) == 0);
    }
    /* Duplicate pre-wrap TSN 0xFFFFFFFE must be treated as duplicate, not re-delivered */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, 0xFFFFFFFEu,
                          0u, 0u, 51u, 0x03u, (const uint8_t *)"DUP", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_ctx->msg_count == 5);

    /* 2. Mismatched stream_id and stream_seq on continuation fragments */
    uint32_t next_tsn = 0x00000003u;
    /* Start B-only fragment on stream 0, ssn 10 */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 10u, 51u, 0x02u, (const uint8_t *)"AAA", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    /* Continuation E-only with wrong stream_id=1 -> must reset & drop */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          1u, 10u, 51u, 0x01u, (const uint8_t *)"BBB", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_ctx->msg_count == 5);
    /* Subsequent E-only with original stream_id=0, ssn=10 -> must also drop because state was reset */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 10u, 51u, 0x01u, (const uint8_t *)"CCC", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_ctx->msg_count == 5);

    /* Start B-only fragment on stream 0, ssn 11 */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 11u, 51u, 0x02u, (const uint8_t *)"DDD", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    /* Continuation E-only with wrong stream_seq=12 -> must reset & drop */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 12u, 51u, 0x01u, (const uint8_t *)"EEE", 3u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_ctx->msg_count == 5);

    /* Valid fragmented message after reset succeeds */
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 13u, 51u, 0x02u, (const uint8_t *)"HELLO_", 6u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    plen = build_data_pkt(pkt, sizeof(pkt), srv_vtag, next_tsn++,
                          0u, 13u, 51u, 0x01u, (const uint8_t *)"WORLD", 5u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_ctx->msg_count == 6);
    CHECK(s_ctx->last_msg_len == 11u && memcmp(s_ctx->last_msg, "HELLO_WORLD", 11u) == 0);

    /* 3. Truncated SACK gap blocks (num_gaps=5 but 0 gap block bytes) */
    uint8_t bad_sack[16];
    memset(bad_sack, 0, sizeof(bad_sack));
    bad_sack[0] = 3u; /* SACK */
    put_be16(bad_sack + 2u, 16u);
    put_be32(bad_sack + 4u, 0u);
    put_be32(bad_sack + 8u, 262144u);
    put_be16(bad_sack + 12u, 5u); /* claims 5 gap blocks (20 bytes) that don't exist */
    put_be16(bad_sack + 14u, 0u);
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, bad_sack, sizeof(bad_sack));
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);

    /* 4. Oversized PMTU-probe HEARTBEATs (1200-byte packet and 1384-byte chunk) must be
     * silently dropped without sending HEARTBEAT-ACK */
    s_to_c->tail = s_to_c->head;
    uint8_t pmtu_hb[1188]; /* 12-byte SCTP header + 1188-byte chunk = 1200-byte PMTU probe */
    memset(pmtu_hb, 0x41, sizeof(pmtu_hb));
    pmtu_hb[0] = 4u; /* HEARTBEAT */
    pmtu_hb[1] = 0u;
    put_be16(pmtu_hb + 2u, (uint16_t)sizeof(pmtu_hb));
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, pmtu_hb, sizeof(pmtu_hb));
    CHECK(plen == 1200u);
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_to_c->head == s_to_c->tail);

    uint8_t big_hb[1384];
    memset(big_hb, 0x42, sizeof(big_hb));
    big_hb[0] = 4u; /* HEARTBEAT */
    big_hb[1] = 0u;
    put_be16(big_hb + 2u, (uint16_t)sizeof(big_hb));
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, big_hb, sizeof(big_hb));
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_to_c->head == s_to_c->tail);

    /* Normal HEARTBEAT still elicits HEARTBEAT-ACK */
    uint8_t ok_hb[16];
    memset(ok_hb, 0x55, sizeof(ok_hb));
    ok_hb[0] = 4u;
    ok_hb[1] = 0u;
    put_be16(ok_hb + 2u, (uint16_t)sizeof(ok_hb));
    plen = build_raw_sctp_pkt(pkt, sizeof(pkt), srv_vtag, ok_hb, sizeof(ok_hb));
    CHECK(tailrtc_sctp_feed_packet(server, pkt, plen, now_ms) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 1u);
    CHECK(s_to_c->pkts[s_to_c->tail % WIRE_CAP].data[12] == 5u); /* HEARTBEAT-ACK */

    sctp_ep_destroy(&srv);
}

static void test_dtls_want_write_retry(void)
{
    sctp_ep_t cli, srv;
    sctp_ep_init(&cli, 1);
    sctp_ep_init(&srv, 0);
    tailrtc_sctp_t *client = cli.sctp;
    tailrtc_sctp_t *server = srv.sctp;
    wire_queue_t *c_to_s = cli.wire;
    wire_queue_t *s_to_c = srv.wire;
    endpoint_ctx_t *c_ctx = cli.ctx;

    uint64_t now_ms = 2000ULL;
    tailrtc_sctp_start(client, now_ms);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(tailrtc_sctp_is_established(client) == 1);
    CHECK(tailrtc_sctp_is_established(server) == 1);

    /* Open DCEP channel */
    uint8_t dcep_open[12 + 5];
    memset(dcep_open, 0, sizeof(dcep_open));
    dcep_open[0] = 0x03u;
    dcep_open[9] = 5u;
    memcpy(dcep_open + 12, "input", 5);
    CHECK(tailrtc_sctp_send_message(client, 0u, 50u, dcep_open, sizeof(dcep_open), now_ms) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(tailrtc_sctp_is_dc_open(server) == 1);

    /* Simulate 4 consecutive DTLS WANT_WRITE (rc == 0) returns on server -> client:
     * tick 1 calls sctp_flush_tx twice (drain_user_queue + tick), ticks 2 & 3 call it once each. */
    s_to_c->tail = s_to_c->head;
    s_to_c->want_write_count = 4;
    const char *payload = "WANT_WRITE_RETRY_PAYLOAD";
    CHECK(tailrtc_sctp_enqueue_text(server, payload, strlen(payload)) == 0);

    /* First 3 ticks consume all 4 WANT_WRITE returns: no packet emitted, tx_next_send must NOT advance */
    for (int i = 0; i < 3; i++) {
        tailrtc_sctp_tick(server, now_ms);
        CHECK(s_to_c->head == s_to_c->tail);
    }
    CHECK(s_to_c->want_write_count == 0);
    /* 4th tick at the EXACT SAME timestamp (well before 200ms RTO!) must immediately flush the chunk */
    tailrtc_sctp_tick(server, now_ms);
    CHECK(s_to_c->head - s_to_c->tail == 1u);

    /* Deliver to client and verify integrity */
    pkt_slot_t *p = &s_to_c->pkts[s_to_c->tail % WIRE_CAP];
    s_to_c->tail++;
    CHECK(tailrtc_sctp_feed_packet(client, p->data, p->len, now_ms) == 0);
    CHECK(c_ctx->msg_count == 1);
    CHECK(c_ctx->last_msg_len == strlen(payload));
    CHECK(memcmp(c_ctx->last_msg, payload, strlen(payload)) == 0);

    sctp_ep_destroy(&cli);
    sctp_ep_destroy(&srv);
}

static size_t build_sack_pkt(uint8_t *out, size_t cap, uint32_t vtag,
                             uint32_t cum_tsn, uint32_t a_rwnd,
                             const uint16_t *gap_starts, const uint16_t *gap_ends,
                             uint16_t num_gaps)
{
    uint8_t chunk[16 + 32 * 4];
    size_t clen = 16u + (size_t)num_gaps * 4u;
    CHECK(clen <= sizeof(chunk));
    memset(chunk, 0, clen);
    chunk[0] = 3u; /* SACK */
    chunk[1] = 0u;
    put_be16(chunk + 2u, (uint16_t)clen);
    put_be32(chunk + 4u, cum_tsn);
    put_be32(chunk + 8u, a_rwnd);
    put_be16(chunk + 12u, num_gaps);
    put_be16(chunk + 14u, 0u);
    for (uint16_t i = 0; i < num_gaps; i++) {
        put_be16(chunk + 16u + (size_t)i * 4u, gap_starts[i]);
        put_be16(chunk + 18u + (size_t)i * 4u, gap_ends[i]);
    }
    return build_raw_sctp_pkt(out, cap, vtag, chunk, clen);
}

static void test_withdrawn_sack_gap_ack(void)
{
    sctp_ep_t srv;
    sctp_ep_init(&srv, 0);
    tailrtc_sctp_t *server = srv.sctp;
    wire_queue_t *s_to_c = srv.wire;

    uint64_t now_ms = 10000ULL;
    uint32_t srv_vtag = 0;
    handshake_synthetic_peer(server, s_to_c, 0x11223344u, 100u, now_ms, &srv_vtag, NULL, 1);

    /* Send 3 chunks (TSN0, TSN1, TSN2) */
    uint8_t payload[2560];
    memset(payload, 'X', sizeof(payload));
    CHECK(tailrtc_sctp_send_message(server, 0u, 51u, payload, sizeof(payload), now_ms) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 3u);

    /* Read the 3 sent TSNs */
    uint32_t tsn0 = get_be32(s_to_c->pkts[(s_to_c->tail + 0u) % WIRE_CAP].data + 16u);
    uint32_t tsn1 = get_be32(s_to_c->pkts[(s_to_c->tail + 1u) % WIRE_CAP].data + 16u);
    uint32_t tsn2 = get_be32(s_to_c->pkts[(s_to_c->tail + 2u) % WIRE_CAP].data + 16u);
    CHECK(tsn1 == tsn0 + 1u && tsn2 == tsn0 + 2u);
    s_to_c->tail = s_to_c->head;

    /* SACK 1: cum_tsn = tsn0, gap-acks tsn2 (offset 2..2) */
    uint8_t sack_pkt[128];
    uint16_t gs[1] = {2u};
    uint16_t ge[1] = {2u};
    size_t plen = build_sack_pkt(sack_pkt, sizeof(sack_pkt), srv_vtag, tsn0, 262144u, gs, ge, 1u);
    CHECK(tailrtc_sctp_feed_packet(server, sack_pkt, plen, now_ms + 10ULL) == 0);

    /* SACK 2: peer withdraws (reneges) gap ACK for tsn2 — cum_tsn still tsn0, 0 gaps */
    plen = build_sack_pkt(sack_pkt, sizeof(sack_pkt), srv_vtag, tsn0, 262144u, NULL, NULL, 0u);
    CHECK(tailrtc_sctp_feed_packet(server, sack_pkt, plen, now_ms + 20ULL) == 0);

    /* Advance past T3 RTO (200 ms): BOTH tsn1 AND reneged tsn2 must be retransmitted! */
    s_to_c->tail = s_to_c->head;
    tailrtc_sctp_tick(server, now_ms + 250ULL);
    CHECK(s_to_c->head - s_to_c->tail == 2u);
    uint32_t rtx0 = get_be32(s_to_c->pkts[(s_to_c->tail + 0u) % WIRE_CAP].data + 16u);
    uint32_t rtx1 = get_be32(s_to_c->pkts[(s_to_c->tail + 1u) % WIRE_CAP].data + 16u);
    CHECK(rtx0 == tsn1 && rtx1 == tsn2);

    sctp_ep_destroy(&srv);
}

static void test_zero_rwnd_probe(void)
{
    sctp_ep_t srv;
    sctp_ep_init(&srv, 0);
    tailrtc_sctp_t *server = srv.sctp;
    wire_queue_t *s_to_c = srv.wire;

    uint64_t now_ms = 20000ULL;
    uint32_t srv_vtag = 0;
    handshake_synthetic_peer(server, s_to_c, 0x55667788u, 200u, now_ms, &srv_vtag, NULL, 1);

    /* Send 1 chunk and ACK it with a_rwnd = 0 (peer receive window closed) */
    const uint8_t init_msg[] = "probe-setup";
    CHECK(tailrtc_sctp_send_message(server, 0u, 51u, init_msg, sizeof(init_msg), now_ms) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 1u);
    uint32_t tsn0 = get_be32(s_to_c->pkts[s_to_c->tail % WIRE_CAP].data + 16u);
    s_to_c->tail = s_to_c->head;

    uint8_t sack_pkt[128];
    size_t plen = build_sack_pkt(sack_pkt, sizeof(sack_pkt), srv_vtag, tsn0, 0u, NULL, NULL, 0u);
    CHECK(tailrtc_sctp_feed_packet(server, sack_pkt, plen, now_ms + 10ULL) == 0);

    /* Enqueue a 5-chunk message while peer_a_rwnd == 0 and flight_bytes == 0:
     * MUST emit ONLY 1 zero-window probe packet, NOT a burst of 5! */
    uint8_t big_msg[5000];
    memset(big_msg, 'Z', sizeof(big_msg));
    CHECK(tailrtc_sctp_send_message(server, 0u, 51u, big_msg, sizeof(big_msg), now_ms + 20ULL) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 1u);

    /* Additional ticks before T3 RTO must NOT send more chunks while flight_bytes > 0 */
    tailrtc_sctp_tick(server, now_ms + 50ULL);
    CHECK(s_to_c->head - s_to_c->tail == 1u);

    /* Once peer reopens window (a_rwnd = 65536), remaining 4 chunks flush immediately */
    uint32_t probe_tsn = get_be32(s_to_c->pkts[s_to_c->tail % WIRE_CAP].data + 16u);
    s_to_c->tail = s_to_c->head;
    plen = build_sack_pkt(sack_pkt, sizeof(sack_pkt), srv_vtag, probe_tsn, 65536u, NULL, NULL, 0u);
    CHECK(tailrtc_sctp_feed_packet(server, sack_pkt, plen, now_ms + 60ULL) == 0);
    CHECK(s_to_c->head - s_to_c->tail == 4u);

    sctp_ep_destroy(&srv);
}

static void test_peer_max_message_size_enforcement(void)
{
    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);

    const char *offer_small_mms =
        "v=0\r\n"
        "o=- 999 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:mmsufrag\r\n"
        "a=ice-pwd:mmspassword1234567890123\r\n"
        "a=fingerprint:sha-256 11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:AA:BB:CC:DD:EE:FF:00\r\n"
        "a=setup:actpass\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=fmtp:104 packetization-mode=1;profile-level-id=640032\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=mid:1\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:1024\r\n";

    const char *host_ips[] = {"127.0.0.1"};
    char answer[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_small_mms, host_ips, 1, answer, sizeof(answer)) == 0);

    char buf[2048];
    memset(buf, 'A', sizeof(buf));
    /* Exceeding peer's a=max-message-size:1024 must return -1 (size error), NOT -2 (not connected) */
    CHECK(tailrtc_send_datachannel(rtc, buf, 1025u) == -1);
    /* Within peer's 1024 limit passes size check and returns -2 (not connected yet) */
    CHECK(tailrtc_send_datachannel(rtc, buf, 1024u) == -2);

    tailrtc_destroy(rtc);
}

int main(void)
{
    test_crc32c();

    sctp_ep_t cli, srv;
    sctp_ep_init(&cli, 1);
    sctp_ep_init(&srv, 0);
    tailrtc_sctp_t *client = cli.sctp;
    tailrtc_sctp_t *server = srv.sctp;
    wire_queue_t *c_to_s = cli.wire;
    wire_queue_t *s_to_c = srv.wire;
    endpoint_ctx_t *c_ctx = cli.ctx;
    endpoint_ctx_t *s_ctx = srv.ctx;

    /* Adversarial malformed packets before handshake */
    test_malformed_packets(server);

    /* 1. 4-way handshake */
    uint64_t now_ms = 1000ULL;
    tailrtc_sctp_start(client, now_ms);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(tailrtc_sctp_is_established(client) == 1);
    CHECK(tailrtc_sctp_is_established(server) == 1);

    /* 2. DCEP DATA_CHANNEL_OPEN ("input") -> DATA_CHANNEL_ACK */
    const char *label = "input";
    uint8_t dcep_open[12 + 5];
    memset(dcep_open, 0, sizeof(dcep_open));
    dcep_open[0] = 0x03u; /* DATA_CHANNEL_OPEN */
    dcep_open[1] = 0x00u; /* RELIABLE */
    dcep_open[9] = 5u;    /* label_len = 5 */
    memcpy(dcep_open + 12, label, 5);
    CHECK(tailrtc_sctp_send_message(client, 0u, 50u, dcep_open, sizeof(dcep_open), now_ms) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(s_ctx->dc_open_count == 1);
    CHECK(strcmp(s_ctx->dc_label, "input") == 0);
    CHECK(tailrtc_sctp_is_dc_open(server) == 1);
    CHECK(tailrtc_sctp_is_dc_open(client) == 1);

    /* 3. Small bidirectional messages + empty string */
    const char *msg_c2s = "{\"type\":\"mouse-move\",\"x\":100}";
    CHECK(tailrtc_sctp_enqueue_text(client, msg_c2s, strlen(msg_c2s)) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(s_ctx->msg_count == 1);
    CHECK(s_ctx->last_msg_len == strlen(msg_c2s));
    CHECK(memcmp(s_ctx->last_msg, msg_c2s, strlen(msg_c2s)) == 0);

    const char *msg_s2c = "{\"type\":\"cursor\",\"shape\":\"pointer\"}";
    CHECK(tailrtc_sctp_enqueue_text(server, msg_s2c, strlen(msg_s2c)) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(c_ctx->msg_count == 1);
    CHECK(c_ctx->last_msg_len == strlen(msg_s2c));
    CHECK(memcmp(c_ctx->last_msg, msg_s2c, strlen(msg_s2c)) == 0);

    /* Empty string */
    CHECK(tailrtc_sctp_enqueue_text(server, "", 0u) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 10);
    CHECK(c_ctx->msg_count == 2);
    CHECK(c_ctx->last_msg_len == 0u);

    /* 4. 80 KiB fragmented message + ordering sentinel (clean, byte-for-byte integrity verified) */
    uint8_t *big = (uint8_t *)malloc(81920u);
    CHECK(big != NULL);
    for (size_t i = 0; i < 81920u; i++) {
        big[i] = (uint8_t)('A' + (i % 26u));
    }
    c_ctx->expected_80k = big;
    CHECK(tailrtc_sctp_enqueue_text(server, (const char *)big, 81920u) == 0);
    CHECK(tailrtc_sctp_enqueue_text(server, "ORDER_SENTINEL", 14u) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 40);
    CHECK(c_ctx->saw_80k == 1);
    CHECK(c_ctx->saw_80k_match == 1);
    CHECK(c_ctx->saw_sentinel == 1);
    CHECK(c_ctx->sentinel_after_80k == 1);

    /* 5. Simulated packet loss (~14% drops) + SACK + fast-rtx & T3-rtx retransmission on 80 KiB */
    c_ctx->saw_80k = 0;
    c_ctx->saw_80k_match = 0;
    c_ctx->saw_sentinel = 0;
    c_ctx->sentinel_after_80k = 0;
    s_to_c->drop_every_n = 7; /* drop every 7th packet from server -> client */
    s_to_c->dropped_count = 0;

    CHECK(tailrtc_sctp_enqueue_text(server, (const char *)big, 81920u) == 0);
    CHECK(tailrtc_sctp_enqueue_text(server, "ORDER_SENTINEL", 14u) == 0);
    pump_wires(client, c_to_s, server, s_to_c, &now_ms, 200);
    CHECK(s_to_c->dropped_count >= 5);
    CHECK(c_ctx->saw_80k == 1);
    CHECK(c_ctx->saw_80k_match == 1);
    CHECK(c_ctx->saw_sentinel == 1);
    CHECK(c_ctx->sentinel_after_80k == 1);

    /* Oversized message rejected cleanly */
    CHECK(tailrtc_sctp_enqueue_text(server, (const char *)big, TAILRTC_SCTP_MAX_MSG_SIZE + 1u) < 0);

    free(big);
    sctp_ep_destroy(&cli);
    sctp_ep_destroy(&srv);

    test_cookie_echo_adversarial();
    test_fragment_mismatch_sack_hb_and_tsn_wrap();
    test_dtls_want_write_retry();
    test_withdrawn_sack_gap_ack();
    test_zero_rwnd_probe();
    test_peer_max_message_size_enforcement();

    printf("test_sctp: PASS\n");
    return 0;
}
