/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2014, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * Software distributed under the License is distributed on an "AS IS" basis,
 * WITHOUT WARRANTY OF ANY KIND, either express or implied. See the License
 * for the specific language governing rights and limitations under the
 * License.
 *
 * The Original Code is FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is
 * Anthony Minessale II <anthm@freeswitch.org>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Anthony Minessale II <anthm@freeswitch.org>
 * Seven Du <dujinfang@gmail.com>
 *
 *
 * mod_event_socket.c -- Socket Controlled Event Handler
 *
 */
#include <switch.h>

/*
 * Optional Linux io_uring path for the self-managed ESL TCP listener and
 * client sockets (accept, read, write and poll wakeups).
 *
 * Feature switch (default off; the traditional threaded/poll path is used
 * unless explicitly enabled):
 *   - environment variable: FS_EVENT_SOCKET_IO_URING=1
 *   - event_socket.conf: <param name="io-uring" value="true"/>
 *
 * When enabled, raw io_uring syscalls (io_uring_setup, io_uring_enter) are
 * used for the listening socket ACCEPT and for per-listener nonblocking RECV,
 * SEND and POLL wakeups. If the syscall, an opcode or a ring is unavailable,
 * every operation automatically falls back to switch_socket_* / switch_poll.
 *
 * Ownership / lifecycle rules:
 *   - Kernel-visible buffers belong to the ring until their matching CQE is
 *     reaped or an ASYNC_CANCEL has completed. They are never reused or freed
 *     while a request is in flight.
 *   - sqe->user_data encodes a magic tag, op kind, sequence and ring
 *     generation. CQEs with a mismatched generation/kind/sequence are ignored.
 *   - EAGAIN/EINTR and partial reads/writes are handled explicitly; a partial
 *     write advances the owned buffer and SEND resumes from the new offset.
 *   - Ring teardown cancels any remaining in-flight request, tracks and
 *     drains the ASYNC_CANCEL SQEs/CQEs themselves, and only then frees
 *     buffers. If completion of any request, cancel or timeout cannot be
 *     confirmed, the ring, its mappings and kernel-visible buffers are
 *     intentionally leaked instead of being unmapped/freed or reused (avoids
 *     a use-after-free in the kernel).
 */
#if defined(__linux__) && defined(__has_include)
# if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#  include <linux/io_uring.h>
#  include <sys/syscall.h>
#  define FS_ES_IO_URING_HEADER 1
# endif
#endif

#if defined(FS_ES_IO_URING_HEADER)
/* Older/minimal headers and libc syscall lists may lack some modern UAPI
 * names. Provide the stable numeric values so header-present builds compile
 * and fall back at runtime when the kernel rejects an opcode. */
#if !defined(__NR_io_uring_setup) || !defined(__NR_io_uring_enter)
# if defined(__x86_64__) || defined(__i386__) || defined(__aarch64__) || \
	 defined(__powerpc__) || defined(__powerpc64__) || defined(__s390x__) || \
	 defined(__riscv) || defined(__loongarch__)
#  ifndef __NR_io_uring_setup
#   define __NR_io_uring_setup 425
#  endif
#  ifndef __NR_io_uring_enter
#   define __NR_io_uring_enter 426
#  endif
# endif
#endif
#ifndef IORING_ENTER_GETEVENTS
#define IORING_ENTER_GETEVENTS (1U << 0)
#endif
#ifndef IORING_FEAT_SINGLE_MMAP
#define IORING_FEAT_SINGLE_MMAP (1U << 0)
#endif
#ifndef IORING_OFF_SQ_RING
#define IORING_OFF_SQ_RING 0ULL
#endif
#ifndef IORING_OFF_CQ_RING
#define IORING_OFF_CQ_RING 0x8000000ULL
#endif
#ifndef IORING_OFF_SQES
#define IORING_OFF_SQES 0x10000000ULL
#endif
#ifndef IOSQE_IO_LINK
#define IOSQE_IO_LINK (1U << 2)
#endif
#ifndef IORING_OP_POLL_ADD
#define IORING_OP_POLL_ADD 6
#endif
#ifndef IORING_OP_TIMEOUT
#define IORING_OP_TIMEOUT 11
#endif
#ifndef IORING_OP_ACCEPT
#define IORING_OP_ACCEPT 13
#endif
#ifndef IORING_OP_ASYNC_CANCEL
#define IORING_OP_ASYNC_CANCEL 14
#endif
#ifndef IORING_OP_LINK_TIMEOUT
#define IORING_OP_LINK_TIMEOUT 15
#endif
#ifndef IORING_OP_SEND
#define IORING_OP_SEND 26
#endif
#ifndef IORING_OP_RECV
#define IORING_OP_RECV 27
#endif
#if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
# define FS_ES_IO_URING_SUPPORTED 1
#endif
#endif /* FS_ES_IO_URING_HEADER */
#ifndef FS_ES_IO_URING_SUPPORTED
#define FS_ES_IO_URING_SUPPORTED 0
#endif

#if FS_ES_IO_URING_SUPPORTED
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>
#include <time.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

#define CMD_BUFLEN 1024 * 1000
#define MAX_QUEUE_LEN 100000
#define MAX_MISSED 500
#define MAX_CONTENT_LENGTH (16 * 1024 * 1024)

SWITCH_MODULE_LOAD_FUNCTION(mod_event_socket_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_event_socket_shutdown);
SWITCH_MODULE_RUNTIME_FUNCTION(mod_event_socket_runtime);
SWITCH_MODULE_DEFINITION(mod_event_socket, mod_event_socket_load, mod_event_socket_shutdown, mod_event_socket_runtime);

static char *MARKER = "1";

typedef enum {
	LFLAG_AUTHED = (1 << 0),
	LFLAG_RUNNING = (1 << 1),
	LFLAG_EVENTS = (1 << 2),
	LFLAG_LOG = (1 << 3),
	LFLAG_FULL = (1 << 4),
	LFLAG_MYEVENTS = (1 << 5),
	LFLAG_SESSION = (1 << 6),
	LFLAG_ASYNC = (1 << 7),
	LFLAG_STATEFUL = (1 << 8),
	LFLAG_OUTBOUND = (1 << 9),
	LFLAG_LINGER = (1 << 10),
	LFLAG_HANDLE_DISCO = (1 << 11),
	LFLAG_CONNECTED = (1 << 12),
	LFLAG_RESUME = (1 << 13),
	LFLAG_AUTH_EVENTS = (1 << 14),
	LFLAG_ALL_EVENTS_AUTHED = (1 << 15),
	LFLAG_ALLOW_LOG = (1 << 16)
} event_flag_t;

typedef enum {
	EVENT_FORMAT_PLAIN,
	EVENT_FORMAT_XML,
	EVENT_FORMAT_JSON
} event_format_t;

struct listener {
	switch_socket_t *sock;
	switch_queue_t *event_queue;
	switch_queue_t *log_queue;
	switch_memory_pool_t *pool;
	event_format_t format;
	switch_mutex_t *flag_mutex;
	switch_mutex_t *filter_mutex;
	uint32_t flags;
	switch_log_level_t level;
	char *ebuf;
	uint8_t event_list[SWITCH_EVENT_ALL + 1];
	uint8_t allowed_event_list[SWITCH_EVENT_ALL + 1];
	switch_hash_t *event_hash;
	switch_hash_t *allowed_event_hash;
	switch_hash_t *allowed_api_hash;
	switch_thread_rwlock_t *rwlock;
	switch_core_session_t *session;
	int lost_events;
	int lost_logs;
	time_t last_flush;
	time_t expire_time;
	uint32_t timeout;
	uint32_t id;
	switch_sockaddr_t *sa;
	char remote_ip[50];
	switch_port_t remote_port;
	switch_event_t *filters;
	time_t linger_timeout;
	struct listener *next;
	switch_pollfd_t *pollfd;
	uint8_t lock_acquired;
	uint8_t finished;
#if FS_ES_IO_URING_SUPPORTED
	struct es_uring *ring_in;
	struct es_uring *ring_out;
	switch_mutex_t *send_mutex;
	/* Sticky flag: socket had unconfirmed kernel requests or a leaked ring. */
	uint8_t io_quarantined;
#endif
};

typedef struct listener listener_t;

static struct {
	switch_mutex_t *listener_mutex;
	switch_event_node_t *node;
	int debug;
} globals;

static struct {
	switch_socket_t *sock;
	switch_mutex_t *sock_mutex;
	listener_t *listeners;
	uint8_t ready;
} listen_list;

#define MAX_ACL 100

static struct {
	switch_mutex_t *mutex;
	char *ip;
	uint16_t port;
	char *password;
	int done;
	int threads;
	char *acl[MAX_ACL];
	uint32_t acl_count;
	uint32_t id;
	int nat_map;
	int stop_on_bind_error;
	/* Opt-in io_uring transport; default 0 preserves traditional IO.
	   Enabled by FS_EVENT_SOCKET_IO_URING=1 or event_socket.conf io-uring=true. */
	int io_uring;
} prefs;


/*
 * Optional io_uring transport for ESL listener sockets.
 *
 * Events on a listener are handled by one listener thread, while replies from
 * api_exec(), send_disconnect() and kill_listener() may come from other
 * threads. ring_in (recv + poll wakeups) is owned exclusively by the listener
 * thread; ring_out (send) is serialized by listener->send_mutex.
 */
#if FS_ES_IO_URING_SUPPORTED

#define ES_URING_ENTRIES 8
#define ES_URING_RECV_BUF 16384
#define ES_URING_UD_MAGIC 0xA5u
#define ES_URING_INTERNAL_ERR (-1000000)

typedef enum {
	ES_URING_OP_RECV = 1,
	ES_URING_OP_SEND,
	ES_URING_OP_POLL,
	ES_URING_OP_TIMEOUT,
	ES_URING_OP_ACCEPT,
	ES_URING_OP_CANCEL
} es_uring_op_t;

typedef struct es_uring_expect {
	es_uring_op_t op;
	uint32_t seq;
	uint64_t ud;
	int seen;
	int res;
} es_uring_expect_t;

typedef struct es_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
} es_uring_timespec_t;

typedef char es_uring_timespec_size_check[(sizeof(es_uring_timespec_t) == 16) ? 1 : -1];

typedef struct es_uring {
	int ring_fd;
	struct io_uring_params params;
	void *sq_ring;
	size_t sq_ring_sz;
	void *cq_ring;
	size_t cq_ring_sz;
	int single_mmap;
	struct io_uring_sqe *sqes;
	size_t sqes_sz;
	unsigned *sq_head;
	unsigned *sq_tail;
	unsigned *sq_mask;
	unsigned *sq_array;
	unsigned *cq_head;
	unsigned *cq_tail;
	unsigned *cq_mask;
	struct io_uring_cqe *cqes;
	uint8_t generation;
	uint8_t broken;
	uint8_t op_unsupported;
	uint32_t seq;
	uint64_t inflight_ud[2];
	uint8_t inflight_count;
	uint64_t aux_ud;
	uint8_t aux_pending;
	/* ASYNC_CANCEL SQEs are kernel-owned requests too: track both the cancel
	   request's own user_data and the target it cancels until its CQE is
	   reaped. */
	uint64_t cancel_ud[ES_URING_ENTRIES];
	uint64_t cancel_target_ud[ES_URING_ENTRIES];
	uint8_t cancel_count;
	char *recv_buf;
	char *pending_send_buf;
	size_t pending_send_len;
	es_uring_timespec_t timeout_ts;
	es_uring_timespec_t abort_ts;
	struct sockaddr_storage accept_ss;
	socklen_t accept_slen;
} es_uring_t;

static uint64_t es_uring_make_ud(es_uring_t *r, es_uring_op_t op, uint32_t seq)
{
	return ((uint64_t)ES_URING_UD_MAGIC << 56) |
		((uint64_t)(seq & 0xFFFFFFFFu) << 16) |
		((uint64_t)((unsigned)op & 0xFFu) << 8) |
		(uint64_t)(r->generation & 0xFFu);
}

static int es_uring_parse_ud(uint64_t ud, uint8_t *op, uint32_t *seq, uint8_t *generation)
{
	if ((ud >> 56) != ES_URING_UD_MAGIC) {
		return 0;
	}
	*generation = (uint8_t)(ud & 0xFFu);
	*op = (uint8_t)((ud >> 8) & 0xFFu);
	*seq = (uint32_t)((ud >> 16) & 0xFFFFFFFFu);
	return 1;
}

static void es_uring_close_unmap(es_uring_t *r)
{
	if (!r) {
		return;
	}
	if (r->sqes) {
		munmap(r->sqes, r->sqes_sz);
		r->sqes = NULL;
	}
	if (r->sq_ring) {
		munmap(r->sq_ring, r->sq_ring_sz);
		r->sq_ring = NULL;
	}
	if (!r->single_mmap && r->cq_ring) {
		munmap(r->cq_ring, r->cq_ring_sz);
		r->cq_ring = NULL;
	}
	r->cq_ring = NULL;
	if (r->ring_fd >= 0) {
		close(r->ring_fd);
		r->ring_fd = -1;
	}
}

static es_uring_t *es_uring_create(unsigned entries)
{
	es_uring_t *r;
	struct io_uring_params *p;
	unsigned sq_ring_sz, cq_ring_sz;
	void *sq = NULL, *cq = NULL;
	int fd;
	int saved_errno;

	r = (es_uring_t *)calloc(1, sizeof(*r));
	if (!r) {
		errno = ENOMEM;
		return NULL;
	}
	r->ring_fd = -1;
	r->generation = 1;
	p = &r->params;
	memset(p, 0, sizeof(*p));

	fd = (int)syscall(__NR_io_uring_setup, entries, p);
	if (fd < 0) {
		saved_errno = errno;
		free(r);
		errno = saved_errno;
		return NULL;
	}
	r->ring_fd = fd;

	sq_ring_sz = p->sq_off.array + p->sq_entries * (unsigned)sizeof(unsigned);
	cq_ring_sz = p->cq_off.cqes + p->cq_entries * (unsigned)sizeof(struct io_uring_cqe);

	if (p->features & IORING_FEAT_SINGLE_MMAP) {
		unsigned sz = sq_ring_sz > cq_ring_sz ? sq_ring_sz : cq_ring_sz;
		sq = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_SQ_RING);
		if (sq == MAP_FAILED) {
			sq = NULL;
			goto fail;
		}
		r->sq_ring = sq;
		r->cq_ring = sq;
		r->sq_ring_sz = sz;
		r->cq_ring_sz = sz;
		r->single_mmap = 1;
	} else {
		sq = mmap(NULL, sq_ring_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_SQ_RING);
		if (sq == MAP_FAILED) {
			sq = NULL;
			goto fail;
		}
		r->sq_ring = sq;
		r->sq_ring_sz = sq_ring_sz;
		cq = mmap(NULL, cq_ring_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_CQ_RING);
		if (cq == MAP_FAILED) {
			cq = NULL;
			goto fail;
		}
		r->cq_ring = cq;
		r->cq_ring_sz = cq_ring_sz;
	}

	r->sqes_sz = p->sq_entries * sizeof(struct io_uring_sqe);
	r->sqes = (struct io_uring_sqe *)mmap(NULL, r->sqes_sz, PROT_READ | PROT_WRITE,
										   MAP_SHARED, fd, IORING_OFF_SQES);
	if (r->sqes == MAP_FAILED) {
		r->sqes = NULL;
		goto fail;
	}

	r->sq_head = (unsigned *)((char *)r->sq_ring + p->sq_off.head);
	r->sq_tail = (unsigned *)((char *)r->sq_ring + p->sq_off.tail);
	r->sq_mask = (unsigned *)((char *)r->sq_ring + p->sq_off.ring_mask);
	r->sq_array = (unsigned *)((char *)r->sq_ring + p->sq_off.array);
	r->cq_head = (unsigned *)((char *)r->cq_ring + p->cq_off.head);
	r->cq_tail = (unsigned *)((char *)r->cq_ring + p->cq_off.tail);
	r->cq_mask = (unsigned *)((char *)r->cq_ring + p->cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *)((char *)r->cq_ring + p->cq_off.cqes);

	r->recv_buf = (char *)malloc(ES_URING_RECV_BUF);
	if (!r->recv_buf) {
		errno = ENOMEM;
		goto fail;
	}
	return r;

  fail:
	saved_errno = errno ? errno : EIO;
	es_uring_close_unmap(r);
	free(r);
	errno = saved_errno;
	return NULL;
}

static unsigned es_uring_pending_sq(es_uring_t *r)
{
	unsigned head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	unsigned tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
	return tail - head;
}

/* The flags union member is aliased by rw_flags across kernel header
 * versions; avoid depending on newer union member names. */
static void es_uring_sqe_flags32(struct io_uring_sqe *sqe, uint32_t flags)
{
	sqe->rw_flags = (int32_t)flags;
}

static struct io_uring_sqe *es_uring_prep_sqe(es_uring_t *r, es_uring_op_t op,
											  es_uring_expect_t *exp, unsigned *tail)
{
	unsigned head;
	unsigned idx;
	uint32_t seq;
	struct io_uring_sqe *sqe;

	if (!r || !exp || !tail || r->ring_fd < 0 || !r->sqes) {
		return NULL;
	}
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if ((unsigned)(*tail - head) >= r->params.sq_entries) {
		return NULL;
	}
	idx = (*tail) & *r->sq_mask;
	sqe = &r->sqes[idx];
	memset(sqe, 0, sizeof(*sqe));
	r->sq_array[idx] = idx;

	seq = ++r->seq;
	if (!seq) {
		seq = ++r->seq;
	}
	exp->op = op;
	exp->seq = seq;
	exp->ud = es_uring_make_ud(r, op, seq);
	exp->seen = 0;
	exp->res = 0;
	sqe->user_data = exp->ud;
	*tail = *tail + 1;
	return sqe;
}

static void es_uring_commit_sq(es_uring_t *r, unsigned tail)
{
	__atomic_store_n(r->sq_tail, tail, __ATOMIC_RELEASE);
}

static int es_uring_pop_cqe(es_uring_t *r, struct io_uring_cqe *out)
{
	unsigned head, tail;

	head = __atomic_load_n(r->cq_head, __ATOMIC_RELAXED);
	tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	if (head == tail) {
		return 0;
	}
	*out = r->cqes[head & *r->cq_mask];
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
	return 1;
}

static int es_uring_enter(es_uring_t *r, unsigned to_submit, unsigned min_complete, unsigned flags)
{
	long ret;

	do {
		ret = syscall(__NR_io_uring_enter, r->ring_fd, to_submit, min_complete, flags, NULL, 0);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		return -errno;
	}
	return (int)ret;
}

static int es_uring_pending_count(es_uring_t *r)
{
	if (!r) {
		return 0;
	}
	return (int)r->inflight_count + (int)r->aux_pending + (int)r->cancel_count;
}

/* True while the kernel may still own a request, cancel or timeout that
 * references this ring's mappings or buffers. */
