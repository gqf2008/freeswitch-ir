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
 * Nick Lemberger <nlemberger@gmail.com>
 *
 *
 * mod_event_multicast.c -- Multicast Events
 *
 */
#include <switch.h>
#ifdef HAVE_OPENSSL
#include <openssl/evp.h>
#endif
#if defined(__linux__)
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#if defined(__has_include)
#if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#include <linux/io_uring.h>
#define MULTICAST_HAVE_LINUX_IO_URING_HEADER 1
#endif
#endif
#endif

/*
 * Optional Linux io_uring socket path for UDP multicast send/receive.
 *
 * Opt in with <param name="io-uring" value="true"/> in event_multicast.conf
 * or FS_EVENT_MULTICAST_IO_URING=1 in the environment.  Toggle parsing is
 * strict: only 1/true/yes/on and 0/false/no/off (case-insensitive) are
 * accepted; other values are logged and ignored.  XML sets the base value
 * (default off); a valid environment value overrides XML, while an invalid
 * or empty environment value leaves the XML value unchanged.  If io_uring is
 * unavailable or ring setup fails, sending uses switch_socket_sendto and the
 * runtime loop uses the original nonblocking switch_socket_recv/yield path.
 */
#define MULTICAST_IO_URING_ENV "FS_EVENT_MULTICAST_IO_URING"
#if defined(MULTICAST_HAVE_LINUX_IO_URING_HEADER)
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
#endif
#if defined(MULTICAST_HAVE_LINUX_IO_URING_HEADER) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#define MULTICAST_USE_IO_URING 1
#endif

#define MULTICAST_BUFFSIZE 65536
#define MAX_DST_HOSTS 16

/* magic byte sequence */
static unsigned char MAGIC[] = { 226, 132, 177, 197, 152, 198, 142, 211, 172, 197, 158, 208, 169, 208, 135, 197, 166, 207, 154, 196, 166 };
static char *MARKER = "1";

SWITCH_MODULE_LOAD_FUNCTION(mod_event_multicast_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_event_multicast_shutdown);
SWITCH_MODULE_RUNTIME_FUNCTION(mod_event_multicast_runtime);
SWITCH_MODULE_DEFINITION(mod_event_multicast, mod_event_multicast_load, mod_event_multicast_shutdown, mod_event_multicast_runtime);

static switch_memory_pool_t *module_pool = NULL;
static char *addr_type_names[] = { "IPv4 unicast", "IPv4 multicast", "IPv6 unicast", "IPv6 multicast", "Unknown" };

typedef enum {
	IPV4_UNICAST,
	IPV4_MULTICAST,
	IPV6_UNICAST,
	IPV6_MULTICAST,
	IP_UNKOWN_TYPE
} addr_type_t;

#if defined(MULTICAST_USE_IO_URING)
/* Stable io_uring UAPI opcode numbers; do not require newer enum names in UAPI headers. */
#define MC_IO_OP_POLL_ADD 6u
#define MC_IO_OP_SENDMSG 9u
#define MC_IO_OP_TIMEOUT 11u
#define MC_IO_OP_ASYNC_CANCEL 14u
#define MC_IO_OP_SEND 26u
#define MC_IO_OP_RECV 27u
/* Request kinds encoded in CQE user_data for cancel/retry bookkeeping. */
#define MC_URING_OP_SEND 1u
#define MC_URING_OP_POLL 2u
#define MC_URING_OP_RECV 3u
#define MC_URING_OP_TIMEOUT 4u
#define MC_URING_OP_CANCEL_POLL 6u
#define MC_URING_OP_CANCEL_RECV 7u
#define MC_URING_OP_CANCEL_TIMEOUT 8u
#define MC_URING_OP_CANCEL_SEND 5u
#define MC_URING_TAG(gen, op, slot) (((uint64_t) (gen) << 32) | ((uint64_t) (op) << 24) | ((uint64_t) (slot) & 0xffffu))
#define MC_URING_TAG_GEN(tag) ((uint32_t) ((tag) >> 32))
#define MC_URING_TAG_OP(tag) ((uint32_t) (((tag) >> 24) & 0xffu))
#define MC_URING_TAG_SLOT(tag) ((uint32_t) ((tag) & 0xffffu))
#define MC_URING_RECV_SLOTS 2
/* Bounded waits for synchronous event_handler sends.  The event handler holds
 * runtime_rwlock across sends, so an unresolved SENDMSG must never block
 * shutdown indefinitely. */
#define MC_URING_SEND_RETRY_LIMIT 8u
#define MC_URING_SEND_BUDGET_US 20000
#define MC_URING_SEND_CANCEL_US 10000

/* Explicit 16-byte __kernel_timespec-compatible layout; the C library
 * timespec type is only 8 bytes on some 32-bit ABIs without time64. */
struct mc_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};
typedef char mc_uring_timespec_size_assert[(sizeof(struct mc_uring_timespec) == 16) ? 1 : -1];

typedef struct {
	int fd;
	unsigned entries;
	unsigned *sq_head;
	unsigned *sq_tail;
	unsigned *sq_mask;
	unsigned *sq_array;
	struct io_uring_sqe *sqes;
	unsigned *cq_head;
	unsigned *cq_tail;
	unsigned *cq_mask;
	struct io_uring_cqe *cqes;
	void *sq_ring;
	void *cq_ring;
	void *sqes_mem;
	size_t sq_ring_sz;
	size_t cq_ring_sz;
	size_t sqes_mem_sz;
	unsigned sq_local_tail;
	unsigned sq_queued;
} mc_uring_t;

typedef struct {
	mc_uring_t ring;
	int initialized;
	int ready;
	int failed;
	int leaked;
	uint64_t serial;
} mc_send_ctx_t;

typedef struct {
	mc_uring_t ring;
	uint32_t generation;
	int fd[MC_URING_RECV_SLOTS];
	char *buf[MC_URING_RECV_SLOTS];
	int poll_armed[MC_URING_RECV_SLOTS];
	int recv_armed[MC_URING_RECV_SLOTS];
	int want_recv[MC_URING_RECV_SLOTS];
	int cancel_sent_poll[MC_URING_RECV_SLOTS];
	int cancel_sent_recv[MC_URING_RECV_SLOTS];
	int cancel_failed_poll[MC_URING_RECV_SLOTS];
	int cancel_failed_recv[MC_URING_RECV_SLOTS];
	int cancel_pending_poll[MC_URING_RECV_SLOTS];
	int cancel_pending_recv[MC_URING_RECV_SLOTS];
	uint64_t poll_tag[MC_URING_RECV_SLOTS];
	uint64_t recv_tag[MC_URING_RECV_SLOTS];
	int timeout_armed;
	int cancel_sent_timeout;
	int cancel_failed_timeout;
	int cancel_pending_timeout;
	uint64_t timeout_tag;
	uint32_t timeout_gen;
	struct mc_uring_timespec ts;
	int cancelling;
} mc_recv_ctx_t;
#endif

typedef struct {
	char *ipaddr;
	switch_sockaddr_t *sockaddr;
	addr_type_t addrtype;
#if defined(MULTICAST_USE_IO_URING)
	struct sockaddr_storage addr;
	socklen_t addrlen;
	int addr_valid;
#endif
} dst_sockaddr_t;

static struct {
	char *src_addr;
	char *src_addr6;
	char *dst_addrs;
	char *bindings;
	uint32_t key_count;
	switch_port_t port;
	int has_udp;
	int has_udp6;
	switch_sockaddr_t *src_sockaddr;
	switch_sockaddr_t *src_sockaddr6;
	switch_socket_t *udp_socket;
	switch_socket_t *udp_socket6;
	switch_hash_t *event_hash;
	uint8_t event_list[SWITCH_EVENT_ALL + 1];
	int running;
	int runtime_thread_has_to_finish;
	int runtime_processing;
	int num_dst_addrs;
	dst_sockaddr_t dst_sockaddrs[MAX_DST_HOSTS];
	uint8_t ttl;
	char *psk;
	switch_mutex_t *mutex;
	switch_mutex_t *send_mutex;
	switch_thread_rwlock_t *runtime_rwlock;
	switch_hash_t *peer_hash;
	uint8_t loopback;
	uint8_t loopback6;
	char configuration_md5[SWITCH_MD5_DIGEST_STRING_SIZE];
	int io_uring_enabled;
#if defined(MULTICAST_USE_IO_URING)
	int udp_fd;
	int udp6_fd;
	uint32_t io_uring_generation;
	mc_send_ctx_t send_uring;
#endif
} globals;

struct peer_status {
	switch_bool_t active;
	time_t lastseen;
};

#if defined(MULTICAST_USE_IO_URING)
static void mc_uring_destroy(mc_uring_t *r)
{
	if (!r) {
		return;
	}
	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
	if (r->sqes_mem) {
		munmap(r->sqes_mem, r->sqes_mem_sz);
		r->sqes_mem = NULL;
		r->sqes = NULL;
	}
	if (r->cq_ring && r->cq_ring != r->sq_ring) {
		munmap(r->cq_ring, r->cq_ring_sz);
	}
	if (r->sq_ring) {
		munmap(r->sq_ring, r->sq_ring_sz);
		r->sq_ring = NULL;
	}
	r->cq_ring = NULL;
}

static int mc_uring_init(mc_uring_t *r, unsigned entries)
{
	struct io_uring_params p;
	size_t sq_sz, cq_sz;
	int fd;

	memset(r, 0, sizeof(*r));
	r->fd = -1;
	memset(&p, 0, sizeof(p));
	fd = (int) syscall(__NR_io_uring_setup, entries, &p);
	if (fd < 0) {
		return -1;
	}
	r->fd = fd;
	r->entries = p.sq_entries;
	sq_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (cq_sz > sq_sz) {
			sq_sz = cq_sz;
		}
	}
	r->sq_ring_sz = sq_sz;
	r->cq_ring_sz = cq_sz;
	r->sq_ring = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
	if (r->sq_ring == MAP_FAILED) {
		r->sq_ring = NULL;
		goto fail;
	}
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		r->cq_ring = r->sq_ring;
	} else {
		r->cq_ring = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
		if (r->cq_ring == MAP_FAILED) {
			r->cq_ring = NULL;
			goto fail;
		}
	}
	r->sqes_mem_sz = (size_t) p.sq_entries * sizeof(struct io_uring_sqe);
	r->sqes_mem = mmap(NULL, r->sqes_mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
	if (r->sqes_mem == MAP_FAILED) {
		r->sqes_mem = NULL;
		goto fail;
	}
	r->sq_head = (unsigned *) ((char *) r->sq_ring + p.sq_off.head);
	r->sq_tail = (unsigned *) ((char *) r->sq_ring + p.sq_off.tail);
	r->sq_mask = (unsigned *) ((char *) r->sq_ring + p.sq_off.ring_mask);
	r->sq_array = (unsigned *) ((char *) r->sq_ring + p.sq_off.array);
	r->sqes = (struct io_uring_sqe *) r->sqes_mem;
	r->cq_head = (unsigned *) ((char *) r->cq_ring + p.cq_off.head);
	r->cq_tail = (unsigned *) ((char *) r->cq_ring + p.cq_off.tail);
	r->cq_mask = (unsigned *) ((char *) r->cq_ring + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *) ((char *) r->cq_ring + p.cq_off.cqes);
	return 0;
fail:
	mc_uring_destroy(r);
	return -1;
}

