/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 * Portions Copyright (C) 2005-2006 Nokia Corporation and sofia-sip contributors
 *
 * The contents of this file are subject to the GNU Lesser General Public
 * License, version 2.1 or (at your option) any later version; see
 * COPYING.LGPL-2.1 and COPYRIGHTS.sofia-sip in this directory.
 *
 * sofia_io_uring_tport.c -- optional packet-level io_uring transport shim for
 * sofia-sip UDP tports (Linux).  It mirrors the ABI layout of the internal
 * tport_vtable/tport_s structures from sofia-sip 1.13.x and registers
 * replacement UDP vtables through the exported tport_register_type() call.
 * Unsupported cases (SigComp, non-1.13 ABI, non-io_uring su_port, duplicate-fd
 * failure, or failed arming) transparently fall back to the original UDP
 * vtable functions.
 *
 * The internal tport layouts and UDP receive/send sequencing are derived from
 * sofia-sip libsofia-sip-ua/tport (LGPL-2.1; Copyright (C) 2005-2006 Nokia
 * Corporation and contributors, contact Pekka Pessi <Pekka.Pessi@nokia.com>;
 * see COPYRIGHTS.sofia-sip); only the event/I/O boundary is reimplemented here
 * for FreeSWITCH's io_uring su_port.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <switch.h>

#if defined(__linux__)

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <sofia-sip/su.h>
#include <sofia-sip/su_alloc.h>
#include <sofia-sip/su_wait.h>
#include <sofia-sip/su_uniqueid.h>
#include <sofia-sip/msg.h>
#include <sofia-sip/msg_addr.h>
#include <sofia-sip/tport.h>
#include <sofia-sip/sofia_features.h>

#include "sofia_io_uring_internal.h"

/* ---- sofia-sip 1.13.x internal tport ABI (layout compatibility) ---- */
struct tport_primary;
typedef struct tport_primary tport_primary_t;

typedef struct sipu_tport_vtable {
	const char *vtp_name;
	enum tport_via vtp_public;
	size_t vtp_pri_size;
	int (*vtp_init_primary)(tport_primary_t *, tp_name_t *, su_addrinfo_t *, tagi_t const *, char const **);
	void (*vtp_deinit_primary)(tport_primary_t *);
	int (*vtp_wakeup_pri)(tport_primary_t *, int);
	tport_t *(*vtp_connect)(tport_primary_t *, su_addrinfo_t *, tp_name_t const *);
	size_t vtp_secondary_size;
	int (*vtp_init_secondary)(tport_t *, int, int, char const **);
	void (*vtp_deinit_secondary)(tport_t *);
	void (*vtp_shutdown)(tport_t *, int);
	int (*vtp_set_events)(tport_t const *);
	int (*vtp_wakeup)(tport_t *, int);
	int (*vtp_recv)(tport_t *);
	ssize_t (*vtp_send)(tport_t const *, msg_t *, msg_iovec_t [], size_t);
	void (*vtp_deliver)(tport_t *, msg_t *, su_time_t);
	int (*vtp_prepare)(tport_t *, msg_t *, tp_name_t const *, struct sigcomp_compartment *, unsigned);
	int (*vtp_keepalive)(tport_t *, su_addrinfo_t const *, tagi_t const *);
	int (*vtp_stun_response)(tport_t const *, void *, size_t, void *, socklen_t);
	int (*vtp_next_secondary_timer)(tport_t *, su_time_t *, char const **);
	void (*vtp_secondary_timer)(tport_t *, su_time_t);
} sipu_tport_vtable_t;

struct sipu_tport_params {
	unsigned tpp_mtu;
	unsigned tpp_idle;
	unsigned tpp_timeout;
	unsigned tpp_socket_keepalive;
	unsigned tpp_keepalive;
	unsigned tpp_pingpong;
	unsigned tpp_sigcomp_lifetime;
	unsigned tpp_thrpsize;
	unsigned tpp_thrprqsize;
	unsigned tpp_qsize;
	unsigned tpp_drop;
	int tpp_tos;
	unsigned tpp_conn_orient:1;
	unsigned tpp_sdwn_error:1;
	unsigned tpp_stun_server:1;
	unsigned tpp_pong2ping:1;
	unsigned:0;
};

/* Prefix of struct tport_s up to the fields that are stable in 1.13.x.
 * tp_rcaptured was inserted after tp_rlogged in 1.13.18; no field used here
 * lies at or after that insertion point. */
struct sipu_tport_prefix {
	su_home_t tp_home[1];
	ssize_t tp_refs;
	unsigned tp_black:1;
	unsigned tp_accepted:1;
	unsigned tp_conn_orient:1;
	unsigned tp_has_connection:1;
	unsigned tp_reusable:1;
	unsigned tp_closed:1;
	unsigned tp_recv_close:2;
	unsigned tp_send_close:2;
	unsigned tp_has_keepalive:1;
	unsigned tp_has_stun_server:1;
	unsigned tp_trunc:1;
	unsigned tp_is_connected:1;
	unsigned tp_verified:1;
	unsigned tp_pre_framed:1;
	unsigned:0;
	tport_t *tp_left, *tp_right, *tp_dad;
	void *tp_master;
	void *tp_pri;
	struct sipu_tport_params *tp_params;
	tp_magic_t *tp_magic;
	su_timer_t *tp_timer;
	su_time_t tp_ktime;
	su_time_t tp_ptime;
	su_time_t tp_ltime;
	tp_name_t tp_name[1];
	su_strlst_t *tp_subjects;
	su_socket_t tp_socket;
	int tp_index;
	int tp_events;
	su_addrinfo_t tp_addrinfo[1];
	su_sockaddr_t tp_addr[1];
	msg_t *tp_msg;
	msg_t const *tp_rlogged;
};

/* Runtime feature probe: tport_reload_tls was added in 1.13.18 together
 * with the tport capture move; weak resolution lets us detect header/library
 * skew without changing the SONAME. */
extern int tport_reload_tls(tport_t *self, char const *cert_dir) __attribute__((weak));

/* Prefix of struct tport_master following its embedded tport_t. */
struct sipu_master_tail {
	int mr_stun_step_ready;
	tp_stack_t *mr_stack;
	tp_stack_class_t const *mr_tpac;
	int mr_log;
	su_root_t *mr_root;
	su_timer_t *mr_timer;
	FILE *mr_dump_file;
	char *mr_dump;
	su_socket_t mr_capt_sock;
	char *mr_capt_name;
};

struct sipu_root_prefix {
	int sur_size;
	su_root_magic_t *sur_magic;
	su_root_deinit_f sur_deinit;
	su_task_r sur_task;
	unsigned sur_threading:1;
	unsigned sur_deiniting:1;
};

extern const sipu_tport_vtable_t tport_udp_vtable;
extern const sipu_tport_vtable_t tport_udp_client_vtable;
extern int tport_register_type(sipu_tport_vtable_t const *vtp);

extern void tport_recv_bytes(tport_t *self, ssize_t bytes, ssize_t on_line);
extern ssize_t tport_recv_iovec(tport_t const *self, msg_t **in_out_msg, msg_iovec_t iovec[], size_t N, int exact);
extern int tport_recv_comp_dgram(tport_t const *self, void *sc, msg_t **in_out_msg, su_sockaddr_t *from, socklen_t fromlen);
extern int tport_recv_stun_dgram(tport_t const *self, msg_t **in_out_msg, su_sockaddr_t *from, socklen_t fromlen) __attribute__((weak));
extern void tport_dump_iovec(tport_t const *self, msg_t *msg, size_t n, su_iovec_t const iov[], size_t iovused, char const *what, char const *how);
extern void tport_capt_msg(tport_t const *self, msg_t *msg, size_t n, su_iovec_t const iov[], size_t iovused, char const *what);
extern int tport_error_report(tport_t *self, int errcode, su_sockaddr_t const *addr);
extern void tport_recv_event(tport_t *self);

