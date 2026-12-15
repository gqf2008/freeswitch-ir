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
 * test_io_uring_tport.c -- standalone Linux smoke test for the UDP tport
 * io_uring shim.  It links directly against libsofia-sip-ua and the shim
 * sources, so it exercises the real io_uring ring without FreeSWITCH core.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <poll.h>
#include <linux/io_uring.h>
#include <time.h>
#include <sys/stat.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "switch.h"

#include <sofia-sip/su.h>
#include <sofia-sip/su_alloc.h>
#include <sofia-sip/su_wait.h>
#include <sofia-sip/msg.h>
#include <sofia-sip/msg_addr.h>
#include <sofia-sip/msg_buffer.h>
#include <sofia-sip/msg_mclass.h>
#include <sofia-sip/sip_header.h>
#include <sofia-sip/tport.h>
#include <sofia-sip/sofia_features.h>

int swu_port_async_submit(su_port_t *port, const struct io_uring_sqe *sqe,
                          void (*done)(void *, int), void *arg, uint64_t *token);
int swu_port_async_cancel(su_port_t *port, uint64_t token);
int switch_sofia_io_uring_stats(char *buf, size_t buflen);
int switch_sofia_io_uring_can_unload(void);

int switch_log_printf(int channel, int level, const char *fmt, ...)
{
	va_list ap;
	(void) channel;
	fprintf(stderr, "[log%d] ", level);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	return 0;
}

static int srv_stack_marker;
static int cli_stack_marker;
static tp_stack_t *g_srv_stack = (tp_stack_t *) &srv_stack_marker;
static tp_stack_t *g_cli_stack = (tp_stack_t *) &cli_stack_marker;

struct rx_capture {
	int count;
	char first[1024];
	char buf[70000];
	size_t len;
	su_sockaddr_t from;
	size_t fromlen;
};

static struct rx_capture g_srv_rx, g_cli_rx;

static void copy_rx(struct rx_capture *cap, tp_stack_t *stack, msg_t *msg)
{
	size_t len = 0;
	const void *data;
	su_home_t home[1] = { SU_HOME_INIT(home) };
	char *text = msg_as_string(home, msg, NULL, 0, &len);
	if (!text) {
		data = msg_buf_committed_data(msg);
		len = msg_buf_committed(msg);
	} else {
		data = text;
	}
	if (cap->count == 0) {
		size_t flen = len < sizeof(cap->first) - 1 ? len : sizeof(cap->first) - 1;
		if (data && flen) memcpy(cap->first, data, flen);
		cap->first[flen] = 0;
	}
	if (len > sizeof(cap->buf) - 1) len = sizeof(cap->buf) - 1;
	if (data && len) memcpy(cap->buf, data, len);
	cap->buf[len] = 0;
	cap->len = len;
	cap->fromlen = msg_addrinfo(msg)->ai_addrlen;
	memset(&cap->from, 0, sizeof(cap->from));
	if (msg_addrinfo(msg)->ai_addr && cap->fromlen <= sizeof(cap->from))
		memcpy(&cap->from, msg_addrinfo(msg)->ai_addr, cap->fromlen);
	su_home_deinit(home);
	cap->count++;
	(void) stack;
}

static void tpac_recv(tp_stack_t *stack, tport_t *tp, msg_t *msg,
					  tp_magic_t *magic, su_time_t received)
{
	(void) tp; (void) magic; (void) received;
	if (stack == g_cli_stack) copy_rx(&g_cli_rx, stack, msg);
	else copy_rx(&g_srv_rx, stack, msg);
	msg_destroy(msg);
}

static void tpac_error(tp_stack_t *stack, tport_t *tp, int errcode, char const *remote)
{
	(void) stack; (void) tp; (void) remote;
	fprintf(stderr, "tpac_error: %d (%s)\n", errcode, strerror(errcode));
}

static msg_t *tpac_alloc(tp_stack_t *stack, int flags, char const data[], usize_t size,
						 tport_t const *tp, tp_client_t *client)
{
	msg_t *msg;
	(void) stack; (void) data; (void) size; (void) tp; (void) client;
	msg = msg_create(sip_default_mclass(), flags);
	if (msg) msg_maxsize(msg, 2 * 1024 * 1024);
	return msg;
}

static tp_stack_class_t tp_class[1] = {{
	sizeof(tp_class),
	tpac_recv,
	tpac_error,
	tpac_alloc,
	NULL
}};

static long stat_long(const char *buf, const char *key)
{
	size_t klen = strlen(key);
	const char *p = buf;
	while ((p = strstr(p, key)) != NULL) {
		int boundary = p == buf || p[-1] == ' ' || p[-1] == '\t' ||
			p[-1] == '\n' || p[-1] == '\r' || p[-1] == ':';
		if (boundary) {
			const char *v = p + klen;
			char *end = NULL;
			long val;
			errno = 0;
			val = strtol(v, &end, 10);
			if (end != v && errno == 0) return val;
		}
		p += klen;
	}
	return -1;
}

static long stats_value(const char *key)
{
	char buf[4096];
	if (switch_sofia_io_uring_stats(buf, sizeof(buf)) <= 0) return -1;
	return stat_long(buf, key);
}

static int check_stat(const char *buf, const char *key, long expect)
{
	long v = stat_long(buf, key);
	if (v != expect) {
		fprintf(stderr, "FAIL stat %s got %ld expected %ld\n", key, v, expect);
		return 0;
	}
	return 1;
}

static int check_stat_min(const char *buf, const char *key, long minimum)
{
	long v = stat_long(buf, key);
	if (v < minimum) {
		fprintf(stderr, "FAIL stat %s got %ld expected >= %ld\n", key, v, minimum);
		return 0;
	}
	return 1;
}

static int check_common_stats(const char *buf, int packet_enabled)
{
	long created = stat_long(buf, "states_created=");
	int ok = 1;
	ok &= check_stat(buf, "enabled=", packet_enabled);
	ok &= check_stat(buf, "installed=", packet_enabled);
	ok &= check_stat(buf, "rx_errors=", 0);
	ok &= check_stat(buf, "tx_errors=", 0);
	ok &= check_stat(buf, "arm_errors=", 0);
	ok &= check_stat(buf, "submit_errors=", 0);
	if (created < 0 || stat_long(buf, "states_destroyed=") != created) {
		fprintf(stderr, "FAIL state accounting created=%ld destroyed=%ld\n",
				created, stat_long(buf, "states_destroyed="));
		ok = 0;
	}
	return ok;
}

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int step_until(su_root_t *root, int *counter, int expect, int limit_ms)
{
	int i;
	for (i = 0; i < limit_ms && *counter < expect; i += 2) {
		su_root_step(root, 2);
	}
	return *counter >= expect;
}