static struct io_uring_sqe *mc_uring_get_sqe(mc_uring_t *r)
{
	unsigned head, tail, idx;

	if (!r || r->fd < 0) {
		return NULL;
	}
	tail = r->sq_local_tail;
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (tail - head >= r->entries) {
		return NULL;
	}
	idx = tail & *r->sq_mask;
	memset(&r->sqes[idx], 0, sizeof(r->sqes[idx]));
	r->sq_array[idx] = idx;
	r->sq_local_tail = tail + 1;
	r->sq_queued++;
	return &r->sqes[idx];
}

/* The flags union member is aliased by rw_flags across kernel header
 * versions; avoid relying on newer names such as poll32_events, msg_flags
 * or timeout_flags that older UAPI headers do not provide. */
static void mc_uring_sqe_flags32(struct io_uring_sqe *sqe, uint32_t flags)
{
	sqe->rw_flags = (int32_t) flags;
}

static void mc_uring_sqe_zero_off_flags(struct io_uring_sqe *sqe)
{
	sqe->off = 0;
	mc_uring_sqe_flags32(sqe, 0);
}

static int mc_uring_submit_once(mc_uring_t *r, unsigned min_complete, unsigned flags)
{
	unsigned to_submit;
	unsigned sqh;
	int ret;

	if (!r || r->fd < 0) {
		return -1;
	}
	to_submit = r->sq_queued;
	if (to_submit) {
		__atomic_store_n(r->sq_tail, r->sq_local_tail, __ATOMIC_RELEASE);
	}
	if (!to_submit && !min_complete && !(flags & IORING_ENTER_GETEVENTS)) {
		return 0;
	}
	ret = (int) syscall(__NR_io_uring_enter, r->fd, to_submit, min_complete, flags, NULL, 0);
	sqh = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_local_tail >= sqh && r->sq_local_tail - sqh <= r->entries) {
		r->sq_queued = r->sq_local_tail - sqh;
	} else {
		r->sq_queued = 0;
	}
	return ret;
}

static int mc_uring_wait_complete(mc_uring_t *r)
{
	unsigned spins = 0;

	for (;;) {
		int ret = mc_uring_submit_once(r, 1, IORING_ENTER_GETEVENTS);
		if (ret >= 0) {
			return 0;
		}
		if ((errno == EINTR || errno == EAGAIN || errno == EBUSY) && ++spins < 100) {
			continue;
		}
		return -1;
	}
}

static int mc_uring_submit_retry(mc_uring_t *r, unsigned min_complete, unsigned flags)
{
	unsigned spins = 0;

	for (;;) {
		int ret = mc_uring_submit_once(r, min_complete, flags);
		if (ret >= 0) {
			return 0;
		}
		if ((errno == EINTR || errno == EAGAIN || errno == EBUSY) && ++spins < 100) {
			continue;
		}
		return -1;
	}
}

static int mc_uring_reap_one(mc_uring_t *r, struct io_uring_cqe *out)
{
	unsigned head, tail;

	if (!r || r->fd < 0) {
		return 0;
	}
	head = __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	if (head == tail) {
		return 0;
	}
	*out = r->cqes[head & *r->cq_mask];
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
	return 1;
}

static int mc_uring_has_cqe(mc_uring_t *r)
{
	if (!r || r->fd < 0) {
		return 0;
	}
	return __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE) != __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
}

/* Wait up to timeout_ms for a CQE without an unbounded io_uring_enter wait.
 * Returns 1 when the ring fd is readable, 0 on timeout, -1 on error. */
static int mc_uring_poll_wait(mc_uring_t *r, int timeout_ms)
{
	struct pollfd pfd;
	int ret;

	if (!r || r->fd < 0) {
		return -1;
	}
	memset(&pfd, 0, sizeof(pfd));
	pfd.fd = r->fd;
	pfd.events = POLLIN;
	do {
		ret = poll(&pfd, 1, timeout_ms < 0 ? 0 : timeout_ms);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		return -1;
	}
	if (ret == 0) {
		return 0;
	}
	if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
		return -1;
	}
	/* Flush any CQ overflow into the mapped ring without blocking. */
	if (mc_uring_submit_retry(r, 0, IORING_ENTER_GETEVENTS) < 0) {
		return -1;
	}
	return 1;
}

static int mc_send_ring_poisoned = 0;

static void mc_send_ctx_abort_leak(mc_send_ctx_t *ctx)
{
	if (!ctx) {
		return;
	}
	/* A submitted SENDMSG (and its heap request) may still be kernel-referenced.
	 * Never close/unmap the ring or free request storage in that case; leave
	 * the ring and pending request intentionally leaked and fall back to the
	 * traditional send path for future events. */
	ctx->ready = 0;
	ctx->failed = 1;
	ctx->leaked = 1;
	mc_send_ring_poisoned = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					  "multicast io_uring send aborted with an unresolved request; leaking ring and request buffers\n");
}

static void mc_send_ctx_destroy(mc_send_ctx_t *ctx)
{
	if (!ctx) {
		return;
	}
	if (ctx->leaked) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "multicast io_uring send ring left leaked after incomplete teardown\n");
		ctx->ready = 0;
		return;
	}
	if (ctx->initialized && ctx->ring.fd >= 0) {
		mc_uring_destroy(&ctx->ring);
	}
	ctx->initialized = 0;
	ctx->ready = 0;
	ctx->failed = 0;
}

static int mc_send_ctx_init(mc_send_ctx_t *ctx)
{
	if (mc_send_ring_poisoned) {
		return -1;
	}
	memset(ctx, 0, sizeof(*ctx));
	ctx->initialized = 1;
	if (mc_uring_init(&ctx->ring, 64) != 0) {
		return -1;
	}
	ctx->ready = 1;
	return 0;
}

static void mc_build_raw_dst(dst_sockaddr_t *dst)
{
	char ipbuf[INET6_ADDRSTRLEN + 1];
	int family;
	uint16_t port;

	if (!dst || !dst->sockaddr) {
		return;
	}
	dst->addr_valid = 0;
	memset(&dst->addr, 0, sizeof(dst->addr));
	family = switch_sockaddr_get_family(dst->sockaddr);
	port = switch_sockaddr_get_port(dst->sockaddr);
	ipbuf[0] = '\0';
	switch_get_addr(ipbuf, sizeof(ipbuf), dst->sockaddr);
	if (!ipbuf[0]) {
		return;
	}
	if (family == AF_INET) {
		struct sockaddr_in *sin = (struct sockaddr_in *) &dst->addr;
		if (inet_pton(AF_INET, ipbuf, &sin->sin_addr) == 1) {
			sin->sin_family = AF_INET;
			sin->sin_port = htons(port);
			dst->addrlen = sizeof(*sin);
			dst->addr_valid = 1;
		}
	} else if (family == AF_INET6) {
		struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *) &dst->addr;
		if (inet_pton(AF_INET6, ipbuf, &sin6->sin6_addr) == 1) {
			sin6->sin6_family = AF_INET6;
			sin6->sin6_port = htons(port);
			dst->addrlen = sizeof(*sin6);
			dst->addr_valid = 1;
		}
	}
}

/*
 * Synchronous io_uring SENDMSG for a single UDP datagram.
 * Returns 1 when io_uring handled the send (success, error or dropped after
 * bounded retry/cancel), 0 when no SQE was outstanding and the caller may
 * safely use the legacy path, and -1 when the ring was abandoned and the
 * caller must not fall back for this event.
 *
 * SENDMSG is prepared with MSG_DONTWAIT: EAGAIN is a CQE result we handle
 * with a small bounded backoff/drop budget, so an event_handler holding
 * runtime_rwlock can never block shutdown indefinitely.  Every wait is
 * bounded; a timeout issues ASYNC_CANCEL and reaps both the target and the
 * cancel CQEs.  If the request still cannot be confirmed complete, the ring
 * and heap request are intentionally leaked instead of being freed while
 * kernel-owned.
 */
typedef struct {
	struct msghdr msg;
	struct iovec iov;
	struct sockaddr_storage dst;
	socklen_t dstlen;
	char payload[];
} mc_send_req_t;

