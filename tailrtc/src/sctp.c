#include "tailrtc_internal.h"

#if !defined(_WIN32) && !defined(__APPLE__)
#include <mbedtls/entropy.h>
#endif
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>

#include <stdlib.h>
#include <string.h>

/* RFC 4960 chunk types */
#define SCTP_CHUNK_DATA              0u
#define SCTP_CHUNK_INIT              1u
#define SCTP_CHUNK_INIT_ACK          2u
#define SCTP_CHUNK_SACK              3u
#define SCTP_CHUNK_HEARTBEAT         4u
#define SCTP_CHUNK_HEARTBEAT_ACK     5u
#define SCTP_CHUNK_ABORT             6u
#define SCTP_CHUNK_SHUTDOWN          7u
#define SCTP_CHUNK_SHUTDOWN_ACK      8u
#define SCTP_CHUNK_COOKIE_ECHO       10u
#define SCTP_CHUNK_COOKIE_ACK        11u
#define SCTP_CHUNK_SHUTDOWN_COMPLETE 14u
#define SCTP_CHUNK_FORWARD_TSN       192u

/* DATA chunk flags */
#define SCTP_DATA_FLAG_E 0x01u
#define SCTP_DATA_FLAG_B 0x02u
#define SCTP_DATA_FLAG_U 0x04u

/* WebRTC DataChannel PPIDs (RFC 8831) */
#define SCTP_PPID_DCEP         50u
#define SCTP_PPID_STRING       51u
#define SCTP_PPID_BINARY       53u
#define SCTP_PPID_STRING_EMPTY 56u
#define SCTP_PPID_BINARY_EMPTY 57u

/* DCEP message types (RFC 8832) */
#define DCEP_TYPE_ACK  0x02u
#define DCEP_TYPE_OPEN 0x03u

#define SCTP_COOKIE_MAGIC                0x54524331u /* "TRC1" */
#define SCTP_COOKIE_SIZE                 48u
#define SCTP_PARAM_STATE_COOKIE          0x0007u
#define SCTP_PARAM_FORWARD_TSN_SUPPORTED 0xC000u

#define SCTP_MAX_CHUNK_PAYLOAD 1024u
#define SCTP_TX_WINDOW         512u
#define SCTP_TX_MASK           (SCTP_TX_WINDOW - 1u)
#define SCTP_RX_OOO_SLOTS      128u
#define SCTP_RX_OOO_MASK       (SCTP_RX_OOO_SLOTS - 1u)
#define SCTP_TX_MSG_RING_CAP   32u
#define SCTP_TX_MSG_BUF_CAP    524288u /* 512 KiB zero-alloc message queue */
#define SCTP_MAX_STREAMS       64u
#define SCTP_DEFAULT_RWND      262144u

typedef enum {
    SCTP_STATE_CLOSED = 0,
    SCTP_STATE_COOKIE_WAIT,
    SCTP_STATE_COOKIE_ECHOED,
    SCTP_STATE_ESTABLISHED
} sctp_state_t;

typedef struct sctp_tx_chunk_s {
    uint32_t tsn;
    uint32_t ppid;
    uint16_t stream_id;
    uint16_t stream_seq;
    uint16_t len;
    uint8_t flags;
    uint8_t sent;
    uint8_t sacked;
    uint8_t miss_indications;
    uint64_t send_ms;
    uint8_t data[SCTP_MAX_CHUNK_PAYLOAD];
} sctp_tx_chunk_t;

typedef struct sctp_rx_ooo_s {
    uint8_t valid;
    uint8_t delivered;
    uint8_t flags;
    uint16_t stream_id;
    uint16_t stream_seq;
    uint16_t len;
    uint32_t tsn;
    uint32_t ppid;
    uint8_t data[1200];
} sctp_rx_ooo_t;

typedef struct sctp_tx_msg_desc_s {
    uint32_t buf_offset;
    uint32_t len;
    uint32_t ppid;
    uint16_t stream_id;
} sctp_tx_msg_desc_t;

struct tailrtc_sctp_s {
    tailrtc_sctp_config_t cfg;
    sctp_state_t state;

    uint32_t local_vtag;
    uint32_t peer_vtag;
    uint32_t local_init_tsn;
    uint32_t next_tsn;
    uint32_t peer_cum_tsn;
    int has_peer_tsn;

    uint32_t peer_a_rwnd;
    uint32_t cwnd;
    uint32_t ssthresh;
    uint32_t flight_bytes;

    uint8_t cookie_secret[32];
    uint8_t peer_cookie[512];
    size_t peer_cookie_len;

    /* Timers */
    uint64_t t1_expire_ms;
    int t1_active;
    uint64_t t3_expire_ms;
    int t3_active;
    uint64_t rto_ms;
    uint64_t sack_expire_ms;
    int sack_pending;
    uint32_t rx_unacked_pkts;
    uint32_t dup_tsns[8];
    size_t dup_tsn_count;

    /* Per-stream outbound and inbound SSN */
    uint16_t out_ssn[SCTP_MAX_STREAMS];
    uint16_t in_ssn[SCTP_MAX_STREAMS];

    /* DataChannel state */
    _Atomic int established_atomic;
    _Atomic int dc_open_atomic;
    _Atomic uint16_t dc_stream_id_atomic;

    /* Outbound in-flight chunk ring (I/O-thread-only) */
    sctp_tx_chunk_t tx_chunks[SCTP_TX_WINDOW];
    uint32_t tx_tail;      /* oldest unacked */
    uint32_t tx_next_send; /* next unsent */
    uint32_t tx_head;      /* next free slot */

    /* Thread-safe outbound user message queue (API thread -> I/O thread) */
    tailrtc_mutex_t tx_msg_lock;
    sctp_tx_msg_desc_t tx_msgs[SCTP_TX_MSG_RING_CAP];
    uint32_t tx_msg_head;
    uint32_t tx_msg_tail;
    uint32_t tx_buf_head;
    uint32_t tx_buf_tail;
    uint8_t tx_msg_buf[SCTP_TX_MSG_BUF_CAP];

    /* Inbound out-of-order chunk buffer & ordered message reassembly */
    sctp_rx_ooo_t rx_ooo[SCTP_RX_OOO_SLOTS];
    int rx_msg_in_progress;
    uint16_t rx_msg_stream_id;
    uint16_t rx_msg_stream_seq;
    uint32_t rx_msg_ppid;
    size_t rx_msg_len;
    uint8_t rx_msg_buf[TAILRTC_SCTP_MAX_MSG_SIZE];
};

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static uint32_t rd_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFu);
    p[1] = (uint8_t)(v & 0xFFu);
}

static void wr_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* Serial number arithmetic (RFC 1982) for 32-bit TSNs */
static int tsn_lt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static int tsn_le(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) <= 0;
}

static int tsn_gt(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

static void sctp_advance_in_ssn(tailrtc_sctp_t *sctp, uint16_t stream_id, uint16_t completed_ssn)
{
    uint16_t *cur = &sctp->in_ssn[stream_id % SCTP_MAX_STREAMS];
    uint16_t next = (uint16_t)(completed_ssn + 1u);
    if ((int16_t)(next - *cur) > 0) {
        *cur = next;
    }
}

/* ---- CRC-32C (Castagnoli, reflected polynomial 0x82F63B78) ---- */
static uint32_t s_crc32c_table[256];
static tailrtc_once_t s_crc32c_once = TAILRTC_ONCE_INIT;

static void crc32c_init_table(void)
{
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1u) ? (0x82F63B78u ^ (c >> 1)) : (c >> 1);
        }
        s_crc32c_table[i] = c;
    }
}

