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
 * switch_rtp_pump.c -- unit test for the RTP socket I/O pump
 */

#include <switch.h>
#include <test/switch_test.h>
#include "private/switch_rtp_pump.h"

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <string.h>

static int mk_udp(struct sockaddr_in *addr)
{
	int fd;
	socklen_t alen = sizeof(*addr);

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return -1;
	}

	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.s_addr = htonl(0x7f000001);
	addr->sin_port = 0;

	if (bind(fd, (struct sockaddr *) addr, sizeof(*addr)) < 0 ||
		getsockname(fd, (struct sockaddr *) addr, &alen) < 0) {
		close(fd);
		return -1;
	}

	return fd;
}

FST_MINCORE_BEGIN("./conf")

FST_SUITE_BEGIN(switch_rtp_pump)

FST_SETUP_BEGIN()
{
}
FST_SETUP_END()

FST_TEARDOWN_BEGIN()
{
}
FST_TEARDOWN_END()

FST_TEST_BEGIN(rx_tx)
{
	struct sockaddr_in r_addr, s_addr;
	struct sockaddr_storage dst;
	struct timeval tv = { 2, 0 };
	switch_rtp_pump_entry_t *e = NULL;
	switch_rtp_pump_entry_stats_t stats;
	switch_status_t st;
	char buf[2048];
	size_t len;
	int is_rtcp = -1;
	int rfd, sfd;

	if (!switch_rtp_pump_enabled()) {
		fst_requires(switch_rtp_pump_global_init(NULL, 1, 16) == SWITCH_STATUS_SUCCESS);
	}
	fst_check(switch_rtp_pump_enabled());

	rfd = mk_udp(&r_addr);
	sfd = mk_udp(&s_addr);
	fst_requires(rfd >= 0 && sfd >= 0);
	setsockopt(sfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	fst_requires(switch_rtp_pump_attach(&e, rfd, -1, rfd, -1) == SWITCH_STATUS_SUCCESS);
	fst_requires(e != NULL);

	memset(&dst, 0, sizeof(dst));
	memcpy(&dst, &s_addr, sizeof(s_addr));

	/* TX offload: enqueue, the lane sends from the output fd */
	fst_check(switch_rtp_pump_tx_push(e, "TX1", 3, &dst, 0) == SWITCH_STATUS_SUCCESS);
	fst_check(recv(sfd, buf, sizeof(buf), 0) == 3 && memcmp(buf, "TX1", 3) == 0);

	/* RX: datagram lands in the ring, peek/hold/pop */
	fst_check(sendto(sfd, "RX1", 3, 0, (struct sockaddr *) &r_addr, sizeof(r_addr)) == 3);
	switch_micro_sleep(100000);
	fst_check(switch_rtp_pump_peek(e, &is_rtcp) == SWITCH_STATUS_SUCCESS);
	fst_check(is_rtcp == 0);
	fst_check(switch_rtp_pump_hold(e) == 1);
	len = sizeof(buf);
	st = switch_rtp_pump_pop(e, buf, &len, NULL, &is_rtcp, 0);
	fst_check(st == SWITCH_STATUS_SUCCESS && len == 3 && memcmp(buf, "RX1", 3) == 0);
	switch_rtp_pump_release(e);

	/* Oversized datagrams are dropped and counted, never truncated */
	{
		char big[4096];

		memset(big, 'B', sizeof(big));
		fst_check(sendto(sfd, big, sizeof(big), 0, (struct sockaddr *) &r_addr, sizeof(r_addr)) == (ssize_t) sizeof(big));
		switch_micro_sleep(150000);
		len = sizeof(buf);
		fst_check(switch_rtp_pump_pop(e, buf, &len, NULL, &is_rtcp, 0) == SWITCH_STATUS_TIMEOUT);
		switch_rtp_pump_get_stats(e, &stats);
		fst_check(stats.drops >= 1);
	}

	switch_rtp_pump_detach(&e);
	fst_check(e == NULL);

	close(sfd);
	close(rfd);
}
FST_TEST_END()

FST_SUITE_END()

FST_MINCORE_END()