#define SIPU_RECV_BUFSIZE 65536
#define SIPU_BUCKETS 256
#define SIPU_MAX_SEND_QUEUE_COUNT 128
#define SIPU_MAX_SEND_QUEUE_BYTES (1024 * 1024)

struct sipu_state;
struct sipu_send;

struct sipu_op {
	struct sipu_state *st;
	int kind;
	uint64_t token;
};

struct sipu_state {
	tport_t *tp;
	int fd;
	int io_fd;
	su_port_t *port;
	int managed;
	int zombie;
	int legacy_recv;
	int registered;
	int fallback;
	int refs;
	int ops;
	int recv_inflight;
	unsigned char *recv_buf;
	size_t recv_cap;
	struct iovec recv_iov;
	struct msghdr recv_msg;
	su_sockaddr_t recv_from;
	socklen_t recv_fromlen;
	struct sipu_op recv_op;
	int have_packet;
	int pkt_len;
	int pkt_err;
	socklen_t pkt_fromlen;
	su_sockaddr_t pkt_from;
	int in_callback;
	struct sipu_send *send_head;
	struct sipu_send *send_tail;
	struct sipu_send *send_inflight;
	unsigned send_count;
	size_t send_bytes;
	int close_queued;
	struct sipu_state *hash_next;
};

struct sipu_send {
	struct sipu_send *next;
	struct sipu_op op;
	unsigned char *buf;
	size_t len;
	size_t sent;
	int retries;
	int close_after;
	int sdwn_after;
	struct iovec iov;
	struct msghdr msg;
	su_sockaddr_t addr;
	socklen_t addrlen;
	int have_addr;
};

enum sipu_op_kind {
	SIPU_OP_RECV = 1,
	SIPU_OP_SEND = 2
};

struct sipu_stats {
	uint64_t rx_packets;
	uint64_t rx_bytes;
	uint64_t rx_errors;
	uint64_t tx_submitted;
	uint64_t tx_completed;
	uint64_t tx_bytes;
	uint64_t tx_errors;
	uint64_t arm_errors;
	uint64_t submit_errors;
	uint64_t send_queue_full;
	uint64_t fallback_disabled;
	uint64_t fallback_version;
	uint64_t fallback_sigcomp;
	uint64_t fallback_no_port;
	uint64_t fallback_dup;
	uint64_t fallback_arm;
	uint64_t poll_filtered;
	uint64_t state_created;
	uint64_t state_destroyed;
};

static int g_install_attempted;
static int g_capture_in_udp;
static int g_enabled;
static int g_installed;
static size_t g_tport_size;
static sipu_tport_vtable_t g_udp_vtable;
static sipu_tport_vtable_t g_udp_client_vtable;
static int (*g_orig_udp_init_primary)(tport_primary_t *, tp_name_t *, su_addrinfo_t *, tagi_t const *, char const **);
static int (*g_orig_udp_client_init_primary)(tport_primary_t *, tp_name_t *, su_addrinfo_t *, tagi_t const *, char const **);
static int (*g_orig_udp_init_secondary)(tport_t *, int, int, char const **);
static void (*g_orig_udp_deinit_primary)(tport_primary_t *);
static void (*g_orig_udp_deinit_secondary)(tport_t *);
static int (*g_orig_udp_recv)(tport_t *);
static ssize_t (*g_orig_udp_send)(tport_t const *, msg_t *, msg_iovec_t [], size_t);

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct sipu_state *g_buckets[SIPU_BUCKETS];
static struct sipu_stats g_stats;

static uint64_t sipu_stat_inc(uint64_t *p)
{
	return __atomic_add_fetch(p, 1, __ATOMIC_RELAXED);
}

static uint64_t sipu_stat_add(uint64_t *p, uint64_t v)
{
	return __atomic_add_fetch(p, v, __ATOMIC_RELAXED);
}

static unsigned sipu_hash_ptr(void const *p)
{
	uintptr_t v = (uintptr_t) p;
	v ^= v >> 16;
	v *= (uintptr_t) 0x45d9f3bU;
	v ^= v >> 16;
	return (unsigned) (v & (SIPU_BUCKETS - 1));
}

static struct sipu_tport_params *sipu_tp_params(tport_t *tp)
{
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	return p->tp_params;
}

static su_root_t *sipu_tp_root(tport_t *tp)
{
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	struct sipu_master_tail *tail;
	if (!p->tp_master || !g_tport_size) return NULL;
	tail = (struct sipu_master_tail *) ((char *) p->tp_master + g_tport_size);
	return tail->mr_root;
}

static void sipu_restore_poll(tport_t *tp)
{
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	su_root_t *root;
	if (!tp || p->tp_index <= 0) return;
	root = sipu_tp_root(tp);
	if (root) {
		(void) su_root_eventmask(root, p->tp_index, p->tp_socket, p->tp_events);
	}
}

static struct sipu_master_tail *sipu_master_tail(tport_t const *tp)
{
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	if (!p->tp_master || !g_tport_size) return NULL;
	return (struct sipu_master_tail *) ((char *) p->tp_master + g_tport_size);
}

static su_port_t *sipu_root_port(su_root_t *root)
{
	struct sipu_root_prefix *r = (struct sipu_root_prefix *) root;
	if (!root) return NULL;
	return r->sur_task[0].sut_port;
}

static struct sipu_state *sipu_state_find_locked(tport_t *tp, int take_ref)
{
	unsigned b;
	struct sipu_state *st;
	if (!tp) return NULL;
	b = sipu_hash_ptr(tp);
	for (st = g_buckets[b]; st; st = st->hash_next) {
		if (st->tp == tp && !st->zombie) {
			if (take_ref) st->refs++;
			return st;
		}
	}
	return NULL;
}

static int sipu_tp_conn_oriented(tport_t const *tp)
{
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	return p && p->tp_conn_orient;
}

static void sipu_state_addref(struct sipu_state *st)
{
	pthread_mutex_lock(&g_lock);
	st->refs++;
	pthread_mutex_unlock(&g_lock);
}

static struct sipu_state *sipu_state_get(tport_t *tp)
{
	struct sipu_state *st;
	pthread_mutex_lock(&g_lock);
	st = sipu_state_find_locked(tp, 1);
	pthread_mutex_unlock(&g_lock);
	return st;
}

static void sipu_state_free(struct sipu_state *st)
{
	struct sipu_send *s, *next;
	if (!st) return;
	for (s = st->send_head; s; s = next) {
		next = s->next;
		free(s->buf);
		free(s);
	}
	st->send_head = st->send_tail = st->send_inflight = NULL;
	if (st->io_fd >= 0) close(st->io_fd);
	st->io_fd = -1;
	free(st->recv_buf);
	free(st);
}

static int sipu_state_maybe_free_locked(struct sipu_state *st)
{
	if (st && st->zombie && st->refs == 0 && st->ops == 0) return 1;
	return 0;
}

static void sipu_state_unref(struct sipu_state *st)
{
	int do_free;
	if (!st) return;
	pthread_mutex_lock(&g_lock);
	st->refs--;
	do_free = sipu_state_maybe_free_locked(st);
	pthread_mutex_unlock(&g_lock);
	if (do_free) {
		sipu_state_free(st);
		sipu_stat_inc(&g_stats.state_destroyed);
	}
}