static uint32_t crc32c_update(uint32_t crc, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc = s_crc32c_table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc;
}

uint32_t tailrtc_crc32c(const uint8_t *data, size_t len)
{
    tailrtc_once(&s_crc32c_once, crc32c_init_table);
    if (!data && len > 0) {
        return 0;
    }
    return ~crc32c_update(0xFFFFFFFFu, data, len);
}

static uint32_t sctp_packet_crc32c(const uint8_t *pkt, size_t len)
{
    tailrtc_once(&s_crc32c_once, crc32c_init_table);
    static const uint8_t k_zero4[4] = {0, 0, 0, 0};
    uint32_t c = 0xFFFFFFFFu;
    c = crc32c_update(c, pkt, 8u);
    c = crc32c_update(c, k_zero4, 4u);
    if (len > 12u) {
        c = crc32c_update(c, pkt + 12u, len - 12u);
    }
    return ~c;
}

static int sctp_random_bytes(uint8_t *out, size_t len)
{
#if defined(_WIN32)
    return tailrtc_cng_random(NULL, out, len) == 0 ? 0 : -1;
#elif defined(__APPLE__)
    return tailrtc_apple_random(NULL, out, len) == 0 ? 0 : -1;
#else
    mbedtls_entropy_context ent;
    mbedtls_entropy_init(&ent);
    int rc = mbedtls_entropy_func(&ent, out, len);
    mbedtls_entropy_free(&ent);
    return (rc == 0) ? 0 : -1;
#endif
}

static bool sctp_compute_cookie_mac(const uint8_t secret[32],
                                    const uint8_t body[32],
                                    uint8_t out_mac[16])
{
    uint8_t digest[32];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!md || mbedtls_md_hmac(md, secret, 32u, body, 32u, digest) != 0) {
        mbedtls_platform_zeroize(digest, sizeof(digest));
        return false;
    }
    memcpy(out_mac, digest, 16u);
    mbedtls_platform_zeroize(digest, sizeof(digest));
    return true;
}

static int sctp_send_raw_packet(tailrtc_sctp_t *sctp,
                                uint32_t vtag,
                                const uint8_t *chunks,
                                size_t chunks_len)
{
    if (!sctp || !sctp->cfg.send_cb || 12u + chunks_len > 1400u) {
        return -1;
    }
    uint8_t pkt[1400];
    wr_be16(pkt + 0, sctp->cfg.local_port);
    wr_be16(pkt + 2, sctp->cfg.remote_port);
    wr_be32(pkt + 4, vtag);
    wr_le32(pkt + 8, 0u);
    memcpy(pkt + 12, chunks, chunks_len);
    size_t total_len = 12u + chunks_len;
    uint32_t crc = sctp_packet_crc32c(pkt, total_len);
    wr_le32(pkt + 8, crc);
    return sctp->cfg.send_cb(sctp->cfg.cb_ctx, pkt, total_len);
}

static void sctp_send_init(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    uint8_t chunk[24];
    chunk[0] = SCTP_CHUNK_INIT;
    chunk[1] = 0u;
    wr_be16(chunk + 2, 24u);
    wr_be32(chunk + 4, sctp->local_vtag);
    wr_be32(chunk + 8, SCTP_DEFAULT_RWND);
    wr_be16(chunk + 12, SCTP_MAX_STREAMS);
    wr_be16(chunk + 14, SCTP_MAX_STREAMS);
    wr_be32(chunk + 16, sctp->local_init_tsn);
    /* RFC 3758 §3.3.1: Forward-TSN-Supported parameter (type=0xC000, len=4) */
    wr_be16(chunk + 20, SCTP_PARAM_FORWARD_TSN_SUPPORTED);
    wr_be16(chunk + 22, 4u);

    (void)sctp_send_raw_packet(sctp, 0u, chunk, sizeof(chunk));
    sctp->t1_active = 1;
    sctp->t1_expire_ms = now_ms + sctp->rto_ms;
}

static void sctp_send_init_ack(tailrtc_sctp_t *sctp,
                               uint32_t peer_vtag,
                               uint32_t peer_init_tsn,
                               uint32_t peer_rwnd,
                               uint64_t now_ms)
{
    uint8_t cookie[SCTP_COOKIE_SIZE];
    wr_be32(cookie + 0, SCTP_COOKIE_MAGIC);
    wr_be32(cookie + 4, sctp->local_vtag);
    wr_be32(cookie + 8, peer_vtag);
    wr_be32(cookie + 12, sctp->local_init_tsn);
    wr_be32(cookie + 16, peer_init_tsn);
    wr_be32(cookie + 20, peer_rwnd);
    wr_be32(cookie + 24, (uint32_t)(now_ms >> 32));
    wr_be32(cookie + 28, (uint32_t)(now_ms & 0xFFFFFFFFu));
    if (!sctp_compute_cookie_mac(sctp->cookie_secret, cookie, cookie + 32)) {
        return; /* fail closed: drop INIT if HMAC fails */
    }

    uint8_t chunk[20 + 4 + SCTP_COOKIE_SIZE + 4];
    chunk[0] = SCTP_CHUNK_INIT_ACK;
    chunk[1] = 0u;
    wr_be16(chunk + 2, (uint16_t)sizeof(chunk));
    wr_be32(chunk + 4, sctp->local_vtag);
    wr_be32(chunk + 8, SCTP_DEFAULT_RWND);
    wr_be16(chunk + 12, SCTP_MAX_STREAMS);
    wr_be16(chunk + 14, SCTP_MAX_STREAMS);
    wr_be32(chunk + 16, sctp->local_init_tsn);
    /* State Cookie parameter (TLV) */
    wr_be16(chunk + 20, SCTP_PARAM_STATE_COOKIE);
    wr_be16(chunk + 22, (uint16_t)(4u + SCTP_COOKIE_SIZE));
    memcpy(chunk + 24, cookie, SCTP_COOKIE_SIZE);
    /* RFC 3758 §3.3.1: Forward-TSN-Supported parameter (type=0xC000, len=4) */
    wr_be16(chunk + 24 + SCTP_COOKIE_SIZE, SCTP_PARAM_FORWARD_TSN_SUPPORTED);
    wr_be16(chunk + 26 + SCTP_COOKIE_SIZE, 4u);

    (void)sctp_send_raw_packet(sctp, peer_vtag, chunk, sizeof(chunk));
}

static void sctp_send_cookie_echo(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (sctp->peer_cookie_len == 0 || sctp->peer_cookie_len > sizeof(sctp->peer_cookie)) {
        return;
    }
    uint8_t chunk[4 + sizeof(sctp->peer_cookie) + 4];
    size_t clen = 4u + sctp->peer_cookie_len;
    size_t padded = (clen + 3u) & ~3u;
    memset(chunk, 0, padded);
    chunk[0] = SCTP_CHUNK_COOKIE_ECHO;
    chunk[1] = 0u;
    wr_be16(chunk + 2, (uint16_t)clen);
    memcpy(chunk + 4, sctp->peer_cookie, sctp->peer_cookie_len);

    (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, padded);
    sctp->t1_active = 1;
    sctp->t1_expire_ms = now_ms + sctp->rto_ms;
}

static void sctp_send_cookie_ack(tailrtc_sctp_t *sctp)
{
    uint8_t chunk[4];
    chunk[0] = SCTP_CHUNK_COOKIE_ACK;
    chunk[1] = 0u;
    wr_be16(chunk + 2, 4u);
    (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, sizeof(chunk));
}

