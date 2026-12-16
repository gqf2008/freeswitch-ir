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
 * sip_io_bench.c -- standalone UDP tport io_uring vs epoll SIP transport
 * microbenchmark (sofia-sip tport, no FreeSWITCH core).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <poll.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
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

#ifndef SIPU_TEST_STANDALONE
#define SIPU_TEST_STANDALONE
#endif
void sipu_tport_install(int prefer);
void switch_sofia_io_uring_port_install(void);
int switch_sofia_io_uring_stats(char *buf, size_t buflen);

#define BENCH_MAX_LATENCIES 1000000

static tp_stack_t *g_server_stack = (tp_stack_t *) &g_server_stack;
static const char *g_method = "OPTIONS";
static int g_stop;
static unsigned long g_error_count;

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

static int make_dest(tp_name_t dst[1], char portbuf[16], const su_sockaddr_t *from)
{
	char ip[64];
	memset(dst, 0, sizeof(*dst));
	dst->tpn_proto = "udp";
	if (from->su_family != AF_INET) return -1;
	if (!inet_ntop(AF_INET, &from->su_sin.sin_addr, ip, sizeof(ip))) return -1;
	snprintf(portbuf, 16, "%u", ntohs(from->su_port));
	dst->tpn_host = ip;
	dst->tpn_canon = ip;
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
	__atomic_add_fetch(&g_error_count, 1, __ATOMIC_RELAXED);
}

