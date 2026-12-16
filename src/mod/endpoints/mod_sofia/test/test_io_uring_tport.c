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
#ifdef SIPU_TEST_STANDALONE
int sipu_tport_test_fail_arm(int count);
int sipu_tport_test_shut_pending(tport_t *tp);
#endif
int sipu_tport_on_port_register(su_port_t *port, void *arg, int fd, short *events);
void sipu_tport_on_port_deinit(su_port_t *port);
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
	char buf[400000];
	size_t len;
	su_sockaddr_t from;
	size_t fromlen;
};

static struct rx_capture g_srv_rx, g_cli_rx;
static int g_srv_error_count, g_cli_error_count, g_srv_last_err;
static int g_auto_reply, g_auto_reply_sent;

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
	static const char auto_reply[] =
		"SIP/2.0 400 Bad Request\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-eofar\r\n"
		"From: <sip:eof@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: eof-autoreply\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	(void) magic; (void) received;
	if (stack == g_cli_stack) copy_rx(&g_cli_rx, stack, msg);
	else {
		if (g_auto_reply || msg_has_error(msg)) g_srv_rx.count++;
		else copy_rx(&g_srv_rx, stack, msg);
		if (g_auto_reply && tp) {
			msg_t *r = msg_make(sip_default_mclass(), 0, auto_reply,
								(ssize_t) strlen(auto_reply));
			tport_t *sent = r ? tport_tsend(tp, r, tport_name(tp), TAG_END()) : NULL;
			g_auto_reply_sent = sent != NULL;
			if (r) msg_destroy(r);
		}
	}
	msg_destroy(msg);
}