static void sctp_send_sack(tailrtc_sctp_t *sctp)
{
    if (!sctp->has_peer_tsn || sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }
    uint16_t gap_starts[32];
    uint16_t gap_ends[32];
    uint16_t gap_count = 0;

    int in_gap = 0;
    for (uint32_t d = 1u; d < SCTP_RX_OOO_SLOTS; d++) {
        uint32_t tsn = sctp->peer_cum_tsn + d;
        const sctp_rx_ooo_t *slot = &sctp->rx_ooo[tsn & SCTP_RX_OOO_MASK];
        int present = (slot->valid && slot->tsn == tsn);
        if (present && !in_gap) {
            if (gap_count < 32u) {
                gap_starts[gap_count] = (uint16_t)d;
                gap_ends[gap_count] = (uint16_t)d;
                in_gap = 1;
            }
        } else if (present && in_gap) {
            gap_ends[gap_count] = (uint16_t)d;
        } else if (!present && in_gap) {
            gap_count++;
            in_gap = 0;
        }
    }
    if (in_gap) {
        gap_count++;
    }

    uint16_t dup_count = (uint16_t)sctp->dup_tsn_count;
    size_t clen = 16u + (size_t)gap_count * 4u + (size_t)dup_count * 4u;
    uint8_t chunk[16 + 32 * 4 + 8 * 4];
    chunk[0] = SCTP_CHUNK_SACK;
    chunk[1] = 0u;
    wr_be16(chunk + 2, (uint16_t)clen);
    wr_be32(chunk + 4, sctp->peer_cum_tsn);
    uint32_t rwnd = SCTP_DEFAULT_RWND;
    if (sctp->rx_msg_len < SCTP_DEFAULT_RWND - 65536u) {
        rwnd = (uint32_t)(SCTP_DEFAULT_RWND - sctp->rx_msg_len);
    } else {
        rwnd = 65536u;
    }
    wr_be32(chunk + 8, rwnd);
    wr_be16(chunk + 12, gap_count);
    wr_be16(chunk + 14, dup_count);

    size_t off = 16u;
    for (uint16_t i = 0; i < gap_count; i++) {
        wr_be16(chunk + off, gap_starts[i]);
        wr_be16(chunk + off + 2u, gap_ends[i]);
        off += 4u;
    }
    for (uint16_t i = 0; i < dup_count; i++) {
        wr_be32(chunk + off, sctp->dup_tsns[i]);
        off += 4u;
    }

    sctp->dup_tsn_count = 0;
    sctp->rx_unacked_pkts = 0;
    sctp->sack_pending = 0;
    (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, clen);
}

static int sctp_send_data_chunk(tailrtc_sctp_t *sctp, const sctp_tx_chunk_t *c)
{
    uint8_t chunk[16 + SCTP_MAX_CHUNK_PAYLOAD + 4];
    size_t clen = 16u + (size_t)c->len;
    size_t padded = (clen + 3u) & ~3u;
    memset(chunk + clen, 0, padded - clen);

    chunk[0] = SCTP_CHUNK_DATA;
    chunk[1] = c->flags;
    wr_be16(chunk + 2, (uint16_t)clen);
    wr_be32(chunk + 4, c->tsn);
    wr_be16(chunk + 8, c->stream_id);
    wr_be16(chunk + 10, c->stream_seq);
    wr_be32(chunk + 12, c->ppid);
    if (c->len > 0) {
        memcpy(chunk + 16, c->data, c->len);
    }
    return sctp_send_raw_packet(sctp, sctp->peer_vtag, chunk, padded);
}

static void sctp_flush_tx(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }

    uint32_t limit = sctp->cwnd;
    if (sctp->peer_a_rwnd < limit) {
        limit = sctp->peer_a_rwnd;
    }

    while (sctp->tx_next_send != sctp->tx_head) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_next_send & SCTP_TX_MASK];
        if (sctp->peer_a_rwnd == 0u) {
            /* RFC 9260 §6.1: zero-window probe — allow at most 1 packet in flight */
            if (sctp->flight_bytes > 0u) {
                break;
            }
        } else if (sctp->flight_bytes > 0u && sctp->flight_bytes + c->len > limit) {
            break;
        }
        int rc = sctp_send_data_chunk(sctp, c);
        if (rc <= 0) {
            break;
        }
        c->sent = 1u;
        c->send_ms = now_ms;
        sctp->flight_bytes += c->len;
        sctp->tx_next_send++;
        if (!sctp->t3_active) {
            sctp->t3_active = 1;
            sctp->t3_expire_ms = now_ms + sctp->rto_ms;
        }
        if (sctp->peer_a_rwnd == 0u) {
            break; /* sent the single zero-window probe */
        }
    }
}

static int sctp_enqueue_chunks(tailrtc_sctp_t *sctp,
                               uint16_t stream_id,
                               uint32_t ppid,
                               const uint8_t *data,
                               size_t len,
                               uint64_t now_ms)
{
    if (len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        return -1;
    }
    uint8_t zero_byte = 0u;
    if (len == 0) {
        /* RFC 8831 §6.6: empty DataChannel message uses 1 zero byte with PPID 56/57 */
        data = &zero_byte;
        len = 1u;
        if (ppid == SCTP_PPID_STRING) {
            ppid = SCTP_PPID_STRING_EMPTY;
        } else if (ppid == SCTP_PPID_BINARY) {
            ppid = SCTP_PPID_BINARY_EMPTY;
        }
    }

    uint32_t n_chunks = (uint32_t)((len + SCTP_MAX_CHUNK_PAYLOAD - 1u) / SCTP_MAX_CHUNK_PAYLOAD);
    uint32_t used = sctp->tx_head - sctp->tx_tail;
    if (used + n_chunks > SCTP_TX_WINDOW) {
        return -2; /* ring temporarily full */
    }

    uint16_t ssn = sctp->out_ssn[stream_id % SCTP_MAX_STREAMS]++;
    size_t off = 0;
    for (uint32_t i = 0; i < n_chunks; i++) {
        size_t rem = len - off;
        size_t clen = rem > SCTP_MAX_CHUNK_PAYLOAD ? SCTP_MAX_CHUNK_PAYLOAD : rem;
        sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_head & SCTP_TX_MASK];
        c->tsn = sctp->next_tsn++;
        c->ppid = ppid;
        c->stream_id = stream_id;
        c->stream_seq = ssn;
        c->len = (uint16_t)clen;
        c->flags = 0u;
        if (i == 0u) c->flags |= SCTP_DATA_FLAG_B;
        if (i + 1u == n_chunks) c->flags |= SCTP_DATA_FLAG_E;
        c->sent = 0u;
        c->sacked = 0u;
        c->miss_indications = 0u;
        c->send_ms = 0u;
        memcpy(c->data, data + off, clen);
        sctp->tx_head++;
        off += clen;
    }

    sctp_flush_tx(sctp, now_ms);
    return 0;
}

