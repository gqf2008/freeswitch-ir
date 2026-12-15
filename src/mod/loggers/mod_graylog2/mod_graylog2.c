/*
 * mod_graylog2 for FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2014-2015, Grasshopper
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
 * The Original Code is mod_graylog2 for FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 *
 * The Initial Developer of the Original Code is Grasshopper
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 * Christopher Rienzo <crienzo@grasshopper.com>
 * Michael McGuinness <mmcguinness@grasshopper.com>
 *
 * mod_graylog2.c -- Graylog2 GELF logger
 *
 */
#include <switch.h>

#include <sys/types.h>
#include <unistd.h>
#if defined(__linux__)
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#if defined(__has_include)
#if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#include <linux/io_uring.h>
#define GRAYLOG2_HAVE_LINUX_IO_URING_HEADER 1
#endif
#endif
#endif

/*
 * Optional Linux io_uring GELF UDP sender.
 *
 * Enabled with <param name="io-uring" value="true"/> in graylog2.conf or
 * FS_GRAYLOG2_IO_URING=1 in the environment.  Toggle parsing is strict: only
 * 1/true/yes/on and 0/false/no/off (case-insensitive) are accepted; other
 * values are logged and ignored.  XML sets the base value (default off); a
 * valid environment value overrides XML, while an invalid or empty
 * environment value leaves the XML value unchanged.  If the kernel/headers do
 * not provide io_uring or ring setup fails at runtime, the delivery thread
 * automatically keeps using the traditional connected-UDP
 * switch_socket_send_nonblock path.
 */
#define GRAYLOG2_IO_URING_ENV "FS_GRAYLOG2_IO_URING"
#if defined(GRAYLOG2_HAVE_LINUX_IO_URING_HEADER)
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
#if defined(GRAYLOG2_HAVE_LINUX_IO_URING_HEADER) && defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#define GRAYLOG2_USE_IO_URING 1
#endif

SWITCH_MODULE_LOAD_FUNCTION(mod_graylog2_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_graylog2_shutdown);
SWITCH_MODULE_DEFINITION(mod_graylog2, mod_graylog2_load, mod_graylog2_shutdown, NULL);

#define MAX_GELF_LOG_LEN 8192
#define UNCOMPRESSED_MAGIC "\037\074"
#define UNCOMPRESSED_MAGIC_LEN 2

static struct {
	/** memory pool for this module */
	switch_memory_pool_t *pool;
	/** graylog2 server address */
	const char *server_host;
	/** graylog2 server port */
	switch_port_t server_port;
	/** minimum log level to allow */
	switch_log_level_t log_level;
	/** shutdown flag */
	int shutdown;
	/** prevents context shutdown until all threads are finished */
	switch_thread_rwlock_t *shutdown_rwlock;
	/** log delivery queue */
	switch_queue_t *log_queue;
	/** Fields to automatically add to session logs */
	switch_event_t *session_fields;
	/** If true, byte header for uncompressed GELF is sent.  Might be required if using logstash */
	int send_uncompressed_header;
	/** GELF JSON Format */
	switch_log_json_format_t gelf_format;
	/** Optional Linux io_uring UDP send path (opt-in, default off) */
	int io_uring;
} globals;

#if defined(GRAYLOG2_USE_IO_URING)
/* Stable io_uring UAPI opcode numbers; do not require newer enum names in UAPI headers. */
#define GRAYLOG2_IO_OP_SEND 26u
#define GRAYLOG2_IO_OP_TIMEOUT 11u
#define GRAYLOG2_IO_OP_ASYNC_CANCEL 14u
#define GRAYLOG2_URING_ENTRIES 64
#define GRAYLOG2_URING_MAX_SLOTS 32
#define GRAYLOG2_URING_OP_SEND 1u
#define GRAYLOG2_URING_OP_CANCEL 2u
#define GRAYLOG2_URING_OP_TIMEOUT 3u
#define GRAYLOG2_URING_TAG(gen, op, slot) (((uint64_t) (gen) << 32) | ((uint64_t) (op) << 24) | ((uint64_t) (slot) & 0xffffu))
#define GRAYLOG2_URING_TAG_GEN(tag) ((uint32_t) ((tag) >> 32))
#define GRAYLOG2_URING_TAG_OP(tag) ((uint32_t) (((tag) >> 24) & 0xffu))
#define GRAYLOG2_URING_TAG_SLOT(tag) ((uint32_t) ((tag) & 0xffffu))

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
} graylog2_uring_t;

/* Explicit 16-byte __kernel_timespec-compatible layout; the C library
 * timespec type is only 8 bytes on some 32-bit ABIs without time64. */
struct gl2_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};
typedef char gl2_uring_timespec_size_assert[(sizeof(struct gl2_uring_timespec) == 16) ? 1 : -1];

typedef struct {
	int in_use;
	int armed;
	int cancel_sent;
	int cancel_failed;
	unsigned cancel_pending;
	unsigned retries;
	uint32_t generation;
	uint64_t tag;
	char *buf;
	size_t len;
} graylog2_uring_slot_t;