static int es_uring_has_unresolved(es_uring_t *r)
{
	return es_uring_pending_count(r) > 0;
}

static void es_uring_clear_inflight(es_uring_t *r, uint64_t ud)
{
	uint8_t i;

	for (i = 0; i < r->inflight_count; i++) {
		if (r->inflight_ud[i] == ud) {
			for (; (uint8_t)(i + 1) < r->inflight_count; i++) {
				r->inflight_ud[i] = r->inflight_ud[i + 1];
			}
			r->inflight_count--;
			return;
		}
	}
}

static int es_uring_clear_cancel(es_uring_t *r, uint64_t ud)
{
	uint8_t i;

	for (i = 0; i < r->cancel_count; i++) {
		if (r->cancel_ud[i] == ud) {
			for (; (uint8_t)(i + 1) < r->cancel_count; i++) {
				r->cancel_ud[i] = r->cancel_ud[i + 1];
				r->cancel_target_ud[i] = r->cancel_target_ud[i + 1];
			}
			r->cancel_count--;
			return 1;
		}
	}
	return 0;
}

static int es_uring_cancel_target_pending(es_uring_t *r, uint64_t target_ud)
{
	uint8_t i;

	for (i = 0; i < r->cancel_count; i++) {
		if (r->cancel_target_ud[i] == target_ud) {
			return 1;
		}
	}
	return 0;
}

static void es_uring_drain_inflight(es_uring_t *r)
{
	struct io_uring_cqe cqe;

	while (es_uring_pop_cqe(r, &cqe)) {
		uint8_t cop, cgen;
		uint32_t cseq;
		if (!es_uring_parse_ud(cqe.user_data, &cop, &cseq, &cgen) || cgen != (r->generation & 0xFFu)) {
			continue;
		}
		if (es_uring_clear_cancel(r, cqe.user_data)) {
			continue;
		}
		if (r->aux_pending && cqe.user_data == r->aux_ud) {
			r->aux_pending = 0;
			continue;
		}
		/* Abort/destroy paths discard request results. A successful ACCEPT
		   CQE still owns a new socket fd, so close it rather than leak it. */
		if (cop == ES_URING_OP_ACCEPT && cqe.res >= 0) {
			close(cqe.res);
		}
		es_uring_clear_inflight(r, cqe.user_data);
	}
}

/*
 * Best-effort cancellation for an already broken ring. All requests issued by
 * this module are either nonblocking (RECV/SEND on nonblocking sockets) or
 * carry a linked timeout (POLL/ACCEPT), so this normally finishes quickly.
 * Returns the number of requests whose CQE was not confirmed.
 */
static int es_uring_abort(es_uring_t *r)
{
	unsigned orig_tail, tail, pending;
	es_uring_expect_t cancel_exp, timeout_exp;
	struct io_uring_sqe *sqe;
	uint8_t i;
	int ret;
	int rounds;

	if (!r) {
		return 0;
	}
	if (r->ring_fd < 0) {
		return es_uring_pending_count(r);
	}
	r->broken = 1;
	if (!es_uring_pending_count(r)) {
		return 0;
	}

	tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
	orig_tail = tail;
	/* Cancel every live request, including both halves of a linked
	   POLL/ACCEPT + LINK_TIMEOUT pair. A target that already completed (or
	   was not submitted) simply returns -ENOENT from its cancel. Cancel SQEs
	   themselves are kernel-owned once submitted, so track their user_data
	   until the corresponding cancel CQE is reaped. */
	for (i = 0; i < r->inflight_count; i++) {
		if (r->cancel_count >= ES_URING_ENTRIES) {
			break;
		}
		if (es_uring_cancel_target_pending(r, r->inflight_ud[i])) {
			continue;
		}
		sqe = es_uring_prep_sqe(r, ES_URING_OP_CANCEL, &cancel_exp, &tail);
		if (!sqe) {
			break;
		}
		sqe->opcode = IORING_OP_ASYNC_CANCEL;
		sqe->fd = -1;
		sqe->addr = r->inflight_ud[i];
		/* Default cancel key is user_data; the explicit USERDATA flag is
		   rejected by older kernels (pre-5.19). */
		es_uring_sqe_flags32(sqe, 0);
		r->cancel_ud[r->cancel_count] = cancel_exp.ud;
		r->cancel_target_ud[r->cancel_count] = r->inflight_ud[i];
		r->cancel_count++;
	}
	if (!r->aux_pending) {
		r->abort_ts.tv_sec = 0;
		r->abort_ts.tv_nsec = 250 * 1000 * 1000;
		sqe = es_uring_prep_sqe(r, ES_URING_OP_TIMEOUT, &timeout_exp, &tail);
		if (sqe) {
			sqe->opcode = IORING_OP_TIMEOUT;
			sqe->fd = -1;
			sqe->addr = (uint64_t)(uintptr_t)&r->abort_ts;
			sqe->len = 1;
			sqe->off = 0;
			es_uring_sqe_flags32(sqe, 0);
			r->aux_ud = timeout_exp.ud;
			r->aux_pending = 1;
		}
	}
	if (tail != orig_tail) {
		es_uring_commit_sq(r, tail);
	}

	for (rounds = 0; rounds < 64; rounds++) {
		es_uring_drain_inflight(r);
		if (!es_uring_pending_count(r)) {
			break;
		}
		pending = es_uring_pending_sq(r);
		if (pending) {
			/* Submit unsubmitted SQEs (including cancels) even if the
			   bounded timeout could not be armed; only block in GETEVENTS
			   when that timeout exists to bound the wait. */
			ret = es_uring_enter(r, pending,
								 r->aux_pending ? 1 : 0,
								 r->aux_pending ? IORING_ENTER_GETEVENTS : 0);
			if (ret < 0) {
				break;
			}
			continue;
		}
		if (!r->aux_pending) {
			/* Our bounded auxiliary timeout is gone while a request or
			   cancel is still unconfirmed; do not wait unbounded in
			   GETEVENTS. */
			break;
		}
		ret = es_uring_enter(r, 0, 1, IORING_ENTER_GETEVENTS);
		if (ret < 0) {
			break;
		}
	}
	es_uring_drain_inflight(r);
	return es_uring_pending_count(r);
}

static int es_uring_submit_and_wait(es_uring_t *r, es_uring_expect_t *exp, int n)
{
	struct io_uring_cqe cqe;
	int ret, i;

	if (!r || !exp || n < 1 || n > 2) {
		return -EINVAL;
	}
	if (r->broken || r->ring_fd < 0) {
		return -EIO;
	}
	if (es_uring_pending_count(r) || n > 2) {
		r->broken = 1;
		return -EBUSY;
	}
	for (i = 0; i < n; i++) {
		r->inflight_ud[r->inflight_count++] = exp[i].ud;
	}

	ret = es_uring_enter(r, es_uring_pending_sq(r), (unsigned)n, IORING_ENTER_GETEVENTS);
	if (ret < 0) {
		r->broken = 1;
		es_uring_abort(r);
		return ret;
	}

	for (;;) {
		int remaining = 0;
		while (es_uring_pop_cqe(r, &cqe)) {
			uint8_t cop, cgen;
			uint32_t cseq;
			if (!es_uring_parse_ud(cqe.user_data, &cop, &cseq, &cgen) || cgen != (r->generation & 0xFFu)) {
				continue;
			}
			for (i = 0; i < n; i++) {
				if (!exp[i].seen && (uint8_t)exp[i].op == cop && exp[i].seq == cseq) {
					exp[i].seen = 1;
					exp[i].res = cqe.res;
					es_uring_clear_inflight(r, cqe.user_data);
					break;
				}
			}
		}
		for (i = 0; i < n; i++) {
			if (!exp[i].seen) {
				remaining++;
			}
		}
		if (!remaining) {
			return 0;
		}
		ret = es_uring_enter(r, 0, (unsigned)remaining, IORING_ENTER_GETEVENTS);
		if (ret < 0) {
			r->broken = 1;
			es_uring_abort(r);
			return ret;
		}
	}
}

static int es_uring_poll_wait(es_uring_t *r, int fd, unsigned events, unsigned timeout_ms, int *revents)
{
	unsigned tail;
	es_uring_expect_t exp[2];
	struct io_uring_sqe *sqe;
	int ret;

	if (!r || r->broken || r->ring_fd < 0) {
		return -ENOTSUP;
	}
	if (es_uring_pending_count(r)) {
		return -EBUSY;
	}
	if (!timeout_ms) {
		timeout_ms = 1;
	}
	r->timeout_ts.tv_sec = (int64_t)(timeout_ms / 1000);
	r->timeout_ts.tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000LL;
	tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);

	sqe = es_uring_prep_sqe(r, ES_URING_OP_POLL, &exp[0], &tail);
	if (!sqe) {
		r->broken = 1;
		return -EIO;
	}
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = fd;
	es_uring_sqe_flags32(sqe, events);
	sqe->flags = IOSQE_IO_LINK;

	sqe = es_uring_prep_sqe(r, ES_URING_OP_TIMEOUT, &exp[1], &tail);
	if (!sqe) {
		r->broken = 1;
		return -EIO;
	}
	/* Both SQEs are tracked in inflight_ud; timeout_ts stays owned until
	   submit_and_wait has reaped both CQEs (or abort has cancelled both). */
	sqe->opcode = IORING_OP_LINK_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (uint64_t)(uintptr_t)&r->timeout_ts;
	sqe->len = 1;
	sqe->off = 0;
	es_uring_sqe_flags32(sqe, 0);
	es_uring_commit_sq(r, tail);

	ret = es_uring_submit_and_wait(r, exp, 2);
	if (ret < 0) {
		return ret;
	}
	if (exp[0].res >= 0) {
		if (revents) {
			*revents = exp[0].res;
		}
		return 0;
	}
	if (exp[0].res == -ECANCELED) {
		if (exp[1].res == -EINVAL || exp[1].res == -EOPNOTSUPP || exp[1].res == -ENOSYS || exp[1].res == -EPERM || exp[1].res == -EACCES) {
			/* Linked timeout itself is not supported by this kernel. */
			return exp[1].res;
		}
		if (revents) {
			*revents = 0;
		}
		return 1;
	}
	return exp[0].res;
}

static int es_uring_accept_wait(es_uring_t *r, int listen_fd, unsigned timeout_ms,
								struct sockaddr_storage *peer, socklen_t *peerlen, int *new_fd)
{
	unsigned tail;
	es_uring_expect_t exp[2];
	struct io_uring_sqe *sqe;
	int ret;

	if (!r || r->broken || r->ring_fd < 0 || !new_fd) {
		return -ENOTSUP;
	}
	if (es_uring_pending_count(r)) {
		return -EBUSY;
	}
	if (!timeout_ms) {
		timeout_ms = 1;
	}
	r->timeout_ts.tv_sec = (int64_t)(timeout_ms / 1000);
	r->timeout_ts.tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000LL;
	memset(&r->accept_ss, 0, sizeof(r->accept_ss));
	r->accept_slen = sizeof(r->accept_ss);
	tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);

	sqe = es_uring_prep_sqe(r, ES_URING_OP_ACCEPT, &exp[0], &tail);
	if (!sqe) {
		r->broken = 1;
		return -EIO;
	}
	sqe->opcode = IORING_OP_ACCEPT;
	sqe->fd = listen_fd;
	sqe->addr = (uint64_t)(uintptr_t)&r->accept_ss;
	/* addr2 aliases off in the SQE header across UAPI versions. */
	sqe->off = (uint64_t)(uintptr_t)&r->accept_slen;
#ifdef SOCK_NONBLOCK
	es_uring_sqe_flags32(sqe, SOCK_CLOEXEC | SOCK_NONBLOCK);
#else
	es_uring_sqe_flags32(sqe, 0);
#endif
	sqe->flags = IOSQE_IO_LINK;

	sqe = es_uring_prep_sqe(r, ES_URING_OP_TIMEOUT, &exp[1], &tail);
	if (!sqe) {
		r->broken = 1;
		return -EIO;
	}
	/* Both SQEs are tracked in inflight_ud; accept_ss/accept_slen and
	   timeout_ts stay owned until submit_and_wait has reaped both CQEs (or
	   abort has cancelled both). */
	sqe->opcode = IORING_OP_LINK_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (uint64_t)(uintptr_t)&r->timeout_ts;
	sqe->len = 1;
	sqe->off = 0;
	es_uring_sqe_flags32(sqe, 0);
	es_uring_commit_sq(r, tail);

	ret = es_uring_submit_and_wait(r, exp, 2);
	if (ret < 0) {
		/* ACCEPT ownership is only transferred to the caller on full success;
		   close an fd completed before a later wait/abort failure. */
		if (exp[0].seen && exp[0].op == ES_URING_OP_ACCEPT && exp[0].res >= 0) {
			close(exp[0].res);
		}
		return ret;
	}
	if (exp[0].res >= 0) {
		*new_fd = exp[0].res;
		if (peer && peerlen) {
			socklen_t len = r->accept_slen;
			if (len > (socklen_t)sizeof(*peer)) {
				len = sizeof(*peer);
			}
			memcpy(peer, &r->accept_ss, len);
			*peerlen = len;
		}
		return 0;
	}
	if (exp[0].res == -ECANCELED) {
		if (exp[1].res == -EINVAL || exp[1].res == -EOPNOTSUPP || exp[1].res == -ENOSYS || exp[1].res == -EPERM || exp[1].res == -EACCES) {
			/* Linked timeout itself is not supported by this kernel. */
			return exp[1].res;
		}
		return 1;
	}
	return exp[0].res;
}

/*
 * Returns: 1 if bytes were read into dst (len updated), 0 on EOF with len 0,
 * -errno from the RECV CQE for socket errors, or <= ES_URING_INTERNAL_ERR for
 * an internal/enter failure (the caller must not transparently retry the same
 * request through the legacy path in that case).
 */
static int es_uring_recv(es_uring_t *r, int fd, char *dst, switch_size_t *len)
{
	unsigned tail;
	es_uring_expect_t exp;
	struct io_uring_sqe *sqe;
	size_t want;
	int ret;

	if (!r || !r->recv_buf || r->broken || r->ring_fd < 0) {
		*len = 0;
		return ES_URING_INTERNAL_ERR - EIO;
	}
	if (es_uring_pending_count(r)) {
		*len = 0;
		return ES_URING_INTERNAL_ERR - EBUSY;
	}
	want = (size_t)*len;
	if (!want) {
		return 0;
	}
	if (want > ES_URING_RECV_BUF) {
		want = ES_URING_RECV_BUF;
	}
	tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
	sqe = es_uring_prep_sqe(r, ES_URING_OP_RECV, &exp, &tail);
	if (!sqe) {
		r->broken = 1;
		return ES_URING_INTERNAL_ERR - EIO;
	}
	sqe->opcode = IORING_OP_RECV;
	sqe->fd = fd;
	sqe->addr = (uint64_t)(uintptr_t)r->recv_buf;
	sqe->len = (uint32_t)want;
	/* MSG_DONTWAIT marks the request REQ_F_NOWAIT in io_uring: an empty
	   nonblocking socket then completes with -EAGAIN instead of arming an
	   internal poll, preserving read_packet()'s nonblocking semantics. */
	es_uring_sqe_flags32(sqe, MSG_DONTWAIT);
	es_uring_commit_sq(r, tail);

	ret = es_uring_submit_and_wait(r, &exp, 1);
	if (ret < 0) {
		*len = 0;
		return ES_URING_INTERNAL_ERR + ret;
	}
	if (exp.res > 0) {
		size_t got = (size_t)exp.res;
		if (got > want) {
			got = want;
		}
		memcpy(dst, r->recv_buf, got);
		*len = (switch_size_t)got;
		return 1;
	}
	*len = 0;
	return exp.res;
}

/* Returns 1 when unconfirmed kernel requests forced the ring/mappings/fd and
 * buffers to be intentionally leaked, 0 when everything was released. */
static int es_uring_destroy(es_uring_t **ringp)
{
	es_uring_t *r;

	if (!ringp || !*ringp) {
		return 0;
	}
	r = *ringp;
	*ringp = NULL;

	if (es_uring_pending_count(r)) {
		es_uring_abort(r);
	}
	if (es_uring_pending_count(r)) {
		/* Kernel may still reference ring mappings, a cancel SQE or user
		   buffers. Deliberately leak the ring, its mappings, fd and buffers
		   rather than unmapping or freeing memory the kernel may still own. */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "event_socket: leaking io_uring ring with %d unconfirmed request(s)\n",
						  es_uring_pending_count(r));
		return 1;
	}
	if (r->recv_buf) {
		free(r->recv_buf);
		r->recv_buf = NULL;
	}
	if (r->pending_send_buf) {
		free(r->pending_send_buf);
		r->pending_send_buf = NULL;
		r->pending_send_len = 0;
	}
	es_uring_close_unmap(r);
	free(r);
	return 0;
}

/*
 * Free the owned SEND buffer only when no request can still reference it.
 * If cancellation could not be confirmed, retain pending_send_buf so teardown
 * intentionally leaks it instead of handing freed memory back to the kernel.
 */
static void es_uring_clear_send_buf_if_idle(es_uring_t *r)
{
	if (!r || es_uring_pending_count(r)) {
		return;
	}
	if (r->pending_send_buf) {
		free(r->pending_send_buf);
	}
	r->pending_send_buf = NULL;
	r->pending_send_len = 0;
}

#endif /* FS_ES_IO_URING_SUPPORTED */

static void es_listener_io_init(listener_t *listener)
{
#if FS_ES_IO_URING_SUPPORTED
	if (!prefs.io_uring || !listener || !listener->sock || !listener->pool) {
		return;
	}
	if (!listener->send_mutex) {
		switch_mutex_init(&listener->send_mutex, SWITCH_MUTEX_NESTED, listener->pool);
	}
	if (!listener->ring_in) {
		listener->ring_in = es_uring_create(ES_URING_ENTRIES);
	}
	if (!listener->ring_out && listener->send_mutex) {
		listener->ring_out = es_uring_create(ES_URING_ENTRIES);
	}
#else
	(void)listener;
#endif
}

static void es_listener_io_destroy(listener_t *listener)
{
#if FS_ES_IO_URING_SUPPORTED
	int leaked = 0;

	if (!listener) {
		return;
	}
	if (listener->send_mutex) {
		switch_mutex_lock(listener->send_mutex);
		leaked |= es_uring_destroy(&listener->ring_out);
		switch_mutex_unlock(listener->send_mutex);
	} else {
		leaked |= es_uring_destroy(&listener->ring_out);
	}
	leaked |= es_uring_destroy(&listener->ring_in);
	if (leaked) {
		listener->io_quarantined = 1;
	}
#else
	(void)listener;
#endif
}

#if FS_ES_IO_URING_SUPPORTED
/* Refuse to mix traditional socket I/O with kernel-owned requests from a
 * broken/leaked ring. Once quarantined, a listener stays on the safe failure
 * path for its remaining lifetime rather than racing the kernel. */