static void sctp_drain_user_queue(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED) {
        return;
    }

    for (;;) {
        sctp_tx_msg_desc_t desc;
        tailrtc_mutex_lock(&sctp->tx_msg_lock);
        if (sctp->tx_msg_tail == sctp->tx_msg_head) {
            tailrtc_mutex_unlock(&sctp->tx_msg_lock);
            break;
        }
        desc = sctp->tx_msgs[sctp->tx_msg_tail % SCTP_TX_MSG_RING_CAP];

        uint32_t eff_len = desc.len == 0u ? 1u : desc.len;
        uint32_t n_chunks = (eff_len + SCTP_MAX_CHUNK_PAYLOAD - 1u) / SCTP_MAX_CHUNK_PAYLOAD;
        uint32_t used = sctp->tx_head - sctp->tx_tail;
        if (used + n_chunks > SCTP_TX_WINDOW) {
            tailrtc_mutex_unlock(&sctp->tx_msg_lock);
            break;
        }

        /* Copy directly from circular buffer into chunk ring while holding lock */
        uint16_t ssn = sctp->out_ssn[desc.stream_id % SCTP_MAX_STREAMS]++;
        uint32_t ppid = desc.ppid;
        if (desc.len == 0u) {
            sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_head & SCTP_TX_MASK];
            c->tsn = sctp->next_tsn++;
            c->ppid = (ppid == SCTP_PPID_STRING) ? SCTP_PPID_STRING_EMPTY : ppid;
            c->stream_id = desc.stream_id;
            c->stream_seq = ssn;
            c->len = 1u;
            c->flags = SCTP_DATA_FLAG_B | SCTP_DATA_FLAG_E;
            c->sent = 0u;
            c->sacked = 0u;
            c->miss_indications = 0u;
            c->send_ms = 0u;
            c->data[0] = 0u;
            sctp->tx_head++;
        } else {
            uint32_t off = 0u;
            for (uint32_t i = 0u; i < n_chunks; i++) {
                uint32_t rem = desc.len - off;
                uint32_t clen = rem > SCTP_MAX_CHUNK_PAYLOAD ? SCTP_MAX_CHUNK_PAYLOAD : rem;
                sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_head & SCTP_TX_MASK];
                c->tsn = sctp->next_tsn++;
                c->ppid = ppid;
                c->stream_id = desc.stream_id;
                c->stream_seq = ssn;
                c->len = (uint16_t)clen;
                c->flags = 0u;
                if (i == 0u) c->flags |= SCTP_DATA_FLAG_B;
                if (i + 1u == n_chunks) c->flags |= SCTP_DATA_FLAG_E;
                c->sent = 0u;
                c->sacked = 0u;
                c->miss_indications = 0u;
                c->send_ms = 0u;

                uint32_t bpos = (desc.buf_offset + off) % SCTP_TX_MSG_BUF_CAP;
                uint32_t first = SCTP_TX_MSG_BUF_CAP - bpos;
                if (first >= clen) {
                    memcpy(c->data, sctp->tx_msg_buf + bpos, clen);
                } else {
                    memcpy(c->data, sctp->tx_msg_buf + bpos, first);
                    memcpy(c->data + first, sctp->tx_msg_buf, clen - first);
                }
                sctp->tx_head++;
                off += clen;
            }
        }

        sctp->tx_buf_tail += desc.len;
        sctp->tx_msg_tail++;
        tailrtc_mutex_unlock(&sctp->tx_msg_lock);

        sctp_flush_tx(sctp, now_ms);
    }
}

static void sctp_dispatch_message(tailrtc_sctp_t *sctp,
                                  uint16_t stream_id,
                                  uint32_t ppid,
                                  const uint8_t *data,
                                  size_t len,
                                  uint64_t now_ms)
{
    if (ppid == SCTP_PPID_DCEP) {
        if (len >= 12u && data[0] == DCEP_TYPE_OPEN) {
            uint16_t label_len = rd_be16(data + 8u);
            uint16_t proto_len = rd_be16(data + 10u);
            if (12u + (size_t)label_len + (size_t)proto_len <= len) {
                char label[128];
                size_t copy_n = label_len < (sizeof(label) - 1u) ? label_len : (sizeof(label) - 1u);
                memcpy(label, data + 12u, copy_n);
                label[copy_n] = '\0';

                if (strcmp(label, "mouse") != 0) {
                    if (!atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire) ||
                        strcmp(label, "input") == 0) {
                        atomic_store_explicit(&sctp->dc_stream_id_atomic, stream_id, memory_order_release);
                    }
                    atomic_store_explicit(&sctp->dc_open_atomic, 1, memory_order_release);
                }

                uint8_t ack = DCEP_TYPE_ACK;
                (void)sctp_enqueue_chunks(sctp, stream_id, SCTP_PPID_DCEP, &ack, 1u, now_ms);

                if (sctp->cfg.on_dc_open) {
                    sctp->cfg.on_dc_open(sctp->cfg.cb_ctx, stream_id, label);
                }
            }
        } else if (len >= 1u && data[0] == DCEP_TYPE_ACK) {
            if (!atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire)) {
                atomic_store_explicit(&sctp->dc_stream_id_atomic, stream_id, memory_order_release);
            }
            atomic_store_explicit(&sctp->dc_open_atomic, 1, memory_order_release);
        }
        return;
    }

    if (ppid == SCTP_PPID_STRING || ppid == SCTP_PPID_BINARY) {
        if (sctp->cfg.on_dc_message) {
            sctp->cfg.on_dc_message(sctp->cfg.cb_ctx, stream_id, ppid, data, len);
        }
    } else if (ppid == SCTP_PPID_STRING_EMPTY || ppid == SCTP_PPID_BINARY_EMPTY) {
        if (sctp->cfg.on_dc_message) {
            sctp->cfg.on_dc_message(sctp->cfg.cb_ctx, stream_id, ppid, (const uint8_t *)"", 0u);
        }
    }
}

static void sctp_deliver_ordered_chunk(tailrtc_sctp_t *sctp,
                                       uint16_t stream_id,
                                       uint16_t stream_seq,
                                       uint32_t ppid,
                                       uint8_t flags,
                                       const uint8_t *payload,
                                       size_t payload_len,
                                       uint64_t now_ms)
{
    int is_u = (flags & SCTP_DATA_FLAG_U) != 0;
    int is_b = (flags & SCTP_DATA_FLAG_B) != 0;
    int is_e = (flags & SCTP_DATA_FLAG_E) != 0;

    if (is_b && is_e) {
        /* Fast path: unfragmented single-chunk message */
        if (!is_u) {
            sctp_advance_in_ssn(sctp, stream_id, stream_seq);
        }
        sctp_dispatch_message(sctp, stream_id, ppid, payload, payload_len, now_ms);
        return;
    }

    if (is_b) {
        sctp->rx_msg_in_progress = 1;
        sctp->rx_msg_stream_id = stream_id;
        sctp->rx_msg_stream_seq = stream_seq;
        sctp->rx_msg_ppid = ppid;
        sctp->rx_msg_len = 0u;
    } else if (!sctp->rx_msg_in_progress ||
               stream_id != sctp->rx_msg_stream_id ||
               (!is_u && stream_seq != sctp->rx_msg_stream_seq)) {
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        return;
    }
    if (sctp->rx_msg_len + payload_len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        return;
    }
    if (payload_len > 0) {
        memcpy(sctp->rx_msg_buf + sctp->rx_msg_len, payload, payload_len);
        sctp->rx_msg_len += payload_len;
    }

    if (is_e) {
        size_t total = sctp->rx_msg_len;
        uint16_t sid = sctp->rx_msg_stream_id;
        uint16_t sseq = sctp->rx_msg_stream_seq;
        uint32_t mppid = sctp->rx_msg_ppid;
        sctp->rx_msg_in_progress = 0;
        sctp->rx_msg_len = 0u;
        if (!is_u) {
            sctp_advance_in_ssn(sctp, sid, sseq);
        }
        sctp_dispatch_message(sctp, sid, mppid, sctp->rx_msg_buf, total, now_ms);
    }
}