typedef struct {
	graylog2_uring_t ring;
	graylog2_uring_slot_t slots[GRAYLOG2_URING_MAX_SLOTS];
	unsigned inflight;
	unsigned cancel_pending;
	int sockfd;
	int ring_failed;
	int cancelling;
	int timeout_outstanding;
	uint64_t timeout_tag;
	uint64_t next_timeout_gen;
	struct gl2_uring_timespec ts;
} graylog2_uring_ctx_t;

static void gl2_uring_destroy(graylog2_uring_t *r)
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

static int gl2_uring_init(graylog2_uring_t *r, unsigned entries)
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
	gl2_uring_destroy(r);
	return -1;
}

static struct io_uring_sqe *gl2_uring_get_sqe(graylog2_uring_t *r)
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
 * versions; avoid relying on newer names such as timeout_flags or
 * msg_flags that older UAPI headers do not provide. */
static void gl2_uring_sqe_flags32(struct io_uring_sqe *sqe, uint32_t flags)
{
	sqe->rw_flags = (int32_t) flags;
}

static void gl2_uring_sqe_zero_off_flags(struct io_uring_sqe *sqe)
{
	sqe->off = 0;
	gl2_uring_sqe_flags32(sqe, 0);
}

static int gl2_uring_submit(graylog2_uring_t *r, unsigned min_complete, unsigned flags)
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
	do {
		ret = (int) syscall(__NR_io_uring_enter, r->fd, to_submit, min_complete, flags, NULL, 0);
	} while (ret < 0 && errno == EINTR);
	sqh = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_local_tail >= sqh && r->sq_local_tail - sqh <= r->entries) {
		r->sq_queued = r->sq_local_tail - sqh;
	} else {
		r->sq_queued = 0;
	}
	return ret;
}

static int gl2_uring_submit_retry(graylog2_uring_t *r, unsigned min_complete, unsigned flags)
{
	unsigned spins = 0;

	for (;;) {
		int ret = gl2_uring_submit(r, min_complete, flags);
		if (ret >= 0) {
			return 0;
		}
		if ((errno == EINTR || errno == EAGAIN || errno == EBUSY) && ++spins < 100) {
			continue;
		}
		return -1;
	}
}

static int gl2_uring_reap_one(graylog2_uring_t *r, struct io_uring_cqe *out)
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

/* Bounded CQE wait used when no kernel TIMEOUT could be armed (or while
 * draining); returns 1 when readable, 0 on timeout, -1 on error. */
static int gl2_uring_poll_wait(graylog2_uring_t *r, int timeout_ms)
{
	struct pollfd pfd;
	uint64_t deadline;
	int ret = 0;

	if (!r || r->fd < 0) {
		return -1;
	}
	memset(&pfd, 0, sizeof(pfd));
	pfd.fd = r->fd;
	pfd.events = POLLIN;
	deadline = switch_micro_time_now() + (timeout_ms > 0 ? (uint64_t) timeout_ms * 1000 : 0);
	for (;;) {
		int wait_ms;

		if (timeout_ms <= 0) {
			wait_ms = 0;
		} else {
			uint64_t now = switch_micro_time_now();

			if (now >= deadline) {
				return 0;
			}
			wait_ms = (int) ((deadline - now + 999) / 1000);
			if (wait_ms < 1) {
				wait_ms = 1;
			}
		}
		ret = poll(&pfd, 1, wait_ms);
		if (ret < 0 && errno == EINTR) {
			if (timeout_ms <= 0) {
				return -1;
			}
			continue;
		}
		break;
	}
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
	if (gl2_uring_submit_retry(r, 0, IORING_ENTER_GETEVENTS) < 0) {
		return -1;
	}
	return 1;
}

static void gl2_ctx_release_slot(graylog2_uring_ctx_t *ctx, unsigned idx)
{
	graylog2_uring_slot_t *slot;

	if (!ctx || idx >= GRAYLOG2_URING_MAX_SLOTS) {
		return;
	}
	slot = &ctx->slots[idx];
	if (slot->buf) {
		free(slot->buf);
		slot->buf = NULL;
	}
	slot->len = 0;
	slot->armed = 0;
	slot->cancel_sent = 0;
	slot->cancel_failed = 0;
	slot->cancel_pending = 0;
	slot->retries = 0;
	slot->tag = 0;
	slot->in_use = 0;
}

