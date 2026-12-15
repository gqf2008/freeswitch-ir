/*
 * mod_rtmp for FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2011-2012, Barracuda Networks Inc.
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
 * The Original Code is mod_rtmp for FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is Barracuda Networks Inc.
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Mathieu Rene <mrene@avgs.ca>
 * William King <william.king@quentustech.com>
 * Seven Du <dujinfang@gmail.com>
 *
 * rtmp_tcp.c -- RTMP TCP I/O module
 *
 * Optional Linux io_uring backend (disabled by default):
 *   Environment-only toggle: set FS_RTMP_IO_URING before loading mod_rtmp to
 *   use raw io_uring syscalls (io_uring_setup / mmap / io_uring_enter) for
 *   the TCP listener (IORING_OP_ACCEPT) and connection I/O (IORING_OP_RECV /
 *   IORING_OP_SEND / IORING_OP_POLL_ADD / IORING_OP_ASYNC_CANCEL /
 *   IORING_OP_TIMEOUT) instead of switch_pollset. The variable is parsed with
 *   switch_true() (1/true/yes/on/...); any other value (unset, 0, false, no,
 *   off, junk) or any non-Linux/no-header build keeps the original
 *   switch_pollset path, which is also the automatic fallback whenever
 *   io_uring setup fails or is unsupported. rtmp.conf has no XML/local.conf
 *   toggle; the environment variable is read once when the TCP listener is
 *   created.
 */

#include "mod_rtmp.h"

#if defined(__linux__) && defined(__has_include)
#if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdlib.h>
#include <linux/io_uring.h>
#define RTMP_HAVE_IO_URING 1

/* Older/minimal libc syscall lists may not know the io_uring syscall
 * numbers; fill them in only for architectures where the UAPI numbers are
 * stable and leave others to compile io_uring out safely. */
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

/* Older UAPI headers lack some modern IORING_OP_* enum values. The opcode
 * numbers are stable kernel ABI; provide numeric fallbacks after the header
 * include so header-present old builds compile and existing kernels still
 * return -EINVAL/-EOPNOTSUPP at runtime for ops they do not implement. */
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

#if !defined(__NR_io_uring_setup) || !defined(__NR_io_uring_enter)
#undef RTMP_HAVE_IO_URING
#endif
#endif
#endif

/* Locally-extended version of rtmp_io_t */
struct rtmp_io_tcp;

#if defined(RTMP_HAVE_IO_URING)

#define RTMP_URING_ENTRIES 1024
#define RTMP_URING_HASH_BUCKETS 512
#define RTMP_URING_POLL_SLICE_MS 500
#define RTMP_URING_WRITE_SLICE_MS 1000
#define RTMP_URING_WRITE_TIMEOUT_MS 10000
#define RTMP_URING_CONN_IDLE_TIMEOUT_MS 5000
#define RTMP_URING_SHUTDOWN_TIMEOUT_MS 5000
#define RTMP_URING_RETIRE_TIMEOUT_MS 5000
#define RTMP_URING_QUIESCE_TIMEOUT_MS 2000
#define RTMP_URING_RAW_POLL_SLICE_MS 100
#define RTMP_URING_SOFT_POLL_SLICE_MS 100
#define RTMP_URING_IO_CHUNK (1024u * 1024u)
#define RTMP_URING_CANCEL_TAG (1ULL << 63)
#define RTMP_URING_GEN_MASK 0x7FFFFFFFu

typedef struct rtmp_io_tcp rtmp_io_tcp_t;
typedef struct rtmp_tcp_conn rtmp_tcp_conn_t;
typedef struct rtmp_uring_req rtmp_uring_req_t;
typedef struct rtmp_uring rtmp_uring_t;
typedef struct rtmp_uring_op rtmp_uring_op_t;

/* Explicit 16-byte kernel ABI layout; do not use struct timespec here. */
struct rtmp_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};
typedef char rtmp_uring_timespec_size_check[(sizeof(struct rtmp_uring_timespec) == 16) ? 1 : -1];

struct rtmp_uring_req {
	uint64_t id;
	int done;
	int32_t res;
	uint32_t cqe_flags;
	int is_conn;
	int registered;
	int cancel_sent;
	int cancel_done;
	int32_t cancel_res;
	int cancel_unsupported;
	rtmp_tcp_conn_t *conn;
	uint64_t generation;
	rtmp_uring_req_t *hnext;
	rtmp_uring_req_t *conn_prev;
	rtmp_uring_req_t *conn_next;
};

struct rtmp_tcp_conn {
	uint64_t generation;
	int fd;
	int closing;
	int closed;
	int refs;
	int active_ops;
	int poll_armed;
	rtmp_session_t *rsession;
	rtmp_uring_req_t poll_req;
	rtmp_uring_req_t *ops_head;
	rtmp_tcp_conn_t *list_prev;
	rtmp_tcp_conn_t *list_next;
	rtmp_tcp_conn_t *free_next;
	int in_free_list;
	int leaked;
	rtmp_io_tcp_t *io;
};

struct rtmp_uring {
	int fd;
	unsigned entries;
	unsigned cq_entries;
	char *sq_ring;
	char *cq_ring;
	size_t sq_ring_sz;
	size_t cq_ring_sz;
	int single_mmap;
	struct io_uring_sqe *sqes;
	size_t sqes_sz;
	unsigned *sq_head;
	unsigned *sq_tail;
	unsigned *sq_array;
	unsigned sq_mask;
	unsigned *cq_head;
	unsigned *cq_tail;
	struct io_uring_cqe *cqes;
	unsigned cq_mask;
	switch_mutex_t *mutex;
	switch_thread_cond_t *cond;
	int poller_active;
	uint64_t next_id;
	uint32_t pending_count;
	uint32_t cancel_pending_count;
	rtmp_uring_req_t *pending[RTMP_URING_HASH_BUCKETS];
	int fatal;
	int fatal_notified;
	int shutting_down;
	int abandoned;
	int timeout_broken;
	int cancel_broken;
	int accept_broken;
	int poll_broken;
	int recv_broken;
	int send_broken;
	uint64_t completed_seq;
};

struct rtmp_uring_op {
	rtmp_uring_req_t req;
	rtmp_uring_req_t treq;
	int has_timeout;
	int timeout_requested;
	int timeout_ms;
	int timed_out;
	int abandoned;
	int main_finalized;
	int is_data;
	int poll_events;
	int fd;
	int bounce_is_read;
	uint32_t bounce_len;
	void *bounce;
	void *user_buf;
	uint32_t user_len;
	struct rtmp_uring_timespec ts;
	struct sockaddr_storage peer_addr;
	socklen_t peer_len;
};

#endif /* RTMP_HAVE_IO_URING */

struct rtmp_io_tcp {
	rtmp_io_t base;

	switch_pollset_t *pollset;
	switch_pollfd_t *listen_pollfd;
	switch_socket_t *listen_socket;
	const char *ip;
	switch_port_t port;
	switch_thread_t *thread;
	switch_mutex_t *mutex;
#ifdef RTMP_HAVE_IO_URING
	rtmp_uring_t *uring;
	rtmp_tcp_conn_t *conn_list;
	rtmp_tcp_conn_t *conn_free;
	uint64_t next_generation;
	int use_uring;
#endif
};

#ifndef RTMP_HAVE_IO_URING
typedef struct rtmp_io_tcp rtmp_io_tcp_t;
#endif

struct rtmp_tcp_io_private {
	switch_pollfd_t *pollfd;
	switch_socket_t *socket;
#ifdef RTMP_HAVE_IO_URING
	rtmp_tcp_conn_t *conn;
#endif
};

typedef struct rtmp_tcp_io_private rtmp_tcp_io_private_t;

static int rtmp_tcp_io_uring_requested(void)
{
	const char *v = getenv("FS_RTMP_IO_URING");

	if (zstr(v)) {
		return 0;
	}
	return (!strcasecmp(v, "1") || !strcasecmp(v, "true") ||
			!strcasecmp(v, "yes") || !strcasecmp(v, "on")) ? 1 : 0;
}

#if defined(RTMP_HAVE_IO_URING)

static int rtmp_uring_flag_get(const int *flag)
{
	return __atomic_load_n(flag, __ATOMIC_ACQUIRE);
}

static void rtmp_uring_flag_set(int *flag)
{
	__atomic_store_n(flag, 1, __ATOMIC_RELEASE);
}

static unsigned rtmp_uring_bucket(uint64_t id)
{
	return (unsigned)(id & (RTMP_URING_HASH_BUCKETS - 1));
}

static rtmp_uring_req_t *rtmp_uring_pending_find_locked(rtmp_uring_t *ring, uint64_t id)
{
	rtmp_uring_req_t *req;

	for (req = ring->pending[rtmp_uring_bucket(id)]; req; req = req->hnext) {
		if (req->id == id) {
			return req;
		}
	}

	return NULL;
}

static void rtmp_uring_unregister_locked(rtmp_uring_t *ring, rtmp_uring_req_t *req)
{
	rtmp_uring_req_t **pp;
	unsigned idx;

	if (!req || !req->registered) {
		return;
	}

	idx = rtmp_uring_bucket(req->id);
	pp = &ring->pending[idx];
	while (*pp) {
		if (*pp == req) {
			*pp = req->hnext;
			req->hnext = NULL;
			if (ring->pending_count > 0) {
				ring->pending_count--;
			}
			break;
		}
		pp = &(*pp)->hnext;
	}

	if (req->is_conn && req->conn) {
		rtmp_tcp_conn_t *conn = req->conn;

		if (req->conn_prev) {
			req->conn_prev->conn_next = req->conn_next;
		} else if (conn->ops_head == req) {
			conn->ops_head = req->conn_next;
		}
		if (req->conn_next) {
			req->conn_next->conn_prev = req->conn_prev;
		}
		if (conn->active_ops > 0) {
			conn->active_ops--;
		}
	}

	req->conn_prev = NULL;
	req->conn_next = NULL;
	req->is_conn = 0;
	req->registered = 0;
}

static int rtmp_uring_cancel_unsupported(int32_t res)
{
	if (res == -EINVAL || res == -EOPNOTSUPP || res == -ENOSYS || res == -EPERM || res == -EACCES) {
		return 1;
	}
#if defined(ENOTSUP) && (ENOTSUP != EOPNOTSUPP)
	if (res == -ENOTSUP) {
		return 1;
	}
#endif
	return 0;
}

static int rtmp_uring_op_unsupported(int32_t res)
{
	return rtmp_uring_cancel_unsupported(res);
}

static rtmp_uring_op_t *rtmp_uring_op_alloc(void)
{
	rtmp_uring_op_t *op = (rtmp_uring_op_t *)calloc(1, sizeof(*op));

	if (op) {
		op->peer_len = sizeof(op->peer_addr);
	}
	return op;
}

static void rtmp_uring_op_free(rtmp_uring_op_t *op)
{
	if (!op) {
		return;
	}
	if (op->abandoned) {
		/* Kernel may still reference this op and its bounce buffer. */
		return;
	}
	if (op->bounce) {
		free(op->bounce);
		op->bounce = NULL;
	}
	free(op);
}

static void rtmp_uring_abandon_locked(rtmp_uring_t *ring, const char *why)
{
	if (!ring) {
		return;
	}
	if (!rtmp_uring_flag_get(&ring->abandoned)) {
		rtmp_uring_flag_set(&ring->abandoned);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "RTMP io_uring: abandoning ring with %u pending op(s) (%s); "
						  "ring mappings, fd and in-flight buffers are intentionally leaked\n",
						  ring->pending_count, why ? why : "unknown");
	}
	rtmp_uring_flag_set(&ring->fatal);
	switch_thread_cond_broadcast(ring->cond);
}

static void rtmp_uring_complete_locked(rtmp_uring_t *ring, rtmp_uring_req_t *req, int32_t res, uint32_t flags)
{
	uint32_t id_gen;
	uint32_t req_gen;

	if (!req || !req->registered) {
		return;
	}

	id_gen = (uint32_t)((req->id >> 32) & RTMP_URING_GEN_MASK);
	req_gen = (uint32_t)(req->generation & RTMP_URING_GEN_MASK);
	if (req->is_conn && id_gen != req_gen) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: user_data generation mismatch (id=%llu, gen=%u/%u)\n",
						  (unsigned long long)req->id, id_gen, req_gen);
		res = -EIO;
	} else if (req->is_conn && req->conn && req->conn->generation != req->generation) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: stale connection completion (id=%llu)\n", (unsigned long long)req->id);
		res = -EIO;
	}

	rtmp_uring_unregister_locked(ring, req);
	req->res = res;
	req->cqe_flags = flags;
	req->done = 1;
}

