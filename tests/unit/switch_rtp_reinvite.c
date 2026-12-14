/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2025, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * switch_rtp_reinvite.c -- regression test for output socket replacement while
 * the RTP socket I/O pump is attached (re-INVITE / remote address family change)
 */

#include <switch.h>
#include <test/switch_test.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <string.h>

static switch_port_t pick_udp_port(void)
{
	int fd;
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	switch_port_t port = 0;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return 0;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(0x7f000001);
	addr.sin_port = 0;

	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0 &&
		getsockname(fd, (struct sockaddr *) &addr, &alen) == 0) {
		port = ntohs(addr.sin_port);
	}

	close(fd);
	return port;
}

static void trigger_read(switch_rtp_t *rtp)
{
	char buf[512];
	uint32_t len = sizeof(buf);
	switch_payload_t pt = 0;
	switch_frame_flag_t frame_flags = 0;

	(void) switch_rtp_read(rtp, buf, &len, &pt, &frame_flags, 0);
}

FST_CORE_BEGIN("./conf")

FST_SUITE_BEGIN(switch_rtp_reinvite)

FST_SETUP_BEGIN()
{
}
FST_SETUP_END()

FST_TEARDOWN_BEGIN()
{
}
FST_TEARDOWN_END()

FST_TEST_BEGIN(pump_detaches_on_remote_family_change)
{
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_port_t local_port = pick_udp_port();
	switch_port_t peer_port = pick_udp_port();

	fst_requires(local_port != 0 && peer_port != 0);

	switch_core_new_memory_pool(&pool);
	rtp = switch_rtp_new("127.0.0.1", local_port, "::1", 40000, 0, 8000, 20 * 1000, flags, "soft", &err, pool, 0, 0);
	fst_requires(rtp != NULL);
	fst_requires(switch_rtp_ready(rtp));

	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_NOBLOCK);

	/* First read joins the pump with the IPv6 output socket fd cached. */
	trigger_read(rtp);
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	/* Changing to an IPv4 peer (same family as the local socket) aliases
	 * sock_output to sock_input and closes the old IPv6 output descriptor. */
	fst_xcheck(switch_rtp_set_remote_address(rtp, "127.0.0.1", peer_port, 0, SWITCH_FALSE, &err) == SWITCH_STATUS_SUCCESS,
			   "set_remote_address family change");
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0);

	/* The next read lazily re-attaches with the new output fd. */
	trigger_read(rtp);
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	switch_rtp_destroy(&rtp);
	switch_core_destroy_memory_pool(&pool);
}
FST_TEST_END()

FST_TEST_BEGIN(pump_detaches_on_output_socket_creation)
{
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_port_t local_port = pick_udp_port();
	switch_port_t peer_port = pick_udp_port();

	fst_requires(local_port != 0 && peer_port != 0);

	switch_core_new_memory_pool(&pool);
	rtp = switch_rtp_new("127.0.0.1", local_port, "127.0.0.1", peer_port, 0, 8000, 20 * 1000,
						 flags, "soft", &err, pool, 0, 0);
	fst_requires(rtp != NULL && switch_rtp_ready(rtp));
	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_NOBLOCK);

	trigger_read(rtp);
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	/* IPv4 local -> IPv6 remote creates a new output socket (cached fd changes). */
	fst_xcheck(switch_rtp_set_remote_address(rtp, "::1", 40000, 0, SWITCH_FALSE, &err) == SWITCH_STATUS_SUCCESS,
			   "set_remote_address family change to IPv6");
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) == 0);

	trigger_read(rtp);
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	switch_rtp_destroy(&rtp);
	switch_core_destroy_memory_pool(&pool);
}
FST_TEST_END()

FST_TEST_BEGIN(pump_keeps_attachment_on_same_family_update)
{
	switch_memory_pool_t *pool = NULL;
	switch_rtp_t *rtp = NULL;
	const char *err = NULL;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	switch_port_t local_port = pick_udp_port();
	switch_port_t peer_port = pick_udp_port();
	switch_port_t new_peer_port = pick_udp_port();

	fst_requires(local_port != 0 && peer_port != 0 && new_peer_port != 0);

	switch_core_new_memory_pool(&pool);
	rtp = switch_rtp_new("127.0.0.1", local_port, "127.0.0.1", peer_port, 0, 8000, 20 * 1000,
						 flags, "soft", &err, pool, 0, 0);
	fst_requires(rtp != NULL && switch_rtp_ready(rtp));
	switch_rtp_set_flag(rtp, SWITCH_RTP_FLAG_NOBLOCK);

	trigger_read(rtp);
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	/* Same-family re-INVITE/ICE update reuses sock_input as output; the cached
	 * fd stays valid and the pump stays attached. */
	fst_xcheck(switch_rtp_set_remote_address(rtp, "127.0.0.1", new_peer_port, 0, SWITCH_FALSE, &err) ==
			   SWITCH_STATUS_SUCCESS, "set_remote_address same-family update");
	fst_requires(switch_rtp_test_flag(rtp, SWITCH_RTP_FLAG_PUMP) != 0);

	switch_rtp_destroy(&rtp);
	switch_core_destroy_memory_pool(&pool);
}
FST_TEST_END()

FST_SUITE_END()

FST_CORE_END()