static int gl2_ctx_arm_slot(graylog2_uring_ctx_t *ctx, unsigned idx)
{
	graylog2_uring_slot_t *slot;
	struct io_uring_sqe *sqe;
	uint64_t tag;

	if (!ctx || idx >= GRAYLOG2_URING_MAX_SLOTS) {
		return -1;
	}
	slot = &ctx->slots[idx];
	if (!slot->in_use || slot->armed) {
		return 0;
	}
	if (!slot->len || !slot->buf) {
		return -1;
	}
	sqe = gl2_uring_get_sqe(&ctx->ring);
	if (!sqe) {
		return -1;
	}
	tag = GRAYLOG2_URING_TAG(slot->generation, GRAYLOG2_URING_OP_SEND, idx);
	sqe->opcode = GRAYLOG2_IO_OP_SEND;
	sqe->fd = ctx->sockfd;
	sqe->addr = (unsigned long) slot->buf;
	sqe->len = (unsigned int) slot->len;
	gl2_uring_sqe_flags32(sqe, 0);
	sqe->user_data = tag;
	slot->tag = tag;
	slot->armed = 1;
	slot->cancel_pending = 0;
	ctx->inflight++;
	return 0;
}

static int gl2_ctx_arm_timeout(graylog2_uring_ctx_t *ctx, long ms)
{
	struct io_uring_sqe *sqe;
	uint64_t tag;

	if (!ctx || ctx->timeout_outstanding || ctx->ring.fd < 0) {
		return 0;
	}
	sqe = gl2_uring_get_sqe(&ctx->ring);
	if (!sqe) {
		return -1;
	}
	ctx->ts.tv_sec = (int64_t) (ms / 1000);
	ctx->ts.tv_nsec = (int64_t) (ms % 1000) * 1000000LL;
	tag = GRAYLOG2_URING_TAG((uint32_t) ++ctx->next_timeout_gen, GRAYLOG2_URING_OP_TIMEOUT, 0);
	sqe->opcode = GRAYLOG2_IO_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (unsigned long) &ctx->ts;
	sqe->len = 1;
	gl2_uring_sqe_zero_off_flags(sqe);
	sqe->user_data = tag;
	ctx->timeout_tag = tag;
	ctx->timeout_outstanding = 1;
	return 0;
}

static int gl2_ctx_flush(graylog2_uring_ctx_t *ctx)
{
	unsigned pass;

	if (!ctx || ctx->ring.fd < 0) {
		return -1;
	}
	if (ctx->ring_failed) {
		return -1;
	}
	for (pass = 0; pass < 8; pass++) {
		unsigned i;
		int unarmed = 0;

		for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
			if (ctx->slots[i].in_use && !ctx->slots[i].armed) {
				if (gl2_ctx_arm_slot(ctx, i) != 0) {
					unarmed = 1;
					break;
				}
			}
		}
		if (ctx->ring.sq_queued) {
			if (gl2_uring_submit(&ctx->ring, 0, 0) < 0) {
				if (errno == EAGAIN || errno == EBUSY) {
					return 0;
				}
				ctx->ring_failed = 1;
				return -1;
			}
		}
		if (!unarmed) {
			return 0;
		}
	}
	return 0;
}

static int gl2_ctx_reap(graylog2_uring_ctx_t *ctx, int cancelling)
{
	struct io_uring_cqe cqe;
	int processed = 0;

	if (!ctx || ctx->ring.fd < 0) {
		return 0;
	}
	while (gl2_uring_reap_one(&ctx->ring, &cqe)) {
		uint64_t tag = cqe.user_data;
		uint32_t op = GRAYLOG2_URING_TAG_OP(tag);
		uint32_t idx = GRAYLOG2_URING_TAG_SLOT(tag);
		uint32_t gen = GRAYLOG2_URING_TAG_GEN(tag);
		graylog2_uring_slot_t *slot;

		processed++;
		if (op == GRAYLOG2_URING_OP_TIMEOUT) {
			if (ctx->timeout_outstanding && tag == ctx->timeout_tag) {
				ctx->timeout_outstanding = 0;
				ctx->timeout_tag = 0;
				/* Do NOT clear slot cancel_sent here: a timeout wake is not
				 * proof that an in-flight cancel failed, and re-issuing cancels
				 * on every 50ms timeout would duplicate requests indefinitely. */
			}
			continue;
		}
		if (op == GRAYLOG2_URING_OP_CANCEL) {
			/* Cancel CQEs are kernel-owned requests in their own right and must
			 * be awaited even when the target SEND CQE already retired the slot. */
			if (ctx->cancel_pending > 0) {
				ctx->cancel_pending--;
			}
			if (idx < GRAYLOG2_URING_MAX_SLOTS) {
				slot = &ctx->slots[idx];
				if (slot->in_use && slot->armed && slot->generation == gen && slot->cancel_pending > 0) {
					slot->cancel_pending--;
					if (cqe.res < 0 && cqe.res != -ENOENT && cqe.res != -EALREADY && cqe.res != -EINPROGRESS) {
						slot->cancel_failed = 1;
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
										  "graylog2 io_uring async cancel failed: %s\n",
										  strerror(-cqe.res));
					} else {
						slot->cancel_failed = 0;
					}
					/* Leave cancel_sent set: wait for the target CQE (or teardown
					 * deadline) rather than duplicating the cancel request. */
				}
			}
			continue;
		}
		if (op != GRAYLOG2_URING_OP_SEND || idx >= GRAYLOG2_URING_MAX_SLOTS) {
			continue;
		}
		slot = &ctx->slots[idx];
		if (!slot->in_use || !slot->armed || slot->generation != gen || slot->tag != tag) {
			/* Stale CQE for a released/reused slot: never free another generation's buffer. */
			continue;
		}
		slot->armed = 0;
		slot->cancel_sent = 0;
		slot->cancel_failed = 0;
		if (ctx->inflight > 0) {
			ctx->inflight--;
		}
		if (cancelling || ctx->cancelling) {
			gl2_ctx_release_slot(ctx, idx);
			continue;
		}
		if (cqe.res > 0) {
			if ((size_t) cqe.res == slot->len) {
				gl2_ctx_release_slot(ctx, idx);
			} else {
				/* A UDP datagram must be delivered atomically; never resend a partial payload as a new datagram. */
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring short UDP send (%d of %d bytes)\n",
								  cqe.res, (int) slot->len);
				gl2_ctx_release_slot(ctx, idx);
			}
		} else if (cqe.res == -EINTR || cqe.res == -EAGAIN || cqe.res == -EWOULDBLOCK) {
			if (++slot->retries > 64) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring send retry limit reached, dropping log\n");
				gl2_ctx_release_slot(ctx, idx);
			}
			/* Else leave slot in_use/unarmed; gl2_ctx_flush() re-arms it after CQE consumed. */
		} else {
			int unsupported = (cqe.res == -EINVAL || cqe.res == -EOPNOTSUPP ||
							   cqe.res == -ENOSYS || cqe.res == -EPERM || cqe.res == -EACCES);

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "graylog2 io_uring send failed: %s\n",
							  cqe.res < 0 ? strerror(-cqe.res) : "short send");
			gl2_ctx_release_slot(ctx, idx);
			if (unsupported) {
				/* Retire the ring via the normal drain/quarantine path so
				 * delivery falls back cleanly instead of retrying forever. */
				ctx->ring_failed = 1;
			}
		}
	}
	return processed;
}

