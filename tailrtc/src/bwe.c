#include "tailrtc_internal.h"

#include <math.h>
#include <string.h>

#define BWE_DEFAULT_MIN_BPS 300000u
#define BWE_DEFAULT_MAX_BPS 25000000u
#define BWE_BURST_GROUP_US  5000LL
#define BWE_TREND_GAIN      4.0
#define BWE_TREND_SMOOTH    0.9
#define BWE_K_UP            0.0087
#define BWE_K_DOWN          0.00018
#define BWE_MIN_THRESH_MS   6.0
#define BWE_MAX_THRESH_MS   600.0
#define BWE_OVERUSE_TIME_MS 85.0
#define BWE_ACK_WINDOW_US   350000LL
#define BWE_SENT_BUCKET_US  20000LL

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t clamp_u32(double v, uint32_t lo, uint32_t hi)
{
    if (v < (double)lo) return lo;
    if (v > (double)hi) return hi;
    return (uint32_t)v;
}

void tailrtc_bwe_init(tailrtc_bwe_t *bwe, uint32_t min_bps, uint32_t max_bps)
{
    if (!bwe) {
        return;
    }
    memset(bwe, 0, sizeof(*bwe));
    bwe->min_bps = min_bps > 0 ? min_bps : BWE_DEFAULT_MIN_BPS;
    bwe->max_bps = max_bps > 0 ? max_bps : BWE_DEFAULT_MAX_BPS;
    if (bwe->max_bps < bwe->min_bps) {
        bwe->max_bps = bwe->min_bps;
    }

    uint32_t start_bps = 4000000u;
    if (start_bps > bwe->max_bps) start_bps = bwe->max_bps;
    if (start_bps < bwe->min_bps) start_bps = bwe->min_bps;

    bwe->delay_target_bps = start_bps;
    bwe->loss_target_bps = bwe->max_bps;
    bwe->target_bps = start_bps;
    bwe->last_notified_bps = start_bps;
    bwe->threshold_ms = 12.5;
    bwe->bw_state = TAILRTC_BW_NORMAL;
    bwe->rate_state = 0; /* INCREASE */
}

void tailrtc_bwe_set_limits(tailrtc_bwe_t *bwe, uint32_t min_bps, uint32_t max_bps)
{
    if (!bwe) {
        return;
    }
    if (min_bps > 0) {
        bwe->min_bps = min_bps;
    }
    if (max_bps > 0) {
        bwe->max_bps = max_bps;
    }
    if (bwe->max_bps < bwe->min_bps) {
        bwe->max_bps = bwe->min_bps;
    }
    bwe->delay_target_bps = clamp_u32((double)bwe->delay_target_bps, bwe->min_bps, bwe->max_bps);
    bwe->loss_target_bps = clamp_u32((double)bwe->loss_target_bps, bwe->min_bps, bwe->max_bps);
    uint32_t combined = bwe->delay_target_bps < bwe->loss_target_bps
        ? bwe->delay_target_bps
        : bwe->loss_target_bps;
    bwe->target_bps = clamp_u32((double)combined, bwe->min_bps, bwe->max_bps);
}

