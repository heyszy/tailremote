#include "tailrtc_internal.h"
#include "test_common.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

static void test_usleep(unsigned usec)
{
#if defined(_WIN32)
    DWORD ms = (usec + 999u) / 1000u;
    if (ms == 0) ms = 1;
    Sleep(ms);
#else
    usleep(usec);
#endif
}

static void test_set_nonblock(tailrtc_sock_t s)
{
#if defined(_WIN32)
    u_long one = 1;
    CHECK(ioctlsocket(s, FIONBIO, &one) == 0);
#else
    int flags = fcntl(s, F_GETFL, 0);
    CHECK(flags >= 0);
    CHECK(fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0);
#endif
}

static int test_poll_read(tailrtc_sock_t s, int timeout_ms)
{
#if defined(_WIN32)
    WSAPOLLFD pfd = {.fd = s, .events = POLLRDNORM, .revents = 0};
    return (WSAPoll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLRDNORM) != 0);
#else
    struct pollfd pfd = {.fd = s, .events = POLLIN, .revents = 0};
    return (poll(&pfd, 1, timeout_ms) > 0 && (pfd.revents & POLLIN) != 0);
#endif
}

typedef struct peer_udp_ctx_s {
    tailrtc_sock_t sock;
    struct sockaddr_in server_addr;
} peer_udp_ctx_t;

static int peer_dtls_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_udp_ctx_t *p = (peer_udp_ctx_t *)vctx;
    ssize_t n = tailrtc_sendto(p->sock, buf, len, 0,
                               (const struct sockaddr *)&p->server_addr,
                               sizeof(p->server_addr));
    return (n < 0) ? -1 : (int)n;
}

static int parse_answer_field(const char *sdp, const char *prefix, char *out, size_t cap)
{
    const char *p = strstr(sdp, prefix);
    if (!p) {
        return -1;
    }
    p += strlen(prefix);
    size_t i = 0;
    while (p[i] && p[i] != '\r' && p[i] != '\n' && i + 1 < cap) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
    return i > 0 ? 0 : -1;
}

static uint32_t parse_answer_ssrc(const char *sdp)
{
    const char *p = strstr(sdp, "a=ssrc:");
    CHECK(p != NULL);
    return (uint32_t)strtoul(p + 7, NULL, 10);
}

typedef struct session_cb_state_s {
    _Atomic int connected_count;
    _Atomic int disconnected_count;
    _Atomic int keyframe_req_count;
    _Atomic int destroy_cb_done;
    int destroy_on_disconnect;
    _Atomic(tailrtc_t *) rtc_handle;

    _Atomic int dc_open_count;
    char dc_label[64];
    _Atomic int dc_msg_count;
    char dc_last_msg[256];
    size_t dc_last_msg_len;
} session_cb_state_t;

static void on_connected_cb(void *ud)
{
    session_cb_state_t *st = (session_cb_state_t *)ud;
    atomic_fetch_add(&st->connected_count, 1);
}

static void on_disconnected_cb(void *ud)
{
    session_cb_state_t *st = (session_cb_state_t *)ud;
    atomic_fetch_add(&st->disconnected_count, 1);
    if (st->destroy_on_disconnect) {
        tailrtc_t *rtc = atomic_exchange(&st->rtc_handle, NULL);
        if (rtc) {
            tailrtc_destroy(rtc);
        }
        atomic_store(&st->destroy_cb_done, 1);
    }
}

static void on_keyframe_cb(void *ud)
{
    session_cb_state_t *st = (session_cb_state_t *)ud;
    atomic_fetch_add(&st->keyframe_req_count, 1);
}

static void on_dc_open_session_cb(void *ud, const char *label)
{
    session_cb_state_t *st = (session_cb_state_t *)ud;
    if (label) {
        size_t n = strlen(label);
        if (n >= sizeof(st->dc_label)) n = sizeof(st->dc_label) - 1u;
        memcpy(st->dc_label, label, n);
        st->dc_label[n] = '\0';
    }
    atomic_fetch_add(&st->dc_open_count, 1);
}

static void on_dc_msg_session_cb(void *ud, const uint8_t *data, size_t len)
{
    session_cb_state_t *st = (session_cb_state_t *)ud;
    size_t n = len < (sizeof(st->dc_last_msg) - 1u) ? len : (sizeof(st->dc_last_msg) - 1u);
    if (data && n > 0) {
        memcpy(st->dc_last_msg, data, n);
    }
    st->dc_last_msg[n] = '\0';
    st->dc_last_msg_len = len;
    atomic_fetch_add(&st->dc_msg_count, 1);
}

static tailrtc_sock_t make_loopback_udp_sock(uint16_t *out_port)
{
    tailrtc_sock_t s = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(tailrtc_sock_is_valid(s));
    test_set_nonblock(s);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    socklen_t alen = sizeof(addr);
    CHECK(getsockname(s, (struct sockaddr *)&addr, &alen) == 0);
    *out_port = ntohs(addr.sin_port);
    return s;
}