static void sipu_op_done(struct sipu_state *st)
{
	int do_free;
	pthread_mutex_lock(&g_lock);
	st->ops--;
	do_free = sipu_state_maybe_free_locked(st);
	pthread_mutex_unlock(&g_lock);
	if (do_free) {
		sipu_state_free(st);
		sipu_stat_inc(&g_stats.state_destroyed);
	}
}

static int sipu_decode_addr(tport_t const *self, msg_t *msg, struct sipu_send *s)
{
	struct sipu_tport_prefix *pp = (struct sipu_tport_prefix *) self;
	su_sockaddr_t su[1];
	socklen_t sulen = sizeof(su);
	(void) pp;
	if (sipu_tp_conn_oriented(self)) {
		s->have_addr = 0;
		return 0;
	}
	memset(su, 0, sizeof(su));
	if (msg_get_address(msg, su, &sulen) < 0) return -1;
#if SU_HAVE_IN6 && defined(IN6_INADDR_TO_V4MAPPED)
	if (su->su_family == AF_INET && pp->tp_addrinfo->ai_family == AF_INET6) {
		su_sockaddr_t su0[1];
		memset(su0, 0, sizeof(su0));
		su0->su_family = pp->tp_addrinfo->ai_family;
		su0->su_port = su->su_port;
		IN6_INADDR_TO_V4MAPPED(&su->su_sin.sin_addr, &su0->su_sin6.sin6_addr);
		memcpy(su, su0, sulen = sizeof(su0->su_sin6));
	}
#endif
	memcpy(&s->addr, su, sulen);
	s->addrlen = sulen;
	s->have_addr = 1;
	return 0;
}

static int sipu_submit_sqe(struct sipu_state *st, const struct io_uring_sqe *sqe,
						   swu_async_done_f done, void *arg, uint64_t *token)
{
	int rc = swu_port_async_submit(st->port, sqe, done, arg, token);
	if (rc != 0) {
		sipu_stat_inc(&g_stats.submit_errors);
	}
	return rc;
}

static void sipu_fallback_state(struct sipu_state *st);
static void sipu_recv_done(void *arg, int res);
static void sipu_send_done(void *arg, int res);
static void sipu_start_next_send(struct sipu_state *st, int report_error);
static void sipu_drop_queued_sends(struct sipu_state *st, tport_t *tp, int errcode);
static int sipu_flush_queued_sends(struct sipu_state *st, tport_t *tp);

static int sipu_submit_recv(struct sipu_state *st)
{
	struct io_uring_sqe sqe;
	int rc;
	if (!st || st->zombie || !st->managed || st->legacy_recv ||
		st->recv_inflight || !st->registered || !st->port) return 0;
	if (!st->recv_buf) {
		st->recv_cap = SIPU_RECV_BUFSIZE;
		st->recv_buf = malloc(st->recv_cap);
		if (!st->recv_buf) {
			sipu_stat_inc(&g_stats.arm_errors);
			return -1;
		}
	}
	memset(&st->recv_msg, 0, sizeof(st->recv_msg));
	memset(&st->recv_from, 0, sizeof(st->recv_from));
	st->recv_fromlen = sizeof(st->recv_from);
	st->recv_iov.iov_base = st->recv_buf;
	st->recv_iov.iov_len = st->recv_cap;
	st->recv_msg.msg_name = &st->recv_from;
	st->recv_msg.msg_namelen = sizeof(st->recv_from);
	st->recv_msg.msg_iov = &st->recv_iov;
	st->recv_msg.msg_iovlen = 1;
	st->recv_msg.msg_control = NULL;
	st->recv_msg.msg_controllen = 0;
	st->recv_msg.msg_flags = 0;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_RECVMSG;
	sqe.fd = st->io_fd;
	sqe.addr = (uint64_t) (uintptr_t) &st->recv_msg;
	sqe.len = 1;
	sqe.msg_flags = 0;
	st->recv_op.st = st;
	st->recv_op.kind = SIPU_OP_RECV;
	st->recv_op.token = 0;
	pthread_mutex_lock(&g_lock);
	st->ops++;
	st->recv_inflight = 1;
	pthread_mutex_unlock(&g_lock);
	rc = sipu_submit_sqe(st, &sqe, sipu_recv_done, &st->recv_op, &st->recv_op.token);
	if (rc != 0) {
		pthread_mutex_lock(&g_lock);
		st->ops--;
		st->recv_inflight = 0;
		pthread_mutex_unlock(&g_lock);
		st->recv_op.token = 0;
		sipu_stat_inc(&g_stats.arm_errors);
		return -1;
	}
	return 0;
}

static int sipu_arm_recv(struct sipu_state *st)
{
	return sipu_submit_recv(st);
}

static int sipu_submit_send(struct sipu_state *st, struct sipu_send *s, int add_op)
{
	struct io_uring_sqe sqe;
	int rc;
	if (!st || !s || st->zombie || !st->port) return -1;
	s->iov.iov_base = s->buf + s->sent;
	s->iov.iov_len = s->len - s->sent;
	memset(&s->msg, 0, sizeof(s->msg));
	s->msg.msg_name = s->have_addr ? (void *) &s->addr : NULL;
	s->msg.msg_namelen = s->have_addr ? s->addrlen : 0;
	s->msg.msg_iov = &s->iov;
	s->msg.msg_iovlen = 1;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_SENDMSG;
	sqe.fd = st->io_fd;
	sqe.addr = (uint64_t) (uintptr_t) &s->msg;
	sqe.len = 1;
	sqe.msg_flags = MSG_NOSIGNAL;
	s->op.st = st;
	s->op.kind = SIPU_OP_SEND;
	s->op.token = 0;
	pthread_mutex_lock(&g_lock);
	if (add_op) st->ops++;
	st->send_inflight = s;
	pthread_mutex_unlock(&g_lock);
	rc = sipu_submit_sqe(st, &sqe, sipu_send_done, &s->op, &s->op.token);
	if (rc != 0) {
		pthread_mutex_lock(&g_lock);
		if (add_op) st->ops--;
		if (st->send_inflight == s) st->send_inflight = NULL;
		pthread_mutex_unlock(&g_lock);
		s->op.token = 0;
		return -1;
	}
	sipu_stat_inc(&g_stats.tx_submitted);
	return 0;
}

static void sipu_recv_done(void *arg, int res)
{
	struct sipu_op *op = (struct sipu_op *) arg;
	struct sipu_state *st = op->st;
	tport_t *tp = NULL;
	int was_zombie;
	int no_rearm = 0;
	if (!st) return;
	st->recv_inflight = 0;
	op->token = 0;
	was_zombie = st->zombie;
	if (!was_zombie) {
		tp = st->tp;
		if (tp && (!st->registered || tport_is_closed(tp))) {
			/* The tport was closed/deregistered while this recv was in flight. */
			tp = NULL;
			no_rearm = 1;
		}
		if (tp && res >= 0) {
			st->have_packet = 1;
			st->pkt_len = res;
			st->pkt_err = 0;
			st->pkt_fromlen = st->recv_msg.msg_namelen;
			memcpy(&st->pkt_from, &st->recv_from, sizeof(st->pkt_from));
			st->in_callback++;
			tport_recv_event(tp);
			st->in_callback--;
		} else if (tp && res < 0) {
			int err = -res;
			if (err == ESHUTDOWN) {
				no_rearm = 1;
			} else if (err == ECANCELED) {
				/* teardown or explicit cancel; re-arm below only if still registered */
			} else if (err == EAGAIN || err == EWOULDBLOCK) {
				/* retry below */
			} else {
				sipu_stat_inc(&g_stats.rx_errors);
				st->have_packet = 1;
				st->pkt_len = 0;
				st->pkt_err = err;
				st->in_callback++;
				su_seterrno(err);
				tport_recv_event(tp);
				st->in_callback--;
			}
		}
	}
	was_zombie = st->zombie;
	if (!was_zombie && !no_rearm && !st->legacy_recv &&
		st->registered && st->managed && st->tp) {
		if (sipu_arm_recv(st) != 0) {
			/* Keep async sends, but return receive to the legacy poll path. */
			st->legacy_recv = 1;
			sipu_stat_inc(&g_stats.fallback_arm);
			sipu_restore_poll(st->tp);
		}
	}
	sipu_op_done(st);
}