static int mc_send_uring_sendto(mc_send_ctx_t *ctx, int fd, const struct sockaddr *dst, socklen_t dstlen,
								const char *buf, size_t len)
{
	struct io_uring_cqe cqe;
	uint64_t tag = 0;
	uint64_t cancel_tag = 0;
	unsigned retries = 0;
	switch_time_t budget_deadline, wait_deadline;
	int cancel_sent = 0;
	int cancel_pending = 0;
	int got = 0;
	int res = 0;
	mc_send_req_t *req;
	struct io_uring_sqe *sqe;

	if (!ctx || !ctx->ready || ctx->failed || ctx->leaked || fd < 0 || !dst || !dstlen || !buf || !len) {
		return 0;
	}
	if (dstlen > (socklen_t) sizeof(struct sockaddr_storage)) {
		return 0;
	}
	req = (mc_send_req_t *) malloc(sizeof(*req) + len);
	if (!req) {
		return 0;
	}
	memset(req, 0, sizeof(*req));
	memcpy(&req->dst, dst, dstlen);
	req->dstlen = dstlen;
	req->msg.msg_name = &req->dst;
	req->msg.msg_namelen = dstlen;
	req->msg.msg_iov = &req->iov;
	req->msg.msg_iovlen = 1;
	req->iov.iov_base = req->payload;
	req->iov.iov_len = len;
	memcpy(req->payload, buf, len);

	budget_deadline = switch_micro_time_now() + MC_URING_SEND_BUDGET_US;

	for (;;) {
		if (!got && !cancel_sent) {
			sqe = mc_uring_get_sqe(&ctx->ring);
			if (!sqe) {
				if (ctx->ring.sq_queued && mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
					/* Queued SQEs may still reference req: leak it with the ring. */
					mc_send_ctx_abort_leak(ctx);
					return -1;
				}
				sqe = mc_uring_get_sqe(&ctx->ring);
				if (!sqe) {
					if (ctx->ring.sq_queued) {
						mc_send_ctx_abort_leak(ctx);
						return -1;
					}
					free(req);
					return 0;
				}
			}
			tag = MC_URING_TAG((uint32_t) ++ctx->serial, MC_URING_OP_SEND, 0);
			sqe->opcode = MC_IO_OP_SENDMSG;
			sqe->fd = fd;
			sqe->addr = (unsigned long) &req->msg;
			sqe->len = 1;
			mc_uring_sqe_flags32(sqe, MSG_DONTWAIT);
			sqe->user_data = tag;
			if (mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
				/* SQ tail was published; the kernel may now own the request. */
				mc_send_ctx_abort_leak(ctx);
				return -1;
			}
		}

		wait_deadline = budget_deadline;
		if (cancel_sent && switch_micro_time_now() + MC_URING_SEND_CANCEL_US > wait_deadline) {
			wait_deadline = switch_micro_time_now() + MC_URING_SEND_CANCEL_US;
		}

		for (;;) {
			while (mc_uring_reap_one(&ctx->ring, &cqe)) {
				uint32_t op = MC_URING_TAG_OP(cqe.user_data);
				if (cqe.user_data == tag) {
					res = cqe.res;
					got = 1;
				} else if (op == MC_URING_OP_CANCEL_SEND && cqe.user_data == cancel_tag) {
					if (cancel_pending > 0) {
						cancel_pending--;
					}
				}
			}
			if (got && cancel_pending == 0) {
				break;
			}
			{
				switch_time_t now = switch_micro_time_now();
				int wait_ms;
				int wrc;

				if (now >= wait_deadline) {
					if (!got && !cancel_sent) {
						sqe = mc_uring_get_sqe(&ctx->ring);
						if (!sqe) {
							mc_send_ctx_abort_leak(ctx);
							return -1;
						}
						cancel_tag = MC_URING_TAG((uint32_t) ++ctx->serial, MC_URING_OP_CANCEL_SEND, 0);
						sqe->opcode = MC_IO_OP_ASYNC_CANCEL;
						sqe->fd = -1;
						sqe->addr = tag;
						sqe->user_data = cancel_tag;
						mc_uring_sqe_zero_off_flags(sqe);
						if (mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
							mc_send_ctx_abort_leak(ctx);
							return -1;
						}
						cancel_sent = 1;
						cancel_pending++;
						wait_deadline = switch_micro_time_now() + MC_URING_SEND_CANCEL_US;
						continue;
					}
					/* Request (or its cancel) did not complete within the bound. */
					mc_send_ctx_abort_leak(ctx);
					return -1;
				}
				wait_ms = (int) ((wait_deadline - now + 999) / 1000);
				if (wait_ms > 50) {
					wait_ms = 50;
				}
				wrc = mc_uring_poll_wait(&ctx->ring, wait_ms < 1 ? 1 : wait_ms);
				if (wrc < 0) {
					mc_send_ctx_abort_leak(ctx);
					return -1;
				}
			}
		}

		if (cancel_sent) {
			/* The request was canceled by our bounded wait; drop the datagram. */
			if (res == -ECANCELED) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "multicast io_uring send canceled after bounded wait, dropping\n");
				free(req);
				return 1;
			}
		}
		if (res == (int) len) {
			free(req);
			return 1;
		}
		if (res == -EINTR || res == -EAGAIN || res == -EWOULDBLOCK) {
			if (cancel_sent || ++retries > MC_URING_SEND_RETRY_LIMIT || switch_micro_time_now() >= budget_deadline) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "multicast io_uring send retry limit reached, dropping\n");
				free(req);
				return 1;
			}
			/* Bounded backoff before the next nonblocking attempt. */
			switch_yield(1000);
			got = 0;
			res = 0;
			continue;
		}
		if (res > 0) {
			/* UDP datagrams are atomic; never resend the remainder as a second datagram. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "multicast io_uring short UDP send (%d of %d bytes)\n", res, (int) len);
			free(req);
			return 1;
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "multicast io_uring send failed: %s\n", strerror(-res));
		if (res == -EINVAL || res == -EOPNOTSUPP || res == -ENOSYS ||
			res == -EPERM || res == -EACCES) {
			/* Opcode/feature unsupported on this kernel; no request remains in flight. */
			ctx->ready = 0;
			ctx->failed = 1;
		}
		free(req);
		return 0;
	}
}
#endif /* MULTICAST_USE_IO_URING */

SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_global_src_addr, globals.src_addr);
SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_global_src_addr6, globals.src_addr6);
SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_global_dst_addrs, globals.dst_addrs);
SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_global_bindings, globals.bindings);
#ifdef HAVE_OPENSSL
SWITCH_DECLARE_GLOBAL_STRING_FUNC(set_global_psk, globals.psk);
#endif
#define CONF_FILE "event_multicast.conf"
#define MULTICAST_EVENT "multicast::event"
#define MULTICAST_PEERUP "multicast::peerup"
#define MULTICAST_PEERDOWN "multicast::peerdown"

static switch_xml_t open_config_file(const char *file_path, switch_xml_t *cfg, char *md5) {
	char *configText;
	switch_xml_t xml;

	if (!(xml = switch_xml_open_cfg(CONF_FILE, cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of %s failed\n", CONF_FILE);
	} else if (*cfg) {
		configText = switch_xml_toxml(*cfg, SWITCH_FALSE);
		switch_md5_string(md5, configText, strlen(configText));
		switch_safe_free(configText);
	} else {
		switch_xml_free(xml);
		xml = NULL;
	}

	return xml;
}

/* Strict io-uring toggle parser shared by XML and environment settings.
 * Returns 1 if value is a recognised true/false token, 0 otherwise. */
static int mc_parse_io_uring_toggle(const char *value, int *enabled)
{
	if (!value || !*value || !enabled) {
		return 0;
	}
	if (!strcasecmp(value, "1") || !strcasecmp(value, "true") ||
		!strcasecmp(value, "yes") || !strcasecmp(value, "on")) {
		*enabled = 1;
		return 1;
	}
	if (!strcasecmp(value, "0") || !strcasecmp(value, "false") ||
		!strcasecmp(value, "no") || !strcasecmp(value, "off")) {
		*enabled = 0;
		return 1;
	}
	return 0;
}

static switch_status_t load_config(switch_xml_t input_cfg)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_xml_t cfg, xml = NULL, settings, param;
	char *next, *cur;
	uint32_t count = 0;
	uint8_t custom = 0;

	globals.ttl = 1;
	globals.key_count = 0;
	globals.loopback = 0;
	globals.port = 0;
	globals.num_dst_addrs = 0;
	globals.io_uring_enabled = 0;

	if (input_cfg) {
		cfg = input_cfg;
	} else {
		if (!(xml = open_config_file(CONF_FILE, &cfg, globals.configuration_md5))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of %s failed\n", CONF_FILE);
			return SWITCH_STATUS_TERM;
		}
	}

	if ((settings = switch_xml_child(cfg, "settings"))) {

		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			char *var = (char *) switch_xml_attr_soft(param, "name");
			char *val = (char *) switch_xml_attr_soft(param, "value");
			char *val_no_whitespace = switch_strip_whitespace(val);

			if (!strcasecmp(var, "address")) {
				set_global_dst_addrs(val_no_whitespace);
			} else if (!strcasecmp(var, "source_address")) {
				set_global_src_addr(val_no_whitespace);
			} else if (!strcasecmp(var, "source_address_ipv6")) {
				set_global_src_addr6(val_no_whitespace);
			} else if (!strcasecmp(var, "bindings")) {
				set_global_bindings(val);
			} else if (!strcasecmp(var, "port")) {
				globals.port = (switch_port_t) atoi(val);
			} else if (!strcasecmp(var, "psk")) {
#ifdef HAVE_OPENSSL
				set_global_psk(val);
#else
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Cannot use pre shared key encryption without OpenSSL support\n");
#endif
			} else if (!strcasecmp(var, "ttl")) {
				int ttl = atoi(val);
				if ((ttl && ttl <= 255) || !strcmp(val, "0")) {
					globals.ttl = (uint8_t) ttl;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Invalid ttl '%s' specified, using default of 1\n", val);
				}
			} else if (!strcasecmp(var, "loopback")) {
				globals.loopback = switch_true(val);
			} else if (!strcasecmp(var, "io-uring")) {
				int enabled = 0;
				if (mc_parse_io_uring_toggle(val, &enabled)) {
					globals.io_uring_enabled = enabled;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									  "Invalid io-uring value '%s' specified, keeping default off\n", val);
				}
			}

			switch_safe_free(val_no_whitespace);
		}
	}

	switch_xml_free(xml);


	if (globals.bindings) {

		for (cur = globals.bindings; cur; count++) {
			switch_event_types_t type;

			if ((next = strchr(cur, ' '))) {
				*next++ = '\0';
			}

			if (custom) {
				switch_core_hash_insert(globals.event_hash, cur, MARKER);
			} else if (switch_name_event(cur, &type) == SWITCH_STATUS_SUCCESS) {
				globals.key_count++;
				if (type == SWITCH_EVENT_ALL) {
					uint32_t x = 0;
					for (x = 0; x < SWITCH_EVENT_ALL; x++) {
						globals.event_list[x] = 0;
					}
				}
				if (type <= SWITCH_EVENT_ALL) {
					globals.event_list[type] = 1;
				}
				if (type == SWITCH_EVENT_CUSTOM) {
					custom++;
				}
			}

			cur = next;
		}
	}

	if (zstr(globals.src_addr)) {
		set_global_src_addr("0.0.0.0");
	}

	if (zstr(globals.src_addr6)) {
		set_global_src_addr6("::");
	}

	{
		const char *env = getenv(MULTICAST_IO_URING_ENV);
		if (env && *env) {
			int enabled = 0;
			if (mc_parse_io_uring_toggle(env, &enabled)) {
				globals.io_uring_enabled = enabled;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "Invalid %s value '%s' specified, keeping XML/default setting\n",
								  MULTICAST_IO_URING_ENV, env);
			}
		}
	}
#if defined(MULTICAST_USE_IO_URING)
	if (globals.io_uring_enabled) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "event_multicast io_uring UDP path enabled\n");
	}
#else
	if (globals.io_uring_enabled) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring requested but not available on this platform; using traditional UDP path\n");
	}
#endif

	if (!globals.key_count) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "No Event Bindings\n");
	}

	return status;
}