static int es_listener_quarantine_unresolved(listener_t *listener)
{
	if (!listener || !prefs.io_uring) {
		return 0;
	}
	if (listener->io_quarantined) {
		return 1;
	}
	if (listener->ring_in && es_uring_has_unresolved(listener->ring_in)) {
		listener->io_quarantined = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "event_socket: refusing traditional I/O with %d unconfirmed io_uring request(s)\n",
						  es_uring_pending_count(listener->ring_in));
		return 1;
	}
	return 0;
}
#endif

static switch_status_t es_listener_recv(listener_t *listener, char *buf, switch_size_t *len)
{
	switch_size_t want = len ? *len : 0;
#if FS_ES_IO_URING_SUPPORTED
	if (prefs.io_uring && listener && listener->ring_in && !listener->ring_in->broken) {
		int fd;
		if (!listener->sock) {
			*len = 0;
			return SWITCH_STATUS_FALSE;
		}
		fd = switch_socket_fd_get(listener->sock);
		if (fd >= 0) {
			for (;;) {
				int ret;
				*len = want;
				ret = es_uring_recv(listener->ring_in, fd, buf, len);
				if (ret == -EINTR) {
					continue;
				}
				if (ret == 1) {
					return SWITCH_STATUS_SUCCESS;
				}
				if (ret == 0) {
					/* EOF: match APR's APR_EOF (non-success) behaviour. */
					return SWITCH_STATUS_FALSE;
				}
				if (ret == -EAGAIN || ret == -EWOULDBLOCK) {
					*len = 0;
					return SWITCH_STATUS_BREAK;
				}
				if (ret <= ES_URING_INTERNAL_ERR) {
					/* Request ownership was not resolved cleanly; do not re-issue. */
					listener->ring_in->broken = 1;
					*len = 0;
					return SWITCH_STATUS_FALSE;
				}
				if (ret == -EINVAL || ret == -EOPNOTSUPP || ret == -ENOSYS || ret == -EPERM || ret == -EACCES || ret == -EACCES) {
					/* Opcode not supported/blocked by this kernel; fall back. */
					listener->ring_in->broken = 1;
					break;
				}
				*len = 0;
				return SWITCH_STATUS_FALSE;
			}
		} else {
			listener->ring_in->broken = 1;
		}
	}
	if (es_listener_quarantine_unresolved(listener)) {
		*len = 0;
		return SWITCH_STATUS_FALSE;
	}
#endif
	if (!listener || !listener->sock) {
		*len = 0;
		return SWITCH_STATUS_FALSE;
	}
	*len = want;
	return switch_socket_recv(listener->sock, buf, len);
}

#if FS_ES_IO_URING_SUPPORTED
static void es_listener_rebuild_send_ring_locked(listener_t *listener)
{
	es_uring_t *old = listener->ring_out;
	es_uring_t *fresh;

	if (!old || !old->broken) {
		return;
	}
	if (es_uring_pending_count(old)) {
		/* Retry confirmation so a transient enter failure does not leave the
		   send path permanently unable to reclaim its owned buffer. */
		es_uring_abort(old);
	}
	if (!es_uring_pending_count(old)) {
		es_uring_clear_send_buf_if_idle(old);
	}
	if (es_uring_pending_count(old) || old->pending_send_buf) {
		/* The kernel may still reference a request, its cancel or its buffer.
		   Keep the broken ring so teardown can cancel it or intentionally
		   leak it. */
		return;
	}
	if (old->op_unsupported) {
		/* This kernel rejected an opcode; use traditional IO from now on. */
		es_uring_destroy(&listener->ring_out);
		return;
	}
	fresh = es_uring_create(ES_URING_ENTRIES);
	if (fresh) {
		listener->ring_out = fresh;
		es_uring_destroy(&old);
		return;
	}
	/* No replacement ring: drop the idle broken one and fall back. */
	es_uring_destroy(&listener->ring_out);
}

static switch_status_t es_listener_send_uring(listener_t *listener, const char *buf, switch_size_t *len)
{
	es_uring_t *r = listener->ring_out;
	switch_size_t total = *len, off = 0;
	char *owned;
	size_t waits = 0;
	int fd;
	int can_fallback = 0;

	fd = switch_socket_fd_get(listener->sock);
	if (fd < 0) {
		return SWITCH_STATUS_FALSE;
	}
	if (!total) {
		return SWITCH_STATUS_SUCCESS;
	}
	owned = (char *)malloc((size_t)total);
	if (!owned) {
		*len = 0;
		return SWITCH_STATUS_GENERR;
	}
	memcpy(owned, buf, (size_t)total);
	r->pending_send_buf = owned;
	r->pending_send_len = (size_t)total;
	*len = 0;

	while (off < total && !prefs.done && !r->broken) {
		unsigned tail;
		es_uring_expect_t exp;
		struct io_uring_sqe *sqe;
		size_t chunk = (size_t)(total - off);
		int ret;

		if (chunk > 0x7fffffffU) {
			chunk = 0x7fffffffU;
		}
		tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
		sqe = es_uring_prep_sqe(r, ES_URING_OP_SEND, &exp, &tail);
		if (!sqe) {
			r->broken = 1;
			can_fallback = 1;
			break;
		}
		sqe->opcode = IORING_OP_SEND;
		sqe->fd = fd;
		sqe->addr = (uint64_t)(uintptr_t)(owned + off);
		sqe->len = (uint32_t)chunk;
		/* MSG_DONTWAIT keeps EAGAIN as a CQE result so we can drive the
		   POLLOUT wait / shutdown checks explicitly. */
		es_uring_sqe_flags32(sqe, MSG_NOSIGNAL | MSG_DONTWAIT);
		es_uring_commit_sq(r, tail);

		ret = es_uring_submit_and_wait(r, &exp, 1);
		if (ret < 0) {
			/* Enter failure aborts in-flight ownership; do not duplicate. */
			if (ret == -EINVAL || ret == -EOPNOTSUPP || ret == -ENOSYS || ret == -EPERM || ret == -EACCES || ret == -EACCES) {
				r->op_unsupported = 1;
			}
			break;
		}
		if (exp.res > 0) {
			off += (switch_size_t)exp.res;
			waits = 0;
			continue;
		}
		if (exp.res == -EINTR) {
			continue;
		}
		if (exp.res == -EAGAIN || exp.res == -EWOULDBLOCK) {
			int revents = 0;
			if (++waits > 30000) {
				break;
			}
			ret = es_uring_poll_wait(r, fd, POLLOUT, 20, &revents);
			if (ret < 0) {
				r->broken = 1;
				if (ret == -EINVAL || ret == -EOPNOTSUPP || ret == -ENOSYS || ret == -EPERM || ret == -EACCES || ret == -EACCES) {
					r->op_unsupported = 1;
				}
				can_fallback = 1;
				break;
			}
			if (ret == 0 && (revents & (POLLERR | POLLHUP | POLLNVAL))) {
				break;
			}
			continue;
		}
		if (exp.res == -EINVAL || exp.res == -EOPNOTSUPP || exp.res == -ENOSYS || exp.res == -EPERM) {
			r->broken = 1;
			r->op_unsupported = 1;
			can_fallback = 1;
			break;
		}
		break;
	}

	if (can_fallback && off < total && !prefs.done && !es_uring_pending_count(r)) {
		switch_size_t remaining = total - off;
		switch_socket_send(listener->sock, owned + off, &remaining);
		off += remaining;
	}

	*len = off;
	/* Release the owned buffer if every submitted request was reaped. If
	   cancellation could not be confirmed, leave pending_send_buf set so the
	   broken ring's teardown intentionally leaks it instead of freeing it. */
	es_uring_clear_send_buf_if_idle(r);
	return (off == total) ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}
#endif /* FS_ES_IO_URING_SUPPORTED */

static switch_status_t es_listener_send(listener_t *listener, const char *buf, switch_size_t *len)
{
	if (!listener || !listener->sock) {
		if (len) {
			*len = 0;
		}
		return SWITCH_STATUS_FALSE;
	}
#if FS_ES_IO_URING_SUPPORTED
	if (prefs.io_uring) {
		if (listener->send_mutex) {
			switch_status_t status;
			switch_mutex_lock(listener->send_mutex);
			if (!listener->sock) {
				switch_mutex_unlock(listener->send_mutex);
				*len = 0;
				return SWITCH_STATUS_FALSE;
			}
			es_listener_rebuild_send_ring_locked(listener);
			if (listener->ring_out && !listener->ring_out->broken &&
				!es_uring_pending_count(listener->ring_out) &&
				!listener->ring_out->pending_send_buf) {
				status = es_listener_send_uring(listener, buf, len);
				switch_mutex_unlock(listener->send_mutex);
				return status;
			}
			if (listener->ring_out &&
				(es_uring_pending_count(listener->ring_out) || listener->ring_out->pending_send_buf)) {
				/* Kernel still owns a previous buffer; never reorder/duplicate it. */
				switch_mutex_unlock(listener->send_mutex);
				*len = 0;
				return SWITCH_STATUS_FALSE;
			}
			status = switch_socket_send(listener->sock, buf, len);
			switch_mutex_unlock(listener->send_mutex);
			return status;
		}
	}
#endif
	return switch_socket_send(listener->sock, buf, len);
}

static void es_listener_poll(listener_t *listener, switch_interval_time_t timeout)
{
#if FS_ES_IO_URING_SUPPORTED
	if (prefs.io_uring && listener) {
		if (es_listener_quarantine_unresolved(listener)) {
			/* Do not run switch_poll() on a descriptor the kernel may still
			   have queued work against; wait out the slice and let the recv
			   guard fail this listener cleanly. */
			switch_sleep(timeout > 0 ? timeout : 1000);
			return;
		}
		if (listener->sock && listener->ring_in && !listener->ring_in->broken) {
			int fd = switch_socket_fd_get(listener->sock);
			if (fd >= 0) {
				int revents = 0;
				unsigned ms = (unsigned)((timeout + 999) / 1000);
				int ret = es_uring_poll_wait(listener->ring_in, fd, POLLIN, ms ? ms : 1, &revents);
				if (ret == 0 || ret == 1) {
					return;
				}
				listener->ring_in->broken = 1;
				if (es_listener_quarantine_unresolved(listener)) {
					switch_sleep(timeout > 0 ? timeout : 1000);
					return;
				}
			}
		}
	}
#endif
	{
		int fdr = 0;
		switch_poll(listener->pollfd, 1, &fdr, timeout);
	}
}

static const char *format2str(event_format_t format)
{
	switch (format) {
	case EVENT_FORMAT_PLAIN:
		return "plain";
	case EVENT_FORMAT_XML:
		return "xml";
	case EVENT_FORMAT_JSON:
		return "json";
	}

	return "invalid";
}

static void remove_listener(listener_t *listener);
static void kill_listener(listener_t *l, const char *message);
static void kill_all_listeners(void);

static uint32_t next_id(void)
{
	uint32_t id;
	switch_mutex_lock(globals.listener_mutex);
	id = ++prefs.id;
	switch_mutex_unlock(globals.listener_mutex);
	return id;
}

SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_pref_ip, prefs.ip);
SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_pref_pass, prefs.password);

static void *SWITCH_THREAD_FUNC listener_run(switch_thread_t *thread, void *obj);
static switch_status_t launch_listener_thread(listener_t *listener);

static switch_status_t socket_logger(const switch_log_node_t *node, switch_log_level_t level)
{
	listener_t *l;
	switch_status_t qstatus;
	switch_mutex_lock(globals.listener_mutex);
	for (l = listen_list.listeners; l; l = l->next) {
		if (switch_test_flag(l, LFLAG_LOG) && l->level >= node->level && switch_test_flag(l, LFLAG_RUNNING)) {
			switch_log_node_t *dnode = switch_log_node_dup(node);
			qstatus = switch_queue_trypush(l->log_queue, dnode); 
			if (qstatus == SWITCH_STATUS_SUCCESS) {
				if (l->lost_logs) {
					int ll = l->lost_logs;
					l->lost_logs = 0;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "Lost [%d] log lines! Log Queue size: [%u/%u]\n", ll, switch_queue_size(l->log_queue), MAX_QUEUE_LEN);
				}
			} else {
				char errbuf[512] = {0};
				unsigned int qsize = switch_queue_size(l->log_queue);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, 
						"Log enqueue ERROR [%d] | [%s] Queue size: [%u/%u] %s\n", 
						(int)qstatus, switch_strerror(qstatus, errbuf, sizeof(errbuf)), qsize, MAX_QUEUE_LEN, (qsize == MAX_QUEUE_LEN)?"Max queue size reached":"");
				switch_log_node_free(&dnode);
				if (++l->lost_logs > MAX_MISSED) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, 
							"Killing listener because of too many lost log lines. Lost [%d] Queue size [%u/%u]!\n", l->lost_logs, qsize, MAX_QUEUE_LEN);
					kill_listener(l, "killed listener because of lost log lines\n");
				}
			}
		}
	}
	switch_mutex_unlock(globals.listener_mutex);

	return SWITCH_STATUS_SUCCESS;
}

static void flush_listener(listener_t *listener, switch_bool_t flush_log, switch_bool_t flush_events)
{
	void *pop;

	if (flush_log && listener->log_queue) {
		while (switch_queue_trypop(listener->log_queue, &pop) == SWITCH_STATUS_SUCCESS) {
			switch_log_node_t *dnode = (switch_log_node_t *) pop;
			if (dnode) {
				switch_log_node_free(&dnode);
			}
		}
	}

	if (flush_events && listener->event_queue) {
		while (switch_queue_trypop(listener->event_queue, &pop) == SWITCH_STATUS_SUCCESS) {
			switch_event_t *pevent = (switch_event_t *) pop;
			if (!pop)
				continue;
			switch_event_destroy(&pevent);
		}
	}
}

static switch_status_t expire_listener(listener_t ** listener)
{
	listener_t *l;

	if (!listener || !*listener)
		return SWITCH_STATUS_FALSE;
	l = *listener;

	if (!l->expire_time) {
		l->expire_time = switch_epoch_time_now(NULL);
	}

	if (switch_thread_rwlock_trywrlock(l->rwlock) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_FALSE;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(l->session), SWITCH_LOG_CRIT, "Stateful Listener %u has expired\n", l->id);

	flush_listener(*listener, SWITCH_TRUE, SWITCH_TRUE);
	switch_core_hash_destroy(&l->event_hash);

	if (l->allowed_event_hash) {
		switch_core_hash_destroy(&l->allowed_event_hash);
	}

	if (l->allowed_api_hash) {
		switch_core_hash_destroy(&l->allowed_api_hash);
	}


	switch_mutex_lock(l->filter_mutex);
	if (l->filters) {
		switch_event_destroy(&l->filters);
	}

	switch_mutex_unlock(l->filter_mutex);
	switch_thread_rwlock_unlock(l->rwlock);
	switch_core_destroy_memory_pool(&l->pool);

	*listener = NULL;
	return SWITCH_STATUS_SUCCESS;
}

static void event_handler(switch_event_t *event)
{
	switch_event_t *clone = NULL;
	listener_t *l, *lp, *last = NULL;
	time_t now = switch_epoch_time_now(NULL);
	switch_status_t qstatus;

	switch_assert(event != NULL);

	if (!listen_list.ready) {
		return;
	}

	switch_mutex_lock(globals.listener_mutex);

	lp = listen_list.listeners;

	while (lp) {
		int send = 0;

		l = lp;
		lp = lp->next;

		if (switch_test_flag(l, LFLAG_STATEFUL) && (l->expire_time || (l->timeout && now - l->last_flush > l->timeout))) {
			if (expire_listener(&l) == SWITCH_STATUS_SUCCESS) {
				if (last) {
					last->next = lp;
				} else {
					listen_list.listeners = lp;
				}
				continue;
			}
		}

		if (l->expire_time || !switch_test_flag(l, LFLAG_EVENTS) || !switch_test_flag(l, LFLAG_RUNNING)) {
			last = l;
			continue;
		}

		if (l->event_list[SWITCH_EVENT_ALL]) {
			send = 1;
		} else if ((l->event_list[event->event_id])) {
			if (event->event_id != SWITCH_EVENT_CUSTOM || !event->subclass_name || (switch_core_hash_find(l->event_hash, event->subclass_name))) {
				send = 1;
			}
		}

		if (send) {
			switch_mutex_lock(l->filter_mutex);

			if (l->filters && l->filters->headers) {
				switch_event_header_t *hp;
				const char *hval;

				send = 0;

				for (hp = l->filters->headers; hp; hp = hp->next) {
					if ((hval = switch_event_get_header(event, hp->name))) {
						const char *comp_to = hp->value;
						int pos = 1, cmp = 0;

						while (comp_to && *comp_to) {
							if (*comp_to == '+') {
								pos = 1;
							} else if (*comp_to == '-') {
								pos = 0;
							} else if (*comp_to != ' ') {
								break;
							}
							comp_to++;
						}

						if (send && pos) {
							continue;
						}

						if (!comp_to) {
							continue;
						}

						if (*hp->value == '/') {
							cmp = !!switch_regex(hval, comp_to);
						} else {
							cmp = !strcasecmp(hval, comp_to);
						}

						if (cmp) {
							if (pos) {
								send = 1;
							} else {
								send = 0;
								break;
							}
						}
					}
				}
			}

			switch_mutex_unlock(l->filter_mutex);
		}

		if (send && switch_test_flag(l, LFLAG_MYEVENTS)) {
			char *uuid = switch_event_get_header(event, "unique-id");
			if (!uuid || (l->session && strcmp(uuid, switch_core_session_get_uuid(l->session)))) {
				send = 0;
			}
			if (l->session && !strcmp(switch_core_session_get_uuid(l->session), switch_event_get_header_nil(event, "Job-Owner-UUID"))) {
			    send = 1;
			}
		}

		if (send) {
			if (switch_event_dup(&clone, event) == SWITCH_STATUS_SUCCESS) {
				qstatus = switch_queue_trypush(l->event_queue, clone); 
				if (qstatus == SWITCH_STATUS_SUCCESS) {
					if (l->lost_events) {
						int le = l->lost_events;
						l->lost_events = 0;
						switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(l->session), SWITCH_LOG_CRIT, "Lost [%d] events! Event Queue size: [%u/%u]\n", le, switch_queue_size(l->event_queue), MAX_QUEUE_LEN);
					}
				} else {
					char errbuf[512] = {0};
					unsigned int qsize = switch_queue_size(l->event_queue);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, 
							"Event enqueue ERROR [%d] | [%s] | Queue size: [%u/%u] %s\n", 
							(int)qstatus, switch_strerror(qstatus, errbuf, sizeof(errbuf)), qsize, MAX_QUEUE_LEN, (qsize == MAX_QUEUE_LEN)?"Max queue size reached":"");
					if (++l->lost_events > MAX_MISSED) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "Killing listener because of too many lost events. Lost [%d] Queue size[%u/%u]\n", l->lost_events, qsize, MAX_QUEUE_LEN);
						kill_listener(l, "killed listener because of lost events\n");
					}
					switch_event_destroy(&clone);
				}
			} else {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(l->session), SWITCH_LOG_ERROR, "Memory Error!\n");
			}
		}
		last = l;
	}
	switch_mutex_unlock(globals.listener_mutex);
}

