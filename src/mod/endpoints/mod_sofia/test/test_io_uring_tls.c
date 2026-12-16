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
 * test_io_uring_tls.c -- standalone Linux smoke test for the TLS tport
 * io_uring shim.  It links directly against libsofia-sip-ua and the shim
 * sources, so it exercises the real io_uring ring without FreeSWITCH core.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <pthread.h>
#include <poll.h>
#include <linux/io_uring.h>
#include <time.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "switch.h"

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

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

int switch_sofia_io_uring_stats(char *buf, size_t buflen);
int switch_sofia_io_uring_can_unload(void);
void sipu_tport_install(int enabled);
void switch_sofia_io_uring_port_install(void);
int sipu_tport_test_tls_fail_activate(int count);
void sipu_tport_test_tls_set_off_thread_abort(int enabled);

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

/* Strong anchors force TLS-enabled static archive members to extract; the
 * shim resolves the same OpenSSL symbols through weak/dlsym pointers. */
static volatile void *g_anchor_0, *g_anchor_1, *g_anchor_2, *g_anchor_3;
static volatile void *g_anchor_4, *g_anchor_5, *g_anchor_6, *g_anchor_7;
static volatile void *g_anchor_8, *g_anchor_9, *g_anchor_10, *g_anchor_11;
static volatile void *g_anchor_12, *g_anchor_13, *g_anchor_14, *g_anchor_15;
static volatile void *g_anchor_16, *g_anchor_17;
extern void sipu_tport_test_tls_inject(int op, int kind, int count);
extern void sipu_tport_test_tls_mark_read_shut(tport_t *tp);
extern void sipu_tport_test_sync_inject(int kind, int count, size_t bytes);
extern void sipu_tport_test_disable_sync_send(int disabled);
__attribute__((weak)) void *tport_wss_create_ssl_ctx(const char *dir)
{
	(void) dir;
	return NULL;
}
static void force_openssl_links(void)
{
	const BIO_METHOD *(*p0)(void) = BIO_s_mem;
	BIO *(*p1)(const BIO_METHOD *) = BIO_new;
	int (*p2)(BIO *) = BIO_free;
	int (*p3)(BIO *, void *, int) = BIO_read;
	int (*p4)(BIO *, const void *, int) = BIO_write;
	long (*p5)(BIO *, int, long, void *) = BIO_ctrl;
	void (*p6)(SSL *, BIO *, BIO *) = SSL_set_bio;
	int (*p7)(SSL *, void *, int) = SSL_read;
	int (*p8)(SSL *, const void *, int) = SSL_write;
	int (*p9)(const SSL *, int) = SSL_get_error;
	int (*p10)(const SSL *) = SSL_pending;
	int (*p11)(SSL *) = SSL_shutdown;
	int (*p12)(const SSL *) = SSL_get_shutdown;
	int (*p13)(const SSL *) = SSL_is_init_finished;
	void (*p14)(SSL *) = SSL_free;
	void (*p15)(SSL_CTX *) = SSL_CTX_free;
	int (*p16)(SSL_CTX *) = SSL_CTX_up_ref;
	void (*p17)(void) = ERR_clear_error;
	g_anchor_0 = (void *) (uintptr_t) p0;
	g_anchor_1 = (void *) (uintptr_t) p1;
	g_anchor_2 = (void *) (uintptr_t) p2;
	g_anchor_3 = (void *) (uintptr_t) p3;
	g_anchor_4 = (void *) (uintptr_t) p4;
	g_anchor_5 = (void *) (uintptr_t) p5;
	g_anchor_6 = (void *) (uintptr_t) p6;
	g_anchor_7 = (void *) (uintptr_t) p7;
	g_anchor_8 = (void *) (uintptr_t) p8;
	g_anchor_9 = (void *) (uintptr_t) p9;
	g_anchor_10 = (void *) (uintptr_t) p10;
	g_anchor_11 = (void *) (uintptr_t) p11;
	g_anchor_12 = (void *) (uintptr_t) p12;
	g_anchor_13 = (void *) (uintptr_t) p13;
	g_anchor_14 = (void *) (uintptr_t) p14;
	g_anchor_15 = (void *) (uintptr_t) p15;
	g_anchor_16 = (void *) (uintptr_t) p16;
	g_anchor_17 = (void *) (uintptr_t) p17;
}

#define TLS_STATIC_ASSERT(name, expr) typedef char tls_static_assert_##name[(expr) ? 1 : -1]
TLS_STATIC_ASSERT(bio_pending, BIO_CTRL_PENDING == 10);
TLS_STATIC_ASSERT(bio_eof_return, BIO_C_SET_BUF_MEM_EOF_RETURN == 130);
TLS_STATIC_ASSERT(want_read, SSL_ERROR_WANT_READ == 2);
TLS_STATIC_ASSERT(want_write, SSL_ERROR_WANT_WRITE == 3);
TLS_STATIC_ASSERT(zero_return, SSL_ERROR_ZERO_RETURN == 6);

#include "tls_fixture_pem.h"

static int srv_stack_marker, cli_stack_marker;
static tp_stack_t *g_srv_stack = (tp_stack_t *) &srv_stack_marker;
static tp_stack_t *g_cli_stack = (tp_stack_t *) &cli_stack_marker;