static void rate_window_estimate(const tailrtc_bwe_ack_sample_t *ring,
                                 size_t count,
                                 int64_t now_us,
                                 double *io_bps)
{
    /* Find the oldest sample inside the sliding window to serve as the
     * exclusive start boundary; if only the current timestamp falls inside
     * the window (e.g. a coarse >350 ms interval), fall back to the
     * most recent earlier sample within 1 s. */
    int64_t win_start_us = now_us;
    int64_t fallback_start_us = 0;
    int has_fallback = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t t = ring[i].time_us;
        if (now_us > t) {
            int64_t age = now_us - t;
            if (age <= BWE_ACK_WINDOW_US) {
                if (t < win_start_us) {
                    win_start_us = t;
                }
            } else if (age <= 1000000LL) {
                if (!has_fallback || t > fallback_start_us) {
                    fallback_start_us = t;
                    has_fallback = 1;
                }
            }
        }
    }
    if (win_start_us == now_us && has_fallback) {
        win_start_us = fallback_start_us;
    }
    if (now_us <= win_start_us) {
        return;
    }

    int64_t span_us = now_us - win_start_us;
    if (span_us < 50000LL) {
        return;
    }

    /* Sum bytes strictly after win_start_us so the boundary sample's prior
     * interval is not double-counted across span_us. */
    uint64_t sum_bytes = 0;
    for (size_t i = 0; i < count; i++) {
        int64_t t = ring[i].time_us;
        if (t > win_start_us && t <= now_us) {
            sum_bytes += ring[i].bytes;
        }
    }
    if (sum_bytes > 0u) {
        double inst_bps = ((double)sum_bytes * 8.0 * 1e6) / (double)span_us;
        if (*io_bps <= 0.0) {
            *io_bps = inst_bps;
        } else {
            /* Fast tracking on drops, gentle smoothing on rises */
            double alpha = (inst_bps < *io_bps) ? 0.55 : 0.35;
            *io_bps = (1.0 - alpha) * (*io_bps) + alpha * inst_bps;
        }
    }
}

static void sent_estimator_update(tailrtc_bwe_t *bwe, int64_t send_time_us, uint32_t sent_bytes)
{
    if (sent_bytes == 0u) {
        return;
    }
    if (bwe->sent_rate_count > 0u &&
        send_time_us >= bwe->sent_bucket_start_us &&
        (send_time_us - bwe->sent_bucket_start_us) < BWE_SENT_BUCKET_US) {
        size_t last = (bwe->sent_rate_head + TAILRTC_BWE_ACK_WINDOW - 1u) % TAILRTC_BWE_ACK_WINDOW;
        bwe->sent_rate_ring[last].bytes += sent_bytes;
        bwe->sent_rate_ring[last].time_us = send_time_us;
        return;
    }
    bwe->sent_rate_ring[bwe->sent_rate_head].time_us = send_time_us;
    bwe->sent_rate_ring[bwe->sent_rate_head].bytes = sent_bytes;
    bwe->sent_rate_head = (bwe->sent_rate_head + 1u) % TAILRTC_BWE_ACK_WINDOW;
    if (bwe->sent_rate_count < TAILRTC_BWE_ACK_WINDOW) {
        bwe->sent_rate_count++;
    }
    bwe->sent_bucket_start_us = send_time_us;
    rate_window_estimate(bwe->sent_rate_ring, bwe->sent_rate_count, send_time_us, &bwe->sent_bps);
}

static int bwe_is_idle_alr(const tailrtc_bwe_t *bwe)
{
    return (bwe->sent_bps > 0.0 && bwe->sent_bps < 500000.0 &&
            bwe->sent_bps < 0.5 * (double)bwe->delay_target_bps);
}

void tailrtc_bwe_on_packet_sent(tailrtc_bwe_t *bwe,
                                uint16_t twcc_seq,
                                int64_t send_time_us,
                                uint16_t size_bytes,
                                int is_rtx)
{
    if (!bwe) {
        return;
    }
    tailrtc_bwe_sent_pkt_t *slot = &bwe->sent_ring[twcc_seq & TAILRTC_BWE_PKT_MASK];
    slot->twcc_seq = twcc_seq;
    slot->size_bytes = size_bytes;
    slot->valid = 1u;
    slot->is_rtx = is_rtx ? 1u : 0u;
    slot->reported = 0u;
    slot->send_time_us = send_time_us;
    sent_estimator_update(bwe, send_time_us, (uint32_t)size_bytes);
}

static double trendline_linear_fit(const tailrtc_bwe_t *bwe)
{
    if (bwe->trend_count < 2u) {
        return 0.0;
    }
    double sum_x = 0.0;
    double sum_y = 0.0;
    for (size_t i = 0; i < bwe->trend_count; i++) {
        sum_x += bwe->trend_hist[i].arrival_ms;
        sum_y += bwe->trend_hist[i].smoothed_delay_ms;
    }
    double x_avg = sum_x / (double)bwe->trend_count;
    double y_avg = sum_y / (double)bwe->trend_count;
    double num = 0.0;
    double den = 0.0;
    for (size_t i = 0; i < bwe->trend_count; i++) {
        double dx = bwe->trend_hist[i].arrival_ms - x_avg;
        double dy = bwe->trend_hist[i].smoothed_delay_ms - y_avg;
        num += dx * dy;
        den += dx * dx;
    }
    if (den <= 1e-9) {
        return 0.0;
    }
    return num / den;
}