SWITCH_STANDARD_APP(socket_function)
{
	char *host, *port_name, *path;
	switch_socket_t *new_sock = NULL;
	switch_sockaddr_t *sa;
	switch_port_t port = 8084;
	listener_t *listener;
	unsigned int argc = 0, x = 0;
	char *argv[80] = { 0 };
	char *hosts[50] = { 0 };
	unsigned int hosts_count = 0;
	switch_status_t connected = SWITCH_STATUS_FALSE;
	char *mydata;
	switch_channel_t *channel = NULL;
	char errbuf[512] = {0};

	channel = switch_core_session_get_channel(session);

	if (data && (mydata = switch_core_session_strdup(session, data))) {
		argc = switch_separate_string(mydata, ' ', argv, (sizeof(argv) / sizeof(argv[0])));
	}

	if (argc < 1) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Parse Error!\n");
		return;
	}

	hosts_count = switch_split(argv[0], '|', hosts);

	for(x = 0; x < hosts_count; x++) {
		host = hosts[x];

		if (zstr(host)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Missing Host!\n");
			continue;
		}

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_NOTICE, "Trying host: %s\n", host);

		if ((port_name = strrchr(host, ':'))) {
			*port_name++ = '\0';
			port = (switch_port_t) atoi(port_name);
		}

		if ((path = strchr((port_name ? port_name : host), '/'))) {
			*path++ = '\0';
			switch_channel_set_variable(channel, "socket_path", path);
		}

		switch_channel_set_variable(channel, "socket_host", host);

		if (switch_sockaddr_info_get(&sa, host, SWITCH_UNSPEC, port, 0, switch_core_session_get_pool(session)) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Socket Error!\n");
			continue;
		}

		if (switch_socket_create(&new_sock, switch_sockaddr_get_family(sa), SOCK_STREAM, SWITCH_PROTO_TCP, switch_core_session_get_pool(session))
				!= SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Socket Error!\n");
			continue;
		}

		switch_socket_opt_set(new_sock, SWITCH_SO_KEEPALIVE, 1);
		switch_socket_opt_set(new_sock, SWITCH_SO_TCP_NODELAY, 1);
		switch_socket_opt_set(new_sock, SWITCH_SO_TCP_KEEPIDLE, 30);
		switch_socket_opt_set(new_sock, SWITCH_SO_TCP_KEEPINTVL, 30);

		if ((connected = switch_socket_connect(new_sock, sa)) == SWITCH_STATUS_SUCCESS) {
			break;
		}

		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Socket Error: %s\n", switch_strerror(errno, errbuf, sizeof(errbuf)));
	}//end hosts loop

	if (connected != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Socket Error!\n");
		return;
	}

	if (!(listener = switch_core_session_alloc(session, sizeof(*listener)))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Memory Error\n");
		return;
	}

	switch_thread_rwlock_create(&listener->rwlock, switch_core_session_get_pool(session));
	switch_queue_create(&listener->event_queue, MAX_QUEUE_LEN, switch_core_session_get_pool(session));
	switch_queue_create(&listener->log_queue, MAX_QUEUE_LEN, switch_core_session_get_pool(session));

	listener->sock = new_sock;
	listener->pool = switch_core_session_get_pool(session);
	listener->format = EVENT_FORMAT_PLAIN;
	listener->session = session;
	switch_set_flag(listener, LFLAG_ALLOW_LOG);

	switch_socket_create_pollset(&listener->pollfd, listener->sock, SWITCH_POLLIN | SWITCH_POLLERR, listener->pool);

	switch_mutex_init(&listener->flag_mutex, SWITCH_MUTEX_NESTED, listener->pool);
	switch_mutex_init(&listener->filter_mutex, SWITCH_MUTEX_NESTED, listener->pool);

	switch_core_hash_init(&listener->event_hash);
	switch_set_flag(listener, LFLAG_AUTHED);
	switch_set_flag(listener, LFLAG_OUTBOUND);
	for (x = 1; x < argc; x++) {
		if (argv[x] && !strcasecmp(argv[x], "full")) {
			switch_set_flag(listener, LFLAG_FULL);
		} else if (argv[x] && !strcasecmp(argv[x], "async")) {
			switch_set_flag(listener, LFLAG_ASYNC);
		}
	}

	if (switch_test_flag(listener, LFLAG_ASYNC)) {
		const char *var;

		if (launch_listener_thread(listener) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Failed to start listener\n");
			return;
		}

		/* Wait until listener_thread acquires session read lock */
		while (!listener->lock_acquired && !listener->finished) {
			switch_cond_next();
		}

		while (switch_channel_ready(channel) && !listener->finished && !switch_test_flag(listener, LFLAG_CONNECTED)) {
			switch_cond_next();
		}

		switch_ivr_park(session, NULL);

		switch_ivr_parse_all_events(session);

		if (switch_channel_get_state(channel) != CS_HIBERNATE &&
			!switch_channel_test_flag(channel, CF_REDIRECT) && !switch_channel_test_flag(channel, CF_TRANSFER) && !switch_channel_test_flag(channel, CF_RESET)
			&& (switch_test_flag(listener, LFLAG_RESUME) || ((var = switch_channel_get_variable(channel, "socket_resume")) && switch_true(var)))) {
			switch_channel_set_state(channel, CS_EXECUTE);
		}

		return;
	} else {
		listener_run(NULL, (void *) listener);
	}

	if (switch_channel_down(channel)) {
		while (switch_test_flag(listener, LFLAG_SESSION)) {
			switch_yield(100000);
		}
	}

}


static void close_socket(switch_socket_t ** sock)
{
	switch_mutex_lock(listen_list.sock_mutex);
	if (*sock) {
		switch_socket_shutdown(*sock, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(*sock);
		*sock = NULL;
	}
	switch_mutex_unlock(listen_list.sock_mutex);
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_event_socket_shutdown)
{
	int sanity = 0;

	prefs.done = 1;

	kill_all_listeners();
	switch_log_unbind_logger(socket_logger);

	close_socket(&listen_list.sock);

	while (prefs.threads) {
		switch_yield(100000);
		kill_all_listeners();
		if (++sanity >= 200) {
			break;
		}
	}

	switch_event_unbind(&globals.node);

	switch_safe_free(prefs.ip);
	switch_safe_free(prefs.password);

	return SWITCH_STATUS_SUCCESS;
}

static void add_listener(listener_t *listener)
{
	/* add me to the listeners so I get events */
	switch_mutex_lock(globals.listener_mutex);
	listener->next = listen_list.listeners;
	listen_list.listeners = listener;
	switch_mutex_unlock(globals.listener_mutex);
}

static void remove_listener(listener_t *listener)
{
	listener_t *l, *last = NULL;

	switch_mutex_lock(globals.listener_mutex);
	for (l = listen_list.listeners; l; l = l->next) {
		if (l == listener) {
			if (last) {
				last->next = l->next;
			} else {
				listen_list.listeners = l->next;
			}
		}
		last = l;
	}
	switch_mutex_unlock(globals.listener_mutex);
}

static void send_disconnect(listener_t *listener, const char *message)
{

	char disco_buf[512] = "";
	switch_size_t len, mlen;

	if (zstr(message)) {
		message = "Disconnected.\n";
	}

	mlen = strlen(message);

	if (listener->session) {
		switch_snprintf(disco_buf, sizeof(disco_buf), "Content-Type: text/disconnect-notice\n"
						"Controlled-Session-UUID: %s\n"
						"Content-Disposition: disconnect\n" "Content-Length: %d\n\n", switch_core_session_get_uuid(listener->session), (int)mlen);
	} else {
		switch_snprintf(disco_buf, sizeof(disco_buf), "Content-Type: text/disconnect-notice\nContent-Length: %d\n\n", (int)mlen);
	}

	if (!listener->sock) return;

	len = strlen(disco_buf);
	es_listener_send(listener, disco_buf, &len);
	if (len > 0) {
		len = mlen;
		es_listener_send(listener, message, &len);
	}
}

static void kill_listener(listener_t *l, const char *message)
{

	if (message) {
		send_disconnect(l, message);
	}

	switch_clear_flag(l, LFLAG_RUNNING);
	if (l->sock) {
		switch_socket_shutdown(l->sock, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(l->sock);
	}

}

static void kill_all_listeners(void)
{
	listener_t *l;

	switch_mutex_lock(globals.listener_mutex);
	for (l = listen_list.listeners; l; l = l->next) {
		kill_listener(l, "The system is being shut down.\n");
	}
	switch_mutex_unlock(globals.listener_mutex);
}


static listener_t *find_listener(uint32_t id)
{
	listener_t *l, *r = NULL;

	switch_mutex_lock(globals.listener_mutex);
	for (l = listen_list.listeners; l; l = l->next) {
		if (l->id && l->id == id && !l->expire_time) {
			if (switch_thread_rwlock_tryrdlock(l->rwlock) == SWITCH_STATUS_SUCCESS) {
				r = l;
			}
			break;
		}
	}
	switch_mutex_unlock(globals.listener_mutex);
	return r;
}

static void strip_cr(char *s)
{
	char *p;
	if ((p = strchr(s, '\r')) || (p = strchr(s, '\n'))) {
		*p = '\0';
	}
}


static void xmlize_listener(listener_t *listener, switch_stream_handle_t *stream)
{
	stream->write_function(stream, " <listener>\n");
	stream->write_function(stream, "  <listen-id>%u</listen-id>\n", listener->id);
	stream->write_function(stream, "  <format>%s</format>\n", format2str(listener->format));
	stream->write_function(stream, "  <timeout>%u</timeout>\n", listener->timeout);
	stream->write_function(stream, " </listener>\n");
}

SWITCH_STANDARD_API(event_sink_function)
{
	char *http = NULL;
	char *wcmd = NULL;
	char *format = NULL;
	listener_t *listener = NULL;

	if (stream->param_event) {
		http = switch_event_get_header(stream->param_event, "http-host");
		wcmd = switch_event_get_header(stream->param_event, "command");
		format = switch_event_get_header(stream->param_event, "format");
	}

	if (!http) {
		stream->write_function(stream, "This is a web application!\n");
		return SWITCH_STATUS_SUCCESS;
	}

	if (!format) {
		format = "xml";
	}

	if (switch_stristr("json", format)) {
		stream->write_function(stream, "Content-Type: application/json\n\n");
	} else {
		stream->write_function(stream, "Content-Type: text/xml\n\n");

		stream->write_function(stream, "<?xml version=\"1.0\"?>\n");
		stream->write_function(stream, "<root>\n");
	}

	if (!wcmd) {
		stream->write_function(stream, "<data><reply type=\"error\">Missing command parameter!</reply></data>\n");
		goto end;
	}

	if (!strcasecmp(wcmd, "filter")) {
		char *action = switch_event_get_header(stream->param_event, "action");
		char *header_name = switch_event_get_header(stream->param_event, "header-name");
		char *header_val = switch_event_get_header(stream->param_event, "header-val");
		char *id = switch_event_get_header(stream->param_event, "listen-id");
		uint32_t idl = 0;

		if (id) {
			idl = (uint32_t) atol(id);
		}

		if (!(listener = find_listener(idl))) {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Listen-ID</reply></data>\n");
			goto end;
		}

		if (zstr(action)) {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Syntax</reply></data>\n");
			goto end;
		}

		switch_mutex_lock(listener->filter_mutex);
		if (!listener->filters) {
			switch_event_create_plain(&listener->filters, SWITCH_EVENT_CLONE);
		}

		if (!strcasecmp(action, "delete")) {
			if (zstr(header_val)) {
				stream->write_function(stream, "<data><reply type=\"error\">Invalid Syntax</reply></data>\n");
				goto filter_end;
			}

			if (!strcasecmp(header_val, "all")) {
				switch_event_destroy(&listener->filters);
				switch_event_create_plain(&listener->filters, SWITCH_EVENT_CLONE);
			} else {
				switch_event_del_header(listener->filters, header_val);
			}
			stream->write_function(stream, "<data>\n <reply type=\"success\">filter deleted.</reply>\n<api-command>\n");
		} else if (!strcasecmp(action, "add")) {
			if (zstr(header_name) || zstr(header_val)) {
				stream->write_function(stream, "<data><reply type=\"error\">Invalid Syntax</reply></data>\n");
				goto filter_end;
			}
			switch_event_add_header_string(listener->filters, SWITCH_STACK_BOTTOM, header_name, header_val);
			stream->write_function(stream, "<data>\n <reply type=\"success\">filter added.</reply>\n<api-command>\n");
		} else {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Syntax</reply></data>\n");
		}

	  filter_end:

		switch_mutex_unlock(listener->filter_mutex);

	} else if (!strcasecmp(wcmd, "stop-logging")) {
		char *id = switch_event_get_header(stream->param_event, "listen-id");
		uint32_t idl = 0;

		if (id) {
			idl = (uint32_t) atol(id);
		}

		if (!(listener = find_listener(idl))) {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Listen-ID</reply></data>\n");
			goto end;
		}

		if (switch_test_flag(listener, LFLAG_LOG)) {
			switch_clear_flag_locked(listener, LFLAG_LOG);
			stream->write_function(stream, "<data><reply type=\"success\">Not Logging</reply></data>\n");
		} else {
			stream->write_function(stream, "<data><reply type=\"error\">Not Logging</reply></data>\n");
		}

		goto end;

	} else if (!strcasecmp(wcmd, "set-loglevel")) {
		char *loglevel = switch_event_get_header(stream->param_event, "loglevel");
		char *id = switch_event_get_header(stream->param_event, "listen-id");
		uint32_t idl = 0;

		if (id) {
			idl = (uint32_t) atol(id);
		}

		if (!(listener = find_listener(idl))) {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Listen-ID</reply></data>\n");
			goto end;
		}

		if (loglevel) {
			switch_log_level_t ltype = switch_log_str2level(loglevel);
			if (ltype != SWITCH_LOG_INVALID) {
				listener->level = ltype;
				switch_set_flag(listener, LFLAG_LOG);
				stream->write_function(stream, "<data><reply type=\"success\">Log Level %s</reply></data>\n", loglevel);
			} else {
				stream->write_function(stream, "<data><reply type=\"error\">Invalid Level</reply></data>\n");
			}
		} else {
			stream->write_function(stream, "<data><reply type=\"error\">Invalid Syntax</reply></data>\n");
		}

		goto end;

	} else if (!strcasecmp(wcmd, "create-listener")) {
		char *events = switch_event_get_header(stream->param_event, "events");
		char *loglevel = switch_event_get_header(stream->param_event, "loglevel");
		switch_memory_pool_t *pool;
		char *next, *cur;
		uint32_t key_count = 0;
		uint8_t custom = 0;
		char *edup;

		if (zstr(events) && zstr(loglevel)) {
			if (switch_stristr("json", format)) {
				stream->write_function(stream, "{\"reply\": \"error\", \"reply_text\":\"Missing parameter!\"}");
			} else {
				stream->write_function(stream, "<data><reply type=\"error\">Missing parameter!</reply></data>\n");
			}
			goto end;
		}

		switch_core_new_memory_pool(&pool);
		listener = switch_core_alloc(pool, sizeof(*listener));
		listener->pool = pool;
		listener->format = EVENT_FORMAT_PLAIN;
		switch_mutex_init(&listener->flag_mutex, SWITCH_MUTEX_NESTED, listener->pool);
		switch_mutex_init(&listener->filter_mutex, SWITCH_MUTEX_NESTED, listener->pool);


		switch_core_hash_init(&listener->event_hash);
		switch_set_flag(listener, LFLAG_AUTHED);
		switch_set_flag(listener, LFLAG_STATEFUL);
		switch_set_flag(listener, LFLAG_ALLOW_LOG);
		switch_queue_create(&listener->event_queue, MAX_QUEUE_LEN, listener->pool);
		switch_queue_create(&listener->log_queue, MAX_QUEUE_LEN, listener->pool);

		if (loglevel) {
			switch_log_level_t ltype = switch_log_str2level(loglevel);
			if (ltype != SWITCH_LOG_INVALID) {
				listener->level = ltype;
				switch_set_flag(listener, LFLAG_LOG);
			}
		}
		switch_thread_rwlock_create(&listener->rwlock, listener->pool);
		listener->id = next_id();
		listener->timeout = 60;
		listener->last_flush = switch_epoch_time_now(NULL);

		if (events) {
			char delim = ',';

			if (switch_stristr("xml", format)) {
				listener->format = EVENT_FORMAT_XML;
			} else if (switch_stristr("json", format)) {
				listener->format = EVENT_FORMAT_JSON;
			} else {
				listener->format = EVENT_FORMAT_PLAIN;
			}

			edup = strdup(events);

			switch_assert(edup);

			if (strchr(edup, ' ')) {
				delim = ' ';
			}

			for (cur = edup; cur;) {
				switch_event_types_t type;

				if ((next = strchr(cur, delim))) {
					*next++ = '\0';
				}

				if (custom) {
					switch_core_hash_insert(listener->event_hash, cur, MARKER);
				} else if (switch_name_event(cur, &type) == SWITCH_STATUS_SUCCESS) {
					key_count++;
					if (type == SWITCH_EVENT_ALL) {
						uint32_t x = 0;
						for (x = 0; x < SWITCH_EVENT_ALL; x++) {
							listener->event_list[x] = 1;
						}
					}
					if (type <= SWITCH_EVENT_ALL) {
						listener->event_list[type] = 1;
					}
					if (type == SWITCH_EVENT_CUSTOM) {
						custom++;
					}
				}

				cur = next;
			}


			switch_safe_free(edup);

			if (!key_count) {
				switch_core_hash_destroy(&listener->event_hash);
				switch_core_destroy_memory_pool(&listener->pool);
				if (listener->format == EVENT_FORMAT_JSON) {
					stream->write_function(stream, "{\"reply\": \"error\", \"reply_text\":\"No keywords supplied\"}");
				} else {
					stream->write_function(stream, "<data><reply type=\"error\">No keywords supplied</reply></data>\n");
				}
				goto end;
			}
		}

		switch_set_flag_locked(listener, LFLAG_EVENTS);
		add_listener(listener);
		if (listener->format == EVENT_FORMAT_JSON) {
			cJSON *cj, *cjlistener;
			char *p;

			cj = cJSON_CreateObject();
			cjlistener = cJSON_CreateObject();
			cJSON_AddNumberToObject(cjlistener, "listen-id", listener->id);
			cJSON_AddItemToObject(cjlistener, "format", cJSON_CreateString(format2str(listener->format)));
			cJSON_AddNumberToObject(cjlistener, "timeout", listener->timeout);
			cJSON_AddItemToObject(cj, "listener", cjlistener);
			p = cJSON_Print(cj);
			stream->write_function(stream, p);
			switch_safe_free(p);
			cJSON_Delete(cj);
		} else {
			stream->write_function(stream, "<data>\n");
			stream->write_function(stream, " <reply type=\"success\">Listener %u Created</reply>\n", listener->id);
			xmlize_listener(listener, stream);
			stream->write_function(stream, "</data>\n");
		}

		if (globals.debug > 0) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Creating event-sink listener [%u]\n", listener->id);
		}

		goto end;
	} else if (!strcasecmp(wcmd, "destroy-listener")) {
		char *id = switch_event_get_header(stream->param_event, "listen-id");
		uint32_t idl = 0;

		if (id) {
			idl = (uint32_t) atol(id);
		}

		if ((listener = find_listener(idl))) {
			if (globals.debug > 0) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Destroying event-sink listener [%u]\n", idl);
			}
			stream->write_function(stream, "<data>\n <reply type=\"success\">listener %u destroyed</reply>\n", listener->id);
			xmlize_listener(listener, stream);
			stream->write_function(stream, "</data>\n");
			listener->expire_time = switch_epoch_time_now(NULL);
			goto end;
		} else {
			if (globals.debug > 0) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Request to destroy unknown event-sink listener [%u]\n", idl);
			}
			stream->write_function(stream, "<data><reply type=\"error\">Can't find listener</reply></data>\n");
			goto end;
		}

	} else if (!strcasecmp(wcmd, "check-listener")) {
		char *id = switch_event_get_header(stream->param_event, "listen-id");
		uint32_t idl = 0;
		void *pop;
		switch_event_t *pevent = NULL;
		cJSON *cj = NULL, *cjevents = NULL;

		if (id) {
			idl = (uint32_t) atol(id);
		}

		if (!(listener = find_listener(idl))) {
			if (switch_stristr("json", format)) {
				stream->write_function(stream, "{\"reply\": \"error\", \"reply_text\":\"Can't find listener\"}");
			} else {
				stream->write_function(stream, "<data><reply type=\"error\">Can't find listener</reply></data>\n");
			}
			goto end;
		}

		listener->last_flush = switch_epoch_time_now(NULL);

		if (listener->format == EVENT_FORMAT_JSON) {
			cJSON *cjlistener;
			cj = cJSON_CreateObject();
			cjlistener = cJSON_CreateObject();
			cJSON_AddNumberToObject(cjlistener, "listen-id", listener->id);
			cJSON_AddItemToObject(cjlistener, "format", cJSON_CreateString(format2str(listener->format)));
			cJSON_AddNumberToObject(cjlistener, "timeout", listener->timeout);
			cJSON_AddItemToObject(cj, "listener", cjlistener);
		} else {
			stream->write_function(stream, "<data>\n <reply type=\"success\">Current Events Follow</reply>\n");
			xmlize_listener(listener, stream);
		}

		if (switch_test_flag(listener, LFLAG_LOG)) {
			stream->write_function(stream, "<log_data>\n");

			while (switch_queue_trypop(listener->log_queue, &pop) == SWITCH_STATUS_SUCCESS) {
				switch_log_node_t *dnode = (switch_log_node_t *) pop;
				size_t encode_len = (strlen(dnode->data) * 3) + 1;
				char *encode_buf = malloc(encode_len);

				switch_assert(encode_buf);

				memset(encode_buf, 0, encode_len);
				switch_url_encode((char *) dnode->data, encode_buf, encode_len);


				stream->write_function(stream,
									   "<log log-level=\"%d\" text-channel=\"%d\" log-file=\"%s\" log-func=\"%s\" log-line=\"%d\" user-data=\"%s\">%s</log>\n",
									   dnode->level, dnode->channel, dnode->file, dnode->func, dnode->line, switch_str_nil(dnode->userdata), encode_buf);
				free(encode_buf);
				switch_log_node_free(&dnode);
			}

			stream->write_function(stream, "</log_data>\n");
		}

		if (listener->format == EVENT_FORMAT_JSON) {
			cjevents = cJSON_CreateArray();
		} else {
			stream->write_function(stream, "<events>\n");
		}

		while (switch_queue_trypop(listener->event_queue, &pop) == SWITCH_STATUS_SUCCESS) {
			//char *etype;
			pevent = (switch_event_t *) pop;

			if (listener->format == EVENT_FORMAT_PLAIN) {
				//etype = "plain";
				switch_event_serialize(pevent, &listener->ebuf, SWITCH_TRUE);
				stream->write_function(stream, "<event type=\"plain\">\n%s</event>", listener->ebuf);
			} else if (listener->format == EVENT_FORMAT_JSON) {
				//etype = "json";
				cJSON *cjevent = NULL;

				switch_event_serialize_json_obj(pevent, &cjevent);
				cJSON_AddItemToArray(cjevents, cjevent);
			} else {
				switch_xml_t xml;
				//etype = "xml";

				if ((xml = switch_event_xmlize(pevent, SWITCH_VA_NONE))) {
					listener->ebuf = switch_xml_toxml(xml, SWITCH_FALSE);
					switch_xml_free(xml);
				} else {
					stream->write_function(stream, "<data><reply type=\"error\">XML Render Error</reply></data>\n");
					break;
				}

				stream->write_function(stream, "%s\n", listener->ebuf);
			}

			switch_safe_free(listener->ebuf);
			switch_event_destroy(&pevent);
		}

		if (listener->format == EVENT_FORMAT_JSON) {
			char *p;
			cJSON_AddItemToObject(cj, "events", cjevents);
			p = cJSON_Print(cj);
			if (cj && p) stream->write_function(stream, p);
			switch_safe_free(p);
			cJSON_Delete(cj);
			cj = NULL;
		} else {
			stream->write_function(stream, " </events>\n</data>\n");
		}

		if (pevent) {
			switch_event_destroy(&pevent);
		}

		switch_thread_rwlock_unlock(listener->rwlock);
	} else if (!strcasecmp(wcmd, "exec-fsapi")) {
		char *api_command = switch_event_get_header(stream->param_event, "fsapi-command");
		char *api_args = switch_event_get_header(stream->param_event, "fsapi-args");
		switch_event_t *event, *oevent;

		if (!(api_command)) {
			stream->write_function(stream, "<data><reply type=\"error\">INVALID API COMMAND!</reply></data>\n");
			goto end;
		}

		stream->write_function(stream, "<data>\n <reply type=\"success\">Execute API Command</reply>\n<api-command>\n");
		switch_event_create(&event, SWITCH_EVENT_REQUEST_PARAMS);
		oevent = stream->param_event;
		stream->param_event = event;

		if (!strcasecmp(api_command, "unload") && !strcasecmp(api_args, "mod_event_socket")) {
			api_command = "bgapi";
			api_args = "unload mod_event_socket";
		} else if (!strcasecmp(api_command, "reload") && !strcasecmp(api_args, "mod_event_socket")) {
			api_command = "bgapi";
			api_args = "reload mod_event_socket";
		}

		switch_api_execute(api_command, api_args, NULL, stream);
		stream->param_event = oevent;
		stream->write_function(stream, " </api-command>\n</data>");
	} else {
		stream->write_function(stream, "<data><reply type=\"error\">INVALID COMMAND!</reply></data\n");
	}

  end:

	if (switch_stristr("json", format)) {
	} else {
		stream->write_function(stream, "</root>\n\n");
	}

	return SWITCH_STATUS_SUCCESS;
}