static char *gl2_prepare_uring_payload(const char *log, size_t *out_len)
{
	size_t len = strlen(log);
	size_t max_len = globals.send_uncompressed_header ? MAX_GELF_LOG_LEN - UNCOMPRESSED_MAGIC_LEN : MAX_GELF_LOG_LEN;
	size_t total;
	char *buf;

	if (len > max_len) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CONSOLE, "Skipping large log\n");
		return NULL;
	}
	total = globals.send_uncompressed_header ? len + UNCOMPRESSED_MAGIC_LEN : len;
	if (!total) {
		return NULL;
	}
	buf = malloc(total);
	if (!buf) {
		return NULL;
	}
	if (globals.send_uncompressed_header) {
		memcpy(buf, UNCOMPRESSED_MAGIC, UNCOMPRESSED_MAGIC_LEN);
		memcpy(buf + UNCOMPRESSED_MAGIC_LEN, log, len);
	} else {
		memcpy(buf, log, len);
	}
	*out_len = total;
	return buf;
}

/*
 * Cancel and reap every armed slot (and any outstanding timeout).
 * Returns 0 only when no request can still reference the ring or slot
 * buffers. On failure the caller must keep the ring, context and buffers
 * alive (intentional leak) instead of unmapping/freeing them.
 */
static int gl2_ctx_cancel_all(graylog2_uring_ctx_t *ctx)
{
	unsigned i;
	uint64_t deadline;
	int pending;

	if (!ctx || ctx->ring.fd < 0) {
		return 0;
	}
	deadline = switch_micro_time_now() + 2000000;
	ctx->cancelling = 1;

	/* Unarmed slots were never submitted or their SEND CQE was already reaped. */
	for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
		if (ctx->slots[i].in_use && !ctx->slots[i].armed) {
			gl2_ctx_release_slot(ctx, i);
		}
	}
	gl2_ctx_reap(ctx, 1);

	/* Publish any queued requests once; do not arm new SENDs during teardown. */
	if (ctx->ring.sq_queued) {
		if (gl2_uring_submit(&ctx->ring, 0, 0) < 0) {
			gl2_ctx_reap(ctx, 1);
			return -1;
		}
	}

	for (;;) {
		int pending_slots = 0;

		for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
			if (ctx->slots[i].in_use) {
				pending_slots = 1;
				break;
			}
		}
		if (!pending_slots && !ctx->timeout_outstanding && ctx->cancel_pending == 0) {
			break;
		}
		if (switch_micro_time_now() >= deadline) {
			break;
		}

		for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
			graylog2_uring_slot_t *slot = &ctx->slots[i];
			if (slot->in_use && slot->armed && !slot->cancel_sent &&
				!slot->cancel_pending && !slot->cancel_failed) {
				struct io_uring_sqe *sqe = gl2_uring_get_sqe(&ctx->ring);
				if (sqe) {
					sqe->opcode = GRAYLOG2_IO_OP_ASYNC_CANCEL;
					sqe->fd = -1;
					sqe->addr = slot->tag;
					sqe->user_data = GRAYLOG2_URING_TAG(slot->generation, GRAYLOG2_URING_OP_CANCEL, i);
					gl2_uring_sqe_zero_off_flags(sqe);
					slot->cancel_sent = 1;
					slot->cancel_failed = 0;
					slot->cancel_pending++;
					ctx->cancel_pending++;
				}
			}
		}
		if ((pending_slots || ctx->cancel_pending) && !ctx->timeout_outstanding) {
			/* If the SQ is full the TIMEOUT cannot be armed yet; flush
			 * below and retry, but never fall back to an unbounded
			 * GETEVENTS wait without a userspace deadline. */
			if (gl2_ctx_arm_timeout(ctx, 50) != 0 && !ctx->ring.sq_queued) {
				break;
			}
		}
		if (ctx->ring.sq_queued) {
			if (gl2_uring_submit(&ctx->ring, 0, 0) < 0) {
				break;
			}
		}
		{
			uint64_t now = switch_micro_time_now();
			int wait_ms, wrc;

			if (now >= deadline) {
				break;
			}
			wait_ms = (int) ((deadline - now + 999) / 1000);
			if (wait_ms > 50) {
				wait_ms = 50;
			}
			wrc = gl2_uring_poll_wait(&ctx->ring, wait_ms < 1 ? 1 : wait_ms);
			if (wrc < 0) {
				gl2_ctx_reap(ctx, 1);
				break;
			}
			if (wrc > 0) {
				gl2_ctx_reap(ctx, 1);
			}
		}
	}
	gl2_ctx_reap(ctx, 1);

	pending = (ctx->timeout_outstanding || ctx->cancel_pending != 0) ? 1 : 0;
	for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
		if (ctx->slots[i].in_use) {
			pending = 1;
			break;
		}
	}
	return pending ? -1 : 0;
}