static void tpac_error(tp_stack_t *stack, tport_t *tp, int errcode, char const *remote)
{
	(void) tp; (void) remote;
	if (stack == g_srv_stack) {
		g_srv_error_count++;
		g_srv_last_err = errcode;
	} else if (stack == g_cli_stack) {
		g_cli_error_count++;
	}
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

static int raw_tcp_connect(const char *portbuf)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa;
	if (fd < 0) return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons((uint16_t) atoi(portbuf));
	if (connect(fd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int do_tcp_keepalive_test(su_root_t *root, int expect_managed)
{
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16];
	char buf[64];
	ssize_t n;
	long rx_before;
	int cfd = -1, i, pong = 0, pings = 0;
	long long start;
	static const char raw_a[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-ka1\r\n"
		"From: <sip:ka@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-keepalive-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	static const char raw_b[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-ka2\r\n"
		"From: <sip:ka@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-keepalive-2\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	/* A) PONG2PING: two 2-byte whitespace reads reach the 4-byte threshold
	 * and must emit a raw CRLF PONG.  Then a short whitespace prefix plus a
	 * partial message must reassemble without losing the message. */
	server = tport_tcreate(g_srv_stack, tp_class, root, TPTAG_PONG2PING(1), TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		fprintf(stderr, "tcp-keepalive: server A bind failed\n"); return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = raw_tcp_connect(portbuf);
	if (cfd < 0) { tport_destroy(server); return 1; }
	for (i = 0; i < 50; i++) su_root_step(root, 2);
	rx_before = stats_value("rx_packets=");
	if (send(cfd, "\r\n", 2, 0) != 2) { close(cfd); tport_destroy(server); return 1; }
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	n = recv(cfd, buf, sizeof(buf), MSG_DONTWAIT);
	if (n > 0) {
		fprintf(stderr, "tcp-keepalive: unexpected early PONG n=%zd\n", n);
		close(cfd); tport_destroy(server); return 1;
	}
	if (send(cfd, "\r\n", 2, 0) != 2) { close(cfd); tport_destroy(server); return 1; }
	for (i = 0; i < 100 && !pong; i++) {
		su_root_step(root, 2);
		n = recv(cfd, buf, sizeof(buf), MSG_DONTWAIT);
		if (n == 2 && buf[0] == '\r' && buf[1] == '\n') pong = 1;
		else if (n > 0) {
			fprintf(stderr, "tcp-keepalive: bad PONG n=%zd\n", n);
			close(cfd); tport_destroy(server); return 1;
		}
	}
	if (!pong ||
		(expect_managed && (rx_before < 0 || stats_value("rx_packets=") <= rx_before))) {
		fprintf(stderr, "tcp-keepalive: PONG missing pong=%d rx=%ld->%ld\n",
				pong, rx_before, stats_value("rx_packets="));
		close(cfd); tport_destroy(server); return 1;
	}
	g_srv_rx.count = 0;
	/* Whitespace prefix + partial message in a <=8 byte chunk. */
	if (send(cfd, "\r\nOPT", 5, 0) != 5) { close(cfd); tport_destroy(server); return 1; }
	for (i = 0; i < 5; i++) su_root_step(root, 2);
	if (send(cfd, raw_a + 3, strlen(raw_a) - 3, 0) != (ssize_t) (strlen(raw_a) - 3)) {
		close(cfd); tport_destroy(server); return 1;
	}
	if (!step_until(root, &g_srv_rx.count, 1, 2000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-keepalive-1")) {
		fprintf(stderr, "tcp-keepalive: prefixed message failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(server); return 1;
	}
	/* Mixed >8-byte chunk: leading CRLF + message in one write must account
	 * keepalive bytes and still deliver the SIP message. */
	g_srv_rx.count = 0;
	{
		char both[1024];
		int len = snprintf(both, sizeof(both), "\r\n\r\n%s", raw_b);
		if (len <= 0 || len >= (int) sizeof(both) ||
			send(cfd, both, (size_t) len, 0) != len) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	if (!step_until(root, &g_srv_rx.count, 1, 2000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-keepalive-2")) {
		fprintf(stderr, "tcp-keepalive: mixed whitespace+message failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(server); return 1;
	}
	{
		int got_pong = 0;
		for (i = 0; i < 100 && !got_pong; i++) {
			su_root_step(root, 2);
			n = recv(cfd, buf, sizeof(buf), MSG_DONTWAIT);
			if (n == 2 && buf[0] == '\r' && buf[1] == '\n') got_pong = 1;
			else if (n > 0) {
				fprintf(stderr, "tcp-keepalive: bad mixed PONG n=%zd\n", n);
				close(cfd); tport_destroy(server); return 1;
			}
		}
		if (!got_pong) {
			fprintf(stderr, "tcp-keepalive: mixed whitespace did not trigger PONG\n");
			close(cfd); tport_destroy(server); return 1;
		}
	}
	close(cfd);
	tport_destroy(server);
	/* B) KEEPALIVE/PINGPONG: peer answers each PING with CRLF; stale
	 * tp_ptime (not cleared on receive) would close the connection after
	 * tpp_pingpong ms and prevent the final message from being parsed. */
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root,
						   TPTAG_KEEPALIVE(80), TPTAG_PINGPONG(200), TPTAG_PONG2PING(0), TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		fprintf(stderr, "tcp-keepalive: server B bind failed\n"); return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = raw_tcp_connect(portbuf);
	if (cfd < 0) { tport_destroy(server); return 1; }
	for (i = 0; i < 50; i++) su_root_step(root, 2);
	/* Trigger the secondary receive event so tport schedules its timer. */
	if (send(cfd, "\r\n", 2, 0) != 2) {
		close(cfd); tport_destroy(server); return 1;
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	start = now_ms();
	while (now_ms() - start < 650) {
		su_root_step(root, 10);
		for (;;) {
			n = recv(cfd, buf, sizeof(buf), MSG_DONTWAIT);
			if (n <= 0) break;
			pings++;
			/* Treat any received bytes as peer activity/PONG response. */
			if (send(cfd, "\r\n", 2, 0) != 2) {
				close(cfd); tport_destroy(server); return 1;
			}
		}
	}
	if (pings <= 0) {
		fprintf(stderr, "tcp-keepalive: no PING observed\n");
		close(cfd); tport_destroy(server); return 1;
	}
	g_srv_rx.count = 0;
	if (send(cfd, raw_b, strlen(raw_b), 0) != (ssize_t) strlen(raw_b) ||
		!step_until(root, &g_srv_rx.count, 1, 2000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-keepalive-2")) {
		fprintf(stderr, "tcp-keepalive: connection died after pingpong pings=%d count=%d\n",
				pings, g_srv_rx.count);
		close(cfd); tport_destroy(server); return 1;
	}
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int do_tcp_keepalive_no_inject_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], dport[16];
	int cfd = -1, i, rcvbuf = 4096, closed = 0;
	size_t got = 0, total, hdr;
	long long deadline;
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-pinj\r\n"
		"From: <sip:pinj@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-ping-inject\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	char *big, *rd;
	size_t total1, total2, total_small;
	msg_t *m;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root,
						   TPTAG_KEEPALIVE(50), TPTAG_PINGPONG(2000), TPTAG_PONG2PING(1), TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	/* Send the request immediately so the secondary's keepalive ktime starts
	 * accept+recv; otherwise an old accept timestamp makes the first timer
	 * fire before the large reply is queued. */
	g_srv_rx.count = 0;
	if (send(cfd, request, strlen(request), 0) != (ssize_t) strlen(request) ||
		!step_until(root, &g_srv_rx.count, 1, 2000)) {
		fprintf(stderr, "tcp-ping-inject: request failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(server); return 1;
	}
	if (make_dest(dt, dport, sizeof(dport), &g_srv_rx.from) < 0) {
		close(cfd); tport_destroy(server); return 1;
	}
	dt->tpn_proto = "tcp";
	big = malloc(1600000);
	rd = malloc(3200000);
	if (!big || !rd) {
		free(big); free(rd);
		close(cfd); tport_destroy(server); return 1;
	}
	total1 = total2 = 0;
	for (i = 0; i < 2; i++) {
		char tail[64];
		size_t len, tlen;
		tpn[0].tpn_proto = "tcp";
		snprintf(tail, sizeof(tail), "PINGSAFE%c\r\nContent-Length: 0\r\n\r\n", 'A' + i);
		hdr = (size_t) snprintf(big, 1600000,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-pinj%c\r\n"
			"From: <sip:pinj@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: tcp-ping-inject-%c\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Big: ", 'A' + i, 'A' + i);
		memset(big + hdr, 'c' + i, 1500000);
		len = hdr + 1500000;
		tlen = strlen(tail);
		memcpy(big + len, tail, tlen);
		len += tlen;
		if (i == 0) total1 = len; else total2 = len;
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		if (!m || !tport_tsend(server, m, dt, TAG_END())) {
			fprintf(stderr, "tcp-ping-inject: reply %d send failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			free(big); free(rd);
			close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	free(big);
	/* Peer sends CRLF keepalive while both large replies are still pending
	 * and the peer is not reading.  The PONG must be queued after the FIFO
	 * (not injected mid-message), and the keepalive timer must not inject
	 * PING into the stream either. */
	if (send(cfd, "\r\n\r\n", 4, 0) != 4) {
		free(rd);
		close(cfd); tport_destroy(server); return 1;
	}
	{
		long long quiet = now_ms() + 150;
		while (now_ms() < quiet) su_root_step(root, 2);
	}
	/* Peer half-closes its write side while replies/PONG are still queued;
	 * a new accepted response after the deferred FIN must still succeed and
	 * be delivered in FIFO order before EOF closes the connection. */
	if (shutdown(cfd, SHUT_WR) != 0) {
		free(rd);
		close(cfd); tport_destroy(server); return 1;
	}
	for (i = 0; i < 30; i++) su_root_step(root, 2);
	{
		static const char small_reply[] =
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-hcfin\r\n"
			"From: <sip:pinj@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: halfclose-final\r\n"
			"CSeq: 2 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n";
		msg_t *m2;
		tport_t *sent2;
		total_small = strlen(small_reply);
		m2 = msg_make(sip_default_mclass(), 0, small_reply, (ssize_t) total_small);
		sent2 = m2 ? tport_tsend(server, m2, dt, TAG_END()) : NULL;
		if (!sent2) {
			fprintf(stderr, "tcp-ping-inject: post-FIN send failed errno=%d\n", errno);
			if (m2) msg_destroy(m2);
			free(rd);
			close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m2);
	}
	total = total1 + total2;
	{
		size_t want_total = total + 2 + total_small;
		deadline = now_ms() + 6000;
		while (got < want_total && now_ms() < deadline && !closed) {
			ssize_t rn;
			su_root_step(root, 2);
			for (;;) {
				size_t want = want_total - got;
				if (want > 1600000) want = 1600000;
				rn = recv(cfd, rd + got, want, MSG_DONTWAIT);
				if (rn > 0) { got += (size_t) rn; continue; }
				if (rn == 0) { closed = 1; break; }
				if (errno == EAGAIN || errno == EWOULDBLOCK) break;
				closed = 1;
				break;
			}
		}
		rd[got] = 0;
		if (got != want_total || rd[total] != '\r' || rd[total + 1] != '\n' ||
			memcmp(rd + total1 - 32, "PINGSAFEA\r\nContent-Length: 0\r\n\r\n", 32) != 0 ||
			memcmp(rd + total - 32, "PINGSAFEB\r\nContent-Length: 0\r\n\r\n", 32) != 0 ||
			memcmp(rd + total + 2, "SIP/2.0 200 OK\r\n", 16) != 0 ||
			!strstr((char *) rd + total + 2, "Call-ID: halfclose-final")) {
			fprintf(stderr, "tcp-ping-inject: keepalive/PONG/half-close ordering failed got=%zu expected=%zu closed=%d\n",
					got, want_total, closed);
			free(rd);
			close(cfd); tport_destroy(server); return 1;
		}
	}
	free(rd);
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int do_tcp_backpressure_test(su_root_t *root, int expect_managed)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *rd;
	size_t got = 0, cursor = 0;
	int cfd = -1, i, rcvbuf = 4096, matched = 0;
	long long deadline;
	long full_before;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;
	full_before = stats_value("send_queue_full=");
	/* Queue 140 replies synchronously without stepping the root: 128 fill the
	 * shim FIFO, the rest exercise tport's blocking/queue-on-POLLOUT path.
	 * EAGAIN (not fatal ENOBUFS) must be returned for stream backpressure. */
	for (i = 0; i < 140; i++) {
		char msg[512];
		msg_t *m;
		tport_t *sent;
		int len = snprintf(msg, sizeof(msg),
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-bp%03d\r\n"
			"From: <sip:bp@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: bp-%03d\r\n"
			"CSeq: %d OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n", i, i, i + 1);
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-backpressure: send %d failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	if (expect_managed && (full_before < 0 ||
		stats_value("send_queue_full=") <= full_before)) {
		fprintf(stderr, "tcp-backpressure: shim queue did not exercise backpressure\n");
		close(cfd); tport_destroy(server); return 1;
	}
	rd = malloc(400000);
	if (!rd) { close(cfd); tport_destroy(server); return 1; }
	memset(rd, 0, 400000);
	deadline = now_ms() + 8000;
	while (matched < 140 && now_ms() < deadline) {
		ssize_t rn;
		su_root_step(root, 2);
		for (;;) {
			rn = recv(cfd, rd + got, 256, MSG_DONTWAIT);
			if (rn > 0) {
				got += (size_t) rn;
				rd[got] = 0;
				continue;
			}
			if (rn == 0) break;
			if (errno != EAGAIN && errno != EWOULDBLOCK) break;
			break;
		}
		while (matched < 140) {
			char cookie[40];
			char *pos;
			snprintf(cookie, sizeof(cookie), "Call-ID: bp-%03zu\r\n", (size_t) matched);
			pos = strstr(rd + cursor, cookie);
			if (!pos) break;
			cursor = (size_t) (pos - rd) + strlen(cookie);
			matched++;
		}
	}
	if (matched != 140) {
		fprintf(stderr, "tcp-backpressure: delivered %d/140 after backpressure\n", matched);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	/* Connection must still be usable after backpressure drained. */
	{
		char msg[512];
		int len = snprintf(msg, sizeof(msg),
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-bpfin\r\n"
			"From: <sip:bp@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: bp-final\r\n"
			"CSeq: 200 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n");
		msg_t *m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		int ok = 0;
		if (!sent) {
			fprintf(stderr, "tcp-backpressure: post-backpressure send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
		deadline = now_ms() + 3000;
		while (now_ms() < deadline) {
			ssize_t rn;
			su_root_step(root, 2);
			rn = recv(cfd, rd + got, 400000 - got - 1, MSG_DONTWAIT);
			if (rn > 0) {
				got += (size_t) rn;
				rd[got] = 0;
				if (strstr(rd + cursor, "Call-ID: bp-final\r\n")) { ok = 1; break; }
			}
		}
		if (!ok) {
			fprintf(stderr, "tcp-backpressure: final message not delivered\n");
			free(rd); close(cfd); tport_destroy(server); return 1;
		}
	}
	free(rd);
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	return 0;
}

static int do_tcp_backpressure_byte_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *buf1 = NULL, *buf2 = NULL, *rd = NULL;
	size_t cap1, cap2, len1, len2, total, got = 0, pad;
	long full_before;
	long long deadline;
	int cfd = -1, i, rcvbuf = 4096, ok = 0;
	static const char tail1[] = "BYTETAILA\r\nContent-Length: 0\r\n\r\n";
	static const char tail2[] = "BYTETAILB\r\nContent-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;

	/* First message fits the 4 MiB stream FIFO; the second exceeds the
	 * remaining byte budget while the message count is still 1. */
	pad = 3u * 1024u * 1024u;
	cap1 = pad + 512;
	buf1 = malloc(cap1);
	if (!buf1) { close(cfd); tport_destroy(server); return 1; }
	{
		size_t hdr = (size_t) snprintf(buf1, cap1,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-bpbyte1\r\n"
			"From: <sip:bpbyte@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: bpbyte-1\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ");
		memset(buf1 + hdr, 'a', pad);
		len1 = hdr + pad;
		memcpy(buf1 + len1, tail1, sizeof(tail1) - 1);
		len1 += sizeof(tail1) - 1;
	}
	pad = 1400000u;
	cap2 = pad + 512;
	buf2 = malloc(cap2);
	if (!buf2) { free(buf1); close(cfd); tport_destroy(server); return 1; }
	{
		size_t hdr = (size_t) snprintf(buf2, cap2,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-bpbyte2\r\n"
			"From: <sip:bpbyte@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: bpbyte-2\r\n"
			"CSeq: 2 OPTIONS\r\n"
			"X-Pad: ");
		memset(buf2 + hdr, 'b', pad);
		len2 = hdr + pad;
		memcpy(buf2 + len2, tail2, sizeof(tail2) - 1);
		len2 += sizeof(tail2) - 1;
	}
	total = len1 + len2;
	rd = malloc(total + 4096);
	if (!rd) { free(buf1); free(buf2); close(cfd); tport_destroy(server); return 1; }
	full_before = stats_value("send_queue_full=");
	{
		msg_t *m1 = msg_make(sip_default_mclass(), 0, buf1, (ssize_t) len1);
		msg_t *m2 = msg_make(sip_default_mclass(), 0, buf2, (ssize_t) len2);
		tport_t *s1 = m1 ? tport_tsend(server, m1, dt, TAG_END()) : NULL;
		tport_t *s2 = m2 ? tport_tsend(server, m2, dt, TAG_END()) : NULL;
		if (m1) msg_destroy(m1);
		if (m2) msg_destroy(m2);
		if (!s1 || !s2) {
			fprintf(stderr, "tcp-bpbyte: send setup failed s1=%p s2=%p errno=%d\n",
					(void *) s1, (void *) s2, errno);
			free(buf1); free(buf2); free(rd); close(cfd); tport_destroy(server);
			return 1;
		}
	}
	if (full_before < 0 || stats_value("send_queue_full=") != full_before + 1) {
		fprintf(stderr, "tcp-bpbyte: expected one byte-budget EAGAIN got %ld->%ld\n",
				full_before, stats_value("send_queue_full="));
		free(buf1); free(buf2); free(rd); close(cfd); tport_destroy(server);
		return 1;
	}
	/* With POLLOUT deferred, the peer not reading must not cause the queue
	 * to retry the rejected message in a poll loop. */
	deadline = now_ms() + 200;
	while (now_ms() < deadline) su_root_step(root, 1);
	if (stats_value("send_queue_full=") != full_before + 1) {
		fprintf(stderr, "tcp-bpbyte: POLLOUT poll loop retried rejected message (%ld)\n",
				stats_value("send_queue_full=") - full_before);
		free(buf1); free(buf2); free(rd); close(cfd); tport_destroy(server);
		return 1;
	}
	/* Drain and check exact byte ordering of both messages. */
	deadline = now_ms() + 8000;
	while (got < total && now_ms() < deadline) {
		ssize_t rn;
		su_root_step(root, 2);
		for (;;) {
			size_t want = total - got;
			if (want > 262144u) want = 262144u;
			rn = recv(cfd, rd + got, want, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			break;
		}
	}
	if (got != total ||
		memcmp(rd, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		memcmp(rd + len1 - (sizeof(tail1) - 1), tail1, sizeof(tail1) - 1) != 0 ||
		memcmp(rd + len1, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		memcmp(rd + total - (sizeof(tail2) - 1), tail2, sizeof(tail2) - 1) != 0) {
		fprintf(stderr, "tcp-bpbyte: byte-ordered delivery failed got=%zu total=%zu len1=%zu len2=%zu\n",
				got, total, len1, len2);
		free(buf1); free(buf2); free(rd); close(cfd); tport_destroy(server);
		return 1;
	}
	/* Connection must remain usable after the size-based rejection drained. */
	{
		static const char small[] =
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-bpbtfin\r\n"
			"From: <sip:bpbyte@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: bpbyte-final\r\n"
			"CSeq: 3 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n";
		msg_t *m = msg_make(sip_default_mclass(), 0, small, (ssize_t) strlen(small));
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-bpbyte: final send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(buf1); free(buf2); free(rd); close(cfd); tport_destroy(server);
			return 1;
		}
		msg_destroy(m);
		deadline = now_ms() + 3000;
		while (now_ms() < deadline) {
			ssize_t rn;
			size_t room = total + 4096 - got - 1;
			su_root_step(root, 2);
			if (!room) break;
			rn = recv(cfd, rd + got, room, MSG_DONTWAIT);
			if (rn > 0) {
				got += (size_t) rn;
				rd[got] = 0;
				if (strstr(rd + total, "Call-ID: bpbyte-final")) { ok = 1; break; }
			}
		}
	}
	free(buf1);
	free(buf2);
	free(rd);
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	if (!ok) {
		fprintf(stderr, "tcp-bpbyte: final message not delivered\n");
		return 1;
	}
	return 0;
}

static int do_tcp_oversize_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *big = NULL;
	size_t cap, pad, len;
	int cfd = -1, i, rcvbuf = 4096, closed = 0;
	long full_before, submitted_before;
	int errors_before;
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-ovrec\r\n"
		"From: <sip:oversize@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: oversize-recovery\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;

	pad = 4u * 1024u * 1024u + 4096u;
	cap = pad + 512;
	big = malloc(cap);
	if (!big) { close(cfd); tport_destroy(server); return 1; }
	{
		size_t hdr = (size_t) snprintf(big, cap,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-oversize\r\n"
			"From: <sip:oversize@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: oversize-1\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ");
		memset(big + hdr, 'z', pad);
		len = hdr + pad;
		{
			static const char ov_tail[] = "\r\nContent-Length: 0\r\n\r\n";
			memcpy(big + len, ov_tail, sizeof(ov_tail) - 1);
			len += sizeof(ov_tail) - 1;
		}
	}
	full_before = stats_value("send_queue_full=");
	submitted_before = stats_value("tx_submitted=");
	errors_before = g_srv_error_count;
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (sent != NULL || !m ||
			g_srv_error_count != errors_before + 1 ||
			g_srv_last_err != EMSGSIZE) {
			fprintf(stderr, "tcp-oversize: expected EMSGSIZE fatal, sent=%p errors=%d->%d last=%d\n",
					(void *) sent, errors_before, g_srv_error_count, g_srv_last_err);
			if (m) msg_destroy(m);
			free(big); close(cfd); tport_destroy(server);
			return 1;
		}
		msg_destroy(m);
	}
	free(big);
	/* The peer must observe the closed connection; no bytes were queued and
	 * repeated root steps must not resubmit or retry the message. */
	{
		long long deadline = now_ms() + 2000;
		while (!closed && now_ms() < deadline) {
			char tmp[64];
			ssize_t rn;
			su_root_step(root, 2);
			rn = recv(cfd, tmp, sizeof(tmp), MSG_DONTWAIT);
			if (rn == 0) closed = 1;
			else if (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) closed = 1;
		}
	}
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	if (!closed || stats_value("send_queue_full=") != full_before ||
		stats_value("tx_submitted=") != submitted_before ||
		g_srv_error_count != errors_before + 1) {
		fprintf(stderr, "tcp-oversize: unexpected state closed=%d full=%ld->%ld submitted=%ld->%ld errs=%d->%d\n",
				closed, full_before, stats_value("send_queue_full="),
				submitted_before, stats_value("tx_submitted="),
				errors_before, g_srv_error_count);
		close(cfd); tport_destroy(server);
		return 1;
	}
	close(cfd);
	/* Recovery: the server still accepts and receives on a fresh connection. */
	{
		int cfd2 = raw_tcp_connect(portbuf);
		if (cfd2 < 0) { tport_destroy(server); return 1; }
		g_srv_rx.count = 0;
		if (send(cfd2, request, strlen(request), 0) != (ssize_t) strlen(request) ||
			!step_until(root, &g_srv_rx.count, 1, 2000) ||
			!strstr(g_srv_rx.buf, "Call-ID: oversize-recovery")) {
			fprintf(stderr, "tcp-oversize: recovery connection failed count=%d\n", g_srv_rx.count);
			close(cfd2); tport_destroy(server);
			return 1;
		}
		close(cfd2);
	}
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	tport_destroy(server);
	return 0;
}

static int do_tcp_legacy_recv_fault_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], dport[16];
	int cfd = -1, i, rcvbuf = 4096, closed = 0;
	size_t got = 0, total = 0, big_len = 0, first_len = 0, small_len, hdr, pad;
	long long deadline;
	long arm_before, errors_before;
	char *big = NULL, *rd = NULL;
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-legrec\r\n"
		"From: <sip:legrec@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: legacy-recvid\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	static const char tail_a[] = "LEGACYPINGTAILA\r\nContent-Length: 0\r\n\r\n";
	static const char tail_b[] = "LEGACYPINGTAILB\r\nContent-Length: 0\r\n\r\n";
	static const char small_reply[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-legfin\r\n"
		"From: <sip:legrec@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: legacy-final\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root,
						   TPTAG_KEEPALIVE(50), TPTAG_PINGPONG(2000), TPTAG_PONG2PING(1), TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		arm_before = stats_value("arm=");
		errors_before = g_srv_error_count;
		/* Force the accepted secondary's first receive arm to fail. */
#ifdef SIPU_TEST_STANDALONE
		sipu_tport_test_fail_arm(1);
#endif
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	/* Deliver a request immediately: the sync shim receive path must process
	 * it after the failed arm switch. */
	g_srv_rx.count = 0;
	if (send(cfd, request, strlen(request), 0) != (ssize_t) strlen(request) ||
		!step_until(root, &g_srv_rx.count, 1, 3000) ||
		!strstr(g_srv_rx.buf, "Call-ID: legacy-recvid")) {
		fprintf(stderr, "tcp-legrec: sync receive failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(server); return 1;
	}
	if (arm_before < 0 || stats_value("arm=") <= arm_before) {
		fprintf(stderr, "tcp-legrec: arm failure fallback not exercised\n");
		close(cfd); tport_destroy(server); return 1;
	}
	if (make_dest(dt, dport, sizeof(dport), &g_srv_rx.from) < 0) {
		close(cfd); tport_destroy(server); return 1;
	}
	dt->tpn_proto = "tcp";
	pad = 1500000u;
	big = malloc(pad + 512);
	rd = malloc(pad * 2 + 8192);
	if (!big || !rd) {
		fprintf(stderr, "tcp-legrec: alloc failed\n");
		free(big); free(rd); close(cfd); tport_destroy(server); return 1;
	}
	/* Two large replies: the first may fit the kernel send buffer, the
	 * second keeps the shim FIFO pending while the peer is not reading. */
	for (i = 0; i < 2; i++) {
		const char *tail = i == 0 ? tail_a : tail_b;
		size_t len, tlen;
		msg_t *m;
		tport_t *sent;
		hdr = (size_t) snprintf(big, pad + 512,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-legbig%c\r\n"
			"From: <sip:legrec@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: legacy-big-%c\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ", 'A' + i, 'A' + i);
		memset(big + hdr, 'l', pad);
		len = hdr + pad;
		tlen = strlen(tail);
		memcpy(big + len, tail, tlen);
		len += tlen;
		if (i == 0) first_len = len;
		big_len += len;
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-legrec: big send %d failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			free(big); free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	free(big);
	/* CRLF keepalive while the big reply is pending: sync shim receive must
	 * enqueue PONG in the send FIFO, not write it synchronously. */
	if (send(cfd, "\r\n\r\n", 4, 0) != 4) {
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	{
		long long quiet = now_ms() + 150;
		while (now_ms() < quiet) su_root_step(root, 2);
	}
	/* Half-close while sends/PONG are still queued: EOF must defer. */
	if (shutdown(cfd, SHUT_WR) != 0) {
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	for (i = 0; i < 30; i++) su_root_step(root, 2);
	{
		msg_t *m2 = msg_make(sip_default_mclass(), 0, small_reply, (ssize_t) strlen(small_reply));
		tport_t *sent2 = m2 ? tport_tsend(server, m2, dt, TAG_END()) : NULL;
		small_len = strlen(small_reply);
		if (!sent2) {
			fprintf(stderr, "tcp-legrec: post-FIN send failed errno=%d\n", errno);
			if (m2) msg_destroy(m2);
			free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m2);
	}
	total = big_len + 2 + small_len;
	deadline = now_ms() + 6000;
	while (got < total && now_ms() < deadline && !closed) {
		ssize_t rn;
		su_root_step(root, 2);
		for (;;) {
			size_t want = total - got;
			if (want > 524288u) want = 524288u;
			rn = recv(cfd, rd + got, want, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			if (rn == 0) { closed = 1; break; }
			if (errno == EAGAIN || errno == EWOULDBLOCK) break;
			closed = 1;
			break;
		}
	}
	rd[got] = 0;
	if (got != total || rd[big_len] != '\r' || rd[big_len + 1] != '\n' ||
		memcmp(rd + first_len - (sizeof(tail_a) - 1), tail_a, sizeof(tail_a) - 1) != 0 ||
		memcmp(rd + first_len, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		memcmp(rd + big_len - (sizeof(tail_b) - 1), tail_b, sizeof(tail_b) - 1) != 0 ||
		memcmp(rd + big_len + 2, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		!strstr((char *) rd + big_len + 2, "Call-ID: legacy-final")) {
		fprintf(stderr, "tcp-legrec: legacy recv keepalive/PONG/FIN ordering failed got=%zu expected=%zu closed=%d big=%zu small=%zu\n",
				got, total, closed, big_len, small_len);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	/* Connection must eventually close after the deferred FIN is delivered. */
	deadline = now_ms() + 2000;
	while (!closed && now_ms() < deadline) {
		char tmp[16];
		ssize_t rn;
		su_root_step(root, 2);
		rn = recv(cfd, tmp, sizeof(tmp), MSG_DONTWAIT);
		if (rn == 0) closed = 1;
		else if (rn > 0) {
			fprintf(stderr, "tcp-legrec: unexpected extra bytes after deferred EOF\n");
			free(rd); close(cfd); tport_destroy(server); return 1;
		} else if (errno != EAGAIN && errno != EWOULDBLOCK) closed = 1;
	}
	if (!closed) {
		fprintf(stderr, "tcp-legrec: connection did not close after deferred FIN\n");
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	if (g_srv_error_count != errors_before) {
		fprintf(stderr, "tcp-legrec: unexpected server error count=%d\n", g_srv_error_count);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	free(rd);
	close(cfd);
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	tport_destroy(server);
	return 0;
}

static int do_tcp_fin_tpqueue_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *rd, *msg;
	size_t got = 0, cursor = 0;
	ssize_t rn;
	int cfd = -1, i, rcvbuf = 4096, matched = 0, closed = 0;
	long long deadline;
	const int nmsgs = 120;
	const size_t pad = 60000u;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;
	msg = malloc(pad + 512);
	rd = malloc(9000000);
	if (!msg || !rd) {
		free(msg); free(rd); close(cfd); tport_destroy(server); return 1;
	}
	/* 119 padded replies plus the post-FIN reply below total 120 messages:
	 * ~69 padded replies fill the 4 MiB shim FIFO, the rest wait in tport's
	 * own tp_queue (default 64 entries). */
	for (i = 0; i < nmsgs - 1; i++) {
		size_t hdr = (size_t) snprintf(msg, pad + 512,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-finq%03d\r\n"
			"From: <sip:finq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: finq-%03d\r\n"
			"CSeq: %d OPTIONS\r\n"
			"X-Pad: ", i, i, i + 1);
		size_t len, tlen;
		char tail[64];
		msg_t *m;
		tport_t *sent;
		memset(msg + hdr, 'q', pad);
		len = hdr + pad;
		tlen = (size_t) snprintf(tail, sizeof(tail), "FINQTAIL%03d\r\nContent-Length: 0\r\n\r\n", i);
		memcpy(msg + len, tail, tlen);
		len += tlen;
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-finq: send %d failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			free(msg); free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	/* Peer half-closes while both the shim FIFO and tp_queue hold accepted
	 * replies, then queues one more response after the FIN. */
	if (shutdown(cfd, SHUT_WR) != 0) {
		free(msg); free(rd); close(cfd); tport_destroy(server); return 1;
	}
	{
		static const char fin_reply[] =
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-finqfin\r\n"
			"From: <sip:finq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: finq-final\r\n"
			"CSeq: 999 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n";
		msg_t *m = msg_make(sip_default_mclass(), 0, fin_reply, (ssize_t) strlen(fin_reply));
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-finq: post-FIN send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(msg); free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	free(msg);
	deadline = now_ms() + 15000;
	while (matched < nmsgs && now_ms() < deadline) {
		su_root_step(root, 2);
		for (;;) {
			rn = recv(cfd, rd + got, 9000000 - got - 1, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			break;
		}
		rd[got] = 0;
		while (matched < nmsgs) {
			char cookie[48];
			char *pos;
			if (matched == nmsgs - 1)
				snprintf(cookie, sizeof(cookie), "Call-ID: finq-final\r\n");
			else
				snprintf(cookie, sizeof(cookie), "Call-ID: finq-%03zu\r\n", (size_t) matched);
			pos = strstr(rd + cursor, cookie);
			if (!pos) break;
			cursor = (size_t) (pos - rd) + strlen(cookie);
			matched++;
		}
	}
	if (matched != nmsgs) {
		fprintf(stderr, "tcp-finq: delivered %d/%d after FIN with tp_queue\n", matched, nmsgs);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	deadline = now_ms() + 3000;
	while (!closed && now_ms() < deadline) {
		char extra[16];
		su_root_step(root, 2);
		rn = recv(cfd, extra, sizeof(extra), MSG_DONTWAIT);
		if (rn == 0) closed = 1;
		else if (rn > 0) {
			fprintf(stderr, "tcp-finq: unexpected extra bytes after deferred EOF\n");
			free(rd); close(cfd); tport_destroy(server); return 1;
		} else if (errno != EAGAIN && errno != EWOULDBLOCK) closed = 1;
	}
	free(rd);
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	if (!closed) {
		fprintf(stderr, "tcp-finq: connection did not close after queued FIN drained\n");
		return 1;
	}
	return 0;
}

static int do_tcp_fallback_drain_test(su_root_t *root)
{
	tport_t *server, *sec = NULL;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *big = NULL, *rd = NULL;
	size_t big_len, hdr, pad = 1500000u, got = 0, total, small_len;
	short events = POLLIN;
	long destroyed_before, txerr_before;
	long long deadline;
	int cfd = -1, i, rcvbuf = 4096;
	static const char big_tail[] = "FBDRAINTAIL\r\nContent-Length: 0\r\n\r\n";
	static const char small_reply[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-fbsmall\r\n"
		"From: <sip:fbdrain@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: fbdrain-small\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;
	big = malloc(pad + 512);
	small_len = strlen(small_reply);
	rd = malloc(pad + small_len + 4096);
	if (!big || !rd) {
		free(big); free(rd); close(cfd); tport_destroy(server); return 1;
	}
	hdr = (size_t) snprintf(big, pad + 512,
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-fbbig\r\n"
		"From: <sip:fbdrain@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: fbdrain-big\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"X-Pad: ");
	memset(big + hdr, 'd', pad);
	big_len = hdr + pad;
	memcpy(big + big_len, big_tail, sizeof(big_tail) - 1);
	big_len += sizeof(big_tail) - 1;
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, big, (ssize_t) big_len);
		sec = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sec) {
			fprintf(stderr, "tcp-fbdrain: big send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(big); free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	free(big);
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, small_reply, (ssize_t) small_len);
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-fbdrain: small send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(rd); close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	destroyed_before = stats_value("states_destroyed=");
	txerr_before = stats_value("tx_errors=");
	/* Simulate an fd/port mismatch on the live tport: the state must detach
	 * and drain the queued stream FIFO through its own duplicate fd. */
	sipu_tport_on_port_register(NULL, sec, 0, &events);
	total = big_len + small_len;
	deadline = now_ms() + 8000;
	while (got < total && now_ms() < deadline) {
		ssize_t rn;
		su_root_step(root, 2);
		for (;;) {
			size_t want = total - got;
			if (want > 262144u) want = 262144u;
			rn = recv(cfd, rd + got, want, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			break;
		}
	}
	if (got != total ||
		memcmp(rd, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		memcmp(rd + big_len - (sizeof(big_tail) - 1), big_tail, sizeof(big_tail) - 1) != 0 ||
		memcmp(rd + big_len, "SIP/2.0 200 OK\r\n", 16) != 0 ||
		!strstr((char *) rd + big_len, "Call-ID: fbdrain-small")) {
		fprintf(stderr, "tcp-fbdrain: mismatch drain failed got=%zu total=%zu\n", got, total);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	if (destroyed_before < 0 || stats_value("states_destroyed=") <= destroyed_before ||
		stats_value("tx_errors=") != txerr_before) {
		fprintf(stderr, "tcp-fbdrain: state retire/error accounting wrong destroyed=%ld->%ld txerr=%ld->%ld\n",
				destroyed_before, stats_value("states_destroyed="),
				txerr_before, stats_value("tx_errors="));
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	free(rd);
	close(cfd);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	tport_destroy(server);
	return 0;
}

static int do_port_deinit_stream_queue_test(void)
{
	su_root_t *root;
	tport_t *server;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *msg, *rd;
	size_t pad = 300000u, first_len = 0, got = 0;
	long destroyed_before, txerr_before;
	long long deadline;
	int cfd = -1, i, rcvbuf = 4096, rn;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	root = su_root_create(NULL);
	if (!root) return 1;
	if (strcmp(su_root_name(root), "io_uring") != 0) {
		su_root_destroy(root);
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		su_root_destroy(root);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); su_root_destroy(root); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); su_root_destroy(root); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); su_root_destroy(root); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;
	msg = malloc(pad + 512);
	rd = malloc(pad * 2 + 4096);
	if (!msg || !rd) {
		free(msg); free(rd); close(cfd); tport_destroy(server); su_root_destroy(root);
		return 1;
	}
	/* Three accepted replies leave one send queued for async submission and
	 * two more in the shim FIFO when the port is torn down. */
	for (i = 0; i < 3; i++) {
		size_t hdr = (size_t) snprintf(msg, pad + 512,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-pdq%d\r\n"
			"From: <sip:pdq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: pdq-%d\r\n"
			"CSeq: %d OPTIONS\r\n"
			"X-Pad: ", i, i, i + 1);
		size_t len, tlen;
		char tail[64];
		msg_t *m;
		memset(msg + hdr, 'p', pad);
		len = hdr + pad;
		tlen = (size_t) snprintf(tail, sizeof(tail), "PDQTAIL%d\r\nContent-Length: 0\r\n\r\n", i);
		memcpy(msg + len, tail, tlen);
		len += tlen;
		if (i == 0) first_len = len;
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		if (!m || !tport_tsend(server, m, dt, TAG_END())) {
			fprintf(stderr, "port-deinit-stream: send %d failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			free(msg); free(rd); close(cfd); tport_destroy(server); su_root_destroy(root);
			return 1;
		}
		msg_destroy(m);
	}
	free(msg);
	/* Simulate the port-deinit handoff: states are detached/zombied while
	 * the port still executes the queued async completion.  A partial or
	 * complete zombie send must never one-shot flush the stream FIFO. */
	destroyed_before = stats_value("states_destroyed=");
	txerr_before = stats_value("tx_errors=");
	sipu_tport_on_port_deinit(su_root_task(root)->sut_port);
	deadline = now_ms() + 4000;
	while (now_ms() < deadline) {
		su_root_step(root, 2);
		for (;;) {
			rn = recv(cfd, rd + got, pad * 2 + 4096 - got - 1, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			break;
		}
		if (got >= first_len) {
			int extra;
			for (extra = 0; extra < 20; extra++) {
				su_root_step(root, 1);
				rn = recv(cfd, rd + got, pad * 2 + 4096 - got - 1, MSG_DONTWAIT);
				if (rn > 0) got += (size_t) rn;
			}
			break;
		}
	}
	rd[got] = 0;
	if (got != first_len ||
		!strstr(rd, "PDQTAIL0") ||
		strstr(rd, "PDQTAIL1") || strstr(rd, "PDQTAIL2")) {
		fprintf(stderr, "port-deinit-stream: zombie stream flush delivered %zu bytes (expected %zu)\n",
				got, first_len);
		free(rd); close(cfd); tport_destroy(server); su_root_destroy(root);
		return 1;
	}
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	if (stats_value("tx_errors=") != txerr_before + 2) {
		fprintf(stderr, "port-deinit-stream: tx error accounting wrong %ld->%ld\n",
				txerr_before, stats_value("tx_errors="));
		free(rd); close(cfd); tport_destroy(server); su_root_destroy(root);
		return 1;
	}
	free(rd);
	close(cfd);
	tport_destroy(server);
	su_root_destroy(root);
	if (destroyed_before < 0 || stats_value("states_destroyed=") <= destroyed_before) {
		fprintf(stderr, "port-deinit-stream: detached state not retired %ld->%ld\n",
				destroyed_before, stats_value("states_destroyed="));
		return 1;
	}
	(void) rn;
	return 0;
}

static int do_tcp_eof_autoreply_test(su_root_t *root)
{
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], rbuf[2048];
	int pass, i;
	static const char truncated[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-eofar\r\n"
		"From: <sip:eof@127.0.0.1>;tag=1\r\n"
		"X-Truncated: ";
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	for (pass = 0; pass < 2; pass++) {
		int cfd;
		size_t got = 0;
		int closed = 0, replied = 0;
		long arm_before = stats_value("arm=");
		long long deadline;
		struct sockaddr_in sa;
		cfd = socket(AF_INET, SOCK_STREAM, 0);
		if (cfd < 0) { tport_destroy(server); return 1; }
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
#ifdef SIPU_TEST_STANDALONE
		if (pass == 1) sipu_tport_test_fail_arm(1);
#endif
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
		for (i = 0; i < 20; i++) su_root_step(root, 2);
		g_auto_reply = 1;
		g_auto_reply_sent = 0;
		g_srv_rx.count = 0;
		if (send(cfd, truncated, strlen(truncated), 0) != (ssize_t) strlen(truncated) ||
			shutdown(cfd, SHUT_WR) != 0) {
			g_auto_reply = 0;
			close(cfd); tport_destroy(server); return 1;
		}
		deadline = now_ms() + 5000;
		while (now_ms() < deadline) {
			ssize_t rn;
			su_root_step(root, 2);
			for (;;) {
				rn = recv(cfd, rbuf + got, sizeof(rbuf) - got - 1, MSG_DONTWAIT);
				if (rn > 0) { got += (size_t) rn; continue; }
				if (rn == 0) closed = 1;
				break;
			}
			rbuf[got] = 0;
			if (strstr(rbuf, "SIP/2.0 400 Bad Request") &&
				strstr(rbuf, "Call-ID: eof-autoreply"))
				replied = 1;
			if (replied && closed) break;
		}
		g_auto_reply = 0;
		rbuf[got] = 0;
		if (!g_auto_reply_sent || g_srv_rx.count < 1 || !replied || !closed ||
			(pass == 1 && stats_value("arm=") <= arm_before)) {
			fprintf(stderr, "tcp-eofreply: pass=%d sent=%d rx=%d replied=%d closed=%d got=%zu arm=%ld->%ld\n",
					pass, g_auto_reply_sent, g_srv_rx.count, replied, closed,
					got, arm_before, stats_value("arm="));
			close(cfd); tport_destroy(server); return 1;
		}
		close(cfd);
		for (i = 0; i < 20; i++) su_root_step(root, 1);
	}
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int run_tcp_shutdown_case(su_root_t *root, int mode)
{
	tport_t *server, *sec = NULL;
	tp_name_t tpn[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char portbuf[16], hostbuf[64], dport[16];
	struct sockaddr_in lsa;
	socklen_t lsalen = sizeof(lsa);
	char *msg = NULL, *rd = NULL;
	size_t msg_len = 0, expect = 0, got = 0, pad;
	int cfd = -1, i, rcvbuf = 4096, closed = 0;
	int accepted = 0, nmsgs = 0;
	long long deadline;
	uint64_t comp_before;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "tcp"; tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1"; tpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(portbuf, sizeof(portbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(server); return 1; }
	(void) setsockopt(cfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(portbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			close(cfd); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 20; i++) su_root_step(root, 2);
	if (getsockname(cfd, (struct sockaddr *) &lsa, &lsalen) != 0 ||
		!inet_ntop(AF_INET, &lsa.sin_addr, hostbuf, sizeof(hostbuf))) {
		close(cfd); tport_destroy(server); return 1;
	}
	snprintf(dport, sizeof(dport), "%u", ntohs(lsa.sin_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tcp"; dt->tpn_host = hostbuf;
	dt->tpn_canon = hostbuf; dt->tpn_port = dport;

	if (mode == 0 || mode == 1) {
		static const char probe[] =
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-sdqprobe\r\n"
			"From: <sip:sdq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: sdq-probe\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n";
		msg_t *qm;
		msg_t *m = msg_make(sip_default_mclass(), 0, probe, (ssize_t) strlen(probe));
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-sdq: mode=%d probe send failed\n", mode);
			if (m) msg_destroy(m);
			close(cfd); tport_destroy(server); return 1;
		}
		sec = sent;
		msg_destroy(m);
		comp_before = (uint64_t) stats_value("tx_completed=");
		deadline = now_ms() + 2000;
		while (now_ms() < deadline) {
			char tmp[512];
			ssize_t rn;
			su_root_step(root, 2);
			while ((rn = recv(cfd, tmp, sizeof(tmp), MSG_DONTWAIT)) > 0) {}
			if ((uint64_t) stats_value("tx_completed=") > comp_before) break;
		}
		if ((uint64_t) stats_value("tx_completed=") <= comp_before) {
			fprintf(stderr, "tcp-sdq: mode=%d probe did not complete\n", mode);
			close(cfd); tport_destroy(server); return 1;
		}
		/* Queue one unprepared placeholder so tport_has_queued() is true
		 * while the shim FIFO is empty, then request write shutdown or
		 * close. */
		qm = msg_make(sip_default_mclass(), 0, probe, (ssize_t) strlen(probe));
		if (!qm || tport_tqueue(sec, qm, TAG_END()) != 0 || tport_queuelen(sec) != 1) {
			fprintf(stderr, "tcp-sdq: mode=%d tport_tqueue failed\n", mode);
			if (qm) msg_destroy(qm);
			close(cfd); tport_destroy(server); return 1;
		}
		msg_destroy(qm);
		tport_shutdown(sec, mode == 0 ? 1 : 2);
		if (sipu_tport_test_shut_pending(sec) != 0) {
			fprintf(stderr, "tcp-sdq: mode=%d shutdown left pending=%d with empty shim FIFO\n",
					mode, sipu_tport_test_shut_pending(sec));
			close(cfd); tport_destroy(server); return 1;
		}
		deadline = now_ms() + 2000;
		while (!closed && now_ms() < deadline) {
			char tmp[128];
			ssize_t rn;
			su_root_step(root, 2);
			rn = recv(cfd, tmp, sizeof(tmp), MSG_DONTWAIT);
			if (rn == 0) closed = 1;
			else if (rn > 0) {
				fprintf(stderr, "tcp-sdq: mode=%d unexpected data from placeholder\n", mode);
				close(cfd); tport_destroy(server); return 1;
			} else if (errno != EAGAIN && errno != EWOULDBLOCK) closed = 1;
		}
		if (!closed) {
			fprintf(stderr, "tcp-sdq: mode=%d peer did not observe prompt FIN/close\n", mode);
			close(cfd); tport_destroy(server); return 1;
		}
		close(cfd);
		tport_destroy(server);
		for (i = 0; i < 20; i++) su_root_step(root, 1);
		return 0;
	}

	if (mode == 4) {
		static const char tail[] = "SDQ4TAIL\r\nContent-Length: 0\r\n\r\n";
		msg_t *m;
		tport_t *sent;
		ssize_t rn;
		pad = 300000u;
		msg = malloc(pad + 512);
		if (!msg) { close(cfd); tport_destroy(server); return 1; }
		msg_len = (size_t) snprintf(msg, pad + 512,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-sdq4\r\n"
			"From: <sip:sdq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: sdq4-big\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ");
		memset(msg + msg_len, 'v', pad);
		msg_len += pad;
		memcpy(msg + msg_len, tail, sizeof(tail) - 1);
		msg_len += sizeof(tail) - 1;
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) msg_len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-sdq: mode=4 big send failed\n");
			if (m) msg_destroy(m);
			free(msg); close(cfd); tport_destroy(server); return 1;
		}
		sec = sent;
		msg_destroy(m);
		tport_shutdown(sec, 0);
		if (sipu_tport_test_shut_pending(sec) != 0) {
			fprintf(stderr, "tcp-sdq: mode=4 how=0 deferred behind shim FIFO\n");
			free(msg); close(cfd); tport_destroy(server); return 1;
		}
		rd = malloc(msg_len + 1024);
		if (!rd) { free(msg); close(cfd); tport_destroy(server); return 1; }
		deadline = now_ms() + 4000;
		while (got < msg_len && now_ms() < deadline) {
			su_root_step(root, 2);
			for (;;) {
				size_t want = msg_len - got;
				if (want > 262144u) want = 262144u;
				rn = recv(cfd, rd + got, want, MSG_DONTWAIT);
				if (rn > 0) { got += (size_t) rn; continue; }
				break;
			}
		}
		rd[got] = 0;
		if (got != msg_len || !strstr(rd, "SDQ4TAIL")) {
			fprintf(stderr, "tcp-sdq: mode=4 pending send did not drain got=%zu/%zu\n", got, msg_len);
			free(rd); free(msg); close(cfd); tport_destroy(server); return 1;
		}
		for (i = 0; i < 10; i++) su_root_step(root, 1);
		rn = recv(cfd, rd, 16, MSG_DONTWAIT);
		if (rn == 0) {
			fprintf(stderr, "tcp-sdq: mode=4 how=0 unexpectedly sent FIN\n");
			free(rd); free(msg); close(cfd); tport_destroy(server); return 1;
		}
		free(rd); free(msg);
		close(cfd);
		tport_destroy(server);
		for (i = 0; i < 20; i++) su_root_step(root, 1);
		return 0;
	}

	/* modes 2 and 3: shim FIFO full (4 MiB byte cap) plus messages in
	 * tport tp_queue, then shutdown-close (2) or write-half-close (1). */
	pad = 60000u;
	msg = malloc(pad + 512);
	if (!msg) { close(cfd); tport_destroy(server); return 1; }
	msg_len = (size_t) snprintf(msg, pad + 512,
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-sdq%03d\r\n"
		"From: <sip:sdq@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: sdq-%03d\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"X-Pad: ", 0, 0);
	msg_len += pad + strlen("SDQTAIL000\r\nContent-Length: 0\r\n\r\n");
	accepted = (int) ((4u * 1024u * 1024u) / msg_len);
	nmsgs = accepted + 5;
	if (accepted <= 0 || accepted >= 128 || nmsgs > 127) {
		fprintf(stderr, "tcp-sdq: mode=%d bad sizing accepted=%d len=%zu\n",
				mode, accepted, msg_len);
		free(msg); close(cfd); tport_destroy(server); return 1;
	}
	expect = (size_t)accepted * msg_len;
	rd = malloc(expect + 4096);
	if (!rd) { free(msg); close(cfd); tport_destroy(server); return 1; }
	for (i = 0; i < nmsgs; i++) {
		size_t hdr = (size_t) snprintf(msg, pad + 512,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-sdq%03d\r\n"
			"From: <sip:sdq@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: sdq-%03d\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ", i, i);
		size_t len, tlen;
		char tail[64];
		msg_t *m;
		tport_t *sent;
		memset(msg + hdr, 's', pad);
		len = hdr + pad;
		tlen = (size_t) snprintf(tail, sizeof(tail),
			"SDQTAIL%03d\r\nContent-Length: 0\r\n\r\n", i);
		memcpy(msg + len, tail, tlen);
		len += tlen;
		if (len != msg_len) {
			fprintf(stderr, "tcp-sdq: mode=%d nonconstant len %zu!=%zu at %d\n",
					mode, len, msg_len, i);
			free(rd); free(msg); close(cfd); tport_destroy(server); return 1;
		}
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tcp-sdq: mode=%d send %d failed errno=%d\n", mode, i, errno);
			if (m) msg_destroy(m);
			free(rd); free(msg); close(cfd); tport_destroy(server); return 1;
		}
		if (!sec) sec = sent;
		msg_destroy(m);
	}
	free(msg);
	if (!sec || tport_queuelen(sec) != (isize_t) (nmsgs - accepted)) {
		fprintf(stderr, "tcp-sdq: mode=%d expected %d tport queued got %ld\n",
				mode, nmsgs - accepted, (long) (sec ? tport_queuelen(sec) : -1));
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	tport_shutdown(sec, mode == 2 ? 2 : 1);
	if (sipu_tport_test_shut_pending(sec) != 1) {
		fprintf(stderr, "tcp-sdq: mode=%d expected deferred shutdown pending\n", mode);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	deadline = now_ms() + 12000;
	while ((got < expect || !closed) && now_ms() < deadline) {
		ssize_t rn;
		su_root_step(root, 2);
		for (;;) {
			size_t room = expect + 4096 - got - 1;
			if (room > 262144u) room = 262144u;
			rn = recv(cfd, rd + got, room, MSG_DONTWAIT);
			if (rn > 0) { got += (size_t) rn; continue; }
			if (rn == 0) closed = 1;
			break;
		}
	}
	rd[got] = 0;
	{
		char m0[64], ml[64], mn[64];
		snprintf(m0, sizeof(m0), "Call-ID: sdq-%03d\r\n", 0);
		snprintf(ml, sizeof(ml), "Call-ID: sdq-%03d\r\n", accepted - 1);
		snprintf(mn, sizeof(mn), "Call-ID: sdq-%03d\r\n", accepted);
		if (got != expect || !closed ||
			!strstr(rd, m0) || !strstr(rd, ml) || strstr(rd, mn)) {
			fprintf(stderr, "tcp-sdq: mode=%d drain/order failed got=%zu expect=%zu closed=%d\n",
					mode, got, expect, closed);
			free(rd); close(cfd); tport_destroy(server); return 1;
		}
	}
	if (sipu_tport_test_shut_pending(sec) == 1) {
		fprintf(stderr, "tcp-sdq: mode=%d shutdown still pending after drain\n", mode);
		free(rd); close(cfd); tport_destroy(server); return 1;
	}
	free(rd);
	close(cfd);
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	return 0;
}

static int do_tcp_shutdown_queue_test(su_root_t *root)
{
	int mode;
	for (mode = 0; mode <= 4; mode++) {
		if (run_tcp_shutdown_case(root, mode) != 0) return 1;
	}
	return 0;
}

static int do_tcp_test(su_root_t *root, int expect_managed)
{
	tport_t *server, *client;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tcp", NULL };
	char sportbuf[16], dport[16];
	long states_before, raw_states_before, rx_pkts_before, rx_bytes_before;
	size_t half_len = 0;
	tport_t *client_tp = NULL;
	int cfd = -1, i, got = 0, got_a = 0, got_b = 0;
	char rbuf[2048];
	const char *request =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-tcp1\r\n"
		"Max-Forwards: 70\r\n"
		"From: <sip:tcp@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	const char *reply =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-tcp1\r\n"
		"From: <sip:tcp@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: tcp-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	const char *raw_a =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-trawa\r\n"
		"From: <sip:rawtcp@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-raw-a\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	const char *raw_b =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-trawb\r\n"
		"From: <sip:rawtcp@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tcp-raw-b\r\n"
		"CSeq: 2 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	states_before = stats_value("states_created=");
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tcp"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		fprintf(stderr, "tcp: server bind failed\n");
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0), TAG_END()) != 0) {
		if (client) tport_destroy(client);
		tport_destroy(server);
		fprintf(stderr, "tcp: client bind failed\n");
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "tcp"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	g_srv_rx.count = 0; g_cli_rx.count = 0;
	states_before = stats_value("states_created=");
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, request, (ssize_t) strlen(request));
		client_tp = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!m || !client_tp) {
			fprintf(stderr, "tcp: client tsend failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server);
			return 1;
		}
		msg_destroy(m);
	}
	if (!tport_is_secondary(client_tp)) {
		fprintf(stderr, "tcp: client send did not use a TCP secondary\n");
		tport_destroy(client); tport_destroy(server);
		return 1;
	}
	if (!step_until(root, &g_srv_rx.count, 1, 3000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-call-1")) {
		fprintf(stderr, "tcp: server did not receive request count=%d\n", g_srv_rx.count);
		tport_destroy(client); tport_destroy(server);
		return 1;
	}
	if (expect_managed && (states_before < 0 ||
		stats_value("states_created=") != states_before + 2)) {
		fprintf(stderr, "tcp: expected connected+accepted TCP states (+2), before=%ld after=%ld\n",
				states_before, stats_value("states_created="));
		tport_destroy(client); tport_destroy(server);
		return 1;
	}
	if (make_dest(dt, dport, sizeof(dport), &g_srv_rx.from) < 0) {
		tport_destroy(client); tport_destroy(server); return 1;
	}
	dt->tpn_proto = "tcp";
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, reply, (ssize_t) strlen(reply));
		if (!m || !tport_tsend(server, m, dt, TAG_END())) {
			fprintf(stderr, "tcp: server reply failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server);
			return 1;
		}
		msg_destroy(m);
	}
	if (!step_until(root, &g_cli_rx.count, 1, 3000) ||
		!strstr(g_cli_rx.buf, "SIP/2.0 200 OK")) {
		fprintf(stderr, "tcp: client did not receive reply count=%d\n", g_cli_rx.count);
		tport_destroy(client); tport_destroy(server);
		return 1;
	}
	/* Large TCP message forces receive-side stream fragmentation. */
	{
		char *big = malloc(310000);
		const char tail[] = "TAILMARKER\r\nContent-Length: 0\r\n\r\n";
		size_t hdr, total;
		msg_t *m;
		if (!big) { tport_destroy(client); tport_destroy(server); return 1; }
		hdr = (size_t) snprintf(big, 310000,
			"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-tbig\r\n"
			"From: <sip:tcp@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>\r\n"
			"Call-ID: tcp-call-big\r\n"
			"CSeq: 2 OPTIONS\r\n"
			"X-Big: ");
		memset(big + hdr, 'a', 300000);
		total = hdr + 300000;
		memcpy(big + total, tail, sizeof(tail) - 1);
		total += sizeof(tail) - 1;
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) total);
		free(big);
		g_srv_rx.count = 0;
		if (!m || !tport_tsend(client, m, dst, TAG_END())) {
			fprintf(stderr, "tcp: big send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	if (!step_until(root, &g_srv_rx.count, 1, 3000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-call-big") ||
		!strstr(g_srv_rx.buf, "TAILMARKER") || g_srv_rx.len < 300000) {
		fprintf(stderr, "tcp: big receive failed count=%d len=%zu\n",
				g_srv_rx.count, g_srv_rx.len);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* Raw stream framing: split one SIP message across writes, then coalesce
	 * two messages in a single write. */
	raw_states_before = stats_value("states_created=");
	cfd = socket(AF_INET, SOCK_STREAM, 0);
	if (cfd < 0) { tport_destroy(client); tport_destroy(server); return 1; }
	{
		struct sockaddr_in sa;
		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t) atoi(sportbuf));
		if (connect(cfd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			fprintf(stderr, "tcp: raw connect failed errno=%d\n", errno);
			close(cfd); tport_destroy(client); tport_destroy(server);
			return 1;
		}
	}
	g_srv_rx.count = 0;
	/* TCP keepalive whitespace must be consumed without delivering a SIP
	 * message or corrupting the following message. */
	if (send(cfd, "\r\n\r\n", 4, 0) != 4) {
		close(cfd); tport_destroy(client); tport_destroy(server); return 1;
	}
	for (i = 0; i < 10; i++) su_root_step(root, 1);
	if (g_srv_rx.count != 0) {
		fprintf(stderr, "tcp: whitespace keepalive delivered count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(client); tport_destroy(server); return 1;
	}
	if (expect_managed && (raw_states_before < 0 ||
		stats_value("states_created=") != raw_states_before + 1)) {
		fprintf(stderr, "tcp: expected accepted raw TCP state (+1), before=%ld after=%ld\n",
				raw_states_before, stats_value("states_created="));
		close(cfd); tport_destroy(client); tport_destroy(server); return 1;
	}
	{
		size_t n = strlen(raw_a);
		size_t half = n / 2;
		half_len = half;
		rx_pkts_before = stats_value("rx_packets=");
		rx_bytes_before = stats_value("rx_bytes=");
		if (send(cfd, raw_a, half, 0) != (ssize_t) half) {
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
		if (expect_managed) {
			for (i = 0; i < 100 && stats_value("rx_bytes=") < rx_bytes_before + (long) half; i++)
				su_root_step(root, 2);
			if (stats_value("rx_bytes=") != rx_bytes_before + (long) half ||
				stats_value("rx_packets=") != rx_pkts_before + 1 ||
				g_srv_rx.count != 0) {
				fprintf(stderr, "tcp: first split half was not consumed as partial chunk rx=%ld/%ld pkts=%ld/%ld count=%d\n",
						rx_bytes_before, stats_value("rx_bytes="),
						rx_pkts_before, stats_value("rx_packets="), g_srv_rx.count);
				close(cfd); tport_destroy(client); tport_destroy(server); return 1;
			}
		} else {
			for (i = 0; i < 20; i++) su_root_step(root, 2);
			if (g_srv_rx.count != 0) {
				fprintf(stderr, "tcp: first split half delivered early count=%d\n", g_srv_rx.count);
				close(cfd); tport_destroy(client); tport_destroy(server); return 1;
			}
		}
		if (send(cfd, raw_a + half, n - half, 0) != (ssize_t) (n - half)) {
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	if (!step_until(root, &g_srv_rx.count, 1, 3000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-raw-a")) {
		fprintf(stderr, "tcp: split stream receive failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(client); tport_destroy(server);
		return 1;
	}
	g_srv_rx.count = 0;
	{
		char both[1024];
		int len = snprintf(both, sizeof(both), "%s%s", raw_a, raw_b);
		if (len <= 0 || len >= (int) sizeof(both) ||
			send(cfd, both, (size_t) len, 0) != len) {
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	for (i = 0; i < 200 && g_srv_rx.count < 2; i++) su_root_step(root, 2);
	if (g_srv_rx.count != 2 ||
		!strstr(g_srv_rx.first, "Call-ID: tcp-raw-a") ||
		!strstr(g_srv_rx.buf, "Call-ID: tcp-raw-b")) {
		fprintf(stderr, "tcp: coalesced stream receive failed count=%d\n", g_srv_rx.count);
		close(cfd); tport_destroy(client); tport_destroy(server);
		return 1;
	}
	/* Peer FIN (EOF) while a large accepted response is still in the shim
	 * send FIFO must not truncate/close the response. */
	if (make_dest(dt, dport, sizeof(dport), &g_srv_rx.from) < 0) {
		close(cfd); tport_destroy(client); tport_destroy(server); return 1;
	}
	dt->tpn_proto = "tcp";
	{
		char *big = malloc(310000);
		char *rd = malloc(400000);
		const char tail[] = "EOFTAIL\r\nContent-Length: 0\r\n\r\n";
		size_t hdr, total;
		msg_t *m;
		long long deadline;
		size_t got_reply = 0;
		int closed = 0;
		if (!big || !rd) {
			free(big); free(rd);
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
		hdr = (size_t) snprintf(big, 310000,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TCP 127.0.0.1;branch=z9hG4bK-teof\r\n"
			"From: <sip:rawtcp@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: tcp-eof-reply\r\n"
			"CSeq: 9 OPTIONS\r\n"
			"X-Big: ");
		memset(big + hdr, 'b', 300000);
		total = hdr + 300000;
		memcpy(big + total, tail, sizeof(tail) - 1);
		total += sizeof(tail) - 1;
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) total);
		free(big);
		if (!m || !tport_tsend(server, m, dt, TAG_END())) {
			fprintf(stderr, "tcp: eof big reply send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(rd);
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
		if (shutdown(cfd, SHUT_WR) != 0) {
			free(rd);
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
		deadline = now_ms() + 4000;
		while (got_reply < total && now_ms() < deadline && !closed) {
			ssize_t rn;
			su_root_step(root, 2);
			for (;;) {
				rn = recv(cfd, rd + got_reply, 400000 - got_reply, MSG_DONTWAIT);
				if (rn > 0) { got_reply += (size_t) rn; continue; }
				if (rn == 0) { closed = 1; break; }
				if (errno == EAGAIN || errno == EWOULDBLOCK) break;
				closed = 1;
				break;
			}
		}
		if (got_reply != total ||
			memcmp(rd + got_reply - (sizeof(tail) - 1), tail, sizeof(tail) - 1) != 0) {
			fprintf(stderr, "tcp: EOF during queued send truncated reply got=%zu expected=%zu closed=%d\n",
					got_reply, total, closed);
			free(rd);
			close(cfd); tport_destroy(client); tport_destroy(server); return 1;
		}
		free(rd);
	}
	close(cfd);
	tport_destroy(client);
	tport_destroy(server);
	for (i = 0; i < 30; i++) su_root_step(root, 1);
	(void) got; (void) got_a; (void) got_b; (void) rbuf; (void) half_len;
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
	su_root_t *troot = root;
	int own_root = 0;
	tp_name_t tn[1];
	const char *transports[] = { "udp", NULL };
	long cp_before, cs_before, sd_before;
	if (expect_managed) {
		/* A fresh io_uring port has no owner thread yet, so this bind's
		 * receive stays in the su_port pending queue until destroy exercises
		 * the pending-cancel path even with owner-thread direct submission. */
		troot = su_root_create(NULL);
		if (!troot) {
			fprintf(stderr, "teardown: root create failed\n");
			return 1;
		}
		own_root = 1;
	}
	memset(tn, 0, sizeof(tn));
	tn->tpn_proto = "udp";
	tn->tpn_host = "127.0.0.1";
	tn->tpn_canon = "127.0.0.1";
	tn->tpn_port = "0";
	tp = tport_tcreate(g_srv_stack, tp_class, troot, TAG_END());
	if (!tp || tport_tbind(tp, tn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		fprintf(stderr, "teardown: bind failed\n");
		if (own_root) su_root_destroy(troot);
		return 1;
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
		for (i = 0; i < 20; i++) su_root_step(troot, 1);
	}
	if (own_root) su_root_destroy(troot);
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
		if (!fail && do_tcp_test(root, managed) != 0) fail = 1;
		if (!fail && do_tcp_keepalive_test(root, managed) != 0) fail = 1;
		if (!fail && managed && do_tcp_keepalive_no_inject_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_backpressure_test(root, managed) != 0) fail = 1;
		if (!fail && managed && do_tcp_backpressure_byte_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_oversize_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_legacy_recv_fault_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_fin_tpqueue_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_fallback_drain_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_eof_autoreply_test(root) != 0) fail = 1;
		if (!fail && managed && do_tcp_shutdown_queue_test(root) != 0) fail = 1;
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
		if (!fail && do_port_deinit_stream_queue_test() != 0) fail = 1;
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
			!check_stat(sbuf, "tx_errors=", 0) || !check_stat(sbuf, "arm_errors=", 0) ||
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
			!check_stat(sbuf, "tx_errors=", 0) || !check_stat(sbuf, "arm_errors=", 0) ||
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
			!check_stat(sbuf, "tx_errors=", 0) || !check_stat(sbuf, "arm_errors=", 0) ||
			!check_stat(sbuf, "send_queue_full=", 0)) {
			fprintf(stderr, "FAIL disabled fallback counters\n");
			fail = 1;
		}
	} else if (epoll) {
		if (!check_stat_min(sbuf, "no_port=", 1) ||
			!check_stat(sbuf, "disabled=", 0) || !check_stat(sbuf, "version=", 0) ||
			!check_stat(sbuf, "sigcomp=", 0) || !check_stat(sbuf, "dup=", 0) ||
			!check_stat(sbuf, "arm=", 0) ||
			!check_stat(sbuf, "tx_errors=", 0) || !check_stat(sbuf, "arm_errors=", 0) ||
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
			!check_stat(sbuf, "dup=", 0) ||
			!check_stat(sbuf, "tx_errors=", 2) ||
			!check_stat(sbuf, "arm_errors=", 2) ||
			!check_stat(sbuf, "arm=", 3) ||
			!check_stat_min(sbuf, "send_queue_full=", 1) ||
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