static void sctp_release_stream_ooo(tailrtc_sctp_t *sctp,
                                    uint16_t stream_id,
                                    uint64_t now_ms)
{
    if (stream_id >= SCTP_MAX_STREAMS || sctp->rx_msg_in_progress) {
        return;
    }
    for (;;) {
        int progressed = 0;
        for (uint32_t k = 1u; k < SCTP_RX_OOO_SLOTS; k++) {
            uint32_t t = sctp->peer_cum_tsn + k;
            sctp_rx_ooo_t *s = &sctp->rx_ooo[t & SCTP_RX_OOO_MASK];
            if (!s->valid || s->delivered || s->tsn != t) {
                continue;
            }
            if (s->stream_id != stream_id ||
                (s->flags & SCTP_DATA_FLAG_U) ||
                !(s->flags & SCTP_DATA_FLAG_B) ||
                !(s->flags & SCTP_DATA_FLAG_E)) {
                continue;
            }
            if (s->stream_seq == sctp->in_ssn[stream_id]) {
                uint32_t ppid = s->ppid;
                uint16_t len = s->len;
                sctp->in_ssn[stream_id]++;
                s->delivered = 1u;
                s->len = 0u;
                sctp_dispatch_message(sctp, stream_id, ppid, s->data, len, now_ms);
                progressed = 1;
                if (sctp->rx_msg_in_progress) {
                    return;
                }
            }
        }
        if (!progressed) {
            break;
        }
    }
}

static void sctp_drain_rx_ooo(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    uint64_t ordered_streams = 0u;
    for (;;) {
        uint32_t next_tsn = sctp->peer_cum_tsn + 1u;
        sctp_rx_ooo_t *slot = &sctp->rx_ooo[next_tsn & SCTP_RX_OOO_MASK];
        if (!slot->valid || slot->tsn != next_tsn) {
            break;
        }
        uint8_t was_delivered = slot->delivered;
        uint8_t sflags = slot->flags;
        uint16_t sid = slot->stream_id;
        slot->valid = 0u;
        slot->delivered = 0u;
        sctp->peer_cum_tsn = next_tsn;
        if (!was_delivered) {
            sctp_deliver_ordered_chunk(sctp, sid, slot->stream_seq,
                                       slot->ppid, sflags,
                                       slot->data, slot->len, now_ms);
            if (!(sflags & SCTP_DATA_FLAG_U) && sid < SCTP_MAX_STREAMS) {
                ordered_streams |= (1ULL << sid);
            }
        }
    }
    if (ordered_streams != 0u) {
        for (uint16_t sid = 0u; sid < SCTP_MAX_STREAMS && ordered_streams != 0u; sid++) {
            if (ordered_streams & (1ULL << sid)) {
                ordered_streams &= ~(1ULL << sid);
                sctp_release_stream_ooo(sctp, sid, now_ms);
            }
        }
    }
}

static void sctp_handle_data(tailrtc_sctp_t *sctp,
                             uint8_t flags,
                             const uint8_t *body,
                             size_t body_len,
                             uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 12u) {
        return;
    }
    uint32_t tsn = rd_be32(body + 0);
    uint16_t stream_id = rd_be16(body + 4);
    uint16_t stream_seq = rd_be16(body + 6);
    uint32_t ppid = rd_be32(body + 8);
    const uint8_t *payload = body + 12u;
    size_t payload_len = body_len - 12u;

    if (!sctp->has_peer_tsn) {
        sctp->peer_cum_tsn = tsn - 1u;
        sctp->has_peer_tsn = 1;
    }

    if (tsn_le(tsn, sctp->peer_cum_tsn)) {
        /* Duplicate TSN */
        if (sctp->dup_tsn_count < 8u) {
            sctp->dup_tsns[sctp->dup_tsn_count++] = tsn;
        }
        sctp_send_sack(sctp);
        return;
    }

    uint32_t diff = tsn - sctp->peer_cum_tsn;
    if (diff == 1u) {
        sctp->peer_cum_tsn = tsn;
        sctp_deliver_ordered_chunk(sctp, stream_id, stream_seq, ppid, flags,
                                   payload, payload_len, now_ms);
        /* Drain contiguous out-of-order buffered chunks */
        sctp_drain_rx_ooo(sctp, now_ms);
        if (!(flags & SCTP_DATA_FLAG_U) && stream_id < SCTP_MAX_STREAMS) {
            sctp_release_stream_ooo(sctp, stream_id, now_ms);
        }

        sctp->rx_unacked_pkts++;
        if (sctp->rx_unacked_pkts >= 2u) {
            sctp_send_sack(sctp);
        } else if (!sctp->sack_pending) {
            sctp->sack_pending = 1;
            sctp->sack_expire_ms = now_ms + 20ULL;
        }
    } else if (diff < SCTP_RX_OOO_SLOTS) {
        sctp_rx_ooo_t *slot = &sctp->rx_ooo[tsn & SCTP_RX_OOO_MASK];
        if (slot->valid && slot->tsn == tsn) {
            if (sctp->dup_tsn_count < 8u) {
                sctp->dup_tsns[sctp->dup_tsn_count++] = tsn;
            }
        } else if ((flags & SCTP_DATA_FLAG_U) &&
                   (flags & SCTP_DATA_FLAG_B) &&
                   (flags & SCTP_DATA_FLAG_E)) {
            /* Fast-path A: unordered single-fragment delivered immediately (0 ms HoL) */
            slot->valid = 1u;
            slot->delivered = 1u;
            slot->tsn = tsn;
            slot->len = 0u;
            sctp_dispatch_message(sctp, stream_id, ppid, payload, payload_len, now_ms);
        } else if (!(flags & SCTP_DATA_FLAG_U) &&
                   (flags & SCTP_DATA_FLAG_B) &&
                   (flags & SCTP_DATA_FLAG_E) &&
                   !sctp->rx_msg_in_progress &&
                   stream_id < SCTP_MAX_STREAMS &&
                   stream_seq == sctp->in_ssn[stream_id]) {
            /* Fast-path B: ordered single-fragment on independent stream delivered immediately */
            sctp->in_ssn[stream_id]++;
            slot->valid = 1u;
            slot->delivered = 1u;
            slot->tsn = tsn;
            slot->len = 0u;
            sctp_dispatch_message(sctp, stream_id, ppid, payload, payload_len, now_ms);
            sctp_release_stream_ooo(sctp, stream_id, now_ms);
        } else if (payload_len <= sizeof(slot->data)) {
            slot->valid = 1u;
            slot->delivered = 0u;
            slot->tsn = tsn;
            slot->stream_id = stream_id;
            slot->stream_seq = stream_seq;
            slot->ppid = ppid;
            slot->flags = flags;
            slot->len = (uint16_t)payload_len;
            if (payload_len > 0) {
                memcpy(slot->data, payload, payload_len);
            }
        }
        /* Immediate SACK on out-of-order arrival to trigger fast retransmit */
        sctp_send_sack(sctp);
    } else {
        /* Outside receive window: send SACK with current cum_tsn */
        sctp_send_sack(sctp);
    }
}