/* Free a context only after pending == 0 (and cancel_pending == 0) has been
 * confirmed, so no kernel request can still reference the ring or buffers. */
static void gl2_ctx_free_drained(graylog2_uring_ctx_t *ctx)
{
	unsigned i;

	if (!ctx) {
		return;
	}
	if (ctx->ring.fd >= 0) {
		gl2_uring_destroy(&ctx->ring);
	}
	for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
		if (ctx->slots[i].buf) {
			free(ctx->slots[i].buf);
			ctx->slots[i].buf = NULL;
		}
		ctx->slots[i].in_use = 0;
		ctx->slots[i].cancel_pending = 0;
	}
	ctx->cancel_pending = 0;
	free(ctx);
}
#endif /* GRAYLOG2_USE_IO_URING */

/**
 * Convert log level to graylog2 log level
 */
static int to_graylog2_level(switch_log_level_t level)
{
	switch (level) {
		case SWITCH_LOG_DEBUG: return 7;
		case SWITCH_LOG_INFO: return 6;
		case SWITCH_LOG_NOTICE: return 5;
		case SWITCH_LOG_WARNING: return 4;
		case SWITCH_LOG_ERROR: return 3;
		case SWITCH_LOG_CRIT: return 2;
		case SWITCH_LOG_ALERT: return 1;
		default: return 8;
	}
}

/**
 * Encode log as GELF
 */
static char *to_gelf(const switch_log_node_t *node, switch_log_level_t log_level)
{
	char *gelf_text = NULL;
	cJSON *gelf = switch_log_node_to_json(node, to_graylog2_level(log_level), &globals.gelf_format, globals.session_fields);
	cJSON_AddItemToObject(gelf, "_microtimestamp", cJSON_CreateNumber(node->timestamp));
	gelf_text = cJSON_PrintUnformatted(gelf);
	cJSON_Delete(gelf);
	return gelf_text;
}

/**
 * Open connection to graylog2 server
 */