static void sipu_retire_send_head(struct sipu_state *st, struct sipu_send *s)
{
	pthread_mutex_lock(&g_lock);
	st->send_inflight = NULL;
	if (st->send_head == s) {
		st->send_head = s->next;
		if (!st->send_head) st->send_tail = NULL;
		if (st->send_count) st->send_count--;
		if (st->send_bytes >= s->len) st->send_bytes -= s->len;
		else st->send_bytes = 0;
		s->next = NULL;
	}
	pthread_mutex_unlock(&g_lock);
}

static void sipu_prepend_send(struct sipu_state *st, struct sipu_send *s)
{
	pthread_mutex_lock(&g_lock);
	s->next = st->send_head;
	st->send_head = s;
	if (!st->send_tail) st->send_tail = s;
	st->send_count++;
	st->send_bytes += s->len;
	pthread_mutex_unlock(&g_lock);
}

static void sipu_send_done(void *arg, int res)
{
	struct sipu_op *op = (struct sipu_op *) arg;
	struct sipu_send *s = (struct sipu_send *) ((char *) op - offsetof(struct sipu_send, op));
	struct sipu_state *st = op->st;
	tport_t *tp = NULL;
	int was_zombie;
	int cont = 0;
	int shut_how = 0;
	int send_ok = 0;
	int last_err = EPIPE;
	int close_after, sdwn_after;
	if (!st) return;
	/* The stack error callback is allowed to destroy the tport.  Retire the
	 * current send from the FIFO before invoking any such callback; otherwise
	 * a reentrant deinit flush could resend/free this same buffer. */
	sipu_state_addref(st);
	sipu_retire_send_head(st, s);
	op->token = 0;
	was_zombie = st->zombie;
	close_after = s->close_after;
	sdwn_after = s->sdwn_after;
	if (!was_zombie) tp = st->tp;
	if (res > 0 && s->sent + (size_t) res < s->len) {
		sipu_stat_add(&g_stats.tx_bytes, (uint64_t) res);
		s->sent += (size_t) res;
		if (!was_zombie) {
			sipu_prepend_send(st, s);
			if (sipu_submit_send(st, s, 0) == 0) {
				sipu_state_unref(st);
				return;
			}
			sipu_retire_send_head(st, s);
			last_err = errno ? errno : EIO;
			sipu_stat_inc(&g_stats.tx_errors);
			if (tp) tport_error_report(tp, last_err, s->have_addr ? &s->addr : NULL);
			cont = !st->zombie;
		} else {
			sipu_stat_inc(&g_stats.tx_errors);
		}
	} else if (res > 0) {
		sipu_stat_add(&g_stats.tx_bytes, (uint64_t) res);
		sipu_stat_inc(&g_stats.tx_completed);
		send_ok = 1;
		cont = !was_zombie && !st->zombie;
	} else if (res == 0) {
		last_err = EPIPE;
		sipu_stat_inc(&g_stats.tx_errors);
		if (!was_zombie && tp)
			tport_error_report(tp, EPIPE, s->have_addr ? &s->addr : NULL);
		cont = !was_zombie && !st->zombie;
	} else if (res < 0) {
		int err = -res;
		if (was_zombie) {
			if (err != ECANCELED && err != ESHUTDOWN)
				sipu_stat_inc(&g_stats.tx_errors);
		} else {
			int retry = 0;
			last_err = err;
			if ((err == EAGAIN || err == EINTR) && s->retries < 100) {
				s->retries++;
				retry = 1;
			}
			if (retry) {
				sipu_prepend_send(st, s);
				if (sipu_submit_send(st, s, 0) == 0) {
					sipu_state_unref(st);
					return;
				}
				sipu_retire_send_head(st, s);
				err = errno ? errno : EIO;
				last_err = err;
			}
			if (err != ECANCELED && err != ESHUTDOWN) {
				sipu_stat_inc(&g_stats.tx_errors);
				if (tp) tport_error_report(tp, err, s->have_addr ? &s->addr : NULL);
				cont = !st->zombie && !(st->tp && tport_is_closed(st->tp));
			}
		}
	}
	if (send_ok && tp && tport_is_secondary(tp) && (close_after || sdwn_after))
		shut_how = close_after ? 2 : 1;
	free(s->buf);
	free(s);
	sipu_op_done(st);
	if (was_zombie) {
		/* Preserve FIFO ordering and close-after semantics on the duplicate
		 * fd without touching a tport that may already be half-destroyed. */
		if (send_ok && (close_after || sdwn_after) && st->io_fd >= 0)
			(void) shutdown(st->io_fd, close_after ? SHUT_RDWR : SHUT_WR);
		if (st->send_head)
			(void) sipu_flush_queued_sends(st, NULL);
	}
	if (!st->zombie) {
		if (!send_ok && (close_after || sdwn_after))
			st->close_queued = 0;
		if (shut_how && tp) {
			st->close_queued = 0;
			sipu_drop_queued_sends(st, tp, EPIPE);
			if (!st->zombie && st->tp == tp)
				(void) tport_shutdown(tp, shut_how);
			cont = 0;
		} else if (tp && st->tp == tp && tport_is_closed(tp)) {
			sipu_drop_queued_sends(st, tp, EPIPE);
			cont = 0;
		} else if (cont) {
			sipu_start_next_send(st, 1);
		} else {
			sipu_drop_queued_sends(st, tp, last_err);
		}
	}
	sipu_state_unref(st);
}

static void sipu_drop_queued_sends(struct sipu_state *st, tport_t *tp, int errcode)
{
	struct sipu_send *q, *next;
	pthread_mutex_lock(&g_lock);
	q = st->send_head;
	st->send_head = st->send_tail = NULL;
	st->send_count = 0;
	st->send_bytes = 0;
	st->close_queued = 0;
	pthread_mutex_unlock(&g_lock);
	while (q) {
		next = q->next;
		if (tp && !st->zombie && st->tp == tp)
			tport_error_report(tp, errcode, q->have_addr ? &q->addr : NULL);
		sipu_stat_inc(&g_stats.tx_errors);
		free(q->buf);
		free(q);
		q = next;
	}
}

