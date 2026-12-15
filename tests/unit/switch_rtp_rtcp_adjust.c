/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * switch_rtp_rtcp_adjust.c -- regression tests for RTCP output socket replacement
 * while the RTP socket I/O pump is attached (RTCP auto-adjust)
 */

#include <switch.h>
#include <test/switch_test.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <poll.h>
#include <openssl/ssl.h>
#include <openssl/bio.h>

static int udp_bind_v4(struct sockaddr_in *addr)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	socklen_t alen = sizeof(*addr);

	if (fd < 0) {
		return -1;
	}

	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.s_addr = htonl(0x7f000001);
	addr->sin_port = 0;

	if (bind(fd, (struct sockaddr *) addr, sizeof(*addr)) != 0 ||
		getsockname(fd, (struct sockaddr *) addr, &alen) != 0) {
		close(fd);
		return -1;
	}

	return fd;
}

static int g_recv_rtcp_events;
static char g_recv_rtcp_ssrc[32];
static char g_recv_rtcp_last_ts[32];
static char g_recv_rtcp_rate[32];

static void recv_rtcp_event_handler(switch_event_t *event)
{
	const char *name = switch_event_get_header(event, "Event-Name");
	const char *v;
	if (!name || strcmp(name, "RECV_RTCP_MESSAGE")) return;
	if ((v = switch_event_get_header(event, "SSRC"))) {
		snprintf(g_recv_rtcp_ssrc, sizeof(g_recv_rtcp_ssrc), "%s", v);
	}
	if ((v = switch_event_get_header(event, "Last-RTP-Timestamp"))) {
		snprintf(g_recv_rtcp_last_ts, sizeof(g_recv_rtcp_last_ts), "%s", v);
	}
	if ((v = switch_event_get_header(event, "RTP-Rate"))) {
		snprintf(g_recv_rtcp_rate, sizeof(g_recv_rtcp_rate), "%s", v);
	}
	__atomic_add_fetch(&g_recv_rtcp_events, 1, __ATOMIC_RELEASE);
}

/* Find a free UDP port pair (p, p+1) for the RTP and RTCP input sockets. */
static switch_port_t pick_rtp_port_pair(void)
{
	int i;

	for (i = 0; i < 200; i++) {
		struct sockaddr_in a;
		int fd1 = udp_bind_v4(&a);
		switch_port_t port;

		if (fd1 < 0) {
			return 0;
		}

		port = ntohs(a.sin_port);
		if (port != 0 && port < 65535) {
			int fd2 = socket(AF_INET, SOCK_DGRAM, 0);
			struct sockaddr_in b;
			int ok = 0;

			if (fd2 >= 0) {
				memset(&b, 0, sizeof(b));
				b.sin_family = AF_INET;
				b.sin_addr.s_addr = htonl(0x7f000001);
				b.sin_port = htons(port + 1);
				ok = (bind(fd2, (struct sockaddr *) &b, sizeof(b)) == 0);
				close(fd2);
			}

			close(fd1);
			if (ok) {
				return port;
			}
		} else {
			close(fd1);
		}
	}

	return 0;
}

static int count_open_fds(void)
{
	struct rlimit rl;
	int limit = 4096;
	int fd, count = 0;

	if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY) {
		if (rl.rlim_cur > 0 && rl.rlim_cur < (rlim_t) limit) {
			limit = (int) rl.rlim_cur;
		}
	}

	for (fd = 0; fd < limit; fd++) {
		if (fcntl(fd, F_GETFD) != -1) {
			count++;
		}
	}

	return count;
}

static void enable_rtcp_autoadj(switch_rtp_t *rtp)
{
	/* Initializes the RTCP auto-adjust threshold through the normal API, then
	 * leaves only RTCP auto-adjust enabled for this test. */
	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_AUTOADJ);
	switch_rtp_clear_flag(rtp, SWITCH_RTP_FLAG_AUTOADJ);
}

