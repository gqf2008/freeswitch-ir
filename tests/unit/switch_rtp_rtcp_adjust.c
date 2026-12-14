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