static void cleanup()
{
#if defined(MULTICAST_USE_IO_URING)
	/* Serialized with event_handler sends via runtime_rwlock + send_mutex.
	 * If the send ring was already abandoned with an unresolved request it is
	 * intentionally left leaked instead of being unmapped. */
	if (globals.send_mutex) {
		switch_mutex_lock(globals.send_mutex);
	}
	mc_send_ctx_destroy(&globals.send_uring);
	if (globals.send_mutex) {
		switch_mutex_unlock(globals.send_mutex);
	}
	globals.udp_fd = -1;
	globals.udp6_fd = -1;
	globals.io_uring_generation++;
	if (!globals.io_uring_generation) {
		globals.io_uring_generation = 1;
	}
#endif
	/* Clean up sockets */
	if (globals.udp_socket) {
		switch_socket_shutdown(globals.udp_socket, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(globals.udp_socket);
		globals.udp_socket = NULL;
	}

	if (globals.udp_socket6) {
		switch_socket_shutdown(globals.udp_socket6, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(globals.udp_socket6);
		globals.udp_socket6 = NULL;
	}

	if (globals.event_hash) {
		switch_core_hash_destroy(&globals.event_hash);
	}

	if (globals.peer_hash) {
		switch_core_hash_destroy(&globals.peer_hash);
	}

	switch_safe_free(globals.src_addr);
	switch_safe_free(globals.src_addr6);
	switch_safe_free(globals.dst_addrs);
	switch_safe_free(globals.bindings);
	switch_safe_free(globals.psk);

	memset(globals.event_list, 0, SWITCH_EVENT_ALL + 1);
}

static switch_status_t initialize_sockets(switch_xml_t input_cfg)
{
	switch_status_t status;
	int i, dst_host_count = 0;
	char *dst_hosts[MAX_DST_HOSTS] = { 0 };
	switch_sockaddr_t *local_ip_sockaddr;
	switch_sockaddr_t *local_ip6_sockaddr;

	switch_core_hash_init(&globals.event_hash);
	switch_core_hash_init(&globals.peer_hash);

	if (load_config(input_cfg) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot Configure\n");
		switch_goto_status(SWITCH_STATUS_TERM, fail);
	}

	/* to attempt to avoid unicasting to ourself we need to know our IP address */
	switch_sockaddr_info_get(&local_ip_sockaddr, switch_core_get_variable("local_ip_v4"), SWITCH_INET, globals.port, 0, module_pool);
	switch_sockaddr_info_get(&local_ip6_sockaddr, switch_core_get_variable("local_ip_v6"), SWITCH_INET6, globals.port, 0, module_pool);

	/* set up the destination sockaddrs */
	dst_host_count = switch_separate_string(globals.dst_addrs, ',', dst_hosts, MAX_DST_HOSTS);
	for (i = 0; i < dst_host_count; i++) {
		char *ip_addr_groups[8] = { 0 };
		char *host_string;
		char ipv6_first_octet[3];

		if (globals.num_dst_addrs >= MAX_DST_HOSTS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot add destination address: %s, exceeded maximum of %d\n", dst_hosts[i], MAX_DST_HOSTS);
			continue;
		}

		memset(&globals.dst_sockaddrs[globals.num_dst_addrs], 0, sizeof(dst_sockaddr_t));

		if (switch_sockaddr_info_get(&globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr, dst_hosts[i], SWITCH_UNSPEC, globals.port, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot find address: %s\n", dst_hosts[i]);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* best effort attempt to avoid unicasting to ourself */
		if (switch_cmp_addr(globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr, local_ip_sockaddr, SWITCH_FALSE) || switch_cmp_addr(globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr, local_ip6_sockaddr, SWITCH_FALSE)) {
			/* this address is on this box, cancel the destination sockaddr setup and move on to the next address */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Local IP, not adding as peer: %s\n", dst_hosts[i]);
			globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr = NULL;
			globals.dst_sockaddrs[globals.num_dst_addrs].ipaddr = NULL;
			continue;
		}

		/* flag this address with the address type */
		host_string = strdup(dst_hosts[i]);

		if (switch_sockaddr_get_family(globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr) == SWITCH_INET) {
			globals.has_udp = 1;
			switch_separate_string(host_string, '.', ip_addr_groups, sizeof(ip_addr_groups) / sizeof(ip_addr_groups[0]));

			/* IPv4 multicast addresses start with numbers between 224 & 239 inclusive */
			if (switch_safe_atoi(ip_addr_groups[0], 0) >= 224 && switch_safe_atoi(ip_addr_groups[0], 0) <= 239) {
				globals.dst_sockaddrs[globals.num_dst_addrs].addrtype = IPV4_MULTICAST;
			} else {
				globals.dst_sockaddrs[globals.num_dst_addrs].addrtype = IPV4_UNICAST;
			}
		} else if (switch_sockaddr_get_family(globals.dst_sockaddrs[globals.num_dst_addrs].sockaddr) == SWITCH_INET6) {
			globals.has_udp6 = 1;
			switch_separate_string(host_string, ':', ip_addr_groups, 8);

			/* IPv6 multicast addresses have FF as the first octet */
			memcpy(ipv6_first_octet, ip_addr_groups[0], 2);
			ipv6_first_octet[2] = '\0';
			if (strcasecmp(ipv6_first_octet, "FF") == 0) {
				globals.dst_sockaddrs[globals.num_dst_addrs].addrtype = IPV6_MULTICAST;
			} else {
				globals.dst_sockaddrs[globals.num_dst_addrs].addrtype = IPV6_UNICAST;
			}
		} else {
			globals.dst_sockaddrs[globals.num_dst_addrs].addrtype = IP_UNKOWN_TYPE;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unkown address family for peer: %s\n", dst_hosts[i]);
		}

#if defined(MULTICAST_USE_IO_URING)
		mc_build_raw_dst(&globals.dst_sockaddrs[globals.num_dst_addrs]);
#endif

		/* store this address in our list of peers */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Added %s peer: %s", addr_type_names[globals.dst_sockaddrs[globals.num_dst_addrs].addrtype], dst_hosts[i]);
		globals.dst_sockaddrs[globals.num_dst_addrs].ipaddr = switch_core_strdup(module_pool, dst_hosts[i]);
		globals.num_dst_addrs++;
		switch_safe_free(host_string);
	}

	/* create IPv4 source socket */
	if (globals.has_udp == 1) {
		/* create IPv4 listen sockaddr*/
		if (switch_sockaddr_info_get(&globals.src_sockaddr, globals.src_addr, SWITCH_INET, globals.port, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot set IPv4 source address: %s\n", globals.src_addr);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* create IPv4 socket */
		if (switch_socket_create(&globals.udp_socket, AF_INET, SOCK_DGRAM, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to create IPv4 Socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		if (switch_socket_opt_set(globals.udp_socket, SWITCH_SO_REUSEADDR, 1) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "IPv4 unable to resue socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		if (switch_socket_opt_set(globals.udp_socket, SWITCH_SO_NONBLOCK, TRUE) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "IPv4 unable to set nonblocking mode on socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* no harm in doing this even without multicast destinations */
		if (switch_mcast_hops(globals.udp_socket, globals.ttl) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to set IPv4 multicast ttl to '%d'\n", globals.ttl);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		if (switch_mcast_loopback(globals.udp_socket, globals.loopback) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to set IPv4 multicast loopback to '%d'\n", globals.loopback);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}
		/* start listening on this IPv4 socket */
		if (switch_socket_bind(globals.udp_socket, globals.src_sockaddr) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to bind IPv4 Socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "IPv4 source set to: %s\n", globals.src_addr);
		}
	}

	/* create IPv6 source socket */
	if (globals.has_udp6 == 1) {
		/* create IPv6 listen sockaddr */
		if (switch_sockaddr_info_get(&globals.src_sockaddr6, globals.src_addr6, SWITCH_INET6, globals.port, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot set IPv6 source address: %s\n", globals.src_addr6);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* create IPv6 socket */
		if (switch_socket_create(&globals.udp_socket6, AF_INET6, SOCK_DGRAM, 0, module_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to create IPv6 Socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		if (switch_socket_opt_set(globals.udp_socket6, SWITCH_SO_REUSEADDR, 1) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "IPv6 unable to reuse socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		if (switch_socket_opt_set(globals.udp_socket6, SWITCH_SO_NONBLOCK, TRUE) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "IPv6 unable to set nonblocking mode on socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* no harm in doing this even without multicast destinations */
		/* Bug in APR < v1.2.13, cannot set TTL on IPv6 multicast sockets */
		/*
		   if (switch_mcast_hops(globals.udp_socket6, globals.ttl) != SWITCH_STATUS_SUCCESS) {
		   switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to set IPv6 multicast ttl to '%d'\n", globals.ttl);
		   switch_goto_status(SWITCH_STATUS_TERM, fail);
		   }
		   */

		if (switch_mcast_loopback(globals.udp_socket6, globals.loopback6) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to set IPv6 multicast loopback to '%d'\n", globals.loopback6);
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		}

		/* start listening on this IPv6 socket */
		if (switch_socket_bind(globals.udp_socket6, globals.src_sockaddr6) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to bind IPv6 Socket\n");
			switch_goto_status(SWITCH_STATUS_TERM, fail);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "IPv6 source set to: %s\n", globals.src_addr6);
		}
	}

	/* join multicast destinations */
	for (i = 0; i < globals.num_dst_addrs; i++) {
		if (globals.dst_sockaddrs[i].addrtype == IPV4_MULTICAST) {
			if (switch_mcast_join(globals.udp_socket, globals.dst_sockaddrs[i].sockaddr, NULL, NULL) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Multicast Error\n");
				switch_goto_status(SWITCH_STATUS_TERM, fail);
			}
		}

		if (globals.dst_sockaddrs[i].addrtype == IPV6_MULTICAST) {
			if (switch_mcast_join(globals.udp_socket6, globals.dst_sockaddrs[i].sockaddr, NULL, NULL) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Multicast Error\n");
				switch_goto_status(SWITCH_STATUS_TERM, fail);
			}
		}
	}

#if defined(MULTICAST_USE_IO_URING)
	{
		switch_os_socket_t os_sock = -1;

		globals.udp_fd = -1;
		globals.udp6_fd = -1;
		if (globals.has_udp && globals.udp_socket &&
			switch_os_sock_get(&os_sock, globals.udp_socket) == SWITCH_STATUS_SUCCESS) {
			globals.udp_fd = (int) os_sock;
		}
		if (globals.has_udp6 && globals.udp_socket6 &&
			switch_os_sock_get(&os_sock, globals.udp_socket6) == SWITCH_STATUS_SUCCESS) {
			globals.udp6_fd = (int) os_sock;
		}
		if (globals.io_uring_enabled) {
			if (mc_send_ctx_init(&globals.send_uring) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring send ring unavailable, using traditional UDP send\n");
			}
		}
		globals.io_uring_generation++;
		if (globals.io_uring_generation == 0) {
			globals.io_uring_generation = 1;
		}
	}
#endif

	/* indicate that the module should continue to be loaded */
	return SWITCH_STATUS_SUCCESS;

fail:
	cleanup();

	return status;
}

static void event_handler(switch_event_t *event)
{
	uint8_t send = 0;

	if (globals.running != 1) {
		return;
	}

	if (event->subclass_name && (!strcmp(event->subclass_name, MULTICAST_EVENT) ||
				!strcmp(event->subclass_name, MULTICAST_PEERUP) || !strcmp(event->subclass_name, MULTICAST_PEERDOWN))) {
		char *event_name, *sender;
		if ((event_name = switch_event_get_header(event, "orig-event-name")) &&
				!strcasecmp(event_name, "HEARTBEAT") && (sender = switch_event_get_header(event, "orig-multicast-sender"))) {
			struct peer_status *p;
			time_t now = switch_epoch_time_now(NULL);

			if (!(p = switch_core_hash_find(globals.peer_hash, sender))) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Host %s not already in hash\n", sender);
				p = switch_core_alloc(module_pool, sizeof(struct peer_status));
				p->active = SWITCH_FALSE;
				p->lastseen = 0;
				/*} else { */
				/*switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Host %s last seen %d seconds ago\n", sender, now - p->lastseen); */
			}

			if (!p->active) {
				switch_event_t *local_event;
				if (switch_event_create_subclass(&local_event, SWITCH_EVENT_CUSTOM, MULTICAST_PEERUP) == SWITCH_STATUS_SUCCESS) {
					char lastseen[21];
					switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, "Peer", sender);
					if (p->lastseen) {
						switch_snprintf(lastseen, sizeof(lastseen), "%d", (int) p->lastseen);
					} else {
						switch_snprintf(lastseen, sizeof(lastseen), "%s", "Never");
					}
					switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, "Lastseen", lastseen);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Peer %s has come up; last seen: %s\n", sender, lastseen);

					switch_event_fire(&local_event);
				}
			}
			p->active = SWITCH_TRUE;
			p->lastseen = now;

			switch_core_hash_insert(globals.peer_hash, sender, p);
		}

		/* ignore our own events to avoid ping pong */
		return;
	}

	if (event->event_id == SWITCH_EVENT_RELOADXML) {
		switch_bool_t config_changed = SWITCH_FALSE;
		char tempMD5[SWITCH_MD5_DIGEST_STRING_SIZE];
		switch_xml_t xml, cfg;

		if (!(xml = open_config_file(CONF_FILE, &cfg, tempMD5))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of %s failed\n", CONF_FILE);
			return;
		}

		switch_mutex_lock(globals.mutex);

		config_changed = strcmp(globals.configuration_md5, tempMD5) ? SWITCH_TRUE : SWITCH_FALSE;
		/* If the config has changed, reload the configuration */
		if (config_changed) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Configuration changed, reloading\n");
			switch_thread_rwlock_wrlock(globals.runtime_rwlock);

			cleanup();

			/* Re-initialize the module */
			if (initialize_sockets(cfg) != SWITCH_STATUS_SUCCESS) {
				globals.runtime_processing = 0;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Unable to reinitialize sockets.\n");
				/* Invalidate current configuration md5 */
				switch_md5_string(globals.configuration_md5, "", strlen(""));
			} else {
				switch_md5_string(globals.configuration_md5, tempMD5, strlen(tempMD5));
				globals.runtime_processing = 1;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Reloaded\n");
			}

			switch_thread_rwlock_unlock(globals.runtime_rwlock);
		}

		switch_mutex_unlock(globals.mutex);
		switch_xml_free(xml);
	}

	if (event->event_id == SWITCH_EVENT_HEARTBEAT) {
		switch_hash_index_t *cur;
		switch_ssize_t keylen;
		const void *key;
		void *value;
		time_t now = switch_epoch_time_now(NULL);
		struct peer_status *last;
		char *host;

		for (cur = switch_core_hash_first(globals.peer_hash); cur; cur = switch_core_hash_next(&cur)) {
			switch_core_hash_this(cur, &key, &keylen, &value);
			host = (char *) key;
			last = (struct peer_status *) value;
			if (last->active && (now - (last->lastseen)) > 60) {
				switch_event_t *local_event;

				last->active = SWITCH_FALSE;
				if (switch_event_create_subclass(&local_event, SWITCH_EVENT_CUSTOM, MULTICAST_PEERDOWN) == SWITCH_STATUS_SUCCESS) {
					char lastseen[21];
					switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, "Peer", host);
					switch_snprintf(lastseen, sizeof(lastseen), "%d", (int) last->lastseen);
					switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, "Lastseen", lastseen);
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Peer %s has gone down; last seen: %s\n", host, lastseen);

					switch_event_fire(&local_event);
				}
			}
		}
	}

	switch_mutex_lock(globals.mutex);
	if (globals.event_list[(uint8_t) SWITCH_EVENT_ALL]) {
		send = 1;
	} else if ((globals.event_list[(uint8_t) event->event_id])) {
		if (event->event_id != SWITCH_EVENT_CUSTOM || (event->subclass_name && switch_core_hash_find(globals.event_hash, event->subclass_name))) {
			send = 1;
		}
	}
	switch_mutex_unlock(globals.mutex);

	if (send) {
		char *packet;

		if (event->event_id == SWITCH_EVENT_LOG) {
			return;
		}
		/* Prevent reload/shutdown cleanup from replacing sockets or freeing
		 * the send ring while this thread is sending. */
		switch_thread_rwlock_rdlock(globals.runtime_rwlock);
		if (globals.running != 1) {
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			return;
		}
		switch (event->event_id) {
			case SWITCH_EVENT_LOG:
				switch_thread_rwlock_unlock(globals.runtime_rwlock);
				return;
			default:
				switch_event_add_header_string(event, SWITCH_STACK_BOTTOM, "Multicast-Sender", switch_core_get_switchname());
				if (switch_event_serialize(event, &packet, SWITCH_TRUE) == SWITCH_STATUS_SUCCESS) {
					size_t len;
					char *buf;
					int i;

#ifdef HAVE_OPENSSL
					int outlen, tmplen;
#if OPENSSL_VERSION_NUMBER >= 0x10100000
					EVP_CIPHER_CTX *ctx;
#else
					EVP_CIPHER_CTX ctx;
#endif
					char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
					switch_uuid_t uuid;

					switch_uuid_get(&uuid);
					switch_uuid_format(uuid_str, &uuid);
					len = strlen(packet) + SWITCH_UUID_FORMATTED_LENGTH + EVP_MAX_IV_LENGTH + strlen((char *) MAGIC);
#else
					len = strlen(packet) + strlen((char *) MAGIC);
#endif
					buf = malloc(len + 1);
					switch_assert(buf);
					memset(buf, 0, len + 1);

#ifdef HAVE_OPENSSL
					if (globals.psk) {
						switch_copy_string(buf, uuid_str, SWITCH_UUID_FORMATTED_LENGTH);

#if OPENSSL_VERSION_NUMBER >= 0x10100000
						ctx = EVP_CIPHER_CTX_new();
						EVP_EncryptInit(ctx, EVP_bf_cbc(), NULL, NULL);
						EVP_CIPHER_CTX_set_key_length(ctx, strlen(globals.psk));
						EVP_EncryptInit(ctx, NULL, (unsigned char *) globals.psk, (unsigned char *) uuid_str);
						EVP_EncryptUpdate(ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH,
								&outlen, (unsigned char *) packet, (int) strlen(packet));
						EVP_EncryptUpdate(ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH + outlen,
								&tmplen, (unsigned char *) MAGIC, (int) strlen((char *) MAGIC));
						outlen += tmplen;
						EVP_EncryptFinal(ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH + outlen, &tmplen);
						EVP_CIPHER_CTX_free(ctx);
#else
						EVP_CIPHER_CTX_init(&ctx);
						EVP_EncryptInit(&ctx, EVP_bf_cbc(), NULL, NULL);
						EVP_CIPHER_CTX_set_key_length(&ctx, strlen(globals.psk));
						EVP_EncryptInit(&ctx, NULL, (unsigned char *) globals.psk, (unsigned char *) uuid_str);
						EVP_EncryptUpdate(&ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH,
								&outlen, (unsigned char *) packet, (int) strlen(packet));
						EVP_EncryptUpdate(&ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH + outlen,
								&tmplen, (unsigned char *) MAGIC, (int) strlen((char *) MAGIC));
						outlen += tmplen;
						EVP_EncryptFinal(&ctx, (unsigned char *) buf + SWITCH_UUID_FORMATTED_LENGTH + outlen, &tmplen);
						EVP_CIPHER_CTX_cleanup(&ctx);
#endif
						outlen += tmplen;
						len = (size_t) outlen + SWITCH_UUID_FORMATTED_LENGTH;
						*(buf + SWITCH_UUID_FORMATTED_LENGTH + outlen) = '\0';
					} else {
#endif
						switch_copy_string(buf, packet, len);
						switch_copy_string(buf + strlen(packet), (char *) MAGIC, strlen((char *) MAGIC) + 1);
#ifdef HAVE_OPENSSL
					}
#endif

					{
						size_t send_len = len;

						for (i = 0; i < globals.num_dst_addrs; i++) {
							/* Send to IPv4 */
							if (globals.dst_sockaddrs[i].addrtype == IPV4_UNICAST || globals.dst_sockaddrs[i].addrtype == IPV4_MULTICAST) {
#if defined(MULTICAST_USE_IO_URING)
								if (globals.io_uring_enabled && globals.send_uring.leaked) {
									/* A kernel-owned SENDMSG may still emit on this socket;
									 * drop instead of mixing a legacy send on the same fd. */
									continue;
								}
								if (globals.io_uring_enabled && globals.send_uring.ready && globals.dst_sockaddrs[i].addr_valid) {
									int rc;
									switch_mutex_lock(globals.send_mutex);
									rc = mc_send_uring_sendto(&globals.send_uring, globals.udp_fd,
															  (const struct sockaddr *) &globals.dst_sockaddrs[i].addr,
															  globals.dst_sockaddrs[i].addrlen, buf, send_len);
									switch_mutex_unlock(globals.send_mutex);
									if (rc != 0) {
										continue;
									}
								}
#endif
								{
									switch_size_t send_size = (switch_size_t) send_len;
									switch_socket_sendto(globals.udp_socket, globals.dst_sockaddrs[i].sockaddr, 0, buf, &send_size);
								}
							}

							/* Send to IPv6 */
							if (globals.dst_sockaddrs[i].addrtype == IPV6_UNICAST || globals.dst_sockaddrs[i].addrtype == IPV6_MULTICAST) {
								switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Sending message to IPv6: %s\n", globals.dst_sockaddrs[i].ipaddr);
#if defined(MULTICAST_USE_IO_URING)
								if (globals.io_uring_enabled && globals.send_uring.leaked) {
									/* Drop while a leaked SENDMSG may still be kernel-owned. */
									continue;
								}
								if (globals.io_uring_enabled && globals.send_uring.ready && globals.dst_sockaddrs[i].addr_valid) {
									int rc;
									switch_mutex_lock(globals.send_mutex);
									rc = mc_send_uring_sendto(&globals.send_uring, globals.udp6_fd,
															  (const struct sockaddr *) &globals.dst_sockaddrs[i].addr,
															  globals.dst_sockaddrs[i].addrlen, buf, send_len);
									switch_mutex_unlock(globals.send_mutex);
									if (rc != 0) {
										continue;
									}
								}
#endif
								{
									switch_size_t send_size = (switch_size_t) send_len;
									switch_socket_sendto(globals.udp_socket6, globals.dst_sockaddrs[i].sockaddr, 0, buf, &send_size);
								}
							}
						}
					}

					switch_safe_free(packet);
					switch_safe_free(buf);
				}
				break;
		}
		switch_thread_rwlock_unlock(globals.runtime_rwlock);
	}
	return;
}

static switch_status_t process_packet(char* packet, size_t len)
{
	char *m;
	switch_event_t *local_event;

#ifdef HAVE_OPENSSL
	if (globals.psk) {
		char uuid_str[SWITCH_UUID_FORMATTED_LENGTH + 1];
		char *tmp;
		int outl, tmplen;
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
		EVP_CIPHER_CTX *ctx;
#else
		EVP_CIPHER_CTX ctx;
#endif

		len -= SWITCH_UUID_FORMATTED_LENGTH;

		tmp = malloc(len);

		memset(tmp, 0, len);

		switch_copy_string(uuid_str, packet, SWITCH_UUID_FORMATTED_LENGTH);
		packet += SWITCH_UUID_FORMATTED_LENGTH;

#if OPENSSL_VERSION_NUMBER >= 0x10100000L
		ctx = EVP_CIPHER_CTX_new();
		EVP_DecryptInit(ctx, EVP_bf_cbc(), NULL, NULL);
		EVP_CIPHER_CTX_set_key_length(ctx, strlen(globals.psk));
		EVP_DecryptInit(ctx, NULL, (unsigned char *)globals.psk, (unsigned char *)uuid_str);
		EVP_DecryptUpdate(ctx, (unsigned char *)tmp, &outl, (unsigned char *)packet, (int)len);
		EVP_DecryptFinal(ctx, (unsigned char *)tmp + outl, &tmplen);
		EVP_CIPHER_CTX_free(ctx);
#else
		EVP_CIPHER_CTX_init(&ctx);
		EVP_DecryptInit(&ctx, EVP_bf_cbc(), NULL, NULL);
		EVP_CIPHER_CTX_set_key_length(&ctx, strlen(globals.psk));
		EVP_DecryptInit(&ctx, NULL, (unsigned char *)globals.psk, (unsigned char *)uuid_str);
		EVP_DecryptUpdate(&ctx, (unsigned char *)tmp, &outl, (unsigned char *)packet, (int)len);
		EVP_DecryptFinal(&ctx, (unsigned char *)tmp + outl, &tmplen);
		EVP_CIPHER_CTX_cleanup(&ctx);
#endif

		*(tmp + outl + tmplen) = '\0';

		/*switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "decrypted event as %s\n----------\n of actual length %d (%d) %d\n", tmp, outl + tmplen, (int) len, (int) strlen(tmp)); */
		packet = tmp;

	}
#endif

	if ((m = strchr(packet, (int)MAGIC[0])) != 0) {
		/*switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Found start of magic string\n"); */
		if (!strncmp((char *)MAGIC, m, strlen((char *)MAGIC))) {
			/*switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Found entire magic string\n"); */
			*m = '\0';
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Inbound event packet is missing the complete validation string.\n");
			return SWITCH_STATUS_NOOP;
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Failed to validate inbound event packet, is your PSK correctly configured?\n");
		return SWITCH_STATUS_NOOP;
	}

	/*switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\nEVENT %d\n--------------------------------\n%s\n", (int) len, packet); */
	if (switch_event_create_subclass(&local_event, SWITCH_EVENT_CUSTOM, MULTICAST_EVENT) == SWITCH_STATUS_SUCCESS) {
		char *var, *val, *term = NULL, tmpname[128];
		switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, "Multicast", "yes");
		var = packet;
		while (var && *var) {
			if ((val = strchr(var, ':')) != 0) {
				*val++ = '\0';
				while (*val == ' ') {
					val++;
				}
				if ((term = strchr(val, '\r')) != 0 || (term = strchr(val, '\n')) != 0) {
					*term = '\0';
					while (*term == '\r' || *term == '\n') {
						term++;
					}
				}
				switch_url_decode(val);
				switch_snprintf(tmpname, sizeof(tmpname), "Orig-%s", var);
				switch_event_add_header_string(local_event, SWITCH_STACK_BOTTOM, tmpname, val);
				if (term) {
					var = term + 1;
				} else {
					var = NULL;
				}
			} else {
				/* This should be our magic packet, done processing incoming headers */
				break;
			}
		}

		if (var && strlen(var) > 1) {
			switch_event_add_body(local_event, "%s", var);
		}

		return switch_event_fire(&local_event);
	}

	return SWITCH_STATUS_NOOP;
}

#if defined(MULTICAST_USE_IO_URING)
static void mc_recv_clear_slot_ops(mc_recv_ctx_t *ctx)
{
	unsigned i;

	for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
		ctx->poll_armed[i] = 0;
		ctx->recv_armed[i] = 0;
		ctx->want_recv[i] = 0;
		ctx->cancel_sent_poll[i] = 0;
		ctx->cancel_sent_recv[i] = 0;
		ctx->cancel_failed_poll[i] = 0;
		ctx->cancel_failed_recv[i] = 0;
		ctx->cancel_pending_poll[i] = 0;
		ctx->cancel_pending_recv[i] = 0;
		ctx->poll_tag[i] = 0;
		ctx->recv_tag[i] = 0;
		ctx->fd[i] = -1;
	}
}

static int mc_recv_setup_generation(mc_recv_ctx_t *ctx)
{
	int fd0 = -1, fd1 = -1;

	if (globals.has_udp && globals.udp_socket) {
		fd0 = globals.udp_fd;
		if (fd0 < 0) {
			return -1;
		}
	}
	if (globals.has_udp6 && globals.udp_socket6) {
		fd1 = globals.udp6_fd;
		if (fd1 < 0) {
			return -1;
		}
	}
	if (fd0 < 0 && fd1 < 0) {
		return -1;
	}
	mc_recv_clear_slot_ops(ctx);
	ctx->fd[0] = fd0;
	ctx->fd[1] = fd1;
	ctx->generation = globals.io_uring_generation;
	if (!ctx->generation) {
		ctx->generation = 1;
	}
	return 0;
}

static int mc_recv_arm_poll(mc_recv_ctx_t *ctx, unsigned slot)
{
	struct io_uring_sqe *sqe;
	uint64_t tag;

	sqe = mc_uring_get_sqe(&ctx->ring);
	if (!sqe) {
		return -1;
	}
	tag = MC_URING_TAG(ctx->generation, MC_URING_OP_POLL, slot);
	sqe->opcode = MC_IO_OP_POLL_ADD;
	sqe->fd = ctx->fd[slot];
	mc_uring_sqe_flags32(sqe, (uint32_t) POLLIN);
	sqe->user_data = tag;
	ctx->poll_tag[slot] = tag;
	ctx->poll_armed[slot] = 1;
	ctx->cancel_sent_poll[slot] = 0;
	ctx->cancel_failed_poll[slot] = 0;
	return 0;
}

static int mc_recv_arm_recv(mc_recv_ctx_t *ctx, unsigned slot)
{
	struct io_uring_sqe *sqe;
	uint64_t tag;

	if (!ctx->buf[slot] || ctx->fd[slot] < 0) {
		return -1;
	}
	sqe = mc_uring_get_sqe(&ctx->ring);
	if (!sqe) {
		return -1;
	}
	memset(ctx->buf[slot], 0, MULTICAST_BUFFSIZE);
	tag = MC_URING_TAG(ctx->generation, MC_URING_OP_RECV, slot);
	sqe->opcode = MC_IO_OP_RECV;
	sqe->fd = ctx->fd[slot];
	sqe->addr = (unsigned long) ctx->buf[slot];
	sqe->len = MULTICAST_BUFFSIZE - 1;
	mc_uring_sqe_flags32(sqe, 0);
	sqe->user_data = tag;
	ctx->recv_tag[slot] = tag;
	ctx->recv_armed[slot] = 1;
	ctx->cancel_sent_recv[slot] = 0;
	ctx->cancel_failed_recv[slot] = 0;
	return 0;
}

static int mc_recv_arm_timeout(mc_recv_ctx_t *ctx, long ms)
{
	struct io_uring_sqe *sqe;
	uint64_t tag;

	if (!ctx || ctx->timeout_armed || ctx->ring.fd < 0) {
		return 0;
	}
	sqe = mc_uring_get_sqe(&ctx->ring);
	if (!sqe) {
		return -1;
	}
	ctx->ts.tv_sec = (int64_t) (ms / 1000);
	ctx->ts.tv_nsec = (int64_t) (ms % 1000) * 1000000LL;
	tag = MC_URING_TAG((uint32_t) ++ctx->timeout_gen, MC_URING_OP_TIMEOUT, 0);
	sqe->opcode = MC_IO_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (unsigned long) &ctx->ts;
	sqe->len = 1;
	mc_uring_sqe_zero_off_flags(sqe);
	sqe->user_data = tag;
	ctx->timeout_tag = tag;
	ctx->timeout_armed = 1;
	ctx->cancel_sent_timeout = 0;
	ctx->cancel_failed_timeout = 0;
	return 0;
}

static int mc_recv_flush(mc_recv_ctx_t *ctx)
{
	unsigned pass;

	if (!ctx || ctx->ring.fd < 0) {
		return -1;
	}
	for (pass = 0; pass < 8; pass++) {
		unsigned i;
		int unarmed = 0;

		for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
			if (ctx->fd[i] < 0 || ctx->cancelling) {
				continue;
			}
			if (ctx->want_recv[i] && !ctx->recv_armed[i] && !ctx->poll_armed[i]) {
				if (mc_recv_arm_recv(ctx, i) != 0) {
					unarmed = 1;
				} else {
					ctx->want_recv[i] = 0;
				}
			} else if (!ctx->poll_armed[i] && !ctx->recv_armed[i] && !ctx->want_recv[i]) {
				if (mc_recv_arm_poll(ctx, i) != 0) {
					unarmed = 1;
				}
			}
		}
		if (!ctx->cancelling && !ctx->timeout_armed) {
			if (mc_recv_arm_timeout(ctx, 100) != 0) {
				unarmed = 1;
			}
		}
		if (ctx->ring.sq_queued) {
			if (mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
				return -1;
			}
		}
		if (!unarmed) {
			return 0;
		}
	}
	return -1;
}

static int mc_recv_reap(mc_recv_ctx_t *ctx, int *rxdata, int *fatal, int *timed_out)
{
	struct io_uring_cqe cqe;

	if (!ctx || ctx->ring.fd < 0) {
		return 0;
	}
	while (mc_uring_reap_one(&ctx->ring, &cqe)) {
		uint64_t tag = cqe.user_data;
		uint32_t op = MC_URING_TAG_OP(tag);
		uint32_t slot = MC_URING_TAG_SLOT(tag);
		uint32_t gen = MC_URING_TAG_GEN(tag);

		if (op == MC_URING_OP_CANCEL_POLL || op == MC_URING_OP_CANCEL_RECV || op == MC_URING_OP_CANCEL_TIMEOUT) {
			if (gen != ctx->generation) {
				continue;
			}
			if (op == MC_URING_OP_CANCEL_POLL && slot < MC_URING_RECV_SLOTS) {
				if (ctx->cancel_pending_poll[slot] > 0) {
					ctx->cancel_pending_poll[slot]--;
					if (ctx->poll_armed[slot] && ctx->cancel_sent_poll[slot]) {
						if (cqe.res < 0) {
							ctx->cancel_failed_poll[slot] = 1;
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
											  "multicast io_uring poll cancel failed: %s\n",
											  cqe.res < 0 ? strerror(-cqe.res) : "unknown");
						} else {
							ctx->cancel_failed_poll[slot] = 0;
						}
					}
				}
			} else if (op == MC_URING_OP_CANCEL_RECV && slot < MC_URING_RECV_SLOTS) {
				if (ctx->cancel_pending_recv[slot] > 0) {
					ctx->cancel_pending_recv[slot]--;
					if (ctx->recv_armed[slot] && ctx->cancel_sent_recv[slot]) {
						if (cqe.res < 0) {
							ctx->cancel_failed_recv[slot] = 1;
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
											  "multicast io_uring recv cancel failed: %s\n",
											  cqe.res < 0 ? strerror(-cqe.res) : "unknown");
						} else {
							ctx->cancel_failed_recv[slot] = 0;
						}
					}
				}
			} else if (op == MC_URING_OP_CANCEL_TIMEOUT) {
				if (ctx->cancel_pending_timeout > 0) {
					ctx->cancel_pending_timeout--;
					if (ctx->timeout_armed && ctx->cancel_sent_timeout) {
						if (cqe.res < 0) {
							ctx->cancel_failed_timeout = 1;
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
											  "multicast io_uring timeout cancel failed: %s\n",
											  cqe.res < 0 ? strerror(-cqe.res) : "unknown");
						} else {
							ctx->cancel_failed_timeout = 0;
						}
					}
				}
			}
			continue;
		}
		if (op == MC_URING_OP_TIMEOUT) {
			if (ctx->timeout_armed && tag == ctx->timeout_tag) {
				ctx->timeout_armed = 0;
				ctx->timeout_tag = 0;
				ctx->cancel_sent_timeout = 0;
				ctx->cancel_failed_timeout = 0;
				if (timed_out) {
					*timed_out = 1;
				}
				if (ctx->cancelling) {
					unsigned i;
					/* A timeout wake retries cancellations that failed or were never sent;
					 * in-flight cancels are tracked separately and awaited via their CQEs. */
					for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
						if (ctx->poll_armed[i] && ctx->cancel_pending_poll[i] == 0 &&
							(!ctx->cancel_sent_poll[i] || ctx->cancel_failed_poll[i])) {
							ctx->cancel_sent_poll[i] = 0;
							ctx->cancel_failed_poll[i] = 0;
						}
						if (ctx->recv_armed[i] && ctx->cancel_pending_recv[i] == 0 &&
							(!ctx->cancel_sent_recv[i] || ctx->cancel_failed_recv[i])) {
							ctx->cancel_sent_recv[i] = 0;
							ctx->cancel_failed_recv[i] = 0;
						}
					}
				}
			}
			continue;
		}
		if (slot >= MC_URING_RECV_SLOTS || gen != ctx->generation) {
			/* Stale generation/user_data: ignore instead of touching reused state. */
			continue;
		}
		if (op == MC_URING_OP_POLL) {
			int res;

			if (!ctx->poll_armed[slot] || ctx->poll_tag[slot] != tag) {
				continue;
			}
			ctx->poll_armed[slot] = 0;
			ctx->cancel_sent_poll[slot] = 0;
			ctx->cancel_failed_poll[slot] = 0;
			if (ctx->cancelling) {
				continue;
			}
			res = cqe.res;
			if (res < 0) {
				if (res != -ECANCELED) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "multicast io_uring poll failed: %s\n", strerror(-res));
					if (fatal) {
						*fatal = 1;
					}
				}
				continue;
			}
			if (res & POLLNVAL) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "multicast io_uring poll returned POLLNVAL\n");
				if (fatal) {
					*fatal = 1;
				}
				continue;
			}
			if (res & POLLIN) {
				if (ctx->fd[slot] >= 0 && !ctx->recv_armed[slot]) {
					if (mc_recv_arm_recv(ctx, slot) == 0) {
						ctx->want_recv[slot] = 0;
					} else {
						ctx->want_recv[slot] = 1;
					}
				}
			} else if (res & (POLLERR | POLLHUP)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "multicast io_uring poll error/hangup: 0x%x\n", res);
				if (fatal) {
					*fatal = 1;
				}
			} else {
				ctx->want_recv[slot] = 0;
			}
		} else if (op == MC_URING_OP_RECV) {
			int res;

			if (!ctx->recv_armed[slot] || ctx->recv_tag[slot] != tag) {
				continue;
			}
			ctx->recv_armed[slot] = 0;
			ctx->cancel_sent_recv[slot] = 0;
			ctx->cancel_failed_recv[slot] = 0;
			if (ctx->cancelling) {
				continue;
			}
			res = cqe.res;
			if (res > 0) {
				if ((size_t) res < MULTICAST_BUFFSIZE) {
					ctx->buf[slot][res] = '\0';
				}
				if ((size_t) res > SWITCH_UUID_FORMATTED_LENGTH) {
					process_packet(ctx->buf[slot], (size_t) res);
					if (rxdata) {
						*rxdata = 1;
					}
				}
				ctx->want_recv[slot] = 0;
			} else if (res == -EINTR) {
				/* Keep ownership of the buffer and retry the receive. */
				ctx->want_recv[slot] = 1;
			} else if (res == -EAGAIN || res == -EWOULDBLOCK || res == -ECANCELED || res == 0) {
				ctx->want_recv[slot] = 0;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "multicast io_uring recv failed: %s\n", strerror(-res));
				if (fatal) {
					*fatal = 1;
				}
			}
		}
	}
	return 0;
}