static switch_socket_t *open_graylog2_socket(const char *host, switch_port_t port, switch_memory_pool_t *pool)
{
	switch_sockaddr_t *graylog2_addr = NULL;
	switch_socket_t *graylog2_sock = NULL;

	if (switch_sockaddr_info_get(&graylog2_addr, host, SWITCH_UNSPEC, port, 0, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Bad address: %s:%d\n", host, port);
		return NULL;
	}

	if (switch_socket_create(&graylog2_sock, switch_sockaddr_get_family(graylog2_addr), SOCK_DGRAM, 0, pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to open UDP socket\n");
		return NULL;
	}

	if (switch_socket_connect(graylog2_sock, graylog2_addr) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to connect to: %s:%d\n", host, port);
		switch_socket_close(graylog2_sock);
		return NULL;
	}

	return graylog2_sock;
}

/**
 * Deliver one log line using the traditional connected UDP socket path
 */
static void deliver_graylog2_log_legacy(switch_socket_t *graylog2_sock, const char *log)
{
	switch_size_t len = strlen(log);
	switch_size_t max_len = globals.send_uncompressed_header ? MAX_GELF_LOG_LEN - UNCOMPRESSED_MAGIC_LEN : MAX_GELF_LOG_LEN;

	if (len <= max_len) {
		if (globals.send_uncompressed_header) {
			char buf[MAX_GELF_LOG_LEN];
			memcpy(buf, UNCOMPRESSED_MAGIC, UNCOMPRESSED_MAGIC_LEN);
			memcpy(buf + UNCOMPRESSED_MAGIC_LEN, log, len);
			len += UNCOMPRESSED_MAGIC_LEN;
			switch_socket_send_nonblock(graylog2_sock, (void *)buf, &len);
		} else {
			switch_socket_send_nonblock(graylog2_sock, (void *)log, &len);
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CONSOLE, "Skipping large log\n");
	}
}

/**
 * Thread that delivers logs to graylog2 server
 * @param thread this thread
 * @param obj unused
 * @return NULL
 */
static void *SWITCH_THREAD_FUNC deliver_graylog2_thread(switch_thread_t *thread, void *obj)
{
	switch_socket_t *graylog2_sock = NULL;
	char *log;
#if defined(GRAYLOG2_USE_IO_URING)
	graylog2_uring_ctx_t *uring = NULL;
	int use_uring = 0;
	int uring_quarantined = 0;
#endif

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "graylog2 delivery thread started\n");

	switch_thread_rwlock_rdlock(globals.shutdown_rwlock);

	graylog2_sock = open_graylog2_socket(globals.server_host, globals.server_port, globals.pool);
	if (graylog2_sock) {
#if defined(GRAYLOG2_USE_IO_URING)
		if (globals.io_uring) {
			switch_os_socket_t os_sock = -1;

			if (switch_os_sock_get(&os_sock, graylog2_sock) == SWITCH_STATUS_SUCCESS && (int) os_sock >= 0 &&
				(uring = calloc(1, sizeof(*uring))) != NULL &&
				gl2_uring_init(&uring->ring, GRAYLOG2_URING_ENTRIES) == 0) {
				uring->sockfd = (int) os_sock;
				use_uring = 1;
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "graylog2 using io_uring UDP send path\n");
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring unavailable (%s), falling back to traditional UDP send\n",
								  uring ? "ring setup failed" : "socket or memory unavailable");
				if (uring) {
					free(uring);
					uring = NULL;
				}
			}
		}
#else
		if (globals.io_uring) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring requested but not available on this platform, using traditional UDP send\n");
		}
#endif
#if defined(GRAYLOG2_USE_IO_URING)
		{
			while (!globals.shutdown) {
				if (use_uring && uring) {
					if (uring->ring_failed) {
						if (!uring_quarantined) {
							/* Do not mix legacy sends on the same UDP socket while
							 * io_uring SENDs may still be in flight.  Cancel/drain
							 * first; only if pending == 0 (including cancel CQEs)
							 * is confirmed may the traditional path take over.
							 * Otherwise quarantine the ring and drop new logs. */
							if (gl2_ctx_cancel_all(uring) == 0) {
								gl2_ctx_free_drained(uring);
								uring = NULL;
								use_uring = 0;
								uring_quarantined = 0;
								switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
												  "graylog2 io_uring pending sends drained; falling back to traditional UDP send\n");
							} else {
								uring_quarantined = 1;
								switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
												  "graylog2 io_uring ring failed with unconfirmed pending sends; quarantining ring and dropping logs instead of mixing legacy sends\n");
							}
						}
						if (uring_quarantined) {
							void *pop = NULL;
							if (switch_queue_pop_timeout(globals.log_queue, &pop, 50000) == SWITCH_STATUS_SUCCESS && pop) {
								log = (char *) pop;
								switch_safe_free(log);
							}
						}
						continue;
					}
					{
						void *pop = NULL;
						int free_slot = -1;
						unsigned i;
						unsigned long wait_us;

						gl2_ctx_reap(uring, 0);
						gl2_ctx_flush(uring);
						if (uring->ring_failed) {
							/* Recover/quarantine on the next loop iteration. */
							continue;
						}
						for (i = 0; i < GRAYLOG2_URING_MAX_SLOTS; i++) {
							if (!uring->slots[i].in_use) {
								free_slot = (int) i;
								break;
							}
						}
						if (free_slot < 0) {
							/* All send slots own buffers until their CQEs retire; wait for room. */
							if (!uring->timeout_outstanding) {
								if (gl2_ctx_arm_timeout(uring, 50) != 0) {
									/* SQ full: flush first and retry arming on the next pass. */
									gl2_ctx_flush(uring);
								}
							}
							gl2_ctx_flush(uring);
							if (uring->ring_failed) {
								continue;
							}
							{
								int wrc = gl2_uring_poll_wait(&uring->ring, 50);
								if (wrc < 0) {
									switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring wait failed; cancelling/draining before fallback\n");
									uring->ring_failed = 1;
								} else if (wrc > 0) {
									gl2_ctx_reap(uring, 0);
								}
							}
							continue;
						}
						wait_us = uring->inflight ? 10000 : 50000;
						if (switch_queue_pop_timeout(globals.log_queue, &pop, wait_us) == SWITCH_STATUS_SUCCESS && pop) {
							log = (char *) pop;
							if (!zstr(log)) {
								size_t len = 0;
								char *payload = gl2_prepare_uring_payload(log, &len);
								if (payload) {
									graylog2_uring_slot_t *slot = &uring->slots[free_slot];
									slot->generation++;
									slot->buf = payload;
									slot->len = len;
									slot->retries = 0;
									slot->armed = 0;
									slot->cancel_sent = 0;
									slot->cancel_failed = 0;
									slot->cancel_pending = 0;
									slot->tag = 0;
									slot->in_use = 1;
								}
							}
							switch_safe_free(log);
						}
						if (!uring->ring_failed) {
							gl2_ctx_flush(uring);
						}
					}
					continue;
				}
				if (switch_queue_pop(globals.log_queue, (void *)&log) == SWITCH_STATUS_SUCCESS) {
					if (!zstr(log)) {
						deliver_graylog2_log_legacy(graylog2_sock, log);
					}
					switch_safe_free(log);
				}
			}
		}
