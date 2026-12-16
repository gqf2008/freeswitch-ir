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
 * sip_io_bench_stream.c -- standalone TCP/TLS tport io_uring vs epoll
 * microbenchmark (sofia-sip tport, no FreeSWITCH core).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/stat.h>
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

#include "tls_fixture_pem.h"

int sipu_tport_install(int enabled);
void switch_sofia_io_uring_port_install(void);
int switch_sofia_io_uring_stats(char *buf, size_t buflen);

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

#define MAX_LATENCIES 1000000
static int srv_stack_marker, cli_stack_marker;
static tp_stack_t *g_srv_stack = (tp_stack_t *) &srv_stack_marker;
static tp_stack_t *g_cli_stack = (tp_stack_t *) &cli_stack_marker;
static const char *g_method = "OPTIONS";
static const char *g_proto = "tcp";
static int g_errors;

static uint64_t mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000ULL + (uint64_t) ts.tv_nsec / 1000ULL;
}

static double cpu_sec(const struct rusage *r)
{
	return (double) r->ru_utime.tv_sec + (double) r->ru_utime.tv_usec / 1e6 +
		(double) r->ru_stime.tv_sec + (double) r->ru_stime.tv_usec / 1e6;
}

static int write_file(const char *path, const char *data)
{
	FILE *f = fopen(path, "wb");
	if (!f) return -1;
	fputs(data, f);
	fclose(f);
	return 0;
}

static void remove_cert_dir(const char *dir)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/tls.pem", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/tls_seed.dat", dir);
	unlink(path);
	rmdir(dir);
}

static int make_cert_dir(char *dir, size_t dirsz)
{
	char path[512];
	snprintf(dir, dirsz, "/tmp/sip_tls_bench_XXXXXX");
	if (!mkdtemp(dir)) return -1;
	snprintf(path, sizeof(path), "%s/tls.pem", dir);
	if (write_file(path, tls_fixture_pem) != 0) return -1;
	snprintf(path, sizeof(path), "%s/tls_seed.dat", dir);
	if (write_file(path, "seed\n") != 0) return -1;
	return 0;
}

static int make_dest(tp_name_t dst[1], char *portbuf, size_t portbufsz,
					 char *ipbuf, size_t ipbufsz, const su_sockaddr_t *from)
{
	memset(dst, 0, sizeof(*dst));
	dst->tpn_proto = g_proto;
	if (from->su_family != AF_INET) return -1;
	if (!inet_ntop(AF_INET, &from->su_sin.sin_addr, ipbuf, (socklen_t) ipbufsz)) return -1;
	snprintf(portbuf, portbufsz, "%u", ntohs(from->su_port));
	dst->tpn_host = ipbuf;
	dst->tpn_canon = ipbuf;
	dst->tpn_port = portbuf;
	return 0;
}

static msg_t *tpac_alloc(tp_stack_t *stack, int flags, char const data[], usize_t size,
						 tport_t const *tp, tp_client_t *client)
{
	msg_t *msg;
	(void) stack; (void) data; (void) size; (void) tp; (void) client;
	msg = msg_create(sip_default_mclass(), flags);
	if (msg) msg_maxsize(msg, 4 * 1024 * 1024);
	return msg;
}

static void tpac_error(tp_stack_t *stack, tport_t *tp, int errcode, char const *remote)
{
	(void) stack; (void) tp; (void) remote; (void) errcode;
	g_errors++;
}

static uint64_t *g_sent;
static double *g_lat;
static unsigned char *g_seen;
static unsigned g_total, g_warm, g_completed, g_measured;