static int mc_recv_submit_cancel(mc_recv_ctx_t *ctx, uint64_t target, unsigned slot, uint32_t op)
{
	struct io_uring_sqe *sqe = mc_uring_get_sqe(&ctx->ring);

	if (!sqe) {
		return -1;
	}
	sqe->opcode = MC_IO_OP_ASYNC_CANCEL;
	sqe->fd = -1;
	sqe->addr = target;
	mc_uring_sqe_zero_off_flags(sqe);
	sqe->user_data = MC_URING_TAG(ctx->generation, op, slot);
	return 0;
}

static int mc_recv_cancel_fd_ops(mc_recv_ctx_t *ctx)
{
	uint64_t deadline;

	if (!ctx || ctx->ring.fd < 0) {
		return 0;
	}
	ctx->cancelling = 1;
	deadline = switch_micro_time_now() + 2000000;
	for (;;) {
		unsigned i;
		int pending = 0;

		for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
			if (ctx->poll_armed[i] || ctx->cancel_pending_poll[i]) {
				pending = 1;
				if (ctx->poll_armed[i] && !ctx->cancel_sent_poll[i] &&
					ctx->cancel_pending_poll[i] == 0 &&
					mc_recv_submit_cancel(ctx, ctx->poll_tag[i], i, MC_URING_OP_CANCEL_POLL) == 0) {
					ctx->cancel_sent_poll[i] = 1;
					ctx->cancel_failed_poll[i] = 0;
					ctx->cancel_pending_poll[i]++;
				}
			}
			if (ctx->recv_armed[i] || ctx->cancel_pending_recv[i]) {
				pending = 1;
				if (ctx->recv_armed[i] && !ctx->cancel_sent_recv[i] &&
					ctx->cancel_pending_recv[i] == 0 &&
					mc_recv_submit_cancel(ctx, ctx->recv_tag[i], i, MC_URING_OP_CANCEL_RECV) == 0) {
					ctx->cancel_sent_recv[i] = 1;
					ctx->cancel_failed_recv[i] = 0;
					ctx->cancel_pending_recv[i]++;
				}
			}
		}
		if (!pending) {
			break;
		}
		if (switch_micro_time_now() >= deadline) {
			ctx->cancelling = 0;
			return -1;
		}
		if (ctx->ring.sq_queued && mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
			ctx->cancelling = 0;
			return -1;
		}
		if (!ctx->timeout_armed) {
			if (mc_recv_arm_timeout(ctx, 50) != 0) {
				if (ctx->ring.sq_queued && mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
					ctx->cancelling = 0;
					return -1;
				}
				if (mc_recv_arm_timeout(ctx, 50) != 0) {
					ctx->cancelling = 0;
					return -1;
				}
			}
		}
		if (ctx->ring.sq_queued && mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
			ctx->cancelling = 0;
			return -1;
		}
		if (mc_uring_wait_complete(&ctx->ring) < 0) {
			ctx->cancelling = 0;
			return -1;
		}
		mc_recv_reap(ctx, NULL, NULL, NULL);
	}
	ctx->cancelling = 0;
	return 0;
}