#else
		{
			while (!globals.shutdown) {
				if (switch_queue_pop(globals.log_queue, (void *)&log) == SWITCH_STATUS_SUCCESS) {
					if (!zstr(log)) {
						deliver_graylog2_log_legacy(graylog2_sock, log);
					}
					switch_safe_free(log);
				}
			}
		}
#endif
	}

#if defined(GRAYLOG2_USE_IO_URING)
	if (uring) {
		if (gl2_ctx_cancel_all(uring) == 0) {
			/* All armed requests and cancel CQEs retired: safe to free. */
			gl2_ctx_free_drained(uring);
		} else {
			/* Incomplete cancel/drain: requests may still reference the ring, timeout and slot buffers.
			 * Intentionally leak the context, ring mappings, ring fd and slot buffers instead of freeing them. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "graylog2 io_uring teardown incomplete; leaking ring and pending slot buffers\n");
		}
		uring = NULL;
	}
#endif

	globals.shutdown = 1;

	/* clean up remaining logs */
	while(switch_queue_trypop(globals.log_queue, (void *)&log) == SWITCH_STATUS_SUCCESS) {
		switch_safe_free(log);
	}

	if (graylog2_sock) {
		switch_socket_close(graylog2_sock);
	}

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "graylog2 delivery thread finished\n");
	switch_thread_rwlock_unlock(globals.shutdown_rwlock);

	return NULL;
}

/**
 * Create a new graylog2 delivery thread
 * @param pool to use
 */
static void start_deliver_graylog2_thread(switch_memory_pool_t *pool)
{
	switch_thread_t *thread;
	switch_threadattr_t *thd_attr = NULL;
	switch_threadattr_create(&thd_attr, pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&thread, thd_attr, deliver_graylog2_thread, NULL, pool);
}

/**
 * Stop graylog2 delivery thread
 */
static void stop_deliver_graylog2_thread(void)
{
	globals.shutdown = 1;
	switch_queue_interrupt_all(globals.log_queue);
	switch_thread_rwlock_wrlock(globals.shutdown_rwlock);
}

/**
 * Handle log from core
 * @param node the log
 * @param level the log level
 */
static switch_status_t mod_graylog2_logger(const switch_log_node_t *node, switch_log_level_t level)
{
	if (!globals.shutdown && level <= globals.log_level && level != SWITCH_LOG_CONSOLE) {
		if (!zstr(node->content) && !zstr(node->content + 1)) {
			char *log = to_gelf(node, level);
			if (switch_queue_trypush(globals.log_queue, log) != SWITCH_STATUS_SUCCESS) {
				free(log);
			}
		}
	}
	return SWITCH_STATUS_SUCCESS;
}

/* Strict io-uring toggle parser shared by XML and environment settings.
 * Returns 1 if value is a recognised true/false token, 0 otherwise. */
static int gl2_parse_io_uring_toggle(const char *value, int *enabled)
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

/**
 * Configure module
 */