static void trigger_read(switch_rtp_t *rtp)
{
	char buf[512];
	uint32_t len = sizeof(buf);
	switch_payload_t pt = 0;
	switch_frame_flag_t frame_flags = 0;

	(void) switch_rtp_read(rtp, buf, &len, &pt, &frame_flags, 0);
}


typedef struct {
	SSL_CTX *ctx;
	SSL *ssl;
	int fd;
} rtcp_dtls_peer_t;

static void rtcp_dtls_peer_destroy(rtcp_dtls_peer_t *peer)
{
	if (peer->ssl) {
		SSL_free(peer->ssl);
		peer->ssl = NULL;
	}
	if (peer->ctx) {
		SSL_CTX_free(peer->ctx);
		peer->ctx = NULL;
	}
	if (peer->fd >= 0) {
		close(peer->fd);
		peer->fd = -1;
	}
}

static int rtcp_dtls_peer_create(rtcp_dtls_peer_t *peer, switch_port_t local_rtcp_port, switch_port_t *peer_port)
{
	struct sockaddr_in local_addr, server_addr;
	socklen_t alen = sizeof(local_addr);
	BIO *bio = NULL;
	int flags;

	memset(peer, 0, sizeof(*peer));
	peer->fd = -1;

	peer->fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (peer->fd < 0) {
		return -1;
	}

	memset(&local_addr, 0, sizeof(local_addr));
	local_addr.sin_family = AF_INET;
	local_addr.sin_addr.s_addr = htonl(0x7f000001);
	local_addr.sin_port = 0;
	if (bind(peer->fd, (struct sockaddr *) &local_addr, sizeof(local_addr)) != 0 ||
		getsockname(peer->fd, (struct sockaddr *) &local_addr, &alen) != 0) {
		rtcp_dtls_peer_destroy(peer);
		return -1;
	}
	if (peer_port) {
		*peer_port = ntohs(local_addr.sin_port);
	}

	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = htonl(0x7f000001);
	server_addr.sin_port = htons(local_rtcp_port);
	if (connect(peer->fd, (struct sockaddr *) &server_addr, sizeof(server_addr)) != 0) {
		rtcp_dtls_peer_destroy(peer);
		return -1;
	}

	flags = fcntl(peer->fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(peer->fd, F_SETFL, flags | O_NONBLOCK);
	}

	if (!(peer->ctx = SSL_CTX_new(DTLS_client_method()))) {
		rtcp_dtls_peer_destroy(peer);
		return -1;
	}
	SSL_CTX_set_verify(peer->ctx, SSL_VERIFY_NONE, NULL);
	SSL_CTX_set_cipher_list(peer->ctx, "ALL:!ADH:!LOW:!EXP:!MD5:@STRENGTH");
	SSL_CTX_set_tlsext_use_srtp(peer->ctx, "SRTP_AES128_CM_SHA1_80");

	if (!(peer->ssl = SSL_new(peer->ctx)) || !(bio = BIO_new_dgram(peer->fd, BIO_NOCLOSE))) {
		if (bio) {
			BIO_free(bio);
		}
		rtcp_dtls_peer_destroy(peer);
		return -1;
	}
	BIO_ctrl(bio, BIO_CTRL_DGRAM_SET_CONNECTED, 0, &server_addr);
	SSL_set_bio(peer->ssl, bio, bio);
	SSL_set_connect_state(peer->ssl);

	return 0;
}

static int peer_fd_readable(int fd)
{
	struct pollfd pfd;

	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	return poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN);
}

FST_CORE_BEGIN("./conf")

FST_SUITE_BEGIN(switch_rtp_rtcp_adjust)

FST_SETUP_BEGIN()
{
}
FST_SETUP_END()

FST_TEARDOWN_BEGIN()
{
}
FST_TEARDOWN_END()