static void sipu_start_next_send(struct sipu_state *st, int report_error)
{
	struct sipu_send *s;
	if (!st || st->zombie || st->send_inflight) return;
	if (st->tp && tport_is_closed(st->tp)) {
		sipu_drop_queued_sends(st, st->tp, EPIPE);
		return;
	}
	s = st->send_head;
	if (!s) return;
	if (sipu_submit_send(st, s, 1) != 0) {
		int err = errno ? errno : ENOMEM;
		tport_t *tp = st->tp;
		st->send_head = s->next;
		if (st->send_tail == s) st->send_tail = NULL;
		st->send_count--;
		if (st->send_bytes >= s->len) st->send_bytes -= s->len;
		else st->send_bytes = 0;
		if (s->close_after || s->sdwn_after) st->close_queued = 0;
		sipu_stat_inc(&g_stats.tx_errors);
		if (tp && report_error)
			tport_error_report(tp, err, s->have_addr ? &s->addr : NULL);
		free(s->buf);
		free(s);
		if (st->zombie) return;
		sipu_start_next_send(st, report_error);
		return;
	}
}

static int sipu_udp_recv(tport_t *self)
{
	struct sipu_state *st = sipu_state_get(self);
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) self;
	msg_t *msg;
	msg_iovec_t iovec[msg_n_fragments];
	ssize_t veclen, n;
	su_addrinfo_t *ai;
	su_sockaddr_t *from;
	socklen_t fromlen;
	size_t copied, i;
	uint8_t sample;
	struct sipu_tport_params *tpp;
	int retval;

	if (!st || st->legacy_recv) {
		sipu_state_unref(st);
		return g_orig_udp_recv ? g_orig_udp_recv(self) : 0;
	}
	if (!st->have_packet) {
		/* A readiness/error callback can arrive while the async receive is
		 * still pending; the CQE path will feed tport_recv_event later. */
		sipu_state_unref(st);
		return 0;
	}
	if (st->pkt_err) {
		int err = st->pkt_err;
		st->pkt_err = 0;
		st->have_packet = 0;
		sipu_state_unref(st);
		su_seterrno(err);
		return -1;
	}
	n = st->pkt_len;
	st->pkt_err = 0;
	st->have_packet = 0;
	fromlen = st->pkt_fromlen;
	tpp = sipu_tp_params(self);
	if (tpp && tpp->tpp_drop && (unsigned) su_randint(0, 1000) < tpp->tpp_drop) {
		sipu_state_unref(st);
		return 0;
	}
	if (n <= 1) {
		sipu_state_unref(st);
		return 0;
	}
	veclen = tport_recv_iovec(self, &p->tp_msg, iovec, (size_t) n, 1);
	if (veclen == -1) {
		sipu_state_unref(st);
		return -1;
	}
	msg = p->tp_msg;
	ai = msg_addrinfo(msg);
	if (!ai || !ai->ai_addr || fromlen > ai->ai_addrlen) {
		msg_destroy(msg);
		p->tp_msg = NULL;
		sipu_state_unref(st);
		su_seterrno(EINVAL);
		return -1;
	}
	memcpy(ai->ai_addr, &st->pkt_from, fromlen);
	ai->ai_addrlen = fromlen;
	from = (su_sockaddr_t *) ai->ai_addr;
	SU_CANONIZE_SOCKADDR(from);
	copied = 0;
	for (i = 0; i < (size_t) veclen && copied < (size_t) n; i++) {
		size_t seg = iovec[i].mv_len;
		if (seg > (size_t) n - copied) seg = (size_t) n - copied;
		if (seg) memcpy(iovec[i].mv_base, st->recv_buf + copied, seg);
		copied += seg;
	}
	if (copied != (size_t) n) {
		msg_destroy(msg);
		p->tp_msg = NULL;
		sipu_state_unref(st);
		su_seterrno(EIO);
		return -1;
	}
	sipu_stat_inc(&g_stats.rx_packets);
	sipu_stat_add(&g_stats.rx_bytes, (uint64_t) n);
	tport_recv_bytes(self, n, n);
	{
		struct sipu_master_tail *mt = sipu_master_tail(self);
		if (mt && mt->mr_dump_file)
			tport_dump_iovec(self, msg, (size_t) n, iovec, (size_t) veclen, "recv", "from");
		if (mt && mt->mr_capt_sock && g_capture_in_udp)
			tport_capt_msg(self, msg, (size_t) n, iovec, (size_t) veclen, "recv");
	}
	sample = st->recv_buf[0];
	msg_recv_commit(msg, (usize_t) n, 1);
	if ((sample & 0xf8) == 0xf8) {
		if (tport_can_recv_sigcomp(self)) {
			/* A compressor became active after state creation; we do not
			 * keep the version-specific tp_comp offset.  Yield to legacy
			 * polling rather than passing a NULL compressor context. */
			st->legacy_recv = 1;
			sipu_stat_inc(&g_stats.fallback_sigcomp);
			sipu_restore_poll(self);
			msg_destroy(msg);
			p->tp_msg = NULL;
			retval = 0;
		} else {
			retval = tport_recv_comp_dgram(self, NULL, &p->tp_msg, from, fromlen);
		}
	} else if ((sample == 0 || sample == 1) && tport_recv_stun_dgram) {
		retval = tport_recv_stun_dgram(self, &p->tp_msg, from, fromlen);
	} else {
		retval = 0;
	}
	sipu_state_unref(st);
	return retval;
}

static ssize_t sipu_udp_send(tport_t const *self, msg_t *msg, msg_iovec_t iov[], size_t iovused)
{
	struct sipu_state *st = sipu_state_get((tport_t *) self);
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) self;
	struct sipu_send *s;
	size_t total = 0, i, off = 0, max_payload;
	su_addrinfo_t *ai;
	unsigned ai_flags = 0;
	if (!st) {
		return g_orig_udp_send ? g_orig_udp_send(self, msg, iov, iovused) : -1;
	}
	if (st->zombie || !st->managed || !st->port) {
		ssize_t rc = g_orig_udp_send ? g_orig_udp_send(self, msg, iov, iovused) : -1;
		sipu_state_unref(st);
		return rc;
	}
	ai = msg_addrinfo(msg);
	if (ai) ai_flags = ai->ai_flags;
	for (i = 0; i < iovused; i++) {
		if (iov[i].mv_len > SIPU_RECV_BUFSIZE - total) {
			sipu_state_unref(st);
			su_seterrno(EMSGSIZE);
			return -1;
		}
		total += iov[i].mv_len;
	}
	if (total == 0) {
		sipu_state_unref(st);
		return 0;
	}
	/* Match tport_send_dgram(): clear a stale socket error before sending. */
	(void) su_soerror(st->io_fd);
	if (st->close_queued) {
		sipu_state_unref(st);
		su_seterrno(EPIPE);
		return -1;
	}
	if (st->send_count >= SIPU_MAX_SEND_QUEUE_COUNT ||
		st->send_bytes + total > SIPU_MAX_SEND_QUEUE_BYTES) {
		sipu_stat_inc(&g_stats.send_queue_full);
		sipu_state_unref(st);
		su_seterrno(ENOBUFS);
		return -1;
	}
	s = calloc(1, sizeof(*s));
	if (!s) {
		sipu_state_unref(st);
		su_seterrno(ENOMEM);
		return -1;
	}
	if (sipu_decode_addr(self, msg, s) < 0) {
		free(s);
		sipu_state_unref(st);
		su_seterrno(EINVAL);
		return -1;
	}
	max_payload = (s->have_addr ? s->addr.su_family : p->tp_addrinfo->ai_family) == AF_INET6 ? 65527 : 65507;
	if (total > max_payload) {
		free(s);
		sipu_state_unref(st);
		su_seterrno(EMSGSIZE);
		return -1;
	}
	s->buf = malloc(total);
	if (!s->buf) {
		free(s);
		sipu_state_unref(st);
		su_seterrno(ENOMEM);
		return -1;
	}
	for (i = 0; i < iovused; i++) {
		if (iov[i].mv_len) memcpy(s->buf + off, iov[i].mv_base, iov[i].mv_len);
		off += iov[i].mv_len;
	}
	s->len = total;
	/* Upstream honors TP_AI_CLOSE/SHUTDOWN only on secondary tports;
	 * primaries must continue to accept subsequent sends. */
	s->close_after = tport_is_secondary(self) && (ai_flags & TP_AI_CLOSE) != 0;
	s->sdwn_after = tport_is_secondary(self) && (ai_flags & TP_AI_SHUTDOWN) != 0;
	if (s->close_after || s->sdwn_after) st->close_queued = 1;
	s->next = NULL;
	if (st->send_tail) st->send_tail->next = s;
	else st->send_head = s;
	st->send_tail = s;
	st->send_count++;
	st->send_bytes += total;
	if (!st->send_inflight && st->send_head == s) {
		if (sipu_submit_send(st, s, 1) != 0) {
			int err = errno ? errno : ENOMEM;
			st->send_head = s->next;
			st->send_tail = NULL;
			st->send_count--;
			st->send_bytes -= s->len;
			st->close_queued = 0;
			free(s->buf);
			free(s);
			sipu_state_unref(st);
			su_seterrno(err);
			return -1;
		}
	}
	/* Defer close/shutdown until the queued datagram completion actually
	 * retires; clearing the flags prevents tport_send_msg() from closing the
	 * socket before earlier FIFO sends have been written. */
	if (ai) ai->ai_flags &= ~(TP_AI_CLOSE | TP_AI_SHUTDOWN);
	sipu_state_unref(st);
	return (ssize_t) total;
}