SWITCH_MODULE_LOAD_FUNCTION(mod_event_socket_load)
{
	switch_application_interface_t *app_interface;
	switch_api_interface_t *api_interface;

	memset(&globals, 0, sizeof(globals));

	switch_mutex_init(&globals.listener_mutex, SWITCH_MUTEX_NESTED, pool);

	memset(&listen_list, 0, sizeof(listen_list));
	switch_mutex_init(&listen_list.sock_mutex, SWITCH_MUTEX_NESTED, pool);

	if (switch_event_bind_removable(modname, SWITCH_EVENT_ALL, SWITCH_EVENT_SUBCLASS_ANY, event_handler, NULL, &globals.node) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't bind!\n");
		return SWITCH_STATUS_GENERR;
	}

	switch_log_bind_logger(socket_logger, SWITCH_LOG_DEBUG, SWITCH_FALSE);

	/* connect my internal structure to the blank pointer passed to me */
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);
	SWITCH_ADD_APP(app_interface, "socket", "Connect to a socket", "Connect to a socket", socket_function, "<ip>[:<port>]", SAF_SUPPORT_NOMEDIA);
	SWITCH_ADD_API(api_interface, "event_sink", "event_sink", event_sink_function, "<web data>");

	/* indicate that the module should continue to be loaded */
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t read_packet(listener_t *listener, switch_event_t **event, uint32_t timeout)
{
	switch_size_t mlen, bytes = 0;
	char *mbuf = NULL;
	char buf[1024] = "";
	switch_size_t len;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	int count = 0;
	uint32_t elapsed = 0;
	time_t start = 0;
	void *pop;
	char *ptr;
	uint8_t crcount = 0;
	uint32_t max_len = 10485760, block_len = 2048, buf_len = 0;
	switch_channel_t *channel = NULL;
	int clen = 0;

	*event = NULL;

	if (prefs.done) {
		switch_goto_status(SWITCH_STATUS_FALSE, end);
	}

	switch_zmalloc(mbuf, block_len);
	switch_assert(mbuf);
	buf_len = block_len;

	start = switch_epoch_time_now(NULL);
	ptr = mbuf;

	if (listener->session) {
		channel = switch_core_session_get_channel(listener->session);
	}

	while (listener->sock && !prefs.done) {
		uint8_t do_sleep = 1;
		mlen = 1;

		if (bytes == buf_len - 1) {
			char *tmp;
			int pos;

			pos = (int)(ptr - mbuf);
			buf_len += block_len;
			tmp = realloc(mbuf, buf_len);
			switch_assert(tmp);
			mbuf = tmp;
			memset(mbuf + bytes, 0, buf_len - bytes);
			ptr = (mbuf + pos);

		}

		status = es_listener_recv(listener, ptr, &mlen);

		if (prefs.done || (!SWITCH_STATUS_IS_BREAK(status) && status != SWITCH_STATUS_SUCCESS)) {
			switch_goto_status(SWITCH_STATUS_FALSE, end);
		}

		if (mlen) {
			bytes += mlen;
			do_sleep = 0;

			if (*mbuf == '\r' || *mbuf == '\n') {	/* bah */
				ptr = mbuf;
				mbuf[0] = '\0';
				bytes = 0;
				continue;
			}

			if (*ptr == '\n') {
				crcount++;
			} else if (*ptr != '\r') {
				crcount = 0;
			}
			ptr++;

			if (bytes >= max_len) {
				crcount = 2;
			}

			if (crcount == 2) {
				char *next;
				char *cur = mbuf;
				while (cur) {
					if ((next = strchr(cur, '\r')) || (next = strchr(cur, '\n'))) {
						while (*next == '\r' || *next == '\n') {
							next++;
						}
					}
					count++;
					if (count == 1) {
						switch_event_create(event, SWITCH_EVENT_CLONE);
						switch_event_add_header_string(*event, SWITCH_STACK_BOTTOM, "Command", mbuf);
					} else if (cur) {
						char *var, *val;
						var = cur;
						strip_cr(var);
						if (!zstr(var)) {
							if ((val = strchr(var, ':'))) {
								*val++ = '\0';
								while (*val == ' ') {
									val++;
								}
							}
							if (val) {
								switch_event_add_header_string(*event, SWITCH_STACK_BOTTOM, var, val);
								if (!strcasecmp(var, "content-length")) {
									clen = atoi(val);

									if (clen < 0 || clen > MAX_CONTENT_LENGTH) {
										switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
														  "Rejecting Content-Length '%s' (out of range)\n", val);
										switch_event_destroy(event);
										switch_goto_status(SWITCH_STATUS_FALSE, end);
									}

									if (clen > 0) {
										char *body;
										char *p;

										switch_zmalloc(body, clen + 1);

										p = body;
										while (clen > 0) {
											mlen = clen;

											status = es_listener_recv(listener, p, &mlen);

											if (prefs.done || (!SWITCH_STATUS_IS_BREAK(status) && status != SWITCH_STATUS_SUCCESS)) {
												free(body);
												switch_event_destroy(event);
												switch_goto_status(SWITCH_STATUS_FALSE, end);
											}

											/*
											   if (channel && !switch_channel_ready(channel)) {
											   status = SWITCH_STATUS_FALSE;
											   break;
											   }
											 */

											clen -= (int) mlen;
											p += mlen;
										}

										switch_event_add_body(*event, "%s", body);
										free(body);
									}
								}
							}
						}
					}

					cur = next;
				}
				break;
			}
		}

		if (timeout) {
			elapsed = (uint32_t) (switch_epoch_time_now(NULL) - start);
			if (elapsed >= timeout) {
				switch_clear_flag_locked(listener, LFLAG_RUNNING);
				switch_goto_status(SWITCH_STATUS_FALSE, end);
			}
		}

		if (!*mbuf) {
			if (switch_test_flag(listener, LFLAG_LOG)) {
				if (switch_queue_trypop(listener->log_queue, &pop) == SWITCH_STATUS_SUCCESS) {
					switch_log_node_t *dnode = (switch_log_node_t *) pop;

					if (dnode->data) {
						switch_snprintf(buf, sizeof(buf),
										"Content-Type: log/data\n"
										"Content-Length: %" SWITCH_SSIZE_T_FMT "\n"
										"Log-Level: %d\n"
										"Text-Channel: %d\n"
										"Log-File: %s\n"
										"Log-Func: %s\n"
										"Log-Line: %d\n"
										"User-Data: %s\n"
										"\n",
										strlen(dnode->data),
										dnode->level, dnode->channel, dnode->file, dnode->func, dnode->line, switch_str_nil(dnode->userdata)
							);
						len = strlen(buf);
						es_listener_send(listener, buf, &len);
						len = strlen(dnode->data);
						es_listener_send(listener, dnode->data, &len);
					}

					switch_log_node_free(&dnode);
					do_sleep = 0;
				}
			}


			if (listener->session) {
				switch_channel_t *chan = switch_core_session_get_channel(listener->session);
				if (switch_channel_get_state(chan) < CS_HANGUP && switch_channel_test_flag(chan, CF_DIVERT_EVENTS)) {
					switch_event_t *e = NULL;
					while (switch_core_session_dequeue_event(listener->session, &e, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
						if (switch_queue_trypush(listener->event_queue, e) != SWITCH_STATUS_SUCCESS) {
							switch_core_session_queue_event(listener->session, &e);
							break;
						}
					}
				}
			}

			if (switch_test_flag(listener, LFLAG_EVENTS)) {
				while (switch_queue_trypop(listener->event_queue, &pop) == SWITCH_STATUS_SUCCESS) {
					char hbuf[512];
					switch_event_t *pevent = (switch_event_t *) pop;
					char *etype;

					do_sleep = 0;
					if (listener->format == EVENT_FORMAT_PLAIN) {
						etype = "plain";
						switch_event_serialize(pevent, &listener->ebuf, SWITCH_TRUE);
					} else if (listener->format == EVENT_FORMAT_JSON) {
						etype = "json";
						switch_event_serialize_json(pevent, &listener->ebuf);
					} else {
						switch_xml_t xml;
						etype = "xml";

						if ((xml = switch_event_xmlize(pevent, SWITCH_VA_NONE))) {
							listener->ebuf = switch_xml_toxml(xml, SWITCH_FALSE);
							switch_xml_free(xml);
						} else {
							switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(listener->session), SWITCH_LOG_ERROR, "XML ERROR!\n");
							goto endloop;
						}
					}

					switch_assert(listener->ebuf);

					len = strlen(listener->ebuf);

					switch_snprintf(hbuf, sizeof(hbuf), "Content-Length: %" SWITCH_SSIZE_T_FMT "\n" "Content-Type: text/event-%s\n" "\n", len, etype);

					len = strlen(hbuf);
					es_listener_send(listener, hbuf, &len);

					len = strlen(listener->ebuf);
					es_listener_send(listener, listener->ebuf, &len);

					switch_safe_free(listener->ebuf);

				  endloop:

					switch_event_destroy(&pevent);
				}
			}
		}

		if (switch_test_flag(listener, LFLAG_HANDLE_DISCO) &&
			listener->linger_timeout != (time_t) -1 && switch_epoch_time_now(NULL) > listener->linger_timeout) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(listener->session), SWITCH_LOG_DEBUG, "linger timeout, closing socket\n");
			status = SWITCH_STATUS_FALSE;
			break;
		}

		if (channel && switch_channel_down(channel) && !switch_test_flag(listener, LFLAG_HANDLE_DISCO)) {
			switch_set_flag_locked(listener, LFLAG_HANDLE_DISCO);
			if (switch_test_flag(listener, LFLAG_LINGER)) {
				char disco_buf[512] = "";

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(listener->session), SWITCH_LOG_DEBUG, "%s Socket Linger %d\n",
								  switch_channel_get_name(channel), (int)listener->linger_timeout);

				switch_snprintf(disco_buf, sizeof(disco_buf), "Content-Type: text/disconnect-notice\n"
								"Controlled-Session-UUID: %s\n"
								"Content-Disposition: linger\n"
								"Channel-Name: %s\n"
								"Linger-Time: %d\n"
								"Content-Length: 0\n\n",
								switch_core_session_get_uuid(listener->session), switch_channel_get_name(channel), (int)listener->linger_timeout);


				if (listener->linger_timeout != (time_t) -1) {
					listener->linger_timeout += switch_epoch_time_now(NULL);
				}

				len = strlen(disco_buf);
				es_listener_send(listener, disco_buf, &len);
			} else {
				status = SWITCH_STATUS_FALSE;
				break;
			}
		}

		if (do_sleep) {
			es_listener_poll(listener, 20000);
		} else {
			switch_os_yield();
		}
	}

 end:

	switch_safe_free(mbuf);
	return status;

}

struct api_command_struct {
	char *api_cmd;
	char *arg;
	listener_t *listener;
	char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
	int bg;
	char bg_owner_uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
	int ack;
	int console_execute;
	switch_memory_pool_t *pool;
};