FST_TEST_BEGIN(rtcp_adjust_detaches_and_closes_old_output)
{
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_port_t local_port = pick_rtp_port_pair();
	struct sockaddr_in peer_addr;
	int peer_fd = -1;
	int fds_before, fds_after;
	int i, detached = 0;

	fst_requires(local_port != 0);
	peer_fd = udp_bind_v4(&peer_addr);
	if (peer_fd < 0) {
		fst_fail("bind IPv4 peer socket");
		goto done1;
	}

	switch_core_new_memory_pool(&pool);
	/* Local IPv4 + remote IPv6: initial RTCP output is a separate IPv6 socket. */
	rtp = switch_rtp_new("127.0.0.1", local_port, "::1", 40000, 0, 8000, 20 * 1000, flags, "soft", &err, pool, 0, 0);
	if (!rtp || !switch_rtp_ready(rtp)) {
		fst_fail("create RTP session");
		goto done1;
	}
	if (switch_rtp_activate_rtcp(rtp, 5, 40001, 0) != SWITCH_STATUS_SUCCESS) {
		fst_fail("activate RTCP");
		goto done1;
	}
	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_NOBLOCK);
	enable_rtcp_autoadj(rtp);

	trigger_read(rtp);
	if (switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0) {
		fst_fail("pump attached before RTCP auto-adjust");
		goto done1;
	}

	fds_before = count_open_fds();

	{
		struct sockaddr_in dst;
		unsigned char rr[8] = { 0x80, 201, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01 };

		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_addr.s_addr = htonl(0x7f000001);
		dst.sin_port = htons((uint16_t) (local_port + 1));
		fst_xcheck(sendto(peer_fd, rr, sizeof(rr), 0, (struct sockaddr *) &dst, sizeof(dst)) == (ssize_t) sizeof(rr),
				   "send RTCP RR from IPv4 peer");
	}

	/* The first RTCP packet from the IPv4 peer triggers auto-adjust back to the
	 * local family: the pump must detach (F3) and the old IPv6 output close (F1). */
	for (i = 0; i < 100; i++) {
		trigger_read(rtp);
		if (switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0) {
			detached = 1;
			break;
		}
		usleep(2000);
	}
	fst_xcheck(detached, "RTCP auto-adjust detached pump");
	fds_after = count_open_fds();
	fst_xcheck(fds_after == fds_before - 1, "old separate RTCP output socket was closed");

	/* Next read lazily re-attaches with the aliased output fd. */
	trigger_read(rtp);
	if (switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0) {
		fst_fail("pump re-attached after RTCP auto-adjust");
		goto done1;
	}

 done1:
	if (peer_fd >= 0) {
		close(peer_fd);
	}
	if (rtp) {
		switch_rtp_destroy(&rtp);
	}
	if (pool) {
		switch_core_destroy_memory_pool(&pool);
	}
}
FST_TEST_END()