static void trendline_update(tailrtc_bwe_t *bwe, double recv_time_ms, double delay_delta_ms)
{
    if (!bwe->has_first_arrival) {
        bwe->has_first_arrival = 1;
        bwe->first_arrival_ms = recv_time_ms;
        bwe->last_trend_arrival_ms = recv_time_ms;
    }

    double delta_t_ms = recv_time_ms - bwe->last_trend_arrival_ms;
    if (delta_t_ms < 0.0) {
        delta_t_ms = 0.0;
    }
    if (delta_t_ms > 500.0) {
        delta_t_ms = 500.0;
    }
    bwe->last_trend_arrival_ms = recv_time_ms;

    bwe->num_deltas++;
    if (bwe->num_deltas > 1000u) {
        bwe->num_deltas = 1000u;
    }

    bwe->accumulated_delay_ms += delay_delta_ms;
    bwe->smoothed_delay_ms = BWE_TREND_SMOOTH * bwe->smoothed_delay_ms +
                             (1.0 - BWE_TREND_SMOOTH) * bwe->accumulated_delay_ms;

    double rel_arrival_ms = recv_time_ms - bwe->first_arrival_ms;
    bwe->trend_hist[bwe->trend_head].arrival_ms = rel_arrival_ms;
    bwe->trend_hist[bwe->trend_head].smoothed_delay_ms = bwe->smoothed_delay_ms;
    bwe->trend_head = (bwe->trend_head + 1u) % TAILRTC_BWE_TREND_WINDOW;
    if (bwe->trend_count < TAILRTC_BWE_TREND_WINDOW) {
        bwe->trend_count++;
    }

    double trend = 0.0;
    if (bwe->trend_count >= 5u) {
        trend = trendline_linear_fit(bwe);
    }

    double min_deltas = bwe->num_deltas < 60u ? (double)bwe->num_deltas : 60.0;
    double modified_trend = min_deltas * trend * BWE_TREND_GAIN;

    /* Adaptive overuse threshold (RFC / WebRTC GCC) */
    double abs_trend = fabs(modified_trend);
    if (abs_trend <= bwe->threshold_ms + 15.0) {
        double k = (abs_trend < bwe->threshold_ms) ? BWE_K_DOWN : BWE_K_UP;
        bwe->threshold_ms += k * (abs_trend - bwe->threshold_ms) * delta_t_ms;
        if (bwe->threshold_ms < BWE_MIN_THRESH_MS) bwe->threshold_ms = BWE_MIN_THRESH_MS;
        if (bwe->threshold_ms > BWE_MAX_THRESH_MS) bwe->threshold_ms = BWE_MAX_THRESH_MS;
    }

    if (modified_trend > bwe->threshold_ms) {
        if (bwe->overuse_time_ms < 0.0) {
            bwe->overuse_time_ms = delta_t_ms * 0.5;
        } else {
            bwe->overuse_time_ms += delta_t_ms;
        }
        bwe->overuse_counter++;
        if (bwe->overuse_time_ms > BWE_OVERUSE_TIME_MS &&
            bwe->overuse_counter > 1 &&
            modified_trend >= bwe->prev_modified_trend) {
            bwe->overuse_time_ms = 0.0;
            bwe->overuse_counter = 0;
            bwe->bw_state = TAILRTC_BW_OVERUSE;
        }
    } else if (modified_trend < -bwe->threshold_ms) {
        bwe->overuse_time_ms = -1.0;
        bwe->overuse_counter = 0;
        bwe->bw_state = TAILRTC_BW_UNDERUSE;
    } else {
        bwe->overuse_time_ms = -1.0;
        bwe->overuse_counter = 0;
        bwe->bw_state = TAILRTC_BW_NORMAL;
    }

    bwe->prev_modified_trend = modified_trend;
}