static void rtmp_uring_drain_locked(rtmp_uring_t *ring)
{
	unsigned head;
	unsigned tail;
	uint32_t completed = 0;
	unsigned budget;
	unsigned processed = 0;

	if (!ring || ring->fd < 0 || !ring->cqes) {
		return;
	}

	head = __atomic_load_n(ring->cq_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(ring->cq_tail, __ATOMIC_ACQUIRE);
	budget = ring->cq_entries ? ring->cq_entries * 2u : 4096u;
	if (budget < 256u) {
		budget = 256u;
	}

	while (head != tail && processed < budget) {
		struct io_uring_cqe *cqe = &ring->cqes[head & ring->cq_mask];
		uint64_t user_data = cqe->user_data;
		int32_t res = cqe->res;
		uint32_t flags = cqe->flags;

		head++;
		processed++;

		if (user_data == 0) {
			/* user_data 0 is never submitted by this backend. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1,
							  "RTMP io_uring: ignoring completion with reserved user_data 0 (res=%d)\n", res);
			continue;
		}

		if (user_data & RTMP_URING_CANCEL_TAG) {
			uint64_t target_id = user_data & ~RTMP_URING_CANCEL_TAG;
			rtmp_uring_req_t *req = rtmp_uring_pending_find_locked(ring, target_id);

			if (ring->cancel_pending_count > 0) {
				ring->cancel_pending_count--;
			}
			if (req) {
				req->cancel_done = 1;
				req->cancel_res = res;
				if (rtmp_uring_cancel_unsupported(res)) {
					req->cancel_unsupported = 1;
					if (!rtmp_uring_flag_get(&ring->cancel_broken)) {
						rtmp_uring_flag_set(&ring->cancel_broken);
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
										  "RTMP io_uring: IORING_OP_ASYNC_CANCEL unsupported/failed (%d), "
										  "falling back to natural completion\n", res);
					}
				} else if (res != 0 && res != -ENOENT && res != -EALREADY) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1,
									  "RTMP io_uring: cancel completion for id=%llu returned %d\n",
									  (unsigned long long)target_id, res);
				}
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1,
								  "RTMP io_uring: ignoring cancel completion for unknown id=%llu (res=%d)\n",
								  (unsigned long long)target_id, res);
			}
			completed++;
			ring->completed_seq++;
			continue;
		}

		{
			rtmp_uring_req_t *req = rtmp_uring_pending_find_locked(ring, user_data);

			if (req) {
				rtmp_uring_complete_locked(ring, req, res, flags);
				completed++;
				ring->completed_seq++;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1,
								  "RTMP io_uring: ignoring completion for unknown user_data %llu\n",
								  (unsigned long long)user_data);
			}
		}
	}

	__atomic_store_n(ring->cq_head, head, __ATOMIC_RELEASE);

	if (head != tail) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG1,
						  "RTMP io_uring: drain bounded at %u CQEs, leaving more for next pass\n", processed);
	}

	if (completed) {
		switch_thread_cond_broadcast(ring->cond);
	}
}

static void rtmp_uring_abort_all_locked(rtmp_uring_t *ring)
{
	if (!ring) {
		return;
	}

	/*
	 * A fatal ring error does not complete in-flight requests: the kernel may
	 * still own the SQEs and their buffers until a real CQE (or a successful
	 * cancel) arrives. Never synthesize completions here, or callers would
	 * return and free stack/heap/session buffers that are still live.
	 */
	if (ring->pending_count) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: %u request(s) and %u cancel request(s) still in flight after fatal error; "
						  "waiting for cancel/CQEs instead of aborting them\n",
						  ring->pending_count, ring->cancel_pending_count);
	}
	switch_thread_cond_broadcast(ring->cond);
}

static void rtmp_uring_set_fatal_locked(rtmp_uring_t *ring)
{
	if (!rtmp_uring_flag_get(&ring->fatal)) {
		rtmp_uring_flag_set(&ring->fatal);
	}

	if (!rtmp_uring_flag_get(&ring->fatal_notified)) {
		rtmp_uring_flag_set(&ring->fatal_notified);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "RTMP io_uring: fatal ring error, cancelling pending operations\n");
		rtmp_uring_abort_all_locked(ring);
	}
}

/* Submit all published SQEs. ring->mutex must be held. */
static int rtmp_uring_flush_locked(rtmp_uring_t *ring)
{
	unsigned sanity = 0;

	if (rtmp_uring_flag_get(&ring->fatal) || ring->fd < 0) {
		return -1;
	}

	for (;;) {
		unsigned tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
		unsigned head = __atomic_load_n(ring->sq_head, __ATOMIC_ACQUIRE);
		unsigned to_submit;
		int rc;

		if (head == tail) {
			return 0;
		}
		if (++sanity > 100000) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP io_uring: submit stalled\n");
			rtmp_uring_set_fatal_locked(ring);
			return -1;
		}

		to_submit = tail - head;
		do {
			rc = (int)syscall(__NR_io_uring_enter, ring->fd, to_submit, 0, 0, NULL, 0);
		} while (rc < 0 && errno == EINTR);

		if (rc < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				continue;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP io_uring: io_uring_enter submit failed: %s\n",
							  strerror(errno));
			rtmp_uring_set_fatal_locked(ring);
			return -1;
		}
	}
}

static int rtmp_uring_ensure_sq_locked(rtmp_uring_t *ring, unsigned need)
{
	unsigned tail;
	unsigned head;

	if (rtmp_uring_flag_get(&ring->fatal)) {
		return -1;
	}

	tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
	head = __atomic_load_n(ring->sq_head, __ATOMIC_ACQUIRE);

	if ((tail - head) + need > ring->entries) {
		if (rtmp_uring_flush_locked(ring) < 0) {
			return -1;
		}
		tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
		head = __atomic_load_n(ring->sq_head, __ATOMIC_ACQUIRE);
		if ((tail - head) + need > ring->entries) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP io_uring: submission queue full\n");
			return -1;
		}
	}

	return 0;
}

static struct io_uring_sqe *rtmp_uring_sqe_at(rtmp_uring_t *ring, unsigned tail)
{
	unsigned idx = tail & ring->sq_mask;
	struct io_uring_sqe *sqe = &ring->sqes[idx];

	memset(sqe, 0, sizeof(*sqe));
	ring->sq_array[idx] = idx;
	return sqe;
}

/* The flags union member is aliased by rw_flags across kernel header versions. */
static void rtmp_uring_sqe_flags32(struct io_uring_sqe *sqe, uint32_t flags)
{
	sqe->rw_flags = (int32_t)flags;
}

static int rtmp_uring_submit_cancel_locked(rtmp_uring_t *ring, uint64_t target_id)
{
	unsigned tail;
	struct io_uring_sqe *sqe;

	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned) || target_id == 0 || (target_id & RTMP_URING_CANCEL_TAG)) {
		return -1;
	}

	if (rtmp_uring_ensure_sq_locked(ring, 1) < 0) {
		return -1;
	}

	tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
	sqe = rtmp_uring_sqe_at(ring, tail);
	sqe->opcode = IORING_OP_ASYNC_CANCEL;
	sqe->fd = -1;
	sqe->addr = target_id;
	sqe->len = 0;
	sqe->off = 0;
	rtmp_uring_sqe_flags32(sqe, 0);
	/* Tagged user_data lets drain track the cancel result independently. */
	sqe->user_data = target_id | RTMP_URING_CANCEL_TAG;
	ring->cancel_pending_count++;
	__atomic_store_n(ring->sq_tail, tail + 1, __ATOMIC_RELEASE);

	return rtmp_uring_flush_locked(ring);
}

/*
 * Returns 1 once a cancel request has been submitted (or was already sent),
 * 0 when submission should be retried later, and -1 when cancellation is not
 * available (unsupported, fatal ring, or abandoned). Never pretends a request
 * was cancelled.
 */
static int rtmp_uring_cancel_req_locked(rtmp_uring_t *ring, rtmp_uring_req_t *req)
{
	if (!req || !req->registered) {
		return 0;
	}

	if (req->cancel_sent) {
		return req->cancel_unsupported ? -1 : 1;
	}
	if (req->cancel_unsupported) {
		return -1;
	}
	if (rtmp_uring_flag_get(&ring->abandoned)) {
		req->cancel_unsupported = 1;
		return -1;
	}
	if (rtmp_uring_flag_get(&ring->fatal)) {
		req->cancel_unsupported = 1;
		return -1;
	}
	if (rtmp_uring_flag_get(&ring->cancel_broken)) {
		req->cancel_unsupported = 1;
		return -1;
	}

	if (rtmp_uring_submit_cancel_locked(ring, req->id) == 0) {
		req->cancel_sent = 1;
		return 1;
	}

	if (rtmp_uring_flag_get(&ring->fatal)) {
		req->cancel_unsupported = 1;
		return -1;
	}

	return 0;
}

static void rtmp_uring_init_req_locked(rtmp_uring_t *ring, rtmp_uring_req_t *req, rtmp_tcp_conn_t *conn)
{
	uint64_t seq;
	uint32_t gen = 0;
	unsigned idx;

	memset(req, 0, sizeof(*req));

	seq = ++ring->next_id;
	if (seq == 0 || (seq & 0xFFFFFFFFu) == 0) {
		ring->next_id = seq = 1;
	}

	if (conn) {
		gen = (uint32_t)(conn->generation & RTMP_URING_GEN_MASK);
	}

	req->id = ((uint64_t)gen << 32) | (seq & 0xFFFFFFFFu);
	if (req->id == 0 || (req->id & RTMP_URING_CANCEL_TAG)) {
		req->id = 1;
	}
	req->generation = conn ? conn->generation : 0;
	req->conn = conn;
	req->is_conn = conn ? 1 : 0;
	req->registered = 1;
	req->done = 0;
	req->res = -EINPROGRESS;

	idx = rtmp_uring_bucket(req->id);
	req->hnext = ring->pending[idx];
	ring->pending[idx] = req;
	ring->pending_count++;

	if (conn) {
		req->conn_prev = NULL;
		req->conn_next = conn->ops_head;
		if (conn->ops_head) {
			conn->ops_head->conn_prev = req;
		}
		conn->ops_head = req;
		conn->active_ops++;
	}
}

static int rtmp_uring_submit_op(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn, rtmp_uring_op_t *op,
								uint8_t opcode, int fd, void *addr, uint32_t len, uint32_t flags, int timeout_ms)
{
	rtmp_uring_t *ring = io_tcp->uring;
	unsigned tail;
	unsigned need;
	struct io_uring_sqe *sqe;
	int do_timeout;
	void *io_addr = addr;

	if (!ring || !op) {
		return -1;
	}

	memset(op, 0, sizeof(*op));
	op->peer_len = sizeof(op->peer_addr);

	switch (opcode) {
	case IORING_OP_ACCEPT:
	case IORING_OP_POLL_ADD:
	case IORING_OP_RECV:
	case IORING_OP_SEND:
		break;
	default:
		return -1;
	}

	if (opcode == IORING_OP_RECV || opcode == IORING_OP_SEND) {
		if (len == 0 || len > RTMP_URING_IO_CHUNK) {
			return -1;
		}
		op->bounce = malloc(len);
		if (!op->bounce) {
			return -1;
		}
		op->bounce_len = len;
		op->user_buf = addr;
		op->user_len = len;
		op->is_data = 1;
		if (opcode == IORING_OP_SEND) {
			if (addr) {
				memcpy(op->bounce, addr, len);
			}
			io_addr = op->bounce;
		} else {
			op->bounce_is_read = 1;
			io_addr = op->bounce;
		}
	}

	op->timeout_requested = timeout_ms > 0;
	op->timeout_ms = timeout_ms > 0 ? timeout_ms : 0;
	switch (opcode) {
	case IORING_OP_ACCEPT:
	case IORING_OP_RECV:
		op->poll_events = POLLIN;
		break;
	case IORING_OP_SEND:
		op->poll_events = POLLOUT;
		break;
	case IORING_OP_POLL_ADD:
		op->poll_events = (int)flags;
		break;
	default:
		break;
	}
	if (timeout_ms > 0) {
		op->ts.tv_sec = (int64_t)(timeout_ms / 1000);
		op->ts.tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000LL;
	}

	switch_mutex_lock(ring->mutex);

	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned) || rtmp_uring_flag_get(&ring->shutting_down)) {
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	if (conn) {
		if (conn->closing || conn->closed || conn->leaked || conn->fd < 0) {
			switch_mutex_unlock(ring->mutex);
			return -1;
		}
		/* Use the fd captured under the lock; close() waits for active_ops. */
		fd = conn->fd;
	}

	do_timeout = (timeout_ms > 0 && !rtmp_uring_flag_get(&ring->timeout_broken) &&
				  !rtmp_uring_flag_get(&ring->cancel_broken));
	op->has_timeout = do_timeout;
	op->fd = fd;

	need = do_timeout ? 2 : 1;
	if (rtmp_uring_ensure_sq_locked(ring, need) < 0) {
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);

	rtmp_uring_init_req_locked(ring, &op->req, conn);
	sqe = rtmp_uring_sqe_at(ring, tail++);
	sqe->opcode = opcode;
	sqe->fd = fd;
	sqe->user_data = op->req.id;
	switch (opcode) {
	case IORING_OP_ACCEPT:
		sqe->addr = (uint64_t)(uintptr_t)&op->peer_addr;
		sqe->off = (uint64_t)(uintptr_t)&op->peer_len;
		rtmp_uring_sqe_flags32(sqe, flags);
		break;
	case IORING_OP_POLL_ADD:
		rtmp_uring_sqe_flags32(sqe, flags);
		break;
	case IORING_OP_RECV:
	case IORING_OP_SEND:
		sqe->addr = (uint64_t)(uintptr_t)io_addr;
		sqe->len = len;
		rtmp_uring_sqe_flags32(sqe, flags);
		break;
	default:
		break;
	}

	if (do_timeout) {
		rtmp_uring_init_req_locked(ring, &op->treq, NULL);
		sqe = rtmp_uring_sqe_at(ring, tail++);
		sqe->opcode = IORING_OP_TIMEOUT;
		sqe->fd = -1;
		sqe->addr = (uint64_t)(uintptr_t)&op->ts;
		sqe->len = 1;
		sqe->off = 0;
		rtmp_uring_sqe_flags32(sqe, 0);
		sqe->user_data = op->treq.id;
	}

	__atomic_store_n(ring->sq_tail, tail, __ATOMIC_RELEASE);

	if (rtmp_uring_flush_locked(ring) < 0) {
		/*
		 * SQEs were published before submit failed; kernel may still own
		 * them. The caller must not free op (or its bounce buffer).
		 */
		op->abandoned = 1;
		rtmp_uring_abandon_locked(ring, "submit flush failed");
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	switch_mutex_unlock(ring->mutex);
	return 0;
}

/*
 * Bounded pump used by shutdown/close/retire/wait-on-fatal paths. Never blocks
 * indefinitely in IORING_ENTER_GETEVENTS: waits briefly for another waiter or
 * on the condition variable, then drains whatever CQEs are available.
 */
static void rtmp_uring_drain_if_idle_locked(rtmp_uring_t *ring);

static void rtmp_uring_pump_bounded_locked(rtmp_uring_t *ring, int wait_ms)
{
	if (!ring || rtmp_uring_flag_get(&ring->abandoned)) {
		if (ring) {
			switch_thread_cond_broadcast(ring->cond);
		}
		return;
	}

	if (wait_ms < 1) {
		wait_ms = 1;
	}

	if (ring->poller_active) {
		switch_thread_cond_timedwait(ring->cond, ring->mutex, (switch_interval_time_t)wait_ms * 1000);
		return;
	}

	switch_thread_cond_timedwait(ring->cond, ring->mutex, (switch_interval_time_t)wait_ms * 1000);
	rtmp_uring_drain_if_idle_locked(ring);
	switch_thread_cond_broadcast(ring->cond);
}

/*
 * Called with ring->mutex held. Waits once for ring progress and drains all
 * available CQEs. Only the single "poller" thread sleeps in
 * IORING_ENTER_GETEVENTS, so other waiters cannot drain completions out from
 * under it (which could otherwise leave the poller sleeping forever).
 */
static void rtmp_uring_pump_locked(rtmp_uring_t *ring)
{
	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->shutting_down) || rtmp_uring_flag_get(&ring->abandoned) || ring->fd < 0) {
		rtmp_uring_pump_bounded_locked(ring, 1);
		return;
	}

	if (!ring->poller_active) {
		int rc;
		int err = 0;

		ring->poller_active = 1;
		switch_mutex_unlock(ring->mutex);

		do {
			rc = (int)syscall(__NR_io_uring_enter, ring->fd, 0, 1, IORING_ENTER_GETEVENTS, NULL, 0);
		} while (rc < 0 && errno == EINTR);

		if (rc < 0) {
			err = errno;
		}

		switch_mutex_lock(ring->mutex);
		ring->poller_active = 0;

		if (rc < 0 && err != EAGAIN && err != EWOULDBLOCK) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP io_uring: io_uring_enter wait failed: %s\n",
							  strerror(err));
			rtmp_uring_set_fatal_locked(ring);
		}

		rtmp_uring_drain_locked(ring);
		switch_thread_cond_broadcast(ring->cond);
	} else {
		switch_thread_cond_timedwait(ring->cond, ring->mutex, 100 * 1000);
	}
}