static int mc_recv_cancel_timeout(mc_recv_ctx_t *ctx)
{
	uint64_t deadline;

	if (!ctx || ctx->ring.fd < 0 || (!ctx->timeout_armed && ctx->cancel_pending_timeout == 0)) {
		return 0;
	}
	ctx->cancelling = 1;
	deadline = switch_micro_time_now() + 1000000;
	while (ctx->timeout_armed || ctx->cancel_pending_timeout > 0) {
		if (ctx->timeout_armed && !ctx->cancel_sent_timeout && ctx->cancel_pending_timeout == 0) {
			if (mc_recv_submit_cancel(ctx, ctx->timeout_tag, 0, MC_URING_OP_CANCEL_TIMEOUT) == 0) {
				ctx->cancel_sent_timeout = 1;
				ctx->cancel_failed_timeout = 0;
				ctx->cancel_pending_timeout++;
			}
		}
		if (ctx->ring.sq_queued && mc_uring_submit_retry(&ctx->ring, 0, 0) < 0) {
			ctx->cancelling = 0;
			return -1;
		}
		if (switch_micro_time_now() >= deadline || mc_uring_wait_complete(&ctx->ring) < 0) {
			ctx->cancelling = 0;
			return -1;
		}
		mc_recv_reap(ctx, NULL, NULL, NULL);
		if (ctx->timeout_armed && ctx->cancel_pending_timeout == 0 &&
			ctx->cancel_failed_timeout && ctx->cancel_sent_timeout) {
			/* Cancel failed; retry after a short backoff instead of spinning. */
			ctx->cancel_failed_timeout = 0;
			ctx->cancel_sent_timeout = 0;
			switch_yield(5000);
		}
	}
	ctx->cancelling = 0;
	return 0;
}