static void burst_add_packet(tailrtc_bwe_t *bwe, int64_t send_us, int64_t recv_us)
{
    if (!bwe->cur_burst.valid) {
        bwe->cur_burst.valid = 1;
        bwe->cur_burst.first_send_us = send_us;
        bwe->cur_burst.last_send_us = send_us;
        bwe->cur_burst.last_recv_us = recv_us;
        return;
    }

    if (send_us < bwe->cur_burst.first_send_us) {
        /* Reordered send timestamp; ignore for burst grouping */
        return;
    }

    if (send_us - bwe->cur_burst.first_send_us <= BWE_BURST_GROUP_US) {
        if (send_us >= bwe->cur_burst.last_send_us) {
            bwe->cur_burst.last_send_us = send_us;
            bwe->cur_burst.last_recv_us = recv_us;
        }
        return;
    }

    /* Complete current burst and compute inter-arrival delta against previous burst */
    if (bwe->prev_burst.valid) {
        double send_delta_ms = (double)(bwe->cur_burst.last_send_us - bwe->prev_burst.last_send_us) / 1000.0;
        double recv_delta_ms = (double)(bwe->cur_burst.last_recv_us - bwe->prev_burst.last_recv_us) / 1000.0;
        if (send_delta_ms > 0.0 && send_delta_ms < 1000.0 &&
            recv_delta_ms > -1000.0 && recv_delta_ms < 2000.0) {
            double delay_delta_ms = recv_delta_ms - send_delta_ms;
            double recv_time_ms = (double)bwe->cur_burst.last_recv_us / 1000.0;
            trendline_update(bwe, recv_time_ms, delay_delta_ms);
        }
    }

    bwe->prev_burst = bwe->cur_burst;
    bwe->cur_burst.valid = 1;
    bwe->cur_burst.first_send_us = send_us;
    bwe->cur_burst.last_send_us = send_us;
    bwe->cur_burst.last_recv_us = recv_us;
}

static void ack_estimator_update(tailrtc_bwe_t *bwe, int64_t now_us, uint32_t acked_bytes)
{
    if (acked_bytes == 0u) {
        return;
    }
    bwe->ack_ring[bwe->ack_head].time_us = now_us;
    bwe->ack_ring[bwe->ack_head].bytes = acked_bytes;
    bwe->ack_head = (bwe->ack_head + 1u) % TAILRTC_BWE_ACK_WINDOW;
    if (bwe->ack_count < TAILRTC_BWE_ACK_WINDOW) {
        bwe->ack_count++;
    }
    rate_window_estimate(bwe->ack_ring, bwe->ack_count, now_us, &bwe->acked_bps);
}