static int make_dest(tp_name_t dst[1], char *portbuf, size_t portbufsz, const su_sockaddr_t *from)
{
	static char ip[64];
	memset(dst, 0, sizeof(*dst));
	dst->tpn_proto = "udp";
	if (from->su_family == AF_INET) {
		if (!inet_ntop(AF_INET, &from->su_sin.sin_addr, ip, sizeof(ip))) return -1;
		snprintf(portbuf, portbufsz, "%u", ntohs(from->su_port));
	} else {
		if (!inet_ntop(AF_INET6, &from->su_sin6.sin6_addr, ip, sizeof(ip))) return -1;
		snprintf(portbuf, portbufsz, "%u", ntohs(from->su_port));
	}
	dst->tpn_host = ip;
	dst->tpn_canon = ip;
	dst->tpn_port = portbuf;
	return 0;
}

static int do_raw_server_test(su_root_t *root, int *cfd_out)
{
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "udp", NULL };
	char sip_msg[1024];
	int cfd, i;
	struct sockaddr_in caddr, dst;
	socklen_t caddrlen = sizeof(caddr);
	ssize_t n;
	char buf[2048];
	char portbuf[16];
	int rc;

	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "udp";
	tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1";
	tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server) { fprintf(stderr, "server tport_tcreate failed\n"); return 1; }
	if (tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		fprintf(stderr, "server tport_tbind failed: %s\n", strerror(errno));
		tport_destroy(server);
		return 1;
	}
	{
		tp_name_t const *rname = tport_name(tport_primaries(server));
		int sport = atoi(rname->tpn_port);
		fprintf(stderr, "server bound %s:%d\n", rname->tpn_host, sport);
		cfd = socket(AF_INET, SOCK_DGRAM, 0);
		if (cfd < 0) return 1;
		memset(&caddr, 0, sizeof(caddr));
		caddr.sin_family = AF_INET;
		caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		if (bind(cfd, (struct sockaddr *) &caddr, sizeof(caddr)) != 0) return 1;
		if (getsockname(cfd, (struct sockaddr *) &caddr, &caddrlen) != 0) return 1;
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		dst.sin_port = htons((uint16_t) sport);
		snprintf(sip_msg, sizeof(sip_msg),
				 "OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
				 "Via: SIP/2.0/UDP 127.0.0.1:%u;branch=z9hG4bK-raw1\r\n"
				 "Max-Forwards: 70\r\n"
				 "From: <sip:raw@127.0.0.1>;tag=1\r\n"
				 "To: <sip:127.0.0.1>\r\n"
				 "Call-ID: raw-call-1\r\n"
				 "CSeq: 1 OPTIONS\r\n"
				 "Contact: <sip:raw@127.0.0.1:%u>\r\n"
				 "X-Pad: %0100d\r\n"
				 "Content-Length: 0\r\n\r\n",
				 ntohs(caddr.sin_port), ntohs(caddr.sin_port), 0);
		/* send two datagrams to verify FIFO order and per-packet accounting */
		g_srv_rx.count = 0;
		n = sendto(cfd, sip_msg, strlen(sip_msg), 0, (struct sockaddr *) &dst, sizeof(dst));
		if (n != (ssize_t) strlen(sip_msg)) return 1;
		if (!step_until(root, &g_srv_rx.count, 1, 1000)) {
			fprintf(stderr, "FAIL raw receive count=%d\n", g_srv_rx.count); return 1;
		}
		if (!strstr(g_srv_rx.buf, "OPTIONS sip:127.0.0.1 SIP/2.0")) {
			fprintf(stderr, "FAIL raw receive body: %s\n", g_srv_rx.buf); return 1;
		}
		if (g_srv_rx.from.su_family != AF_INET ||
			ntohs(g_srv_rx.from.su_port) != ntohs(caddr.sin_port) ||
			ntohl(g_srv_rx.from.su_sin.sin_addr.s_addr) != INADDR_LOOPBACK) {
			fprintf(stderr, "FAIL raw source addr family=%u port=%u expected=%u\n",
					g_srv_rx.from.su_family, ntohs(g_srv_rx.from.su_port),
					ntohs(caddr.sin_port));
			return 1;
		}
		{
			char second[1024];
			snprintf(second, sizeof(second), "%s", sip_msg);
			{
				char *cid = strstr(second, "Call-ID: raw-call-1");
				if (cid) memcpy(cid, "Call-ID: raw-call-2", 19);
			}
			g_srv_rx.count = 0;
			if (sendto(cfd, sip_msg, strlen(sip_msg), 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) strlen(sip_msg)) return 1;
			if (sendto(cfd, second, strlen(second), 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) strlen(second)) return 1;
			if (!step_until(root, &g_srv_rx.count, 2, 1000)) {
				fprintf(stderr, "FAIL FIFO receive count=%d\n", g_srv_rx.count); return 1;
			}
			if (!strstr(g_srv_rx.first, "Call-ID: raw-call-1") ||
				!strstr(g_srv_rx.buf, "Call-ID: raw-call-2")) {
				fprintf(stderr, "FAIL FIFO order\n");
				return 1;
			}
		}
		/* reply from bound server primary to the raw client */
		{
			const char reply_str[] =
				"SIP/2.0 200 OK\r\n"
				"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-raw1\r\n"
				"From: <sip:raw@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>;tag=2\r\n"
				"Call-ID: raw-call-1\r\n"
				"CSeq: 1 OPTIONS\r\n"
				"Content-Length: 0\r\n\r\n";
			msg_t *reply = msg_make(sip_default_mclass(), 0, reply_str, (ssize_t) strlen(reply_str));
			tp_name_t dt[1];
			char dport[16];
			if (!reply) return 1;
			if (make_dest(dt, dport, sizeof(dport), &g_srv_rx.from) < 0) {
				msg_destroy(reply); return 1;
			}
			if (!tport_tsend(server, reply, dt, TAG_END())) {
				fprintf(stderr, "server tport_tsend failed errno=%d\n", errno);
				msg_destroy(reply); return 1;
			}
			msg_destroy(reply);
			n = -1;
			for (i = 0; i < 100 && n < 0; i++) {
				n = recv(cfd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
				if (n < 0) su_root_step(root, 2);
			}
			if (n <= 0) { fprintf(stderr, "FAIL raw reply recv\n"); return 1; }
			buf[n] = 0;
			if (!strstr(buf, "SIP/2.0 200 OK")) {
				fprintf(stderr, "FAIL raw reply: %s\n", buf); return 1;
			}
		}
		/* send a near-maximum valid UDP datagram to exercise the 64K receive buffer */
		{
			char big[70000];
			const char tail[] = "TAILMARKER\r\nContent-Length: 0\r\n\r\n";
			size_t hdr = (size_t) snprintf(big, sizeof(big),
				"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/UDP 127.0.0.1:%u;branch=z9hG4bK-big1\r\n"
				"From: <sip:raw@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>\r\n"
				"Call-ID: raw-call-big\r\n"
				"CSeq: 2 OPTIONS\r\n"
				"X-Big: ", ntohs(caddr.sin_port));
			size_t total = hdr + 60000;
			if (total + sizeof(tail) > sizeof(big)) return 1;
			memset(big + hdr, 'a', 60000);
			memcpy(big + total, tail, sizeof(tail) - 1);
			total += sizeof(tail) - 1;
			g_srv_rx.count = 0;
			if (sendto(cfd, big, total, 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) total) {
				fprintf(stderr, "FAIL big send\n"); return 1;
			}
			if (!step_until(root, &g_srv_rx.count, 1, 1000)) {
				fprintf(stderr, "FAIL big receive\n"); return 1;
			}
			if (!strstr(g_srv_rx.buf, "Call-ID: raw-call-big") ||
				!strstr(g_srv_rx.buf, "TAILMARKER") || g_srv_rx.len < 60000) {
				fprintf(stderr, "FAIL big receive content len=%zu\n", g_srv_rx.len); return 1;
			}
		}
		/* runt and zero-length datagrams must be ignored, then receive must resume */
		g_srv_rx.count = 0;
		if (sendto(cfd, "x", 1, 0, (struct sockaddr *) &dst, sizeof(dst)) != 1) return 1;
		if (sendto(cfd, "", 0, 0, (struct sockaddr *) &dst, sizeof(dst)) != 0) return 1;
		for (i = 0; i < 20; i++) su_root_step(root, 2);
		if (g_srv_rx.count != 0) { fprintf(stderr, "FAIL runt/zero delivered\n"); return 1; }
		{
			char post[1024];
			snprintf(post, sizeof(post), "%s", sip_msg);
			{
				char *cid = strstr(post, "Call-ID: raw-call-1");
				if (cid) memcpy(cid, "Call-ID: raw-post01", 19);
			}
			if (sendto(cfd, post, strlen(post), 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) strlen(post)) return 1;
			if (!step_until(root, &g_srv_rx.count, 1, 1000) ||
				!strstr(g_srv_rx.buf, "Call-ID: raw-post01")) {
				fprintf(stderr, "FAIL receive after runt\n"); return 1;
			}
		}
		/* malformed datagram must not break the following valid receive */
		g_srv_rx.count = 0;
		if (sendto(cfd, "NOT SIP\r\n\r\n", 11, 0, (struct sockaddr *) &dst, sizeof(dst)) != 11) return 1;
		for (i = 0; i < 20; i++) su_root_step(root, 2);
		{
			char post[1024];
			snprintf(post, sizeof(post), "%s", sip_msg);
			{
				char *cid = strstr(post, "Call-ID: raw-call-1");
				if (cid) memcpy(cid, "Call-ID: raw-post02", 19);
			}
			g_srv_rx.count = 0;
			if (sendto(cfd, post, strlen(post), 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) strlen(post)) return 1;
			if (!step_until(root, &g_srv_rx.count, 1, 1000) ||
				!strstr(g_srv_rx.buf, "Call-ID: raw-post02")) {
				fprintf(stderr, "FAIL receive after malformed\n"); return 1;
			}
		}
		*cfd_out = cfd;
	}
	/* keep server alive; caller destroys after additional phase? no: destroy here */
	tport_destroy(server);
	close(*cfd_out);
	*cfd_out = -1;
	(void) rc; (void) portbuf;
	return 0;
}