/* ---- vtable wrappers ---- */

static int sipu_udp_init_primary(tport_primary_t *pri, tp_name_t tpn[1], su_addrinfo_t *ai,
								  tagi_t const *tags, char const **return_culprit);

static struct sipu_state *sipu_state_create_internal(tport_t *tp, int fd)
{
	struct sipu_state *st;
	struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
	su_root_t *root;
	su_port_t *port;
	tport_t *primary;
	if (!g_enabled || !g_installed || fd < 0) return NULL;
	if (tport_can_recv_sigcomp(tp) || tport_can_send_sigcomp(tp)) {
		sipu_stat_inc(&g_stats.fallback_sigcomp);
		return NULL;
	}
	if (tport_is_secondary(tp) && p->tp_pri) {
		primary = (tport_t *) p->tp_pri;
		if (tport_can_recv_sigcomp(primary) || tport_can_send_sigcomp(primary)) {
			sipu_stat_inc(&g_stats.fallback_sigcomp);
			return NULL;
		}
	}
	root = sipu_tp_root(tp);
	port = sipu_root_port(root);
	if (!port || !swu_port_is_io_uring(port)) {
		sipu_stat_inc(&g_stats.fallback_no_port);
		return NULL;
	}
	st = calloc(1, sizeof(*st));
	if (!st) return NULL;
	st->tp = tp;
	st->fd = fd;
	st->io_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (st->io_fd < 0) {
		free(st);
		sipu_stat_inc(&g_stats.fallback_dup);
		return NULL;
	}
	st->port = port;
	st->managed = 1;
	st->refs = 1;
	st->recv_op.st = st;
	st->recv_op.kind = SIPU_OP_RECV;
	pthread_mutex_lock(&g_lock);
	st->hash_next = g_buckets[sipu_hash_ptr(tp)];
	g_buckets[sipu_hash_ptr(tp)] = st;
	pthread_mutex_unlock(&g_lock);
	sipu_stat_inc(&g_stats.state_created);
	return st;
}

static void sipu_state_create(tport_t *tp, int fd)
{
	(void) sipu_state_create_internal(tp, fd);
}

static void sipu_state_destroy(tport_t *tp)
{
	unsigned b;
	struct sipu_state **pp, *st = NULL;
	uint64_t recv_token = 0;
	su_port_t *port = NULL;
	if (!tp) return;
	b = sipu_hash_ptr(tp);
	pthread_mutex_lock(&g_lock);
	for (pp = &g_buckets[b]; *pp; pp = &(*pp)->hash_next) {
		if ((*pp)->tp == tp) {
			st = *pp;
			*pp = st->hash_next;
			st->hash_next = NULL;
			port = st->port;
			if (st->recv_inflight && st->recv_op.token) recv_token = st->recv_op.token;
			st->tp = NULL;
			st->port = NULL;
			st->zombie = 1;
			st->registered = 0;
			/* The map reference becomes a local reference until the
			 * pending queue is detached, so a concurrent completion cannot
			 * free st underneath this function. */
			break;
		}
	}
	pthread_mutex_unlock(&g_lock);
	if (!st) return;
	/* Flush accepted queued sends synchronously when no send is in flight;
	 * otherwise the in-flight completion flushes the remaining FIFO in order.
	 * The in-flight send SQE is allowed to finish from the zombie path. */
	if (!st->send_inflight && st->send_head)
		(void) sipu_flush_queued_sends(st, NULL);
	if (recv_token && port) (void) swu_port_async_cancel(port, recv_token);
	sipu_state_unref(st);
}

static int sipu_udp_init_primary_body(tport_primary_t *pri, tp_name_t tpn[1], su_addrinfo_t *ai,
									  tagi_t const *tags, char const **return_culprit,
									  int (*orig)(tport_primary_t *, tp_name_t *, su_addrinfo_t *, tagi_t const *, char const **))
{
	int rc = orig ? orig(pri, tpn, ai, tags, return_culprit) : -1;
	if (rc == 0) {
		tport_t *tp = (tport_t *) pri;
		struct sipu_tport_prefix *p = (struct sipu_tport_prefix *) tp;
		sipu_state_create(tp, (int) p->tp_socket);
	}
	return rc;
}

static int sipu_udp_init_primary(tport_primary_t *pri, tp_name_t tpn[1], su_addrinfo_t *ai,
								 tagi_t const *tags, char const **return_culprit)
{
	return sipu_udp_init_primary_body(pri, tpn, ai, tags, return_culprit, g_orig_udp_init_primary);
}

static int sipu_udp_client_init_primary(tport_primary_t *pri, tp_name_t tpn[1], su_addrinfo_t *ai,
										tagi_t const *tags, char const **return_culprit)
{
	return sipu_udp_init_primary_body(pri, tpn, ai, tags, return_culprit, g_orig_udp_client_init_primary);
}

static void sipu_udp_deinit_primary(tport_primary_t *pri)
{
	sipu_state_destroy((tport_t *) pri);
	if (g_orig_udp_deinit_primary) g_orig_udp_deinit_primary(pri);
}

static int sipu_udp_init_secondary(tport_t *self, int socket, int accepted, char const **reason)
{
	int rc = g_orig_udp_init_secondary ? g_orig_udp_init_secondary(self, socket, accepted, reason) : 0;
	if (rc == 0) sipu_state_create(self, socket);
	return rc;
}

static void sipu_udp_deinit_secondary(tport_t *self)
{
	sipu_state_destroy(self);
	if (g_orig_udp_deinit_secondary) g_orig_udp_deinit_secondary(self);
}

static int sipu_udp_recv_entry(tport_t *self)
{
	return sipu_udp_recv(self);
}

static ssize_t sipu_udp_send_entry(tport_t const *self, msg_t *msg, msg_iovec_t iov[], size_t iovused)
{
	return sipu_udp_send(self, msg, iov, iovused);
}