static int mc_recv_drain_all(mc_recv_ctx_t *ctx)
{
	unsigned i;

	if (!ctx) {
		return 0;
	}
	if (mc_recv_cancel_fd_ops(ctx) != 0) {
		return -1;
	}
	if (mc_recv_cancel_timeout(ctx) != 0) {
		return -1;
	}
	if (ctx->timeout_armed || ctx->cancel_pending_timeout) {
		return -1;
	}
	for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
		if (ctx->poll_armed[i] || ctx->recv_armed[i] ||
			ctx->cancel_pending_poll[i] || ctx->cancel_pending_recv[i]) {
			return -1;
		}
	}
	for (i = 0; i < MC_URING_RECV_SLOTS; i++) {
		ctx->poll_armed[i] = 0;
		ctx->recv_armed[i] = 0;
		ctx->want_recv[i] = 0;
		ctx->poll_tag[i] = 0;
		ctx->recv_tag[i] = 0;
		ctx->cancel_sent_poll[i] = 0;
		ctx->cancel_sent_recv[i] = 0;
		ctx->cancel_failed_poll[i] = 0;
		ctx->cancel_failed_recv[i] = 0;
		ctx->cancel_pending_poll[i] = 0;
		ctx->cancel_pending_recv[i] = 0;
	}
	ctx->cancel_sent_timeout = 0;
	ctx->cancel_failed_timeout = 0;
	ctx->cancel_pending_timeout = 0;
	return 0;
}

/*
 * Runtime receive loop backed by io_uring POLL_ADD/RECV.
 * Returns 1 when the worker should exit, 0 if the traditional loop may safely
 * be used (setup failure before any request was armed, or a confirmed drain),
 * or -1 when pending kernel requests could not be drained: in that case the
 * caller must NOT enter the traditional receive loop on the same sockets.
 *
 * Every armed poll/recv/timeout request and every issued cancel request is
 * reaped while runtime_rwlock is still held (per-iteration cancellation for
 * reload safety, full drain at fallback/shutdown). If a drain cannot be
 * confirmed, the ring, context and receive buffers are intentionally leaked
 * rather than freed, and fallback is refused.
 */