static void rtmp_uring_drain_if_idle_locked(rtmp_uring_t *ring)
{
	/* Never reap while another thread is inside IORING_ENTER_GETEVENTS. */
	if (!ring->poller_active) {
		rtmp_uring_drain_locked(ring);
	}
}

/*
 * Wait one bounded slice for progress on op. ring->mutex must be held on entry
 * and is held on return. Polls the socket fd in a finite slice (never blocks in
 * IORING_ENTER_GETEVENTS); the temporary active_ops reference keeps close()
 * from tearing the fd down while it is being polled.
 */
static int rtmp_uring_wait_progress_locked(rtmp_uring_t *ring, rtmp_uring_op_t *op, int wait_ms)
{
	rtmp_tcp_conn_t *guard_conn = NULL;
	struct pollfd pfd;
	int fd = op->fd;
	uint64_t seq;
	int rc;

	if (wait_ms < 1) {
		wait_ms = 1;
	}

	if (ring->poller_active || fd < 0) {
		if (fd < 0 && wait_ms > 10) {
			wait_ms = 10;
		}
		rtmp_uring_pump_bounded_locked(ring, wait_ms);
		return 0;
	}

	if (op->req.conn && op->req.registered) {
		guard_conn = op->req.conn;
		guard_conn->active_ops++;
	}
	seq = ring->completed_seq;
	pfd.fd = fd;
	pfd.events = (short)(op->poll_events ? op->poll_events : (POLLIN | POLLOUT));
	pfd.revents = 0;

	switch_mutex_unlock(ring->mutex);
	do {
		rc = poll(&pfd, 1, wait_ms);
	} while (rc < 0 && errno == EINTR);
	switch_mutex_lock(ring->mutex);

	if (guard_conn) {
		if (guard_conn->active_ops > 0) {
			guard_conn->active_ops--;
		}
		switch_thread_cond_broadcast(ring->cond);
	}

	rtmp_uring_drain_if_idle_locked(ring);
	if (rc > 0 && ring->completed_seq == seq) {
		/* Readiness seen; give the kernel a brief chance to publish the CQE. */
		rtmp_uring_pump_bounded_locked(ring, 1);
	}

	return rc;
}

static int rtmp_uring_timeout_unsupported(int32_t res)
{
	return rtmp_uring_cancel_unsupported(res);
}

static void rtmp_uring_op_finalize_main_locked(rtmp_uring_op_t *op)
{
	if (!op || op->main_finalized || !op->req.done) {
		return;
	}
	op->main_finalized = 1;

	if (op->bounce) {
		if (op->bounce_is_read && op->req.res > 0 && op->user_buf) {
			uint32_t n = (uint32_t)op->req.res;

			if (n > op->bounce_len) {
				n = op->bounce_len;
			}
			if (n > op->user_len) {
				n = op->user_len;
			}
			memcpy(op->user_buf, op->bounce, n);
		}
		free(op->bounce);
		op->bounce = NULL;
	}
}

static int rtmp_uring_wait_op(rtmp_io_tcp_t *io_tcp, rtmp_uring_op_t *op, int *timed_out)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_uring_req_t *req = &op->req;
	rtmp_uring_req_t *treq = &op->treq;
	switch_time_t fatal_deadline = 0;
	int soft_timeout = op->timeout_requested && !op->has_timeout;
	switch_time_t soft_deadline = 0;
	int soft_deadline_armed = 0;
	int soft_expired = 0;
	int cancel_wait_armed = 0;
	switch_time_t cancel_wait_deadline = 0;
	int forced_shutdown = 0;

	if (timed_out) {
		*timed_out = 0;
	}
	op->timed_out = 0;

	for (;;) {
		int main_done;
		int to_done;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);

		main_done = req->done;
		to_done = op->has_timeout ? treq->done : 1;

		/* Main operation won the race: cancel the timer before freeing it. */
		if (op->has_timeout && main_done && !to_done) {
			if (!treq->cancel_sent && !treq->cancel_unsupported) {
				rtmp_uring_cancel_req_locked(ring, treq);
			}
		}

		/* Timer completed (regardless of which operation won the race). */
		if (op->has_timeout && treq->done) {
			if (rtmp_uring_timeout_unsupported(treq->res)) {
				if (!rtmp_uring_flag_get(&ring->timeout_broken)) {
					rtmp_uring_flag_set(&ring->timeout_broken);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "RTMP io_uring: IORING_OP_TIMEOUT unsupported (%d), using bounded user-space slices\n",
									  treq->res);
				}
				op->has_timeout = 0;
				to_done = 1;
				if (!main_done) {
					int slice_ms = op->timeout_ms > 0 ? op->timeout_ms : 1;

					soft_timeout = 1;
					if (!soft_deadline_armed) {
						soft_deadline = switch_micro_time_now() + (switch_time_t)slice_ms * 1000;
						soft_deadline_armed = 1;
					}
				}
			} else if (!main_done) {
				if (treq->res == -ECANCELED) {
					/* Timer was cancelled externally; do not report a timeout. */
					if (!req->cancel_sent && !req->cancel_unsupported) {
						rtmp_uring_cancel_req_locked(ring, req);
					}
				} else {
					op->timed_out = 1;
					if (!req->cancel_sent && !req->cancel_unsupported) {
						rtmp_uring_cancel_req_locked(ring, req);
					}
				}
			}
		}

		main_done = req->done;
		to_done = op->has_timeout ? treq->done : 1;

		if (main_done && to_done) {
			int32_t res = req->res;

			rtmp_uring_op_finalize_main_locked(op);
			if (op->timed_out && res == -ECANCELED) {
				if (timed_out) {
					*timed_out = 1;
				}
			} else {
				op->timed_out = 0;
			}

			switch_mutex_unlock(ring->mutex);
			return res;
		}

		if (rtmp_uring_flag_get(&ring->abandoned)) {
			/* Ring already leaked; op/buffers must be leaked too. */
			op->abandoned = 1;
			switch_mutex_unlock(ring->mutex);
			return -EIO;
		}

		if (rtmp_uring_flag_get(&ring->fatal)) {
			switch_time_t now = switch_micro_time_now();

			if (!fatal_deadline) {
				fatal_deadline = now + (switch_time_t)RTMP_URING_QUIESCE_TIMEOUT_MS * 1000;
			}
			if (!req->cancel_sent && !req->cancel_unsupported) {
				rtmp_uring_cancel_req_locked(ring, req);
			}
			if (op->has_timeout && !treq->done && !treq->cancel_sent && !treq->cancel_unsupported) {
				rtmp_uring_cancel_req_locked(ring, treq);
			}
			if (now >= fatal_deadline &&
				(!req->done || (op->has_timeout && !treq->done))) {
				rtmp_uring_abandon_locked(ring, "fatal wait timeout");
				op->abandoned = 1;
				switch_mutex_unlock(ring->mutex);
				return -EIO;
			}
		}

		/*
		 * User-space timeout slice: used when IORING_OP_TIMEOUT was not armed
		 * because it is unsupported/broken, or returned unsupported while the
		 * main request is still pending. Poll the fd in bounded slices and
		 * cancel the main request when the slice elapses; never block in
		 * IORING_ENTER_GETEVENTS on an idle socket.
		 */
		if (soft_timeout) {
			switch_time_t now = switch_micro_time_now();
			switch_time_t left;
			int left_ms;
			int wait_ms;

			if (!soft_deadline_armed) {
				int slice_ms = op->timeout_ms > 0 ? op->timeout_ms : 1;

				soft_deadline = now + (switch_time_t)slice_ms * 1000;
				soft_deadline_armed = 1;
			}

			if (!soft_expired && now >= soft_deadline) {
				soft_expired = 1;
				op->timed_out = 1;
				if (!req->cancel_sent && !req->cancel_unsupported) {
					rtmp_uring_cancel_req_locked(ring, req);
				}
			}

			if (soft_expired) {
				if (!req->cancel_sent && !req->cancel_unsupported) {
					rtmp_uring_cancel_req_locked(ring, req);
				}
				if (!cancel_wait_armed) {
					cancel_wait_deadline = now + (switch_time_t)RTMP_URING_QUIESCE_TIMEOUT_MS * 1000;
					cancel_wait_armed = 1;
				}
				if (now >= cancel_wait_deadline) {
					if (!forced_shutdown) {
						forced_shutdown = 1;
						if (op->fd >= 0) {
							shutdown(op->fd, SHUT_RDWR);
						}
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
										  "RTMP io_uring: timeout fallback could not cancel op id=%llu; forcing socket wakeup\n",
										  (unsigned long long)req->id);
						cancel_wait_deadline = now + (switch_time_t)RTMP_URING_QUIESCE_TIMEOUT_MS * 1000;
					} else {
						rtmp_uring_abandon_locked(ring, "timeout fallback cancel timeout");
						op->abandoned = 1;
						switch_mutex_unlock(ring->mutex);
						return -EIO;
					}
				}
				left = cancel_wait_deadline - now;
			} else {
				left = soft_deadline - now;
			}

			left_ms = (int)(left / 1000);
			if (left_ms < 1) {
				left_ms = 1;
			}
			wait_ms = left_ms > RTMP_URING_SOFT_POLL_SLICE_MS ? RTMP_URING_SOFT_POLL_SLICE_MS : left_ms;
			rtmp_uring_wait_progress_locked(ring, op, wait_ms);
			switch_mutex_unlock(ring->mutex);
			continue;
		}

		rtmp_uring_pump_locked(ring);
		switch_mutex_unlock(ring->mutex);
	}
}

static int rtmp_uring_submit_timeout_op(rtmp_io_tcp_t *io_tcp, rtmp_uring_op_t *op, int timeout_ms)
{
	rtmp_uring_t *ring = io_tcp->uring;
	unsigned tail;
	struct io_uring_sqe *sqe;

	if (!ring || !op) {
		return -1;
	}

	memset(op, 0, sizeof(*op));
	op->has_timeout = 0;
	op->ts.tv_sec = (int64_t)(timeout_ms / 1000);
	op->ts.tv_nsec = (int64_t)(timeout_ms % 1000) * 1000000LL;

	switch_mutex_lock(ring->mutex);

	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned) ||
		rtmp_uring_flag_get(&ring->shutting_down) || rtmp_uring_flag_get(&ring->timeout_broken)) {
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	if (rtmp_uring_ensure_sq_locked(ring, 1) < 0) {
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
	rtmp_uring_init_req_locked(ring, &op->req, NULL);
	sqe = rtmp_uring_sqe_at(ring, tail++);
	sqe->opcode = IORING_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (uint64_t)(uintptr_t)&op->ts;
	sqe->len = 1;
	sqe->off = 0;
	rtmp_uring_sqe_flags32(sqe, 0);
	sqe->user_data = op->req.id;
	__atomic_store_n(ring->sq_tail, tail, __ATOMIC_RELEASE);

	if (rtmp_uring_flush_locked(ring) < 0) {
		op->abandoned = 1;
		rtmp_uring_abandon_locked(ring, "timeout submit flush failed");
		switch_mutex_unlock(ring->mutex);
		return -1;
	}

	switch_mutex_unlock(ring->mutex);
	return 0;
}

/* Must be called with ring->mutex held. */
static int rtmp_uring_arm_poll_locked(rtmp_uring_t *ring, rtmp_tcp_conn_t *conn)
{
	unsigned tail;
	struct io_uring_sqe *sqe;

	if (!ring || !conn || rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned) || rtmp_uring_flag_get(&ring->shutting_down) ||
		rtmp_uring_flag_get(&ring->poll_broken) || conn->closing || conn->closed || conn->leaked || conn->fd < 0 ||
		conn->poll_req.registered) {
		return -1;
	}

	if (rtmp_uring_ensure_sq_locked(ring, 1) < 0) {
		return -1;
	}

	tail = __atomic_load_n(ring->sq_tail, __ATOMIC_RELAXED);
	rtmp_uring_init_req_locked(ring, &conn->poll_req, conn);
	sqe = rtmp_uring_sqe_at(ring, tail++);
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = conn->fd;
	rtmp_uring_sqe_flags32(sqe, POLLIN);
	sqe->user_data = conn->poll_req.id;
	__atomic_store_n(ring->sq_tail, tail, __ATOMIC_RELEASE);

	conn->poll_armed = 1;
	if (rtmp_uring_flush_locked(ring) < 0) {
		/* Request may be live; keep poll_armed so it is not re-armed. */
		return -1;
	}
	return 0;
}