static void establish_peer_ice_dtls(tailrtc_t *rtc,
                                    session_cb_state_t *cb_state,
                                    tailrtc_dtls_t *peer_dtls,
                                    peer_udp_ctx_t *pctx,
                                    tailrtc_sock_t peer_sock,
                                    uint16_t server_port,
                                    const char *srv_ufrag,
                                    const char *srv_pwd,
                                    const char *srv_fp,
                                    const char *peer_ufrag,
                                    uint64_t tiebreaker,
                                    const uint8_t tx_id[12],
                                    tailrtc_srtp_keys_t *out_peer_keys)
{
    memset(pctx, 0, sizeof(*pctx));
    pctx->sock = peer_sock;
    pctx->server_addr.sin_family = AF_INET;
    pctx->server_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    pctx->server_addr.sin_port = htons(server_port);

    CHECK(tailrtc_dtls_start(peer_dtls, 0, srv_fp, peer_dtls_send, pctx) == 0);

    uint8_t stun_req[256];
    int slen = tailrtc_stun_build_binding_request(
        srv_ufrag, peer_ufrag, srv_pwd, tiebreaker, tx_id, stun_req, sizeof(stun_req));
    CHECK(slen > 20);
    CHECK(tailrtc_sendto(peer_sock, stun_req, (size_t)slen, 0,
                 (const struct sockaddr *)&pctx->server_addr, sizeof(pctx->server_addr)) == slen);

    memset(out_peer_keys, 0, sizeof(*out_peer_keys));
    int peer_dtls_done = 0;
    int dtls_kicked = 0;
    uint64_t deadline = tailrtc_now_ms() + 5000ULL;

    while (tailrtc_now_ms() < deadline &&
           !(peer_dtls_done && atomic_load(&cb_state->connected_count) == 1)) {
        tailrtc_stats_t st;
        tailrtc_get_stats(rtc, &st);
        if (st.ice_connected && !dtls_kicked) {
            CHECK(tailrtc_dtls_tick(peer_dtls, out_peer_keys) >= 0);
            dtls_kicked = 1;
        }
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_DTLS && !peer_dtls_done) {
                    int r = tailrtc_dtls_feed_packet(peer_dtls, rx, (size_t)n, out_peer_keys);
                    CHECK(r >= 0);
                    if (r == 1) peer_dtls_done = 1;
                }
            }
        }
        if (dtls_kicked && !peer_dtls_done) {
            int r = tailrtc_dtls_tick(peer_dtls, out_peer_keys);
            CHECK(r >= 0);
            if (r == 1) peer_dtls_done = 1;
        }
    }

    CHECK(peer_dtls_done == 1);
    CHECK(atomic_load(&cb_state->connected_count) == 1);
}