static void sctp_handle_forward_tsn(tailrtc_sctp_t *sctp,
                                    const uint8_t *body,
                                    size_t body_len,
                                    uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 4u) {
        return;
    }
    uint32_t new_cum_tsn = rd_be32(body + 0u);
    if (!sctp->has_peer_tsn) {
        sctp->peer_cum_tsn = new_cum_tsn;
        sctp->has_peer_tsn = 1;
        sctp_send_sack(sctp);
        return;
    }

    if (tsn_gt(new_cum_tsn, sctp->peer_cum_tsn)) {
        if (sctp->rx_msg_in_progress) {
            sctp->rx_msg_in_progress = 0;
            sctp->rx_msg_len = 0u;
        }
        uint32_t gap = new_cum_tsn - sctp->peer_cum_tsn;
        uint32_t limit = gap < (uint32_t)SCTP_RX_OOO_SLOTS ? gap : (uint32_t)(SCTP_RX_OOO_SLOTS - 1u);
        for (uint32_t k = 1u; k <= limit; k++) {
            uint32_t t = sctp->peer_cum_tsn + k;
            sctp_rx_ooo_t *slot = &sctp->rx_ooo[t & SCTP_RX_OOO_MASK];
            if (slot->valid && slot->tsn == t) {
                uint8_t was_delivered = slot->delivered;
                slot->valid = 0u;
                slot->delivered = 0u;
                if (!was_delivered) {
                    sctp_deliver_ordered_chunk(sctp, slot->stream_id, slot->stream_seq,
                                               slot->ppid, slot->flags,
                                               slot->data, slot->len, now_ms);
                }
            } else {
                sctp->rx_msg_in_progress = 0;
                sctp->rx_msg_len = 0u;
            }
        }
        if (gap >= (uint32_t)SCTP_RX_OOO_SLOTS) {
            sctp->rx_msg_in_progress = 0;
            sctp->rx_msg_len = 0u;
        }
        sctp->peer_cum_tsn = new_cum_tsn;

        /* Advance per-stream in_ssn for any skipped ordered streams (RFC 3758 §3.6) */
        for (size_t off = 4u; off + 4u <= body_len; off += 4u) {
            uint16_t sid = rd_be16(body + off);
            uint16_t sseq = rd_be16(body + off + 2u);
            sctp_advance_in_ssn(sctp, sid, sseq);
        }

        sctp_drain_rx_ooo(sctp, now_ms);
    }

    sctp_send_sack(sctp);
}

static void sctp_handle_sack(tailrtc_sctp_t *sctp,
                             const uint8_t *body,
                             size_t body_len,
                             uint64_t now_ms)
{
    if (sctp->state != SCTP_STATE_ESTABLISHED || body_len < 12u) {
        return;
    }
    uint32_t cum_tsn = rd_be32(body + 0);
    uint32_t a_rwnd = rd_be32(body + 4);
    uint16_t num_gaps = rd_be16(body + 8);
    if (12u + (size_t)num_gaps * 4u > body_len) {
        return;
    }

    /* Ignore stale SACKs whose cumulative TSN is behind our already-acked tail */
    if (sctp->tx_tail != sctp->tx_next_send) {
        uint32_t last_cum_acked = sctp->tx_chunks[sctp->tx_tail & SCTP_TX_MASK].tsn - 1u;
        if (tsn_lt(cum_tsn, last_cum_acked)) {
            return;
        }
    }

    sctp->peer_a_rwnd = a_rwnd;

    /* Advance cumulative ack tail */
    uint32_t newly_acked_bytes = 0u;
    int cum_advanced = 0;
    while (sctp->tx_tail != sctp->tx_next_send) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[sctp->tx_tail & SCTP_TX_MASK];
        if (!tsn_le(c->tsn, cum_tsn)) {
            break;
        }
        if (c->sent && !c->sacked) {
            if (sctp->flight_bytes >= c->len) {
                sctp->flight_bytes -= c->len;
            } else {
                sctp->flight_bytes = 0u;
            }
            newly_acked_bytes += c->len;
        }
        sctp->tx_tail++;
        cum_advanced = 1;
    }

    /* RFC 9260 §6.2: mark previously gap-acked slots as pending re-confirmation (2)
     * so any TSN withdrawn (reneged) by the peer is cleared back to sacked = 0. */
    for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
        if (c->sacked == 1u) {
            c->sacked = 2u;
        }
    }

    /* Apply new SACK gap ACK blocks */
    uint32_t highest_gap_tsn = cum_tsn;
    for (uint16_t g = 0; g < num_gaps; g++) {
        uint16_t gstart = rd_be16(body + 12u + (size_t)g * 4u);
        uint16_t gend = rd_be16(body + 14u + (size_t)g * 4u);
        if (gstart == 0 || gend < gstart) {
            continue;
        }
        uint32_t lo = cum_tsn + gstart;
        uint32_t hi = cum_tsn + gend;
        if (tsn_lt(highest_gap_tsn, hi)) {
            highest_gap_tsn = hi;
        }
        for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
            sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
            if (tsn_le(lo, c->tsn) && tsn_le(c->tsn, hi)) {
                if (c->sacked == 0u) {
                    if (sctp->flight_bytes >= c->len) {
                        sctp->flight_bytes -= c->len;
                    } else {
                        sctp->flight_bytes = 0u;
                    }
                    newly_acked_bytes += c->len;
                }
                c->sacked = 1u;
            }
        }
    }

    /* Any slot still at sacked == 2 was reneged by peer: clear sacked & restore flight_bytes */
    int reneged = 0;
    for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send; idx++) {
        sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
        if (c->sacked == 2u) {
            c->sacked = 0u;
            sctp->flight_bytes += c->len;
            reneged = 1;
        }
    }
    if (reneged && !sctp->t3_active && sctp->tx_tail != sctp->tx_next_send) {
        sctp->t3_active = 1;
        sctp->t3_expire_ms = now_ms + sctp->rto_ms;
    }

    if (num_gaps > 0) {
        int fast_rtx_budget = 8;
        for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send && fast_rtx_budget > 0; idx++) {
            sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
            if (!c->sacked && tsn_lt(c->tsn, highest_gap_tsn)) {
                c->miss_indications++;
                if (c->miss_indications == 3u) {
                    (void)sctp_send_data_chunk(sctp, c);
                    c->send_ms = now_ms;
                    fast_rtx_budget--;
                }
            }
        }
    }

    /* Grow cwnd on acked bytes */
    if (newly_acked_bytes > 0) {
        if (sctp->cwnd < sctp->ssthresh) {
            sctp->cwnd += newly_acked_bytes;
        } else {
            sctp->cwnd += SCTP_MAX_CHUNK_PAYLOAD;
        }
        if (sctp->cwnd > SCTP_DEFAULT_RWND) {
            sctp->cwnd = SCTP_DEFAULT_RWND;
        }
    }

    if (sctp->tx_tail == sctp->tx_next_send) {
        sctp->t3_active = 0;
        sctp->rto_ms = 200ULL;
    } else if (cum_advanced) {
        sctp->rto_ms = 200ULL;
        sctp->t3_active = 1;
        sctp->t3_expire_ms = now_ms + sctp->rto_ms;
    }

    sctp_drain_user_queue(sctp, now_ms);
    sctp_flush_tx(sctp, now_ms);
}

tailrtc_sctp_t *tailrtc_sctp_create(const tailrtc_sctp_config_t *cfg)
{
    if (!cfg || !cfg->send_cb) {
        return NULL;
    }
    tailrtc_sctp_t *sctp = (tailrtc_sctp_t *)calloc(1, sizeof(*sctp));
    if (!sctp) {
        return NULL;
    }
    sctp->cfg = *cfg;
    if (sctp->cfg.local_port == 0) sctp->cfg.local_port = 5000u;
    if (sctp->cfg.remote_port == 0) sctp->cfg.remote_port = 5000u;
    sctp->state = SCTP_STATE_CLOSED;
    sctp->peer_a_rwnd = SCTP_DEFAULT_RWND;
    sctp->cwnd = 65536u;
    sctp->ssthresh = SCTP_DEFAULT_RWND;
    sctp->rto_ms = 200ULL;

    tailrtc_mutex_init(&sctp->tx_msg_lock);
    atomic_init(&sctp->established_atomic, 0);
    atomic_init(&sctp->dc_open_atomic, 0);
    atomic_init(&sctp->dc_stream_id_atomic, 0);

    if (sctp_random_bytes((uint8_t *)&sctp->local_vtag, sizeof(sctp->local_vtag)) != 0 ||
        sctp_random_bytes((uint8_t *)&sctp->local_init_tsn, sizeof(sctp->local_init_tsn)) != 0 ||
        sctp_random_bytes(sctp->cookie_secret, sizeof(sctp->cookie_secret)) != 0) {
        tailrtc_sctp_destroy(sctp);
        return NULL;
    }
    if (sctp->local_vtag == 0u) sctp->local_vtag = 0x54524301u;
    sctp->next_tsn = sctp->local_init_tsn;

    return sctp;
}