/* Wait until any new io_uring completion arrived, timeout expires, or shutdown. */
static void rtmp_uring_wait_cycle(rtmp_io_tcp_t *io_tcp, uint64_t *seen_seq, int timeout_ms)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_uring_op_t *op;
	switch_time_t fatal_deadline = 0;

	if (!ring || rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->shutting_down) || rtmp_uring_flag_get(&ring->abandoned)) {
		return;
	}

	if (rtmp_uring_flag_get(&ring->timeout_broken)) {
		/* IORING_OP_TIMEOUT unavailable: poll completion ring with short sleeps. */
		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);
		*seen_seq = ring->completed_seq;
		switch_mutex_unlock(ring->mutex);
		switch_yield(10000);
		return;
	}

	if (rtmp_uring_flag_get(&ring->poll_broken) && timeout_ms > 50) {
		timeout_ms = 50;
	}

	switch_mutex_lock(ring->mutex);
	rtmp_uring_drain_if_idle_locked(ring);
	if (ring->completed_seq != *seen_seq) {
		*seen_seq = ring->completed_seq;
		switch_mutex_unlock(ring->mutex);
		return;
	}
	switch_mutex_unlock(ring->mutex);

	op = rtmp_uring_op_alloc();
	if (!op) {
		return;
	}

	if (rtmp_uring_submit_timeout_op(io_tcp, op, timeout_ms) < 0) {
		rtmp_uring_op_free(op);
		return;
	}

	for (;;) {
		int done;
		int32_t res;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);
		done = op->req.done;

		if (done) {
			int timeout_unsupported = 0;

			res = op->req.res;
			*seen_seq = ring->completed_seq;
			if (rtmp_uring_timeout_unsupported(res)) {
				if (!rtmp_uring_flag_get(&ring->timeout_broken)) {
					rtmp_uring_flag_set(&ring->timeout_broken);
					timeout_unsupported = 1;
				}
			}
			switch_mutex_unlock(ring->mutex);
			if (timeout_unsupported) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "RTMP io_uring: IORING_OP_TIMEOUT unsupported (%d), falling back to polling\n", res);
			}
			rtmp_uring_op_free(op);
			return;
		}

		if (rtmp_uring_flag_get(&ring->abandoned)) {
			op->abandoned = 1;
			switch_mutex_unlock(ring->mutex);
			return;
		}

		if (rtmp_uring_flag_get(&ring->fatal)) {
			switch_time_t now = switch_micro_time_now();

			if (!fatal_deadline) {
				fatal_deadline = now + (switch_time_t)RTMP_URING_QUIESCE_TIMEOUT_MS * 1000;
			}
			if (!op->req.cancel_sent && !op->req.cancel_unsupported) {
				rtmp_uring_cancel_req_locked(ring, &op->req);
			}
			if (now >= fatal_deadline) {
				rtmp_uring_abandon_locked(ring, "wait cycle fatal timeout");
				op->abandoned = 1;
				switch_mutex_unlock(ring->mutex);
				return;
			}
		} else if (!op->req.cancel_sent && !op->req.cancel_unsupported &&
				   (rtmp_uring_flag_get(&ring->shutting_down) || ring->completed_seq != *seen_seq)) {
			*seen_seq = ring->completed_seq;
			rtmp_uring_cancel_req_locked(ring, &op->req);
		}

		rtmp_uring_pump_locked(ring);
		switch_mutex_unlock(ring->mutex);
	}
}

static void rtmp_uring_conn_insert_locked(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	conn->list_prev = NULL;
	conn->list_next = io_tcp->conn_list;
	if (io_tcp->conn_list) {
		io_tcp->conn_list->list_prev = conn;
	}
	io_tcp->conn_list = conn;
}

static void rtmp_uring_conn_unlink_locked(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	if (conn->list_prev) {
		conn->list_prev->list_next = conn->list_next;
	} else if (io_tcp->conn_list == conn) {
		io_tcp->conn_list = conn->list_next;
	}
	if (conn->list_next) {
		conn->list_next->list_prev = conn->list_prev;
	}
	conn->list_prev = NULL;
	conn->list_next = NULL;
}

static void rtmp_uring_conn_free_locked(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	if (!conn || conn->in_free_list || conn->leaked) {
		return;
	}
	if (conn->active_ops > 0 || conn->refs > 0) {
		/* Never recycle a connection descriptor that still has live users. */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "RTMP io_uring: refusing to free connection with active_ops=%d refs=%d; leaking\n",
						  conn->active_ops, conn->refs);
		conn->leaked = 1;
		return;
	}

	conn->fd = -1;
	conn->closing = 1;
	conn->closed = 1;
	conn->ops_head = NULL;
	conn->free_next = io_tcp->conn_free;
	io_tcp->conn_free = conn;
	conn->in_free_list = 1;
}

static rtmp_tcp_conn_t *rtmp_uring_conn_create(rtmp_io_tcp_t *io_tcp, int fd)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn;

	switch_mutex_lock(ring->mutex);

	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned) || rtmp_uring_flag_get(&ring->shutting_down)) {
		switch_mutex_unlock(ring->mutex);
		return NULL;
	}

	if (io_tcp->conn_free) {
		conn = io_tcp->conn_free;
		io_tcp->conn_free = conn->free_next;
		memset(conn, 0, sizeof(*conn));
	} else {
		conn = switch_core_alloc(io_tcp->base.pool, sizeof(*conn));
	}

	io_tcp->next_generation++;
	if (io_tcp->next_generation == 0) {
		io_tcp->next_generation = 1;
	}

	conn->generation = io_tcp->next_generation;
	conn->fd = fd;
	conn->io = io_tcp;
	conn->in_free_list = 0;
	rtmp_uring_conn_insert_locked(io_tcp, conn);

	switch_mutex_unlock(ring->mutex);
	return conn;
}

static rtmp_tcp_conn_t *rtmp_uring_conn_get(rtmp_io_tcp_t *io_tcp, rtmp_tcp_io_private_t *pvt)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn;

	if (!ring || !pvt) {
		return NULL;
	}

	switch_mutex_lock(ring->mutex);
	conn = pvt->conn;
	if (conn && !conn->closing && !conn->closed && !conn->leaked && conn->fd >= 0 &&
		!rtmp_uring_flag_get(&ring->shutting_down) && !rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->abandoned)) {
		conn->refs++;
	} else {
		conn = NULL;
	}
	switch_mutex_unlock(ring->mutex);
	return conn;
}

static void rtmp_uring_conn_put(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	rtmp_uring_t *ring = io_tcp->uring;

	if (!ring || !conn) {
		return;
	}

	switch_mutex_lock(ring->mutex);
	if (conn->refs > 0) {
		conn->refs--;
	}
	if (conn->refs == 0 && conn->closed && conn->active_ops == 0 && !conn->in_free_list && !conn->leaked) {
		rtmp_uring_conn_free_locked(io_tcp, conn);
	}
	switch_thread_cond_broadcast(ring->cond);
	switch_mutex_unlock(ring->mutex);
}

static int rtmp_uring_conn_is_open(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	rtmp_uring_t *ring = io_tcp->uring;
	int open;

	if (!ring || !conn) {
		return 0;
	}

	switch_mutex_lock(ring->mutex);
	open = (!conn->closing && !conn->closed && !conn->leaked && conn->fd >= 0 &&
			!rtmp_uring_flag_get(&ring->shutting_down) && !rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->abandoned));
	switch_mutex_unlock(ring->mutex);
	return open;
}

/*
 * Reserve the connection fd for a synchronous fallback syscall. active_ops
 * keeps close() from tearing the fd/conn down while the fallback is using it.
 */
static int rtmp_uring_conn_raw_acquire(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn, int *fd_out)
{
	rtmp_uring_t *ring = io_tcp->uring;

	if (!ring || !conn) {
		return -1;
	}

	switch_mutex_lock(ring->mutex);
	if (conn->closing || conn->closed || conn->leaked || conn->fd < 0 ||
		rtmp_uring_flag_get(&ring->shutting_down) || rtmp_uring_flag_get(&ring->abandoned)) {
		switch_mutex_unlock(ring->mutex);
		return -1;
	}
	conn->active_ops++;
	*fd_out = conn->fd;
	switch_mutex_unlock(ring->mutex);
	return 0;
}

static void rtmp_uring_conn_raw_release(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	rtmp_uring_t *ring = io_tcp->uring;

	if (!ring || !conn) {
		return;
	}

	switch_mutex_lock(ring->mutex);
	if (conn->active_ops > 0) {
		conn->active_ops--;
	}
	switch_thread_cond_broadcast(ring->cond);
	switch_mutex_unlock(ring->mutex);
}

/*
 * Wait, bounded, for all kernel/raw operations on conn to finish. Returns 1
 * when active_ops reached zero, 0 when the caller must NOT close/free the
 * conn/fd (some operation is still live or the ring was abandoned).
 */
static int rtmp_uring_wait_conn_idle(rtmp_io_tcp_t *io_tcp, rtmp_tcp_conn_t *conn)
{
	rtmp_uring_t *ring = io_tcp->uring;
	switch_time_t start = switch_micro_time_now();
	switch_time_t deadline = start + (switch_time_t)RTMP_URING_CONN_IDLE_TIMEOUT_MS * 1000;
	switch_time_t shutdown_at = start + ((switch_time_t)RTMP_URING_CONN_IDLE_TIMEOUT_MS * 1000) / 2;
	int shutdown_sent = 0;

	if (!ring || !conn) {
		return conn ? 1 : 0;
	}

	for (;;) {
		int shutdown_fd = -1;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);

		if (conn->active_ops == 0) {
			switch_mutex_unlock(ring->mutex);
			return 1;
		}
		if (rtmp_uring_flag_get(&ring->abandoned)) {
			switch_mutex_unlock(ring->mutex);
			return 0;
		}

		if (!rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->cancel_broken)) {
			rtmp_uring_req_t *req;
			rtmp_uring_req_t *next;

			for (req = conn->ops_head; req; req = next) {
				next = req->conn_next;
				if (req->registered && !req->cancel_sent && !req->cancel_unsupported) {
					rtmp_uring_cancel_req_locked(ring, req);
				}
			}
		}

		if (!shutdown_sent && conn->fd >= 0 &&
			(rtmp_uring_flag_get(&ring->cancel_broken) || rtmp_uring_flag_get(&ring->fatal) || switch_micro_time_now() >= shutdown_at)) {
			shutdown_fd = conn->fd;
			shutdown_sent = 1;
		}

		if (switch_micro_time_now() >= deadline) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "RTMP io_uring: timed out waiting for %d op(s) to cancel; leaving fd/conn leaked\n",
							  conn->active_ops);
			switch_mutex_unlock(ring->mutex);
			return 0;
		}

		if (shutdown_fd >= 0) {
			/* Wakes recv/send/poll without closing the fd while ops are live. */
			shutdown(shutdown_fd, SHUT_RDWR);
		}

		rtmp_uring_pump_bounded_locked(ring, 1);
		switch_mutex_unlock(ring->mutex);
	}
}

static int rtmp_uring_raw_poll_zero(int fd, short events)
{
	struct pollfd pfd;
	int rc;

	pfd.fd = fd;
	pfd.events = events;
	pfd.revents = 0;

	do {
		rc = poll(&pfd, 1, 0);
	} while (rc < 0 && errno == EINTR);

	if (rc <= 0) {
		return 0;
	}
	return (int)pfd.revents;
}

static int rtmp_uring_raw_poll_slice(rtmp_io_tcp_t *io_tcp, rtmp_session_t *rsession,
									 rtmp_tcp_conn_t *conn, short events, int timeout_ms)
{
	struct pollfd pfd;
	int fd = -1;
	int rc;
	int revents;

	if (rsession && (rsession->state >= RS_DESTROY || !io_tcp->base.running)) {
		return -1;
	}
	if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
		return -1;
	}
	if (rtmp_uring_conn_raw_acquire(io_tcp, conn, &fd) < 0) {
		return -1;
	}

	pfd.fd = fd;
	pfd.events = events;
	pfd.revents = 0;
	do {
		rc = poll(&pfd, 1, timeout_ms);
	} while (rc < 0 && errno == EINTR);
	revents = rc > 0 ? (int)pfd.revents : 0;

	rtmp_uring_conn_raw_release(io_tcp, conn);

	if (rc < 0) {
		return -1;
	}
	return revents;
}

#ifdef MSG_NOSIGNAL
#define RTMP_URING_SEND_FLAGS (MSG_DONTWAIT | MSG_NOSIGNAL)
#else
#define RTMP_URING_SEND_FLAGS (MSG_DONTWAIT)
#endif

static int rtmp_uring_poll_wait_raw(rtmp_io_tcp_t *io_tcp, rtmp_session_t *rsession,
									rtmp_tcp_conn_t *conn, unsigned events)
{
	int rev;

	if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
		return 0;
	}
	if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
		return 0;
	}

	rev = rtmp_uring_raw_poll_slice(io_tcp, rsession, conn, (short)events, RTMP_URING_POLL_SLICE_MS);
	if (rev < 0) {
		return 0;
	}
	if (rev == 0) {
		/* Slice elapsed: let the caller re-check state/deadlines. */
		return -1;
	}
	if (rev & (int)(events | POLLERR | POLLHUP | POLLNVAL)) {
		return 1;
	}
	return -1;
}