static void run_session_scenario(int destroy_inside_callback)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);
    atomic_init(&cb_state.keyframe_req_count, 0);
    atomic_init(&cb_state.destroy_cb_done, 0);
    atomic_init(&cb_state.rtc_handle, NULL);
    cb_state.destroy_on_disconnect = destroy_inside_callback;

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.on_request_keyframe = on_keyframe_cb;
    cfg.max_bitrate_bps = 10000000u;
    cfg.mtu = 1200u;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);
    atomic_store(&cb_state.rtc_handle, rtc);

    uint16_t server_port = tailrtc_local_port(rtc);
    CHECK(server_port > 0);

    uint16_t peer_port = 0;
    tailrtc_sock_t peer_sock = make_loopback_udp_sock(&peer_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "peerufrg";
    const char *peer_pwd = "peerpassword123456789012";
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 1001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104 105\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=extmap:3 http://www.ietf.org/id/draft-holmer-rmcat-transport-wide-cc-extensions-01\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=rtcp-fb:104 nack\r\n"
        "a=rtcp-fb:104 nack pli\r\n"
        "a=rtcp-fb:104 transport-cc\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "a=rtpmap:105 rtx/90000\r\n"
        "a=fmtp:105 apt=104\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"127.0.0.1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);

    char srv_ufrag[64], srv_pwd[128], srv_fp[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) == 0);
    uint32_t srv_ssrc = parse_answer_ssrc(answer_sdp);
    CHECK(srv_ssrc != 0);
    uint32_t fid_vid_ssrc = 0, fid_rtx_ssrc = 0;
    const char *fid_line = strstr(answer_sdp, "a=ssrc-group:FID ");
    CHECK(fid_line != NULL);
    CHECK(sscanf(fid_line + 17, "%u %u", &fid_vid_ssrc, &fid_rtx_ssrc) == 2);
    CHECK(fid_vid_ssrc == srv_ssrc && fid_rtx_ssrc != 0 && fid_rtx_ssrc != srv_ssrc);

    /* Step 1: Establish ICE + DTLS */
    peer_udp_ctx_t pctx;
    tailrtc_srtp_keys_t peer_keys;
    const uint8_t tx_id[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    establish_peer_ice_dtls(rtc, &cb_state, peer_dtls, &pctx, peer_sock, server_port,
                            srv_ufrag, srv_pwd, srv_fp, peer_ufrag,
                            0x1122334455667788ULL, tx_id, &peer_keys);
    CHECK(atomic_load(&cb_state.disconnected_count) == 0);

    /* Step 2: Oversized (>1600 B) DTLS packet from peer & rogue socket must NOT disconnect session */
    uint8_t big_dtls[1700];
    memset(big_dtls, 0x16, sizeof(big_dtls));
    (void)tailrtc_sendto(peer_sock, big_dtls, sizeof(big_dtls), 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr));

    uint16_t rogue_port = 0;
    tailrtc_sock_t rogue_sock = make_loopback_udp_sock(&rogue_port);
    uint8_t rogue_dtls[64];
    memset(rogue_dtls, 0x15, sizeof(rogue_dtls)); /* DTLS alert byte from wrong peer */
    (void)tailrtc_sendto(rogue_sock, rogue_dtls, sizeof(rogue_dtls), 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr));
    tailrtc_sock_close(rogue_sock);

    /* Step 3: Send authenticated RTCP PLI over UDP -> verify on_request_keyframe fires */
    tailrtc_srtp_t *peer_srtp = tailrtc_srtp_create(&peer_keys);
    CHECK(peer_srtp != NULL);

    uint8_t pli[64];
    memset(pli, 0, sizeof(pli));
    pli[0] = 0x81u; /* V=2, FMT=1 (PLI) */
    pli[1] = 206u;  /* PT=206 (PSFB) */
    pli[2] = 0x00u;
    pli[3] = 0x02u; /* length = 2 (12 bytes) */
    pli[4] = 0x00u; pli[5] = 0x00u; pli[6] = 0x00u; pli[7] = 0x01u; /* sender SSRC */
    pli[8]  = (uint8_t)((srv_ssrc >> 24) & 0xFFu);
    pli[9]  = (uint8_t)((srv_ssrc >> 16) & 0xFFu);
    pli[10] = (uint8_t)((srv_ssrc >> 8) & 0xFFu);
    pli[11] = (uint8_t)(srv_ssrc & 0xFFu);
    int pli_len = 12;
    CHECK(tailrtc_srtp_protect_rtcp(peer_srtp, pli, &pli_len, (int)sizeof(pli)) == 0);
    CHECK(tailrtc_sendto(peer_sock, pli, (size_t)pli_len, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == pli_len);

    uint64_t deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.keyframe_req_count) == 0) {
        test_usleep(5000);
    }
    CHECK(atomic_load(&cb_state.keyframe_req_count) == 1);

    tailrtc_stats_t st;
    tailrtc_get_stats(rtc, &st);
    CHECK(st.connected == 1);
    CHECK(st.pli_count == 1);
    CHECK(atomic_load(&cb_state.disconnected_count) == 0);

    /* Send an H.264 IDR frame and verify peer receives & unprotects it and stats reflect sendto() */
    uint8_t sps[8] = {0x67, 0x64, 0x00, 0x32, 0xAC, 0xD9, 0x40, 0x50};
    uint8_t pps[4] = {0x68, 0xEB, 0xEC, 0xB2};
    uint8_t avcc[4 + 64];
    avcc[0] = 0; avcc[1] = 0; avcc[2] = 0; avcc[3] = 64;
    avcc[4] = 0x65;
    memset(avcc + 5, 0xAB, 63);
    tailrtc_video_frame_t vf = {0};
    vf.codec = TAILRTC_CODEC_H264;
    vf.data = avcc;
    vf.len = sizeof(avcc);
    vf.is_avcc = 1;
    vf.rtp_timestamp_90khz = 90000;
    vf.is_keyframe = 1;
    vf.sps = sps;
    vf.sps_len = sizeof(sps);
    vf.pps = pps;
    vf.pps_len = sizeof(pps);
    int sent_pkts = tailrtc_send_video_frame_ex(rtc, &vf);
    CHECK(sent_pkts == 2);

    int rtp_received = 0;
    uint16_t first_orig_seq = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtp_received < 2) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen > 12);
                    if (rtp_received == 0) {
                        first_orig_seq = (uint16_t)(((uint16_t)rx[2] << 8) | rx[3]);
                    }
                    rtp_received++;
                }
            }
        }
    }
    CHECK(rtp_received == 2);
    deadline = tailrtc_now_ms() + 500ULL;
    do {
        tailrtc_get_stats(rtc, &st);
        if (st.packets_sent >= 2) break;
        test_usleep(5000);
    } while (tailrtc_now_ms() < deadline);
    CHECK(st.packets_sent == 2 && st.bytes_sent > 0 && st.frames_sent == 1 && st.keyframes_sent == 1);

    /* Step 3b: Send RTCP Generic NACK for first_orig_seq -> verify RFC 4588 RTX retransmission */
    uint8_t nack[64];
    memset(nack, 0, sizeof(nack));
    nack[0] = 0x81u; /* V=2, FMT=1 (NACK) */
    nack[1] = 205u;  /* PT=205 (RTPFB) */
    nack[2] = 0x00u;
    nack[3] = 0x03u; /* length = 3 (16 bytes) */
    nack[4] = 0x00u; nack[5] = 0x00u; nack[6] = 0x00u; nack[7] = 0x01u;
    nack[8]  = (uint8_t)((srv_ssrc >> 24) & 0xFFu);
    nack[9]  = (uint8_t)((srv_ssrc >> 16) & 0xFFu);
    nack[10] = (uint8_t)((srv_ssrc >> 8) & 0xFFu);
    nack[11] = (uint8_t)(srv_ssrc & 0xFFu);
    nack[12] = (uint8_t)((first_orig_seq >> 8) & 0xFFu);
    nack[13] = (uint8_t)(first_orig_seq & 0xFFu);
    nack[14] = 0x00u;
    nack[15] = 0x00u;
    int nack_len = 16;
    CHECK(tailrtc_srtp_protect_rtcp(peer_srtp, nack, &nack_len, (int)sizeof(nack)) == 0);
    CHECK(tailrtc_sendto(peer_sock, nack, (size_t)nack_len, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == nack_len);

    int rtx_received = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtx_received == 0) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen > 14);
                    uint8_t pt = (uint8_t)(rx[1] & 0x7Fu);
                    uint32_t pkt_ssrc = ((uint32_t)rx[8] << 24) | ((uint32_t)rx[9] << 16) |
                                        ((uint32_t)rx[10] << 8) | (uint32_t)rx[11];
                    CHECK(pt == 105u);
                    CHECK(pkt_ssrc == fid_rtx_ssrc);
                    size_t hdr_len = 12u;
                    if (rx[0] & 0x10u) {
                        uint16_t ext_words = (uint16_t)(((uint16_t)rx[14] << 8) | rx[15]);
                        hdr_len += 4u + (size_t)ext_words * 4u;
                    }
                    CHECK((size_t)rlen >= hdr_len + 2u);
                    uint16_t osn = (uint16_t)(((uint16_t)rx[hdr_len] << 8) | rx[hdr_len + 1u]);
                    CHECK(osn == first_orig_seq);
                    rtx_received = 1;
                }
            }
        }
    }
    CHECK(rtx_received == 1);
    deadline = tailrtc_now_ms() + 500ULL;
    do {
        tailrtc_get_stats(rtc, &st);
        if (st.retransmitted_packets_sent >= 1u) break;
        test_usleep(5000);
    } while (tailrtc_now_ms() < deadline);
    CHECK(st.nack_count >= 1u && st.retransmitted_packets_sent == 1u && st.retransmitted_bytes_sent > 0u);

    /* Step 4: Peer sends DTLS close_notify -> on_disconnected MUST fire once BEFORE local teardown */
    CHECK(tailrtc_dtls_send_close_notify(peer_dtls) == 0);

    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.disconnected_count) == 0) {
        test_usleep(5000);
    }
    CHECK(atomic_load(&cb_state.disconnected_count) == 1);

    if (!destroy_inside_callback) {
        tailrtc_get_stats(rtc, &st);
        CHECK(st.connected == 0);
        tailrtc_destroy(rtc);
        CHECK(atomic_load(&cb_state.disconnected_count) == 1);
    } else {
        /* Bounded wait for the callback to finish tailrtc_destroy(), then verify deferred
         * cleanup completed by re-binding a fresh UDP socket to the exact destroyed port. */
        deadline = tailrtc_now_ms() + 2000ULL;
        while (tailrtc_now_ms() < deadline && atomic_load(&cb_state.destroy_cb_done) == 0) {
            test_usleep(2000);
        }
        CHECK(atomic_load(&cb_state.destroy_cb_done) == 1);
        CHECK(atomic_load(&cb_state.rtc_handle) == NULL);
        CHECK(atomic_load(&cb_state.disconnected_count) == 1);

        int rebound = 0;
        deadline = tailrtc_now_ms() + 2000ULL;
        while (tailrtc_now_ms() < deadline) {
            tailrtc_sock_t probe = socket(AF_INET, SOCK_DGRAM, 0);
            CHECK(probe >= 0);
            struct sockaddr_in addr;
            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(server_port);
            if (bind(probe, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                tailrtc_sock_close(probe);
                rebound = 1;
                break;
            }
            tailrtc_sock_close(probe);
            test_usleep(2000);
        }
        CHECK(rebound == 1);
    }

    tailrtc_srtp_destroy(peer_srtp);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer_sock);
}

