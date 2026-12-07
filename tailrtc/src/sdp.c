#include "tailrtc_internal.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int str_eq_ci(const char *a, const char *b)
{
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static int str_starts_with(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static void copy_str(char *dst, size_t dst_cap, const char *src, size_t src_len)
{
    if (dst_cap == 0) {
        return;
    }
    size_t n = src_len < (dst_cap - 1) ? src_len : (dst_cap - 1);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

typedef struct sdp_pt_entry_s {
    int is_h264;
    int is_h265;
    int is_rtx;
    uint8_t pt;
    int rtx_apt; /* -1 if unset */
    int packetization_mode;
    int h265_profile_id;
    char profile_level_id[16];
    char raw_fmtp[128];
    int fb_nack;
    int fb_nack_pli;
    int fb_ccm_fir;
    int fb_transport_cc;
} sdp_pt_entry_t;

static int score_h264_entry(const sdp_pt_entry_t *e)
{
    int score = 0;
    if (e->packetization_mode == 1) {
        score += 1000;
    }
    /* Prefer High / Constrained High (6400xx / 640cxx on Safari) > Main (4d00xx) > Constrained Baseline (42e0xx) > Baseline */
    if (strncasecmp(e->profile_level_id, "6400", 4) == 0 ||
        strncasecmp(e->profile_level_id, "640c", 4) == 0) {
        score += 500;
    } else if (strncasecmp(e->profile_level_id, "4d00", 4) == 0 ||
               strncasecmp(e->profile_level_id, "4d40", 4) == 0) {
        score += 300;
    } else if (strncasecmp(e->profile_level_id, "42e0", 4) == 0) {
        score += 200;
    } else if (e->profile_level_id[0] != '\0') {
        score += 100;
    }
    /* Prefer higher level (last two hex digits) */
    if (strlen(e->profile_level_id) == 6) {
        unsigned int level = (unsigned int)strtoul(e->profile_level_id + 4, NULL, 16);
        score += (int)(level & 0xFFu);
    }
    return score;
}

static int score_h265_entry(const sdp_pt_entry_t *e)
{
    int score = 100;
    /* Prefer Main profile (profile-id=1) over Main 10 (2) or others */
    if (e->h265_profile_id == 1) {
        score += 500;
    } else if (e->h265_profile_id == 0) {
        score += 200;
    }
    return score;
}

static void parse_fmtp_params(const char *params, sdp_pt_entry_t *entry)
{
    copy_str(entry->raw_fmtp, sizeof(entry->raw_fmtp), params, strlen(params));

    const char *p = params;
    while (*p) {
        while (*p == ' ' || *p == ';') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *semi = strchr(p, ';');
        size_t tok_len = semi ? (size_t)(semi - p) : strlen(p);
        if (tok_len > 19 && strncasecmp(p, "packetization-mode=", 19) == 0) {
            entry->packetization_mode = atoi(p + 19);
        } else if (tok_len > 17 && strncasecmp(p, "profile-level-id=", 17) == 0) {
            size_t val_len = tok_len - 17;
            while (val_len > 0 && isspace((unsigned char)p[17 + val_len - 1])) {
                val_len--;
            }
            copy_str(entry->profile_level_id, sizeof(entry->profile_level_id), p + 17, val_len);
            for (size_t i = 0; entry->profile_level_id[i]; i++) {
                entry->profile_level_id[i] = (char)tolower((unsigned char)entry->profile_level_id[i]);
            }
        } else if (tok_len > 4 && strncasecmp(p, "apt=", 4) == 0) {
            int apt = atoi(p + 4);
            if (apt >= 0 && apt <= 127) {
                entry->rtx_apt = apt;
            }
        } else if (tok_len > 11 && strncasecmp(p, "profile-id=", 11) == 0) {
            entry->h265_profile_id = atoi(p + 11);
        }
        if (!semi) {
            break;
        }
        p = semi + 1;
    }
}

static void parse_rtcp_fb(const char *fb, sdp_pt_entry_t *entry)
{
    while (*fb == ' ' || *fb == '\t') {
        fb++;
    }
    if (str_eq_ci(fb, "nack")) {
        entry->fb_nack = 1;
    } else if (str_eq_ci(fb, "nack pli")) {
        entry->fb_nack_pli = 1;
    } else if (str_eq_ci(fb, "ccm fir")) {
        entry->fb_ccm_fir = 1;
    } else if (str_eq_ci(fb, "transport-cc")) {
        entry->fb_transport_cc = 1;
    }
}

static void parse_candidate_line(const char *val, tailrtc_sdp_offer_t *out)
{
    if (out->candidate_count >= TAILRTC_MAX_CANDIDATES) {
        return;
    }
    char foundation[64], transport[16], ip[64], typ_kw[16], cand_type[32];
    unsigned int component = 0, priority = 0, port = 0;
    if (sscanf(val, "%63s %u %15s %u %63s %u %15s %31s",
               foundation, &component, transport, &priority, ip, &port, typ_kw, cand_type) < 8) {
        return;
    }
    if (component != 1 || !str_eq_ci(transport, "udp") || port == 0 || port > 65535) {
        return;
    }
    struct in_addr addr4;
    struct in6_addr addr6;
    if (inet_pton(AF_INET, ip, &addr4) != 1 && inet_pton(AF_INET6, ip, &addr6) != 1) {
        return;
    }
    for (size_t i = 0; i < out->candidate_count; i++) {
        if (out->candidates[i].port == (uint16_t)port && strcmp(out->candidates[i].ip, ip) == 0) {
            return;
        }
    }
    tailrtc_sdp_candidate_t *c = &out->candidates[out->candidate_count++];
    copy_str(c->ip, sizeof(c->ip), ip, strlen(ip));
    c->port = (uint16_t)port;
}

static int mid_in_bundle(const char *mid, const char bundle_mids[][32], size_t count)
{
    if (!mid || mid[0] == '\0') {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        if (strcmp(mid, bundle_mids[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void parse_bundle_group(const char *val, char bundle_mids[][32], size_t *count)
{
    const char *p = val;
    while (*p && *count < TAILRTC_MAX_MSECTIONS) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t') {
            p++;
        }
        size_t tlen = (size_t)(p - start);
        if (tlen > 0) {
            copy_str(bundle_mids[*count], 32u, start, tlen);
            (*count)++;
        }
    }
}

static int parse_direction_attr(const char *line, tailrtc_sdp_dir_t *out_dir)
{
    if (strcmp(line, "a=sendrecv") == 0) {
        *out_dir = TAILRTC_DIR_SENDRECV;
        return 1;
    }
    if (strcmp(line, "a=recvonly") == 0) {
        *out_dir = TAILRTC_DIR_RECVONLY;
        return 1;
    }
    if (strcmp(line, "a=sendonly") == 0) {
        *out_dir = TAILRTC_DIR_SENDONLY;
        return 1;
    }
    if (strcmp(line, "a=inactive") == 0) {
        *out_dir = TAILRTC_DIR_INACTIVE;
        return 1;
    }
    return 0;
}

int tailrtc_sdp_parse_offer_ex(const char *sdp, const char *preferred_codec, tailrtc_sdp_offer_t *out)
{
    if (!sdp || !out) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    out->remote_setup = TAILRTC_SETUP_ACTPASS;
    out->video_mline_idx = -1;
    out->audio_mline_idx = -1;
    out->app_mline_idx = -1;

    /* Pass 1: collect BUNDLE group mids, session default direction, and m-section metadata
     * (including mid, port, a=bundle-only, and per-m-section direction). */
    tailrtc_sdp_dir_t session_dir = TAILRTC_DIR_SENDRECV;
    int cur_msection_idx = -1;

    const char *p = sdp;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }

        char line[1024];
        copy_str(line, sizeof(line), p, len);

        if (str_starts_with(line, "m=")) {
            unsigned int port = 0;
            char kind[16] = {0}, proto[32] = {0}, first_fmt[32] = {0};
            if (out->msection_count < TAILRTC_MAX_MSECTIONS &&
                sscanf(line + 2, "%15s %u %31s %31s", kind, &port, proto, first_fmt) >= 4) {
                cur_msection_idx = (int)out->msection_count++;
                tailrtc_sdp_msection_t *ms = &out->msections[cur_msection_idx];
                copy_str(ms->kind, sizeof(ms->kind), kind, strlen(kind));
                copy_str(ms->proto, sizeof(ms->proto), proto, strlen(proto));
                copy_str(ms->first_fmt, sizeof(ms->first_fmt), first_fmt, strlen(first_fmt));
                ms->port = (uint16_t)(port > 65535u ? 65535u : port);
                ms->bundle_only = 0;
                ms->direction = session_dir;
            } else {
                cur_msection_idx = -1;
            }
        } else if (cur_msection_idx < 0) {
            if (str_starts_with(line, "a=group:BUNDLE ")) {
                parse_bundle_group(line + 15, out->bundle_mids, &out->bundle_mid_count);
            } else {
                tailrtc_sdp_dir_t d;
                if (parse_direction_attr(line, &d)) {
                    session_dir = d;
                }
            }
        } else {
            tailrtc_sdp_msection_t *ms = &out->msections[cur_msection_idx];
            if (str_starts_with(line, "a=mid:")) {
                const char *val = line + 6;
                copy_str(ms->mid, sizeof(ms->mid), val, strlen(val));
            } else if (strcmp(line, "a=bundle-only") == 0) {
                ms->bundle_only = 1;
            } else {
                tailrtc_sdp_dir_t d;
                if (parse_direction_attr(line, &d)) {
                    ms->direction = d;
                }
            }
        }

        if (!eol) {
            break;
        }
        p = eol + 1;
    }

    /* Select exact active m-section indices (RFC 8843 §7.2: port == 0 with a=bundle-only
     * in a BUNDLE group is active; port == 0 without a=bundle-only is rejected). */
    for (size_t i = 0; i < out->msection_count; i++) {
        const tailrtc_sdp_msection_t *ms = &out->msections[i];
        int is_active = (ms->port > 0u) ||
                        (ms->bundle_only && mid_in_bundle(ms->mid, out->bundle_mids, out->bundle_mid_count));
        if (!is_active) {
            continue;
        }
        if (strcmp(ms->kind, "video") == 0 && out->video_mline_idx < 0) {
            out->video_mline_idx = (int)i;
            out->has_video = 1;
            copy_str(out->video_mid, sizeof(out->video_mid), ms->mid, strlen(ms->mid));
        } else if (strcmp(ms->kind, "audio") == 0 && out->audio_mline_idx < 0) {
            out->audio_mline_idx = (int)i;
            copy_str(out->audio_mid, sizeof(out->audio_mid), ms->mid, strlen(ms->mid));
        } else if (strcmp(ms->kind, "application") == 0 && out->app_mline_idx < 0 &&
                   str_eq_ci(ms->proto, "UDP/DTLS/SCTP") &&
                   str_eq_ci(ms->first_fmt, "webrtc-datachannel")) {
            out->app_mline_idx = (int)i;
            out->has_application = 1;
            out->sctp_port = 5000u;
            out->max_message_size = 65536u; /* RFC 8841 §6.1 default when omitted */
            copy_str(out->app_mid, sizeof(out->app_mid), ms->mid, strlen(ms->mid));
        }
    }

    sdp_pt_entry_t pt_table[128];
    memset(pt_table, 0, sizeof(pt_table));
    for (int i = 0; i < 128; i++) {
        pt_table[i].rtx_apt = -1;
    }
    sdp_pt_entry_t wildcard_fb;
    memset(&wildcard_fb, 0, sizeof(wildcard_fb));

    int audio_opus_pt = -1;
    char audio_fmtp_table[128][128];
    memset(audio_fmtp_table, 0, sizeof(audio_fmtp_table));

    /* Pass 2: parse session/transport attributes and selected m-section attributes */
    size_t m_cursor = 0;
    cur_msection_idx = -1;
    int in_video = 0;
    int in_audio = 0;
    int in_app = 0;

    p = sdp;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }

        char line[1024];
        copy_str(line, sizeof(line), p, len);

        if (str_starts_with(line, "m=")) {
            unsigned int port = 0;
            char kind[16] = {0}, proto[32] = {0}, first_fmt[32] = {0};
            if (m_cursor < out->msection_count &&
                sscanf(line + 2, "%15s %u %31s %31s", kind, &port, proto, first_fmt) >= 4) {
                cur_msection_idx = (int)m_cursor++;
                in_video = (cur_msection_idx == out->video_mline_idx);
                in_audio = (cur_msection_idx == out->audio_mline_idx);
                in_app = (cur_msection_idx == out->app_mline_idx);
            } else {
                cur_msection_idx = -1;
                in_video = 0;
                in_audio = 0;
                in_app = 0;
            }
        } else if (str_starts_with(line, "a=ice-ufrag:")) {
            if (out->remote_ufrag[0] == '\0' || in_video) {
                size_t val_len = len - 12u;
                if (val_len == 0 || val_len > 256u) {
                    return -2;
                }
                copy_str(out->remote_ufrag, sizeof(out->remote_ufrag), p + 12, val_len);
            }
        } else if (str_starts_with(line, "a=ice-pwd:")) {
            if (out->remote_pwd[0] == '\0' || in_video) {
                size_t val_len = len - 10u;
                if (val_len == 0 || val_len > 256u) {
                    return -2;
                }
                copy_str(out->remote_pwd, sizeof(out->remote_pwd), p + 10, val_len);
            }
        } else if (str_starts_with(line, "a=fingerprint:sha-256 ") ||
                   str_starts_with(line, "a=fingerprint:SHA-256 ")) {
            if (out->remote_fingerprint[0] == '\0' || in_video) {
                copy_str(out->remote_fingerprint, sizeof(out->remote_fingerprint),
                         line + 22, strlen(line + 22));
                for (size_t i = 0; out->remote_fingerprint[i]; i++) {
                    out->remote_fingerprint[i] = (char)toupper((unsigned char)out->remote_fingerprint[i]);
                }
            }
        } else if (str_starts_with(line, "a=setup:")) {
            if (cur_msection_idx < 0 || in_video) {
                const char *val = line + 8;
                if (str_eq_ci(val, "active")) {
                    out->remote_setup = TAILRTC_SETUP_ACTIVE;
                } else if (str_eq_ci(val, "passive")) {
                    out->remote_setup = TAILRTC_SETUP_PASSIVE;
                } else {
                    out->remote_setup = TAILRTC_SETUP_ACTPASS;
                }
            }
        } else if (str_starts_with(line, "a=candidate:")) {
            parse_candidate_line(line + 12, out);
        } else if (in_audio) {
            if (str_starts_with(line, "a=rtpmap:")) {
                unsigned int pt = 0;
                char codec_clock[64] = {0};
                if (sscanf(line + 9, "%u %63s", &pt, codec_clock) == 2 && pt <= 127u) {
                    if (str_eq_ci(codec_clock, "opus/48000/2") && audio_opus_pt < 0) {
                        audio_opus_pt = (int)pt;
                    }
                }
            } else if (str_starts_with(line, "a=fmtp:")) {
                unsigned int pt = 0;
                const char *sp = strchr(line + 7, ' ');
                if (sp && sscanf(line + 7, "%u", &pt) == 1 && pt <= 127u) {
                    copy_str(audio_fmtp_table[pt], sizeof(audio_fmtp_table[pt]), sp + 1, strlen(sp + 1));
                }
            }
        } else if (in_app) {
            if (str_starts_with(line, "a=sctp-port:")) {
                unsigned int sport = 0;
                if (sscanf(line + 12, "%u", &sport) == 1 && sport > 0 && sport <= 65535u) {
                    out->sctp_port = (uint16_t)sport;
                }
            } else if (str_starts_with(line, "a=max-message-size:")) {
                char *endptr = NULL;
                unsigned long mms = strtoul(line + 19, &endptr, 10);
                if (endptr && endptr != line + 19 && *endptr == '\0') {
                    if (mms == 0UL || mms > TAILRTC_SCTP_MAX_MSG_SIZE) {
                        out->max_message_size = TAILRTC_SCTP_MAX_MSG_SIZE;
                    } else {
                        out->max_message_size = (uint32_t)mms;
                    }
                }
            }
        } else if (in_video) {
            if (strcmp(line, "a=rtcp-mux") == 0) {
                out->rtcp_mux = 1;
            } else if (str_starts_with(line, "a=extmap:")) {
                char id_tok[32] = {0}, uri[128] = {0};
                if (sscanf(line + 9, "%31s %127s", id_tok, uri) == 2) {
                    char *endptr = NULL;
                    unsigned long parsed_id = strtoul(id_tok, &endptr, 10);
                    if (endptr && endptr != id_tok && (*endptr == '\0' || *endptr == '/') &&
                        parsed_id >= 1 && parsed_id <= 14) {
                        if (strcmp(uri, "http://www.webrtc.org/experiments/rtp-hdrext/playout-delay") == 0) {
                            out->playout_delay_ext_id = (uint8_t)parsed_id;
                        } else if (strcmp(uri, "http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01") == 0) {
                            out->twcc_ext_id = (uint8_t)parsed_id;
                        }
                    }
                }
            } else if (str_starts_with(line, "a=rtpmap:")) {
                unsigned int pt = 0;
                char codec_clock[64] = {0};
                if (sscanf(line + 9, "%u %63s", &pt, codec_clock) == 2 && pt <= 127u) {
                    if (str_eq_ci(codec_clock, "H264/90000")) {
                        pt_table[pt].is_h264 = 1;
                        pt_table[pt].pt = (uint8_t)pt;
                    } else if (str_eq_ci(codec_clock, "H265/90000") ||
                               str_eq_ci(codec_clock, "HEVC/90000")) {
                        pt_table[pt].is_h265 = 1;
                        pt_table[pt].pt = (uint8_t)pt;
                    } else if (str_eq_ci(codec_clock, "rtx/90000")) {
                        pt_table[pt].is_rtx = 1;
                        pt_table[pt].pt = (uint8_t)pt;
                    }
                }
            } else if (str_starts_with(line, "a=fmtp:")) {
                unsigned int pt = 0;
                const char *sp = strchr(line + 7, ' ');
                if (sp && sscanf(line + 7, "%u", &pt) == 1 && pt <= 127u) {
                    pt_table[pt].pt = (uint8_t)pt;
                    parse_fmtp_params(sp + 1, &pt_table[pt]);
                }
            } else if (str_starts_with(line, "a=rtcp-fb:")) {
                const char *val = line + 10;
                const char *sp = strchr(val, ' ');
                if (sp) {
                    if (val[0] == '*' && val + 1 == sp) {
                        parse_rtcp_fb(sp + 1, &wildcard_fb);
                    } else {
                        unsigned int pt = 0;
                        if (sscanf(val, "%u", &pt) == 1 && pt <= 127u) {
                            pt_table[pt].pt = (uint8_t)pt;
                            parse_rtcp_fb(sp + 1, &pt_table[pt]);
                        }
                    }
                }
            }
        }

        if (!eol) {
            break;
        }
        p = eol + 1;
    }

    if (!out->has_video || out->remote_ufrag[0] == '\0' || out->remote_pwd[0] == '\0' ||
        out->remote_fingerprint[0] == '\0') {
        return -2;
    }

    /* Find best H.264 (packetization-mode=1) and best H.265 candidates */
    int best_h264_pt = -1;
    int best_h264_score = -1;
    int best_h265_pt = -1;
    int best_h265_score = -1;

    for (int pt = 0; pt < 128; pt++) {
        if (pt_table[pt].is_h264 && pt_table[pt].packetization_mode == 1) {
            int s = score_h264_entry(&pt_table[pt]);
            if (best_h264_pt < 0 || s > best_h264_score) {
                best_h264_score = s;
                best_h264_pt = pt;
            }
        }
        if (pt_table[pt].is_h265) {
            int s = score_h265_entry(&pt_table[pt]);
            if (best_h265_pt < 0 || s > best_h265_score) {
                best_h265_score = s;
                best_h265_pt = pt;
            }
        }
    }

    int want_h265 = 0;
    if (preferred_codec &&
        (str_eq_ci(preferred_codec, "H265") || str_eq_ci(preferred_codec, "HEVC"))) {
        want_h265 = 1;
    }

    int chosen_pt = -1;
    if (want_h265 && best_h265_pt >= 0) {
        chosen_pt = best_h265_pt;
        out->video_codec = TAILRTC_CODEC_H265;
    } else if (best_h264_pt >= 0) {
        chosen_pt = best_h264_pt;
        out->video_codec = TAILRTC_CODEC_H264;
    } else if (best_h265_pt >= 0) {
        chosen_pt = best_h265_pt;
        out->video_codec = TAILRTC_CODEC_H265;
    } else {
        return -2;
    }

    const sdp_pt_entry_t *sel = &pt_table[chosen_pt];
    out->video_pt = sel->pt;
    out->fb_nack = sel->fb_nack || wildcard_fb.fb_nack;
    out->fb_nack_pli = sel->fb_nack_pli || wildcard_fb.fb_nack_pli;
    out->fb_ccm_fir = sel->fb_ccm_fir || wildcard_fb.fb_ccm_fir;
    out->fb_transport_cc = sel->fb_transport_cc || wildcard_fb.fb_transport_cc;
    copy_str(out->video_fmtp, sizeof(out->video_fmtp), sel->raw_fmtp, strlen(sel->raw_fmtp));

    if (out->video_codec == TAILRTC_CODEC_H264) {
        out->h264_pt = sel->pt;
        out->h264_packetization_mode = sel->packetization_mode;
        if (sel->profile_level_id[0] != '\0') {
            copy_str(out->h264_profile_level_id, sizeof(out->h264_profile_level_id),
                     sel->profile_level_id, strlen(sel->profile_level_id));
        } else {
            copy_str(out->h264_profile_level_id, sizeof(out->h264_profile_level_id), "42e01f", 6);
        }
    }

    /* Find matching RTX payload type (apt == chosen_pt) */
    for (int pt = 0; pt < 128; pt++) {
        if (pt_table[pt].is_rtx && pt_table[pt].rtx_apt == chosen_pt) {
            out->rtx_pt = (uint8_t)pt;
            break;
        }
    }

    if (out->video_mid[0] == '\0') {
        copy_str(out->video_mid, sizeof(out->video_mid), "0", 1);
    }

    if (out->audio_mline_idx >= 0) {
        if (out->audio_mid[0] == '\0') {
            copy_str(out->audio_mid, sizeof(out->audio_mid), "1", 1);
        }
        if (audio_opus_pt >= 0) {
            out->audio_pt = (uint8_t)audio_opus_pt;
            if (audio_fmtp_table[audio_opus_pt][0] != '\0') {
                copy_str(out->audio_fmtp, sizeof(out->audio_fmtp),
                         audio_fmtp_table[audio_opus_pt], strlen(audio_fmtp_table[audio_opus_pt]));
                /* Check if stereo=1 or sprop-stereo=1 was offered */
                const char *fp = out->audio_fmtp;
                while (*fp) {
                    while (*fp == ' ' || *fp == ';') fp++;
                    const char *semi = strchr(fp, ';');
                    size_t tlen = semi ? (size_t)(semi - fp) : strlen(fp);
                    if ((tlen == 8u && strncasecmp(fp, "stereo=1", 8) == 0) ||
                        (tlen == 14u && strncasecmp(fp, "sprop-stereo=1", 14) == 0)) {
                        out->audio_stereo = 1;
                    }
                    if (!semi) break;
                    fp = semi + 1;
                }
            }
            /* TailRTC is a sendonly media host: only enable audio sending when the peer
             * is willing to receive (recvonly or sendrecv). */
            tailrtc_sdp_dir_t adir = out->msections[out->audio_mline_idx].direction;
            if (adir == TAILRTC_DIR_RECVONLY || adir == TAILRTC_DIR_SENDRECV) {
                out->has_audio = 1;
            }
        }
    }

    if (out->has_application && out->app_mid[0] == '\0') {
        copy_str(out->app_mid, sizeof(out->app_mid), "2", 1);
    }

    return 0;
}

int tailrtc_sdp_parse_offer(const char *sdp, tailrtc_sdp_offer_t *out)
{
    return tailrtc_sdp_parse_offer_ex(sdp, NULL, out);
}

static void sanitize_h265_fmtp(const char *src, char *dst, size_t dst_cap)
{
    if (dst_cap == 0) {
        return;
    }
    dst[0] = '\0';
    size_t pos = 0;
    const char *p = src;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ';') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        const char *semi = strchr(p, ';');
        size_t tok_len = semi ? (size_t)(semi - p) : strlen(p);
        while (tok_len > 0 && (p[tok_len - 1] == ' ' || p[tok_len - 1] == '\t')) {
            tok_len--;
        }
        if (tok_len > 0) {
            const char *emit = p;
            size_t emit_len = tok_len;
            if (tok_len >= 19 && strncasecmp(p, "sprop-max-don-diff=", 19) == 0) {
                emit = "sprop-max-don-diff=0";
                emit_len = 20;
            }
            if (pos > 0 && pos + 1 < dst_cap) {
                dst[pos++] = ';';
            }
            size_t avail = (dst_cap - 1 > pos) ? (dst_cap - 1 - pos) : 0;
            size_t copy_n = emit_len < avail ? emit_len : avail;
            memcpy(dst + pos, emit, copy_n);
            pos += copy_n;
            dst[pos] = '\0';
        }
        if (!semi) {
            break;
        }
        p = semi + 1;
    }
}