static int rtmp_uring_poll_wait(rtmp_io_tcp_t *io_tcp, rtmp_session_t *rsession, rtmp_tcp_conn_t *conn, unsigned events)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_uring_op_t *op;
	int result = 0;

	if (!ring) {
		return 0;
	}
	if (rtmp_uring_flag_get(&ring->poll_broken)) {
		return rtmp_uring_poll_wait_raw(io_tcp, rsession, conn, events);
	}

	op = rtmp_uring_op_alloc();
	if (!op) {
		return 0;
	}

	for (;;) {
		int timed_out = 0;
		int res;

		if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
			result = 0;
			break;
		}
		if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
			result = 0;
			break;
		}

		if (rtmp_uring_submit_op(io_tcp, conn, op, IORING_OP_POLL_ADD, -1, NULL, 0, events,
								 RTMP_URING_POLL_SLICE_MS) < 0) {
			if (op->abandoned) {
				return 0; /* intentionally leaked op */
			}
			result = 0;
			break;
		}

		res = rtmp_uring_wait_op(io_tcp, op, &timed_out);
		if (op->abandoned) {
			return 0; /* intentionally leaked op */
		}

		if (res >= 0) {
			result = (res & (int)(events | POLLERR | POLLHUP | POLLNVAL)) != 0;
			break;
		}

		if (rtmp_uring_op_unsupported(res)) {
			switch_mutex_lock(ring->mutex);
			if (!rtmp_uring_flag_get(&ring->poll_broken)) {
				rtmp_uring_flag_set(&ring->poll_broken);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "RTMP io_uring: IORING_OP_POLL_ADD unsupported (%d), falling back to poll()\n", res);
			}
			switch_mutex_unlock(ring->mutex);
			result = rtmp_uring_poll_wait_raw(io_tcp, rsession, conn, events);
			break;
		}

		if (res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK) {
			continue;
		}

		if (res == -ECANCELED) {
			if (timed_out) {
				/* Slice elapsed; let the caller re-check state/deadlines. */
				result = -1;
				break;
			}
			if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
				result = 0;
				break;
			}
			continue;
		}

		result = 0;
		break;
	}

	rtmp_uring_op_free(op);
	return result;
}

static switch_status_t rtmp_tcp_uring_read_raw(rtmp_session_t *rsession, rtmp_tcp_conn_t *conn,
											   unsigned char *buf, switch_size_t *len)
{
	rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;
	switch_size_t want = *len;
	switch_status_t status = SWITCH_STATUS_FALSE;

	for (;;) {
		ssize_t rc;
		int err;
		int fd = -1;

		if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
			break;
		}
		if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
			break;
		}
		if (rtmp_uring_conn_raw_acquire(io_tcp, conn, &fd) < 0) {
			break;
		}

		do {
			rc = recv(fd, buf, (size_t)want, MSG_DONTWAIT);
		} while (rc < 0 && errno == EINTR);
		err = errno;
		rtmp_uring_conn_raw_release(io_tcp, conn);

		if (rc > 0) {
			*len = (switch_size_t)rc;
			status = SWITCH_STATUS_SUCCESS;
			break;
		}
		if (rc == 0) {
			*len = 0;
			break;
		}
		if (err == EINTR) {
			continue;
		}
		if (err == EAGAIN || err == EWOULDBLOCK) {
			int rev = rtmp_uring_raw_poll_slice(io_tcp, rsession, conn, POLLIN, RTMP_URING_RAW_POLL_SLICE_MS);

			if (rev < 0) {
				break;
			}
			continue;
		}
		break;
	}

	return status;
}

static switch_status_t rtmp_tcp_uring_write_raw(rtmp_session_t *rsession, rtmp_tcp_conn_t *conn,
												const unsigned char *buf, switch_size_t total,
												switch_time_t start, switch_size_t *sent_out)
{
	rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;
	switch_size_t sent = 0;

	while (sent < total) {
		switch_size_t remaining = total - sent;
		uint32_t chunk = remaining > RTMP_URING_IO_CHUNK ? RTMP_URING_IO_CHUNK : (uint32_t)remaining;
		ssize_t rc;
		int err;
		int fd = -1;

		if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
			break;
		}
		if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
			break;
		}
		if (switch_micro_time_now() - start >= (switch_time_t)RTMP_URING_WRITE_TIMEOUT_MS * 1000) {
			switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_WARNING,
							  "RTMP io_uring: send backpressure timeout after %" SWITCH_SIZE_T_FMT "/%" SWITCH_SIZE_T_FMT " bytes\n",
							  sent, total);
			break;
		}
		if (rtmp_uring_conn_raw_acquire(io_tcp, conn, &fd) < 0) {
			break;
		}

		do {
			rc = send(fd, (const void *)(buf + sent), (size_t)chunk, RTMP_URING_SEND_FLAGS);
		} while (rc < 0 && errno == EINTR);
		err = errno;
		rtmp_uring_conn_raw_release(io_tcp, conn);

		if (rc > 0) {
			sent += (switch_size_t)rc;
			continue;
		}
		if (rc < 0 && err == EINTR) {
			continue;
		}
		if (rc < 0 && (err == EAGAIN || err == EWOULDBLOCK)) {
			int rev = rtmp_uring_raw_poll_slice(io_tcp, rsession, conn, POLLOUT, RTMP_URING_RAW_POLL_SLICE_MS);

			if (rev < 0) {
				break;
			}
			continue;
		}

		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_ERROR,
						  "RTMP io_uring raw send error %d (%s)\n", err, strerror(err));
		break;
	}

	*sent_out = sent;
	return sent == total ? SWITCH_STATUS_SUCCESS : SWITCH_STATUS_FALSE;
}

static switch_status_t rtmp_tcp_uring_read(rtmp_session_t *rsession, unsigned char *buf, switch_size_t *len)
{
	rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn;
	rtmp_uring_op_t *op;
	switch_size_t want;
	uint32_t io_want;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int abandoned = 0;

	if (!len || *len == 0) {
		return SWITCH_STATUS_FALSE;
	}

	want = *len;
	conn = rtmp_uring_conn_get(io_tcp, io_pvt);
	if (!conn) {
		return SWITCH_STATUS_FALSE;
	}

	if (rtmp_uring_flag_get(&ring->recv_broken)) {
		status = rtmp_tcp_uring_read_raw(rsession, conn, buf, len);
		rtmp_uring_conn_put(io_tcp, conn);
		return status;
	}

	op = rtmp_uring_op_alloc();
	if (!op) {
		rtmp_uring_conn_put(io_tcp, conn);
		return SWITCH_STATUS_FALSE;
	}

	io_want = want > RTMP_URING_IO_CHUNK ? RTMP_URING_IO_CHUNK : (uint32_t)want;

	for (;;) {
		int timed_out = 0;
		int res;

		if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
			break;
		}
		if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
			break;
		}
		if (rtmp_uring_flag_get(&ring->recv_broken)) {
			status = rtmp_tcp_uring_read_raw(rsession, conn, buf, len);
			break;
		}

		if (rtmp_uring_submit_op(io_tcp, conn, op, IORING_OP_RECV, -1, buf, io_want, 0,
								 RTMP_URING_POLL_SLICE_MS) < 0) {
			if (op->abandoned) {
				abandoned = 1;
			}
			break;
		}

		res = rtmp_uring_wait_op(io_tcp, op, &timed_out);
		if (op->abandoned) {
			abandoned = 1;
			break;
		}

		if (res > 0) {
			if ((switch_size_t)res > want) {
				res = (int)want;
			}
			*len = (switch_size_t)res;
			status = SWITCH_STATUS_SUCCESS;
			break;
		}

		if (res == 0) {
			/* Peer closed the connection. */
			*len = 0;
			break;
		}

		if (rtmp_uring_op_unsupported(res)) {
			switch_mutex_lock(ring->mutex);
			if (!rtmp_uring_flag_get(&ring->recv_broken)) {
				rtmp_uring_flag_set(&ring->recv_broken);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "RTMP io_uring: IORING_OP_RECV unsupported (%d), falling back to recv()\n", res);
			}
			switch_mutex_unlock(ring->mutex);
			status = rtmp_tcp_uring_read_raw(rsession, conn, buf, len);
			break;
		}

		if (res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK) {
			if (!rtmp_uring_poll_wait(io_tcp, rsession, conn, POLLIN)) {
				break;
			}
			continue;
		}

		if (res == -ECANCELED) {
			if (timed_out) {
				continue;
			}
			if (!rtmp_uring_conn_is_open(io_tcp, conn) || rsession->state >= RS_DESTROY || !io_tcp->base.running) {
				break;
			}
			continue;
		}

		break;
	}

	if (!abandoned) {
		rtmp_uring_op_free(op);
	}
	rtmp_uring_conn_put(io_tcp, conn);
	return status;
}

static switch_status_t rtmp_tcp_uring_write(rtmp_session_t *rsession, const unsigned char *buf, switch_size_t *len)
{
	rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn;
	rtmp_uring_op_t *op;
	switch_size_t orig_len;
	switch_size_t sent = 0;
	switch_time_t start;
	switch_status_t status = SWITCH_STATUS_FALSE;
	int abandoned = 0;

	if (!len) {
		return SWITCH_STATUS_FALSE;
	}

	orig_len = *len;
	if (orig_len == 0) {
		return SWITCH_STATUS_SUCCESS;
	}

	conn = rtmp_uring_conn_get(io_tcp, io_pvt);
	if (!conn) {
		return SWITCH_STATUS_FALSE;
	}

	start = switch_micro_time_now();

	if (rtmp_uring_flag_get(&ring->send_broken)) {
		status = rtmp_tcp_uring_write_raw(rsession, conn, buf, orig_len, start, &sent);
		rtmp_uring_conn_put(io_tcp, conn);
		*len = orig_len;
		return sent == orig_len ? SWITCH_STATUS_SUCCESS : status;
	}

	op = rtmp_uring_op_alloc();
	if (!op) {
		rtmp_uring_conn_put(io_tcp, conn);
		return SWITCH_STATUS_FALSE;
	}

	while (sent < orig_len) {
		int timed_out = 0;
		int res;
		switch_size_t remaining;
		uint32_t chunk;

		if (rsession->state >= RS_DESTROY || !io_tcp->base.running) {
			break;
		}
		if (!rtmp_uring_conn_is_open(io_tcp, conn)) {
			break;
		}
		if (switch_micro_time_now() - start >= (switch_time_t)RTMP_URING_WRITE_TIMEOUT_MS * 1000) {
			switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_WARNING,
							  "RTMP io_uring: send backpressure timeout after %" SWITCH_SIZE_T_FMT "/%" SWITCH_SIZE_T_FMT " bytes\n",
							  sent, orig_len);
			break;
		}
		if (rtmp_uring_flag_get(&ring->send_broken)) {
			switch_size_t raw_sent = 0;

			rtmp_tcp_uring_write_raw(rsession, conn, buf + sent, orig_len - sent, start, &raw_sent);
			sent += raw_sent;
			break;
		}

		remaining = orig_len - sent;
		chunk = remaining > RTMP_URING_IO_CHUNK ? RTMP_URING_IO_CHUNK : (uint32_t)remaining;

		if (rtmp_uring_submit_op(io_tcp, conn, op, IORING_OP_SEND, -1, (void *)(uintptr_t)(buf + sent),
								 chunk, 0, RTMP_URING_WRITE_SLICE_MS) < 0) {
			if (op->abandoned) {
				abandoned = 1;
			}
			break;
		}

		res = rtmp_uring_wait_op(io_tcp, op, &timed_out);
		if (op->abandoned) {
			abandoned = 1;
			break;
		}

		if (res > 0) {
			if ((switch_size_t)res > remaining) {
				res = (int)remaining;
			}
			sent += (switch_size_t)res;
			continue;
		}

		if (res == 0) {
			break;
		}

		if (rtmp_uring_op_unsupported(res)) {
			switch_size_t raw_sent = 0;

			switch_mutex_lock(ring->mutex);
			if (!rtmp_uring_flag_get(&ring->send_broken)) {
				rtmp_uring_flag_set(&ring->send_broken);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "RTMP io_uring: IORING_OP_SEND unsupported (%d), falling back to send()\n", res);
			}
			switch_mutex_unlock(ring->mutex);
			rtmp_tcp_uring_write_raw(rsession, conn, buf + sent, orig_len - sent, start, &raw_sent);
			sent += raw_sent;
			break;
		}

		if (res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK) {
			if (!rtmp_uring_poll_wait(io_tcp, rsession, conn, POLLOUT)) {
				break;
			}
			continue;
		}

		if (res == -ECANCELED) {
			if (timed_out) {
				continue;
			}
			if (!rtmp_uring_conn_is_open(io_tcp, conn) || rsession->state >= RS_DESTROY || !io_tcp->base.running) {
				break;
			}
			continue;
		}

		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_ERROR,
						  "RTMP io_uring: send error %d (%s)\n", res, strerror(-res));
		break;
	}

	if (!abandoned) {
		rtmp_uring_op_free(op);
	}
	rtmp_uring_conn_put(io_tcp, conn);

	/* Match the legacy write contract: report the original length on return. */
	*len = orig_len;
	if (sent == orig_len) {
		status = SWITCH_STATUS_SUCCESS;
	}

	return status;
}

static switch_status_t rtmp_tcp_uring_close(rtmp_session_t *rsession)
{
	rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn = NULL;
	int fd = -1;
	int idle;

	if (!ring || !io_pvt) {
		return SWITCH_STATUS_SUCCESS;
	}

	switch_mutex_lock(ring->mutex);
	conn = io_pvt->conn;
	io_pvt->conn = NULL;
	if (conn) {
		rtmp_uring_req_t *req;
		rtmp_uring_req_t *next;

		conn->closing = 1;
		conn->poll_armed = 0;
		conn->rsession = NULL;

		for (req = conn->ops_head; req && !rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->abandoned); req = next) {
			next = req->conn_next;
			rtmp_uring_cancel_req_locked(ring, req);
		}
	}
	switch_mutex_unlock(ring->mutex);

	if (!conn) {
		return SWITCH_STATUS_SUCCESS;
	}
	if (rtmp_uring_flag_get(&ring->abandoned)) {
		switch_mutex_lock(ring->mutex);
		conn->closing = 1;
		conn->closed = 1;
		conn->leaked = 1;
		conn->rsession = NULL;
		switch_mutex_unlock(ring->mutex);
		return SWITCH_STATUS_SUCCESS;
	}

	idle = rtmp_uring_wait_conn_idle(io_tcp, conn);

	switch_mutex_lock(ring->mutex);
	if (!idle || conn->active_ops > 0 || conn->leaked || rtmp_uring_flag_get(&ring->abandoned)) {
		/*
		 * Kernel/raw operation is still live: do not close the fd or free the
		 * conn/rsession-backed state. Mark leaked and leave it in the list so
		 * shutdown does not touch it either.
		 */
		conn->closing = 1;
		conn->closed = 1;
		conn->leaked = 1;
		conn->poll_armed = 0;
		conn->rsession = NULL;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "RTMP io_uring: leaking fd/conn with %d active op(s) on close\n", conn->active_ops);
		switch_mutex_unlock(ring->mutex);
		return SWITCH_STATUS_SUCCESS;
	}

	fd = conn->fd;
	conn->fd = -1;
	conn->closing = 1;
	conn->closed = 1;
	conn->poll_armed = 0;
	conn->rsession = NULL;
	rtmp_uring_conn_unlink_locked(io_tcp, conn);
	if (conn->refs == 0 && conn->active_ops == 0) {
		rtmp_uring_conn_free_locked(io_tcp, conn);
	}
	switch_mutex_unlock(ring->mutex);

	if (fd >= 0) {
		close(fd);
	}

	return SWITCH_STATUS_SUCCESS;
}