typedef struct peer_sctp_ctx_s {
    tailrtc_dtls_t *dtls;
    int msg_count;
    char last_msg[256];
    size_t last_msg_len;
} peer_sctp_ctx_t;

static int peer_sctp_send_cb(void *vctx, const uint8_t *buf, size_t len)
{
    peer_sctp_ctx_t *p = (peer_sctp_ctx_t *)vctx;
    return tailrtc_dtls_write_app_data(p->dtls, buf, len);
}

static void peer_sctp_msg_cb(void *vctx, uint16_t stream_id, uint32_t ppid,
                             const uint8_t *data, size_t len)
{
    (void)stream_id;
    (void)ppid;
    peer_sctp_ctx_t *p = (peer_sctp_ctx_t *)vctx;
    size_t n = len < (sizeof(p->last_msg) - 1u) ? len : (sizeof(p->last_msg) - 1u);
    if (data && n > 0) {
        memcpy(p->last_msg, data, n);
    }
    p->last_msg[n] = '\0';
    p->last_msg_len = len;
    p->msg_count++;
}

static void run_m3_audio_renegotiation_and_dc_scenario(void)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);
    atomic_init(&cb_state.keyframe_req_count, 0);
    atomic_init(&cb_state.destroy_cb_done, 0);
    atomic_init(&cb_state.rtc_handle, NULL);
    atomic_init(&cb_state.dc_open_count, 0);
    atomic_init(&cb_state.dc_msg_count, 0);

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.on_datachannel_open = on_dc_open_session_cb;
    cfg.on_datachannel_message = on_dc_msg_session_cb;
    cfg.max_bitrate_bps = 10000000u;
    cfg.mtu = 1200u;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);

    uint16_t server_port = tailrtc_local_port(rtc);
    CHECK(server_port > 0);

    uint16_t peer_port = 0;
    tailrtc_sock_t peer_sock = make_loopback_udp_sock(&peer_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "m3ufrag1";
    const char *peer_pwd = "m3password12345678901234";
    const char *peer_fp = tailrtc_dtls_fingerprint(peer_dtls);

    /* Initial offer: video + SCTP application DataChannel (no audio yet) */
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 2001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=mid:1\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:262144\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, peer_fp);
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"127.0.0.1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);
    CHECK(strstr(answer_sdp, "UDP/DTLS/SCTP webrtc-datachannel") != NULL);
    CHECK(strstr(answer_sdp, "a=sctp-port:5000") != NULL);

    tailrtc_stats_t st;
    tailrtc_get_stats(rtc, &st);
    CHECK(st.audio_enabled == 0);

    char srv_ufrag[64], srv_pwd[128], srv_fp[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) == 0);

    /* Establish ICE + DTLS */
    peer_udp_ctx_t pctx;
    tailrtc_srtp_keys_t peer_keys;
    const uint8_t tx_id[12] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 10, 11, 12};
    establish_peer_ice_dtls(rtc, &cb_state, peer_dtls, &pctx, peer_sock, server_port,
                            srv_ufrag, srv_pwd, srv_fp, peer_ufrag,
                            0x2233445566778899ULL, tx_id, &peer_keys);

    tailrtc_srtp_t *peer_srtp = tailrtc_srtp_create(&peer_keys);
    CHECK(peer_srtp != NULL);

    /* Part A: Live SCTP-over-DTLS DataChannel handshake + bidirectional messages */
    peer_sctp_ctx_t psctx;
    memset(&psctx, 0, sizeof(psctx));
    psctx.dtls = peer_dtls;

    tailrtc_sctp_config_t scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.local_port = 5000u;
    scfg.remote_port = 5000u;
    scfg.is_client = 1;
    scfg.cb_ctx = &psctx;
    scfg.send_cb = peer_sctp_send_cb;
    scfg.on_dc_message = peer_sctp_msg_cb;

    tailrtc_sctp_t *peer_sctp = tailrtc_sctp_create(&scfg);
    CHECK(peer_sctp != NULL);
    tailrtc_sctp_start(peer_sctp, tailrtc_now_ms());

    int dcep_sent = 0;
    int ping_sent = 0;
    int pong_sent = 0;
    const char *ping_msg = "{\"type\":\"ping\"}";
    const char *pong_msg = "{\"type\":\"pong\"}";

    uint64_t deadline = tailrtc_now_ms() + 5000ULL;
    while (tailrtc_now_ms() < deadline &&
           !(atomic_load(&cb_state.dc_msg_count) >= 1 && psctx.msg_count >= 1)) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_DTLS) {
                    int drc = tailrtc_dtls_feed_packet(peer_dtls, rx, (size_t)n, &peer_keys);
                    CHECK(drc >= 0);
                    if (drc == 2) {
                        uint8_t sctp_buf[1600];
                        for (;;) {
                            int rlen = tailrtc_dtls_read_app_data(peer_dtls, sctp_buf, sizeof(sctp_buf));
                            if (rlen > 0) {
                                CHECK(tailrtc_sctp_feed_packet(peer_sctp, sctp_buf, (size_t)rlen, tailrtc_now_ms()) == 0);
                                continue;
                            }
                            CHECK(rlen == 0);
                            break;
                        }
                    }
                }
            }
        }
        uint64_t now = tailrtc_now_ms();
        tailrtc_sctp_tick(peer_sctp, now);

        if (!dcep_sent && tailrtc_sctp_is_established(peer_sctp)) {
            uint8_t dcep_open[12 + 5];
            memset(dcep_open, 0, sizeof(dcep_open));
            dcep_open[0] = 0x03u;
            dcep_open[9] = 5u;
            memcpy(dcep_open + 12, "input", 5);
            CHECK(tailrtc_sctp_send_message(peer_sctp, 0u, 50u, dcep_open, sizeof(dcep_open), now) == 0);
            dcep_sent = 1;
        }
        if (!ping_sent && tailrtc_sctp_is_dc_open(peer_sctp)) {
            CHECK(tailrtc_sctp_enqueue_text(peer_sctp, ping_msg, strlen(ping_msg)) == 0);
            ping_sent = 1;
        }
        if (!pong_sent && atomic_load(&cb_state.dc_open_count) >= 1) {
            CHECK(tailrtc_send_datachannel(rtc, pong_msg, strlen(pong_msg)) == 0);
            pong_sent = 1;
        }
    }

    CHECK(atomic_load(&cb_state.dc_open_count) == 1);
    CHECK(strcmp(cb_state.dc_label, "input") == 0);
    CHECK(atomic_load(&cb_state.dc_msg_count) == 1);
    CHECK(strcmp(cb_state.dc_last_msg, ping_msg) == 0);
    CHECK(psctx.msg_count == 1);
    CHECK(strcmp(psctx.last_msg, pong_msg) == 0);

    /* Part B: Renegotiate offer to ENABLE audio -> send encrypted SRTP Opus packets */
    char audio_offer_sdp[2560];
    olen = snprintf(
        audio_offer_sdp, sizeof(audio_offer_sdp),
        "v=0\r\n"
        "o=- 2001 3 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1 2\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=mid:1\r\n"
        "a=sctp-port:5000\r\n"
        "a=max-message-size:262144\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=mid:2\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=fmtp:111 minptime=10;useinbandfec=1;stereo=1\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, peer_fp);
    CHECK(olen > 0 && (size_t)olen < sizeof(audio_offer_sdp));

    CHECK(tailrtc_renegotiate_offer(rtc, audio_offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);
    CHECK(strstr(answer_sdp, "m=audio ") != NULL);
    CHECK(strstr(answer_sdp, "UDP/TLS/RTP/SAVPF 111") != NULL);
    CHECK(strstr(answer_sdp, "a=rtpmap:111 opus/48000/2") != NULL);

    tailrtc_get_stats(rtc, &st);
    CHECK(st.audio_enabled == 1);
    CHECK(st.audio_stereo == 1);

    const uint8_t opus_frame[32] = {
        0xF8, 0xFF, 0xFE, 0x01, 0x02, 0x03, 0x04, 0x05,
        0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
        0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0, 0xF0, 0x0F,
        0x1E, 0x2D, 0x3C, 0x4B, 0x5A, 0x69, 0x78, 0x87
    };
    CHECK(tailrtc_send_audio_packet(rtc, opus_frame, sizeof(opus_frame), 960u) == 0);
    CHECK(tailrtc_send_audio_packet(rtc, opus_frame, sizeof(opus_frame), 1920u) == 0);

    int audio_pkts_received = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && audio_pkts_received < 2) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen == (int)(12u + sizeof(opus_frame)));
                    uint8_t pt = (uint8_t)(rx[1] & 0x7Fu);
                    uint32_t ts = ((uint32_t)rx[4] << 24) | ((uint32_t)rx[5] << 16) |
                                  ((uint32_t)rx[6] << 8)  | (uint32_t)rx[7];
                    CHECK(pt == 111u);
                    CHECK(ts == (audio_pkts_received == 0 ? 960u : 1920u));
                    CHECK(memcmp(rx + 12u, opus_frame, sizeof(opus_frame)) == 0);
                    audio_pkts_received++;
                }
            }
        }
    }
    CHECK(audio_pkts_received == 2);
    deadline = tailrtc_now_ms() + 500ULL;
    do {
        tailrtc_get_stats(rtc, &st);
        if (st.audio_packets_sent >= 2u) break;
        test_usleep(5000);
    } while (tailrtc_now_ms() < deadline);
    CHECK(st.audio_packets_sent == 2u && st.audio_bytes_sent > 0u);

    /* Part C: Renegotiate offer to DISABLE audio (a=inactive audio m-section) -> verify audio_enabled clears & packets drop */
    char inactive_audio_offer[2560];
    snprintf(inactive_audio_offer, sizeof(inactive_audio_offer),
             "%s"
             "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
             "c=IN IP4 0.0.0.0\r\n"
             "a=mid:2\r\n"
             "a=inactive\r\n"
             "a=rtcp-mux\r\n"
             "a=rtpmap:111 opus/48000/2\r\n",
             offer_sdp);
    CHECK(tailrtc_renegotiate_offer(rtc, inactive_audio_offer, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);
    CHECK(strstr(answer_sdp, "a=inactive\r\n") != NULL);
    tailrtc_get_stats(rtc, &st);
    CHECK(st.audio_enabled == 0);
    CHECK(st.audio_stereo == 0);

    CHECK(tailrtc_send_audio_packet(rtc, opus_frame, sizeof(opus_frame), 2880u) == 0);
    test_usleep(30000);
    tailrtc_get_stats(rtc, &st);
    CHECK(st.audio_packets_sent == 2u);

    tailrtc_sctp_destroy(peer_sctp);
    tailrtc_destroy(rtc);
    tailrtc_srtp_destroy(peer_srtp);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer_sock);
}