static void *SWITCH_THREAD_FUNC api_exec(switch_thread_t *thread, void *obj)
{

	struct api_command_struct *acs = (struct api_command_struct *) obj;
	switch_stream_handle_t stream = { 0 };
	char *reply, *freply = NULL;
	switch_status_t status;

	switch_mutex_lock(globals.listener_mutex);
	prefs.threads++;
	switch_mutex_unlock(globals.listener_mutex);


	if (!acs) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Internal error.\n");
		goto cleanup;
	}

	if (!acs->listener || !switch_test_flag(acs->listener, LFLAG_RUNNING) ||
		!acs->listener->rwlock || switch_thread_rwlock_tryrdlock(acs->listener->rwlock) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error! cannot get read lock.\n");
		acs->ack = -1;
		goto done;
	}

	acs->ack = 1;

	SWITCH_STANDARD_STREAM(stream);

	if (acs->console_execute) {
		if ((status = switch_console_execute(acs->api_cmd, 0, &stream)) != SWITCH_STATUS_SUCCESS) {
			stream.write_function(&stream, "-ERR %s Command not found!\n", acs->api_cmd);
		}
	} else {
		status = switch_api_execute(acs->api_cmd, acs->arg, NULL, &stream);
	}

	if (status == SWITCH_STATUS_SUCCESS) {
		reply = stream.data;
	} else {
		freply = switch_mprintf("-ERR %s Command not found!\n", acs->api_cmd);
		reply = freply;
	}

	if (!reply) {
		reply = "Command returned no output!";
	}

	if (acs->bg) {
		switch_event_t *event;

		if (switch_event_create(&event, SWITCH_EVENT_BACKGROUND_JOB) == SWITCH_STATUS_SUCCESS) {
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Job-UUID", acs->uuid_str);
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Job-Owner-UUID", acs->bg_owner_uuid_str);
			switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Job-Command", acs->api_cmd);
			if (acs->arg) {
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Job-Command-Arg", acs->arg);
			}
			switch_event_add_body(event, "%s", reply);
			switch_event_fire(&event);
		}
	} else {
		switch_size_t rlen, blen;
		char buf[1024] = "";

		if (!(rlen = strlen(reply))) {
			reply = "-ERR no reply\n";
			rlen = strlen(reply);
		}

		switch_snprintf(buf, sizeof(buf), "Content-Type: api/response\nContent-Length: %" SWITCH_SSIZE_T_FMT "\n\n", rlen);
		blen = strlen(buf);
		es_listener_send(acs->listener, buf, &blen);
		es_listener_send(acs->listener, reply, &rlen);
	}

	switch_safe_free(stream.data);
	switch_safe_free(freply);

	switch_thread_rwlock_unlock(acs->listener->rwlock);

  done:

	if (acs->bg) {
		switch_memory_pool_t *pool = acs->pool;
		if (acs->ack == -1) {
			int sanity = 2000;
			while (acs->ack == -1) {
				switch_cond_next();
				if (--sanity <= 0)
					break;
			}
		}

		acs = NULL;
		switch_core_destroy_memory_pool(&pool);
		pool = NULL;

	}

  cleanup:
	switch_mutex_lock(globals.listener_mutex);
	prefs.threads--;
	switch_mutex_unlock(globals.listener_mutex);

	return NULL;

}

static switch_bool_t auth_api_command(listener_t *listener, const char *api_cmd, const char *arg)
{
	const char *check_cmd = api_cmd;
	char *sneaky_commands[] = { "bgapi", "sched_api", "eval", "expand", "xml_wrap", NULL };
	int x = 0;
	char *dup_arg = NULL;
	char *next = NULL;
	switch_bool_t ok = SWITCH_TRUE;

  top:

	if (!switch_core_hash_find(listener->allowed_api_hash, check_cmd)) {
		ok = SWITCH_FALSE;
		goto end;
	}

	while (check_cmd) {
		for (x = 0; sneaky_commands[x]; x++) {
			if (!strcasecmp(sneaky_commands[x], check_cmd)) {
				if (check_cmd == api_cmd) {
					if (arg) {
						switch_safe_free(dup_arg);
						dup_arg = strdup(arg);
						switch_assert(dup_arg);
						check_cmd = dup_arg;
						if ((next = strchr(check_cmd, ' '))) {
							*next++ = '\0';
						}
					} else {
						break;
					}
				} else {
					if (next) {
						check_cmd = next;
					} else {
						check_cmd = dup_arg;
					}

					if ((next = strchr(check_cmd, ' '))) {
						*next++ = '\0';
					}
				}
				goto top;
			}
		}
		break;
	}

  end:

	switch_safe_free(dup_arg);
	return ok;

}

static void set_all_custom(listener_t *listener)
{
	switch_console_callback_match_t *events = NULL;
	switch_console_callback_match_node_t *m;

	if (switch_event_get_custom_events(&events) == SWITCH_STATUS_SUCCESS) {
		for (m = events->head; m; m = m->next) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1, "ADDING CUSTOM EVENT: %s\n", m->val);
			switch_core_hash_insert(listener->event_hash, m->val, MARKER);
		}

		switch_console_free_matches(&events);
	}
}

static void set_allowed_custom(listener_t *listener)
{
	switch_hash_index_t *hi = NULL;
	const void *var;
	void *val;

	switch_assert(listener->allowed_event_hash);

	for (hi = switch_core_hash_first(listener->allowed_event_hash); hi; hi = switch_core_hash_next(&hi)) {
		switch_core_hash_this(hi, &var, NULL, &val);
		switch_core_hash_insert(listener->event_hash, (char *)var, MARKER);
	}
}