FST_TEST_BEGIN(rtcp_adjust_updates_rtcp_dtls_output)
{
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_port_t local_port = pick_rtp_port_pair();
	switch_port_t peer_port = 0;
	dtls_fingerprint_t fp = { 0 };
	rtcp_dtls_peer_t peer;
	int i, detached = 0, got_dtls = 0;
	unsigned char rr[8] = { 0x80, 201, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01 };

	memset(&peer, 0, sizeof(peer));
	peer.fd = -1;
	fst_requires(local_port != 0);

	switch_core_gen_certs(DTLS_SRTP_FNAME);
	fp.type = "sha-256";
	fst_requires(switch_core_cert_gen_fingerprint(DTLS_SRTP_FNAME, &fp));

	/* Local IPv4 + remote IPv6: initial RTCP output is a separate IPv6 socket. */
	switch_core_new_memory_pool(&pool);
	rtp = switch_rtp_new("127.0.0.1", local_port, "::1", 40000, 0, 8000, 20 * 1000, flags, "soft", &err, pool, 0, 0);
	if (!rtp || !switch_rtp_ready(rtp)) {
		fst_fail("create RTP session");
		goto done2;
	}
	if (switch_rtp_activate_rtcp(rtp, 5, 40001, 0) != SWITCH_STATUS_SUCCESS) {
		fst_fail("activate RTCP");
		goto done2;
	}
	if (switch_rtp_add_dtls(rtp, &fp, &fp, DTLS_TYPE_SERVER | DTLS_TYPE_RTCP, 0) != SWITCH_STATUS_SUCCESS) {
		fst_fail("add RTCP DTLS");
		goto done2;
	}

	if (rtcp_dtls_peer_create(&peer, (switch_port_t) (local_port + 1), &peer_port) != 0) {
		fst_fail("create RTCP DTLS peer");
		goto done2;
	}

	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_NOBLOCK);
	enable_rtcp_autoadj(rtp);

	trigger_read(rtp);
	if (switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0) {
		fst_fail("pump attached before RTCP auto-adjust");
		goto done2;
	}

	/* A plain RTCP RR from the IPv4 peer triggers auto-adjust to 127.0.0.1:peer_port. */
	fst_xcheck(send(peer.fd, rr, sizeof(rr), 0) == (ssize_t) sizeof(rr), "send RTCP RR from peer");
	for (i = 0; i < 100; i++) {
		trigger_read(rtp);
		if (switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0) {
			detached = 1;
			break;
		}
		usleep(2000);
	}
	fst_xcheck(detached, "RTCP auto-adjust detached pump");

	/* Now send a DTLS ClientHello from the new peer address.  The server flight
	 * must use the refreshed rtcp_dtls socket/remote address (F2). */
	(void) SSL_do_handshake(peer.ssl);
	for (i = 0; i < 200; i++) {
		trigger_read(rtp);
		if (peer_fd_readable(peer.fd)) {
			got_dtls = 1;
			break;
		}
		usleep(2000);
	}
	fst_xcheck(got_dtls, "RTCP DTLS response arrived at adjusted IPv4 peer");

 done2:
	rtcp_dtls_peer_destroy(&peer);
	if (rtp) {
		switch_rtp_destroy(&rtp);
	}
	if (pool) {
		switch_core_destroy_memory_pool(&pool);
	}
}
FST_TEST_END()