typedef struct peer_udp6_ctx_s {
    tailrtc_sock_t sock;
    struct sockaddr_in6 server_addr;
} peer_udp6_ctx_t;

static int peer_dtls6_send(void *vctx, const uint8_t *buf, size_t len)
{
    peer_udp6_ctx_t *p = (peer_udp6_ctx_t *)vctx;
    ssize_t n = tailrtc_sendto(p->sock, buf, len, 0,
                               (const struct sockaddr *)&p->server_addr,
                               sizeof(p->server_addr));
    return (n < 0) ? -1 : (int)n;
}

static tailrtc_sock_t make_loopback_udp6_sock(uint16_t *out_port)
{
    tailrtc_sock_t s = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(tailrtc_sock_is_valid(s));
    test_set_nonblock(s);

    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_loopback;
    addr.sin6_port = 0;
    CHECK(bind(s, (struct sockaddr *)&addr, sizeof(addr)) == 0);

    socklen_t alen = sizeof(addr);
    CHECK(getsockname(s, (struct sockaddr *)&addr, &alen) == 0);
    *out_port = ntohs(addr.sin6_port);
    return s;
}

static void run_ipv6_loopback_session_scenario(void)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);
    atomic_init(&cb_state.keyframe_req_count, 0);
    atomic_init(&cb_state.destroy_cb_done, 0);
    atomic_init(&cb_state.rtc_handle, NULL);

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.max_bitrate_bps = 10000000u;
    cfg.mtu = 1200u;
    cfg.tailscale_only = 0;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);

    uint16_t server_port = tailrtc_local_port(rtc);
    CHECK(server_port > 0);

    uint16_t peer_port = 0;
    tailrtc_sock_t peer_sock = make_loopback_udp6_sock(&peer_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "v6ufrag1";
    const char *peer_pwd = "v6password12345678901234";
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 3001 2 IN IP6 ::1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
        "c=IN IP6 ::1\r\n"
        "a=candidate:1 1 udp 2122260223 ::1 %u typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n",
        (unsigned)peer_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"::1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 1, answer_sdp, sizeof(answer_sdp)) == 0);
    CHECK(strstr(answer_sdp, "c=IN IP6 ::1\r\n") != NULL);
    CHECK(strstr(answer_sdp, " ::1 ") != NULL);

    char srv_ufrag[64], srv_pwd[128], srv_fp[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=fingerprint:sha-256 ", srv_fp, sizeof(srv_fp)) == 0);

    peer_udp6_ctx_t pctx;
    memset(&pctx, 0, sizeof(pctx));
    pctx.sock = peer_sock;
    pctx.server_addr.sin6_family = AF_INET6;
    pctx.server_addr.sin6_addr = in6addr_loopback;
    pctx.server_addr.sin6_port = htons(server_port);

    CHECK(tailrtc_dtls_start(peer_dtls, 0, srv_fp, peer_dtls6_send, &pctx) == 0);

    const uint8_t tx_id[12] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB, 0xAC};
    uint8_t stun_req[256];
    int slen = tailrtc_stun_build_binding_request(
        srv_ufrag, peer_ufrag, srv_pwd, 0x33445566778899AAULL, tx_id, stun_req, sizeof(stun_req));
    CHECK(slen > 20);
    CHECK(tailrtc_sendto(peer_sock, stun_req, (size_t)slen, 0,
                 (const struct sockaddr *)&pctx.server_addr, sizeof(pctx.server_addr)) == slen);

    tailrtc_srtp_keys_t peer_keys;
    memset(&peer_keys, 0, sizeof(peer_keys));
    int saw_ipv6_stun_resp = 0;
    int peer_dtls_done = 0;
    int dtls_kicked = 0;
    uint64_t deadline = tailrtc_now_ms() + 5000ULL;

    while (tailrtc_now_ms() < deadline &&
           !(saw_ipv6_stun_resp && peer_dtls_done && atomic_load(&cb_state.connected_count) == 1)) {
        tailrtc_stats_t st;
        tailrtc_get_stats(rtc, &st);
        if (st.ice_connected && !dtls_kicked) {
            CHECK(tailrtc_dtls_tick(peer_dtls, &peer_keys) >= 0);
            dtls_kicked = 1;
        }
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                tailrtc_pkt_kind_t k = tailrtc_demux_packet(rx, (size_t)n);
                if (k == TAILRTC_PKT_STUN && n >= 44 && rx[0] == 0x01u && rx[1] == 0x01u &&
                    memcmp(rx + 8, tx_id, 12) == 0) {
                    /* Verify IPv6 XOR-MAPPED-ADDRESS (family 0x02) for [::1]:peer_port */
                    CHECK(rx[20] == 0x00u && rx[21] == 0x20u);
                    CHECK(rx[22] == 0x00u && rx[23] == 20u);
                    CHECK(rx[24] == 0x00u && rx[25] == 0x02u);
                    uint16_t xport = (uint16_t)(((uint16_t)rx[26] << 8) | rx[27]);
                    CHECK((uint16_t)(xport ^ 0x2112u) == peer_port);
                    uint8_t mask[16] = {0x21u, 0x12u, 0xA4u, 0x42u};
                    memcpy(mask + 4u, tx_id, 12u);
                    uint8_t dec[16];
                    for (size_t i = 0; i < 16u; i++) {
                        dec[i] = (uint8_t)(rx[28u + i] ^ mask[i]);
                    }
                    CHECK(memcmp(dec, in6addr_loopback.s6_addr, 16u) == 0);
                    saw_ipv6_stun_resp = 1;
                } else if (k == TAILRTC_PKT_DTLS && !peer_dtls_done) {
                    int r = tailrtc_dtls_feed_packet(peer_dtls, rx, (size_t)n, &peer_keys);
                    CHECK(r >= 0);
                    if (r == 1) peer_dtls_done = 1;
                }
            }
        }
        if (dtls_kicked && !peer_dtls_done) {
            int r = tailrtc_dtls_tick(peer_dtls, &peer_keys);
            CHECK(r >= 0);
            if (r == 1) peer_dtls_done = 1;
        }
    }

    CHECK(saw_ipv6_stun_resp == 1);
    CHECK(peer_dtls_done == 1);
    CHECK(atomic_load(&cb_state.connected_count) == 1);

    /* Send an H.264 IDR frame over IPv6 and verify peer receives & SRTP-unprotects it */
    tailrtc_srtp_t *peer_srtp = tailrtc_srtp_create(&peer_keys);
    CHECK(peer_srtp != NULL);

    uint8_t sps[8] = {0x67, 0x64, 0x00, 0x32, 0xAC, 0xD9, 0x40, 0x50};
    uint8_t pps[4] = {0x68, 0xEB, 0xEC, 0xB2};
    uint8_t avcc[4 + 64];
    avcc[0] = 0; avcc[1] = 0; avcc[2] = 0; avcc[3] = 64;
    avcc[4] = 0x65;
    memset(avcc + 5, 0xCD, 63);
    tailrtc_video_frame_t vf = {0};
    vf.codec = TAILRTC_CODEC_H264;
    vf.data = avcc;
    vf.len = sizeof(avcc);
    vf.is_avcc = 1;
    vf.rtp_timestamp_90khz = 90000;
    vf.is_keyframe = 1;
    vf.sps = sps;
    vf.sps_len = sizeof(sps);
    vf.pps = pps;
    vf.pps_len = sizeof(pps);
    CHECK(tailrtc_send_video_frame_ex(rtc, &vf) == 2);

    int rtp_received = 0;
    deadline = tailrtc_now_ms() + 2000ULL;
    while (tailrtc_now_ms() < deadline && rtp_received < 2) {
        if (test_poll_read(peer_sock, 10)) {
            uint8_t rx[2048];
            for (;;) {
                ssize_t n = tailrtc_recvfrom(peer_sock, rx, sizeof(rx), 0, NULL, NULL);
                if (n <= 0) break;
                if (tailrtc_demux_packet(rx, (size_t)n) == TAILRTC_PKT_RTP) {
                    int rlen = (int)n;
                    CHECK(tailrtc_srtp_unprotect_rtp(peer_srtp, rx, &rlen) == 0);
                    CHECK(rlen > 12);
                    rtp_received++;
                }
            }
        }
    }
    CHECK(rtp_received == 2);

    tailrtc_destroy(rtc);
    tailrtc_srtp_destroy(peer_srtp);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer_sock);
}