static switch_status_t parse_command(listener_t *listener, switch_event_t **event, char *reply, uint32_t reply_len)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	char *cmd = NULL;
	char unload_cheat[] = "api bgapi unload mod_event_socket";
	char reload_cheat[] = "api bgapi reload mod_event_socket";

	*reply = '\0';

	if (!event || !*event || !(cmd = switch_event_get_header(*event, "command"))) {
		switch_clear_flag_locked(listener, LFLAG_RUNNING);
		switch_snprintf(reply, reply_len, "-ERR command parse error.");
		goto done;
	}

	if (switch_stristr("unload", cmd) && switch_stristr("mod_event_socket", cmd)) {
		cmd = unload_cheat;
	} else if (switch_stristr("reload", cmd) && switch_stristr("mod_event_socket", cmd)) {
		cmd = reload_cheat;
	}

	if (!strncasecmp(cmd, "exit", 4) || !strncasecmp(cmd, "...", 3)) {
		switch_clear_flag_locked(listener, LFLAG_RUNNING);
		switch_snprintf(reply, reply_len, "+OK bye");
		goto done;
	}

	if (!switch_test_flag(listener, LFLAG_AUTHED)) {
		if (!strncasecmp(cmd, "auth ", 5)) {
			char *pass;
			strip_cr(cmd);

			pass = cmd + 5;

			if (!strcmp(prefs.password, pass)) {
				switch_set_flag_locked(listener, LFLAG_AUTHED);
				switch_snprintf(reply, reply_len, "+OK accepted");
			} else {
				switch_snprintf(reply, reply_len, "-ERR invalid");
				switch_clear_flag_locked(listener, LFLAG_RUNNING);
			}

			goto done;
		}

		if (!strncasecmp(cmd, "userauth ", 9)) {
			const char *passwd;
			const char *allowed_api;
			const char *allowed_events;
			switch_event_t *params;
			char *user = NULL, *domain_name = NULL, *pass = NULL;
			switch_xml_t x_domain = NULL, x_domain_root, x_user = NULL, x_params, x_param, x_group = NULL;
			int authed = 0;
			char *edup = NULL;
			char event_reply[512] = "Allowed-Events: all\n";
			char api_reply[512] = "Allowed-API: all\n";
			char log_reply[512] = "";
			int allowed_log = 1;
			char *tmp;

			switch_clear_flag(listener, LFLAG_ALLOW_LOG);

			strip_cr(cmd);

			user = cmd + 9;

			if ((domain_name = strchr(user, '@'))) {
				*domain_name++ = '\0';
			}

			if (domain_name && (pass = strchr(domain_name, ':'))) {
				*pass++ = '\0';
			}

			if ((tmp = strchr(user, ':'))) {
				*tmp++ = '\0';
				pass = tmp;
			}

			if (zstr(user) || zstr(domain_name)) {
				switch_snprintf(reply, reply_len, "-ERR invalid");
				switch_clear_flag_locked(listener, LFLAG_RUNNING);
				goto done;
			}


			passwd = NULL;
			allowed_events = NULL;
			allowed_api = NULL;

			params = NULL;
			x_domain_root = NULL;


			switch_event_create(&params, SWITCH_EVENT_REQUEST_PARAMS);
			switch_assert(params);
			switch_event_add_header_string(params, SWITCH_STACK_BOTTOM, "action", "event_socket_auth");

			if (switch_xml_locate_user("id", user, domain_name, NULL, &x_domain_root, &x_domain, &x_user, &x_group, params) == SWITCH_STATUS_SUCCESS) {
				switch_xml_t list[3];
				int x = 0;

				list[0] = x_domain;
				list[1] = x_group;
				list[2] = x_user;

				for (x = 0; x < 3; x++) {
					if ((x_params = switch_xml_child(list[x], "params"))) {
						for (x_param = switch_xml_child(x_params, "param"); x_param; x_param = x_param->next) {
							const char *var = switch_xml_attr_soft(x_param, "name");
							const char *val = switch_xml_attr_soft(x_param, "value");

							if (!strcasecmp(var, "esl-password")) {
								passwd = val;
							} else if (!strcasecmp(var, "esl-allowed-log")) {
								allowed_log = switch_true(val);
							} else if (!strcasecmp(var, "esl-allowed-events")) {
								allowed_events = val;
							} else if (!strcasecmp(var, "esl-allowed-api")) {
								allowed_api = val;
							}
						}
					}
				}
			} else {
				authed = 0;
				goto bot;
			}

			if (!zstr(passwd) && !zstr(pass) && !strcmp(passwd, pass)) {
				authed = 1;

				if (allowed_events) {
					char delim = ',';
					char *cur, *next;
					int custom = 0;

					switch_set_flag(listener, LFLAG_AUTH_EVENTS);

					switch_snprintf(event_reply, sizeof(event_reply), "Allowed-Events: %s\n", allowed_events);

					switch_core_hash_init(&listener->allowed_event_hash);

					edup = strdup(allowed_events);

					switch_assert(edup);
					
					if (strchr(edup, ' ')) {
						delim = ' ';
					}

					for (cur = edup; cur;) {
						switch_event_types_t type;

						if ((next = strchr(cur, delim))) {
							*next++ = '\0';
						}

						if (custom) {
							switch_core_hash_insert(listener->allowed_event_hash, cur, MARKER);
						} else if (switch_name_event(cur, &type) == SWITCH_STATUS_SUCCESS) {
							if (type == SWITCH_EVENT_ALL) {
								uint32_t x = 0;
								switch_set_flag(listener, LFLAG_ALL_EVENTS_AUTHED);
								for (x = 0; x < SWITCH_EVENT_ALL; x++) {
									listener->allowed_event_list[x] = 1;
								}
							}
							if (type <= SWITCH_EVENT_ALL) {
								listener->allowed_event_list[type] = 1;
							}

							if (type == SWITCH_EVENT_CUSTOM) {
								custom++;
							}
						}

						cur = next;
					}

					switch_safe_free(edup);
				}

				switch_snprintf(log_reply, sizeof(log_reply), "Allowed-LOG: %s\n", allowed_log ? "true" : "false");

				if (allowed_log) {
					switch_set_flag(listener, LFLAG_ALLOW_LOG);
				}

				if (allowed_api) {
					char delim = ',';
					char *cur, *next;

					switch_snprintf(api_reply, sizeof(api_reply), "Allowed-API: %s\n", allowed_api);

					switch_core_hash_init(&listener->allowed_api_hash);

					edup = strdup(allowed_api);

					if (strchr(edup, ' ')) {
						delim = ' ';
					}

					for (cur = edup; cur;) {
						if ((next = strchr(cur, delim))) {
							*next++ = '\0';
						}

						switch_core_hash_insert(listener->allowed_api_hash, cur, MARKER);

						cur = next;
					}

					switch_safe_free(edup);
				}

			}


		  bot:
			switch_event_destroy(&params);

			if (authed) {
				switch_set_flag_locked(listener, LFLAG_AUTHED);
				switch_snprintf(reply, reply_len, "~Reply-Text: +OK accepted\n%s%s%s\n", event_reply, api_reply, log_reply);
			} else {
				switch_snprintf(reply, reply_len, "-ERR invalid");
				switch_clear_flag_locked(listener, LFLAG_RUNNING);
			}

			if (x_domain_root) {
				switch_xml_free(x_domain_root);
			}

		}

		goto done;
	}

	if (!strncasecmp(cmd, "filter ", 7)) {
		char *header_name = cmd + 7;
		char *header_val = NULL;

		strip_cr(header_name);

		while (header_name && *header_name && *header_name == ' ')
			header_name++;

		if ((header_val = strchr(header_name, ' '))) {
			*header_val++ = '\0';
		}

		switch_mutex_lock(listener->filter_mutex);
		if (!listener->filters) {
			switch_event_create_plain(&listener->filters, SWITCH_EVENT_CLONE);
			switch_clear_flag(listener->filters, EF_UNIQ_HEADERS);
		}

		if (!strcasecmp(header_name, "delete") && header_val) {
			header_name = header_val;
			if ((header_val = strchr(header_name, ' '))) {
				*header_val++ = '\0';
			}
			if (!strcasecmp(header_name, "all")) {
				switch_event_destroy(&listener->filters);
				switch_event_create_plain(&listener->filters, SWITCH_EVENT_CLONE);
			} else {
				switch_event_del_header_val(listener->filters, header_name, header_val);
			}
			switch_snprintf(reply, reply_len, "+OK filter deleted. [%s][%s]", header_name, switch_str_nil(header_val));
		} else if (header_val) {
			if (!strcasecmp(header_name, "add")) {
				header_name = header_val;
				if ((header_val = strchr(header_name, ' '))) {
					*header_val++ = '\0';
				}
			}
			switch_event_add_header_string(listener->filters, SWITCH_STACK_BOTTOM, header_name, header_val);
			switch_snprintf(reply, reply_len, "+OK filter added. [%s]=[%s]", header_name, header_val);
		} else {
			switch_snprintf(reply, reply_len, "-ERR invalid syntax");
		}
		switch_mutex_unlock(listener->filter_mutex);

		goto done;
	}

	if (listener->session && !strncasecmp(cmd, "resume", 6)) {
		switch_set_flag_locked(listener, LFLAG_RESUME);
		switch_channel_set_variable(switch_core_session_get_channel(listener->session), "socket_resume", "true");
		switch_snprintf(reply, reply_len, "+OK");
		goto done;
	}

	if (listener->session || !strncasecmp(cmd, "myevents ", 9)) {
		switch_channel_t *channel = NULL;

		if (listener->session) {
			channel = switch_core_session_get_channel(listener->session);
		}

		if (!strncasecmp(cmd, "connect", 7)) {
			switch_event_t *call_event;
			char *event_str;
			switch_size_t len;

			switch_set_flag_locked(listener, LFLAG_CONNECTED);
			switch_event_create(&call_event, SWITCH_EVENT_CHANNEL_DATA);

			if (channel) {
				switch_caller_profile_event_set_data(switch_channel_get_caller_profile(channel), "Channel", call_event);
				switch_channel_event_set_data(channel, call_event);
			}
			switch_event_add_header_string(call_event, SWITCH_STACK_BOTTOM, "Content-Type", "command/reply");
			switch_event_add_header_string(call_event, SWITCH_STACK_BOTTOM, "Reply-Text", "+OK\n");
			switch_event_add_header_string(call_event, SWITCH_STACK_BOTTOM, "Socket-Mode", switch_test_flag(listener, LFLAG_ASYNC) ? "async" : "static");
			switch_event_add_header_string(call_event, SWITCH_STACK_BOTTOM, "Control", switch_test_flag(listener, LFLAG_FULL) ? "full" : "single-channel");

			switch_event_serialize(call_event, &event_str, SWITCH_TRUE);
			switch_assert(event_str);
			len = strlen(event_str);
			es_listener_send(listener, event_str, &len);
			switch_safe_free(event_str);
			switch_event_destroy(&call_event);
			//switch_snprintf(reply, reply_len, "+OK");
			goto done_noreply;
		} else if (!strncasecmp(cmd, "getvar", 6)) {
			char *arg;
			const char *val = "";

			strip_cr(cmd);

			if ((arg = strchr(cmd, ' '))) {
				*arg++ = '\0';
				if (!(val = switch_channel_get_variable(channel, arg))) {
					val = "";
				}

			}
			switch_snprintf(reply, reply_len, "%s", val);
			goto done;
		} else if (!strncasecmp(cmd, "myevents", 8)) {
			if (switch_test_flag(listener, LFLAG_MYEVENTS)) {
				switch_snprintf(reply, reply_len, "-ERR aready enabled.");
				goto done;
			}

			if (!listener->session) {
				char *uuid;

				if ((uuid = cmd + 9)) {
					char *fmt;
					strip_cr(uuid);

					if ((fmt = strchr(uuid, ' '))) {
						*fmt++ = '\0';
					}

					if (!(listener->session = switch_core_session_locate(uuid))) {
						if (fmt) {
							switch_snprintf(reply, reply_len, "-ERR invalid uuid");
							goto done;
						}
					}

					if ((fmt = strchr(uuid, ' '))) {
						if (!strcasecmp(fmt, "xml")) {
							listener->format = EVENT_FORMAT_XML;
						} else if (!strcasecmp(fmt, "plain")) {
							listener->format = EVENT_FORMAT_PLAIN;
						} else if (!strcasecmp(fmt, "json")) {
							listener->format = EVENT_FORMAT_JSON;
						}
					}

					switch_set_flag_locked(listener, LFLAG_SESSION);
					switch_set_flag_locked(listener, LFLAG_ASYNC);
				}


			}

			listener->event_list[SWITCH_EVENT_CHANNEL_ANSWER] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_APPLICATION] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_BRIDGE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_CREATE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_DATA] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_DESTROY] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_EXECUTE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_EXECUTE_COMPLETE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_HANGUP] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_HANGUP_COMPLETE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_ORIGINATE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_UUID] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_OUTGOING] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_PARK] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_PROGRESS] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_PROGRESS_MEDIA] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_STATE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_UNBRIDGE] = 1;
			listener->event_list[SWITCH_EVENT_CHANNEL_UNPARK] = 1;
			listener->event_list[SWITCH_EVENT_DETECTED_SPEECH] = 1;
			listener->event_list[SWITCH_EVENT_DTMF] = 1;
			listener->event_list[SWITCH_EVENT_NOTALK] = 1;
			listener->event_list[SWITCH_EVENT_TALK] = 1;
			switch_set_flag_locked(listener, LFLAG_MYEVENTS);
			switch_set_flag_locked(listener, LFLAG_EVENTS);
			if (strstr(cmd, "xml") || strstr(cmd, "XML")) {
				listener->format = EVENT_FORMAT_XML;
			}
			if (strstr(cmd, "json") || strstr(cmd, "JSON")) {
				listener->format = EVENT_FORMAT_JSON;
			}
			switch_snprintf(reply, reply_len, "+OK Events Enabled");
			goto done;
		}
	}


	if (!strncasecmp(cmd, "divert_events", 13)) {
		char *onoff = cmd + 13;
		switch_channel_t *channel;

		if (!listener->session) {
			switch_snprintf(reply, reply_len, "-ERR not controlling a session.");
			goto done;
		}

		channel = switch_core_session_get_channel(listener->session);

		while (*onoff == ' ') {
			onoff++;
		}

		if (*onoff == '\r' || *onoff == '\n') {
			onoff = NULL;
		} else {
			strip_cr(onoff);
		}

		if (zstr(onoff)) {
			switch_snprintf(reply, reply_len, "-ERR missing value.");
			goto done;
		}


		if (!strcasecmp(onoff, "on")) {
			switch_snprintf(reply, reply_len, "+OK events diverted");
			switch_channel_set_flag(channel, CF_DIVERT_EVENTS);
		} else {
			switch_snprintf(reply, reply_len, "+OK events not diverted");
			switch_channel_clear_flag(channel, CF_DIVERT_EVENTS);
		}

		goto done;

	}

	if (!strncasecmp(cmd, "sendmsg", 7)) {
		switch_core_session_t *session;
		char *uuid = cmd + 7;
		const char *async_var = switch_event_get_header(*event, "async");
		int async = switch_test_flag(listener, LFLAG_ASYNC);

		if (switch_true(async_var)) {
			async = 1;
		}

		while (*uuid == ' ') {
			uuid++;
		}

		if (*uuid == '\r' || *uuid == '\n') {
			uuid = NULL;
		} else {
			strip_cr(uuid);
		}

		if (zstr(uuid)) {
			uuid = switch_event_get_header(*event, "session-id");
		}

		if (uuid && listener->session && !strcmp(uuid, switch_core_session_get_uuid(listener->session))) {
			uuid = NULL;
		}

		if (zstr(uuid) && listener->session) {
			if (async) {
				if ((status = switch_core_session_queue_private_event(listener->session, event, SWITCH_FALSE)) == SWITCH_STATUS_SUCCESS) {
					switch_snprintf(reply, reply_len, "+OK");
				} else {
					switch_snprintf(reply, reply_len, "-ERR memory error");
				}
			} else {
				switch_ivr_parse_event(listener->session, *event);
				switch_snprintf(reply, reply_len, "+OK");
			}
		} else {
			if (!zstr(uuid) && (session = switch_core_session_locate(uuid))) {
				if ((status = switch_core_session_queue_private_event(session, event, SWITCH_FALSE)) == SWITCH_STATUS_SUCCESS) {
					switch_snprintf(reply, reply_len, "+OK");
				} else {
					switch_snprintf(reply, reply_len, "-ERR memory error");
				}
				switch_core_session_rwunlock(session);
			} else {
				switch_snprintf(reply, reply_len, "-ERR invalid session id [%s]", switch_str_nil(uuid));
			}
		}

		goto done;

	}

	if (switch_test_flag(listener, LFLAG_OUTBOUND) && !switch_test_flag(listener, LFLAG_FULL)) {
		goto done;
	}


	if (!strncasecmp(cmd, "sendevent", 9)) {
		char *ename;
		const char *uuid = NULL;
		char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
		switch_uuid_str(uuid_str, sizeof(uuid_str));

		switch_event_add_header_string(*event, SWITCH_STACK_BOTTOM, "Event-UUID", uuid_str);

		strip_cr(cmd);

		ename = cmd + 9;

		while (ename && (*ename == '\t' || *ename == ' ')) {
			++ename;
		}

		if (ename && (*ename == '\r' || *ename == '\n')) {
			ename = NULL;
		}

		if (ename) {
			switch_event_types_t etype;
			if (switch_name_event(ename, &etype) == SWITCH_STATUS_SUCCESS) {
				const char *subclass_name = switch_event_get_header(*event, "Event-Subclass");
				(*event)->event_id = etype;

				if (etype == SWITCH_EVENT_CUSTOM && subclass_name) {
					switch_event_set_subclass_name(*event, subclass_name);
				}
			}
		}

		if ((uuid = switch_event_get_header(*event, "unique-id"))) {
			switch_core_session_t *dsession;

			if ((dsession = switch_core_session_locate(uuid))) {
				switch_core_session_queue_event(dsession, event);
				switch_core_session_rwunlock(dsession);
			}
		}

		if (*event) {
			switch_event_prep_for_delivery(*event);
			switch_event_fire(event);
		}
		switch_snprintf(reply, reply_len, "+OK %s", uuid_str);
		goto done;
	} else if (!strncasecmp(cmd, "api ", 4)) {
		struct api_command_struct acs = { 0 };
		char *console_execute = switch_event_get_header(*event, "console_execute");

		char *api_cmd = cmd + 4;
		char *arg = NULL;
		strip_cr(api_cmd);

		if (listener->allowed_api_hash) {
			char *api_copy = strdup(api_cmd);
			char *arg_copy = NULL;
			int ok = 0;

			switch_assert(api_copy);

			if ((arg_copy = strchr(api_copy, ' '))) {
				*arg_copy++ = '\0';
			}

			ok = auth_api_command(listener, api_copy, arg_copy);
			free(api_copy);

			if (!ok) {
				switch_snprintf(reply, reply_len, "-ERR permission denied");
				status = SWITCH_STATUS_SUCCESS;
				goto done;
			}
		}

		if (!(acs.console_execute = switch_true(console_execute))) {
			if ((arg = strchr(api_cmd, ' '))) {
				*arg++ = '\0';
			}
		}

		acs.listener = listener;
		acs.api_cmd = api_cmd;
		acs.arg = arg;
		acs.bg = 0;


		api_exec(NULL, (void *) &acs);

		status = SWITCH_STATUS_SUCCESS;
		goto done_noreply;
	} else if (!strncasecmp(cmd, "bgapi ", 6)) {
		struct api_command_struct *acs = NULL;
		char *api_cmd = cmd + 6;
		char *arg = NULL;
		char *uuid_str = NULL;
		switch_memory_pool_t *pool;
		switch_thread_t *thread;
		switch_threadattr_t *thd_attr = NULL;
		switch_uuid_t uuid;
		int sanity;

		strip_cr(api_cmd);

		if ((arg = strchr(api_cmd, ' '))) {
			*arg++ = '\0';
		}

		if (listener->allowed_api_hash) {
			if (!auth_api_command(listener, api_cmd, arg)) {
				switch_snprintf(reply, reply_len, "-ERR permission denied");
				status = SWITCH_STATUS_SUCCESS;
				goto done;
			}
		}

		switch_core_new_memory_pool(&pool);
		acs = switch_core_alloc(pool, sizeof(*acs));
		switch_assert(acs);
		acs->pool = pool;
		acs->listener = listener;
		acs->console_execute = 0;

		acs->api_cmd = switch_core_strdup(acs->pool, api_cmd);
		if (arg) {
			acs->arg = switch_core_strdup(acs->pool, arg);
		}
		acs->bg = 1;

		switch_threadattr_create(&thd_attr, acs->pool);
		switch_threadattr_detach_set(thd_attr, 1);
		switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);

		if ((uuid_str = switch_event_get_header(*event, "job-uuid"))) {
			switch_copy_string(acs->uuid_str, uuid_str, sizeof(acs->uuid_str));
		} else {
			switch_uuid_get(&uuid);
			switch_uuid_format(acs->uuid_str, &uuid);
		}
		switch_copy_string(acs->bg_owner_uuid_str, switch_core_session_get_uuid(listener->session), sizeof(acs->bg_owner_uuid_str));
		switch_snprintf(reply, reply_len, "~Reply-Text: +OK Job-UUID: %s\nJob-UUID: %s\n\n", acs->uuid_str, acs->uuid_str);
		switch_thread_create(&thread, thd_attr, api_exec, acs, acs->pool);
		sanity = 2000;
		while (!acs->ack) {
			switch_cond_next();
			if (--sanity <= 0)
				break;
		}
		if (acs->ack == -1) {
			acs->ack--;
		}

		status = SWITCH_STATUS_SUCCESS;
		goto done_noreply;
	} else if (!strncasecmp(cmd, "log", 3)) {

		char *level_s, *p;
		switch_log_level_t ltype = SWITCH_LOG_DEBUG;

		if (!switch_test_flag(listener, LFLAG_ALLOW_LOG)) {
			switch_snprintf(reply, reply_len, "-ERR permission denied");
			goto done;
		}
		//pull off the first newline/carriage return
		strip_cr(cmd);

		//move past the command
		level_s = cmd + 3;

		while(*level_s == ' ') {
			level_s++;
		}

		if ((p = strchr(level_s, ' '))) {
			*p = '\0';
		}

		//see if we lined up on an argument or not
		if (!zstr(level_s)) {
			ltype = switch_log_str2level(level_s);
		}

		if (ltype != SWITCH_LOG_INVALID) {
			listener->level = ltype;
			switch_set_flag(listener, LFLAG_LOG);
			switch_snprintf(reply, reply_len, "+OK log level %s [%d]", level_s, listener->level);
		} else {
			switch_snprintf(reply, reply_len, "-ERR invalid log level");
		}
	} else if (!strncasecmp(cmd, "linger", 6)) {
		if (listener->session) {
			time_t linger_time = 600; /* sounds reasonable? */
			if (*(cmd+6) == ' ' && *(cmd+7)) { /*how long do you want to linger?*/
				linger_time = (time_t) atoi(cmd+7);
			} else {
				linger_time = (time_t) -1;
			}

			listener->linger_timeout = linger_time;
			switch_set_flag_locked(listener, LFLAG_LINGER);
			if (listener->linger_timeout != (time_t) -1) {
				switch_snprintf(reply, reply_len, "+OK will linger %d seconds", (int)linger_time);
			} else {
				switch_snprintf(reply, reply_len, "+OK will linger");
			}
		} else {
			switch_snprintf(reply, reply_len, "-ERR not controlling a session");
		}
	} else if (!strncasecmp(cmd, "nolinger", 8)) {
		if (listener->session) {
			switch_clear_flag_locked(listener, LFLAG_LINGER);
			switch_snprintf(reply, reply_len, "+OK will not linger");
		} else {
			switch_snprintf(reply, reply_len, "-ERR not controlling a session");
		}
	} else if (!strncasecmp(cmd, "nolog", 5)) {
		flush_listener(listener, SWITCH_TRUE, SWITCH_FALSE);
		if (switch_test_flag(listener, LFLAG_LOG)) {
			switch_clear_flag_locked(listener, LFLAG_LOG);
			switch_snprintf(reply, reply_len, "+OK no longer logging");
		} else {
			switch_snprintf(reply, reply_len, "-ERR not loging");
		}
	} else if (!strncasecmp(cmd, "event", 5)) {
		char *next, *cur;
		uint32_t count = 0, key_count = 0;
		uint8_t custom = 0;

		strip_cr(cmd);
		cur = cmd + 5;

		if ((cur = strchr(cur, ' '))) {
			for (cur++; cur; count++) {
				switch_event_types_t type;

				if ((next = strchr(cur, ' '))) {
					*next++ = '\0';
				}

				if (!count) {
					if (!strcasecmp(cur, "xml")) {
						listener->format = EVENT_FORMAT_XML;
						goto end;
					} else if (!strcasecmp(cur, "plain")) {
						listener->format = EVENT_FORMAT_PLAIN;
						goto end;
					} else if (!strcasecmp(cur, "json")) {
						listener->format = EVENT_FORMAT_JSON;
						goto end;
					}
				}


				if (custom) {
					if (!listener->allowed_event_hash || switch_core_hash_find(listener->allowed_event_hash, cur)) {
						switch_core_hash_insert(listener->event_hash, cur, MARKER);
					} else {
						switch_snprintf(reply, reply_len, "-ERR permission denied");
						goto done;
					}
				} else if (switch_name_event(cur, &type) == SWITCH_STATUS_SUCCESS) {
					if (switch_test_flag(listener, LFLAG_AUTH_EVENTS) && !listener->allowed_event_list[type] &&
						!switch_test_flag(listener, LFLAG_ALL_EVENTS_AUTHED)) {
						switch_snprintf(reply, reply_len, "-ERR permission denied");
						goto done;
					}

					key_count++;
					if (type == SWITCH_EVENT_ALL) {
						uint32_t x = 0;
						for (x = 0; x < SWITCH_EVENT_ALL; x++) {
							listener->event_list[x] = 1;
						}

						if (!listener->allowed_event_hash) {
							set_all_custom(listener);
						} else {
							set_allowed_custom(listener);
						}

					}
					if (type <= SWITCH_EVENT_ALL) {
						listener->event_list[type] = 1;
					}
					if (type == SWITCH_EVENT_CUSTOM) {
						custom++;
					}
				}

			  end:
				cur = next;
			}
		}

		if (!key_count) {
			switch_snprintf(reply, reply_len, "-ERR no keywords supplied");
			goto done;
		}

		if (!switch_test_flag(listener, LFLAG_EVENTS)) {
			switch_set_flag_locked(listener, LFLAG_EVENTS);
		}

		switch_snprintf(reply, reply_len, "+OK event listener enabled %s", format2str(listener->format));

	} else if (!strncasecmp(cmd, "nixevent", 8)) {
		char *next, *cur;
		uint32_t key_count = 0;
		uint8_t custom = 0;

		strip_cr(cmd);
		cur = cmd + 8;

		if ((cur = strchr(cur, ' '))) {
			for (cur++; cur;) {
				switch_event_types_t type;

				if ((next = strchr(cur, ' '))) {
					*next++ = '\0';
				}

				if (custom) {
					switch_core_hash_delete(listener->event_hash, cur);
				} else if (switch_name_event(cur, &type) == SWITCH_STATUS_SUCCESS) {
					uint32_t x = 0;
					key_count++;

					if (type == SWITCH_EVENT_CUSTOM) {
						custom++;
					} else if (type == SWITCH_EVENT_ALL) {
						for (x = 0; x <= SWITCH_EVENT_ALL; x++) {
							listener->event_list[x] = 0;
						}
					} else {
						if (listener->event_list[SWITCH_EVENT_ALL]) {
							listener->event_list[SWITCH_EVENT_ALL] = 0;
							for (x = 0; x < SWITCH_EVENT_ALL; x++) {
								listener->event_list[x] = 1;
							}
						}
						listener->event_list[type] = 0;
					}
				}

				cur = next;
			}
		}

		if (!key_count) {
			switch_snprintf(reply, reply_len, "-ERR no keywords supplied");
			goto done;
		}

		if (!switch_test_flag(listener, LFLAG_EVENTS)) {
			switch_set_flag_locked(listener, LFLAG_EVENTS);
		}

		switch_snprintf(reply, reply_len, "+OK events nixed");

	} else if (!strncasecmp(cmd, "noevents", 8)) {
		flush_listener(listener, SWITCH_FALSE, SWITCH_TRUE);

		if (switch_test_flag(listener, LFLAG_EVENTS)) {
			uint8_t x = 0;
			switch_clear_flag_locked(listener, LFLAG_EVENTS);
			for (x = 0; x <= SWITCH_EVENT_ALL; x++) {
				listener->event_list[x] = 0;
			}
			/* wipe the hash */
			switch_core_hash_destroy(&listener->event_hash);
			switch_core_hash_init(&listener->event_hash);
			switch_snprintf(reply, reply_len, "+OK no longer listening for events");
		} else {
			switch_snprintf(reply, reply_len, "-ERR not listening for events");
		}
	}

  done:

	if (zstr(reply)) {
		switch_snprintf(reply, reply_len, "-ERR command not found");
	}

  done_noreply:

	if (event) {
		switch_event_destroy(event);
	}

	return status;
}