static int do_connected_client_test(su_root_t *root, int expect_managed)
{
	tport_t *server, *client, *client_tp = NULL;
	tp_name_t stpn[1], ctpn[1], dst[1];
	const char *transports[] = { "udp", NULL };
	int i;
	long states_before;
	char sportbuf[16];
	char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-cli1\r\n"
		"Max-Forwards: 70\r\n"
		"From: <sip:cli@127.0.0.1>;tag=11\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: cli-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	char reply[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-cli1\r\n"
		"From: <sip:cli@127.0.0.1>;tag=11\r\n"
		"To: <sip:127.0.0.1>;tag=12\r\n"
		"Call-ID: cli-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "udp";
	stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1";
	stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		fprintf(stderr, "connected: server create/bind failed\n"); return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*";
	ctpn->tpn_host = "*";
	ctpn->tpn_canon = "*";
	ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0), TAG_END()) != 0) {
		fprintf(stderr, "connected: client create/bind failed\n"); return 1;
	}
	/* Force the client primary to create a connected UDP secondary per peer. */
	if (tport_set_params(client, TPTAG_CONNECT(1), TAG_END()) < 0) {
		fprintf(stderr, "connected: set TPTAG_CONNECT failed\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	states_before = stats_value("states_created=");
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "udp";
	dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1";
	dst->tpn_port = sportbuf;
	g_srv_rx.count = 0;
	g_cli_rx.count = 0;
	{
		msg_t *msg = msg_make(sip_default_mclass(), 0, request, (ssize_t) strlen(request));
		client_tp = msg ? tport_tsend(client, msg, dst, TAG_END()) : NULL;
		if (!client_tp) {
			fprintf(stderr, "connected: client tport_tsend failed errno=%d\n", errno);
			if (msg) msg_destroy(msg);
			tport_destroy(client); tport_destroy(server);
			return 1;
		}
		msg_destroy(msg);
	}
	if (!tport_is_secondary(client_tp)) {
		fprintf(stderr, "connected: client send did not use a secondary tport\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (expect_managed &&
		(states_before < 0 || stats_value("states_created=") <= states_before)) {
		fprintf(stderr, "connected: secondary state was not created (before=%ld after=%ld)\n",
				states_before, stats_value("states_created="));
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (!step_until(root, &g_srv_rx.count, 1, 1000)) {
		fprintf(stderr, "connected: server did not receive\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (!strstr(g_srv_rx.buf, "Call-ID: cli-call-1")) {
		fprintf(stderr, "connected: bad server body: %s\n", g_srv_rx.buf);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* server replies to source address on primary */
	{
		msg_t *msg = msg_make(sip_default_mclass(), 0, reply, (ssize_t) strlen(reply));
		tp_name_t dt[1];
		char srcport[16];
		char srcip[64];
		if (!msg) { tport_destroy(client); tport_destroy(server); return 1; }
		if (g_srv_rx.from.su_family == AF_INET) {
			inet_ntop(AF_INET, &g_srv_rx.from.su_sin.sin_addr, srcip, sizeof(srcip));
			snprintf(srcport, sizeof(srcport), "%u", ntohs(g_srv_rx.from.su_port));
		} else {
			inet_ntop(AF_INET6, &g_srv_rx.from.su_sin6.sin6_addr, srcip, sizeof(srcip));
			snprintf(srcport, sizeof(srcport), "%u", ntohs(g_srv_rx.from.su_port));
		}
		memset(dt, 0, sizeof(dt));
		dt->tpn_proto = "udp"; dt->tpn_host = srcip; dt->tpn_canon = srcip; dt->tpn_port = srcport;
		if (!tport_tsend(server, msg, dt, TAG_END())) {
			fprintf(stderr, "connected: server reply send failed errno=%d\n", errno);
			msg_destroy(msg); tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(msg);
	}
	if (!step_until(root, &g_cli_rx.count, 1, 1000)) {
		fprintf(stderr, "connected: client did not receive reply\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (!strstr(g_cli_rx.buf, "SIP/2.0 200 OK")) {
		fprintf(stderr, "connected: bad client body: %s\n", g_cli_rx.buf);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	tport_destroy(client);
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int do_close_after_test(su_root_t *root, int expect_managed)
{
	tport_t *server, *client, *close_tp = NULL;
	tp_name_t stpn[1], ctpn[1], dst[1];
	const char *transports[] = { "udp", NULL };
	long destroyed_before;
	int i;
	char sportbuf[16];
	const char *a =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-close-a\r\n"
		"From: <sip:c@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: close-call-a\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	const char *b =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-close-b\r\n"
		"From: <sip:c@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: close-call-b\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "udp";
	stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1";
	stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0), TAG_END()) != 0) {
		if (client) tport_destroy(client);
		tport_destroy(server);
		return 1;
	}
	if (tport_set_params(client, TPTAG_CONNECT(1), TAG_END()) < 0) {
		fprintf(stderr, "close-after: set TPTAG_CONNECT failed\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "udp";
	dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1";
	dst->tpn_port = sportbuf;
	g_srv_rx.count = 0;
	destroyed_before = stats_value("states_destroyed=");
	{
		msg_t *ma = msg_make(sip_default_mclass(), 0, a, (ssize_t) strlen(a));
		msg_t *mb = msg_make(sip_default_mclass(), 0, b, (ssize_t) strlen(b));
		tport_t *first_tp = ma ? tport_tsend(client, ma, dst, TAG_END()) : NULL;
		close_tp = (first_tp && mb) ?
			tport_tsend(client, mb, dst, TPTAG_CLOSE_AFTER(1), TAG_END()) : NULL;
		if (!first_tp || !close_tp) {
			fprintf(stderr, "close-after: send failed\n");
			if (ma) msg_destroy(ma);
			if (mb) msg_destroy(mb);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(ma);
		msg_destroy(mb);
	}
	if (!tport_is_secondary(close_tp)) {
		fprintf(stderr, "close-after: send did not use a secondary tport\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (!step_until(root, &g_srv_rx.count, 2, 1000)) {
		fprintf(stderr, "close-after: received %d/2\n", g_srv_rx.count);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (!strstr(g_srv_rx.first, "Call-ID: close-call-a") ||
		!strstr(g_srv_rx.buf, "Call-ID: close-call-b")) {
		fprintf(stderr, "close-after: ordering failed\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	/* tport_close() zaps the secondary on its timer tick; verify the shim
	 * state was retired rather than dereferencing the freed tport pointer. */
	if (expect_managed &&
		(destroyed_before < 0 || stats_value("states_destroyed=") <= destroyed_before)) {
		fprintf(stderr, "close-after: secondary was not closed after send (destroyed %ld -> %ld)\n",
				destroyed_before, stats_value("states_destroyed="));
		tport_destroy(client); tport_destroy(server); return 1;
	}
	tport_destroy(client);
	tport_destroy(server);
	return 0;
}

static int do_primary_close_test(su_root_t *root)
{
	tport_t *server, *first = NULL, *second = NULL;
	tp_name_t stpn[1], dst[1];
	const char *transports[] = { "udp", NULL };
	struct sockaddr_in caddr, dest;
	socklen_t clen = sizeof(caddr);
	char sportbuf[16];
	int cfd = -1, i, got = 0, got_a = 0, got_b = 0;
	char buf[2048];
	const char *a =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-pclose-a\r\n"
		"From: <sip:pc@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: primary-close-a\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	const char *b =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-pclose-b\r\n"
		"From: <sip:pc@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: primary-close-b\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "udp"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	cfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	memset(&caddr, 0, sizeof(caddr));
	caddr.sin_family = AF_INET;
	caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(cfd, (struct sockaddr *) &caddr, sizeof(caddr)) != 0 ||
		getsockname(cfd, (struct sockaddr *) &caddr, &clen) != 0) {
		close(cfd); tport_destroy(server); return 1;
	}
	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dest.sin_port = caddr.sin_port;
	snprintf(sportbuf, sizeof(sportbuf), "%u", ntohs(caddr.sin_port));
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "udp"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	{
		msg_t *ma = msg_make(sip_default_mclass(), 0, a, (ssize_t) strlen(a));
		msg_t *mb = msg_make(sip_default_mclass(), 0, b, (ssize_t) strlen(b));
		first = ma ? tport_tsend(server, ma, dst, TPTAG_CLOSE_AFTER(1), TAG_END()) : NULL;
		second = mb ? tport_tsend(server, mb, dst, TAG_END()) : NULL;
		if (ma) msg_destroy(ma);
		if (mb) msg_destroy(mb);
	}
	if (!first || !second || !tport_is_primary(first) ||
		tport_is_closed(first) || tport_is_closed(second)) {
		fprintf(stderr, "primary-close: primary send/close-flag regression first=%p second=%p\n",
				(void *) first, (void *) second);
		close(cfd); tport_destroy(server); return 1;
	}
	for (i = 0; i < 500 && got < 2; i++) {
		ssize_t n = recv(cfd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
		if (n > 0) {
			buf[n] = 0;
			got++;
			if (strstr(buf, "Call-ID: primary-close-a")) got_a = 1;
			if (strstr(buf, "Call-ID: primary-close-b")) got_b = 1;
		} else {
			su_root_step(root, 2);
		}
	}
	if (got != 2 || !got_a || !got_b || tport_is_closed(first)) {
		fprintf(stderr, "primary-close: received got=%d a=%d b=%d closed=%d\n",
				got, got_a, got_b, tport_is_closed(first));
		close(cfd); tport_destroy(server); return 1;
	}
	close(cfd);
	tport_destroy(server);
	return 0;
}

static int do_teardown_test(su_root_t *root, int expect_managed)
{
	tport_t *tp;
	tp_name_t tn[1];
	const char *transports[] = { "udp", NULL };
	long cp_before, cs_before, sd_before;
	memset(tn, 0, sizeof(tn));
	tn->tpn_proto = "udp";
	tn->tpn_host = "127.0.0.1";
	tn->tpn_canon = "127.0.0.1";
	tn->tpn_port = "0";
	tp = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!tp || tport_tbind(tp, tn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		fprintf(stderr, "teardown: bind failed\n"); return 1;
	}
	/* recv is still in the su_port pending queue (not yet submitted to the
	 * kernel); destroy exercises the pending-cancel path. */
	cp_before = stats_value("cancel_pending=");
	cs_before = stats_value("cancel_sqe=");
	sd_before = stats_value("states_destroyed=");
	tport_destroy(tp);
	/* let cancellation complete if the root is still alive */
	{
		int i;
		for (i = 0; i < 20; i++) su_root_step(root, 1);
	}
	if (expect_managed) {
		if (cp_before < 0 || cs_before < 0 || sd_before < 0 ||
			stats_value("cancel_pending=") <= cp_before ||
			stats_value("cancel_sqe=") != cs_before ||
			stats_value("states_destroyed=") <= sd_before) {
			fprintf(stderr, "teardown: pending-cancel assertion failed cp %ld->%ld cs %ld->%ld sd %ld->%ld\n",
					cp_before, stats_value("cancel_pending="),
					cs_before, stats_value("cancel_sqe="),
					sd_before, stats_value("states_destroyed="));
			return 1;
		}
	}
	return 0;
}

static int do_teardown_inflight_test(su_root_t *root, int expect_managed)
{
	tport_t *tp;
	tp_name_t tn[1];
	const char *transports[] = { "udp", NULL };
	long cancel_before, destroyed_before;
	int i;
	memset(tn, 0, sizeof(tn));
	tn->tpn_proto = "udp";
	tn->tpn_host = "127.0.0.1";
	tn->tpn_canon = "127.0.0.1";
	tn->tpn_port = "0";
	tp = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!tp || tport_tbind(tp, tn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (tp) tport_destroy(tp);
		fprintf(stderr, "teardown-inflight: bind failed\n"); return 1;
	}
	/* Step the su_port so the pending RECVMSG is submitted to the kernel. */
	for (i = 0; i < 10; i++) su_root_step(root, 1);
	cancel_before = stats_value("cancel_sqe=");
	destroyed_before = stats_value("states_destroyed=");
	tport_destroy(tp);
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	if (!expect_managed) return 0;
	if (cancel_before < 0 || stats_value("cancel_sqe=") <= cancel_before) {
		fprintf(stderr, "teardown-inflight: kernel cancel SQE not used (before=%ld after=%ld)\n",
				cancel_before, stats_value("cancel_sqe="));
		return 1;
	}
	if (destroyed_before < 0 || stats_value("states_destroyed=") <= destroyed_before) {
		fprintf(stderr, "teardown-inflight: state was not retired (before=%ld after=%ld)\n",
				destroyed_before, stats_value("states_destroyed="));
		return 1;
	}
	return 0;
}

static int do_churn_test(su_root_t *root)
{
	int i;
	const char *transports[] = { "udp", NULL };
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-churn1\r\n"
		"From: <sip:churn@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: churn-call\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	for (i = 0; i < 64; i++) {
		tp_name_t tn[1];
		memset(tn, 0, sizeof(tn));
		tn->tpn_proto = "udp";
		tn->tpn_host = "127.0.0.1";
		tn->tpn_canon = "127.0.0.1";
		tn->tpn_port = "0";
		{
			tport_t *tp = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
			if (!tp || tport_tbind(tp, tn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
				fprintf(stderr, "churn: bind failed at %d\n", i); return 1;
			}
			if (i < 16) {
				/* also leave a client primary send request pending across destroy */
				tp_name_t ctpn[1], dst[1];
				char portbuf[16];
				tport_t *client;
				msg_t *msg;
				memset(ctpn, 0, sizeof(ctpn));
				ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
				client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
				if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0), TAG_END()) != 0) {
					tport_destroy(tp); return 1;
				}
				snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(tp))->tpn_port);
				memset(dst, 0, sizeof(dst));
				dst->tpn_proto = "udp"; dst->tpn_host = "127.0.0.1"; dst->tpn_canon = "127.0.0.1"; dst->tpn_port = portbuf;
				msg = msg_make(sip_default_mclass(), 0, request, (ssize_t) strlen(request));
				if (!msg || !tport_tsend(client, msg, dst, TAG_END())) {
					if (msg) msg_destroy(msg);
					tport_destroy(client); tport_destroy(tp); return 1;
				}
				msg_destroy(msg);
				tport_destroy(client);
			}
			tport_destroy(tp);
			{
				int k;
				for (k = 0; k < 4; k++) su_root_step(root, 1);
			}
		}
	}
	return 0;
}

static int do_send_queue_full_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dst[1];
	const char *transports[] = { "udp", NULL };
	char sportbuf[16];
	int i, rejected = 0;
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-qfull\r\n"
		"From: <sip:q@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: qfull-call\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "udp";
	tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1";
	tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "udp";
	dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1";
	dst->tpn_port = sportbuf;
	for (i = 0; i < 140; i++) {
		msg_t *msg = msg_make(sip_default_mclass(), 0, request, (ssize_t) strlen(request));
		tport_t *sent = msg ? tport_tsend(server, msg, dst, TAG_END()) : NULL;
		if (!sent) {
			rejected = i + 1;
			if (msg) msg_destroy(msg);
			break;
		}
		msg_destroy(msg);
	}
	if (!rejected || rejected < 129 || rejected > 132) {
		fprintf(stderr, "send-queue-full: rejected=%d (expected queue boundary)\n", rejected);
		tport_destroy(server);
		return 1;
	}
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int do_dump_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "udp", NULL };
	struct sockaddr_in caddr, dst;
	struct stat st;
	char dump_path[] = "/tmp/sipu-dump-XXXXXX";
	int dump_fd, cfd, sport;
	char msg[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-dump1\r\n"
		"From: <sip:dump@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: dump-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	dump_fd = mkstemp(dump_path);
	if (dump_fd < 0) return 1;
	close(dump_fd);
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "udp";
	tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1";
	tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server) { unlink(dump_path); fprintf(stderr, "dump: tport_tcreate failed\n"); return 1; }
	if (tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		tport_destroy(server); unlink(dump_path); return 1;
	}
	/* Enable dump at runtime, after the primary tport and shim state exist. */
	if (tport_set_params(server, TPTAG_DUMP(dump_path), TAG_END()) < 0) {
		tport_destroy(server); unlink(dump_path); return 1;
	}
	sport = atoi(tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_DGRAM, 0);
	if (cfd < 0) { tport_destroy(server); unlink(dump_path); return 1; }
	memset(&caddr, 0, sizeof(caddr));
	caddr.sin_family = AF_INET;
	caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(cfd, (struct sockaddr *) &caddr, sizeof(caddr)) != 0) {
		close(cfd); tport_destroy(server); unlink(dump_path); return 1;
	}
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dst.sin_port = htons((uint16_t) sport);
	g_srv_rx.count = 0;
	if (sendto(cfd, msg, strlen(msg), 0, (struct sockaddr *) &dst, sizeof(dst)) != (ssize_t) strlen(msg)) {
		close(cfd); tport_destroy(server); unlink(dump_path); return 1;
	}
	if (!step_until(root, &g_srv_rx.count, 1, 1000) ||
		!strstr(g_srv_rx.buf, "Call-ID: dump-call-1")) {
		fprintf(stderr, "dump receive failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(server); unlink(dump_path); return 1;
	}
	if (stat(dump_path, &st) != 0 || st.st_size <= 0) {
		fprintf(stderr, "dump file was not written\n");
		close(cfd); tport_destroy(server); unlink(dump_path); return 1;
	}
	{
		char dbuf[4096];
		FILE *df = fopen(dump_path, "rb");
		size_t got = df ? fread(dbuf, 1, sizeof(dbuf) - 1, df) : 0;
		if (df) fclose(df);
		dbuf[got] = 0;
		if (!got || !strstr(dbuf, "Call-ID: dump-call-1")) {
			fprintf(stderr, "dump file lacked received message (got=%zu)\n", got);
			close(cfd); tport_destroy(server); unlink(dump_path); return 1;
		}
	}
	close(cfd);
	tport_destroy(server);
	unlink(dump_path);
	return 0;
}

struct async_test_arg {
	su_port_t *port;
	int fd;
	uint64_t token;
	int submit_rc;
	int cancel_rc;
	volatile int cancel_go;
	volatile int done;
	volatile int res;
};

static void async_test_cb(void *arg, int res)
{
	struct async_test_arg *a = (struct async_test_arg *) arg;
	a->res = res;
	__atomic_store_n(&a->done, 1, __ATOMIC_RELEASE);
}

static void *async_wake_worker(void *arg)
{
	struct async_test_arg *a = (struct async_test_arg *) arg;
	struct io_uring_sqe sqe;
	usleep(30000);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_NOP;
	a->submit_rc = swu_port_async_submit(a->port, &sqe, async_test_cb, a, &a->token);
	return NULL;
}

static void *async_poll_cancel_worker(void *arg)
{
	struct async_test_arg *a = (struct async_test_arg *) arg;
	struct io_uring_sqe sqe;
	usleep(30000);
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_POLL_ADD;
	sqe.fd = a->fd;
	sqe.rw_flags = POLLIN;
	a->submit_rc = swu_port_async_submit(a->port, &sqe, async_test_cb, a, &a->token);
	while (!__atomic_load_n(&a->cancel_go, __ATOMIC_ACQUIRE))
		usleep(1000);
	if (a->submit_rc == 0)
		a->cancel_rc = swu_port_async_cancel(a->port, a->token);
	return NULL;
}

static int do_port_async_test(void)
{
	extern su_port_t *swu_port_create(void);
	extern su_root_t *su_root_create_with_port(su_root_magic_t *, su_port_t *);
	extern char const *su_port_name(su_port_t const *);
	int rc = 1;
	su_port_t *port = swu_port_create();
	su_root_t *root;
	struct async_test_arg a;
	pthread_t th;
	int i;
	long long elapsed;

	if (!port) {
		fprintf(stderr, "SKIP: async port create unavailable\n");
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}
	root = su_root_create_with_port(NULL, port);
	if (!root) { fprintf(stderr, "async: root create failed\n"); return 1; }
	if (strcmp(su_port_name(port), "io_uring") != 0) {
		/* io_uring unavailable (seccomp/old kernel): skip unless explicitly required */
		su_root_destroy(root);
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}

	memset(&a, 0, sizeof(a));
	a.port = port;
	if (pthread_create(&th, NULL, async_wake_worker, &a) != 0) goto out;
	{
		long long t0 = now_ms();
		su_root_step(root, 2000);
		elapsed = now_ms() - t0;
	}
	for (i = 0; i < 1000 && !__atomic_load_n(&a.done, __ATOMIC_ACQUIRE); i++)
		su_root_step(root, 100);
	pthread_join(th, NULL);
	if (a.submit_rc != 0 || !a.done || a.res != 0 || elapsed >= 1500) {
		fprintf(stderr, "async wake failed: submit_rc=%d done=%d res=%d wake_ms=%lld\n",
			a.submit_rc, a.done, a.res, elapsed);
		goto out;
	}
	/* cross-thread POLL_ADD then cancel after the loop has submitted it */
	{
		int pfd[2];
		if (pipe(pfd) != 0) goto out;
		memset(&a, 0, sizeof(a));
		a.port = port;
		a.fd = pfd[0];
		if (pthread_create(&th, NULL, async_poll_cancel_worker, &a) != 0) {
			close(pfd[0]); close(pfd[1]); goto out;
		}
		{
			long long t0 = now_ms();
			su_root_step(root, 2000);
			elapsed = now_ms() - t0;
		}
		if (elapsed >= 1500) {
			fprintf(stderr, "async poll wake_ms=%lld\n", elapsed);
			__atomic_store_n(&a.cancel_go, 1, __ATOMIC_RELEASE);
			pthread_join(th, NULL);
			close(pfd[0]); close(pfd[1]);
			goto out;
		}
		__atomic_store_n(&a.cancel_go, 1, __ATOMIC_RELEASE);
		for (i = 0; i < 1000 && !__atomic_load_n(&a.done, __ATOMIC_ACQUIRE); i++)
			su_root_step(root, 100);
		pthread_join(th, NULL);
		close(pfd[0]); close(pfd[1]);
		if (a.submit_rc != 0 || a.cancel_rc != 0 || !a.done || a.res != -ECANCELED) {
			fprintf(stderr, "async cancel failed: submit_rc=%d cancel_rc=%d done=%d res=%d\n",
				a.submit_rc, a.cancel_rc, a.done, a.res);
			goto out;
		}
	}
	rc = 0;
out:
	su_root_destroy(root);
	return rc;
}

static int do_port_deinit_live_tport_test(void)
{
	su_root_t *root;
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "udp", NULL };
	long created_before, destroyed_before;
	int i;
	created_before = stats_value("states_created=");
	destroyed_before = stats_value("states_destroyed=");
	root = su_root_create(NULL);
	if (!root) return 1;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "udp";
	tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1";
	tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		su_root_destroy(root);
		return 1;
	}
	/* Let the recv SQE reach the kernel, then tear down the su_port while the
	 * tport/state still exists.  Do not destroy the tport object afterwards:
	 * this test deliberately exercises the port-deinit zombie handoff. */
	for (i = 0; i < 10; i++) su_root_step(root, 1);
	su_root_destroy(root);
	if (created_before < 0 || destroyed_before < 0 ||
		stats_value("states_created=") <= created_before ||
		stats_value("states_destroyed=") <= destroyed_before) {
		fprintf(stderr, "port-deinit-live: state counters created=%ld->%ld destroyed=%ld (before=%ld)\n",
				created_before, stats_value("states_created="),
				stats_value("states_destroyed="), destroyed_before);
		return 1;
	}
	return 0;
}

static int do_port_teardown_inflight_test(void)
{
	extern su_port_t *swu_port_create(void);
	extern su_root_t *su_root_create_with_port(su_root_magic_t *, su_port_t *);
	extern char const *su_port_name(su_port_t const *);
	struct async_test_arg a;
	su_port_t *port;
	su_root_t *root;
	int pfd[2];
	char buf[64];
	struct io_uring_sqe sqe;
	int rc;
	memset(&a, 0, sizeof(a));
	port = swu_port_create();
	if (!port) return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	root = su_root_create_with_port(NULL, port);
	if (!root) return 1;
	if (strcmp(su_port_name(port), "io_uring") != 0) {
		su_root_destroy(root);
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pfd) != 0) { su_root_destroy(root); return 1; }
	a.port = port;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_RECV;
	sqe.fd = pfd[0];
	sqe.addr = (uint64_t) (uintptr_t) buf;
	sqe.len = sizeof(buf);
	rc = swu_port_async_submit(port, &sqe, async_test_cb, &a, &a.token);
	if (rc != 0) { close(pfd[0]); close(pfd[1]); su_root_destroy(root); return 1; }
	/* Submit to the kernel and wait briefly without data, leaving it in flight. */
	su_root_step(root, 10);
	/* Teardown must cancel and retire the RECV CQE before returning/freeing. */
	su_root_destroy(root);
	close(pfd[0]); close(pfd[1]);
	if (!a.done || (a.res != -ECANCELED && a.res != -ESHUTDOWN)) {
		fprintf(stderr, "port teardown inflight: done=%d res=%d\n", a.done, a.res);
		return 1;
	}
	return 0;
}

#ifdef SIPU_TEST_STATIC_NO_TLS
/* Weak stubs for upstream tport.c TLS-reload references in non-TLS static
 * test builds only; omitted for normal dynamically linked tests so they cannot
 * interpose over a TLS-enabled libsofia-sip-ua. */
__attribute__((weak)) void *tport_wss_create_ssl_ctx(const char *dir) { (void) dir; return NULL; }
__attribute__((weak)) void SSL_CTX_free(void *ctx) { (void) ctx; }
__attribute__((weak)) int tls_reload_cert(void *master, void *ti) { (void) master; (void) ti; return -1; }
#endif

int main(void)
{
	extern su_port_t *swu_port_create(void);
	extern int swu_clone_start(su_root_t *, su_clone_r, su_root_magic_t *, su_root_init_f, su_root_deinit_f);
	extern void sipu_tport_install(int enabled);
	extern void switch_sofia_io_uring_port_install(void);
	su_root_t *root;
	char sbuf[4096];
	int cfd = -1;
	int fail = 0;
	int skipped = 0;
	int epoll = getenv("TEST_EPOLL") != NULL;
	int disabled = getenv("TEST_DISABLED") != NULL;
	int badtoken = getenv("TEST_BADTOKEN") != NULL;
	int default_off = getenv("TEST_DEFAULT") != NULL;
	int su_disabled = getenv("TEST_SU_DISABLED") != NULL;
	int mismatch = getenv("TEST_VERSION_MISMATCH") != NULL;
	int legacy = disabled || badtoken || default_off || su_disabled || mismatch;

	/* Ambient FreeSWITCH su_port/vtable selection must not leak into modes. */
	unsetenv("FS_SIP_IO_URING");
	unsetenv("FS_SIP_IO_URING_PACKET");
	unsetenv("SU_PORT");

	{
		int ma = 0, mi = 0, pa = 0;
		if (sscanf(SOFIA_SIP_VERSION, "%d.%d.%d", &ma, &mi, &pa) != 3 ||
			ma != 1 || mi != 13 || pa < 17 || pa > 20) {
			fprintf(stderr, "SKIP: sofia-sip %s is outside tested 1.13.17-1.13.20\n", SOFIA_SIP_VERSION);
			return 77;
		}
	}
	if (epoll) {
		setenv("SU_PORT", "epoll", 1);
		sipu_tport_install(1);
	} else {
		if (su_disabled) {
			setenv("FS_SIP_IO_URING", "off", 1);
			setenv("FS_SIP_IO_URING_PACKET", "on", 1);
		} else if (default_off) {
			unsetenv("FS_SIP_IO_URING_PACKET");
		} else {
			setenv("FS_SIP_IO_URING_PACKET", badtoken ? "maybe" : disabled ? "off" : "on", 1);
		}
		switch_sofia_io_uring_port_install();
	}
	root = su_root_create(NULL);
	if (!root) { fprintf(stderr, "su_root_create failed\n"); return 2; }
	if (!epoll && !legacy && strcmp(su_root_name(root), "io_uring") != 0) {
		fprintf(stderr, "SKIP: io_uring su_port unavailable (got %s)\n", su_root_name(root));
		su_root_destroy(root);
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}
	{
		int managed = !legacy && !epoll;
		if (do_raw_server_test(root, &cfd) != 0) fail = 1;
		if (!fail && do_connected_client_test(root, managed) != 0) fail = 1;
		if (!fail && do_close_after_test(root, managed) != 0) fail = 1;
		if (!fail && do_primary_close_test(root) != 0) fail = 1;
		if (!fail && managed && do_send_queue_full_test(root) != 0) fail = 1;
		if (!fail && do_teardown_test(root, managed) != 0) fail = 1;
		if (!fail && do_teardown_inflight_test(root, managed) != 0) fail = 1;
	}
	if (!fail && do_churn_test(root) != 0) fail = 1;
	if (!fail && do_dump_test(root) != 0) fail = 1;
	if (!fail && !legacy) {
		int rc = do_port_async_test();
		if (rc == 77) skipped = 1;
		else if (rc != 0) fail = 1;
	}
	if (!fail) {
		int rc = do_port_teardown_inflight_test();
		if (rc == 77) skipped = 1;
		else if (rc != 0) fail = 1;
	}
	if (!fail && !legacy && !epoll) {
		if (do_port_deinit_live_tport_test() != 0) fail = 1;
	}
	/* drain any deferred cancels before printing stats */
	{
		int i;
		for (i = 0; i < 50; i++) su_root_step(root, 1);
	}
	switch_sofia_io_uring_stats(sbuf, sizeof(sbuf));
	fprintf(stderr, "%s", sbuf);
	if (!check_common_stats(sbuf, legacy && !epoll ? 0 : 1)) fail = 1;
	if (switch_sofia_io_uring_can_unload() != (su_disabled ? 1 : 0)) {
		fprintf(stderr, "FAIL can_unload expected %d got %d\n",
				su_disabled ? 1 : 0, switch_sofia_io_uring_can_unload());
		fail = 1;
	}
	if (mismatch) {
		if (!check_stat(sbuf, "disabled=", 0) ||
			!check_stat(sbuf, "version=", 1) ||
			!check_stat(sbuf, "sigcomp=", 0) || !check_stat(sbuf, "no_port=", 0) ||
			!check_stat(sbuf, "dup=", 0) || !check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "rx_packets=", 0) || !check_stat(sbuf, "tx_submitted=", 0) ||
			!check_stat(sbuf, "rx_bytes=", 0) || !check_stat(sbuf, "tx_completed=", 0) ||
			!check_stat(sbuf, "tx_bytes=", 0) || !check_stat(sbuf, "poll_filtered=", 0) ||
			!check_stat(sbuf, "states_created=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 0)) {
			fprintf(stderr, "FAIL version-mismatch fallback counters\n");
			fail = 1;
		}
	} else if (su_disabled) {
		if (!check_stat(sbuf, "disabled=", 0) ||
			!check_stat(sbuf, "rx_packets=", 0) || !check_stat(sbuf, "tx_submitted=", 0) ||
			!check_stat(sbuf, "rx_bytes=", 0) || !check_stat(sbuf, "tx_completed=", 0) ||
			!check_stat(sbuf, "tx_bytes=", 0) || !check_stat(sbuf, "poll_filtered=", 0) ||
			!check_stat(sbuf, "states_created=", 0) ||
			!check_stat(sbuf, "version=", 0) || !check_stat(sbuf, "sigcomp=", 0) ||
			!check_stat(sbuf, "no_port=", 0) || !check_stat(sbuf, "dup=", 0) ||
			!check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 0)) {
			fprintf(stderr, "FAIL su_port-disabled counters\n");
			fail = 1;
		}
	} else if (legacy) {
		if (!check_stat(sbuf, "disabled=", 1) ||
			!check_stat(sbuf, "rx_packets=", 0) || !check_stat(sbuf, "tx_submitted=", 0) ||
			!check_stat(sbuf, "rx_bytes=", 0) || !check_stat(sbuf, "tx_completed=", 0) ||
			!check_stat(sbuf, "tx_bytes=", 0) || !check_stat(sbuf, "poll_filtered=", 0) ||
			!check_stat(sbuf, "states_created=", 0) ||
			!check_stat(sbuf, "version=", 0) || !check_stat(sbuf, "sigcomp=", 0) ||
			!check_stat(sbuf, "no_port=", 0) || !check_stat(sbuf, "dup=", 0) ||
			!check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 0)) {
			fprintf(stderr, "FAIL disabled fallback counters\n");
			fail = 1;
		}
	} else if (epoll) {
		if (!check_stat_min(sbuf, "no_port=", 1) ||
			!check_stat(sbuf, "disabled=", 0) || !check_stat(sbuf, "version=", 0) ||
			!check_stat(sbuf, "sigcomp=", 0) || !check_stat(sbuf, "dup=", 0) ||
			!check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "rx_packets=", 0) || !check_stat(sbuf, "tx_submitted=", 0) ||
			!check_stat(sbuf, "rx_bytes=", 0) || !check_stat(sbuf, "tx_completed=", 0) ||
			!check_stat(sbuf, "tx_bytes=", 0) || !check_stat(sbuf, "poll_filtered=", 0) ||
			!check_stat(sbuf, "states_created=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 0)) {
			fprintf(stderr, "FAIL epoll fallback counters\n");
			fail = 1;
		}
	} else {
		if (!check_stat_min(sbuf, "rx_packets=", 1) ||
			!check_stat_min(sbuf, "rx_bytes=", 1) ||
			!check_stat_min(sbuf, "tx_submitted=", 1) ||
			!check_stat_min(sbuf, "tx_completed=", 1) ||
			!check_stat_min(sbuf, "tx_bytes=", 1) ||
			!check_stat_min(sbuf, "poll_filtered=", 1) ||
			!check_stat_min(sbuf, "states_created=", 1) ||
			!check_stat(sbuf, "disabled=", 0) || !check_stat(sbuf, "version=", 0) ||
			!check_stat(sbuf, "sigcomp=", 0) || !check_stat(sbuf, "no_port=", 0) ||
			!check_stat(sbuf, "dup=", 0) || !check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 1) ||
			!check_stat_min(sbuf, "submitted=", 1) ||
			!check_stat_min(sbuf, "completed=", 1) ||
			!check_stat_min(sbuf, "cancelled=", 1) ||
			!check_stat_min(sbuf, "cancel_pending=", 1) ||
			!check_stat_min(sbuf, "cancel_sqe=", 1) ||
			!check_stat_min(sbuf, "pending=", 1) ||
			!check_stat_min(sbuf, "wakeups=", 1)) {
			fprintf(stderr, "FAIL packet io_uring counters\n");
			fail = 1;
		}
	}
	if (!check_stat_min(sbuf, "submitted=", 0) ||
		!check_stat_min(sbuf, "completed=", 0) ||
		!check_stat_min(sbuf, "cancelled=", 0) ||
		!check_stat_min(sbuf, "cancel_pending=", 0) ||
		!check_stat_min(sbuf, "cancel_sqe=", 0) ||
		!check_stat_min(sbuf, "pending=", 0) ||
		!check_stat_min(sbuf, "wakeups=", 0)) {
		fprintf(stderr, "FAIL async stats keys missing\n");
		fail = 1;
	}
	su_root_destroy(root);
	if (fail) return 1;
	if (skipped) {
		fprintf(stderr, "SKIP: io_uring async checks unavailable\n");
		return 77;
	}
	fprintf(stderr, "PASS tport io_uring smoke\n");
	return 0;
}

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