static switch_status_t do_config(void)
{
	switch_xml_t cfg, xml, settings;

	if (!(xml = switch_xml_open_cfg("graylog2.conf", &cfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of graylog2.conf failed\n");
		return SWITCH_STATUS_TERM;
	}

	/* set defaults */
	globals.log_level = SWITCH_LOG_WARNING;
	globals.server_host = "127.0.0.1";
	globals.server_port = 12201;
	globals.send_uncompressed_header = 0;
	globals.io_uring = 0;

	if ((settings = switch_xml_child(cfg, "settings"))) {
		switch_xml_t param;
		switch_xml_t fields;
		for (param = switch_xml_child(settings, "param"); param; param = param->next) {
			char *name = (char *) switch_xml_attr_soft(param, "name");
			char *value = (char *) switch_xml_attr_soft(param, "value");

			if (zstr(name)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring empty param\n");
				continue;
			}

			if (zstr(value)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring empty value for param \"%s\"\n", name);
				continue;
			}

			if (!strcmp(name, "server-host")) {
				globals.server_host = switch_core_strdup(globals.pool, value);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\"%s\" = \"%s\"\n", name, value);
			} else if (!strcasecmp(name, "server-port")) {
				int port = -1;
				if (switch_is_number(value)) {
					port = atoi(value);
				}
				if (port > 0 && port <= 65535) {
					globals.server_port = port;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\"%s\" = \"%s\"\n", name, value);
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Invalid port: \"%s\"\n", value);
				}
			} else if (!strcasecmp(name, "loglevel")) {
				switch_log_level_t log_level = switch_log_str2level(value);
				if (log_level == SWITCH_LOG_INVALID) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring invalid log level: \"%s\"\n", value);
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\"%s\" = \"%s\"\n", name, value);
					globals.log_level = log_level;
				}
			} else if (!strcasecmp(name, "send-uncompressed-header")) {
				globals.send_uncompressed_header = switch_true(value);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\"%s\" = \"%s\"\n", name, value);
			} else if (!strcasecmp(name, "io-uring")) {
				int enabled = 0;
				if (gl2_parse_io_uring_toggle(value, &enabled)) {
					globals.io_uring = enabled;
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "\"%s\" = \"%s\"\n", name, value);
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Invalid io-uring value \"%s\"\n", value);
				}
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring unknown param: \"%s\"\n", name);
			}
		}

		/* map session fields to channel variables */
		if ((fields = switch_xml_child(settings, "fields"))) {
			switch_xml_t field;
			for (field = switch_xml_child(fields, "field"); field; field = field->next) {
				char *name = (char *) switch_xml_attr_soft(field, "name");
				char *variable = (char *) switch_xml_attr_soft(field, "variable");
				if (zstr(name)) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring unnamed session field\n");
					continue;
				}
				if (zstr(variable)) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Ignoring empty channel variable for session field \"%s\"\n", name);
					continue;
				}
				switch_event_add_header_string(globals.session_fields, SWITCH_STACK_BOTTOM,
					switch_core_strdup(globals.pool, name), switch_core_strdup(globals.pool, variable));
			}
		}
	}
	switch_xml_free(xml);
	{
		const char *env = getenv(GRAYLOG2_IO_URING_ENV);
		if (env && *env) {
			int enabled = 0;
			if (gl2_parse_io_uring_toggle(env, &enabled)) {
				globals.io_uring = enabled;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								  "Invalid %s value \"%s\", keeping XML/default setting\n",
								  GRAYLOG2_IO_URING_ENV, env);
			}
		}
	}
#if defined(GRAYLOG2_USE_IO_URING)
	if (globals.io_uring) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "graylog2 io_uring UDP send enabled\n");
	}
#else
	if (globals.io_uring) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "graylog2 io_uring requested but not available on this platform/header set; using traditional UDP send\n");
	}
#endif
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_LOAD_FUNCTION(mod_graylog2_load)
{
	*module_interface = switch_loadable_module_create_module_interface(pool, modname);

	memset(&globals, 0, sizeof(globals));
	globals.pool = pool;

	// define GELF JSON format mappings
	globals.gelf_format.version.name = "version";
	globals.gelf_format.version.value = "1.1";
	globals.gelf_format.host.name = "host";
	globals.gelf_format.timestamp.name = "timestamp";
	globals.gelf_format.timestamp_divisor = 1000000; // convert microseconds to seconds
	globals.gelf_format.level.name = "level";
	globals.gelf_format.ident.name = "_ident";
	globals.gelf_format.ident.value = "freeswitch";
	globals.gelf_format.pid.name = "_pid";
	globals.gelf_format.pid.value = switch_core_sprintf(pool, "%d", (int)getpid());
	globals.gelf_format.uuid.name = "_uuid";
	globals.gelf_format.file.name = "_file";
	globals.gelf_format.line.name = "_line";
	globals.gelf_format.function.name = "_function";
	globals.gelf_format.full_message.name = "full_message";
	globals.gelf_format.short_message.name = "short_message";
	globals.gelf_format.custom_field_prefix = "_";
	globals.gelf_format.sequence.name = "_sequence";

	switch_event_create_plain(&globals.session_fields, SWITCH_EVENT_CHANNEL_DATA);

	if (do_config() != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_TERM;
	}

	switch_thread_rwlock_create(&globals.shutdown_rwlock, pool);
	switch_queue_create(&globals.log_queue, 25000, pool);

	start_deliver_graylog2_thread(globals.pool);
	switch_log_bind_logger(mod_graylog2_logger, SWITCH_LOG_DEBUG, SWITCH_FALSE);

	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_graylog2_shutdown)
{
	switch_log_unbind_logger(mod_graylog2_logger);
	stop_deliver_graylog2_thread();
	if (globals.session_fields) {
		switch_event_destroy(&globals.session_fields);
	}
	return SWITCH_STATUS_SUCCESS;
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