static int append_fmt(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - *pos) {
        return -1;
    }
    *pos += (size_t)n;
    return 0;
}

int tailrtc_sdp_generate_answer(const tailrtc_sdp_answer_params_t *params,
                                char *out_buf,
                                size_t out_cap)
{
    if (!params || !params->offer || !out_buf || out_cap < 256 ||
        params->host_ip_count == 0 || !params->host_ips[0]) {
        return -1;
    }

    const tailrtc_sdp_offer_t *offer = params->offer;
    const char *primary_ip = params->host_ips[0];
    struct in6_addr primary_v6;
    const char *primary_addr_type = (inet_pton(AF_INET6, primary_ip, &primary_v6) == 1) ? "IP6" : "IP4";
    const char *setup_str = params->local_is_dtls_server ? "passive" : "active";
    uint16_t answer_port = params->local_port ? params->local_port : 9u;
    int use_rtx = (offer->rtx_pt > 0 && params->rtx_ssrc != 0);
    int audio_is_inactive_offer = 0;
    if (offer->audio_mline_idx >= 0 && (size_t)offer->audio_mline_idx < offer->msection_count) {
        tailrtc_sdp_dir_t adir = offer->msections[offer->audio_mline_idx].direction;
        if (adir == TAILRTC_DIR_INACTIVE || adir == TAILRTC_DIR_SENDONLY) {
            audio_is_inactive_offer = 1;
        }
    }
    int accept_audio = (params->accept_audio && offer->has_audio && offer->audio_pt > 0 &&
                        params->audio_ssrc != 0 && !audio_is_inactive_offer &&
                        offer->audio_mline_idx >= 0);
    int accept_app = (params->accept_application && offer->has_application &&
                      offer->app_mline_idx >= 0);
    uint8_t vpt = offer->video_pt ? offer->video_pt : offer->h264_pt;
    const char *codec_name = (offer->video_codec == TAILRTC_CODEC_H265) ? "H265/90000" : "H264/90000";
    uint32_t sdp_ver = params->sdp_version >= 2u ? params->sdp_version : 2u;
    size_t pos = 0;

    /* Build BUNDLE group mid list preserving offer's a=group:BUNDLE tag order (RFC 8843 §7.3.1),
     * filtered to accepted MIDs, then appending any accepted MID not already listed. */
    const char *accepted_mids[TAILRTC_MAX_MSECTIONS];
    int accepted_emitted[TAILRTC_MAX_MSECTIONS];
    size_t accepted_count = 0;
    for (size_t i = 0; i < offer->msection_count; i++) {
        const tailrtc_sdp_msection_t *ms = &offer->msections[i];
        const char *mid = NULL;
        if ((int)i == offer->video_mline_idx) {
            mid = offer->video_mid;
        } else if ((int)i == offer->audio_mline_idx && (accept_audio || audio_is_inactive_offer)) {
            mid = offer->audio_mid[0] ? offer->audio_mid : ms->mid;
        } else if ((int)i == offer->app_mline_idx && accept_app) {
            mid = offer->app_mid;
        }
        if (mid && mid[0] != '\0' && accepted_count < TAILRTC_MAX_MSECTIONS) {
            accepted_mids[accepted_count] = mid;
            accepted_emitted[accepted_count] = 0;
            accepted_count++;
        }
    }

    char bundle_mids[256];
    size_t bpos = 0;
    bundle_mids[0] = '\0';
    for (size_t b = 0; b < offer->bundle_mid_count; b++) {
        for (size_t j = 0; j < accepted_count; j++) {
            if (!accepted_emitted[j] && strcmp(offer->bundle_mids[b], accepted_mids[j]) == 0) {
                accepted_emitted[j] = 1;
                if (append_fmt(bundle_mids, sizeof(bundle_mids), &bpos,
                               bpos > 0 ? " %s" : "%s", accepted_mids[j]) != 0) {
                    return -1;
                }
                break;
            }
        }
    }
    for (size_t j = 0; j < accepted_count; j++) {
        if (!accepted_emitted[j]) {
            accepted_emitted[j] = 1;
            if (append_fmt(bundle_mids, sizeof(bundle_mids), &bpos,
                           bpos > 0 ? " %s" : "%s", accepted_mids[j]) != 0) {
                return -1;
            }
        }
    }

    if (append_fmt(out_buf, out_cap, &pos,
                   "v=0\r\n"
                   "o=- 4219847261 %u IN IP4 127.0.0.1\r\n"
                   "s=-\r\n"
                   "t=0 0\r\n"
                   "a=group:BUNDLE %s\r\n"
                   "a=extmap-allow-mixed\r\n"
                   "a=msid-semantic: WMS desktop-video desktop-audio\r\n",
                   (unsigned)sdp_ver,
                   bundle_mids[0] ? bundle_mids : offer->video_mid) != 0) {
        return -1;
    }

    int emitted_candidates = 0;
    for (size_t i = 0; i < offer->msection_count; i++) {
        const tailrtc_sdp_msection_t *ms = &offer->msections[i];
        if ((int)i == offer->video_mline_idx) {
            const char *vdir = (ms->direction == TAILRTC_DIR_INACTIVE ||
                                ms->direction == TAILRTC_DIR_SENDONLY)
                                   ? "inactive"
                                   : "sendonly";
            if (use_rtx) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "m=video %u UDP/TLS/RTP/SAVPF %u %u\r\n",
                               (unsigned)answer_port,
                               (unsigned)vpt,
                               (unsigned)offer->rtx_pt) != 0) {
                    return -1;
                }
            } else {
                if (append_fmt(out_buf, out_cap, &pos,
                               "m=video %u UDP/TLS/RTP/SAVPF %u\r\n",
                               (unsigned)answer_port,
                               (unsigned)vpt) != 0) {
                    return -1;
                }
            }

            if (append_fmt(out_buf, out_cap, &pos,
                           "c=IN %s %s\r\n"
                           "a=rtcp:%u IN %s %s\r\n"
                           "a=ice-ufrag:%s\r\n"
                           "a=ice-pwd:%s\r\n"
                           "a=ice-options:trickle\r\n"
                           "a=fingerprint:sha-256 %s\r\n"
                           "a=setup:%s\r\n"
                           "a=mid:%s\r\n"
                           "a=%s\r\n"
                           "a=msid:desktop-video screen\r\n"
                           "a=rtcp-mux\r\n"
                           "a=rtcp-rsize\r\n"
                           "a=rtpmap:%u %s\r\n",
                           primary_addr_type,
                           primary_ip,
                           (unsigned)answer_port,
                           primary_addr_type,
                           primary_ip,
                           params->local_ufrag,
                           params->local_pwd,
                           params->local_fingerprint,
                           setup_str,
                           offer->video_mid,
                           vdir,
                           (unsigned)vpt,
                           codec_name) != 0) {
                return -1;
            }
            if (offer->fb_ccm_fir) {
                if (append_fmt(out_buf, out_cap, &pos, "a=rtcp-fb:%u ccm fir\r\n", (unsigned)vpt) != 0) {
                    return -1;
                }
            }
            if (offer->fb_nack_pli) {
                if (append_fmt(out_buf, out_cap, &pos, "a=rtcp-fb:%u nack pli\r\n", (unsigned)vpt) != 0) {
                    return -1;
                }
            }

            if (offer->fb_nack && use_rtx) {
                if (append_fmt(out_buf, out_cap, &pos, "a=rtcp-fb:%u nack\r\n", (unsigned)vpt) != 0) {
                    return -1;
                }
            }
            if (offer->fb_transport_cc) {
                if (append_fmt(out_buf, out_cap, &pos, "a=rtcp-fb:%u transport-cc\r\n", (unsigned)vpt) != 0) {
                    return -1;
                }
            }

            if (offer->video_codec == TAILRTC_CODEC_H264) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=fmtp:%u level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=%s\r\n",
                               (unsigned)vpt,
                               offer->h264_profile_level_id) != 0) {
                    return -1;
                }
            } else if (offer->video_fmtp[0] != '\0') {
                char sanitized_fmtp[sizeof(offer->video_fmtp) + 16];
                sanitize_h265_fmtp(offer->video_fmtp, sanitized_fmtp, sizeof(sanitized_fmtp));
                if (sanitized_fmtp[0] != '\0' &&
                    append_fmt(out_buf, out_cap, &pos,
                               "a=fmtp:%u %s\r\n",
                               (unsigned)vpt,
                               sanitized_fmtp) != 0) {
                    return -1;
                }
            }

            if (use_rtx) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=rtpmap:%u rtx/90000\r\n"
                               "a=fmtp:%u apt=%u\r\n"
                               "a=ssrc-group:FID %u %u\r\n"
                               "a=ssrc:%u cname:tailrtc\r\n"
                               "a=ssrc:%u msid:desktop-video screen\r\n"
                               "a=ssrc:%u cname:tailrtc\r\n"
                               "a=ssrc:%u msid:desktop-video screen\r\n",
                               (unsigned)offer->rtx_pt,
                               (unsigned)offer->rtx_pt,
                               (unsigned)vpt,
                               (unsigned)params->video_ssrc,
                               (unsigned)params->rtx_ssrc,
                               (unsigned)params->video_ssrc,
                               (unsigned)params->video_ssrc,
                               (unsigned)params->rtx_ssrc,
                               (unsigned)params->rtx_ssrc) != 0) {
                    return -1;
                }
            } else {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=ssrc:%u cname:tailrtc\r\n"
                               "a=ssrc:%u msid:desktop-video screen\r\n",
                               (unsigned)params->video_ssrc,
                               (unsigned)params->video_ssrc) != 0) {
                    return -1;
                }
            }

            if (offer->playout_delay_ext_id >= 1u && offer->playout_delay_ext_id <= 14u) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=extmap:%u http://www.webrtc.org/experiments/rtp-hdrext/playout-delay\r\n",
                               (unsigned)offer->playout_delay_ext_id) != 0) {
                    return -1;
                }
            }
            if (offer->twcc_ext_id >= 1u && offer->twcc_ext_id <= 14u) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=extmap:%u http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n",
                               (unsigned)offer->twcc_ext_id) != 0) {
                    return -1;
                }
            }
            if (!emitted_candidates) {
                emitted_candidates = 1;
                for (size_t c = 0; c < params->host_ip_count; c++) {
                    if (!params->host_ips[c] || params->host_ips[c][0] == '\0') {
                        continue;
                    }
                    uint32_t prio = 2122260223u - (uint32_t)(c * 256u);
                    if (append_fmt(out_buf, out_cap, &pos,
                                   "a=candidate:%zu 1 udp %u %s %u typ host generation 0\r\n",
                                   c + 1,
                                   (unsigned)prio,
                                   params->host_ips[c],
                                   (unsigned)params->local_port) != 0) {
                        return -1;
                    }
                }
            }
            if (append_fmt(out_buf, out_cap, &pos, "a=end-of-candidates\r\n") != 0) {
                return -1;
            }
        } else if ((int)i == offer->audio_mline_idx && accept_audio) {
            const char *afmtp = offer->audio_fmtp[0] ? offer->audio_fmtp : "minptime=10;useinbandfec=1";
            if (append_fmt(out_buf, out_cap, &pos,
                           "m=audio %u UDP/TLS/RTP/SAVPF %u\r\n"
                           "c=IN %s %s\r\n"
                           "a=rtcp:%u IN %s %s\r\n"
                           "a=ice-ufrag:%s\r\n"
                           "a=ice-pwd:%s\r\n"
                           "a=ice-options:trickle\r\n"
                           "a=fingerprint:sha-256 %s\r\n"
                           "a=setup:%s\r\n"
                           "a=mid:%s\r\n"
                           "a=sendonly\r\n"
                           "a=msid:desktop-audio system-audio\r\n"
                           "a=rtcp-mux\r\n"
                           "a=rtpmap:%u opus/48000/2\r\n"
                           "a=fmtp:%u %s\r\n"
                           "a=ssrc:%u cname:tailrtc\r\n"
                           "a=ssrc:%u msid:desktop-audio system-audio\r\n",
                           (unsigned)answer_port,
                           (unsigned)offer->audio_pt,
                           primary_addr_type,
                           primary_ip,
                           (unsigned)answer_port,
                           primary_addr_type,
                           primary_ip,
                           params->local_ufrag,
                           params->local_pwd,
                           params->local_fingerprint,
                           setup_str,
                           offer->audio_mid,
                           (unsigned)offer->audio_pt,
                           (unsigned)offer->audio_pt,
                           afmtp,
                           (unsigned)params->audio_ssrc,
                           (unsigned)params->audio_ssrc) != 0) {
                return -1;
            }
            if (!emitted_candidates) {
                emitted_candidates = 1;
                for (size_t c = 0; c < params->host_ip_count; c++) {
                    if (!params->host_ips[c] || params->host_ips[c][0] == '\0') {
                        continue;
                    }
                    uint32_t prio = 2122260223u - (uint32_t)(c * 256u);
                    if (append_fmt(out_buf, out_cap, &pos,
                                   "a=candidate:%zu 1 udp %u %s %u typ host generation 0\r\n",
                                   c + 1,
                                   (unsigned)prio,
                                   params->host_ips[c],
                                   (unsigned)answer_port) != 0) {
                        return -1;
                    }
                }
            }
            if (append_fmt(out_buf, out_cap, &pos, "a=end-of-candidates\r\n") != 0) {
                return -1;
            }
        } else if ((int)i == offer->audio_mline_idx && audio_is_inactive_offer) {
            const char *amid = offer->audio_mid[0] ? offer->audio_mid : ms->mid;
            char fmt_str[32];
            if (offer->audio_pt > 0) {
                snprintf(fmt_str, sizeof(fmt_str), "%u", (unsigned)offer->audio_pt);
            } else {
                copy_str(fmt_str, sizeof(fmt_str), ms->first_fmt, strlen(ms->first_fmt));
            }
            if (append_fmt(out_buf, out_cap, &pos,
                           "m=audio %u %s %s\r\n"
                           "c=IN %s %s\r\n"
                           "a=rtcp:%u IN %s %s\r\n"
                           "a=ice-ufrag:%s\r\n"
                           "a=ice-pwd:%s\r\n"
                           "a=ice-options:trickle\r\n"
                           "a=fingerprint:sha-256 %s\r\n"
                           "a=setup:%s\r\n"
                           "a=mid:%s\r\n"
                           "a=inactive\r\n"
                           "a=rtcp-mux\r\n",
                           (unsigned)answer_port,
                           ms->proto,
                           fmt_str,
                           primary_addr_type,
                           primary_ip,
                           (unsigned)answer_port,
                           primary_addr_type,
                           primary_ip,
                           params->local_ufrag,
                           params->local_pwd,
                           params->local_fingerprint,
                           setup_str,
                           amid) != 0) {
                return -1;
            }
            if (offer->audio_pt > 0) {
                if (append_fmt(out_buf, out_cap, &pos,
                               "a=rtpmap:%u opus/48000/2\r\n",
                               (unsigned)offer->audio_pt) != 0) {
                    return -1;
                }
            }
            if (!emitted_candidates) {
                emitted_candidates = 1;
                for (size_t c = 0; c < params->host_ip_count; c++) {
                    if (!params->host_ips[c] || params->host_ips[c][0] == '\0') {
                        continue;
                    }
                    uint32_t prio = 2122260223u - (uint32_t)(c * 256u);
                    if (append_fmt(out_buf, out_cap, &pos,
                                   "a=candidate:%zu 1 udp %u %s %u typ host generation 0\r\n",
                                   c + 1,
                                   (unsigned)prio,
                                   params->host_ips[c],
                                   (unsigned)answer_port) != 0) {
                        return -1;
                    }
                }
            }
            if (append_fmt(out_buf, out_cap, &pos, "a=end-of-candidates\r\n") != 0) {
                return -1;
            }
        } else if ((int)i == offer->app_mline_idx && accept_app) {
            uint16_t sport = offer->sctp_port ? offer->sctp_port : 5000u;
            if (append_fmt(out_buf, out_cap, &pos,
                           "m=application %u UDP/DTLS/SCTP webrtc-datachannel\r\n"
                           "c=IN %s %s\r\n"
                           "a=ice-ufrag:%s\r\n"
                           "a=ice-pwd:%s\r\n"
                           "a=ice-options:trickle\r\n"
                           "a=fingerprint:sha-256 %s\r\n"
                           "a=setup:%s\r\n"
                           "a=mid:%s\r\n"
                           "a=sctp-port:%u\r\n"
                           "a=max-message-size:262144\r\n",
                           (unsigned)answer_port,
                           primary_addr_type,
                           primary_ip,
                           params->local_ufrag,
                           params->local_pwd,
                           params->local_fingerprint,
                           setup_str,
                           offer->app_mid,
                           (unsigned)sport) != 0) {
                return -1;
            }
            if (!emitted_candidates) {
                emitted_candidates = 1;
                for (size_t c = 0; c < params->host_ip_count; c++) {
                    if (!params->host_ips[c] || params->host_ips[c][0] == '\0') {
                        continue;
                    }
                    uint32_t prio = 2122260223u - (uint32_t)(c * 256u);
                    if (append_fmt(out_buf, out_cap, &pos,
                                   "a=candidate:%zu 1 udp %u %s %u typ host generation 0\r\n",
                                   c + 1,
                                   (unsigned)prio,
                                   params->host_ips[c],
                                   (unsigned)answer_port) != 0) {
                        return -1;
                    }
                }
            }
            if (append_fmt(out_buf, out_cap, &pos, "a=end-of-candidates\r\n") != 0) {
                return -1;
            }
        } else {
            char fallback_mid[16];
            snprintf(fallback_mid, sizeof(fallback_mid), "%zu", i);
            const char *mid = ms->mid[0] ? ms->mid : fallback_mid;
            if (append_fmt(out_buf, out_cap, &pos,
                           "m=%s 0 %s %s\r\n"
                           "c=IN IP4 0.0.0.0\r\n"
                           "a=mid:%s\r\n"
                           "a=inactive\r\n",
                           ms->kind,
                           ms->proto,
                           ms->first_fmt,
                           mid) != 0) {
                return -1;
            }
        }
    }

    return 0;
}