void tailrtc_sctp_destroy(tailrtc_sctp_t *sctp)
{
    if (!sctp) {
        return;
    }
    mbedtls_platform_zeroize(sctp->cookie_secret, sizeof(sctp->cookie_secret));
    tailrtc_mutex_destroy(&sctp->tx_msg_lock);
    free(sctp);
}

void tailrtc_sctp_start(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (!sctp) {
        return;
    }
    if (sctp->cfg.is_client && sctp->state == SCTP_STATE_CLOSED) {
        sctp->state = SCTP_STATE_COOKIE_WAIT;
        sctp_send_init(sctp, now_ms);
    }
}

int tailrtc_sctp_feed_packet(tailrtc_sctp_t *sctp, const uint8_t *pkt, size_t len, uint64_t now_ms)
{
    if (!sctp || !pkt || len < 16u) {
        return -1;
    }

    uint32_t rx_vtag = rd_be32(pkt + 4u);
    uint32_t rx_crc = rd_le32(pkt + 8u);
    uint32_t calc_crc = sctp_packet_crc32c(pkt, len);
    if (rx_crc != calc_crc) {
        return -2;
    }

    size_t off = 12u;
    while (off + 4u <= len) {
        uint8_t ctype = pkt[off + 0u];
        uint8_t cflags = pkt[off + 1u];
        uint16_t clen = rd_be16(pkt + off + 2u);
        if (clen < 4u || off + clen > len) {
            return -3;
        }
        const uint8_t *body = pkt + off + 4u;
        size_t body_len = (size_t)clen - 4u;

        if (ctype == SCTP_CHUNK_INIT) {
            if (rx_vtag != 0u || body_len < 16u) {
                return -4;
            }
            uint32_t peer_vtag = rd_be32(body + 0u);
            uint32_t peer_rwnd = rd_be32(body + 4u);
            uint32_t peer_init_tsn = rd_be32(body + 12u);
            if (peer_vtag == 0u) {
                return -4;
            }
            sctp_send_init_ack(sctp, peer_vtag, peer_init_tsn, peer_rwnd, now_ms);
        } else if (ctype == SCTP_CHUNK_INIT_ACK) {
            if (rx_vtag != sctp->local_vtag || body_len < 16u) {
                return -4;
            }
            if (sctp->state == SCTP_STATE_COOKIE_WAIT) {
                uint32_t peer_vtag = rd_be32(body + 0u);
                uint32_t peer_rwnd = rd_be32(body + 4u);
                uint32_t peer_init_tsn = rd_be32(body + 12u);
                if (peer_vtag == 0u) {
                    return -4;
                }
                /* Find State Cookie TLV (0x0007) */
                size_t poff = 16u;
                const uint8_t *cookie_ptr = NULL;
                size_t cookie_len = 0u;
                while (poff + 4u <= body_len) {
                    uint16_t ptype = rd_be16(body + poff);
                    uint16_t plen = rd_be16(body + poff + 2u);
                    if (plen < 4u || poff + plen > body_len) {
                        break;
                    }
                    if (ptype == SCTP_PARAM_STATE_COOKIE) {
                        cookie_ptr = body + poff + 4u;
                        cookie_len = (size_t)plen - 4u;
                        break;
                    }
                    size_t step = ((size_t)plen + 3u) & ~3u;
                    if (step > body_len - poff) {
                        break;
                    }
                    poff += step;
                }
                if (cookie_ptr && cookie_len > 0 && cookie_len <= sizeof(sctp->peer_cookie)) {
                    sctp->peer_vtag = peer_vtag;
                    sctp->peer_a_rwnd = peer_rwnd > 0 ? peer_rwnd : SCTP_DEFAULT_RWND;
                    sctp->peer_cum_tsn = peer_init_tsn - 1u;
                    sctp->has_peer_tsn = 1;
                    memcpy(sctp->peer_cookie, cookie_ptr, cookie_len);
                    sctp->peer_cookie_len = cookie_len;
                    sctp->state = SCTP_STATE_COOKIE_ECHOED;
                    sctp_send_cookie_echo(sctp, now_ms);
                }
            }
        } else if (ctype == SCTP_CHUNK_COOKIE_ECHO) {
            if (rx_vtag != sctp->local_vtag || body_len != SCTP_COOKIE_SIZE) {
                return -4;
            }
            if (rd_be32(body + 0u) != SCTP_COOKIE_MAGIC ||
                rd_be32(body + 4u) != sctp->local_vtag) {
                return -4;
            }
            uint8_t expected_mac[16];
            if (!sctp_compute_cookie_mac(sctp->cookie_secret, body, expected_mac)) {
                return -4; /* fail closed: reject COOKIE-ECHO if HMAC fails */
            }
            uint8_t diff = 0u;
            for (size_t i = 0; i < 16u; i++) {
                diff |= (uint8_t)(expected_mac[i] ^ body[32u + i]);
            }
            if (diff != 0u) {
                return -4;
            }
            uint64_t cookie_ts = ((uint64_t)rd_be32(body + 24u) << 32) |
                                 (uint64_t)rd_be32(body + 28u);
            if (now_ms < cookie_ts || (now_ms - cookie_ts) > 60000ULL) {
                return -4;
            }
            if (sctp->state != SCTP_STATE_ESTABLISHED) {
                sctp->peer_vtag = rd_be32(body + 8u);
                sctp->peer_cum_tsn = rd_be32(body + 16u) - 1u;
                sctp->has_peer_tsn = 1;
                uint32_t rwnd = rd_be32(body + 20u);
                sctp->peer_a_rwnd = rwnd > 0 ? rwnd : SCTP_DEFAULT_RWND;
                sctp->state = SCTP_STATE_ESTABLISHED;
                sctp->t1_active = 0;
                atomic_store_explicit(&sctp->established_atomic, 1, memory_order_release);
            }
            sctp_send_cookie_ack(sctp);
            sctp_drain_user_queue(sctp, now_ms);
        } else if (ctype == SCTP_CHUNK_COOKIE_ACK) {
            if (rx_vtag != sctp->local_vtag) {
                return -4;
            }
            if (sctp->state == SCTP_STATE_COOKIE_ECHOED) {
                sctp->state = SCTP_STATE_ESTABLISHED;
                sctp->t1_active = 0;
                atomic_store_explicit(&sctp->established_atomic, 1, memory_order_release);
                sctp_drain_user_queue(sctp, now_ms);
            }
        } else if (ctype == SCTP_CHUNK_DATA) {
            if (rx_vtag != sctp->local_vtag) {
                return -4;
            }
            sctp_handle_data(sctp, cflags, body, body_len, now_ms);
        } else if (ctype == SCTP_CHUNK_SACK) {
            if (rx_vtag != sctp->local_vtag) {
                return -4;
            }
            sctp_handle_sack(sctp, body, body_len, now_ms);
        } else if (ctype == SCTP_CHUNK_FORWARD_TSN) {
            if (rx_vtag != sctp->local_vtag) {
                return -4;
            }
            sctp_handle_forward_tsn(sctp, body, body_len, now_ms);
        } else if (ctype == SCTP_CHUNK_HEARTBEAT) {
            if (rx_vtag != sctp->local_vtag) {
                return -4;
            }
            /* Cap HEARTBEAT-ACK echo packet to <= 1120 B (under DTLS 1200 B MTU payload
             * limit); silently drop larger PMTU probes per RFC 4821. */
            size_t hlen = 4u + body_len;
            size_t padded = (hlen + 3u) & ~3u;
            if (12u + padded <= 1120u) {
                uint8_t hb[1120];
                memset(hb + hlen, 0, padded - hlen);
                hb[0] = SCTP_CHUNK_HEARTBEAT_ACK;
                hb[1] = 0u;
                wr_be16(hb + 2u, (uint16_t)hlen);
                if (body_len > 0) {
                    memcpy(hb + 4u, body, body_len);
                }
                (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, hb, padded);
            }
        } else if (ctype == SCTP_CHUNK_SHUTDOWN) {
            if (rx_vtag == sctp->local_vtag) {
                uint8_t ack[4] = {SCTP_CHUNK_SHUTDOWN_ACK, 0u, 0u, 4u};
                (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, ack, sizeof(ack));
                sctp->state = SCTP_STATE_CLOSED;
                atomic_store_explicit(&sctp->established_atomic, 0, memory_order_release);
                atomic_store_explicit(&sctp->dc_open_atomic, 0, memory_order_release);
            }
        } else if (ctype == SCTP_CHUNK_SHUTDOWN_ACK) {
            if (rx_vtag == sctp->local_vtag) {
                uint8_t comp[4] = {SCTP_CHUNK_SHUTDOWN_COMPLETE, 0u, 0u, 4u};
                (void)sctp_send_raw_packet(sctp, sctp->peer_vtag, comp, sizeof(comp));
                sctp->state = SCTP_STATE_CLOSED;
                atomic_store_explicit(&sctp->established_atomic, 0, memory_order_release);
                atomic_store_explicit(&sctp->dc_open_atomic, 0, memory_order_release);
            }
        } else if (ctype == SCTP_CHUNK_ABORT) {
            sctp->state = SCTP_STATE_CLOSED;
            atomic_store_explicit(&sctp->established_atomic, 0, memory_order_release);
            atomic_store_explicit(&sctp->dc_open_atomic, 0, memory_order_release);
            return 0;
        }

        size_t padded = ((size_t)clen + 3u) & ~3u;
        if (padded > len - off) {
            break;
        }
        off += padded;
    }

    return 0;
}