static void aimd_update(tailrtc_bwe_t *bwe, int64_t now_us)
{
    if (bwe->last_rate_update_us == 0) {
        bwe->last_rate_update_us = now_us;
    }
    double dt_sec = (double)(now_us - bwe->last_rate_update_us) / 1e6;
    if (dt_sec < 0.0) dt_sec = 0.0;
    if (dt_sec > 1.0) dt_sec = 1.0;

    if (bwe->bw_state == TAILRTC_BW_OVERUSE) {
        bwe->bw_state = TAILRTC_BW_NORMAL; /* consume overuse event */
        /* Ignore spurious delay spikes while deeply application-limited (e.g. static
         * keepalive frames during occluded macOS Spaces / App Nap). Gate on sent_bps
         * rather than acked_bps so severe congestion (high send rate, low delivered
         * rate) is never misclassified as idle. */
        if (bwe_is_idle_alr(bwe)) {
            bwe->last_rate_update_us = now_us;
            return;
        }
        bwe->rate_state = 2; /* DECREASE */
        bwe->had_overuse = 1;
        if (bwe->last_decrease_us == 0 || (now_us - bwe->last_decrease_us) >= 220000LL) {
            double ref_bps;
            if (bwe->sent_bps > 0.0 && bwe->sent_bps < 0.75 * (double)bwe->delay_target_bps) {
                ref_bps = fmax(bwe->acked_bps, 0.50 * (double)bwe->delay_target_bps);
            } else {
                ref_bps = (bwe->acked_bps > 0.0)
                    ? bwe->acked_bps
                    : (double)bwe->delay_target_bps;
            }
            double candidate = 0.80 * ref_bps;
            if (candidate > 0.80 * (double)bwe->delay_target_bps) {
                candidate = 0.80 * (double)bwe->delay_target_bps;
            }
            bwe->delay_target_bps = clamp_u32(candidate, bwe->min_bps, bwe->max_bps);
            bwe->last_decrease_us = now_us;
            bwe->last_rate_update_us = now_us;
        }
    } else if (bwe->bw_state == TAILRTC_BW_UNDERUSE) {
        bwe->rate_state = 1; /* HOLD */
        bwe->last_rate_update_us = now_us;
    } else {
        /* NORMAL */
        if (bwe->rate_state == 2 && bwe->last_decrease_us > 0 &&
            (now_us - bwe->last_decrease_us) < 400000LL) {
            /* Post-overuse hold: let bottleneck queue drain before probing upward */
            bwe->last_rate_update_us = now_us;
            return;
        }
        if (bwe->rate_state == 1 || bwe->rate_state == 2) {
            bwe->rate_state = 0; /* transition back to INCREASE */
        }
        if (bwe->had_overuse && bwe->last_decrease_us > 0 &&
            now_us > bwe->last_decrease_us + 8000000LL &&
            bwe->last_loss_rate < 0.02) {
            bwe->had_overuse = 0;
        }
        if (dt_sec >= 0.02) {
            /* Standard GCC AIMD: near-max gentle additive probe right after overuse,
             * switching to multiplicative recovery once >0.9s has passed cleanly. */
            int near_max = (bwe->had_overuse && bwe->last_decrease_us > 0 &&
                            (now_us - bwe->last_decrease_us) < 900000LL);
            double next_bps;
            if (near_max) {
                next_bps = (double)bwe->delay_target_bps + 60000.0 * dt_sec;
            } else {
                double growth_per_sec = (!bwe->had_overuse) ? 1.50 : 1.45;
                double mult = pow(growth_per_sec, dt_sec);
                next_bps = (double)bwe->delay_target_bps * mult + 120000.0 * dt_sec;
            }

            if (bwe->acked_bps > 0.0) {
                double app_cap = (!bwe->had_overuse && bwe->last_loss_rate < 0.02)
                    ? (4.0 * bwe->acked_bps + 2000000.0)
                    : (1.50 * bwe->acked_bps + 500000.0);
                if (next_bps > app_cap) {
                    next_bps = (app_cap > (double)bwe->delay_target_bps)
                        ? app_cap
                        : (double)bwe->delay_target_bps;
                }
            }
            bwe->delay_target_bps = clamp_u32(next_bps, bwe->min_bps, bwe->max_bps);
            bwe->last_rate_update_us = now_us;
        }
    }
}

static void loss_controller_update(tailrtc_bwe_t *bwe, int64_t now_us, uint32_t recv_cnt, uint32_t lost_cnt)
{
    if (bwe->loss_win_start_us == 0) {
        bwe->loss_win_start_us = now_us;
    }
    bwe->loss_win_recv += recv_cnt;
    bwe->loss_win_lost += lost_cnt;

    uint32_t total = bwe->loss_win_recv + bwe->loss_win_lost;
    if (total < 20u && (now_us - bwe->loss_win_start_us) < 250000LL) {
        return;
    }

    if (total > 0u) {
        double loss_rate = (double)bwe->loss_win_lost / (double)total;
        bwe->last_loss_rate = loss_rate;
        if (loss_rate > 0.10) {
            if (bwe->last_loss_decrease_us == 0 || (now_us - bwe->last_loss_decrease_us) >= 350000LL) {
                double factor = 1.0 - 0.5 * loss_rate;
                if (factor < 0.72) factor = 0.72;
                int is_idle_alr = bwe_is_idle_alr(bwe);
                double base = (!is_idle_alr && bwe->acked_bps > 0.0 && bwe->acked_bps < (double)bwe->target_bps)
                    ? bwe->acked_bps
                    : (double)bwe->target_bps;
                bwe->loss_target_bps = clamp_u32(base * factor, bwe->min_bps, bwe->max_bps);
                if (bwe->loss_target_bps < bwe->delay_target_bps) {
                    bwe->delay_target_bps = bwe->loss_target_bps;
                }
                bwe->had_overuse = 1;
                bwe->rate_state = 2; /* synchronize AIMD hold with loss-based decrease */
                bwe->last_decrease_us = now_us;
                bwe->last_loss_decrease_us = now_us;
            }
        } else if (loss_rate < 0.02) {
            bwe->loss_target_bps = bwe->max_bps;
        }
    }

    bwe->loss_win_recv = 0;
    bwe->loss_win_lost = 0;
    bwe->loss_win_start_us = now_us;
}