static void tpac_recv(tp_stack_t *stack, tport_t *tp, msg_t *msg,
					  tp_magic_t *magic, su_time_t received)
{
	static su_home_t home[1] = { SU_HOME_INIT(home) };
	su_addrinfo_t *ai;
	tp_name_t dt[1];
	char portbuf[16];
	const char *text;
	char *allocated = NULL;
	char callid[80], cseq[32];
	const char *p, *e;
	msg_t *reply;
	(void) magic; (void) received; (void) stack;
	if (!tp || !msg) {
		if (msg) msg_destroy(msg);
		return;
	}
	{
		size_t msg_len = 0;
		allocated = msg_as_string(home, msg, NULL, 0, &msg_len);
		if (!allocated) {
			/* Serialization failed: do not inspect length-delimited raw bytes. */
			msg_destroy(msg);
			su_home_deinit(home);
			return;
		}
		text = allocated;
	}
	callid[0] = cseq[0] = 0;
	p = text ? strstr(text, "Call-ID: bench-") : NULL;
	if (p) {
		p += strlen("Call-ID: ");
		e = strstr(p, "\r\n");
		if (e && (size_t) (e - p) < sizeof(callid)) {
			memcpy(callid, p, (size_t) (e - p));
			callid[e - p] = 0;
		}
	}
	p = text ? strstr(text, "CSeq: ") : NULL;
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
		char reply_text[1024];
		int n = snprintf(reply_text, sizeof(reply_text),
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-bench\r\n"
			"From: <sip:bench@127.0.0.1>;tag=server\r\n"
			"To: <sip:127.0.0.1>;tag=client\r\n"
			"Call-ID: %s\r\nCSeq: %s\r\nContent-Length: 0\r\n\r\n",
			callid, cseq);
		ai = msg_addrinfo(msg);
		if (n > 0 && ai && ai->ai_addrlen <= sizeof(su_sockaddr_t) &&
			make_dest(dt, portbuf, (const su_sockaddr_t *) ai->ai_addr) == 0) {
			reply = msg_make(sip_default_mclass(), 0, reply_text, (ssize_t) strlen(reply_text));
			if (reply) {
				(void) tport_tsend(tp, reply, dt, TAG_END());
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

typedef struct bench_server_shared {
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int ready;
	int sport;
} bench_server_shared_t;

static bench_server_shared_t g_shared = {
	PTHREAD_MUTEX_INITIALIZER,
	PTHREAD_COND_INITIALIZER,
	0,
	0
};

static void *server_thread(void *arg)
{
	bench_server_shared_t *shared = arg;
	su_root_t *root;
	tport_t *server;
	tp_name_t tpn[1];
	const char *transports[] = { "udp", NULL };
	int sport = 0;
	root = su_root_create(NULL);
	if (!root) goto fail;
	memset(tpn, 0, sizeof(tpn));
	tpn->tpn_proto = "udp";
	tpn->tpn_host = "127.0.0.1";
	tpn->tpn_canon = "127.0.0.1";
	tpn->tpn_port = "0";
	server = tport_tcreate(g_server_stack, tp_class, root, TAG_END());
	if (!server) {
		su_root_destroy(root);
		goto fail;
	}
	if (tport_tbind(server, tpn, transports, TPTAG_SERVER(1), TAG_END()) != 0) {
		tport_destroy(server);
		su_root_destroy(root);
		goto fail;
	}
	sport = atoi(tport_name(tport_primaries(server))->tpn_port);
	fprintf(stderr, "server bound 127.0.0.1:%d root=%s\n", sport, su_root_name(root));
	pthread_mutex_lock(&shared->lock);
	shared->sport = sport;
	shared->ready = 1;
	pthread_cond_signal(&shared->cond);
	pthread_mutex_unlock(&shared->lock);
	while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) su_root_step(root, 1);
	tport_destroy(server);
	su_root_destroy(root);
	return NULL;
fail:
	pthread_mutex_lock(&shared->lock);
	shared->ready = -1;
	pthread_cond_signal(&shared->cond);
	pthread_mutex_unlock(&shared->lock);
	return NULL;
}

static int cmp_double(const void *a, const void *b)
{
	double da = *(const double *) a, db = *(const double *) b;
	return da < db ? -1 : da > db ? 1 : 0;
}

static int stat_ull(const char *buf, const char *key, unsigned long long expected)
{
	const char *p = strstr(buf, key);
	if (!p) return 0;
	return strtoull(p + strlen(key), NULL, 10) == expected;
}

static int run_client(int cfd, unsigned total, unsigned warm, unsigned window,
					  const char *mode, pthread_t th, int epoll)
{
	uint64_t *sent = calloc(total, sizeof(*sent));
	double *lat = calloc(total - warm, sizeof(*lat));
	unsigned char *seen = calloc(total, 1);
	unsigned next_send = 0, completed = 0, measured = 0;
	int started = 0;
	unsigned timeouts = 0;
	uint64_t start = 0, last_progress, last_reply_us = 0;
	struct rusage r0, r1;
	int rc = 1;
	if (!sent || !lat || !seen) {
		fprintf(stderr, "alloc failure\n");
		free(sent); free(lat); free(seen);
		return 1;
	}
	last_progress = mono_us();
	for (;;) {
		uint64_t now;
		int progress = 0;
		if (!started && completed >= warm) {
			/* Warmup and measured traffic have a clean boundary: no measured
			 * request is sent before r0/start is captured. */
			start = mono_us();
			if (getrusage(RUSAGE_SELF, &r0) != 0) goto out;
			started = 1;
		}
		now = mono_us();
		while (next_send < (started ? total : warm) && next_send - completed < window) {
			char req[1024];
			int n = snprintf(req, sizeof(req),
				"%s sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/UDP 127.0.0.1;branch=z9hG4bK-bench\r\n"
				"Max-Forwards: 70\r\n"
				"From: <sip:bench@127.0.0.1>;tag=client\r\n"
				"To: <sip:127.0.0.1>\r\n"
				"Call-ID: bench-%u\r\n"
				"CSeq: %u %s\r\n"
				"Contact: <sip:bench@127.0.0.1>\r\n"
				"Content-Length: 0\r\n\r\n",
				g_method, next_send, next_send + 1, g_method);
			ssize_t wr;
			if (n <= 0) goto out;
			sent[next_send] = now;
			wr = send(cfd, req, (size_t) n, MSG_DONTWAIT);
			if (wr != n) {
				if (wr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
				fprintf(stderr, "send failed id=%u errno=%d\n", next_send, errno);
				goto out;
			}
			next_send++;
			progress = 1;
			now = mono_us();
		}
		for (;;) {
			char buf[4096];
			ssize_t nr = recv(cfd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
			char *p, *end;
			unsigned id;
			if (nr < 0) break;
			buf[nr] = 0;
			p = strstr(buf, "Call-ID: bench-");
			if (!p) continue;
			id = (unsigned) strtoul(p + strlen("Call-ID: bench-"), &end, 10);
			if (id >= total || seen[id]) continue;
			seen[id] = 1;
			completed++;
			if (id >= warm) {
				lat[id - warm] = (double) (mono_us() - sent[id]) / 1000.0;
				measured++;
			}
			progress = 1;
		}
		if (completed == total) break;
		if (progress) last_progress = mono_us();
		if (mono_us() - last_progress > 5000000ULL) {
			fprintf(stderr, "timeout completed=%u/%u errors=%lu\n", completed, total, __atomic_load_n(&g_error_count, __ATOMIC_RELAXED));
			goto out;
		}
		if (!progress) {
			struct pollfd pfd;
			pfd.fd = cfd;
			pfd.events = POLLIN;
			(void) poll(&pfd, 1, 1);
			timeouts++;
			if (timeouts > 10000000) goto out;
		}
	}
	last_reply_us = mono_us();
	rc = 0;
out:
	if (!epoll) {
		char stats[8192];
		int nstats = switch_sofia_io_uring_stats(stats, sizeof(stats));
		if (nstats > 0) {
			const char *fallback;
			stats[nstats < (int) sizeof(stats) - 1 ? nstats : (int) sizeof(stats) - 1] = 0;
			fputs(stats, stderr);
			fallback = strstr(stats, "fallback:");
			if (!strstr(stats, "packet_io: enabled=1 installed=1") ||
				!fallback || strstr(fallback, "dup=") == NULL ||
				strstr(fallback, "no_port=") == NULL ||
				strstr(stats, "arm_errors=0") == NULL ||
				strstr(stats, "submit_errors=0") == NULL ||
				strstr(stats, "rx_errors=0") == NULL ||
				strstr(stats, "tx_errors=0") == NULL ||
				strstr(stats, "send_queue_full=0") == NULL ||
				!stat_ull(stats, "rx_packets=", total) ||
				!stat_ull(stats, "tx_submitted=", total) ||
				!stat_ull(stats, "tx_completed=", total) ||
				strstr(fallback, "no_port=0") == NULL ||
				strstr(fallback, "dup=0") == NULL ||
				strstr(fallback, "arm=0") == NULL ||
				strstr(fallback, "sigcomp=0") == NULL ||
				strstr(fallback, "version=0") == NULL ||
				strstr(fallback, "disabled=0") == NULL) {
				fprintf(stderr, "FAIL packet io_uring stats/fallback state\n");
				rc = 1;
			}
		} else {
			fprintf(stderr, "FAIL packet io_uring stats unavailable\n");
			rc = 1;
		}
	}
	/* Join the server before r1 so the final CPU sample includes full
	 * callback/tport/root retirement; throughput uses the final reply time. */
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	pthread_join(th, NULL);
	if (rc == 0 && (!started || measured == 0)) rc = 1;
	if (rc == 0) {
		double wall = (double) (last_reply_us - start) / 1e6;
		double cpu;
		if (getrusage(RUSAGE_SELF, &r1) != 0) rc = 1;
		if (wall <= 0.0 || measured == 0) rc = 1;
		if (!rc) {
			cpu = cpu_sec(&r1) - cpu_sec(&r0);
			qsort(lat, measured, sizeof(lat[0]), cmp_double);
			printf("{\"mode\":\"%s\",\"method\":\"%s\",\"requests\":%u,"
				   "\"wall_s\":%.6f,\"transactions_per_sec\":%.3f,"
				   "\"cpu_us_per_request\":%.4f,\"cpu_ms_per_1000\":%.4f,"
				   "\"p50_us\":%.2f,\"p99_us\":%.2f,\"p999_us\":%.2f,"
				   "\"timeouts\":%u}\n",
				   mode, g_method, measured, wall,
				   (double) measured / wall, cpu * 1e6 / measured,
				   cpu * 1e3 / measured * 1000.0,
				   lat[(measured - 1) / 2] * 1000.0,
				   lat[(measured * 99) / 100] * 1000.0,
				   lat[(measured * 999) / 1000] * 1000.0,
				   timeouts);
			fflush(stdout);
		}
	}
	free(sent); free(lat); free(seen);
	return rc;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "uring";
	pthread_t th;
	int th_started = 0;
	int cfd = -1, rc = 1;
	unsigned total = 21000, warm = 1000, window = 64;
	struct sockaddr_in dst, caddr;
	socklen_t caddrlen = sizeof(caddr);
	int epoll = strcmp(mode, "epoll") == 0;
	const char *log_mode = epoll ? "epoll" : "uring";

	if (argc > 2 && !strcmp(argv[2], "INVITE")) g_method = "INVITE";
	if (argc > 3) total = (unsigned) strtoul(argv[3], NULL, 10) + warm;
	if (total <= warm + 1 || total > BENCH_MAX_LATENCIES) {
		fprintf(stderr, "usage: %s [uring|epoll] [OPTIONS|INVITE] [measured<=999000] [window]\n", argv[0]);
		return 2;
	}
	if (argc > 4) window = (unsigned) strtoul(argv[4], NULL, 10);
	if (!window || window > 4096) return 2;
	if (epoll) {
		/* Deliberately do not install shim vtables in epoll mode: this is the
		 * unmodified sofia-sip legacy poll transport control. */
		setenv("SU_PORT", "epoll", 1);
	} else {
		setenv("FS_SIP_IO_URING_PACKET", "on", 1);
		switch_sofia_io_uring_port_install();
	}
	if (pthread_create(&th, NULL, server_thread, &g_shared) != 0) {
		perror("pthread_create");
		return 2;
	}
	th_started = 1;
	pthread_mutex_lock(&g_shared.lock);
	while (g_shared.ready == 0) pthread_cond_wait(&g_shared.cond, &g_shared.lock);
	if (g_shared.ready < 0) rc = 2;
	pthread_mutex_unlock(&g_shared.lock);
	if (rc == 2) goto out;
	cfd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (cfd < 0) { perror("socket"); goto out; }
	memset(&caddr, 0, sizeof(caddr));
	caddr.sin_family = AF_INET;
	caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	caddr.sin_port = 0;
	if (bind(cfd, (struct sockaddr *) &caddr, sizeof(caddr)) != 0) { perror("bind"); goto out; }
	if (getsockname(cfd, (struct sockaddr *) &caddr, &caddrlen) != 0) goto out;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	dst.sin_port = htons((uint16_t) g_shared.sport);
	if (connect(cfd, (struct sockaddr *) &dst, sizeof(dst)) != 0) { perror("connect"); goto out; }
	rc = run_client(cfd, total, warm, window, log_mode, th, epoll);
	th_started = 0;
out:
	__atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
	if (th_started) pthread_join(th, NULL);
	if (cfd >= 0) close(cfd);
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