static void run_tailscale_only_rejection_scenario(void)
{
    session_cb_state_t cb_state;
    memset(&cb_state, 0, sizeof(cb_state));
    atomic_init(&cb_state.connected_count, 0);
    atomic_init(&cb_state.disconnected_count, 0);

    tailrtc_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.user_data = &cb_state;
    cfg.on_connected = on_connected_cb;
    cfg.on_disconnected = on_disconnected_cb;
    cfg.tailscale_only = 1;

    tailrtc_t *rtc = tailrtc_create(&cfg);
    CHECK(rtc != NULL);

    uint16_t server_port = tailrtc_local_port(rtc);
    CHECK(server_port > 0);

    uint16_t peer4_port = 0;
    tailrtc_sock_t peer4_sock = make_loopback_udp_sock(&peer4_port);
    uint16_t peer6_port = 0;
    tailrtc_sock_t peer6_sock = make_loopback_udp6_sock(&peer6_port);

    tailrtc_dtls_t *peer_dtls = tailrtc_dtls_create();
    CHECK(peer_dtls != NULL);

    const char *peer_ufrag = "lanufrag";
    const char *peer_pwd = "lanpassword1234567890123";
    char offer_sdp[2048];
    int olen = snprintf(
        offer_sdp, sizeof(offer_sdp),
        "v=0\r\n"
        "o=- 4001 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 104\r\n"
        "c=IN IP4 127.0.0.1\r\n"
        "a=candidate:1 1 udp 2122260223 127.0.0.1 %u typ host generation 0\r\n"
        "a=candidate:2 1 udp 2122259967 ::1 %u typ host generation 0\r\n"
        "a=candidate:3 1 udp 2122259711 192.168.1.50 55555 typ host generation 0\r\n"
        "a=candidate:4 1 udp 2122259455 fd00::1 55556 typ host generation 0\r\n"
        "a=ice-ufrag:%s\r\n"
        "a=ice-pwd:%s\r\n"
        "a=fingerprint:sha-256 %s\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:104 H264/90000\r\n"
        "a=fmtp:104 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=640032\r\n",
        (unsigned)peer4_port, (unsigned)peer6_port, peer_ufrag, peer_pwd, tailrtc_dtls_fingerprint(peer_dtls));
    CHECK(olen > 0 && (size_t)olen < sizeof(offer_sdp));

    const char *host_ips[] = {"100.64.0.1", "fd7a:115c:a1e0::1"};
    char answer_sdp[4096];
    CHECK(tailrtc_handle_offer(rtc, offer_sdp, host_ips, 2, answer_sdp, sizeof(answer_sdp)) == 0);

    char srv_ufrag[64], srv_pwd[128];
    CHECK(parse_answer_field(answer_sdp, "a=ice-ufrag:", srv_ufrag, sizeof(srv_ufrag)) == 0);
    CHECK(parse_answer_field(answer_sdp, "a=ice-pwd:", srv_pwd, sizeof(srv_pwd)) == 0);

    /* Wait 120 ms (> 2x 50 ms STUN check interval) and verify no outbound STUN check hits 127.0.0.1 or ::1 */
    test_usleep(120000);
    uint8_t rx[2048];
    CHECK(tailrtc_recvfrom(peer4_sock, rx, sizeof(rx), 0, NULL, NULL) < 0);
    CHECK(tailrtc_recvfrom(peer6_sock, rx, sizeof(rx), 0, NULL, NULL) < 0);

    /* Send valid authenticated STUN Binding Requests from 127.0.0.1 and ::1 -> MUST be dropped */
    const uint8_t tx4[12] = {1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23};
    const uint8_t tx6[12] = {2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24};
    uint8_t req4[256], req6[256];
    int len4 = tailrtc_stun_build_binding_request(srv_ufrag, peer_ufrag, srv_pwd, 1ULL, tx4, req4, sizeof(req4));
    int len6 = tailrtc_stun_build_binding_request(srv_ufrag, peer_ufrag, srv_pwd, 2ULL, tx6, req6, sizeof(req6));
    CHECK(len4 > 20 && len6 > 20);

    struct sockaddr_in srv4;
    memset(&srv4, 0, sizeof(srv4));
    srv4.sin_family = AF_INET;
    srv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    srv4.sin_port = htons(server_port);
    CHECK(tailrtc_sendto(peer4_sock, req4, (size_t)len4, 0, (const struct sockaddr *)&srv4, sizeof(srv4)) == len4);

    struct sockaddr_in6 srv6;
    memset(&srv6, 0, sizeof(srv6));
    srv6.sin6_family = AF_INET6;
    srv6.sin6_addr = in6addr_loopback;
    srv6.sin6_port = htons(server_port);
    CHECK(tailrtc_sendto(peer6_sock, req6, (size_t)len6, 0, (const struct sockaddr *)&srv6, sizeof(srv6)) == len6);

    test_usleep(120000);
    CHECK(tailrtc_recvfrom(peer4_sock, rx, sizeof(rx), 0, NULL, NULL) < 0);
    CHECK(tailrtc_recvfrom(peer6_sock, rx, sizeof(rx), 0, NULL, NULL) < 0);

    tailrtc_stats_t st;
    tailrtc_get_stats(rtc, &st);
    CHECK(st.ice_connected == 0);
    CHECK(st.dtls_connected == 0);
    CHECK(st.connected == 0);
    CHECK(atomic_load(&cb_state.connected_count) == 0);

    tailrtc_destroy(rtc);
    tailrtc_dtls_destroy(peer_dtls);
    tailrtc_sock_close(peer4_sock);
    tailrtc_sock_close(peer6_sock);
}

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif
    CHECK(tailrtc_srtp_global_init() == 0);

    /* Scenario 1: Normal teardown after peer DTLS close_notify + PLI + oversized DTLS guard */
    run_session_scenario(0);

    /* Scenario 2: tailrtc_destroy called directly from inside I/O thread on_disconnected callback */
    run_session_scenario(1);

    /* Scenario 3: Live loopback audio renegotiation (enable/disable), SRTP audio, and SCTP-over-DTLS DataChannel */
    run_m3_audio_renegotiation_and_dc_scenario();

    /* Scenario 4: Dual-stack IPv6 [::1] loopback session (ICE/STUN + DTLS + SRTP video) */
    run_ipv6_loopback_session_scenario();

    /* Scenario 5: Tailscale-only enforcement rejects non-Tailscale candidates & packets */
    run_tailscale_only_rejection_scenario();

    printf("test_session: PASS\n");
    return 0;
}