static int mc_runtime_io_uring_loop(void)
{
	mc_recv_ctx_t *ctx;
	int rc = 1;
	int unsafe = 0;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		return 0;
	}
	ctx->fd[0] = ctx->fd[1] = -1;
	ctx->ring.fd = -1;
	ctx->buf[0] = malloc(MULTICAST_BUFFSIZE);
	ctx->buf[1] = malloc(MULTICAST_BUFFSIZE);
	if (!ctx->buf[0] || !ctx->buf[1]) {
		rc = 0;
		goto done;
	}
	if (mc_uring_init(&ctx->ring, 128) != 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring ring setup failed, using traditional UDP receive loop\n");
		rc = 0;
		goto done;
	}

	for (;;) {
		int rxdata = 0, fatal = 0, timed_out = 0, fallback = 0;
		int inner;

		switch_thread_rwlock_rdlock(globals.runtime_rwlock);
		if (globals.running != 1) {
			if (mc_recv_drain_all(ctx) != 0) {
				unsafe = 1;
			}
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			rc = 1;
			break;
		}
		if (globals.runtime_processing != 1) {
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			switch_yield(100 * 1000);
			continue;
		}
		if (ctx->generation != globals.io_uring_generation) {
			if (ctx->generation != 0) {
				if (mc_recv_cancel_fd_ops(ctx) != 0) {
					if (mc_recv_drain_all(ctx) != 0) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring cancel timed out on reload with pending requests; stopping instead of concurrent traditional UDP receive and leaking ring/buffers\n");
						unsafe = 1;
						rc = -1;
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring cancel timed out on reload, falling back to traditional UDP loop\n");
						rc = 0;
					}
					switch_thread_rwlock_unlock(globals.runtime_rwlock);
					break;
				}
			}
			if (mc_recv_setup_generation(ctx) != 0) {
				if (mc_recv_drain_all(ctx) != 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring socket setup failed with pending requests; stopping instead of concurrent traditional UDP receive and leaking ring/buffers\n");
					unsafe = 1;
					rc = -1;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring socket setup failed, falling back to traditional UDP loop\n");
					rc = 0;
				}
				switch_thread_rwlock_unlock(globals.runtime_rwlock);
				break;
			}
		}
		for (inner = 0; inner < 16; inner++) {
			if (mc_recv_flush(ctx) != 0) {
				fallback = 1;
				break;
			}
			if (!mc_uring_has_cqe(&ctx->ring)) {
				if (mc_uring_wait_complete(&ctx->ring) != 0) {
					fallback = 1;
					break;
				}
			}
			mc_recv_reap(ctx, &rxdata, &fatal, &timed_out);
			if (fatal || timed_out) {
				break;
			}
			if (!(ctx->recv_armed[0] || ctx->recv_armed[1] || ctx->want_recv[0] || ctx->want_recv[1])) {
				break;
			}
		}
		if (fatal || fallback) {
			if (mc_recv_drain_all(ctx) != 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring %s with pending requests; refusing traditional UDP receive and leaking ring and receive buffers\n", fatal ? "receive/poll error" : "submit/wait error");
				unsafe = 1;
				rc = -1;
			} else {
				if (fatal) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring receive/poll error, falling back to traditional UDP receive loop\n");
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring submit/wait error, falling back to traditional UDP receive loop\n");
				}
				rc = 0;
			}
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			break;
		}
		if (ctx->generation != 0) {
			if (mc_recv_cancel_fd_ops(ctx) != 0) {
				if (mc_recv_drain_all(ctx) != 0) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring cancel timed out with pending requests; stopping instead of concurrent traditional UDP receive and leaking ring/buffers\n");
					unsafe = 1;
					rc = -1;
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring cancel timed out, falling back to traditional UDP loop\n");
					rc = 0;
				}
				switch_thread_rwlock_unlock(globals.runtime_rwlock);
				break;
			}
		}
		switch_thread_rwlock_unlock(globals.runtime_rwlock);
	}

done:
	if (ctx) {
		if (unsafe) {
			/* Pending kernel requests may still reference the ring, timeout
			 * and receive buffers: leak them permanently instead of freeing. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "event_multicast io_uring receive ring left leaked after incomplete teardown\n");
		} else {
			if (ctx->ring.fd >= 0) {
				mc_uring_destroy(&ctx->ring);
			}
			free(ctx->buf[0]);
			free(ctx->buf[1]);
			free(ctx);
		}
	}
	return rc;
}
#endif /* MULTICAST_USE_IO_URING */

SWITCH_STANDARD_API(multicast_peers)
{
	switch_hash_index_t *cur;
	switch_ssize_t keylen;
	const void *key;
	void *value;
	time_t now = switch_epoch_time_now(NULL);
	struct peer_status *last;
	char *host;
	int i;

	switch_mutex_lock(globals.mutex);

	/* Output current module state */
	stream->write_function(stream, "Module state: ");
	if (globals.running == 1 && globals.runtime_processing == 1) {
		stream->write_function(stream, "Active\n\n");
	} else {
		stream->write_function(stream, "Inactive\n\n");
	}

	stream->write_function(stream, "Configured peers:\n");
	for (i = 0; i < globals.num_dst_addrs; i++) {
		stream->write_function(stream, "\t%s: %s\n", addr_type_names[globals.dst_sockaddrs[i].addrtype], globals.dst_sockaddrs[i].ipaddr);
	}

	stream->write_function(stream, "\n\n");

	i = 0;
	for (cur = switch_core_hash_first(globals.peer_hash); cur; cur = switch_core_hash_next(&cur)) {
		switch_core_hash_this(cur, &key, &keylen, &value);
		host = (char *) key;
		last = (struct peer_status *) value;

		stream->write_function(stream, "Peer %s %s; last seen %d seconds ago\n", host, last->active ? "UP" : "DOWN", now - last->lastseen);
		i++;
	}

	if (i == 0) {
		stream->write_function(stream, "No multicast peers seen\n");
	}

	switch_mutex_unlock(globals.mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_LOAD_FUNCTION(mod_event_multicast_load)
{
	switch_api_interface_t *api_interface;
	switch_status_t status = SWITCH_STATUS_GENERR;

	memset(&globals, 0, sizeof(globals));
#if defined(MULTICAST_USE_IO_URING)
	globals.udp_fd = -1;
	globals.udp6_fd = -1;
#endif

	switch_mutex_init(&globals.mutex, SWITCH_MUTEX_NESTED, pool);
	switch_mutex_init(&globals.send_mutex, SWITCH_MUTEX_NESTED, pool);
	module_pool = pool;

	switch_thread_rwlock_create(&globals.runtime_rwlock, pool);

	if (initialize_sockets(NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to initialize sockets.");
		switch_goto_status(SWITCH_STATUS_GENERR, fail);
	}

	/* Reserve the module specific events */
	if (switch_event_reserve_subclass(MULTICAST_EVENT) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", MULTICAST_EVENT);
		switch_goto_status(SWITCH_STATUS_GENERR, fail);
	}

	if (switch_event_reserve_subclass(MULTICAST_PEERUP) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", MULTICAST_PEERUP);
		switch_goto_status(SWITCH_STATUS_GENERR, fail);
	}

	if (switch_event_reserve_subclass(MULTICAST_PEERDOWN) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", MULTICAST_PEERDOWN);
		switch_goto_status(SWITCH_STATUS_GENERR, fail);
	}

	/* Bind to the event bus */
	if (switch_event_bind(modname, SWITCH_EVENT_ALL, SWITCH_EVENT_SUBCLASS_ANY, event_handler, NULL) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't bind to event bus!\n");
		switch_goto_status(SWITCH_STATUS_GENERR, fail);
	}

	/* connect my internal structure to the blank pointer passed to me */
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	SWITCH_ADD_API(api_interface, "multicast_peers", "Show status of multicast peers", multicast_peers, "");

	/* indicate that the module should continue to be loaded */
	return SWITCH_STATUS_SUCCESS;


fail:

	switch_event_free_subclass(MULTICAST_EVENT);
	switch_event_free_subclass(MULTICAST_PEERUP);
	switch_event_free_subclass(MULTICAST_PEERDOWN);

	return status;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_event_multicast_shutdown)
{
	globals.running = 0;
	switch_event_unbind_callback(event_handler);

	while (globals.runtime_thread_has_to_finish) {
		switch_yield(100 * 1000);
	}

	switch_mutex_lock(globals.mutex);
	/* Synchronize teardown with any in-flight event_handler send. */
	switch_thread_rwlock_wrlock(globals.runtime_rwlock);

	switch_event_free_subclass(MULTICAST_EVENT);
	switch_event_free_subclass(MULTICAST_PEERUP);
	switch_event_free_subclass(MULTICAST_PEERDOWN);

	cleanup();

	switch_thread_rwlock_unlock(globals.runtime_rwlock);
	switch_thread_rwlock_destroy(globals.runtime_rwlock);
	switch_mutex_unlock(globals.mutex);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_RUNTIME_FUNCTION(mod_event_multicast_runtime)
{
	char *buf;

	globals.runtime_thread_has_to_finish = 1;
	globals.running = 1;
	globals.runtime_processing = 1;

#if defined(MULTICAST_USE_IO_URING)
	if (globals.io_uring_enabled) {
		int uring_rc = mc_runtime_io_uring_loop();

		if (uring_rc != 0) {
			if (uring_rc < 0) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
								  "event_multicast io_uring receive stopped: pending requests prevent safe traditional fallback\n");
			}
			globals.running = 0;
			globals.runtime_thread_has_to_finish = 0;
			return SWITCH_STATUS_TERM;
		}
	}
#endif

	buf = (char *) malloc(MULTICAST_BUFFSIZE);
	switch_assert(buf);
	while (globals.running == 1) {
		int rxdata = 0;
		size_t len = MULTICAST_BUFFSIZE - 1;
		switch_status_t status;

		switch_thread_rwlock_rdlock(globals.runtime_rwlock);

		if (globals.running != 1) {
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			break;
		} else if (globals.runtime_processing != 1) {
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			switch_yield(100 * 1000);
			continue;
		}

		memset(buf, 0, len + 1);

		/* If there's data in the IPv4 packet, process it */
		if (globals.has_udp == 1) {
			status = switch_socket_recv(globals.udp_socket, buf, &len);
			if (globals.running == 0 || (!SWITCH_STATUS_IS_BREAK(status) && status != SWITCH_STATUS_SUCCESS)) {
				switch_thread_rwlock_unlock(globals.runtime_rwlock);
				break;
			}

			/* Did we get data? */
			if (len && len > SWITCH_UUID_FORMATTED_LENGTH) {
				rxdata = 1;
				process_packet(buf, len);
			}
		}

		/* If there's data in the IPv6 packet, process it */
		len = MULTICAST_BUFFSIZE - 1;
		memset(buf, 0, len + 1);
		if (globals.has_udp6 == 1) {
			status = switch_socket_recv(globals.udp_socket6, buf, &len);
			if (globals.running == 0 || (!SWITCH_STATUS_IS_BREAK(status) && status != SWITCH_STATUS_SUCCESS)) {
				switch_thread_rwlock_unlock(globals.runtime_rwlock);
				break;
			}

			/* Did we get data? */
			if (len && len > SWITCH_UUID_FORMATTED_LENGTH) {
				rxdata = 1;
				process_packet(buf, len);
			}
		}

		/* Nonblocking sockets are required, re-run loop if we got data, else yield */
		if (rxdata == 1) {
			switch_thread_rwlock_unlock(globals.runtime_rwlock);
			continue;
		}

		switch_thread_rwlock_unlock(globals.runtime_rwlock);
		switch_yield(500000);
	}

	globals.running = 0;
	free(buf);
	globals.runtime_thread_has_to_finish = 0;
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