static int rtmp_uring_setup(rtmp_io_tcp_t *io_tcp)
{
	rtmp_uring_t *ring;
	struct io_uring_params p;
	size_t sq_ring_sz;
	size_t cq_ring_sz;
	int mmap_flags = MAP_SHARED;
	int fd;

#ifdef MAP_POPULATE
	mmap_flags |= MAP_POPULATE;
#endif

	ring = switch_core_alloc(io_tcp->base.pool, sizeof(*ring));
	ring->fd = -1;
	ring->next_id = 0;

	memset(&p, 0, sizeof(p));
	fd = (int)syscall(__NR_io_uring_setup, RTMP_URING_ENTRIES, &p);
	if (fd < 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: io_uring_setup failed (%s), falling back to pollset\n", strerror(errno));
		return -1;
	}
	ring->fd = fd;
	ring->entries = p.sq_entries;
	ring->cq_entries = p.cq_entries;

	sq_ring_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	cq_ring_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (cq_ring_sz > sq_ring_sz) {
			sq_ring_sz = cq_ring_sz;
		}
		cq_ring_sz = sq_ring_sz;
		ring->single_mmap = 1;
	}

	ring->sq_ring = mmap(NULL, sq_ring_sz, PROT_READ | PROT_WRITE, mmap_flags, fd, IORING_OFF_SQ_RING);
	if (ring->sq_ring == MAP_FAILED) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: SQ mmap failed (%s), falling back to pollset\n", strerror(errno));
		ring->sq_ring = NULL;
		close(fd);
		ring->fd = -1;
		return -1;
	}
	ring->sq_ring_sz = sq_ring_sz;

	if (ring->single_mmap) {
		ring->cq_ring = ring->sq_ring;
		ring->cq_ring_sz = ring->sq_ring_sz;
	} else {
		ring->cq_ring = mmap(NULL, cq_ring_sz, PROT_READ | PROT_WRITE, mmap_flags, fd, IORING_OFF_CQ_RING);
		if (ring->cq_ring == MAP_FAILED) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "RTMP io_uring: CQ mmap failed (%s), falling back to pollset\n", strerror(errno));
			ring->cq_ring = NULL;
			munmap(ring->sq_ring, ring->sq_ring_sz);
			ring->sq_ring = NULL;
			close(fd);
			ring->fd = -1;
			return -1;
		}
		ring->cq_ring_sz = cq_ring_sz;
	}

	ring->sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
	ring->sqes = mmap(NULL, ring->sqes_sz, PROT_READ | PROT_WRITE, mmap_flags, fd, IORING_OFF_SQES);
	if (ring->sqes == MAP_FAILED) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: SQE mmap failed (%s), falling back to pollset\n", strerror(errno));
		ring->sqes = NULL;
		munmap(ring->sq_ring, ring->sq_ring_sz);
		if (!ring->single_mmap && ring->cq_ring) {
			munmap(ring->cq_ring, ring->cq_ring_sz);
		}
		ring->sq_ring = NULL;
		ring->cq_ring = NULL;
		close(fd);
		ring->fd = -1;
		return -1;
	}

	ring->sq_head = (unsigned *)(void *)(ring->sq_ring + p.sq_off.head);
	ring->sq_tail = (unsigned *)(void *)(ring->sq_ring + p.sq_off.tail);
	ring->sq_array = (unsigned *)(void *)(ring->sq_ring + p.sq_off.array);
	ring->sq_mask = *(unsigned *)(void *)(ring->sq_ring + p.sq_off.ring_mask);

	ring->cq_head = (unsigned *)(void *)(ring->cq_ring + p.cq_off.head);
	ring->cq_tail = (unsigned *)(void *)(ring->cq_ring + p.cq_off.tail);
	ring->cqes = (struct io_uring_cqe *)(void *)(ring->cq_ring + p.cq_off.cqes);
	ring->cq_mask = *(unsigned *)(void *)(ring->cq_ring + p.cq_off.ring_mask);

	switch_mutex_init(&ring->mutex, SWITCH_MUTEX_NESTED, io_tcp->base.pool);
	if (switch_thread_cond_create(&ring->cond, io_tcp->base.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring: cond create failed, falling back to pollset\n");
		munmap(ring->sqes, ring->sqes_sz);
		munmap(ring->sq_ring, ring->sq_ring_sz);
		if (!ring->single_mmap && ring->cq_ring) {
			munmap(ring->cq_ring, ring->cq_ring_sz);
		}
		ring->sqes = NULL;
		ring->sq_ring = NULL;
		ring->cq_ring = NULL;
		close(fd);
		ring->fd = -1;
		return -1;
	}

	io_tcp->uring = ring;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "RTMP io_uring backend enabled via FS_RTMP_IO_URING\n");
	return 0;
}

static void rtmp_uring_release_ring(rtmp_io_tcp_t *io_tcp)
{
	rtmp_uring_t *ring = io_tcp->uring;

	if (!ring) {
		return;
	}

	/*
	 * Never unmap the ring or close its fd while CQEs may still be pending:
	 * the kernel can still write CQEs into mapped memory. If the ring was
	 * abandoned, intentionally leak all mappings and the fd.
	 */
	if (ring->pending_count > 0 || ring->cancel_pending_count > 0 || rtmp_uring_flag_get(&ring->abandoned)) {
		rtmp_uring_flag_set(&ring->abandoned);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						  "RTMP io_uring: not releasing ring with %u pending op(s), %u pending cancel(s) "
						  "(abandoned=%d); leaking mmap/fd\n",
						  ring->pending_count, ring->cancel_pending_count, rtmp_uring_flag_get(&ring->abandoned));
		return;
	}

	if (ring->sqes) {
		munmap(ring->sqes, ring->sqes_sz);
		ring->sqes = NULL;
	}
	if (ring->sq_ring) {
		munmap(ring->sq_ring, ring->sq_ring_sz);
		ring->sq_ring = NULL;
	}
	if (!ring->single_mmap && ring->cq_ring) {
		munmap(ring->cq_ring, ring->cq_ring_sz);
	}
	ring->cq_ring = NULL;
	if (ring->fd >= 0) {
		close(ring->fd);
		ring->fd = -1;
	}
}

static void rtmp_uring_shutdown_all(rtmp_io_tcp_t *io_tcp)
{
	rtmp_uring_t *ring = io_tcp->uring;
	rtmp_tcp_conn_t *conn;
	rtmp_tcp_conn_t *next_conn;
	int i;
	uint32_t total_refs;
	uint32_t total_active;
	switch_time_t deadline;

	if (!ring) {
		return;
	}

	switch_mutex_lock(ring->mutex);
	rtmp_uring_flag_set(&ring->shutting_down);

	for (i = 0; i < RTMP_URING_HASH_BUCKETS && !rtmp_uring_flag_get(&ring->abandoned); i++) {
		rtmp_uring_req_t *req;

		for (req = ring->pending[i]; req; req = req->hnext) {
			if (!req->cancel_sent && !req->cancel_unsupported) {
				rtmp_uring_cancel_req_locked(ring, req);
			}
		}
	}

	for (conn = io_tcp->conn_list; conn; conn = conn->list_next) {
		conn->closing = 1;
	}
	switch_mutex_unlock(ring->mutex);

	/* Bounded cancel-and-wait: never spin forever draining pending CQEs. */
	deadline = switch_micro_time_now() + (switch_time_t)RTMP_URING_SHUTDOWN_TIMEOUT_MS * 1000;
	for (;;) {
		int pending;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);

		if (ring->pending_count > 0 && !rtmp_uring_flag_get(&ring->abandoned) && !rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->cancel_broken)) {
			for (i = 0; i < RTMP_URING_HASH_BUCKETS; i++) {
				rtmp_uring_req_t *req;

				for (req = ring->pending[i]; req; req = req->hnext) {
					if (!req->cancel_sent && !req->cancel_unsupported) {
						rtmp_uring_cancel_req_locked(ring, req);
					}
				}
			}
		}

		if (ring->pending_count > 0 && (rtmp_uring_flag_get(&ring->cancel_broken) || rtmp_uring_flag_get(&ring->fatal))) {
			/*
			 * ASYNC_CANCEL is unavailable. shutdown() wakes pending
			 * recv/send/poll requests without closing fds under live ops.
			 */
			for (conn = io_tcp->conn_list; conn; conn = conn->list_next) {
				if (conn->fd >= 0 && conn->active_ops > 0) {
					shutdown(conn->fd, SHUT_RDWR);
				}
			}
		}

		pending = (int)(ring->pending_count + ring->cancel_pending_count);
		if (pending == 0 || rtmp_uring_flag_get(&ring->abandoned)) {
			switch_mutex_unlock(ring->mutex);
			break;
		}
		if (switch_micro_time_now() >= deadline) {
			rtmp_uring_abandon_locked(ring, "shutdown drain timeout");
			switch_mutex_unlock(ring->mutex);
			break;
		}

		rtmp_uring_pump_bounded_locked(ring, 1);
		switch_mutex_unlock(ring->mutex);
	}

	if (rtmp_uring_flag_get(&ring->abandoned)) {
		switch_mutex_lock(ring->mutex);
		for (conn = io_tcp->conn_list; conn; conn = conn->list_next) {
			/* Deliberately leave fd/conn/ring live while kernel owns op refs. */
			conn->leaked = 1;
		}
		switch_mutex_unlock(ring->mutex);
		return;
	}

	/* Wait, bounded, for reader/writer/raw threads to drop conn references/ops. */
	deadline = switch_micro_time_now() + (switch_time_t)RTMP_URING_CONN_IDLE_TIMEOUT_MS * 1000;
	for (;;) {
		total_refs = 0;
		total_active = 0;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);
		for (conn = io_tcp->conn_list; conn; conn = conn->list_next) {
			total_refs += (uint32_t)conn->refs;
			total_active += (uint32_t)conn->active_ops;
		}
		if ((total_refs == 0 && total_active == 0) || rtmp_uring_flag_get(&ring->abandoned) ||
			switch_micro_time_now() >= deadline) {
			if ((total_refs != 0 || total_active != 0) && !rtmp_uring_flag_get(&ring->abandoned)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "RTMP io_uring: %u reference(s), %u active op(s) still present at shutdown\n",
								  total_refs, total_active);
			}
			switch_mutex_unlock(ring->mutex);
			break;
		}
		rtmp_uring_pump_bounded_locked(ring, 1);
		switch_mutex_unlock(ring->mutex);
	}

	switch_mutex_lock(ring->mutex);
	if (ring->pending_count > 0 || ring->cancel_pending_count > 0) {
		rtmp_uring_abandon_locked(ring, "pending ops/cancels remain at final shutdown");
	}
	if (rtmp_uring_flag_get(&ring->abandoned)) {
		for (conn = io_tcp->conn_list; conn; conn = conn->list_next) {
			conn->leaked = 1;
		}
		switch_mutex_unlock(ring->mutex);
		return;
	}

	for (conn = io_tcp->conn_list; conn; conn = next_conn) {
		int fd;

		next_conn = conn->list_next;
		if (conn->active_ops > 0 || conn->refs > 0 || conn->leaked) {
			/* Do not close/free fd with live operations. Intentionally leak. */
			conn->leaked = 1;
			conn->closing = 1;
			conn->closed = 1;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "RTMP io_uring: leaking conn with active_ops=%d refs=%d at shutdown\n",
							  conn->active_ops, conn->refs);
			continue;
		}
		fd = conn->fd;
		conn->fd = -1;
		conn->closing = 1;
		conn->closed = 1;
		conn->poll_armed = 0;
		conn->rsession = NULL;
		rtmp_uring_conn_unlink_locked(io_tcp, conn);
		if (fd >= 0) {
			close(fd);
		}
		rtmp_uring_conn_free_locked(io_tcp, conn);
	}
	switch_mutex_unlock(ring->mutex);

	/* Unmap the ring; keep the mutex/cond/struct alive in the profile pool. */
	rtmp_uring_release_ring(io_tcp);
}

#endif /* RTMP_HAVE_IO_URING */

static switch_status_t rtmp_tcp_read(rtmp_session_t *rsession, unsigned char *buf, switch_size_t *len)
{
	//rtmp_io_tcp_t *io = (rtmp_io_tcp_t*)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
#ifdef RTMP_DEBUG_IO
	switch_size_t olen = *len;
#endif
#ifdef RTMP_HAVE_IO_URING
	{
		rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;

		if (io_tcp->use_uring) {
			return rtmp_tcp_uring_read(rsession, buf, len);
		}
	}
#endif
	switch_assert(*len > 0 && *len < 1024000);

	do {
		status = switch_socket_recv(io_pvt->socket, (char*)buf, len);
	} while(status != SWITCH_STATUS_SUCCESS && SWITCH_STATUS_IS_BREAK(status));

#ifdef RTMP_DEBUG_IO
	{
		int i;

		fprintf(rsession->io_debug_in, "recv %p max=%"SWITCH_SIZE_T_FMT" got=%"SWITCH_SIZE_T_FMT"\n< ", (void*)buf, olen, *len);

		for (i = 0; i < *len; i++) {

			fprintf(rsession->io_debug_in, "%02X ", (uint8_t)buf[i]);

			if (i != 0 && i % 32 == 0) {
				fprintf(rsession->io_debug_in, "\n> ");
			}
		}
		fprintf(rsession->io_debug_in, "\n\n");
		fflush(rsession->io_debug_in);
	}
#endif

	return status;
}