static int sipu_flush_queued_sends(struct sipu_state *st, tport_t *tp)
{
	struct sipu_send *s, *next, *keep = st->send_inflight;
	int shut_how = 0;
	int fd = st->io_fd >= 0 ? st->io_fd : st->fd;
	for (s = st->send_head; s; s = next) {
		ssize_t rc;
		next = s->next;
		if (s == keep) continue;
		{
			struct iovec iov;
			struct msghdr mh;
			size_t rem = s->len - s->sent;
			iov.iov_base = s->buf + s->sent;
			iov.iov_len = rem;
			memset(&mh, 0, sizeof(mh));
			mh.msg_name = s->have_addr ? (void *) &s->addr : NULL;
			mh.msg_namelen = s->have_addr ? s->addrlen : 0;
			mh.msg_iov = &iov;
			mh.msg_iovlen = 1;
			rc = rem ? sendmsg(fd, &mh, MSG_NOSIGNAL) : 0;
		}
		if (rc >= 0) {
			/* Direct synchronous flush is not an io_uring TX completion;
			 * tx_completed tracks async CQE completions only. */
			sipu_stat_add(&g_stats.tx_bytes, (uint64_t) rc);
		} else {
			sipu_stat_inc(&g_stats.tx_errors);
		}
		if (s->close_after || s->sdwn_after) {
			if (rc >= 0 && (size_t) rc == s->len - s->sent)
				shut_how = s->close_after ? 2 : 1;
			else
				shut_how = 0;
		}
		free(s->buf);
		free(s);
	}
	if (keep) {
		keep->next = NULL;
		st->send_head = keep;
		st->send_tail = NULL;
		st->send_count = 1;
		st->send_bytes = keep->len;
		st->close_queued = keep->close_after || keep->sdwn_after;
	} else {
		st->send_head = st->send_tail = NULL;
		st->send_count = 0;
		st->send_bytes = 0;
		st->close_queued = 0;
	}
	if (shut_how) {
		if (tp && tport_is_secondary(tp))
			(void) tport_shutdown(tp, shut_how);
		else if (!tp && fd >= 0)
			(void) shutdown(fd, shut_how == 2 ? SHUT_RDWR : SHUT_WR);
	}
	return 0;
}

static void sipu_fallback_state(struct sipu_state *st)
{
	unsigned b;
	struct sipu_state **pp;
	su_port_t *port;
	tport_t *tp;
	uint64_t cancel_token = 0;
	if (!st) return;
	port = st->port;
	tp = st->tp;
	if (st->recv_inflight && st->recv_op.token) cancel_token = st->recv_op.token;
	b = sipu_hash_ptr(tp);
	pthread_mutex_lock(&g_lock);
	for (pp = &g_buckets[b]; *pp; pp = &(*pp)->hash_next) {
		if (*pp == st) {
			*pp = st->hash_next;
			st->hash_next = NULL;
			break;
		}
	}
	st->tp = NULL;
	st->port = NULL;
	st->zombie = 1;
	st->managed = 0;
	st->registered = 0;
	/* The map reference becomes the caller's reference released by the hook. */
	pthread_mutex_unlock(&g_lock);
	/* Preserve accepted sends: with no send in flight, flush queued messages
	 * synchronously (including close/shutdown ordering); otherwise let the
	 * in-flight completion flush the remaining FIFO in order. */
	if (tp && !st->send_inflight && st->send_head)
		(void) sipu_flush_queued_sends(st, tp);
	if (cancel_token && port) (void) swu_port_async_cancel(port, cancel_token);
	sipu_stat_inc(&g_stats.fallback_arm);
	/* Drop the map reference now (caller's state_get ref is released by caller). */
	sipu_state_unref(st);
}

int sipu_tport_on_port_register(su_port_t *port, void *arg, int fd, short *events)
{
	struct sipu_state *st;
	if (!g_enabled || !g_installed || !arg || !events) return 0;
	st = sipu_state_get((tport_t *) arg);
	if (!st) return 0;
	if (st->zombie || st->fd != fd || st->port != port) {
		if (!st->zombie && (st->port != port || st->fd != fd)) sipu_fallback_state(st);
		sipu_state_unref(st);
		return 0;
	}
	if (st->legacy_recv) {
		sipu_state_unref(st);
		return 0;
	}
	if (!(*events & POLLIN)) {
		/* Connection still in progress (e.g. non-blocking connect). */
		sipu_state_unref(st);
		return 0;
	}
	if (!st->registered) st->registered = 1;
	if (!st->recv_inflight && sipu_arm_recv(st) != 0) {
		sipu_fallback_state(st);
		sipu_state_unref(st);
		return 0;
	}
	if (st->recv_inflight) {
		*events &= (short) ~POLLIN;
		sipu_stat_inc(&g_stats.poll_filtered);
	}
	sipu_state_unref(st);
	return 1;
}

int sipu_tport_on_port_eventmask(su_port_t *port, void *arg, int fd, short *events)
{
	struct sipu_state *st;
	if (!g_enabled || !g_installed || !arg || !events) return 0;
	st = sipu_state_get((tport_t *) arg);
	if (!st) return 0;
	if (st->zombie || st->fd != fd || st->port != port) {
		if (!st->zombie && (st->port != port || st->fd != fd)) sipu_fallback_state(st);
		sipu_state_unref(st);
		return 0;
	}
	if (st->legacy_recv) {
		sipu_state_unref(st);
		return 0;
	}
	if (*events & POLLIN) {
		if (!st->registered) st->registered = 1;
		if (!st->recv_inflight && sipu_arm_recv(st) != 0) {
			sipu_fallback_state(st);
			sipu_state_unref(st);
			return 0;
		}
		if (st->recv_inflight) *events &= (short) ~POLLIN;
	} else {
		st->registered = 0;
		if (st->recv_inflight && st->recv_op.token) {
			(void) swu_port_async_cancel(st->port, st->recv_op.token);
		}
	}
	sipu_state_unref(st);
	return 1;
}

void sipu_tport_on_port_deregister(void *arg, int fd)
{
	struct sipu_state *st;
	if (!g_enabled || !g_installed || !arg) return;
	st = sipu_state_get((tport_t *) arg);
	if (!st) return;
	if (!st->zombie && st->fd == fd) {
		st->registered = 0;
		if (st->recv_inflight && st->recv_op.token) {
			(void) swu_port_async_cancel(st->port, st->recv_op.token);
		}
	}
	sipu_state_unref(st);
}

void sipu_tport_on_port_deinit(su_port_t *port)
{
	struct sipu_state *free_list = NULL, *next_free = NULL;
	unsigned b;
	if (!port) return;
	pthread_mutex_lock(&g_lock);
	for (b = 0; b < SIPU_BUCKETS; b++) {
		struct sipu_state **pp = &g_buckets[b];
		while (*pp) {
			struct sipu_state *st = *pp;
			if (st->port != port) {
				pp = &st->hash_next;
				continue;
			}
			*pp = st->hash_next;
			st->hash_next = NULL;
			st->tp = NULL;
			st->port = NULL;
			st->zombie = 1;
			st->managed = 0;
			st->registered = 0;
			st->refs--;
			if (st->refs == 0 && st->ops == 0) {
				st->hash_next = free_list;
				free_list = st;
			}
		}
	}
	pthread_mutex_unlock(&g_lock);
	while (free_list) {
		next_free = free_list->hash_next;
		sipu_state_free(free_list);
		sipu_stat_inc(&g_stats.state_destroyed);
		free_list = next_free;
	}
}