static void tpac_recv(tp_stack_t *stack, tport_t *tp, msg_t *msg,
					  tp_magic_t *magic, su_time_t received)
{
	su_home_t home[1] = { SU_HOME_INIT(home) };
	const char *text, *p, *e;
	size_t msg_len = 0;
	char callid[80], cseq[32];
	char *allocated;
	(void) magic; (void) received;
	if (!msg) return;
	allocated = msg_as_string(home, msg, NULL, 0, &msg_len);
	if (!allocated) {
		msg_destroy(msg);
		su_home_deinit(home);
		return;
	}
	text = allocated;
	if (stack == g_cli_stack) {
		unsigned id;
		p = strstr(text, "Call-ID: bench-");
		if (p) {
			id = (unsigned) strtoul(p + strlen("Call-ID: bench-"), NULL, 10);
			if (id < g_total && !g_seen[id]) {
				g_seen[id] = 1;
				g_completed++;
				if (id >= g_warm) {
					g_lat[id - g_warm] = (double) (mono_us() - g_sent[id]) / 1000.0;
					g_measured++;
				}
			}
		}
		msg_destroy(msg);
		su_home_deinit(home);
		return;
	}
	callid[0] = cseq[0] = 0;
	p = strstr(text, "Call-ID: ");
	if (p) {
		p += strlen("Call-ID: ");
		e = strstr(p, "\r\n");
		if (e && (size_t) (e - p) < sizeof(callid)) {
			memcpy(callid, p, (size_t) (e - p));
			callid[e - p] = 0;
		}
	}
	p = strstr(text, "CSeq: ");
	if (p) {
		p += strlen("CSeq: ");
		e = strstr(p, "\r\n");
		if (e && (size_t) (e - p) < sizeof(cseq)) {
			memcpy(cseq, p, (size_t) (e - p));
			cseq[e - p] = 0;
		}
	}
	if (!callid[0]) snprintf(callid, sizeof(callid), "unknown");
	if (!cseq[0]) snprintf(cseq, sizeof(cseq), "1 %s", g_method);
	{
		su_addrinfo_t *ai = msg_addrinfo(msg);
		tp_name_t dt[1];
		char dport[16], dip[64];
		char reply_text[1024];
		int n = snprintf(reply_text, sizeof(reply_text),
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/%s 127.0.0.1;branch=z9hG4bK-bench\r\n"
			"From: <sip:bench@127.0.0.1>;tag=server\r\n"
			"To: <sip:127.0.0.1>;tag=client\r\n"
			"Call-ID: %s\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n",
			!strcmp(g_proto, "tls") ? "TLS" : "TCP", callid, cseq);
		if (n > 0 && ai && ai->ai_addrlen <= sizeof(su_sockaddr_t) &&
			make_dest(dt, dport, sizeof(dport), dip, sizeof(dip),
					  (const su_sockaddr_t *) ai->ai_addr) == 0) {
			msg_t *reply = msg_make(sip_default_mclass(), 0, reply_text, (ssize_t) strlen(reply_text));
			if (reply) {
				if (!tport_tsend(tp, reply, dt, TAG_END())) g_errors++;
				msg_destroy(reply);
			}
		}
	}
	msg_destroy(msg);
	su_home_deinit(home);
}

static tp_stack_class_t tp_class[1] = {{
	sizeof(tp_class),
	tpac_recv,
	tpac_error,
	tpac_alloc,
	NULL
}};

static int cmp_double(const void *a, const void *b)
{
	double da = *(const double *) a, db = *(const double *) b;
	return da < db ? -1 : da > db ? 1 : 0;
}

static int stat_get(const char *buf, const char *key, unsigned long long *out)
{
	const char *p = strstr(buf, key);
	if (!p) return 0;
	*out = strtoull(p + strlen(key), NULL, 10);
	return 1;
}

static int bind_tp(tport_t *tp, tp_name_t *tpn, const char **transports,
				   int is_server, const char *certdir)
{
	if (is_server) {
		if (certdir) return tport_tbind(tp, tpn, transports, TPTAG_SERVER(1),
									TPTAG_CERTIFICATE(certdir), TAG_END());
		return tport_tbind(tp, tpn, transports, TPTAG_SERVER(1), TAG_END());
	}
	if (certdir) return tport_tbind(tp, tpn, transports, TPTAG_SERVER(0),
								TPTAG_CERTIFICATE(certdir), TAG_END());
	return tport_tbind(tp, tpn, transports, TPTAG_SERVER(0), TAG_END());
}