static switch_status_t rtmp_tcp_write(rtmp_session_t *rsession, const unsigned char *buf, switch_size_t *len)
{
	//rtmp_io_tcp_t *io = (rtmp_io_tcp_t*)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_size_t orig_len = *len;
	switch_size_t remaining = *len;
	int sanity = 100;

#ifdef RTMP_HAVE_IO_URING
	{
		rtmp_io_tcp_t *io_tcp = (rtmp_io_tcp_t *)rsession->profile->io;

		if (io_tcp->use_uring) {
			return rtmp_tcp_uring_write(rsession, buf, len);
		}
	}
#endif

#ifdef RTMP_DEBUG_IO
	{
		int i;
		fprintf(rsession->io_debug_out,
			"SEND %"SWITCH_SIZE_T_FMT" bytes\n> ", *len);

		for (i = 0; i < *len; i++) {
			fprintf(rsession->io_debug_out, "%02X ", (uint8_t)buf[i]);

			if (i != 0 && i % 32 == 0) {
				fprintf(rsession->io_debug_out, "\n> ");
			}
		}
		fprintf(rsession->io_debug_out, "\n\n ");

		fflush(rsession->io_debug_out);
	}
#endif

	while (remaining > 0) {
		if (rsession->state >= RS_DESTROY) {
			return SWITCH_STATUS_FALSE;
		}

again:
		status = switch_socket_send_nonblock(io_pvt->socket, (char*)buf, len);

		if ((status == 32 || SWITCH_STATUS_IS_BREAK(status)) && sanity-- > 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "sending too fast, retrying %d\n", sanity);
			goto again;
		}

		if (status != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "send error %d\n", status);
			break;
		}

		if (*len != orig_len) switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "sent %"SWITCH_SIZE_T_FMT" of %"SWITCH_SIZE_T_FMT"\n", *len, orig_len);
		buf += *len;
		remaining -= *len;
		*len = remaining;
	}

	*len = orig_len;

	return status;
}

static switch_status_t rtmp_tcp_close(rtmp_session_t *rsession)
{
	rtmp_io_tcp_t *io = (rtmp_io_tcp_t*)rsession->profile->io;
	rtmp_tcp_io_private_t *io_pvt = rsession->io_private;

#ifdef RTMP_HAVE_IO_URING
	if (io->use_uring) {
		return rtmp_tcp_uring_close(rsession);
	}
#endif

	if (io_pvt->socket) {
		switch_mutex_lock(io->mutex);
		switch_pollset_remove(io->pollset, io_pvt->pollfd);
		switch_mutex_unlock(io->mutex);

		switch_socket_close(io_pvt->socket);
		io_pvt->socket = NULL;
	}
	return SWITCH_STATUS_SUCCESS;
}


static void rtmp_io_tcp_poll_loop(rtmp_io_tcp_t *io)
{
	while(io->base.running) {
		const switch_pollfd_t *fds;
		int32_t numfds;
		int32_t i;
		switch_status_t status;

		switch_mutex_lock(io->mutex);
		status = switch_pollset_poll(io->pollset, 500000, &numfds, &fds);
		switch_mutex_unlock(io->mutex);

		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_TIMEOUT) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "pollset_poll failed\n");
			continue;
		} else if (status == SWITCH_STATUS_TIMEOUT) {
			switch_cond_next();
		}

		for (i = 0; i < numfds; i++) {
			if (!fds[i].client_data) {
				switch_socket_t *newsocket;
				if (switch_socket_accept(&newsocket, io->listen_socket, io->base.pool) != SWITCH_STATUS_SUCCESS) {
					if (io->base.running) {
						/* Don't spam the logs if we are shutting down */
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error [%s]\n", strerror(errno));
					} else {
						break;
					}
				} else {
					rtmp_session_t *rsession;

					if (switch_socket_opt_set(newsocket, SWITCH_SO_NONBLOCK, TRUE)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Couldn't set socket as non-blocking\n");
					}

					if (switch_socket_opt_set(newsocket, SWITCH_SO_TCP_NODELAY, 1)) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Couldn't disable Nagle.\n");
					}

					if (rtmp_session_request(io->base.profile, &rsession) != SWITCH_STATUS_SUCCESS) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP session request failed\n");
						switch_socket_close(newsocket);
					} else {
						switch_sockaddr_t *addr = NULL;
						char ipbuf[200];

						/* Create out private data and attach it to the rtmp session structure */
						rtmp_tcp_io_private_t *pvt = switch_core_alloc(rsession->pool, sizeof(*pvt));
						rsession->io_private = pvt;
						pvt->socket = newsocket;
						switch_socket_create_pollfd(&pvt->pollfd, newsocket, SWITCH_POLLIN | SWITCH_POLLERR, rsession, rsession->pool);
						switch_pollset_add(io->pollset, pvt->pollfd);

						/* Get the remote address/port info */
						switch_socket_addr_get(&addr, SWITCH_TRUE, newsocket);
						if (addr) {
							switch_get_addr(ipbuf, sizeof(ipbuf), addr);
							rsession->remote_address = switch_core_strdup(rsession->pool, ipbuf);
							rsession->remote_port = switch_sockaddr_get_port(addr);
						}
						switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_INFO, "Rtmp connection from %s:%i\n",
										  rsession->remote_address, rsession->remote_port);
					}
				}
			} else {
				rtmp_session_t *rsession = (rtmp_session_t*)fds[i].client_data;
				rtmp_tcp_io_private_t *io_pvt = (rtmp_tcp_io_private_t*)rsession->io_private;

				if (fds[i].rtnevents & SWITCH_POLLIN && rtmp_handle_data(rsession) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_DEBUG, "Closing socket\n");

					switch_mutex_lock(io->mutex);
					switch_pollset_remove(io->pollset, io_pvt->pollfd);
					switch_mutex_unlock(io->mutex);

					switch_socket_close(io_pvt->socket);
					io_pvt->socket = NULL;

					io->base.close(rsession);

					rtmp_session_destroy(&rsession);
				}
			}
		}
	}
}

#ifdef RTMP_HAVE_IO_URING

static void rtmp_uring_configure_fd(int fd)
{
	int flags;

	flags = fcntl(fd, F_GETFL, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}
	flags = fcntl(fd, F_GETFD, 0);
	if (flags >= 0) {
		fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
	}
	{
		int one = 1;
		if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Couldn't disable Nagle.\n");
		}
	}
}

static void rtmp_uring_peer_addr(rtmp_uring_op_t *op, char *ipbuf, size_t ipbuf_len, switch_port_t *port)
{
	ipbuf[0] = '\0';
	*port = 0;

	if (op->peer_len >= sizeof(struct sockaddr_in) && op->peer_addr.ss_family == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *)(void *)&op->peer_addr;

		inet_ntop(AF_INET, &sin->sin_addr, ipbuf, (socklen_t)ipbuf_len);
		*port = (switch_port_t)ntohs(sin->sin_port);
	}
#if defined(AF_INET6)
	else if (op->peer_len >= sizeof(struct sockaddr_in6) && op->peer_addr.ss_family == AF_INET6) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)(void *)&op->peer_addr;

		inet_ntop(AF_INET6, &sin6->sin6_addr, ipbuf, (socklen_t)ipbuf_len);
		*port = (switch_port_t)ntohs(sin6->sin6_port);
	}
#endif
}

static void rtmp_uring_accept_connection(rtmp_io_tcp_t *io, rtmp_uring_op_t *op, int newsocket)
{
	rtmp_session_t *rsession;

	rtmp_uring_configure_fd(newsocket);

	if (rtmp_session_request(io->base.profile, &rsession) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP session request failed\n");
		close(newsocket);
		return;
	}

	{
		rtmp_tcp_conn_t *conn = rtmp_uring_conn_create(io, newsocket);
		rtmp_tcp_io_private_t *pvt;
		char ipbuf[200];
		switch_port_t port;

		if (!conn) {
			close(newsocket);
			rtmp_session_destroy(&rsession);
			return;
		}

		pvt = switch_core_alloc(rsession->pool, sizeof(*pvt));
		memset(pvt, 0, sizeof(*pvt));
		rsession->io_private = pvt;
		pvt->socket = NULL;
		pvt->conn = conn;

		switch_mutex_lock(io->uring->mutex);
		conn->rsession = rsession;
		switch_mutex_unlock(io->uring->mutex);

		rtmp_uring_peer_addr(op, ipbuf, sizeof(ipbuf), &port);
		rsession->remote_address = switch_core_strdup(rsession->pool, ipbuf);
		rsession->remote_port = port;

		switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_INFO, "Rtmp connection from %s:%i\n",
						  rsession->remote_address, rsession->remote_port);
	}
}

static void rtmp_uring_raw_accept(rtmp_io_tcp_t *io, rtmp_uring_op_t *op, int listen_fd)
{
	int accepted = 0;

	for (;;) {
		int nfd;
		int err;

		op->peer_len = sizeof(op->peer_addr);
		memset(&op->peer_addr, 0, sizeof(op->peer_addr));
		do {
			nfd = accept(listen_fd, (struct sockaddr *)(void *)&op->peer_addr, &op->peer_len);
		} while (nfd < 0 && errno == EINTR);

		if (nfd < 0) {
			err = errno;
			if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR && io->base.running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "RTMP io_uring raw accept failed: %s\n", strerror(err));
			}
			break;
		}

		rtmp_uring_accept_connection(io, op, nfd);
		accepted++;

		if (!io->base.running || !io->uring || rtmp_uring_flag_get(&io->uring->fatal) || rtmp_uring_flag_get(&io->uring->abandoned) || accepted >= 32) {
			break;
		}
	}
}

/*
 * Retire a heap-resident listener request descriptor. Returns 1 once the
 * request is really complete (caller may free op), or 0 if the ring had to be
 * abandoned and op is intentionally leaked.
 */
static int rtmp_uring_retire_op(rtmp_io_tcp_t *io_tcp, rtmp_uring_op_t *op, int armed)
{
	rtmp_uring_t *ring = io_tcp->uring;
	switch_time_t deadline;

	if (!ring || !op || !armed) {
		return 1;
	}

	deadline = switch_micro_time_now() + (switch_time_t)RTMP_URING_RETIRE_TIMEOUT_MS * 1000;

	for (;;) {
		switch_time_t now;

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);

		if (op->req.done) {
			switch_mutex_unlock(ring->mutex);
			return 1;
		}
		if (rtmp_uring_flag_get(&ring->abandoned)) {
			op->abandoned = 1;
			switch_mutex_unlock(ring->mutex);
			return 0;
		}
		if (!op->req.registered) {
			/* Never armed after all. */
			switch_mutex_unlock(ring->mutex);
			return 1;
		}

		if (!rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->cancel_broken) &&
			!op->req.cancel_sent && !op->req.cancel_unsupported) {
			rtmp_uring_cancel_req_locked(ring, &op->req);
		}

		now = switch_micro_time_now();
		if (now >= deadline) {
			rtmp_uring_abandon_locked(ring, "retire timeout");
			op->abandoned = 1;
			switch_mutex_unlock(ring->mutex);
			return 0;
		}

		rtmp_uring_pump_bounded_locked(ring, 1);
		switch_mutex_unlock(ring->mutex);
	}
}

/*
 * Returns 0 when the loop stopped normally (io->base.running was cleared), or
 * 1 when IORING_OP_ACCEPT/POLL_ADD is unsupported and the caller should fall
 * back to the switch_pollset loop (only done while no connections exist).
 */