void sipu_tport_install(int enabled)
{
	int major = 0, minor = 0, patch = 0;
	int ver_ok;
	if (g_install_attempted) {
		/* Runtime disable after vtable registration would leave managed
		 * states on the shim hooks without receive rearm/filtering. */
		return;
	}
	g_install_attempted = 1;
	if (!enabled) {
		g_enabled = 0;
		sipu_stat_inc(&g_stats.fallback_disabled);
		return;
	}
	if (sscanf(SOFIA_SIP_VERSION, "%d.%d.%d", &major, &minor, &patch) != 3) {
		major = minor = patch = -1;
	}
	/* 1.13.17 (local build) through 1.13.20 (target pin) were ABI-checked for
	 * the tport prefix/vtable used here.  Refuse unknown versions instead of
	 * reading a possibly extended structure. */
	ver_ok = major == 1 && minor == 13 && patch >= 17 && patch <= 20;
	if (!ver_ok) {
		sipu_stat_inc(&g_stats.fallback_version);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: packet io_uring disabled: sofia-sip %s is outside the reviewed 1.13.17-1.13.20 ABI range\n", SOFIA_SIP_VERSION);
		return;
	}
	{
		int hdr_modern = patch >= 18;
		int rt_modern = &tport_reload_tls != NULL;
		if (hdr_modern != rt_modern) {
			sipu_stat_inc(&g_stats.fallback_version);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "sofia: packet io_uring disabled: runtime libsofia-sip capture ABI conflicts with %s headers\n",
							  SOFIA_SIP_VERSION);
			return;
		}
		g_capture_in_udp = !rt_modern;
	}
	memcpy(&g_udp_vtable, &tport_udp_vtable, sizeof(g_udp_vtable));
	memcpy(&g_udp_client_vtable, &tport_udp_client_vtable, sizeof(g_udp_client_vtable));
	g_tport_size = g_udp_vtable.vtp_secondary_size;
	if (!g_tport_size || (g_tport_size & 7) ||
		!g_udp_vtable.vtp_name || strcmp(g_udp_vtable.vtp_name, "udp") != 0 ||
		!g_udp_vtable.vtp_init_primary || !g_udp_vtable.vtp_recv || !g_udp_vtable.vtp_send ||
		!g_udp_client_vtable.vtp_init_primary ||
		g_udp_vtable.vtp_secondary_size != g_udp_client_vtable.vtp_secondary_size) {
		sipu_stat_inc(&g_stats.fallback_version);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: packet io_uring disabled: unexpected tport vtable (size=%zu)\n", g_tport_size);
		return;
	}
	g_orig_udp_init_primary = g_udp_vtable.vtp_init_primary;
	g_orig_udp_client_init_primary = g_udp_client_vtable.vtp_init_primary;
	g_orig_udp_init_secondary = g_udp_vtable.vtp_init_secondary;
	g_orig_udp_deinit_primary = g_udp_vtable.vtp_deinit_primary;
	g_orig_udp_deinit_secondary = g_udp_vtable.vtp_deinit_secondary;
	g_orig_udp_recv = g_udp_vtable.vtp_recv;
	g_orig_udp_send = g_udp_vtable.vtp_send;
	g_udp_vtable.vtp_init_primary = sipu_udp_init_primary;
	g_udp_client_vtable.vtp_init_primary = sipu_udp_client_init_primary;
	g_udp_vtable.vtp_deinit_primary = sipu_udp_deinit_primary;
	g_udp_client_vtable.vtp_deinit_primary = sipu_udp_deinit_primary;
	g_udp_vtable.vtp_init_secondary = sipu_udp_init_secondary;
	g_udp_client_vtable.vtp_init_secondary = sipu_udp_init_secondary;
	g_udp_vtable.vtp_deinit_secondary = sipu_udp_deinit_secondary;
	g_udp_client_vtable.vtp_deinit_secondary = sipu_udp_deinit_secondary;
	g_udp_vtable.vtp_recv = sipu_udp_recv_entry;
	g_udp_client_vtable.vtp_recv = sipu_udp_recv_entry;
	g_udp_vtable.vtp_send = sipu_udp_send_entry;
	g_udp_client_vtable.vtp_send = sipu_udp_send_entry;
	if (tport_register_type(&g_udp_vtable) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: packet io_uring UDP vtable registration failed\n");
		return;
	}
	/* The server vtable now points into this module: mark installed even if
	 * the client vtable registration below fails so unload stays blocked. */
	g_installed = 1;
	if (tport_register_type(&g_udp_client_vtable) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: packet io_uring UDP client vtable registration failed; falling back\n");
		return;
	}
	g_enabled = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					  "sofia: packet io_uring UDP transport installed (sofia-sip %s)\n", SOFIA_SIP_VERSION);
}

int sipu_tport_is_installed(void)
{
	return g_installed;
}

#define SIPU_STAT_LOAD(f) ((unsigned long long) __atomic_load_n(&g_stats.f, __ATOMIC_RELAXED))

int sipu_tport_format_stats(char *buf, size_t buflen)
{
	if (!buf || !buflen) return -1;
	return snprintf(buf, buflen,
					"packet_io: enabled=%d installed=%d\n"
					"rx_packets=%llu rx_bytes=%llu rx_errors=%llu\n"
					"tx_submitted=%llu tx_completed=%llu tx_bytes=%llu tx_errors=%llu\n"
					"arm_errors=%llu submit_errors=%llu send_queue_full=%llu\n"
					"fallback: disabled=%llu version=%llu sigcomp=%llu no_port=%llu dup=%llu arm=%llu\n"
					"poll_filtered=%llu states_created=%llu states_destroyed=%llu\n",
					g_enabled, g_installed,
					SIPU_STAT_LOAD(rx_packets),
					SIPU_STAT_LOAD(rx_bytes),
					SIPU_STAT_LOAD(rx_errors),
					SIPU_STAT_LOAD(tx_submitted),
					SIPU_STAT_LOAD(tx_completed),
					SIPU_STAT_LOAD(tx_bytes),
					SIPU_STAT_LOAD(tx_errors),
					SIPU_STAT_LOAD(arm_errors),
					SIPU_STAT_LOAD(submit_errors),
					SIPU_STAT_LOAD(send_queue_full),
					SIPU_STAT_LOAD(fallback_disabled),
					SIPU_STAT_LOAD(fallback_version),
					SIPU_STAT_LOAD(fallback_sigcomp),
					SIPU_STAT_LOAD(fallback_no_port),
					SIPU_STAT_LOAD(fallback_dup),
					SIPU_STAT_LOAD(fallback_arm),
					SIPU_STAT_LOAD(poll_filtered),
					SIPU_STAT_LOAD(state_created),
					SIPU_STAT_LOAD(state_destroyed));
}

#else /* !__linux__ */

int sipu_tport_is_installed(void)
{
	return 0;
}

void sipu_tport_install(int enabled)
{
	(void) enabled;
}

int sipu_tport_on_port_register(void *port, void *arg, int fd, short *events)
{
	(void) port; (void) arg; (void) fd; (void) events;
	return 0;
}

int sipu_tport_on_port_eventmask(void *port, void *arg, int fd, short *events)
{
	(void) port; (void) arg; (void) fd; (void) events;
	return 0;
}

void sipu_tport_on_port_deregister(void *arg, int fd)
{
	(void) arg; (void) fd;
}

int sipu_tport_format_stats(char *buf, size_t buflen)
{
	if (buf && buflen) return snprintf(buf, buflen, "packet_io: unsupported on this platform\n");
	return -1;
}

#endif /* __linux__ */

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