static int run_bench(su_root_t *root, tport_t *server, tport_t *client,
					 const char *mode, unsigned window)
{
	tp_name_t dst[1];
	char sportbuf[16];
	unsigned next_send = 0;
	int started = 0, rc = 1;
	uint64_t start = 0, last_progress, last_reply_us = 0;
	unsigned last_completed = 0;
	struct rusage r0, r1;
	int final_errors = 0;
	last_progress = mono_us();
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = g_proto;
	dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1";
	dst->tpn_port = sportbuf;
	for (;;) {
		if (g_completed != last_completed) {
			last_completed = g_completed;
			last_progress = mono_us();
		}
		if (!started && g_completed >= g_warm) {
			start = mono_us();
			if (getrusage(RUSAGE_SELF, &r0) != 0) goto out;
			started = 1;
		}
		while (next_send < (started ? g_total : g_warm) &&
			   next_send - g_completed < window) {
			char req[1024];
			int n = snprintf(req, sizeof(req),
				"%s sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/%s 127.0.0.1;branch=z9hG4bK-bench\r\n"
				"Max-Forwards: 70\r\n"
				"From: <sip:bench@127.0.0.1>;tag=client\r\n"
				"To: <sip:127.0.0.1>\r\n"
				"Call-ID: bench-%u\r\n"
				"CSeq: %u %s\r\n"
				"Contact: <sip:bench@127.0.0.1>\r\n"
				"Content-Length: 0\r\n\r\n",
				g_method, !strcmp(g_proto, "tls") ? "TLS" : "TCP",
				next_send, next_send + 1, g_method);
			msg_t *msg;
			tport_t *sent;
			if (n <= 0) goto out;
			g_sent[next_send] = mono_us();
			msg = msg_make(sip_default_mclass(), 0, req, (ssize_t) n);
			if (!msg) goto out;
			sent = tport_tsend(client, msg, dst, TAG_END());
			msg_destroy(msg);
			if (!sent) {
				fprintf(stderr, "tport_tsend failed id=%u errno=%d\n", next_send, errno);
				goto out;
			}
			next_send++;
			last_progress = mono_us();
			su_root_step(root, 1);
		}
		if (g_completed >= g_total) break;
		if (mono_us() - last_progress > 5000000ULL) {
			fprintf(stderr, "timeout completed=%u/%u errors=%d\n", g_completed, g_total, g_errors);
			goto out;
		}
		su_root_step(root, 1);
	}
	last_reply_us = mono_us();
	final_errors = g_errors;
	rc = 0;
out:
	tport_destroy(client);
	tport_destroy(server);
	{
		int i;
		for (i = 0; i < 20; i++) su_root_step(root, 1);
	}
	su_root_destroy(root);
	if (getrusage(RUSAGE_SELF, &r1) != 0) rc = 1;
	if (final_errors != 0 || g_errors != 0) {
		fprintf(stderr, "FAIL tport callback errors: after_reply=%d total=%d\n", final_errors, g_errors);
		rc = 1;
	}
	if (strcmp(mode, "epoll") != 0) {
		char stats[8192];
		int nstats = switch_sofia_io_uring_stats(stats, sizeof(stats));
		if (nstats <= 0) {
			fprintf(stderr, "FAIL packet io_uring stats unavailable\n");
			rc = 1;
		} else {
			const char *fallback;
			unsigned long long rx_packets = 0, tx_submitted = 0, tx_completed = 0, tx_sync = 0;
			unsigned long long handshakes = 0, ssl_read_calls = 0, ssl_write_calls = 0;
			unsigned long long rx_plain = 0, tx_plain = 0, raw_rx = 0, raw_tx = 0;
			int ok = 1;
			stats[nstats < (int) sizeof(stats) - 1 ? nstats : (int) sizeof(stats) - 1] = 0;
			fputs(stats, stderr);
			fallback = strstr(stats, "fallback:");
			ok = ok && strstr(stats, "packet_io: enabled=1 installed=1") != NULL;
			ok = ok && fallback != NULL &&
				strstr(fallback, "disabled=0") && strstr(fallback, "version=0") &&
				strstr(fallback, "sigcomp=0") && strstr(fallback, "no_port=0") &&
				strstr(fallback, "dup=0") && strstr(fallback, "arm=0");
			ok = ok && strstr(stats, "rx_errors=0") && strstr(stats, "tx_errors=0") &&
				strstr(stats, "arm_errors=0") && strstr(stats, "submit_errors=0") &&
				strstr(stats, "send_queue_full=0");
			ok = ok && stat_get(stats, "rx_packets=", &rx_packets) &&
				stat_get(stats, "tx_submitted=", &tx_submitted) &&
				stat_get(stats, "tx_completed=", &tx_completed) &&
				stat_get(stats, "tx_sync=", &tx_sync);
			/* Direct sends and io_uring submissions together account for every
			 * request/reply.  rx_packets is a receive-batch counter. */
			ok = ok && rx_packets > 0 && tx_completed == tx_submitted &&
				tx_sync + tx_submitted == 2ULL * g_total;
			if (!strcmp(g_proto, "tls")) {
				ok = ok && rx_packets > 0;
				ok = ok && stat_get(stats, "tls: handshakes=", &handshakes) && handshakes >= 2;
				ok = ok && stat_get(stats, "ssl_read_calls=", &ssl_read_calls) && ssl_read_calls > 0;
				ok = ok && stat_get(stats, "ssl_write_calls=", &ssl_write_calls) && ssl_write_calls > 0;
				ok = ok && stat_get(stats, "tls: rx_plain_bytes=", &rx_plain) &&
					rx_plain > 0 && stat_get(stats, "tx_plain_bytes=", &tx_plain) && tx_plain > 0;
				ok = ok && stat_get(stats, "raw_rx_bytes=", &raw_rx) && raw_rx > 0 &&
					stat_get(stats, "raw_tx_bytes=", &raw_tx) && raw_tx > 0;
				ok = ok && strstr(stats, "tls: fallback_activate=0 fallback_missing=0 errors=0 off_thread=0") != NULL;
			}
			if (!ok) {
				fprintf(stderr, "FAIL packet io_uring stats/fallback state\n");
				rc = 1;
			}
		}
	}
	if (rc == 0) {
		if (!started || g_measured == 0 || last_reply_us <= start) rc = 1;
	}
	if (rc == 0) {
		double wall = (double) (last_reply_us - start) / 1e6;
		double cpu = cpu_sec(&r1) - cpu_sec(&r0);
		qsort(g_lat, g_measured, sizeof(g_lat[0]), cmp_double);
		printf("{\"mode\":\"%s\",\"proto\":\"%s\",\"method\":\"%s\",\"requests\":%u,"
			   "\"wall_s\":%.6f,\"transactions_per_sec\":%.3f,"
			   "\"cpu_us_per_request\":%.4f,\"cpu_ms_per_1000\":%.4f,"
			   "\"p50_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f}\n",
			   mode, g_proto, g_method, g_measured, wall,
			   (double) g_measured / wall, cpu * 1e6 / g_measured,
			   cpu * 1e3 / g_measured * 1000.0,
			   g_lat[(g_measured - 1) / 2] * 1000.0,
			   g_lat[(g_measured * 99) / 100] * 1000.0,
			   g_lat[(g_measured * 999) / 1000] * 1000.0);
		fflush(stdout);
	}
	return rc;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "uring";
	su_root_t *root;
	tport_t *server, *client;
	tp_name_t stpn[1], ctpn[1];
	const char *transports[2];
	char certdir[256];
	int have_cert = 0;
	unsigned warm = 1000, window = 64;
	struct rusage r1;
	int root_owned = 0;
	int epoll = strcmp(mode, "epoll") == 0;
	int rc = 1;
	if (argc > 2 && !strcmp(argv[2], "tls")) g_proto = "tls";
	if (argc > 3 && !strcmp(argv[3], "INVITE")) g_method = "INVITE";
	if (argc > 4) window = (unsigned) strtoul(argv[4], NULL, 10);
	if (!window || window > 4096) return 2;
	if (argc > 5) g_total = (unsigned) strtoul(argv[5], NULL, 10) + warm;
	else g_total = 21000;
	if (g_total <= warm + 1 || g_total > MAX_LATENCIES) return 2;
	g_warm = warm;
	g_sent = calloc(g_total, sizeof(*g_sent));
	g_lat = calloc(g_total - warm, sizeof(*g_lat));
	g_seen = calloc(g_total, 1);
	if (!g_sent || !g_lat || !g_seen) return 2;
	transports[0] = g_proto;
	transports[1] = NULL;
	if (!strcmp(g_proto, "tls")) {
		if (make_cert_dir(certdir, sizeof(certdir)) != 0) {
			fprintf(stderr, "make_cert_dir failed\n");
			goto out_mem;
		}
		have_cert = 1;
	}
	if (epoll) {
		setenv("SU_PORT", "epoll", 1);
	} else {
		setenv("FS_SIP_IO_URING_PACKET", "on", 1);
		switch_sofia_io_uring_port_install();
	}
	root = su_root_create(NULL);
	if (!root) { fprintf(stderr, "su_root_create failed\n"); goto out_cert; }
	root_owned = 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = g_proto;
	stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1";
	stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server) { fprintf(stderr, "server tcreate failed\n"); goto out_root; }
	if (bind_tp(server, stpn, transports, 1, have_cert ? certdir : NULL) != 0) {
		fprintf(stderr, "server bind failed: %s\n", strerror(errno));
		tport_destroy(server);
		goto out_root;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client) { fprintf(stderr, "client tcreate failed\n"); tport_destroy(server); goto out_root; }
	if (bind_tp(client, ctpn, transports, 0, have_cert ? certdir : NULL) != 0) {
		fprintf(stderr, "client bind failed: %s\n", strerror(errno));
		tport_destroy(client);
		tport_destroy(server);
		goto out_root;
	}
	rc = run_bench(root, server, client, epoll ? "epoll" : "uring", window);
	root_owned = 0;
out_root:
	if (root_owned) su_root_destroy(root);
out_cert:
	if (have_cert) remove_cert_dir(certdir);
out_mem:
	free(g_sent); free(g_lat); free(g_seen);
	(void) r1;
	return rc;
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