static int rtmp_io_tcp_uring_loop(rtmp_io_tcp_t *io)
{
	rtmp_uring_t *ring = io->uring;
	int listen_fd = switch_socket_fd_get(io->listen_socket);
	rtmp_uring_op_t *listen_op;
	rtmp_uring_op_t *accept_op;
	uint64_t seen_seq = 0;
	int listen_armed = 0;
	int accept_armed = 0;
	int listen_ready = 0;

	listen_op = rtmp_uring_op_alloc();
	accept_op = rtmp_uring_op_alloc();
	if (!listen_op || !accept_op) {
		rtmp_uring_op_free(listen_op);
		rtmp_uring_op_free(accept_op);
		return 0;
	}

	switch_mutex_lock(ring->mutex);
	seen_seq = ring->completed_seq;
	switch_mutex_unlock(ring->mutex);

	while (io->base.running) {
		int listen_done = 0;
		int accept_done = 0;
		int32_t listen_res = 0;
		int32_t accept_res = 0;
		int raw_progress = 0;

		if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned)) {
			break;
		}

		switch_mutex_lock(ring->mutex);
		rtmp_uring_drain_if_idle_locked(ring);
		if (listen_armed && listen_op->req.done) {
			listen_done = 1;
			listen_res = listen_op->req.res;
		}
		if (accept_armed && accept_op->req.done) {
			accept_done = 1;
			accept_res = accept_op->req.res;
		}
		switch_mutex_unlock(ring->mutex);

		if (listen_done) {
			listen_armed = 0;
			if (listen_res > 0) {
				if (listen_res & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
					listen_ready = 1;
				}
			} else if (listen_res < 0 && rtmp_uring_op_unsupported(listen_res)) {
				int can_fallback;

				switch_mutex_lock(ring->mutex);
				can_fallback = (io->conn_list == NULL && ring->pending_count == 0 &&
								ring->cancel_pending_count == 0 && !accept_armed);
				if (!can_fallback && !rtmp_uring_flag_get(&ring->poll_broken)) {
					rtmp_uring_flag_set(&ring->poll_broken);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "RTMP io_uring: IORING_OP_POLL_ADD unsupported on listener (%d), falling back to poll()\n",
									  listen_res);
				}
				switch_mutex_unlock(ring->mutex);

				if (can_fallback) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "RTMP io_uring: listener IORING_OP_POLL_ADD unsupported (%d), falling back to pollset\n",
									  listen_res);
					rtmp_uring_op_free(listen_op);
					rtmp_uring_op_free(accept_op);
					rtmp_uring_release_ring(io);
					io->use_uring = 0;
					return 1;
				}
			} else if (listen_res < 0 &&
					   listen_res != -EINTR && listen_res != -EAGAIN &&
					   listen_res != -EWOULDBLOCK && listen_res != -ECANCELED) {
				if (io->base.running) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
									  "RTMP io_uring: listener poll error %d (%s)\n",
									  listen_res, strerror(-listen_res));
					switch_yield(10000);
				}
			}
		}

		if (accept_done) {
			int32_t res = accept_res;

			accept_armed = 0;

			if (res >= 0) {
				rtmp_uring_accept_connection(io, accept_op, res);
			} else if (res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK || res == -ECANCELED) {
				/* Transient; wait for readability again below. */
			} else if (rtmp_uring_op_unsupported(res)) {
				int can_fallback;

				switch_mutex_lock(ring->mutex);
				can_fallback = (io->conn_list == NULL && ring->pending_count == 0 &&
								ring->cancel_pending_count == 0 && !listen_armed);
				if (!can_fallback && !rtmp_uring_flag_get(&ring->accept_broken)) {
					rtmp_uring_flag_set(&ring->accept_broken);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "RTMP io_uring: IORING_OP_ACCEPT unsupported (%d), falling back to accept()\n", res);
				}
				switch_mutex_unlock(ring->mutex);

				if (can_fallback) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "RTMP io_uring: IORING_OP_ACCEPT unsupported (%d), falling back to pollset\n", res);
					rtmp_uring_op_free(listen_op);
					rtmp_uring_op_free(accept_op);
					rtmp_uring_release_ring(io);
					io->use_uring = 0;
					return 1;
				}
			} else if (io->base.running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTMP io_uring: accept error %d (%s)\n",
								  res, strerror(-res));
				switch_yield(10000);
			}
		}

		if (io->base.running && !rtmp_uring_flag_get(&ring->fatal) && !rtmp_uring_flag_get(&ring->abandoned) && !rtmp_uring_flag_get(&ring->shutting_down)) {
			if (!accept_armed && !listen_armed) {
				int rc = 0;

				if (rtmp_uring_flag_get(&ring->poll_broken)) {
					int rev = rtmp_uring_raw_poll_zero(listen_fd, POLLIN);

					if (rev & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
						listen_ready = 1;
					}
				}

				if (listen_ready) {
					listen_ready = 0;
					if (rtmp_uring_flag_get(&ring->accept_broken)) {
						rtmp_uring_raw_accept(io, accept_op, listen_fd);
						raw_progress = 1;
					} else {
						rc = rtmp_uring_submit_op(io, NULL, accept_op, IORING_OP_ACCEPT, listen_fd, NULL, 0, 0, 0);
						if (rc == 0) {
							accept_armed = 1;
						} else if (accept_op->abandoned) {
							break;
						}
					}
				} else if (!rtmp_uring_flag_get(&ring->poll_broken)) {
					rc = rtmp_uring_submit_op(io, NULL, listen_op, IORING_OP_POLL_ADD, listen_fd, NULL, 0, POLLIN, 0);
					if (rc == 0) {
						listen_armed = 1;
					} else if (listen_op->abandoned) {
						break;
					}
				}

				if (rc < 0) {
					if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned)) {
						break;
					}
					switch_yield(1000);
					continue;
				}
			}
		}

		/* Process completed connection polls, then arm polling for idle conns. */
		for (;;) {
			rtmp_tcp_conn_t *target = NULL;
			rtmp_tcp_conn_t *c;
			rtmp_session_t *rsession = NULL;
			int dying = 0;

			switch_mutex_lock(ring->mutex);
			rtmp_uring_drain_if_idle_locked(ring);

			for (c = io->conn_list; c; c = c->list_next) {
				if (c->closing || c->closed || c->leaked) {
					continue;
				}
				if (c->poll_armed && c->poll_req.done) {
					if (rtmp_uring_op_unsupported(c->poll_req.res)) {
						if (!rtmp_uring_flag_get(&ring->poll_broken)) {
							rtmp_uring_flag_set(&ring->poll_broken);
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
											  "RTMP io_uring: IORING_OP_POLL_ADD unsupported on connection (%d), "
											  "falling back to poll()\n", c->poll_req.res);
						}
						c->poll_armed = 0;
						c->poll_req.done = 0;
						continue;
					}
					target = c;
					dying = (c->rsession && c->rsession->state >= RS_DESTROY);
					break;
				}
				if (c->rsession && c->rsession->state >= RS_DESTROY) {
					target = c;
					dying = 1;
					break;
				}
			}

			if (!target && rtmp_uring_flag_get(&ring->poll_broken)) {
				for (c = io->conn_list; c; c = c->list_next) {
					int rev;

					if (c->closing || c->closed || c->leaked || c->fd < 0 || !c->rsession) {
						continue;
					}
					if (c->rsession->state >= RS_DESTROY) {
						target = c;
						dying = 1;
						break;
					}
					rev = rtmp_uring_raw_poll_zero(c->fd, POLLIN);
					if (rev & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
						target = c;
						dying = 0;
						break;
					}
				}
			}

			if (target) {
				target->poll_armed = 0;
				target->poll_req.done = 0;
				rsession = target->rsession;
				target->refs++;
			} else {
				if (!rtmp_uring_flag_get(&ring->poll_broken)) {
					for (c = io->conn_list; c; c = c->list_next) {
						if (!c->closing && !c->closed && !c->leaked && c->fd >= 0 && !c->poll_armed && c->rsession) {
							rtmp_uring_arm_poll_locked(ring, c);
						}
					}
				}
				seen_seq = ring->completed_seq;
			}
			switch_mutex_unlock(ring->mutex);

			if (!target) {
				break;
			}
			if (!rsession) {
				rtmp_uring_conn_put(io, target);
				continue;
			}

			if (dying || rtmp_handle_data(rsession) != SWITCH_STATUS_SUCCESS) {
				if (!dying) {
					switch_log_printf(SWITCH_CHANNEL_UUID_LOG(rsession->uuid), SWITCH_LOG_DEBUG, "Closing socket\n");
				}

				/* rtmp_tcp_uring_close cancels poll/session I/O, waits, closes fd. */
				io->base.close(rsession);

				rtmp_session_destroy(&rsession);
			} else {
				switch_mutex_lock(ring->mutex);
				if (!rtmp_uring_flag_get(&ring->poll_broken) && !target->closing && !target->closed && !target->leaked &&
					target->fd >= 0 && !target->poll_armed) {
					rtmp_uring_arm_poll_locked(ring, target);
				}
				switch_mutex_unlock(ring->mutex);
			}
			rtmp_uring_conn_put(io, target);
		}

		if (raw_progress) {
			continue;
		}

		{
			int control_done;

			switch_mutex_lock(ring->mutex);
			control_done = (accept_armed && accept_op->req.done) ||
				(listen_armed && listen_op->req.done);
			switch_mutex_unlock(ring->mutex);

			if (control_done) {
				continue;
			}
		}

		rtmp_uring_wait_cycle(io, &seen_seq, RTMP_URING_POLL_SLICE_MS);
	}

	if (rtmp_uring_flag_get(&ring->fatal) || rtmp_uring_flag_get(&ring->abandoned)) {
		rtmp_tcp_conn_t *c;
		int sessions = 0;

		for (c = io->conn_list; c; c = c->list_next) {
			if (c->rsession) {
				sessions++;
			}
		}
		if (sessions) {
			/*
			 * Do not destroy sessions while kernel requests may still hold
			 * references to their buffers; shutdown_all will cancel/leak
			 * rows and the ring rather than freeing them out from under the kernel.
			 */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							  "RTMP io_uring: ring failure with %d attached session(s); leaving teardown to shutdown\n",
							  sessions);
		}
	}

	/* Retire heap-resident request descriptors before leaving the loop. */
	if (accept_armed) {
		int done = rtmp_uring_retire_op(io, accept_op, accept_armed);

		accept_armed = 0;
		if (done && accept_op->req.done && accept_op->req.res >= 0) {
			/* Accepted fd arrived while shutting down; don't leak it. */
			close((int)accept_op->req.res);
		}
	}
	if (listen_armed) {
		rtmp_uring_retire_op(io, listen_op, listen_armed);
		listen_armed = 0;
	}

	rtmp_uring_op_free(accept_op);
	rtmp_uring_op_free(listen_op);

	return 0;
}

#endif /* RTMP_HAVE_IO_URING */

static switch_status_t rtmp_io_tcp_pollset_setup(rtmp_io_tcp_t *io_tcp)
{
	if (!io_tcp->pollset) {
		if (switch_pollset_create(&io_tcp->pollset, 1000 /* max poll fds */, io_tcp->base.pool, 0) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "pollset_create failed\n");
			return SWITCH_STATUS_FALSE;
		}
	}

	if (!io_tcp->listen_pollfd) {
		switch_socket_create_pollfd(&(io_tcp->listen_pollfd), io_tcp->listen_socket, SWITCH_POLLIN | SWITCH_POLLERR, NULL, io_tcp->base.pool);
		if (switch_pollset_add(io_tcp->pollset, io_tcp->listen_pollfd) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "pollset_add failed\n");
			return SWITCH_STATUS_FALSE;
		}
	}

	return SWITCH_STATUS_SUCCESS;
}

void *SWITCH_THREAD_FUNC rtmp_io_tcp_thread(switch_thread_t *thread, void *obj)
{
	rtmp_io_tcp_t *io = (rtmp_io_tcp_t*)obj;
	io->base.running = 1;

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "%s: I/O Thread starting\n", io->base.profile->name);

#ifdef RTMP_HAVE_IO_URING
	if (io->use_uring) {
		if (!rtmp_io_tcp_uring_loop(io)) {
			rtmp_uring_shutdown_all(io);
			io->base.running = -1;
			if (!io->uring || !rtmp_uring_flag_get(&io->uring->abandoned)) {
				switch_socket_close(io->listen_socket);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "RTMP io_uring: leaving listener socket open while ring is abandoned\n");
			}
			return NULL;
		}
		/* Runtime fallback: listener op unsupported and no sessions exist. */
		if (rtmp_io_tcp_pollset_setup(io) != SWITCH_STATUS_SUCCESS) {
			io->base.running = -1;
			switch_socket_close(io->listen_socket);
			return NULL;
		}
	}
#endif

	rtmp_io_tcp_poll_loop(io);

	io->base.running = -1;
	switch_socket_close(io->listen_socket);

	return NULL;
}

switch_status_t rtmp_tcp_init(rtmp_profile_t *profile, const char *bindaddr, rtmp_io_t **new_io, switch_memory_pool_t *pool)
{
	char *szport;
	switch_sockaddr_t *sa;
	switch_threadattr_t *thd_attr = NULL;
	rtmp_io_tcp_t *io_tcp;

	io_tcp = (rtmp_io_tcp_t*)switch_core_alloc(pool, sizeof(rtmp_io_tcp_t));
	io_tcp->base.pool = pool;
	io_tcp->ip = switch_core_strdup(pool, bindaddr);

	*new_io = (rtmp_io_t*)io_tcp;
	io_tcp->base.profile = profile;
	io_tcp->base.read = rtmp_tcp_read;
	io_tcp->base.write = rtmp_tcp_write;
	io_tcp->base.close = rtmp_tcp_close;
	io_tcp->base.name = "tcp";
	io_tcp->base.address = switch_core_strdup(pool, io_tcp->ip);

	if ((szport = strchr(io_tcp->ip, ':'))) {
		*szport++ = '\0';
		io_tcp->port = atoi(szport);
	} else {
		io_tcp->port = RTMP_DEFAULT_PORT;
	}

	if (switch_sockaddr_info_get(&sa, io_tcp->ip, SWITCH_INET, io_tcp->port, 0, pool)) {
		goto fail;
	}
	if (switch_socket_create(&io_tcp->listen_socket, switch_sockaddr_get_family(sa), SOCK_STREAM, SWITCH_PROTO_TCP, pool)) {
		goto fail;
	}
	if (switch_socket_opt_set(io_tcp->listen_socket, SWITCH_SO_REUSEADDR, 1)) {
		goto fail;
	}
	if (switch_socket_opt_set(io_tcp->listen_socket, SWITCH_SO_TCP_NODELAY, 1)) {
		goto fail;
	}
	if (1) {
		switch_socket_opt_set(io_tcp->listen_socket, SWITCH_SO_RCVBUF, 1572864);
		switch_socket_opt_set(io_tcp->listen_socket, SWITCH_SO_SNDBUF, 1572864);
	}
	if (switch_socket_bind(io_tcp->listen_socket, sa)) {
		goto fail;
	}
	if (switch_socket_listen(io_tcp->listen_socket, 10)) {
		goto fail;
	}
	if (switch_socket_opt_set(io_tcp->listen_socket, SWITCH_SO_NONBLOCK, TRUE)) {
		goto fail;
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Listening on %s:%u (tcp)\n", io_tcp->ip, io_tcp->port);

	io_tcp->base.running = 1;

	switch_mutex_init(&io_tcp->mutex, SWITCH_MUTEX_NESTED, pool);

#ifdef RTMP_HAVE_IO_URING
	if (rtmp_tcp_io_uring_requested()) {
		if (rtmp_uring_setup(io_tcp) == 0) {
			io_tcp->use_uring = 1;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "RTMP io_uring requested but unavailable, using traditional pollset\n");
		}
	}
#else
	if (rtmp_tcp_io_uring_requested()) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "RTMP io_uring requested (FS_RTMP_IO_URING) but this build/OS lacks io_uring support, using pollset\n");
	}
#endif

#ifdef RTMP_HAVE_IO_URING
	if (!io_tcp->use_uring)
#endif
	{
		if (rtmp_io_tcp_pollset_setup(io_tcp) != SWITCH_STATUS_SUCCESS) {
			goto fail;
		}
	}

	switch_threadattr_create(&thd_attr, pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&io_tcp->thread, thd_attr, rtmp_io_tcp_thread, *new_io, pool);

	return SWITCH_STATUS_SUCCESS;
fail:
	if (io_tcp->listen_socket) {
		switch_socket_close(io_tcp->listen_socket);
	}
	*new_io = NULL;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "Socket error. Couldn't listen on %s:%u\n", io_tcp->ip, io_tcp->port);
	return SWITCH_STATUS_FALSE;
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