void tailrtc_sctp_tick(tailrtc_sctp_t *sctp, uint64_t now_ms)
{
    if (!sctp) {
        return;
    }

    /* Handshake T1-init / T1-cookie retransmit */
    if (sctp->t1_active && now_ms >= sctp->t1_expire_ms) {
        if (sctp->rto_ms < 1000ULL) {
            sctp->rto_ms *= 2ULL;
            if (sctp->rto_ms > 1000ULL) sctp->rto_ms = 1000ULL;
        }
        if (sctp->state == SCTP_STATE_COOKIE_WAIT) {
            sctp_send_init(sctp, now_ms);
        } else if (sctp->state == SCTP_STATE_COOKIE_ECHOED) {
            sctp_send_cookie_echo(sctp, now_ms);
        } else {
            sctp->t1_active = 0;
        }
    }

    /* Delayed SACK timer (20 ms) */
    if (sctp->sack_pending && now_ms >= sctp->sack_expire_ms) {
        sctp_send_sack(sctp);
    }

    /* T3-rtx retransmission timer */
    if (sctp->state == SCTP_STATE_ESTABLISHED && sctp->t3_active && now_ms >= sctp->t3_expire_ms) {
        if (sctp->tx_tail == sctp->tx_next_send) {
            sctp->t3_active = 0;
        } else {
            sctp->ssthresh = sctp->cwnd / 2u;
            if (sctp->ssthresh < 4u * SCTP_MAX_CHUNK_PAYLOAD) {
                sctp->ssthresh = 4u * SCTP_MAX_CHUNK_PAYLOAD;
            }
            sctp->cwnd = 4u * SCTP_MAX_CHUNK_PAYLOAD;

            int rtx_budget = 16;
            for (uint32_t idx = sctp->tx_tail; idx != sctp->tx_next_send && rtx_budget > 0; idx++) {
                sctp_tx_chunk_t *c = &sctp->tx_chunks[idx & SCTP_TX_MASK];
                if (!c->sacked) {
                    (void)sctp_send_data_chunk(sctp, c);
                    c->send_ms = now_ms;
                    c->miss_indications = 0u;
                    rtx_budget--;
                }
            }
            if (sctp->rto_ms < 1000ULL) {
                sctp->rto_ms *= 2ULL;
                if (sctp->rto_ms > 1000ULL) sctp->rto_ms = 1000ULL;
            }
            sctp->t3_expire_ms = now_ms + sctp->rto_ms;
        }
    }

    sctp_drain_user_queue(sctp, now_ms);
    sctp_flush_tx(sctp, now_ms);
}

int tailrtc_sctp_enqueue_text(tailrtc_sctp_t *sctp, const char *utf8, size_t len)
{
    if (!sctp || (!utf8 && len > 0) || len > TAILRTC_SCTP_MAX_MSG_SIZE) {
        return -1;
    }
    if (!atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire)) {
        return -2;
    }
    uint16_t sid = atomic_load_explicit(&sctp->dc_stream_id_atomic, memory_order_acquire);

    tailrtc_mutex_lock(&sctp->tx_msg_lock);
    uint32_t msg_used = sctp->tx_msg_head - sctp->tx_msg_tail;
    uint32_t buf_used = sctp->tx_buf_head - sctp->tx_buf_tail;
    if (msg_used >= SCTP_TX_MSG_RING_CAP || buf_used + (uint32_t)len > SCTP_TX_MSG_BUF_CAP) {
        tailrtc_mutex_unlock(&sctp->tx_msg_lock);
        return -3;
    }

    uint32_t bpos = sctp->tx_buf_head % SCTP_TX_MSG_BUF_CAP;
    if (len > 0) {
        uint32_t first = SCTP_TX_MSG_BUF_CAP - bpos;
        if (first >= (uint32_t)len) {
            memcpy(sctp->tx_msg_buf + bpos, utf8, len);
        } else {
            memcpy(sctp->tx_msg_buf + bpos, utf8, first);
            memcpy(sctp->tx_msg_buf, utf8 + first, len - first);
        }
        sctp->tx_buf_head += (uint32_t)len;
    }

    sctp_tx_msg_desc_t *d = &sctp->tx_msgs[sctp->tx_msg_head % SCTP_TX_MSG_RING_CAP];
    d->buf_offset = bpos;
    d->len = (uint32_t)len;
    d->ppid = (len == 0u) ? SCTP_PPID_STRING_EMPTY : SCTP_PPID_STRING;
    d->stream_id = sid;
    sctp->tx_msg_head++;
    tailrtc_mutex_unlock(&sctp->tx_msg_lock);
    return 0;
}

int tailrtc_sctp_send_message(tailrtc_sctp_t *sctp,
                              uint16_t stream_id,
                              uint32_t ppid,
                              const uint8_t *data,
                              size_t len,
                              uint64_t now_ms)
{
    if (!sctp || sctp->state != SCTP_STATE_ESTABLISHED) {
        return -1;
    }
    return sctp_enqueue_chunks(sctp, stream_id, ppid, data, len, now_ms);
}

int tailrtc_sctp_is_established(const tailrtc_sctp_t *sctp)
{
    return sctp ? atomic_load_explicit(&sctp->established_atomic, memory_order_acquire) : 0;
}

int tailrtc_sctp_is_dc_open(const tailrtc_sctp_t *sctp)
{
    return sctp ? atomic_load_explicit(&sctp->dc_open_atomic, memory_order_acquire) : 0;
}