FST_TEST_BEGIN(media_plane_rtcp_session_sync_input)
{
	switch_core_session_t *session = NULL;
	switch_call_cause_t cause;
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_rtp_media_plane_info_t info;
	switch_rtp_media_plane_snapshot_t snap;
	switch_rtp_stats_t *st;
	switch_rtcp_frame_t frame;
	unsigned char sr[28], padsr[32], comp[36], bad[28], rr8[8], pad[28], big[2049];
	switch_event_node_t *event_node = NULL;
	switch_port_t local_port = pick_rtp_port_pair();
	switch_port_t peer_port = 0;
	int i;

	fst_requires(local_port != 0);
	for (i = 0; i < 50; i++) {
		peer_port = pick_rtp_port_pair();
		if (peer_port != 0 && peer_port != local_port) break;
	}
	fst_requires(peer_port != 0 && peer_port != local_port);

	fst_xcheck(switch_ivr_originate(NULL, &session, &cause, "null/+15553334444", 2, NULL, NULL, NULL, NULL, NULL, SOF_NONE, NULL, NULL) == SWITCH_STATUS_SUCCESS && session != NULL,
			   "originate null session");
	if (!session) goto done;
	switch_core_new_memory_pool(&pool);
	switch_core_memory_pool_set_data(pool, "__session", session);
	rtp = switch_rtp_new("127.0.0.1", local_port, "127.0.0.1", peer_port, 0, 8000, 20 * 1000,
						 flags, "soft", &err, pool, 0, 0);
	fst_xcheck(rtp != NULL && switch_rtp_ready(rtp), "create RTP session");
	if (!rtp) goto done;
	fst_xcheck(switch_rtp_activate_rtcp(rtp, 100, (switch_port_t) (peer_port + 1), 0) == SWITCH_STATUS_SUCCESS,
			   "activate RTCP");

	memset(&snap, 0, sizeof(snap));
	snap.valid = 1;
	snap.last_activity_valid = 1;
	snap.last_activity_ns = 1;
	snap.last_in_seq_valid = 1;
	snap.last_in_seq = 9;
	snap.last_in_ts = 800;
	snap.last_sent_ts = 900;
	snap.inbound_packets = 10;
	snap.inbound_bytes = 10 * 172;
	snap.outbound_packets = 5;
	snap.outbound_bytes = 5 * 172;
	snap.rtcp_enabled = 1;
	snap.rtcp.ssrc = 0x11223344u;
	snap.rtcp.peer_ssrc = 0x55667788u;
	snap.rtcp.packet_count = 77;
	snap.rtcp.octet_count = 12345;
	snap.rtcp.last_rpt_ts = 333;
	snap.rtcp.last_rpt_ext_seq = 7;
	snap.rtcp.last_rpt_cycle = 1;
	snap.rtcp.period_pkt_count = 4;
	snap.rtcp.pkt_count = 10;
	snap.rtcp.sent_pkt_count = 5;
	snap.rtcp.rtcp_rtp_count = 2;
	snap.rtcp.high_ext_seq_recv = 9;
	snap.rtcp.cycle = 1;
	snap.rtcp.bad_seq = 65537;
	snap.rtcp.base_seq = 0;
	snap.rtcp.cum_lost = 3;
	snap.rtcp.last_recv_lsr_local = 0x1111;
	snap.rtcp.last_recv_lsr_peer = 0x2222;
	snap.rtcp.init = 1;
	snap.rtcp.last_pkt_tsdiff = 7;
	snap.rtcp.inter_jitter = 12.5;
	snap.rtcp_sent_packets = 1;
	snap.rtcp_interval = 100;
	snap.rtcp_last_sent_us = 12345678;
	snap.rtcp_tx_drops = 3;
	snap.rtp_since_last_report = 5;

	switch_rtp_media_plane_sync_stats(rtp, &snap);
	switch_rtp_media_plane_sync_stats(rtp, &snap); /* duplicate sync must not double-count */
	st = switch_rtp_get_stats(rtp, pool);
	fst_requires(st != NULL);
	fst_check(st->inbound.packet_count == 10 && st->inbound.raw_bytes == 10 * 172);
	fst_check(st->inbound.media_packet_count == 10 && st->inbound.media_bytes == 10 * 172);
	fst_check(st->outbound.packet_count == 5 && st->outbound.raw_bytes == 5 * 172);
	fst_check(st->rtcp.ssrc == 0x11223344u && st->rtcp.peer_ssrc == 0x55667788u);
	fst_check(st->rtcp.packet_count == 77 && st->rtcp.octet_count == 12345);
	fst_check(st->rtcp.pkt_count == 10 && st->rtcp.period_pkt_count == 4 && st->rtcp.sent_pkt_count == 5);
	fst_check(st->rtcp.high_ext_seq_recv == 9 && st->rtcp.cum_lost == 3);
	fst_check(st->rtcp.rtcp_rtp_count == 2 && st->rtcp.inter_jitter == 12.5);
	memset(&info, 0, sizeof(info));
	fst_xcheck(switch_rtp_media_plane_export(rtp, &info) == SWITCH_STATUS_SUCCESS, "export synced RTCP state");
	fst_check(info.rtcp_enabled == 1 && info.rtcp_interval == 100);
	fst_check(info.rtcp_sent_packets == 1 && info.rtcp_last_sent_us == 12345678);
	fst_check(info.rtcp.cum_lost == 3 && info.rtcp.inter_jitter == 12.5);

	snap.inbound_packets = 12;
	snap.inbound_bytes = 12 * 172;
	snap.last_in_seq = 11;
	snap.last_in_ts = 960;
	snap.outbound_packets = 7;
	snap.outbound_bytes = 7 * 172;
	snap.rtcp.pkt_count = 12;
	snap.rtcp.high_ext_seq_recv = 11;
	snap.rtcp.cum_lost = 5;
	snap.rtcp.sent_pkt_count = 2;
	snap.rtcp_sent_packets = 2;
	snap.rtcp_last_sent_us = 22345678;
	snap.rtcp_tx_drops = 4;
	snap.rtp_since_last_report = 2;
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	st = switch_rtp_get_stats(rtp, pool);
	fst_check(st->inbound.packet_count == 12 && st->inbound.raw_bytes == 12 * 172);
	fst_check(st->outbound.packet_count == 7 && st->outbound.raw_bytes == 7 * 172);
	fst_check(st->rtcp.pkt_count == 12 && st->rtcp.high_ext_seq_recv == 11);
	fst_check(st->rtcp.sent_pkt_count == 2 && st->rtcp.cum_lost == 5);
	memset(&info, 0, sizeof(info));
	fst_xcheck(switch_rtp_media_plane_export(rtp, &info) == SWITCH_STATUS_SUCCESS, "export updated RTCP state");
	fst_check(info.rtcp_sent_packets == 2 && info.rtcp_last_sent_us == 22345678);

	__atomic_store_n(&g_recv_rtcp_events, 0, __ATOMIC_RELAXED);
	g_recv_rtcp_ssrc[0] = g_recv_rtcp_last_ts[0] = g_recv_rtcp_rate[0] = '\0';
	fst_xcheck(switch_event_bind_removable("mp-rtcp-test", SWITCH_EVENT_RECV_RTCP_MESSAGE, SWITCH_EVENT_SUBCLASS_ANY,
										  recv_rtcp_event_handler, NULL, &event_node) == SWITCH_STATUS_SUCCESS,
			   "bind RECV_RTCP_MESSAGE handler");
	memset(sr, 0, sizeof(sr));
	sr[0] = 0x80; sr[1] = 200; sr[2] = 0; sr[3] = 6;
	sr[4] = 0x11; sr[5] = 0x22; sr[6] = 0x33; sr[7] = 0x44;
	sr[8] = 0xe0; sr[9] = 0; sr[10] = 0; sr[11] = 1;
	sr[12] = 0x80; sr[13] = 0; sr[14] = 0; sr[15] = 0;
	sr[16] = 0x12; sr[17] = 0x34; sr[18] = 0x56; sr[19] = 0x78;
	sr[20] = 0; sr[21] = 0; sr[22] = 0; sr[23] = 100;
	sr[24] = 0; sr[25] = 0; sr[26] = 0x10; sr[27] = 0;
	fst_xcheck(switch_rtp_media_plane_rtcp_input(rtp, sr, sizeof(sr)) == SWITCH_STATUS_SUCCESS,
			   "parse SR datagram");
	memset(&frame, 0, sizeof(frame));
	fst_xcheck(switch_rtcp_zerocopy_read_frame(rtp, &frame) == SWITCH_STATUS_SUCCESS,
			   "fresh RTCP frame available");
	fst_check(frame.packet_type == 200 && frame.ssrc == 0x11223344u);
	fst_check(frame.ntp_msw == 0xe0000001u && frame.ntp_lsw == 0x80000000u);
	fst_check(frame.timestamp == 0x12345678u && frame.packet_count == 100 && frame.octect_count == 4096);
	fst_check(switch_rtcp_zerocopy_read_frame(rtp, &frame) == SWITCH_STATUS_TIMEOUT);
	st = switch_rtp_get_stats(rtp, pool);
	fst_check(st->rtcp.peer_ssrc == 0x11223344u && st->rtcp.packet_count == 100 && st->rtcp.octet_count == 4096);
	switch_core_media_fire_rtcp_event(session, &frame, 960, 8000);
	for (i = 0; i < 500 && !__atomic_load_n(&g_recv_rtcp_events, __ATOMIC_ACQUIRE); i++) {
		usleep(1000);
	}
	fst_check(__atomic_load_n(&g_recv_rtcp_events, __ATOMIC_ACQUIRE) == 1);
	fst_check(!strcmp(g_recv_rtcp_ssrc, "11223344"));
	fst_check(!strcmp(g_recv_rtcp_last_ts, "960"));
	fst_check(!strcmp(g_recv_rtcp_rate, "8000"));
	{
		switch_rtcp_frame_t badframe;
		memset(&badframe, 0, sizeof(badframe));
		badframe.report_count = MAX_REPORT_BLOCKS + 4;
		__atomic_store_n(&g_recv_rtcp_events, 0, __ATOMIC_RELAXED);
		switch_core_media_fire_rtcp_event(session, &badframe, 0, 8000);
		for (i = 0; i < 500 && !__atomic_load_n(&g_recv_rtcp_events, __ATOMIC_ACQUIRE); i++) {
			usleep(1000);
		}
		fst_check(__atomic_load_n(&g_recv_rtcp_events, __ATOMIC_ACQUIRE) == 1);
	}

	memcpy(padsr, sr, sizeof(sr));
	memset(padsr + sizeof(sr), 0, sizeof(padsr) - sizeof(sr));
	padsr[0] = 0xa0; /* P set */
	padsr[2] = 0; padsr[3] = 7; /* 32 bytes total */
	padsr[31] = 4; /* valid padding count */
	fst_xcheck(switch_rtp_media_plane_rtcp_input(rtp, padsr, sizeof(padsr)) == SWITCH_STATUS_SUCCESS,
			   "parse padded SR");
	memset(&frame, 0, sizeof(frame));
	fst_check(switch_rtcp_zerocopy_read_frame(rtp, &frame) == SWITCH_STATUS_SUCCESS && frame.ssrc == 0x11223344u);
	padsr[31] = (unsigned char) sizeof(padsr); /* padding may not cover the header */
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, padsr, sizeof(padsr)) != SWITCH_STATUS_SUCCESS);
	padsr[31] = 4;
	padsr[28] = 1; /* non-zero padding octet */
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, padsr, sizeof(padsr)) != SWITCH_STATUS_SUCCESS);
	padsr[28] = 0;
	memset(bad, 0, sizeof(bad));
	bad[0] = 0x40; bad[1] = 200;
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, bad, sizeof(bad)) != SWITCH_STATUS_SUCCESS);
	memset(rr8, 0, sizeof(rr8));
	rr8[0] = 0x80; rr8[1] = 201; rr8[3] = 1;
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, rr8, sizeof(rr8)) != SWITCH_STATUS_SUCCESS);
	memcpy(pad, sr, sizeof(pad));
	pad[0] = 0xa0;
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, pad, sizeof(pad)) != SWITCH_STATUS_SUCCESS);
	memset(big, 0, sizeof(big));
	big[0] = 0x80; big[1] = 200;
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, big, sizeof(big)) != SWITCH_STATUS_SUCCESS);
	/* Compound SR+RR: RR updates peer SSRC while preserving SR fields. */
	memset(comp, 0, sizeof(comp));
	memcpy(comp, sr, sizeof(sr));
	comp[28] = 0x80; comp[29] = 201; comp[31] = 1;
	comp[32] = 0x55; comp[33] = 0x66; comp[34] = 0x77; comp[35] = 0x88;
	fst_xcheck(switch_rtp_media_plane_rtcp_input(rtp, comp, sizeof(comp)) == SWITCH_STATUS_SUCCESS,
			   "parse compound SR+RR");
	memset(&frame, 0, sizeof(frame));
	fst_check(switch_rtcp_zerocopy_read_frame(rtp, &frame) == SWITCH_STATUS_SUCCESS);
	fst_check(frame.packet_type == 200 && frame.ssrc == 0x11223344u);
	fst_check(frame.ntp_msw == 0xe0000001u && frame.packet_count == 100);
	st = switch_rtp_get_stats(rtp, pool);
	fst_check(st->rtcp.peer_ssrc == 0x55667788u);
	/* A failed parse must discard any stale fresh-frame flag. */
	fst_xcheck(switch_rtp_media_plane_rtcp_input(rtp, sr, sizeof(sr)) == SWITCH_STATUS_SUCCESS,
			   "parse SR to arm fresh frame");
	fst_check(switch_rtp_media_plane_rtcp_input(rtp, bad, sizeof(bad)) != SWITCH_STATUS_SUCCESS);
	fst_check(switch_rtcp_zerocopy_read_frame(rtp, &frame) == SWITCH_STATUS_TIMEOUT);

	/* LANE_OWNED resets the sync delta counters for a new fast phase. */
	switch_rtp_media_plane_set_state(rtp, SWITCH_RTP_MEDIA_PLANE_LANE_OWNED);
	snap.rtcp_enabled = 0;
	snap.inbound_packets = 3;
	snap.inbound_bytes = 3 * 172;
	snap.outbound_packets = 1;
	snap.outbound_bytes = 172;
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	st = switch_rtp_get_stats(rtp, pool);
	fst_check(st->inbound.packet_count == 15 && st->inbound.raw_bytes == 15 * 172);
	fst_check(st->outbound.packet_count == 8 && st->outbound.raw_bytes == 8 * 172);

	/* Import restores the lane snapshot and RTCP state at handoff. */
	snap.rtcp_enabled = 1;
	snap.inbound_packets = 4;
	snap.inbound_bytes = 4 * 172;
	snap.outbound_packets = 2;
	snap.outbound_bytes = 2 * 172;
	snap.last_in_seq_valid = 1;
	snap.last_in_seq = 20;
	snap.last_in_ts = 2000;
	snap.last_sent_ts = 3000;
	snap.ssrc = 0x22222222u;
	snap.next_seq = 30;
	snap.rtcp.pkt_count = 4;
	snap.rtcp.high_ext_seq_recv = 20;
	snap.rtcp.base_seq = 15;
	snap.rtcp.cum_lost = 2;
	snap.rtcp.sent_pkt_count = 1;
	snap.rtcp_sent_packets = 2;
	snap.rtcp_last_sent_us = 999;
	snap.rtcp_tx_drops = 1;
	snap.last_activity_valid = 1;
	snap.last_activity_ns = 1;
	switch_rtp_media_plane_import(rtp, &snap);
	st = switch_rtp_get_stats(rtp, pool);
	fst_check(st->inbound.packet_count == 16 && st->inbound.raw_bytes == 16 * 172);
	fst_check(st->outbound.packet_count == 9 && st->outbound.raw_bytes == 9 * 172);
	fst_check(st->rtcp.pkt_count == 4 && st->rtcp.high_ext_seq_recv == 20 && st->rtcp.cum_lost == 2);
	switch_rtp_media_plane_set_state(rtp, SWITCH_RTP_MEDIA_PLANE_SESSION_OWNED);
	memset(&info, 0, sizeof(info));
	fst_xcheck(switch_rtp_media_plane_export(rtp, &info) == SWITCH_STATUS_SUCCESS, "export imported state");
	fst_check(info.ssrc == 0x22222222u && info.seq == 30 && info.last_write_ts == 3000);
	fst_check(info.rtcp_sent_packets == 2 && info.rtcp_last_sent_us == 999);
	fst_check(info.rtcp_tx_drops == 1 && info.rtcp.cum_lost == 2);

 done:
	if (event_node) switch_event_unbind(&event_node);
	if (rtp) switch_rtp_destroy(&rtp);
	if (session) {
		switch_channel_hangup(switch_core_session_get_channel(session), SWITCH_CAUSE_NORMAL_CLEARING);
		switch_core_session_rwunlock(session);
	}
	if (pool) switch_core_destroy_memory_pool(&pool);
}
FST_TEST_END()

FST_SUITE_END()

FST_CORE_END()

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4 noet:
 */