struct rx_capture {
	int count;
	char buf[400000];
	size_t len;
	su_sockaddr_t from;
	size_t fromlen;
};
static struct rx_capture g_srv_rx, g_cli_rx;
static char g_rx_sequence[16384];
static int g_srv_errors, g_cli_errors;
static int g_auto_reply, g_auto_reply_sent;
struct off_thread_arg { tport_t *sec; tp_name_t *dst; };
static void *off_thread_send_worker(void *p)
{
	struct off_thread_arg *a = (struct off_thread_arg *) p;
	static const char ot[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsoff\r\n"
		"From: <sip:off@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tls-off-thread\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	msg_t *m = msg_make(sip_default_mclass(), 0, ot, (ssize_t) strlen(ot));
	if (m) {
		(void) tport_tsend(a->sec, m, a->dst, TAG_END());
		msg_destroy(m);
	}
	return NULL;
}

static void copy_rx(struct rx_capture *cap, msg_t *msg)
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
	if (text) {
		const char *cid = strstr(text, "Call-ID: ");
		if (cid) {
			const char *e = strstr(cid, "\r\n");
			size_t used = strlen(g_rx_sequence);
			if (e && used + (size_t) (e - cid) + 2 < sizeof(g_rx_sequence)) {
				memcpy(g_rx_sequence + used, cid, (size_t) (e - cid));
				strcpy(g_rx_sequence + used + (size_t) (e - cid), "\n");
			}
		}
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
}

static void tpac_recv(tp_stack_t *stack, tport_t *tp, msg_t *msg,
					  tp_magic_t *magic, su_time_t received)
{
	static const char auto_reply[] =
		"SIP/2.0 400 Bad Request\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlseof\r\n"
		"From: <sip:eof@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: tls-eof-reply\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	(void) magic; (void) received;
	if (stack == g_cli_stack) copy_rx(&g_cli_rx, msg);
	else {
		if (g_auto_reply || msg_has_error(msg)) g_srv_rx.count++;
		else copy_rx(&g_srv_rx, msg);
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
	if (stack == g_srv_stack) g_srv_errors++;
	else g_cli_errors++;
	fprintf(stderr, "tpac_error(%s): %d (%s)\n", stack == g_srv_stack ? "srv" : "cli",
			errcode, strerror(errcode));
}

static msg_t *tpac_alloc(tp_stack_t *stack, int flags, char const data[], usize_t size,
						 tport_t const *tp, tp_client_t *client)
{
	msg_t *msg;
	(void) stack; (void) data; (void) size; (void) tp; (void) client;
	msg = msg_create(sip_default_mclass(), flags);
	if (msg) msg_maxsize(msg, 8 * 1024 * 1024);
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

static long long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int step_until(su_root_t *root, int *counter, int expect, int limit_ms)
{
	int i;
	for (i = 0; i < limit_ms && *counter < expect; i += 2)
		su_root_step(root, 2);
	return *counter >= expect;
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
	snprintf(dir, dirsz, "/tmp/sip_tls_cert_XXXXXX");
	if (!mkdtemp(dir)) return -1;
	snprintf(path, sizeof(path), "%s/tls.pem", dir);
	if (write_file(path, tls_fixture_pem) != 0) return -1;
	snprintf(path, sizeof(path), "%s/tls_seed.dat", dir);
	if (write_file(path, "seed\n") != 0) return -1;
	return 0;
}


static int do_tls_oversize_test(su_root_t *root, char *certdir)
{
	tport_t *server, *client;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16], dport[16];
	size_t cap = 4u * 1024u * 1024u + 4096u;
	char *big;
	int errs_before;
	long tls_err_before;
	static const char req[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsover\r\n"
		"From: <sip:ov@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tls-oversize-probe\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	if (make_cert_dir(certdir, 256) != 0) return 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (client) tport_destroy(client);
		tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "tls"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, req, (ssize_t) strlen(req));
		tport_t *sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!sent) {
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	g_srv_rx.count = 0;
	if (!step_until(root, &g_srv_rx.count, 1, 5000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tls-oversize-probe")) {
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (g_srv_rx.from.su_family == AF_INET)
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_port));
	else
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_sin6.sin6_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tls"; dt->tpn_host = "127.0.0.1";
	dt->tpn_canon = "127.0.0.1"; dt->tpn_port = dport;
	big = malloc(cap);
	if (!big) { tport_destroy(client); tport_destroy(server); return 1; }
	{
		size_t hdr = (size_t) snprintf(big, cap,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsover\r\n"
			"From: <sip:ov@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: tls-oversize\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"X-Pad: ");
		size_t len = hdr + 4u * 1024u * 1024u + 1024u;
		msg_t *m;
		tport_t *bad;
		memset(big + hdr, 'x', 4u * 1024u * 1024u + 1024u);
		{
			static const char otail[] = "\r\nContent-Length: 0\r\n\r\n";
			memcpy(big + len, otail, sizeof(otail) - 1);
			len += sizeof(otail) - 1;
		}
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		free(big);
		errs_before = g_srv_errors;
		tls_err_before = stats_value("errors=");
		bad = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (bad != NULL || !m || g_srv_errors <= errs_before ||
			stats_value("errors=") != tls_err_before) {
			fprintf(stderr, "tls-over: unexpected bad=%p errs=%d->%d tls_err=%ld->%ld\n",
					(void *) bad, errs_before, g_srv_errors,
					tls_err_before, stats_value("errors="));
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	for (int i = 0; i < 50; i++) su_root_step(root, 1);
	tport_destroy(client);
	tport_destroy(server);
	for (int i = 0; i < 50; i++) su_root_step(root, 1);
	remove_cert_dir(certdir);
	return 0;
}

static int do_tls_activation_fallback_test(su_root_t *root, char *certdir)
{
	tport_t *server, *client;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16], dport[16];
	long fb_before, err_before;
	static const char req[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsfb\r\n"
		"From: <sip:fb@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tls-fallback\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	static const char rep[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsfb\r\n"
		"From: <sip:fb@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: tls-fallback\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	if (make_cert_dir(certdir, 256) != 0) return 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (client) tport_destroy(client);
		tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "tls"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	fb_before = stats_value("fallback_activate=");
	err_before = stats_value("errors=");
	sipu_tport_test_tls_fail_activate(1);
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, req, (ssize_t) strlen(req));
		tport_t *sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls-fb: client send failed\n");
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	g_srv_rx.count = 0;
	if (!step_until(root, &g_srv_rx.count, 1, 5000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tls-fallback")) {
		fprintf(stderr, "tls-fb: server recv failed count=%d\n", g_srv_rx.count);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (g_srv_rx.from.su_family == AF_INET)
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_port));
	else
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_sin6.sin6_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tls"; dt->tpn_host = "127.0.0.1";
	dt->tpn_canon = "127.0.0.1"; dt->tpn_port = dport;
	{
		msg_t *m = msg_make(sip_default_mclass(), 0, rep, (ssize_t) strlen(rep));
		tport_t *sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls-fb: server reply failed\n");
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	g_cli_rx.count = 0;
	if (!step_until(root, &g_cli_rx.count, 1, 5000) ||
		!strstr(g_cli_rx.buf, "SIP/2.0 200 OK")) {
		fprintf(stderr, "tls-fb: client reply failed count=%d\n", g_cli_rx.count);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (fb_before < 0 || stats_value("fallback_activate=") <= fb_before ||
		stats_value("errors=") != err_before) {
		fprintf(stderr, "tls-fb: fallback accounting failed fb=%ld->%ld err=%ld->%ld\n",
				fb_before, stats_value("fallback_activate="),
				err_before, stats_value("errors="));
		tport_destroy(client); tport_destroy(server); return 1;
	}
	tport_destroy(client);
	tport_destroy(server);
	for (int i = 0; i < 50; i++) su_root_step(root, 1);
	remove_cert_dir(certdir);
	return 0;
}


static int do_tls_fault_fatal_test(su_root_t *root, char *certdir)
{
	tport_t *server, *client, *cli_sec;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16], dport[16];
	static const char req[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsff\r\n"
		"From: <sip:ff@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tls-fault-fatal\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	static const char rep[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsff\r\n"
		"From: <sip:ff@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: tls-fault-fatal\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	if (make_cert_dir(certdir, 256) != 0) return 1;
	for (int mode = 0; mode < 3; mode++) {
		long err_before, cn_rx_before, wr_before, txerr_before;
		int srv_err_before;
		server = client = NULL;
		cli_sec = NULL;
		memset(stpn, 0, sizeof(stpn));
		stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
		stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
		server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
		if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
								   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
			if (server) tport_destroy(server);
			remove_cert_dir(certdir);
			return 1;
		}
		memset(ctpn, 0, sizeof(ctpn));
		ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
		client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
		if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0),
								   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
			if (client) tport_destroy(client);
			tport_destroy(server);
			remove_cert_dir(certdir);
			return 1;
		}
		snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
		memset(dst, 0, sizeof(dst));
		dst->tpn_proto = "tls"; dst->tpn_host = "127.0.0.1";
		dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
		g_srv_rx.count = 0; g_cli_rx.count = 0;
		{
			msg_t *m = msg_make(sip_default_mclass(), 0, req, (ssize_t) strlen(req));
			cli_sec = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
			if (m) msg_destroy(m);
			if (!cli_sec) {
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
		}
		if (!step_until(root, &g_srv_rx.count, 1, 5000)) {
			fprintf(stderr, "tls-ff: request not received mode=%d\n", mode);
			tport_destroy(client); tport_destroy(server);
			remove_cert_dir(certdir);
			return 1;
		}
		if (g_srv_rx.from.su_family == AF_INET)
			snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_port));
		else
			snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_sin6.sin6_port));
		memset(dt, 0, sizeof(dt));
		dt->tpn_proto = "tls"; dt->tpn_host = "127.0.0.1";
		dt->tpn_canon = "127.0.0.1"; dt->tpn_port = dport;
		err_before = stats_value("errors=");
		cn_rx_before = stats_value("close_notify_rx=");
		wr_before = stats_value("want_read=");
		txerr_before = stats_value("tx_errors=");
		srv_err_before = g_srv_errors;
		if (mode == 0) {
			msg_t *m;
			tport_t *sent;
			/* Defensive positive partial SSL_write return => fatal EIO. */
			sipu_tport_test_tls_inject(1, 4, 1);
			m = msg_make(sip_default_mclass(), 0, rep, (ssize_t) strlen(rep));
			sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
			if (m) msg_destroy(m);
			if (!sent) {
				fprintf(stderr, "tls-ff: server send failed mode=0\n");
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
			for (int i = 0; i < 100; i++) su_root_step(root, 2);
			if (g_srv_errors <= srv_err_before ||
				stats_value("errors=") <= err_before || g_cli_rx.count != 0) {
				fprintf(stderr, "tls-ff: partial write did not fail mode=0 srv_err=%d->%d tls_err=%ld->%ld rx=%d\n",
						srv_err_before, g_srv_errors, err_before,
						stats_value("errors="), g_cli_rx.count);
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
		} else if (mode == 1) {
			/* Two forced SSL_shutdown WANT_READ results take the bounded
			 * failure path, apply shutdown, and emit no close_notify. */
			sipu_tport_test_tls_inject(2, 2, 2);
			if (tport_shutdown(cli_sec, 1) != 0) {
				fprintf(stderr, "tls-ff: shutdown call failed mode=1\n");
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
			for (int i = 0; i < 100; i++) su_root_step(root, 2);
			if (stats_value("errors=") <= err_before ||
				stats_value("close_notify_rx=") != cn_rx_before ||
				stats_value("want_read=") < wr_before + 2) {
				fprintf(stderr, "tls-ff: bounded shutdown WANT failed mode=1 err=%ld->%ld cn_rx=%ld->%ld wr=%ld->%ld\n",
						err_before, stats_value("errors="), cn_rx_before,
						stats_value("close_notify_rx="), wr_before,
						stats_value("want_read="));
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
		} else {
			/* how0 shutdown makes raw input unavailable; a queued large
			 * plaintext has already produced ciphertext chunks.  Forcing
			 * SSL_write WANT_READ on the following message must drop only
			 * that blocked plaintext while flushing the already-produced
			 * ciphertext to the peer. */
			size_t cap = 100000, hdr, len, tlen;
			char *big = malloc(cap);
			static const char tail[] = "KEEPCIPHER1\r\nContent-Length: 0\r\n\r\n";
			static const char second[] =
				"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsffkeep2\r\n"
				"From: <sip:ff@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>\r\n"
				"Call-ID: tls-ff-keep-2\r\n"
				"CSeq: 3 OPTIONS\r\n"
				"Content-Length: 0\r\n\r\n";
			msg_t *m;
			tport_t *sent;
			if (!big) {
				free(big);
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
			hdr = (size_t) snprintf(big, cap,
				"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsffkeep1\r\n"
				"From: <sip:ff@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>\r\n"
				"Call-ID: tls-ff-keep-1\r\n"
				"CSeq: 2 OPTIONS\r\n"
				"X-Pad: ");
			memset(big + hdr, 'k', 60000);
			len = hdr + 60000;
			tlen = strlen(tail);
			memcpy(big + len, tail, tlen);
			len += tlen;
			g_srv_rx.count = 0;
			/* Equivalent to a local how0 read shutdown on this active
			 * connection without tport opening another secondary. */
			sipu_tport_test_tls_mark_read_shut(cli_sec);
			m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
			free(big);
			sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
			if (m) msg_destroy(m);
			if (!sent) {
				fprintf(stderr, "tls-ff: keep-cipher first send failed mode=2\n");
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
			sipu_tport_test_tls_inject(1, 2, 1);
			m = msg_make(sip_default_mclass(), 0, second, (ssize_t) strlen(second));
			sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
			if (m) msg_destroy(m);
			if (!sent) {
				fprintf(stderr, "tls-ff: keep-cipher second send failed mode=2\n");
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
			for (int i = 0; i < 300; i++) su_root_step(root, 2);
			if (g_srv_rx.count < 1 || g_srv_rx.len < 60000 ||
				!strstr(g_srv_rx.buf, "KEEPCIPHER1") ||
				strstr(g_srv_rx.buf, "tls-ff-keep-2") ||
				stats_value("errors=") <= err_before ||
				stats_value("tx_errors=") <= txerr_before) {
				fprintf(stderr, "tls-ff: keep-cipher failed mode=2 rx=%d len=%zu err=%ld->%ld txerr=%ld->%ld\n",
						g_srv_rx.count, g_srv_rx.len, err_before,
						stats_value("errors="), txerr_before,
						stats_value("tx_errors="));
				tport_destroy(client); tport_destroy(server);
				remove_cert_dir(certdir);
				return 1;
			}
		}
		tport_destroy(client);
		tport_destroy(server);
		for (int i = 0; i < 50; i++) su_root_step(root, 1);
	}
	remove_cert_dir(certdir);
	return 0;
}

static int do_tls_sync_inject_test(su_root_t *root, char *certdir)
{
	tport_t *server, *client, *cli_sec = NULL;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16], dport[16];
	long sync0, syncb0, err0, qsub, qcomp, qsync, qsyncb;
	int i;
	if (make_cert_dir((char *) certdir, 256) != 0) return 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		if (client) tport_destroy(client);
		tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "tls"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	g_srv_rx.count = 0; g_cli_rx.count = 0;
	g_rx_sequence[0] = 0;
	sync0 = stats_value("tx_sync=");
	syncb0 = stats_value("tx_sync_bytes=");
	err0 = stats_value("errors=");
	for (i = 0; i < 4; i++) {
		char msg[512];
		msg_t *m;
		tport_t *sent;
		const char *id = i == 0 ? "sync-partial" : i == 1 ? "sync-eagain" : i == 2 ? "sync-eintr" : "sync-normal";
		int server_reply = (i & 1);
		int len = snprintf(msg, sizeof(msg),
			"%s\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-sync%d\r\n"
			"From: <sip:sync@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: %s\r\n"
			"CSeq: %d OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n",
			server_reply ? "SIP/2.0 200 OK" : "OPTIONS sip:127.0.0.1 SIP/2.0",
			i, id, i + 1);
		if (i == 0) sipu_tport_test_sync_inject(3, 1, 17);
		else if (i == 1) sipu_tport_test_sync_inject(1, 1, 0);
		else if (i == 2) sipu_tport_test_sync_inject(2, 1, 0);
		else sipu_tport_test_sync_inject(0, 0, 0);
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		if (server_reply) {
			if (g_srv_rx.from.su_family == AF_INET)
				snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_port));
			else
				snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_sin6.sin6_port));
			memset(dt, 0, sizeof(dt));
			dt->tpn_proto = "tls"; dt->tpn_host = "127.0.0.1";
			dt->tpn_canon = "127.0.0.1"; dt->tpn_port = dport;
			sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		} else {
			sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		}
		if (!sent) {
			fprintf(stderr, "tls-sync-inject: send %d failed errno=%d\n", i, errno);
			if (m) msg_destroy(m);
			sipu_tport_test_sync_inject(0, 0, 0);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		if (i == 0) cli_sec = sent;
		msg_destroy(m);
		if (server_reply) {
			if (!step_until(root, &g_cli_rx.count, (i + 1) / 2, 5000) ||
				!strstr(g_cli_rx.buf, id)) {
				fprintf(stderr, "tls-sync-inject: client missing %s count=%d\n", id, g_cli_rx.count);
				tport_destroy(client); tport_destroy(server); return 1;
			}
		} else {
			if (!step_until(root, &g_srv_rx.count, (i + 2) / 2, 5000) ||
				!strstr(g_srv_rx.buf, id)) {
				fprintf(stderr, "tls-sync-inject: server missing %s count=%d\n", id, g_srv_rx.count);
				tport_destroy(client); tport_destroy(server); return 1;
			}
		}
		if (i == 0 && stats_value("tx_sync_bytes=") != syncb0 + 17) {
			fprintf(stderr, "tls-sync-inject: partial prefix bytes=%ld expected=%ld\n",
					stats_value("tx_sync_bytes="), syncb0 + 17);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		if ((i == 1 || i == 2) && stats_value("tx_sync_bytes=") != syncb0 + 17) {
			fprintf(stderr, "tls-sync-inject: retry changed sync bytes=%ld expected=%ld\n",
					stats_value("tx_sync_bytes="), syncb0 + 17);
			tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	/* Queue a second record behind an in-flight partial write.  Keep the
	 * second send disabled from the direct path until it is received. */
	qsub = stats_value("tx_submitted=");
	qcomp = stats_value("tx_completed=");
	qsync = stats_value("tx_sync=");
	qsyncb = stats_value("tx_sync_bytes=");
	{
		int k;
		for (k = 0; k < 2; k++) {
			char msg[512];
			msg_t *m;
			tport_t *sent;
			const char *id = k == 0 ? "sync-queue-a" : "sync-queue-b";
			int len = snprintf(msg, sizeof(msg),
				"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
				"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-queue%d\r\n"
				"From: <sip:sync@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>;tag=2\r\n"
				"Call-ID: %s\r\n"
				"CSeq: %d OPTIONS\r\n"
				"Content-Length: 0\r\n\r\n", k, id, k + 5);
			if (k == 0) sipu_tport_test_sync_inject(3, 1, 17);
			else sipu_tport_test_disable_sync_send(1);
			m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
			sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
			if (!sent) {
				fprintf(stderr, "tls-sync-inject: queued send %d failed errno=%d\n", k, errno);
				if (m) msg_destroy(m);
				sipu_tport_test_disable_sync_send(0);
				tport_destroy(client); tport_destroy(server); return 1;
			}
			msg_destroy(m);
		}
	}
	if (!step_until(root, &g_srv_rx.count, 4, 5000)) {
		fprintf(stderr, "tls-sync-inject: queue receive count=%d\n", g_srv_rx.count);
		sipu_tport_test_disable_sync_send(0);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	{
		const char *qa = strstr(g_rx_sequence, "sync-queue-a");
		const char *qb = strstr(g_rx_sequence, "sync-queue-b");
		if (!qa || !qb || qa > qb) {
			fprintf(stderr, "tls-sync-inject: queue order invalid\n");
			sipu_tport_test_disable_sync_send(0);
			tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	sipu_tport_test_disable_sync_send(0);
	if (stats_value("tx_submitted=") != qsub + 2 ||
		stats_value("tx_completed=") != qcomp + 2 ||
		stats_value("tx_sync=") != qsync ||
		stats_value("tx_sync_bytes=") != qsyncb + 17) {
		fprintf(stderr, "tls-sync-inject: queued FIFO accounting mismatch sub=%ld/%ld comp=%ld/%ld sync=%ld/%ld syncb=%ld/%ld\n",
				stats_value("tx_submitted="), qsub + 2,
				stats_value("tx_completed="), qcomp + 2,
				stats_value("tx_sync="), qsync,
				stats_value("tx_sync_bytes="), qsyncb + 17);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* Keep the disable hook active until this forced-async message is
	 * received, then restore normal direct-send behavior. */
	{
		char msg[512];
		msg_t *m;
		tport_t *sent;
		int len = snprintf(msg, sizeof(msg),
			"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-forced\r\n"
			"From: <sip:sync@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: sync-forced-async\r\n"
			"CSeq: 7 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n");
		sipu_tport_test_disable_sync_send(1);
		m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
		sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls-sync-inject: forced async send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			sipu_tport_test_disable_sync_send(0);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	if (!step_until(root, &g_srv_rx.count, 5, 5000) || !strstr(g_srv_rx.buf, "sync-forced-async")) {
		fprintf(stderr, "tls-sync-inject: forced async missing count=%d\n", g_srv_rx.count);
		sipu_tport_test_disable_sync_send(0);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	sipu_tport_test_disable_sync_send(0);
	if (stats_value("tx_completed=") != stats_value("tx_submitted=") ||
		stats_value("tx_sync=") != sync0 + 1 ||
		stats_value("errors=") != err0) {
		fprintf(stderr, "tls-sync-inject: accounting/error mismatch\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	tport_shutdown(cli_sec, 2);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	tport_destroy(client);
	tport_destroy(server);
	for (i = 0; i < 20; i++) su_root_step(root, 1);
	if (stats_value("active=") != 0 || stats_value("errors=") != err0) {
		fprintf(stderr, "tls-sync-inject: shutdown active/errors=%ld/%ld\n",
				stats_value("active="), stats_value("errors="));
		return 1;
	}
	return 0;
}

static int do_tls_eof_reply_test(su_root_t *root, char *certdir)
{
	tport_t *server;
	tp_name_t stpn[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16];
	struct sockaddr_in sa;
	int sock = -1, i, failed = 0, got_reply = 0, clean_eof = 0;
	SSL_CTX *ctx = NULL;
	SSL *ssl = NULL;
	static const char truncated[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlseof\r\n"
		"From: <sip:eof@127.0.0.1>;tag=1\r\n"
		"X-Truncated: ";
	char rbuf[4096];
	size_t got = 0;
	long long deadline;
	if (make_cert_dir(certdir, 256) != 0) return 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
							   TPTAG_CERTIFICATE(certdir), TPTAG_PONG2PING(1), TAG_END()) != 0) {
		if (server) tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock < 0) { tport_destroy(server); return 1; }
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons((uint16_t) atoi(sportbuf));
	if (connect(sock, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
		close(sock); tport_destroy(server); return 1;
	}
	fcntl(sock, F_SETFL, fcntl(sock, F_GETFL, 0) | O_NONBLOCK);
	ctx = SSL_CTX_new(TLS_client_method());
	if (!ctx) { close(sock); tport_destroy(server); return 1; }
	SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);
	ssl = SSL_new(ctx);
	if (!ssl || !SSL_set_fd(ssl, sock)) { SSL_free(ssl); SSL_CTX_free(ctx); close(sock); tport_destroy(server); return 1; }
	/* Nonblocking client handshake while stepping the server root. */
	deadline = now_ms() + 5000;
	for (;;) {
		int ret;
		if (SSL_is_init_finished(ssl)) break;
		ret = SSL_connect(ssl);
		if (ret == 1) break;
		{
			int err = SSL_get_error(ssl, ret);
			if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
				fprintf(stderr, "tls-eof: client handshake failed err=%d\n", err);
				failed = 1; break;
			}
		}
		if (now_ms() > deadline) { failed = 1; break; }
		su_root_step(root, 2);
	}
	if (!failed) {
		static const char probe[] =
			"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsprobe\r\n"
			"From: <sip:probe@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>\r\n"
			"Call-ID: tls-ws-probe\r\n"
			"CSeq: 1 OPTIONS\r\n"
			"Content-Length: 0\r\n\r\n";
		int ret;
		long rawtx_before;
		/* Activate the server state with a valid TLS request first. */
		g_srv_rx.count = 0;
		g_srv_rx.buf[0] = 0;
		ret = SSL_write(ssl, probe, (int) strlen(probe));
		if (ret <= 0) {
			fprintf(stderr, "tls-eof: SSL_write probe failed ret=%d\n", ret);
			failed = 1;
		} else {
			deadline = now_ms() + 4000;
			while (g_srv_rx.count < 1 && now_ms() < deadline) su_root_step(root, 2);
			if (g_srv_rx.count < 1 || !strstr(g_srv_rx.buf, "tls-ws-probe")) {
				fprintf(stderr, "tls-eof: probe not received count=%d\n", g_srv_rx.count);
				failed = 1;
			}
		}
		/* Whitespace app data must never cause a raw unencrypted PONG on
		 * the TLS socket even with PONG2PING enabled. */
		if (!failed) {
			rawtx_before = stats_value("raw_tx_bytes=");
			ret = SSL_write(ssl, "\r\n\r\n", 4);
			if (ret != 4) failed = 1;
			for (i = 0; i < 30; i++) su_root_step(root, 2);
			if (stats_value("raw_tx_bytes=") != rawtx_before ||
				stats_value("errors=") != 0) {
				fprintf(stderr, "tls-eof: whitespace triggered raw send %ld->%ld err=%ld\n",
						rawtx_before, stats_value("raw_tx_bytes="),
						stats_value("errors="));
				failed = 1;
			}
		}
		/* Send a truncated SIP request and half-close the raw TCP side
		 * without close_notify. */
		ret = failed ? 0 : SSL_write(ssl, truncated, (int) strlen(truncated));
		if (ret <= 0) {
			fprintf(stderr, "tls-eof: SSL_write request failed ret=%d\n", ret);
			failed = 1;
		} else if (shutdown(sock, SHUT_WR) != 0) {
			failed = 1;
		}
		g_auto_reply = 1;
		g_auto_reply_sent = 0;
		g_srv_rx.count = 0;
	}
	deadline = now_ms() + 6000;
	while (!failed && now_ms() < deadline && !clean_eof) {
		int ret;
		su_root_step(root, 2);
		ret = SSL_read(ssl, rbuf + got, (int) (sizeof(rbuf) - got - 1));
		if (ret > 0) {
			got += (size_t) ret;
			rbuf[got] = 0;
			if (strstr(rbuf, "SIP/2.0 400 Bad Request") &&
				strstr(rbuf, "Call-ID: tls-eof-reply"))
				got_reply = 1;
			continue;
		}
		{
			int err = SSL_get_error(ssl, ret);
			if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE)
				continue;
			if (err == SSL_ERROR_ZERO_RETURN) { clean_eof = 1; break; }
			if (err == SSL_ERROR_SYSCALL && ret == 0) { clean_eof = 1; break; }
			fprintf(stderr, "tls-eof: client read failed err=%d ret=%d\n", err, ret);
			failed = 1;
			break;
		}
	}
	g_auto_reply = 0;
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	if (!failed && (!g_auto_reply_sent || g_srv_rx.count < 1 || !got_reply ||
					!clean_eof || stats_value("close_notify_tx=") < 1 ||
					stats_value("errors=") != 0)) {
		fprintf(stderr, "tls-eof: bad result ok=%d reply=%d eof=%d ntx=%ld err=%ld got=%zu\n",
				g_auto_reply_sent, got_reply, clean_eof,
				stats_value("close_notify_tx="), stats_value("errors="), got);
		failed = 1;
	}
	SSL_free(ssl);
	SSL_CTX_free(ctx);
	close(sock);
	tport_destroy(server);
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	if (!failed) remove_cert_dir(certdir);
	return failed;
}

static int do_tls_basic_test(su_root_t *root, char *certdir)
{
	tport_t *server, *client, *cli_sec = NULL;
	tp_name_t stpn[1], ctpn[1], dst[1], dt[1];
	const char *transports[] = { "tls", NULL };
	char sportbuf[16], dport[16];
	static const char request[] =
		"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tls1\r\n"
		"Max-Forwards: 70\r\n"
		"From: <sip:tls@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>\r\n"
		"Call-ID: tls-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	static const char reply[] =
		"SIP/2.0 200 OK\r\n"
		"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tls1\r\n"
		"From: <sip:tls@127.0.0.1>;tag=1\r\n"
		"To: <sip:127.0.0.1>;tag=2\r\n"
		"Call-ID: tls-call-1\r\n"
		"CSeq: 1 OPTIONS\r\n"
		"Content-Length: 0\r\n\r\n";
	long long deadline;
	long cn_rx_before, cn_tx_before, full_before, wr_base;
	long long deadline2;
	if (make_cert_dir((char *) certdir, 256) != 0) return 1;
	memset(stpn, 0, sizeof(stpn));
	stpn->tpn_proto = "tls"; stpn->tpn_host = "127.0.0.1";
	stpn->tpn_canon = "127.0.0.1"; stpn->tpn_port = "0";
	server = tport_tcreate(g_srv_stack, tp_class, root, TAG_END());
	if (!server || tport_tbind(server, stpn, transports, TPTAG_SERVER(1),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		fprintf(stderr, "tls: server bind failed\n");
		if (server) tport_destroy(server);
		return 1;
	}
	memset(ctpn, 0, sizeof(ctpn));
	ctpn->tpn_proto = "*"; ctpn->tpn_host = "*"; ctpn->tpn_canon = "*"; ctpn->tpn_port = "*";
	client = tport_tcreate(g_cli_stack, tp_class, root, TAG_END());
	if (!client || tport_tbind(client, ctpn, transports, TPTAG_SERVER(0),
							   TPTAG_CERTIFICATE(certdir), TAG_END()) != 0) {
		fprintf(stderr, "tls: client bind failed\n");
		if (client) tport_destroy(client);
		tport_destroy(server);
		return 1;
	}
	snprintf(sportbuf, sizeof(sportbuf), "%s", tport_name(tport_primaries(server))->tpn_port);
	memset(dst, 0, sizeof(dst));
	dst->tpn_proto = "tls"; dst->tpn_host = "127.0.0.1";
	dst->tpn_canon = "127.0.0.1"; dst->tpn_port = sportbuf;
	g_srv_rx.count = 0; g_cli_rx.count = 0;
	{
		msg_t *m;
		tport_t *sent;
		/* op 0 = SSL_read, kind 3 = WANT_WRITE, one shot */
		sipu_tport_test_tls_inject(0, 3, 1);
		m = msg_make(sip_default_mclass(), 0, request, (ssize_t) strlen(request));
		sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls: client tsend failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		cli_sec = sent;
		msg_destroy(m);
	}
	if (!step_until(root, &g_srv_rx.count, 1, 5000) ||
		!strstr(g_srv_rx.buf, "Call-ID: tls-call-1")) {
		fprintf(stderr, "tls: server did not receive request count=%d\n", g_srv_rx.count);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	if (g_srv_rx.from.su_family == AF_INET)
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_port));
	else
		snprintf(dport, sizeof(dport), "%u", ntohs(g_srv_rx.from.su_sin6.sin6_port));
	memset(dt, 0, sizeof(dt));
	dt->tpn_proto = "tls"; dt->tpn_host = "127.0.0.1";
	dt->tpn_canon = "127.0.0.1"; dt->tpn_port = dport;
	{
		msg_t *m;
		tport_t *sent;
		/* op 1 = SSL_write, kind 3 = WANT_WRITE, one shot */
		sipu_tport_test_tls_inject(1, 3, 1);
		m = msg_make(sip_default_mclass(), 0, reply, (ssize_t) strlen(reply));
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls: server reply failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
	}
	if (!step_until(root, &g_cli_rx.count, 1, 5000) ||
		!strstr(g_cli_rx.buf, "SIP/2.0 200 OK")) {
		fprintf(stderr, "tls: client did not receive reply count=%d\n", g_cli_rx.count);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* Multi-record large plaintext in both directions (>16 KiB). */
	{
		char *big = malloc(120000);
		size_t hdr, len, tlen;
		static const char tail[] = "TLSBIGTAIL\r\nContent-Length: 0\r\n\r\n";
		msg_t *m;
		tport_t *sent;
		if (!big) { tport_destroy(client); tport_destroy(server); return 1; }
		hdr = (size_t) snprintf(big, 120000,
			"OPTIONS sip:127.0.0.1 SIP/2.0\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsbig1\r\n"
			"From: <sip:tls@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>\r\n"
			"Call-ID: tls-call-big-1\r\n"
			"CSeq: 2 OPTIONS\r\n"
			"X-Big: ");
		memset(big + hdr, 'q', 100000);
		len = hdr + 100000;
		tlen = strlen(tail);
		memcpy(big + len, tail, tlen);
		len += tlen;
		/* One-shot SSL_read WANT_READ with a complete rbio record must
		 * retry and deliver without stalling. */
		wr_base = stats_value("want_read=");
		sipu_tport_test_tls_inject(0, 2, 1);
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		sent = m ? tport_tsend(client, m, dst, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls: large client send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(big); tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
		g_srv_rx.count = 0;
		if (!step_until(root, &g_srv_rx.count, 1, 5000) ||
			!strstr(g_srv_rx.buf, "Call-ID: tls-call-big-1") ||
			!strstr(g_srv_rx.buf, "TLSBIGTAIL") || g_srv_rx.len < 100000) {
			fprintf(stderr, "tls: large client receive failed count=%d len=%zu\n",
					g_srv_rx.count, g_srv_rx.len);
			free(big); tport_destroy(client); tport_destroy(server); return 1;
		}
		hdr = (size_t) snprintf(big, 120000,
			"SIP/2.0 200 OK\r\n"
			"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsbig1\r\n"
			"From: <sip:tls@127.0.0.1>;tag=1\r\n"
			"To: <sip:127.0.0.1>;tag=2\r\n"
			"Call-ID: tls-call-big-1\r\n"
			"CSeq: 2 OPTIONS\r\n"
			"X-Big: ");
		memset(big + hdr, 'r', 100000);
		len = hdr + 100000;
		memcpy(big + len, tail, tlen);
		len += tlen;
		/* One-shot SSL_write WANT_READ retries once and sends. */
		sipu_tport_test_tls_inject(1, 2, 1);
		m = msg_make(sip_default_mclass(), 0, big, (ssize_t) len);
		sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
		if (!sent) {
			fprintf(stderr, "tls: large server send failed errno=%d\n", errno);
			if (m) msg_destroy(m);
			free(big); tport_destroy(client); tport_destroy(server); return 1;
		}
		msg_destroy(m);
		free(big);
		g_cli_rx.count = 0;
		if (!step_until(root, &g_cli_rx.count, 1, 5000) ||
			!strstr(g_cli_rx.buf, "SIP/2.0 200 OK") ||
			!strstr(g_cli_rx.buf, "TLSBIGTAIL") || g_cli_rx.len < 100000) {
			fprintf(stderr, "tls: large client reply failed count=%d len=%zu\n",
					g_cli_rx.count, g_cli_rx.len);
			tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	if (stats_value("want_read=") < wr_base + 2) {
		fprintf(stderr, "tls: WANT_READ retry delivery missing wr=%ld base=%ld\n",
				stats_value("want_read="), wr_base);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	deadline = now_ms() + 3000;
	while (stats_value("handshakes=") < 1 && now_ms() < deadline) su_root_step(root, 2);
	cn_rx_before = stats_value("close_notify_rx=");
	cn_tx_before = stats_value("close_notify_tx=");
	if (stats_value("handshakes=") < 1 ||
		stats_value("rx_plain_bytes=") <= 0 ||
		stats_value("tx_plain_bytes=") <= 0 ||
		stats_value("raw_rx_bytes=") <= 0 ||
		stats_value("raw_tx_bytes=") <= 0 ||
		stats_value("ssl_write_calls=") < 5 ||
		stats_value("errors=") != 0) {
		fprintf(stderr, "tls: stats check failed handshakes=%ld rxplain=%ld txplain=%ld rawrx=%ld rawtx=%ld err=%ld\n",
				stats_value("handshakes="), stats_value("rx_plain_bytes="),
				stats_value("tx_plain_bytes="), stats_value("raw_rx_bytes="),
				stats_value("raw_tx_bytes="), stats_value("errors="));
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* Queue 120 padded TLS replies without stepping: the outbound byte
	 * budget fills after ~66 messages and the rest use tport queue-on-POLLOUT
	 * with server-side deferral. */
	full_before = stats_value("send_queue_full=");
	g_cli_rx.count = 0;
	{
		int j;
		char *msg = malloc(61000);
		if (!msg) { tport_destroy(client); tport_destroy(server); return 1; }
		for (j = 0; j < 120; j++) {
			size_t hdr = (size_t) snprintf(msg, 61000,
				"SIP/2.0 200 OK\r\n"
				"Via: SIP/2.0/TLS 127.0.0.1;branch=z9hG4bK-tlsbp%03d\r\n"
				"From: <sip:tls@127.0.0.1>;tag=1\r\n"
				"To: <sip:127.0.0.1>;tag=2\r\n"
				"Call-ID: tls-bp-%03d\r\n"
				"CSeq: 10 OPTIONS\r\n"
				"X-Pad: ", j, j);
			size_t len = hdr + 60000;
			char tail[64];
			size_t tlen;
			msg_t *m;
			tport_t *sent;
			memset(msg + hdr, 'b', 60000);
			tlen = (size_t) snprintf(tail, sizeof(tail),
				"TLSBPTAIL%03d\r\nContent-Length: 0\r\n\r\n", j);
			memcpy(msg + len, tail, tlen);
			len += tlen;
			m = msg_make(sip_default_mclass(), 0, msg, (ssize_t) len);
			sent = m ? tport_tsend(server, m, dt, TAG_END()) : NULL;
			if (!sent) {
				fprintf(stderr, "tls-bp: send %d failed errno=%d\n", j, errno);
				if (m) msg_destroy(m);
				free(msg);
				tport_destroy(client); tport_destroy(server); return 1;
			}
			msg_destroy(m);
		}
		free(msg);
	}
	if (full_before < 0 || stats_value("send_queue_full=") <= full_before) {
		fprintf(stderr, "tls-bp: queue full not exercised\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	deadline2 = now_ms() + 15000;
	while (g_cli_rx.count < 120 && now_ms() < deadline2) su_root_step(root, 2);
	if (g_cli_rx.count != 120 || !strstr(g_cli_rx.buf, "Call-ID: tls-bp-119") ||
		!strstr(g_cli_rx.buf, "TLSBPTAIL119") ||
		stats_value("errors=") != 0) {
		fprintf(stderr, "tls-bp: delivered %d/120 errors=%ld last_tail=%d\n",
				g_cli_rx.count, stats_value("errors="),
				strstr(g_cli_rx.buf, "TLSBPTAIL119") != NULL);
		tport_destroy(client); tport_destroy(server); return 1;
	}
	/* Off-thread tport_tsend must hit the audited root-thread guard before
	 * touching shim/SSL state (forked child aborts). */
	{
		pid_t pid;
		int st = 0;
		pid = fork();
		if (pid == 0) {
			struct off_thread_arg a;
			pthread_t th;
			a.sec = cli_sec;
			a.dst = dst;
			sipu_tport_test_tls_set_off_thread_abort(1);
			if (pthread_create(&th, NULL, off_thread_send_worker, &a) == 0)
				pthread_join(th, NULL);
			_exit(0);
		}
		if (pid < 0 || waitpid(pid, &st, 0) != pid ||
			!WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT) {
			fprintf(stderr, "tls: off-thread guard did not fire status=%d\n", st);
			tport_destroy(client); tport_destroy(server); return 1;
		}
	}
	/* Graceful local write-half shutdown emits close_notify; peer observes
	 * clean EOF and returns a reciprocal close_notify. */
	if (!cli_sec) { tport_destroy(client); tport_destroy(server); return 1; }
	/* op 2 = SSL_shutdown, kind 3 = WANT_WRITE, one shot */
	sipu_tport_test_tls_inject(2, 3, 1);
	if (tport_shutdown(cli_sec, 1) != 0) {
		fprintf(stderr, "tls: tport_shutdown failed\n");
		tport_destroy(client); tport_destroy(server); return 1;
	}
	deadline = now_ms() + 4000;
	while ((stats_value("close_notify_rx=") <= cn_rx_before ||
			stats_value("close_notify_tx=") <= cn_tx_before) &&
		   now_ms() < deadline)
		su_root_step(root, 2);
	if (stats_value("close_notify_rx=") <= cn_rx_before ||
		stats_value("close_notify_tx=") <= cn_tx_before ||
		stats_value("want_write=") < 3 ||
		stats_value("errors=") != 0) {
		fprintf(stderr, "tls: close_notify exchange failed rx=%ld tx=%ld err=%ld\n",
				stats_value("close_notify_rx="), stats_value("close_notify_tx="),
				stats_value("errors="));
		tport_destroy(client); tport_destroy(server); return 1;
	}
	tport_destroy(client);
	tport_destroy(server);
	for (int i = 0; i < 50; i++) su_root_step(root, 1);
	remove_cert_dir(certdir);
	return 0;
}

int main(void)
{
	su_root_t *root;
	char sbuf[4096];
	char certdir[256];
	int fail = 0, i;
	force_openssl_links();
	unsetenv("FS_SIP_IO_URING");
	unsetenv("FS_SIP_IO_URING_PACKET");
	unsetenv("SU_PORT");
	setenv("FS_SIP_IO_URING_PACKET", "on", 1);
	switch_sofia_io_uring_port_install();
	root = su_root_create(NULL);
	if (!root) { fprintf(stderr, "su_root_create failed\n"); return 2; }
	if (strcmp(su_root_name(root), "io_uring") != 0) {
		fprintf(stderr, "SKIP: io_uring unavailable (%s)\n", su_root_name(root));
		su_root_destroy(root);
		return getenv("TEST_REQUIRE_URING") ? 1 : 77;
	}
	if (sofia_sip_has_tls == NULL) {
		fprintf(stderr, "SKIP: libsofia-sip built without TLS\n");
		su_root_destroy(root);
		return 77;
	}
	if (do_tls_basic_test(root, certdir) != 0) fail = 1;
	if (!fail && do_tls_sync_inject_test(root, certdir) != 0) fail = 1;
	if (!fail && do_tls_eof_reply_test(root, certdir) != 0) fail = 1;
	if (!fail && do_tls_activation_fallback_test(root, certdir) != 0) fail = 1;
	if (!fail && do_tls_oversize_test(root, certdir) != 0) fail = 1;
	if (!fail && do_tls_fault_fatal_test(root, certdir) != 0) fail = 1;
	for (i = 0; i < 50; i++) su_root_step(root, 1);
	switch_sofia_io_uring_stats(sbuf, sizeof(sbuf));
	fprintf(stderr, "%s", sbuf);
	su_root_destroy(root);
	if (fail) return 1;
	fprintf(stderr, "PASS tls io_uring smoke\n");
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