static void *SWITCH_THREAD_FUNC listener_run(switch_thread_t *thread, void *obj)
{
	listener_t *listener = (listener_t *) obj;
	char buf[1024];
	switch_size_t len;
	switch_status_t status;
	switch_event_t *event;
	char reply[512] = "";
	switch_core_session_t *session = NULL;
	switch_channel_t *channel = NULL;
	switch_event_t *revent = NULL;
	const char *var;
	int locked = 1;

	switch_mutex_lock(globals.listener_mutex);
	prefs.threads++;
	switch_mutex_unlock(globals.listener_mutex);

	switch_assert(listener != NULL);

	if ((session = listener->session)) {
		if (switch_core_session_read_lock(session) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to lock session!\n");
			locked = 0;
			session = NULL;
			goto done;
		}

		listener->lock_acquired = 1;
	}

	if (!listener->sock) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Listener socket is null!\n");
		switch_clear_flag_locked(listener, LFLAG_RUNNING);
		goto done;
	}

	switch_socket_opt_set(listener->sock, SWITCH_SO_TCP_NODELAY, TRUE);
	switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, TRUE);
	es_listener_io_init(listener);

	if (prefs.acl_count && listener->sa && !zstr(listener->remote_ip)) {
		uint32_t x = 0;

		for (x = 0; x < prefs.acl_count; x++) {
			if (!switch_check_network_list_ip(listener->remote_ip, prefs.acl[x])) {
				const char message[] = "Access Denied, go away.\n";
				int mlen = (int)strlen(message);

				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "IP %s Rejected by acl \"%s\"\n", listener->remote_ip,
								  prefs.acl[x]);

				switch_snprintf(buf, sizeof(buf), "Content-Type: text/rude-rejection\nContent-Length: %d\n\n", mlen);
				len = strlen(buf);
				es_listener_send(listener, buf, &len);
				len = mlen;
				es_listener_send(listener, message, &len);
				goto done;
			}
		}
	}

	if (globals.debug > 0) {
		if (zstr(listener->remote_ip)) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Connection Open\n");
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Connection Open from %s:%d\n", listener->remote_ip,
							  listener->remote_port);
		}
	}

	switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, TRUE);
	switch_set_flag_locked(listener, LFLAG_RUNNING);
	add_listener(listener);

	if (session && switch_test_flag(listener, LFLAG_AUTHED)) {
		switch_event_t *ievent = NULL;

		switch_set_flag_locked(listener, LFLAG_SESSION);
		status = read_packet(listener, &ievent, 25);

		if (status != SWITCH_STATUS_SUCCESS || !ievent) {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_CRIT, "Socket Error!\n");
			switch_clear_flag_locked(listener, LFLAG_RUNNING);
			goto done;
		}


		if (parse_command(listener, &ievent, reply, sizeof(reply)) != SWITCH_STATUS_SUCCESS) {
			switch_clear_flag_locked(listener, LFLAG_RUNNING);
			goto done;
		}


	} else {
		switch_snprintf(buf, sizeof(buf), "Content-Type: auth/request\n\n");

		len = strlen(buf);
		es_listener_send(listener, buf, &len);

		while (!switch_test_flag(listener, LFLAG_AUTHED)) {
			status = read_packet(listener, &event, 25);
			if (status != SWITCH_STATUS_SUCCESS) {
				goto done;
			}
			if (!event) {
				continue;
			}

			if (parse_command(listener, &event, reply, sizeof(reply)) != SWITCH_STATUS_SUCCESS) {
				switch_clear_flag_locked(listener, LFLAG_RUNNING);
				goto done;
			}
			if (*reply != '\0') {
				if (*reply == '~') {
					switch_snprintf(buf, sizeof(buf), "Content-Type: command/reply\n%s", reply + 1);
				} else {
					switch_snprintf(buf, sizeof(buf), "Content-Type: command/reply\nReply-Text: %s\n\n", reply);
				}
				len = strlen(buf);
				es_listener_send(listener, buf, &len);
			}
			break;
		}
	}

	while (!prefs.done && switch_test_flag(listener, LFLAG_RUNNING) && listen_list.ready) {
		len = sizeof(buf);
		memset(buf, 0, len);
		status = read_packet(listener, &revent, 0);

		if (status != SWITCH_STATUS_SUCCESS) {
			break;
		}

		if (!revent) {
			continue;
		}

		if (parse_command(listener, &revent, reply, sizeof(reply)) != SWITCH_STATUS_SUCCESS) {
			switch_clear_flag_locked(listener, LFLAG_RUNNING);
			break;
		}

		if (revent) {
			switch_event_destroy(&revent);
		}

		if (*reply != '\0') {
			if (*reply == '~') {
				switch_snprintf(buf, sizeof(buf), "Content-Type: command/reply\n%s", reply + 1);
			} else {
				switch_snprintf(buf, sizeof(buf), "Content-Type: command/reply\nReply-Text: %s\n\n", reply);
			}
			len = strlen(buf);
			es_listener_send(listener, buf, &len);
		}

	}

  done:

	if (revent) {
		switch_event_destroy(&revent);
	}

	remove_listener(listener);

	if (globals.debug > 0) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Session complete, waiting for children\n");
	}

	switch_thread_rwlock_wrlock(listener->rwlock);
	flush_listener(listener, SWITCH_TRUE, SWITCH_TRUE);
	switch_mutex_lock(listener->filter_mutex);
	if (listener->filters) {
		switch_event_destroy(&listener->filters);
	}
	switch_mutex_unlock(listener->filter_mutex);

	if (listener->session && locked) {
		channel = switch_core_session_get_channel(listener->session);
	}

	if (channel && switch_channel_get_state(channel) != CS_HIBERNATE &&
		!switch_channel_test_flag(channel, CF_REDIRECT) && !switch_channel_test_flag(channel, CF_TRANSFER) && !switch_channel_test_flag(channel, CF_RESET) &&
		(switch_test_flag(listener, LFLAG_RESUME) || ((var = switch_channel_get_variable(channel, "socket_resume")) && switch_true(var)))) {
		switch_channel_set_state(channel, CS_RESET);
	}

	if (listener->sock) {
		send_disconnect(listener, "Disconnected, goodbye.\nSee you at ClueCon! http://www.cluecon.com/\n");
	}

	/* Tear down the io_uring rings (cancelling/draining any in-flight
	   requests, or intentionally leaking them if unconfirmed) before the
	   listener socket is closed. */
	es_listener_io_destroy(listener);

	if (listener->sock) {
		close_socket(&listener->sock);
	}
	switch_thread_rwlock_unlock(listener->rwlock);

	if (globals.debug > 0) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "Connection Closed\n");
	}

	switch_core_hash_destroy(&listener->event_hash);

	if (listener->allowed_event_hash) {
		switch_core_hash_destroy(&listener->allowed_event_hash);
	}

	if (listener->allowed_api_hash) {
		switch_core_hash_destroy(&listener->allowed_api_hash);
	}

	if (listener->session) {
		if (locked) {
			switch_channel_clear_flag(switch_core_session_get_channel(listener->session), CF_CONTROLLED);
		}
		switch_clear_flag_locked(listener, LFLAG_SESSION);
		if (locked) {
			switch_core_session_rwunlock(listener->session);
		}
	} else if (listener->pool) {
		switch_memory_pool_t *pool = listener->pool;
		switch_core_destroy_memory_pool(&pool);
	}

	switch_mutex_lock(globals.listener_mutex);
	prefs.threads--;
	switch_mutex_unlock(globals.listener_mutex);

	listener->finished = 1;

	return NULL;
}


/* Create a thread for the socket and launch it */
static switch_status_t launch_listener_thread(listener_t *listener)
{
	switch_thread_t *thread;
	switch_threadattr_t *thd_attr = NULL;

	switch_threadattr_create(&thd_attr, listener->pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	return switch_thread_create(&thread, thd_attr, listener_run, listener, listener->pool);
}

static int es_toggle_parse(const char *v)
{
	if (zstr(v)) return -1;
	if (!strcasecmp(v, "1") || !strcasecmp(v, "true") ||
		!strcasecmp(v, "yes") || !strcasecmp(v, "on")) return 1;
	if (!strcasecmp(v, "0") || !strcasecmp(v, "false") ||
		!strcasecmp(v, "no") || !strcasecmp(v, "off")) return 0;
	return -1;
}

static int config(void)
{
	char *cf = "event_socket.conf";
	switch_xml_t cfg, xml, settings, param;
	const char *env_uring;

	memset(&prefs, 0, sizeof(prefs));

	/* Opt-in io_uring transport (default off). The XML param, if present,
	   overrides the environment variable. */
	env_uring = getenv("FS_EVENT_SOCKET_IO_URING");
	if (env_uring) {
		int t = es_toggle_parse(env_uring);
		if (t >= 0) prefs.io_uring = t;
		else switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_socket: invalid FS_EVENT_SOCKET_IO_URING value ignored\n");
	}

	if (!(xml = switch_xml_open_cfg(cf, &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of %s failed\n", cf);
	} else {
		if ((settings = switch_xml_child(cfg, "settings"))) {
			for (param = switch_xml_child(settings, "param"); param; param = param->next) {
				char *var = (char *) switch_xml_attr_soft(param, "name");
				char *val = (char *) switch_xml_attr_soft(param, "value");

				if (!strcmp(var, "listen-ip")) {
					set_pref_ip(val);
				} else if (!strcmp(var, "debug")) {
					globals.debug = atoi(val);
				} else if (!strcmp(var, "nat-map")) {
					if (switch_true(val) && switch_nat_get_type()) {
						prefs.nat_map = 1;
					}
				} else if (!strcmp(var, "listen-port")) {
					prefs.port = (uint16_t) atoi(val);
				} else if (!strcmp(var, "password")) {
					set_pref_pass(val);
				} else if (!strcasecmp(var, "apply-inbound-acl") && ! zstr(val)) {
					if (prefs.acl_count < MAX_ACL) {
						prefs.acl[prefs.acl_count++] = strdup(val);
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Max acl records of %d reached\n", MAX_ACL);
					}
				} else if (!strcasecmp(var, "stop-on-bind-error")) {
					prefs.stop_on_bind_error = switch_true(val) ? 1 : 0;
				} else if (!strcasecmp(var, "io-uring")) {
					int t = es_toggle_parse(val);
					if (t >= 0) prefs.io_uring = t;
					else switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_socket: invalid io-uring value '%s' ignored\n", val ? val : "");
				}
			}
		}
		switch_xml_free(xml);
	}

	if (zstr(prefs.ip)) {
		set_pref_ip("127.0.0.1");
	}

	if (zstr(prefs.password)) {
		set_pref_pass("ClueCon");
	}

	if (!prefs.nat_map) {
		prefs.nat_map = 0;
	}

	if (!prefs.acl_count) {
		prefs.acl[prefs.acl_count++] = strdup("loopback.auto");
	}

	if (prefs.nat_map) {
		prefs.nat_map = 0;
	}

	if (!prefs.port) {
		prefs.port = 8021;
	}

	return 0;
}


SWITCH_MODULE_RUNTIME_FUNCTION(mod_event_socket_runtime)
{
	switch_memory_pool_t *pool = NULL, *listener_pool = NULL;
	switch_status_t rv;
	switch_sockaddr_t *sa;
	switch_socket_t *inbound_socket = NULL;
	listener_t *listener;
	uint32_t x = 0;
	uint32_t errs = 0;
#if FS_ES_IO_URING_SUPPORTED
	es_uring_t *accept_ring = NULL;
	int accept_unresolved_logged = 0;
#endif

	if (switch_core_new_memory_pool(&pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
		return SWITCH_STATUS_TERM;
	}

	config();

	if (prefs.io_uring) {
#if FS_ES_IO_URING_SUPPORTED
		es_uring_t *probe = es_uring_create(ES_URING_ENTRIES);
		if (probe) {
			es_uring_destroy(&probe);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE,
							  "event_socket: io_uring enabled for listener sockets (traditional IO remains fallback)\n");
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "event_socket: io_uring requested but unavailable (%s); using traditional IO\n", strerror(errno));
			prefs.io_uring = 0;
		}
#else
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "event_socket: io_uring requested but not supported on this build/platform; using traditional IO\n");
		prefs.io_uring = 0;
#endif
	}

	while (!prefs.done) {
		rv = switch_sockaddr_info_get(&sa, prefs.ip, SWITCH_UNSPEC, prefs.port, 0, pool);
		if (rv) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot get information about IP address %s\n", prefs.ip);
			goto fail;
		}
		rv = switch_socket_create(&listen_list.sock, switch_sockaddr_get_family(sa), SOCK_STREAM, SWITCH_PROTO_TCP, pool);
		if (rv)
			goto sock_fail;
		rv = switch_socket_opt_set(listen_list.sock, SWITCH_SO_REUSEADDR, 1);
		if (rv)
			goto sock_fail;
#ifdef WIN32
		/* Enable dual-stack listening on Windows (if the listening address is IPv6), it's default on Linux */
		if (switch_sockaddr_get_family(sa) == AF_INET6) {
			rv = switch_socket_opt_set(listen_list.sock, SWITCH_SO_IPV6_V6ONLY, 0);
			if (rv) goto sock_fail;
		}
#endif
		rv = switch_socket_bind(listen_list.sock, sa);
		if (rv)
			goto sock_fail;
		rv = switch_socket_listen(listen_list.sock, 5);
		if (rv)
			goto sock_fail;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Socket up listening on %s:%u\n", prefs.ip, prefs.port);

		if (prefs.nat_map) {
			switch_nat_add_mapping(prefs.port, SWITCH_NAT_TCP, NULL, SWITCH_FALSE);
		}

		break;
	  sock_fail:
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error! Could not listen on %s:%u\n", prefs.ip, prefs.port);
		if (prefs.stop_on_bind_error) {
			prefs.done = 1;
			goto fail;
		}
		switch_yield(100000);
	}

	listen_list.ready = 1;

#if FS_ES_IO_URING_SUPPORTED
	if (prefs.io_uring) {
		accept_ring = es_uring_create(ES_URING_ENTRIES);
		if (!accept_ring) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "event_socket: io_uring accept ring unavailable (%s); using traditional accept\n", strerror(errno));
		}
	}
#endif

	while (!prefs.done) {
		int accepted_via_uring = 0;
#if FS_ES_IO_URING_SUPPORTED
		struct sockaddr_storage uring_peer;
		socklen_t uring_peerlen = 0;
		int uring_fd = -1;
		memset(&uring_peer, 0, sizeof(uring_peer));
#endif

		if (switch_core_new_memory_pool(&listener_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
			goto end;
		}

#if FS_ES_IO_URING_SUPPORTED
		if (prefs.io_uring && accept_ring && es_uring_has_unresolved(accept_ring)) {
			/* Quarantine the listening socket: a kernel-owned ACCEPT/cancel may
			   still reference it, so never invoke traditional accept() while
			   that is unconfirmed. Retry abort/drain in bounded steps. */
			accept_ring->broken = 1;
			es_uring_abort(accept_ring);
			if (es_uring_has_unresolved(accept_ring)) {
				if (!accept_unresolved_logged) {
					accept_unresolved_logged = 1;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "event_socket: accept ring has %d unconfirmed request(s); "
									  "quarantining listener socket (no traditional accept)\n",
									  es_uring_pending_count(accept_ring));
				}
				switch_core_destroy_memory_pool(&listener_pool);
				if (++errs > 100) {
					goto end;
				}
				switch_yield(100000);
				continue;
			}
		}

		if (prefs.io_uring && accept_ring && !accept_ring->broken) {
			int listen_fd = switch_socket_fd_get(listen_list.sock);
			int ar = listen_fd >= 0 ? es_uring_accept_wait(accept_ring, listen_fd, 200, &uring_peer, &uring_peerlen, &uring_fd) : -EBADF;
			if (ar == 0 && uring_fd >= 0) {
				switch_os_socket_t osfd = uring_fd;
				if (switch_os_sock_put(&inbound_socket, &osfd, listener_pool) == SWITCH_STATUS_SUCCESS && inbound_socket) {
					accepted_via_uring = 1;
					uring_fd = -1;
					errs = 0;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "event_socket: failed to wrap accepted socket\n");
					if (uring_fd >= 0) {
						close(uring_fd);
					}
					switch_core_destroy_memory_pool(&listener_pool);
					continue;
				}
			} else if (ar == 1) {
				/* 200ms idle wakeup: re-check prefs.done without creating a session. */
				switch_core_destroy_memory_pool(&listener_pool);
				continue;
			} else if (ar == -EINTR) {
				switch_core_destroy_memory_pool(&listener_pool);
				continue;
			} else if (ar == -EINVAL || ar == -EOPNOTSUPP || ar == -ENOSYS || ar == -EPERM || ar == -EACCES || ar == -ENOTSUP || ar == -EBUSY) {
				accept_ring->broken = 1;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "event_socket: io_uring accept unavailable (%d); falling back to traditional accept\n", ar);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "io_uring accept error [%s]\n", strerror(-ar));
				switch_core_destroy_memory_pool(&listener_pool);
				if (++errs > 100) {
					goto end;
				}
				continue;
			}
		}
#endif

		if (!accepted_via_uring) {
#if FS_ES_IO_URING_SUPPORTED
			if (accept_ring && es_uring_has_unresolved(accept_ring)) {
				accept_ring->broken = 1;
				if (!accept_unresolved_logged) {
					accept_unresolved_logged = 1;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "event_socket: accept ring has %d unconfirmed request(s); "
									  "quarantining listener socket (no traditional accept)\n",
									  es_uring_pending_count(accept_ring));
				}
				switch_core_destroy_memory_pool(&listener_pool);
				if (++errs > 100) {
					goto end;
				}
				switch_yield(100000);
				continue;
			}
#endif
			if (switch_socket_accept(&inbound_socket, listen_list.sock, listener_pool)) {
				if (prefs.done) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Shutting Down\n");
					switch_core_destroy_memory_pool(&listener_pool);
					goto end;
				} else {
					/* I wish we could use strerror_r here but its not defined everywhere =/ */
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error [%s]\n", strerror(errno));
					switch_core_destroy_memory_pool(&listener_pool);
					if (++errs > 100) {
						goto end;
					}
					continue;
				}
			} else {
				errs = 0;
			}
		}


		if (!(listener = switch_core_alloc(listener_pool, sizeof(*listener)))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Memory Error\n");
			break;
		}

		switch_thread_rwlock_create(&listener->rwlock, listener_pool);
		switch_queue_create(&listener->event_queue, MAX_QUEUE_LEN, listener_pool);
		switch_queue_create(&listener->log_queue, MAX_QUEUE_LEN, listener_pool);

		listener->sock = inbound_socket;
		inbound_socket = NULL;
		listener->pool = listener_pool;
		listener_pool = NULL;
		listener->format = EVENT_FORMAT_PLAIN;
		switch_set_flag(listener, LFLAG_FULL);
		switch_set_flag(listener, LFLAG_ALLOW_LOG);

		switch_mutex_init(&listener->flag_mutex, SWITCH_MUTEX_NESTED, listener->pool);
		switch_mutex_init(&listener->filter_mutex, SWITCH_MUTEX_NESTED, listener->pool);

		switch_core_hash_init(&listener->event_hash);
		switch_socket_create_pollset(&listener->pollfd, listener->sock, SWITCH_POLLIN | SWITCH_POLLERR, listener->pool);



#if FS_ES_IO_URING_SUPPORTED
		if (accepted_via_uring) {
			char ipbuf[64] = "";
			switch_port_t port = 0;

			if (uring_peer.ss_family == AF_INET && uring_peerlen >= (socklen_t)sizeof(struct sockaddr_in)) {
				struct sockaddr_in *sin = (struct sockaddr_in *)&uring_peer;
				inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf));
				port = (switch_port_t)ntohs(sin->sin_port);
			}
#if defined(AF_INET6)
			else if (uring_peer.ss_family == AF_INET6 && uring_peerlen >= (socklen_t)sizeof(struct sockaddr_in6)) {
				struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&uring_peer;
				inet_ntop(AF_INET6, &sin6->sin6_addr, ipbuf, sizeof(ipbuf));
				port = (switch_port_t)ntohs(sin6->sin6_port);
			}
#endif
			switch_snprintf(listener->remote_ip, sizeof(listener->remote_ip), "%s", ipbuf);
			listener->remote_port = port;
			if (!zstr(ipbuf)) {
				switch_sockaddr_new(&listener->sa, ipbuf, port, listener->pool);
			}
			if (!listener->sa &&
				switch_socket_addr_get(&listener->sa, SWITCH_TRUE, listener->sock) == SWITCH_STATUS_SUCCESS &&
				listener->sa) {
				if (!listener->remote_port) {
					listener->remote_port = switch_sockaddr_get_port(listener->sa);
				}
				if (zstr(listener->remote_ip)) {
					switch_get_addr(listener->remote_ip, sizeof(listener->remote_ip), listener->sa);
				}
			}
			if (listener->sa && listener->remote_port) {
				if (launch_listener_thread(listener) == SWITCH_STATUS_SUCCESS)
					continue;
			}
		} else
#endif
		if (switch_socket_addr_get(&listener->sa, SWITCH_TRUE, listener->sock) == SWITCH_STATUS_SUCCESS && listener->sa) {
			switch_get_addr(listener->remote_ip, sizeof(listener->remote_ip), listener->sa);
			if ((listener->remote_port = switch_sockaddr_get_port(listener->sa))) {
				if (launch_listener_thread(listener) == SWITCH_STATUS_SUCCESS)
					continue;
			}
		}

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error initilizing connection\n");
		close_socket(&listener->sock);
		expire_listener(&listener);

	}

  end:

#if FS_ES_IO_URING_SUPPORTED
	if (es_uring_destroy(&accept_ring)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "event_socket: accept ring leaked with unconfirmed kernel requests; "
						  "listener socket will not be reused\n");
	}
#endif

	close_socket(&listen_list.sock);

	if (prefs.nat_map && switch_nat_get_type()) {
		switch_nat_del_mapping(prefs.port, SWITCH_NAT_TCP);
	}

	if (pool) {
		switch_core_destroy_memory_pool(&pool);
	}

	if (listener_pool) {
		switch_core_destroy_memory_pool(&listener_pool);
	}


	for (x = 0; x < prefs.acl_count; x++) {
		switch_safe_free(prefs.acl[x]);
	}

  fail:
	return SWITCH_STATUS_TERM;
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
#include <time.h>