int tailrtc_bwe_on_twcc_feedback(tailrtc_bwe_t *bwe,
                                 const uint8_t *pkt,
                                 size_t len,
                                 int64_t now_us,
                                 uint32_t *out_new_target_bps)
{
    if (!bwe || !pkt || len < 20u) {
        return -1;
    }
    uint8_t v = (uint8_t)(pkt[0] >> 6);
    uint8_t pad = (uint8_t)((pkt[0] >> 5) & 1u);
    uint8_t fmt = (uint8_t)(pkt[0] & 0x1Fu);
    uint8_t pt = pkt[1];
    if (v != 2u || pt != 205u || fmt != 15u) {
        return -1;
    }

    size_t payload_end = len;
    if (pad) {
        uint8_t pad_len = pkt[len - 1u];
        if (pad_len == 0u || (size_t)pad_len > len - 20u) {
            return -1;
        }
        payload_end = len - (size_t)pad_len;
    }

    uint16_t base_seq = rd_be16(pkt + 12u);
    uint16_t pkt_count = rd_be16(pkt + 14u);
    if (pkt_count == 0u || pkt_count > TAILRTC_BWE_PKT_RING) {
        return -1;
    }

    /* Pre-validate all status chunks and delta byte budget BEFORE mutating any BWE state */
    uint8_t statuses[TAILRTC_BWE_PKT_RING];
    uint16_t decoded = 0u;
    size_t off = 20u;
    size_t needed_delta_bytes = 0u;

    while (decoded < pkt_count) {
        if (off + 2u > payload_end) {
            return -1;
        }
        uint16_t chunk = rd_be16(pkt + off);
        off += 2u;

        if ((chunk & 0x8000u) == 0u) {
            /* Run-Length Chunk */
            uint8_t sym = (uint8_t)((chunk >> 13) & 0x03u);
            uint16_t run = (uint16_t)(chunk & 0x1FFFu);
            if (run == 0u) {
                return -1;
            }
            uint16_t rem = (uint16_t)(pkt_count - decoded);
            if (run > rem) {
                run = rem;
            }
            for (uint16_t k = 0; k < run; k++) {
                statuses[decoded++] = sym;
            }
            if (sym == 1u) {
                needed_delta_bytes += (size_t)run;
            } else if (sym == 2u) {
                needed_delta_bytes += (size_t)run * 2u;
            }
        } else if ((chunk & 0x4000u) == 0u) {
            /* Status Vector Chunk: 14 x 1-bit symbols */
            for (int bit = 13; bit >= 0 && decoded < pkt_count; bit--) {
                uint8_t sym = (uint8_t)((chunk >> bit) & 1u);
                statuses[decoded++] = sym; /* 0 = not received, 1 = small delta */
                if (sym == 1u) {
                    needed_delta_bytes += 1u;
                }
            }
        } else {
            /* Status Vector Chunk: 7 x 2-bit symbols */
            for (int shift = 12; shift >= 0 && decoded < pkt_count; shift -= 2) {
                uint8_t sym = (uint8_t)((chunk >> shift) & 0x03u);
                statuses[decoded++] = sym;
                if (sym == 1u) {
                    needed_delta_bytes += 1u;
                } else if (sym == 2u) {
                    needed_delta_bytes += 2u;
                }
            }
        }
    }

    if (needed_delta_bytes > payload_end - off) {
        return -1;
    }

    /* Validation succeeded: now safe to commit reference time and per-packet updates */
    uint32_t ref_24 = ((uint32_t)pkt[16u] << 16) | ((uint32_t)pkt[17u] << 8) | (uint32_t)pkt[18u];
    if (!bwe->has_ref_time) {
        bwe->has_ref_time = 1;
        bwe->last_ref_time_24 = (int32_t)ref_24;
        bwe->ref_time_base_us = 0;
    } else {
        uint32_t diff_u = (ref_24 - (uint32_t)bwe->last_ref_time_24) & 0xFFFFFFu;
        int32_t diff_s = (diff_u & 0x800000u) ? (int32_t)(diff_u | 0xFF000000u) : (int32_t)diff_u;
        bwe->ref_time_base_us += (int64_t)diff_s * 64000LL;
        bwe->last_ref_time_24 = (int32_t)ref_24;
    }

    /* Decode receive deltas and feed delay/ack/loss estimators */
    int64_t recv_time_us = bwe->ref_time_base_us;
    uint32_t acked_bytes = 0u;
    uint32_t recv_cnt = 0u;
    uint32_t lost_cnt = 0u;

    for (uint16_t i = 0; i < pkt_count; i++) {
        uint8_t st = statuses[i];
        int64_t pkt_recv_us = 0;
        if (st == 1u) {
            uint8_t d = pkt[off++];
            recv_time_us += (int64_t)d * 250LL;
            pkt_recv_us = recv_time_us;
        } else if (st == 2u) {
            int16_t d = (int16_t)rd_be16(pkt + off);
            off += 2u;
            recv_time_us += (int64_t)d * 250LL;
            pkt_recv_us = recv_time_us;
        }

        uint16_t seq = (uint16_t)(base_seq + i);
        tailrtc_bwe_sent_pkt_t *sent = &bwe->sent_ring[seq & TAILRTC_BWE_PKT_MASK];
        if (!sent->valid || sent->twcc_seq != seq) {
            continue;
        }

        if (st == 1u || st == 2u) {
            /* reported: 0 = unreported, 1 = reported lost, 2 = reported received */
            if (sent->reported != 2u) {
                sent->reported = 2u;
                acked_bytes += sent->size_bytes;
                recv_cnt++;
                burst_add_packet(bwe, sent->send_time_us, pkt_recv_us);
            }
        } else if (st == 3u) {
            /* Packet received, no delta (draft-holmer-rmcat): count as received/acked */
            if (sent->reported != 2u) {
                sent->reported = 2u;
                acked_bytes += sent->size_bytes;
                recv_cnt++;
            }
        } else {
            if (sent->reported == 0u) {
                sent->reported = 1u;
                lost_cnt++;
            }
        }
    }

    ack_estimator_update(bwe, now_us, acked_bytes);
    aimd_update(bwe, now_us);
    loss_controller_update(bwe, now_us, recv_cnt, lost_cnt);

    uint32_t combined = bwe->delay_target_bps < bwe->loss_target_bps
        ? bwe->delay_target_bps
        : bwe->loss_target_bps;
    bwe->target_bps = clamp_u32((double)combined, bwe->min_bps, bwe->max_bps);

    /* Notify when bitrate changes by > 5% or every 200 ms if changed */
    uint32_t prev = bwe->last_notified_bps;
    uint32_t diff = (bwe->target_bps > prev) ? (bwe->target_bps - prev) : (prev - bwe->target_bps);
    int significant = (prev == 0u) || (diff * 20u >= prev); /* >= 5% */
    int periodic = (bwe->target_bps != prev) && (bwe->last_notify_us == 0 || (now_us - bwe->last_notify_us) >= 200000LL);

    if (significant || periodic) {
        bwe->last_notified_bps = bwe->target_bps;
        bwe->last_notify_us = now_us;
        if (out_new_target_bps) {
            *out_new_target_bps = bwe->target_bps;
        }
        return 1;
    }
    return 0;
}
