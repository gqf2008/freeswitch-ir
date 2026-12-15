/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2010, Mathieu Parent <math.parent@gmail.com>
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
 * Mathieu Parent <math.parent@gmail.com>
 * Portions created by the Initial Developer are Copyright (C)
 * the Initial Developer. All Rights Reserved.
 *
 * Contributor(s):
 *
 * Mathieu Parent <math.parent@gmail.com>
 *
 *
 * mod_skinny.c -- Skinny Call Control Protocol (SCCP) Endpoint Module
 *
 */
#include <switch.h>
#include "mod_skinny.h"
#include "skinny_protocol.h"
#include "skinny_server.h"
#include "skinny_tables.h"
#include "skinny_api.h"

SWITCH_MODULE_LOAD_FUNCTION(mod_skinny_load);
SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_skinny_shutdown);

SWITCH_MODULE_DEFINITION(mod_skinny, mod_skinny_load, mod_skinny_shutdown, NULL);

switch_endpoint_interface_t *skinny_endpoint_interface;

skinny_globals_t skinny_globals;

/* Strict io-uring toggle parser shared by XML and environment settings.
 * Returns 1 if value is a recognised true/false token, 0 otherwise. */
static int skinny_parse_io_uring_toggle(const char *value, int *enabled)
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

static int skinny_listener_io_quarantined(listener_t *listener)
{
	return listener && __atomic_load_n(&listener->io_quarantined, __ATOMIC_ACQUIRE) != 0;
}

static int skinny_profile_accept_quarantined(skinny_profile_t *profile)
{
	return profile && __atomic_load_n(&profile->io_accept_quarantined, __ATOMIC_ACQUIRE) != 0;
}

/*****************************************************************************/
/* OPTIONAL io_uring SOCKET IO (Linux, opt-in)                               */
/*****************************************************************************/
/*
 * mod_skinny keeps its per-connection blocking-thread model.  When enabled
 * with the profile parameter "io-uring" or the FS_SKINNY_IO_URING
 * environment variable, self-managed TCP accept/read/write operations are
 * submitted through raw io_uring syscalls from the same threads that
 * previously blocked in accept()/read()/write().  Toggle parsing is strict
 * (1/true/yes/on and 0/false/no/off, case-insensitive); XML sets the base
 * value (default off), a valid non-empty environment value overrides XML, and
 * an invalid or empty environment value leaves the XML value unchanged.
 *
 * Design / ownership rules:
 *  - Each blocking worker owns its ring (one accept ring for the profile
 *    accept thread, one read ring per listener thread, one send ring per
 *    listener guarded by send_mutex).  Nothing is shared without a lock.
 *  - Every submitted request has a unique, monotonically increasing
 *    user_data generation.  CQEs are only accepted when user_data matches
 *    the request currently being waited for; stale/canceled completions are
 *    ignored.
 *  - Kernel-targeted data buffers, accept_addr and timeout_ts are owned by
 *    the ring, not the caller's stack.  wait_op() reaps the operation and any
 *    timeout/cancel requests before returning.  On timeout it submits
 *    IORING_OP_ASYNC_CANCEL, retries transient cancel results, and waits for
 *    the target's CQE.  If cancel is unsupported
 *    (EINVAL/ENOSYS/EOPNOTSUPP/EPERM/EACCES) or the ring fails while a request
 *    is still pending, the ring and its kernel-referenced allocations are
 *    abandoned/leaked intentionally rather than freed under a pending kernel
 *    request.
 *  - Socket fd lookup and request submission happen under profile->sock_mutex
 *    (the same lock close_socket() uses), so the fd cannot be closed and
 *    reused between lookup and submission.  Waiting happens outside the lock
 *    so shutdown() can wake a pending request.
 *  - An abandoned/leaked ring sticky-quarantines the owning listener (or
 *    profile accept listener): the socket fd is never closed/reused while the
 *    kernel may still own a request, and traditional recv/send/accept is
 *    refused on that socket to prevent duplicate or reordered bytes.
 *  - EINTR/EAGAIN are retried; partial writes are advanced and retried;
 *    connection EOF (0 bytes) maps to SWITCH_STATUS_FALSE; timeouts return
 *    SWITCH_STATUS_TIMEOUT.
 *  - <linux/io_uring.h> availability is probed with __has_include (with no
 *    unconditional include fallback), and the setup/enter syscall numbers
 *    must be defined.  The required opcodes (including ASYNC_CANCEL) are
 *    verified at ring creation via IORING_REGISTER_PROBE.  If the header or
 *    syscall numbers are missing, setup/probe fails, or an opcode is rejected
 *    (EINVAL/ENOSYS/EOPNOTSUPP/EPERM/EACCES), io_uring is disabled and the
 *    listener falls back to the original APR/switch_socket path.  The
 *    traditional path is also the default when the toggle is off or on
 *    non-Linux builds.
 */
#if defined(__linux__) && defined(__has_include)
# if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#  include <linux/io_uring.h>
#  include <sys/syscall.h>
#  if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#   define SKINNY_HAVE_IO_URING 1
#  endif
# endif
#endif

#if defined(SKINNY_HAVE_IO_URING)

#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef IORING_ENTER_GETEVENTS
#define IORING_ENTER_GETEVENTS (1U << 0)
#endif
#ifndef IORING_FEAT_SINGLE_MMAP
#define IORING_FEAT_SINGLE_MMAP (1U << 0)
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
#ifndef IORING_OP_SEND
#define IORING_OP_SEND 26
#endif
#ifndef IORING_OP_RECV
#define IORING_OP_RECV 27
#endif
#ifndef IORING_REGISTER_PROBE
#define IORING_REGISTER_PROBE 8
#endif
#ifndef IO_URING_OP_SUPPORTED
#define IO_URING_OP_SUPPORTED (1U << 0)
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

#define SKINNY_URING_ENTRIES 64
#define SKINNY_URING_PROBE_OPS 64

/* Sticky per-listener quarantine: once a ring is abandoned/leaked the kernel
 * may still own a request on this fd, so never mix traditional recv/send with
 * it and never close/reuse the fd.  shutdown() is not close(); it only wakes
 * local blocked waits while the socket remains quarantined and open. */
static void skinny_listener_quarantine(listener_t *listener, const char *reason)
{
	int expected = 0;

	if (!listener) {
		return;
	}
	if (!__atomic_compare_exchange_n(&listener->io_quarantined, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"skinny: listener[%s:%d @ %s:%d] io_uring state unresolved (%s); quarantining socket and refusing traditional socket IO\n",
			skinny_undef_str(listener->device_name), listener->device_instance,
			skinny_undef_str(listener->remote_ip), listener->remote_port,
			reason ? reason : "fatal ring error");
	if (listener->profile && listener->profile->sock_mutex) {
		switch_mutex_lock(listener->profile->sock_mutex);
		if (listener->sock) {
			switch_socket_shutdown(listener->sock, SWITCH_SHUTDOWN_READWRITE);
		}
		switch_mutex_unlock(listener->profile->sock_mutex);
	} else if (listener->sock) {
		switch_socket_shutdown(listener->sock, SWITCH_SHUTDOWN_READWRITE);
	}
}

/* Sticky profile-listener quarantine for an abandoned accept ring.  Detach the
 * listening handle without closing it; the profile thread keeps the temporary
 * pool (which owns the APR socket cleanup) alive so the fd is not closed or
 * reused. */
static void skinny_profile_accept_quarantine(skinny_profile_t *profile, const char *reason)
{
	int expected = 0;

	if (!profile) {
		return;
	}
	if (!__atomic_compare_exchange_n(&profile->io_accept_quarantined, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"skinny: profile[%s] accept io_uring state unresolved (%s); quarantining listening socket and refusing traditional accept\n",
			profile->name, reason ? reason : "fatal ring error");
	if (profile->sock_mutex) {
		switch_mutex_lock(profile->sock_mutex);
		profile->sock = NULL;
		switch_mutex_unlock(profile->sock_mutex);
	} else {
		profile->sock = NULL;
	}
}

struct skinny_uring_probe_op {
	uint8_t op;
	uint8_t resv;
	uint16_t flags;
	uint32_t resv2;
};

struct skinny_uring_probe {
	uint8_t last_op;
	uint8_t ops_len;
	uint16_t resv;
	uint32_t resv2[3];
	struct skinny_uring_probe_op ops[SKINNY_URING_PROBE_OPS];
};

/* Matches struct __kernel_timespec used by IORING_OP_TIMEOUT (16 bytes). */
struct skinny_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct skinny_io_uring {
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
	unsigned sq_tail_local;
	uint64_t next_ud;
	int broken;
	int leaked;
	char *stage_buf;
	size_t stage_cap;
	struct skinny_uring_timespec timeout_ts;
	struct sockaddr_storage accept_addr;
	socklen_t accept_addrlen;
};

static int skinny_uring_unsupported;

static int skinny_uring_is_disabled(void)
{
	return __atomic_load_n(&skinny_uring_unsupported, __ATOMIC_ACQUIRE);
}

/* CQE/error results that mean the kernel rejects the operation rather than a
 * fatal connection condition; -EPERM/-EACCES commonly come from seccomp or
 * io_uring_disabled and are treated as unsupported fallback too. */
static int skinny_uring_errno_unsupported(int err)
{
	return err == EINVAL || err == ENOSYS || err == EOPNOTSUPP || err == EPERM || err == EACCES;
}

static void skinny_uring_disable_available(const char *reason)
{
	int expected = 0;

	if (__atomic_compare_exchange_n(&skinny_uring_unsupported, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"skinny: io_uring unavailable (%s); falling back to traditional socket IO\n",
				reason ? reason : "unsupported");
	}
}

static uint64_t skinny_uring_next_ud(struct skinny_io_uring *r)
{
	uint64_t ud;

	do {
		ud = ++r->next_ud;
	} while (ud == 0);
	return ud;
}

static int skinny_uring_enter(struct skinny_io_uring *r, unsigned submit, unsigned min_complete)
{
	unsigned flags = min_complete ? IORING_ENTER_GETEVENTS : 0;
	unsigned pending = submit;
	long ret;

	if (!r || r->fd < 0) {
		return -1;
	}
	if (submit) {
		__atomic_store_n(r->sq_tail, r->sq_tail_local, __ATOMIC_RELEASE);
	}
	for (;;) {
		ret = syscall(__NR_io_uring_enter, r->fd, pending, min_complete, flags, NULL, 0);
		if (ret >= 0) {
			return (int) ret;
		}
		if (errno == EINTR || errno == EAGAIN) {
			if (pending) {
				unsigned head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
				/* If the kernel already consumed the SQE, retry only the wait. */
				pending = (head == r->sq_tail_local) ? 0 : 1;
			}
			continue;
		}
		if (errno == EBUSY) {
			switch_yield(1000);
			continue;
		}
		return -1;
	}
}

static int skinny_uring_probe(int fd)
{
#ifdef __NR_io_uring_register
	static const unsigned char required[] = {
		IORING_OP_TIMEOUT,
		IORING_OP_ACCEPT,
		IORING_OP_ASYNC_CANCEL,
		IORING_OP_SEND,
		IORING_OP_RECV
	};
	struct skinny_uring_probe *probe;
	long ret;
	size_t i;

	probe = calloc(1, sizeof(*probe));
	if (!probe) {
		return 0;
	}
	do {
		ret = syscall(__NR_io_uring_register, fd, IORING_REGISTER_PROBE, probe, SKINNY_URING_PROBE_OPS);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0) {
		free(probe);
		return 0;
	}
	for (i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
		unsigned op = required[i];
		if (op >= probe->ops_len || op > probe->last_op || !(probe->ops[op].flags & IO_URING_OP_SUPPORTED)) {
			free(probe);
			return 0;
		}
	}
	free(probe);
	return 1;
#else
	(void) fd;
	return 1;
#endif
}

static struct skinny_io_uring *skinny_uring_create(void)
{
	struct skinny_io_uring *r;
	struct io_uring_params p;
	size_t sq_sz, cq_sz;
	int fd;

	r = calloc(1, sizeof(*r));
	if (!r) {
		return NULL;
	}
	r->fd = -1;
	memset(&p, 0, sizeof(p));
	fd = (int) syscall(__NR_io_uring_setup, SKINNY_URING_ENTRIES, &p);
	if (fd < 0) {
		free(r);
		return NULL;
	}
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
	r->sqes_mem_sz = p.sq_entries * sizeof(struct io_uring_sqe);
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
	if (!skinny_uring_probe(fd)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"skinny: required io_uring opcodes unsupported; disabling io_uring\n");
		goto fail;
	}
	r->fd = fd;
	return r;

fail:
	if (r->sqes_mem) {
		munmap(r->sqes_mem, r->sqes_mem_sz);
	}
	if (r->cq_ring && r->cq_ring != r->sq_ring) {
		munmap(r->cq_ring, r->cq_ring_sz);
	}
	if (r->sq_ring) {
		munmap(r->sq_ring, r->sq_ring_sz);
	}
	close(fd);
	free(r);
	return NULL;
}

static void skinny_uring_destroy(struct skinny_io_uring *r)
{
	if (!r) {
		return;
	}
	if (r->leaked) {
		/* Pending kernel requests may still reference the ring mappings,
		 * timeout_ts, accept_addr or stage_buf.  Leak them intentionally. */
		return;
	}
	free(r->stage_buf);
	r->stage_buf = NULL;
	if (r->sqes_mem) {
		munmap(r->sqes_mem, r->sqes_mem_sz);
	}
	if (r->cq_ring && r->cq_ring != r->sq_ring) {
		munmap(r->cq_ring, r->cq_ring_sz);
	}
	if (r->sq_ring) {
		munmap(r->sq_ring, r->sq_ring_sz);
	}
	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
	free(r);
}

/* Fatal ring error with possible in-flight requests: do not close the ring or
 * free any kernel-referenced allocation (mappings, timeout_ts, accept_addr,
 * stage_buf).  Mark the ring broken so callers fall back or fail, and let
 * destroy() leak the ring intentionally. */
static void skinny_uring_abandon(struct skinny_io_uring *r, const char *reason)
{
	if (!r) {
		return;
	}
	if (!r->leaked) {
		r->leaked = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"skinny: abandoning io_uring ring (%s); leaking ring state to keep pending requests valid\n",
				reason ? reason : "fatal ring error");
	}
	r->broken = 1;
}

static void skinny_uring_kill(struct skinny_io_uring *r)
{
	skinny_uring_abandon(r, "fatal ring error");
}

static int skinny_uring_peek_cqe(struct skinny_io_uring *r, struct io_uring_cqe *out)
{
	unsigned head, tail;

	head = __atomic_load_n(r->cq_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE);
	if (head == tail) {
		return 0;
	}
	*out = r->cqes[head & *r->cq_mask];
	return 1;
}

static void skinny_uring_cqe_advance(struct skinny_io_uring *r)
{
	unsigned head;

	head = __atomic_load_n(r->cq_head, __ATOMIC_RELAXED);
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
}

/* Drain queued completions on an abandoned ring and return the result for
 * want_ud, if it completed before the ring was abandoned. */
static int skinny_uring_take_cqe(struct skinny_io_uring *r, uint64_t want_ud, int *out_res)
{
	struct io_uring_cqe cqe;
	int found = 0;
	int res = 0;

	if (!r) {
		return 0;
	}
	while (skinny_uring_peek_cqe(r, &cqe)) {
		uint64_t ud = cqe.user_data;
		int cqe_res = cqe.res;

		skinny_uring_cqe_advance(r);
		if (ud == want_ud && !found) {
			found = 1;
			res = cqe_res;
		}
	}
	if (found && out_res) {
		*out_res = res;
	}
	return found;
}

static struct io_uring_sqe *skinny_uring_get_sqe(struct skinny_io_uring *r)
{
	unsigned head, tail, idx;

	if (!r || r->fd < 0 || r->broken) {
		return NULL;
	}
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_tail_local - head >= r->entries) {
		unsigned pending = r->sq_tail_local - head;
		if (pending == 0 || skinny_uring_enter(r, pending, 0) < 0) {
			r->broken = 1;
			return NULL;
		}
		head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
		if (r->sq_tail_local - head >= r->entries) {
			return NULL;
		}
	}
	tail = r->sq_tail_local;
	idx = tail & *r->sq_mask;
	r->sq_array[idx] = idx;
	r->sq_tail_local = tail + 1;
	memset(&r->sqes[idx], 0, sizeof(r->sqes[idx]));
	return &r->sqes[idx];
}

static int skinny_uring_submit_sqe(struct skinny_io_uring *r, struct io_uring_sqe *sqe)
{
	unsigned tail_before;
	unsigned head;
	long ret;

	(void) sqe;
	if (!r || r->broken || r->fd < 0) {
		return -1;
	}
	tail_before = r->sq_tail_local - 1;
	__atomic_store_n(r->sq_tail, r->sq_tail_local, __ATOMIC_RELEASE);
	for (;;) {
		ret = syscall(__NR_io_uring_enter, r->fd, 1, 0, 0, NULL, 0);
		if (ret >= 0) {
			return 0;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno == EAGAIN || errno == EBUSY) {
			switch_yield(1000);
			continue;
		}
		break;
	}
	/*
	 * Submission failed.  If the kernel did not consume the SQE, withdraw it
	 * from the SQ ring so a later submission cannot use the caller's buffer
	 * after this function returns.  If it was consumed, mark the ring broken
	 * and refuse further use.
	 */
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (head == tail_before) {
		r->sq_tail_local = tail_before;
		__atomic_store_n(r->sq_tail, r->sq_tail_local, __ATOMIC_RELEASE);
	} else {
		/* The kernel may already own the SQE and its buffer; never let the
		   ring be unmapped/freed from under it. */
		skinny_uring_abandon(r, "submit completion state unknown");
	}
	return -1;
}

/* All kernel-touched buffers are owned by the ring.  If the ring has to be
 * abandoned because a request cannot be cancelled/reaped, these allocations
 * are leaked together with the ring instead of being freed under the kernel. */
static int skinny_uring_stage(struct skinny_io_uring *r, const void *src, switch_size_t len)
{
	char *nb;

	if (!r || r->broken || r->leaked) {
		return -1;
	}
	if (len > 0x7fffffffU) {
		len = 0x7fffffffU;
	}
	if (len == 0) {
		return 0;
	}
	if (r->stage_cap < len) {
		nb = realloc(r->stage_buf, len);
		if (!nb) {
			return -1;
		}
		r->stage_buf = nb;
		r->stage_cap = len;
	}
	if (src) {
		memcpy(r->stage_buf, src, len);
	}
	return 0;
}

static int skinny_uring_submit_read(struct skinny_io_uring *r, int fd, void *buf, switch_size_t len, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	(void) buf;
	if (skinny_uring_stage(r, NULL, len) != 0) {
		return -1;
	}
	sqe = skinny_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = skinny_uring_next_ud(r);
	if (len > 0x7fffffffU) {
		len = 0x7fffffffU;
	}
	sqe->opcode = IORING_OP_RECV;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) r->stage_buf;
	sqe->len = (uint32_t) len;
	sqe->user_data = ud;
	if (skinny_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int skinny_uring_submit_write(struct skinny_io_uring *r, int fd, const void *buf, switch_size_t len, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	if (skinny_uring_stage(r, buf, len) != 0) {
		return -1;
	}
	sqe = skinny_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = skinny_uring_next_ud(r);
	if (len > 0x7fffffffU) {
		len = 0x7fffffffU;
	}
	sqe->opcode = IORING_OP_SEND;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) r->stage_buf;
	sqe->len = (uint32_t) len;
	sqe->user_data = ud;
	if (skinny_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int skinny_uring_submit_accept(struct skinny_io_uring *r, int fd, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = skinny_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = skinny_uring_next_ud(r);
	memset(&r->accept_addr, 0, sizeof(r->accept_addr));
	r->accept_addrlen = sizeof(r->accept_addr);
	sqe->opcode = IORING_OP_ACCEPT;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) &r->accept_addr;
	sqe->off = (uint64_t) (uintptr_t) &r->accept_addrlen; /* addr2/addrlen pointer */
	sqe->user_data = ud;
	if (skinny_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int skinny_uring_submit_timeout(struct skinny_io_uring *r, int timeout_ms, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = skinny_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = skinny_uring_next_ud(r);
	r->timeout_ts.tv_sec = timeout_ms / 1000;
	r->timeout_ts.tv_nsec = (int64_t) (timeout_ms % 1000) * 1000000LL;
	sqe->opcode = IORING_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (uint64_t) (uintptr_t) &r->timeout_ts;
	sqe->len = 1; /* count: complete after one timeout */
	sqe->off = 0; /* reserved, must be zero */
	sqe->user_data = ud;
	if (skinny_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int skinny_uring_submit_cancel(struct skinny_io_uring *r, uint64_t target_ud, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = skinny_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = skinny_uring_next_ud(r);
	sqe->opcode = IORING_OP_ASYNC_CANCEL;
	sqe->fd = -1;
	sqe->addr = target_ud;
	sqe->user_data = ud;
	if (skinny_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int skinny_uring_wait_any(struct skinny_io_uring *r)
{
	struct io_uring_cqe cqe;
	long ret;

	if (!r || r->fd < 0) {
		return -1;
	}
	if (skinny_uring_peek_cqe(r, &cqe)) {
		return 0;
	}
	for (;;) {
		ret = syscall(__NR_io_uring_enter, r->fd, 0, 1, IORING_ENTER_GETEVENTS, NULL, 0);
		if (ret >= 0) {
			if (skinny_uring_peek_cqe(r, &cqe)) {
				return 0;
			}
			continue;
		}
		if (errno == EINTR) {
			continue;
		}
		if (errno == EAGAIN) {
			switch_yield(1000);
			continue;
		}
		return -1;
	}
}

/*
 * Wait for op_ud.  Optionally arm a relative timeout that cancels the pending
 * operation.  On the normal path both the operation and any timeout/cancel
 * requests are reaped before returning.  If the kernel rejects async cancel
 * (EINVAL/ENOSYS/EOPNOTSUPP/EPERM/EACCES) or a fatal ring error occurs while a
 * request is still pending, the ring is abandoned (intentionally leaked) so the kernel
 * never touches freed stage buffers, accept_addr or timeout_ts.
 * Returns 0 on completion (including timeout, flagged via *out_timed_out) or
 * -1 on a fatal ring error.
 */
static int skinny_uring_wait_op(struct skinny_io_uring *r, uint64_t op_ud, int timeout_ms, int *out_res, int *out_timed_out)
{
	struct io_uring_cqe cqe;
	uint64_t timeout_ud = 0;
	uint64_t cancel_ud = 0;
	uint64_t cancel_target = 0;
	int timeout_armed = 0;
	int have_op = 0;
	int op_res = 0;
	int have_timeout = 0;
	int timeout_res = 0;
	int cancel_kind = 0; /* 1 = canceling timeout, 2 = canceling operation */
	int cancel_state = 0; /* 0 = submit pending/retry, 1 = in flight, 2 = completed */
	int cancel_retries = 0;
	int cancel_submit_tries = 0;

	*out_res = 0;
	*out_timed_out = 0;

	if (timeout_ms > 0) {
		if (skinny_uring_submit_timeout(r, timeout_ms, &timeout_ud) != 0) {
			skinny_uring_abandon(r, "timeout submission failed");
			return -1;
		}
		timeout_armed = 1;
	}

	for (;;) {
		while (skinny_uring_peek_cqe(r, &cqe)) {
			uint64_t ud = cqe.user_data;
			int res = cqe.res;

			skinny_uring_cqe_advance(r);
			if (ud == op_ud) {
				have_op = 1;
				op_res = res;
			} else if (timeout_armed && ud == timeout_ud) {
				have_timeout = 1;
				timeout_res = res;
			} else if (cancel_state == 1 && ud == cancel_ud) {
				cancel_state = 2;
				if (skinny_uring_errno_unsupported(-res)) {
					/* Cancel is unsupported.  If the main operation already
					 * completed, only the timeout request remains pending and
					 * references r->timeout_ts; leak the ring so it stays valid
					 * while still returning the operation result. */
					if (cancel_kind == 1 && have_op) {
						skinny_uring_abandon(r, "async cancel unsupported");
						*out_res = op_res;
						return 0;
					}
					skinny_uring_abandon(r, "async cancel unsupported");
					return -1;
				}
				if (res == -EINTR || res == -EAGAIN || res == -EBUSY) {
					if (++cancel_retries > 16) {
						skinny_uring_abandon(r, "async cancel retries exhausted");
						return -1;
					}
					cancel_state = 0; /* retry submission */
				} else if (res < 0 && res != -ENOENT && res != -EALREADY) {
					/* Unexpected cancel failure: unless both target(s) were
					 * already reaped, do not free ring-referenced state. */
					if (!((cancel_kind == 2 && have_op) || (cancel_kind == 1 && have_op && have_timeout))) {
						skinny_uring_abandon(r, "async cancel failed");
						return -1;
					}
				}
				/* res >= 0, -ENOENT or -EALREADY: keep waiting for the target CQE. */
			}
			/* Ignore stale completions from earlier generations. */
		}

		if (cancel_kind == 2) {
			if (have_op && cancel_state != 1) {
				*out_res = op_res;
				*out_timed_out = (op_res == -ECANCELED) ? 1 : 0;
				return 0;
			}
		} else if (cancel_kind == 1) {
			if (have_op && have_timeout && cancel_state != 1) {
				*out_res = op_res;
				return 0;
			}
		} else if (have_op && (!timeout_armed || have_timeout)) {
			/* Completed concurrently without a cancellation request. */
			*out_res = op_res;
			return 0;
		} else if (have_op) {
			/* Operation won the race: cancel and reap the timeout request. */
			cancel_kind = 1;
			cancel_target = timeout_ud;
			cancel_state = 0;
		} else if (have_timeout) {
			if (timeout_res != -ETIME) {
				/* Timeout opcode rejected/failed while the main request is
				   still pending: abandon the ring instead of freeing its
				   kernel-referenced state. */
				skinny_uring_abandon(r, "timeout opcode failed");
				return -1;
			}
			/* Timeout expired: cancel the operation and wait for its CQE. */
			cancel_kind = 2;
			cancel_target = op_ud;
			cancel_state = 0;
		}

		if (cancel_kind && cancel_state == 0) {
			if (skinny_uring_submit_cancel(r, cancel_target, &cancel_ud) == 0) {
				cancel_state = 1;
				cancel_submit_tries = 0;
			} else if (r->broken || r->leaked) {
				skinny_uring_abandon(r, "cancel submission failed");
				return -1;
			} else if (++cancel_submit_tries >= 8) {
				skinny_uring_abandon(r, "cancel submission retries exhausted");
				return -1;
			} else {
				switch_yield(1000);
				continue;
			}
		}

		if (skinny_uring_wait_any(r) != 0) {
			skinny_uring_abandon(r, "ring wait failed");
			return -1;
		}
	}
}

static void skinny_uring_prepare_traditional(listener_t *listener)
{
	if (!listener || !listener->profile || listener->io_traditional_ready) {
		return;
	}
	switch_mutex_lock(listener->profile->sock_mutex);
	if (listener->sock && !listener->io_traditional_ready && !skinny_listener_io_quarantined(listener)) {
		if (listener->profile->non_blocking) {
			switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, TRUE);
		} else {
			switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, FALSE);
		}
		/* 200 ms matches the previous per-listener timeout. */
		switch_socket_timeout_set(listener->sock, 200000);
		listener->io_traditional_ready = 1;
	}
	switch_mutex_unlock(listener->profile->sock_mutex);
}

static void skinny_uring_fallback(listener_t *listener, const char *reason)
{
	if (!listener) {
		return;
	}
	skinny_uring_disable_available(reason);
	if (listener->io_ring) {
		if (listener->io_ring->broken || listener->io_ring->leaked) {
			skinny_listener_quarantine(listener, "read ring error");
			return;
		}
		skinny_uring_destroy(listener->io_ring);
		listener->io_ring = NULL;
	}
	if (skinny_listener_io_quarantined(listener)) {
		return;
	}
	skinny_uring_prepare_traditional(listener);
}

static switch_status_t skinny_uring_recv(listener_t *listener, char *buf, switch_size_t want, switch_size_t *got)
{
	struct skinny_io_uring *ring = listener->io_ring;
	uint64_t op_ud = 0;
	int fd = -1;
	int submitted = 0;
	int res = 0;
	int timed_out = 0;
	int err;

	*got = 0;
	if (skinny_listener_io_quarantined(listener) || !ring || ring->broken || ring->leaked || !listener->profile) {
		return SWITCH_STATUS_NOTIMPL;
	}
	switch_mutex_lock(listener->profile->sock_mutex);
	if (listener->sock) {
		fd = switch_socket_fd_get(listener->sock);
		if (fd >= 0) {
			submitted = (skinny_uring_submit_read(ring, fd, buf, want, &op_ud) == 0);
		}
	}
	switch_mutex_unlock(listener->profile->sock_mutex);
	if (!submitted) {
		return SWITCH_STATUS_NOTIMPL;
	}
	if (skinny_uring_wait_op(ring, op_ud, 200, &res, &timed_out) != 0) {
		skinny_uring_kill(ring);
		skinny_listener_quarantine(listener, "read ring failure");
		skinny_uring_disable_available("read ring failure");
		return SWITCH_STATUS_FALSE;
	}
	if (ring->broken || ring->leaked) {
		/* Operation completed but timeout/cancel ownership was not drained. */
		skinny_listener_quarantine(listener, "read ring abandoned");
		skinny_uring_disable_available("read ring abandoned");
		return SWITCH_STATUS_FALSE;
	}
	if (timed_out) {
		return SWITCH_STATUS_TIMEOUT;
	}
	if (res > 0) {
		switch_size_t n = (switch_size_t) res;
		if (n > want) {
			n = want;
		}
		if (n && ring->stage_buf) {
			memcpy(buf, ring->stage_buf, n);
		}
		*got = n;
		return SWITCH_STATUS_SUCCESS;
	}
	if (res == 0) {
		/* Peer closed the connection (same as APR_EOF in the traditional path). */
		return SWITCH_STATUS_FALSE;
	}
	err = -res;
	if (skinny_uring_errno_unsupported(err)) {
		return SWITCH_STATUS_NOTIMPL;
	}
	if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) {
		return SWITCH_STATUS_BREAK;
	}
	return (switch_status_t) err;
}

static switch_status_t skinny_uring_accept_op(skinny_profile_t *profile, struct skinny_io_uring *ring,
		int timeout_ms, switch_os_socket_t *out_fd, int *out_err)
{
	uint64_t op_ud = 0;
	int fd = -1;
	int submitted = 0;
	int res = 0;
	int timed_out = 0;
	int have_sock = 0;
	int err;

	*out_fd = (switch_os_socket_t) -1;
	*out_err = 0;
	if (!ring || ring->broken || ring->leaked || !profile) {
		return SWITCH_STATUS_NOTIMPL;
	}
	switch_mutex_lock(profile->sock_mutex);
	if (profile->sock) {
		have_sock = 1;
		fd = switch_socket_fd_get(profile->sock);
		if (fd >= 0) {
			submitted = (skinny_uring_submit_accept(ring, fd, &op_ud) == 0);
		}
	}
	switch_mutex_unlock(profile->sock_mutex);
	if (!submitted) {
		if (!have_sock) {
			return SWITCH_STATUS_FALSE;
		}
		return SWITCH_STATUS_NOTIMPL;
	}
	if (skinny_uring_wait_op(ring, op_ud, timeout_ms, &res, &timed_out) != 0) {
		int leaked_res = 0;

		skinny_uring_kill(ring);
		/* The kernel may have completed the accept before the ring was
		 * abandoned.  Reap any queued completion and close the accepted
		 * descriptor instead of leaking it. */
		if (skinny_uring_take_cqe(ring, op_ud, &leaked_res) && leaked_res >= 0) {
			close((int) leaked_res);
		}
		return SWITCH_STATUS_NOTIMPL;
	}
	if (timed_out) {
		return SWITCH_STATUS_TIMEOUT;
	}
	if (res >= 0) {
		*out_fd = (switch_os_socket_t) res;
		return SWITCH_STATUS_SUCCESS;
	}
	err = -res;
	if (skinny_uring_errno_unsupported(err)) {
		return SWITCH_STATUS_NOTIMPL;
	}
	*out_err = err;
	return SWITCH_STATUS_GENERR;
}

static void skinny_format_sockaddr(const struct sockaddr_storage *ss, char *ip, switch_size_t ip_len, switch_port_t *port)
{
	*port = 0;
	if (!ip || !ip_len) {
		return;
	}
	ip[0] = '\0';
	if (ss->ss_family == AF_INET) {
		const struct sockaddr_in *sin = (const struct sockaddr_in *) ss;
		inet_ntop(AF_INET, &sin->sin_addr, ip, (socklen_t) ip_len);
		*port = (switch_port_t) ntohs(sin->sin_port);
	} else if (ss->ss_family == AF_INET6) {
		const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *) ss;
		inet_ntop(AF_INET6, &sin6->sin6_addr, ip, (socklen_t) ip_len);
		*port = (switch_port_t) ntohs(sin6->sin6_port);
	}
}

#endif /* defined(SKINNY_HAVE_IO_URING) */

switch_status_t skinny_socket_recv(listener_t *listener, char *buf, switch_size_t *len)
{
	switch_size_t want;
	switch_socket_t *sock = NULL;

	if (!listener || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	want = *len;
	*len = 0;
	if (want == 0) {
		return SWITCH_STATUS_SUCCESS;
	}
	if (skinny_listener_io_quarantined(listener)) {
		return SWITCH_STATUS_FALSE;
	}
#if defined(SKINNY_HAVE_IO_URING)
	if (listener->io_ring && !skinny_uring_is_disabled()) {
		switch_size_t got = 0;
		switch_status_t st = skinny_uring_recv(listener, buf, want, &got);

		if (st != SWITCH_STATUS_NOTIMPL) {
			if (listener->io_ring && (listener->io_ring->broken || listener->io_ring->leaked) &&
					!skinny_listener_io_quarantined(listener)) {
				skinny_listener_quarantine(listener, "read ring abandoned");
			}
			if (skinny_listener_io_quarantined(listener)) {
				return SWITCH_STATUS_FALSE;
			}
			*len = got;
			return st;
		}
		if (listener->io_ring && (listener->io_ring->broken || listener->io_ring->leaked)) {
			/* Fatal ring error after submission: do not fall back to a second
			 * reader on a socket that may still have a pending request, and do
			 * not destroy a leaked ring that pending requests may reference. */
			skinny_listener_quarantine(listener, "read ring error");
			skinny_uring_disable_available("read ring error");
			return SWITCH_STATUS_FALSE;
		}
		skinny_uring_fallback(listener, "read unsupported");
		if (skinny_listener_io_quarantined(listener)) {
			return SWITCH_STATUS_FALSE;
		}
	}
	skinny_uring_prepare_traditional(listener);
#endif
	if (skinny_listener_io_quarantined(listener)) {
		return SWITCH_STATUS_FALSE;
	}
	switch_mutex_lock(listener->profile->sock_mutex);
	sock = listener->sock;
	switch_mutex_unlock(listener->profile->sock_mutex);
	if (!sock) {
		return SWITCH_STATUS_FALSE;
	}
	*len = want;
	return switch_socket_recv(sock, buf, len);
}

switch_status_t skinny_socket_send(listener_t *listener, const char *buf, switch_size_t *len)
{
	switch_size_t total;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	int send_locked = 0;
	switch_socket_t *sock = NULL;
#if defined(SKINNY_HAVE_IO_URING)
	switch_size_t sent = 0;
#endif

	if (!listener || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	total = *len;
	if (total == 0) {
		return SWITCH_STATUS_SUCCESS;
	}

	/* Serialize all writes to the listener socket, including the traditional
	 * fallback path, so PDUs from concurrent senders cannot interleave. */
	if (listener->send_mutex) {
		switch_mutex_lock(listener->send_mutex);
		send_locked = 1;
	}
	if (skinny_listener_io_quarantined(listener)) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
		goto unlock_send;
	}

#if defined(SKINNY_HAVE_IO_URING)
	if (listener->send_mutex && listener->io_ring && !skinny_uring_is_disabled()) {
		int fallback = __atomic_load_n(&listener->send_ring_failed, __ATOMIC_ACQUIRE) ? 1 : 0;
		int disable_uring = 0;
		int ring_abandoned = 0;

		if (!fallback) {
			int has_sock;
			switch_mutex_lock(listener->profile->sock_mutex);
			has_sock = (listener->sock != NULL);
			switch_mutex_unlock(listener->profile->sock_mutex);
			if (!has_sock) {
				status = SWITCH_STATUS_FALSE;
				*len = 0;
				goto unlock_send;
			}
			if (!listener->send_ring && !__atomic_load_n(&listener->send_ring_failed, __ATOMIC_ACQUIRE)) {
				listener->send_ring = skinny_uring_create();
				if (!listener->send_ring) {
					__atomic_store_n(&listener->send_ring_failed, 1, __ATOMIC_RELEASE);
				}
			}
			if (!listener->send_ring) {
				fallback = 1;
			}
		}
		if (!fallback) {
			while (sent < total) {
				uint64_t op_ud = 0;
				int fd = -1;
				int submitted = 0;
				int have_sock = 0;
				int res = 0;
				int timed_out = 0;
				int err;

				if (skinny_listener_io_quarantined(listener)) {
					ring_abandoned = 1;
					status = SWITCH_STATUS_FALSE;
					break;
				}
				switch_mutex_lock(listener->profile->sock_mutex);
				if (listener->sock) {
					have_sock = 1;
					fd = switch_socket_fd_get(listener->sock);
					if (fd >= 0) {
						submitted = (skinny_uring_submit_write(listener->send_ring, fd, buf + sent,
									total - sent, &op_ud) == 0);
					}
				}
				switch_mutex_unlock(listener->profile->sock_mutex);
				if (!have_sock) {
					status = SWITCH_STATUS_FALSE;
					break;
				}
				if (!submitted) {
					if (listener->send_ring->broken || listener->send_ring->leaked) {
						skinny_uring_kill(listener->send_ring);
						ring_abandoned = 1;
						status = SWITCH_STATUS_FALSE;
					} else if (sent == 0) {
						fallback = 1;
					} else {
						status = SWITCH_STATUS_FALSE;
					}
					disable_uring = 1;
					break;
				}
				if (skinny_uring_wait_op(listener->send_ring, op_ud, 200, &res, &timed_out) != 0) {
					skinny_uring_kill(listener->send_ring);
					ring_abandoned = 1;
					status = SWITCH_STATUS_FALSE;
					disable_uring = 1;
					break;
				}
				if (listener->send_ring->broken || listener->send_ring->leaked) {
					ring_abandoned = 1;
					status = SWITCH_STATUS_FALSE;
					disable_uring = 1;
					break;
				}
				if (timed_out) {
					status = SWITCH_STATUS_TIMEOUT;
					break;
				}
				if (res > 0) {
					sent += (switch_size_t) res;
					continue;
				}
				if (res == 0) {
					status = SWITCH_STATUS_FALSE;
					break;
				}
				err = -res;
				if (skinny_uring_errno_unsupported(err)) {
					if (sent == 0) {
						fallback = 1;
					} else {
						status = SWITCH_STATUS_FALSE;
					}
					disable_uring = 1;
					break;
				}
				if (err == EINTR) {
					continue;
				}
				if (err == EAGAIN || err == EWOULDBLOCK) {
					switch_yield(10000);
					continue;
				}
				status = (switch_status_t) err;
				break;
			}
			if (ring_abandoned || skinny_listener_io_quarantined(listener)) {
				/* Never destroy a leaked ring or mix traditional writes on a
				 * socket that may still have a kernel-owned request. */
				skinny_listener_quarantine(listener, "write ring abandoned");
				disable_uring = 1;
			} else if (fallback || disable_uring) {
				if (listener->send_ring) {
					if (listener->send_ring->broken || listener->send_ring->leaked) {
						skinny_listener_quarantine(listener, "write ring error");
						ring_abandoned = 1;
					} else {
						skinny_uring_destroy(listener->send_ring);
					}
					listener->send_ring = NULL;
				}
				__atomic_store_n(&listener->send_ring_failed, 1, __ATOMIC_RELEASE);
			}
		}
		if (disable_uring) {
			skinny_uring_disable_available("write failed or unsupported");
		}
		if (ring_abandoned || skinny_listener_io_quarantined(listener)) {
			*len = sent;
			status = SWITCH_STATUS_FALSE;
			goto unlock_send;
		}
		if (!fallback) {
			*len = sent;
			goto unlock_send;
		}
		if (skinny_listener_io_quarantined(listener)) {
			*len = sent;
			status = SWITCH_STATUS_FALSE;
			goto unlock_send;
		}
	}
	skinny_uring_prepare_traditional(listener);
	if (skinny_listener_io_quarantined(listener)) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
		goto unlock_send;
	}
#endif
	if (skinny_listener_io_quarantined(listener)) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
		goto unlock_send;
	}
	switch_mutex_lock(listener->profile->sock_mutex);
	sock = listener->sock;
	switch_mutex_unlock(listener->profile->sock_mutex);
	if (!sock) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
	} else {
		status = switch_socket_send(sock, buf, len);
	}
unlock_send:
	if (send_locked) {
		switch_mutex_unlock(listener->send_mutex);
	}
	return status;
}

/*****************************************************************************/
/* SQL TABLES */
/*****************************************************************************/
static char devices_sql[] =
"CREATE TABLE skinny_devices (\n"
"   name             VARCHAR(16),\n"
"   user_id          INTEGER,\n"
"   instance         INTEGER,\n"
"   ip               VARCHAR(15),\n"
"   type             INTEGER,\n"
"   max_streams      INTEGER,\n"
"   port             INTEGER,\n"
"   codec_string     VARCHAR(255),\n"
"   headset          INTEGER,\n"
"   handset          INTEGER,\n"
"   speaker          INTEGER\n"
");\n";

static char lines_sql[] =
"CREATE TABLE skinny_lines (\n"
"   device_name          VARCHAR(16),\n"
"   device_instance      INTEGER,\n"
"   position             INTEGER,\n"
"   line_instance        INTEGER,\n"
"   label                VARCHAR(40),\n"
"   value                VARCHAR(24),\n"
"   caller_name          VARCHAR(44),\n"
"   ring_on_idle         INTEGER,\n"
"   ring_on_active       INTEGER,\n"
"   busy_trigger         INTEGER,\n"
"   forward_all          VARCHAR(255),\n"
"   forward_busy         VARCHAR(255),\n"
"   forward_noanswer     VARCHAR(255),\n"
"   noanswer_duration    INTEGER\n"
");\n";

static char buttons_sql[] =
"CREATE TABLE skinny_buttons (\n"
"   device_name      VARCHAR(16),\n"
"   device_instance  INTEGER,\n"
"   position         INTEGER,\n"
"   type             INTEGER,\n"
"   label            VARCHAR(40),\n"
"   value            VARCHAR(255),\n"
"   settings         VARCHAR(44)\n"
");\n";

static char active_lines_sql[] =
"CREATE TABLE skinny_active_lines (\n"
"   device_name      VARCHAR(16),\n"
"   device_instance  INTEGER,\n"
"   line_instance    INTEGER,\n"
"   channel_uuid     VARCHAR(256),\n"
"   call_id          INTEGER,\n"
"   call_state       INTEGER\n"
");\n";

/*****************************************************************************/
/* TEXT FUNCTIONS */
/*****************************************************************************/
char *skinny_format_message(const char *str)
{
	char *tmp;
	switch_size_t i;

	/* Look for \200, if found, next character indicates string id */
	char match = (char) 128;

	tmp = switch_mprintf("");

	if (zstr(str)) {
		return tmp;
	}

	for (i=0; i<strlen(str); i++)
	{
		char *old = tmp;

		if ( str[i] == match ) {
			if ( tmp[0] ) {
				tmp = switch_mprintf("%s [%s] ", old, skinny_textid2str(str[i+1]));
			} else {
				tmp = switch_mprintf("[%s] ", skinny_textid2str(str[i+1]));
			}
			switch_safe_free(old);
			i++;
		} else if ( !switch_isprint(str[i]) ) {
			tmp = switch_mprintf("%s\\x%.2X", old, str[i]);
			switch_safe_free(old);
		} else {
			tmp = switch_mprintf("%s%c", old, str[i]);
			switch_safe_free(old);
		}
	}

	return tmp;
}

/*****************************************************************************/
/* PROFILES FUNCTIONS */
/*****************************************************************************/
switch_status_t skinny_profile_dump(const skinny_profile_t *profile, switch_stream_handle_t *stream)
{
	const char *line = "=================================================================================================";
	switch_assert(profile);
	stream->write_function(stream, "%s\n", line);
	/* prefs */
	stream->write_function(stream, "Name              \t%s\n", profile->name);
	stream->write_function(stream, "Domain Name       \t%s\n", profile->domain);
	stream->write_function(stream, "IP                \t%s\n", profile->ip);
	stream->write_function(stream, "Port              \t%d\n", profile->port);
	stream->write_function(stream, "Dialplan          \t%s\n", profile->dialplan);
	stream->write_function(stream, "Context           \t%s\n", profile->context);
	stream->write_function(stream, "Patterns-Dialplan \t%s\n", profile->patterns_dialplan);
	stream->write_function(stream, "Patterns-Context  \t%s\n", profile->patterns_context);
	stream->write_function(stream, "Keep-Alive        \t%d\n", profile->keep_alive);
	stream->write_function(stream, "Digit-Timeout     \t%d\n", profile->digit_timeout);
	stream->write_function(stream, "Date-Format       \t%s\n", profile->date_format);
	stream->write_function(stream, "DBName            \t%s\n", profile->dbname ? profile->dbname : switch_str_nil(profile->odbc_dsn));
	stream->write_function(stream, "Debug             \t%d\n", profile->debug);
	stream->write_function(stream, "Auto-Restart      \t%d\n", profile->auto_restart);
	stream->write_function(stream, "Non-Blocking      \t%d\n", profile->non_blocking);
	stream->write_function(stream, "IO-uring          \t%d\n", __atomic_load_n(&profile->io_uring, __ATOMIC_ACQUIRE));
	/* stats */
	stream->write_function(stream, "CALLS-IN          \t%d\n", profile->ib_calls);
	stream->write_function(stream, "FAILED-CALLS-IN   \t%d\n", profile->ib_failed_calls);
	stream->write_function(stream, "CALLS-OUT         \t%d\n", profile->ob_calls);
	stream->write_function(stream, "FAILED-CALLS-OUT  \t%d\n", profile->ob_failed_calls);
	/* listener */
	stream->write_function(stream, "Listener-Threads  \t%d\n", profile->listener_threads);
	stream->write_function(stream, "Ext-Voicemail     \t%s\n", profile->ext_voicemail);
	stream->write_function(stream, "Ext-Redial        \t%s\n", profile->ext_redial);
	stream->write_function(stream, "Ext-MeetMe        \t%s\n", profile->ext_meetme);
	stream->write_function(stream, "Ext-PickUp        \t%s\n", profile->ext_pickup);
	stream->write_function(stream, "Ext-CFwdAll       \t%s\n", profile->ext_cfwdall);
	stream->write_function(stream, "%s\n", line);

	return SWITCH_STATUS_SUCCESS;
}


skinny_profile_t *skinny_find_profile(const char *profile_name)
{
	skinny_profile_t *profile;
	switch_mutex_lock(skinny_globals.mutex);
	profile = (skinny_profile_t *) switch_core_hash_find(skinny_globals.profile_hash, profile_name);
	switch_mutex_unlock(skinny_globals.mutex);
	return profile;
}

skinny_profile_t *skinny_find_profile_by_domain(const char *domain_name)
{

	switch_hash_index_t *hi;
	void *val;
	skinny_profile_t *profile = NULL, *tmp_profile;

	switch_mutex_lock(skinny_globals.mutex);
	for (hi = switch_core_hash_first(skinny_globals.profile_hash); hi; hi = switch_core_hash_next(&hi)) {
		switch_core_hash_this(hi, NULL, NULL, &val);
		tmp_profile = (skinny_profile_t *) val;

		switch_mutex_lock(tmp_profile->listener_mutex);
		if (!strcmp(tmp_profile->domain, domain_name)) {
			profile = tmp_profile;
		}
		switch_mutex_unlock(tmp_profile->listener_mutex);
		if (profile) {
			break;
		}
	}
	switch_safe_free(hi);
	switch_mutex_unlock(skinny_globals.mutex);

	return profile;
}

switch_status_t skinny_profile_find_listener_by_device_name(skinny_profile_t *profile, const char *device_name, listener_t **listener)
{
	listener_t *l;

	switch_mutex_lock(profile->listener_mutex);
	for (l = profile->listeners; l; l = l->next) {
		if (!strcmp(l->device_name, device_name)) {
			*listener = l;
		}
	}
	switch_mutex_unlock(profile->listener_mutex);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t skinny_profile_find_listener_by_device_name_and_instance(skinny_profile_t *profile, const char *device_name, uint32_t device_instance, listener_t **listener)
{
	listener_t *l;

	switch_mutex_lock(profile->listener_mutex);
	for (l = profile->listeners; l; l = l->next) {
		if (!strcmp(l->device_name, device_name) && (l->device_instance == device_instance)) {
			*listener = l;
		}
	}
	switch_mutex_unlock(profile->listener_mutex);

	return SWITCH_STATUS_SUCCESS;
}

struct skinny_profile_find_session_uuid_helper {
	skinny_profile_t *profile;
	char *channel_uuid;
	uint32_t line_instance;
};

int skinny_profile_find_session_uuid_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct skinny_profile_find_session_uuid_helper *helper = pArg;

	char *channel_uuid = argv[0];
	uint32_t line_instance = atoi(argv[1]);

	if(helper->channel_uuid == NULL) {
		helper->channel_uuid = switch_mprintf("%s", channel_uuid);
		helper->line_instance = line_instance;
	}

	return 0;
}

char * skinny_profile_find_session_uuid(skinny_profile_t *profile, listener_t *listener, uint32_t *line_instance_p, uint32_t call_id)
{
	struct skinny_profile_find_session_uuid_helper helper = {0};
	char *sql;
	char *device_condition = NULL;
	char *line_instance_condition = NULL;
	char *call_id_condition = NULL;

	switch_assert(profile);
	helper.profile = profile;
	helper.channel_uuid = NULL;

	if(listener) {
		device_condition = switch_mprintf("device_name='%q' AND device_instance=%d",
				listener->device_name, listener->device_instance);
	} else {
		device_condition = switch_mprintf("1=1");
	}
	switch_assert(device_condition);
	if(*line_instance_p > 0) {
		line_instance_condition = switch_mprintf("line_instance=%d", *line_instance_p);
	} else {
		line_instance_condition = switch_mprintf("1=1");
	}
	switch_assert(line_instance_condition);
	if(call_id > 0) {
		call_id_condition = switch_mprintf("call_id=%d", call_id);
	} else {
		call_id_condition = switch_mprintf("1=1");
	}
	switch_assert(call_id_condition);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO,
					"Attempting to find active call with criteria (%s and %s and %s)\n",
					device_condition, line_instance_condition, call_id_condition);

	if((sql = switch_mprintf(
					"SELECT channel_uuid, line_instance "
					"FROM skinny_active_lines "
					"WHERE %s AND %s AND %s "
					"ORDER BY call_state, channel_uuid", /* off hook first */
					device_condition, line_instance_condition, call_id_condition
				))) {
		skinny_execute_sql_callback(profile, profile->sql_mutex, sql,
				skinny_profile_find_session_uuid_callback, &helper);
		switch_safe_free(sql);
	}
	switch_safe_free(device_condition);
	switch_safe_free(line_instance_condition);
	switch_safe_free(call_id_condition);
	*line_instance_p = helper.line_instance;
	return helper.channel_uuid;
}

#ifdef SWITCH_DEBUG_RWLOCKS
switch_core_session_t * skinny_profile_perform_find_session(skinny_profile_t *profile, listener_t *listener, uint32_t *line_instance_p, uint32_t call_id, const char *file, const char *func, int line)
#else
switch_core_session_t * skinny_profile_find_session(skinny_profile_t *profile, listener_t *listener, uint32_t *line_instance_p, uint32_t call_id)
#endif
{
	char *uuid;
	switch_core_session_t *result = NULL;
	uuid = skinny_profile_find_session_uuid(profile, listener, line_instance_p, call_id);

	if(!zstr(uuid)) {
#ifdef SWITCH_DEBUG_RWLOCKS
		result = switch_core_session_perform_locate(uuid, file, func, line);
#else
		result = switch_core_session_locate(uuid);
#endif
		if(!result) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"Unable to find session %s on %s:%d, line %d\n",
					uuid, listener->device_name, listener->device_instance, *line_instance_p);
		}
		switch_safe_free(uuid);
	}
	return result;
}

/*****************************************************************************/
/* SQL FUNCTIONS */
/*****************************************************************************/
switch_cache_db_handle_t *skinny_get_db_handle(skinny_profile_t *profile)
{
	switch_cache_db_handle_t *dbh = NULL;
	char *dsn;

	if (!zstr(profile->odbc_dsn)) {
		dsn = profile->odbc_dsn;
	} else {
		dsn = profile->dbname;
	}

	if (switch_cache_db_get_db_handle_dsn(&dbh, dsn) != SWITCH_STATUS_SUCCESS) {
		dbh = NULL;
	}

	return dbh;

}


switch_status_t skinny_execute_sql(skinny_profile_t *profile, char *sql, switch_mutex_t *mutex)
{
	switch_cache_db_handle_t *dbh = NULL;
	switch_status_t status = SWITCH_STATUS_FALSE;

	if (mutex) {
		switch_mutex_lock(mutex);
	}

	if (!(dbh = skinny_get_db_handle(profile))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error Opening DB\n");
		goto end;
	}

	status = switch_cache_db_execute_sql(dbh, sql, NULL);

end:

	switch_cache_db_release_db_handle(&dbh);

	if (mutex) {
		switch_mutex_unlock(mutex);
	}

	return status;
}

switch_bool_t skinny_execute_sql_callback(skinny_profile_t *profile, switch_mutex_t *mutex, char *sql, switch_core_db_callback_func_t callback,
		void *pdata)
{
	switch_bool_t ret = SWITCH_FALSE;
	char *errmsg = NULL;
	switch_cache_db_handle_t *dbh = NULL;

	if (mutex) {
		switch_mutex_lock(mutex);
	}

	if (!(dbh = skinny_get_db_handle(profile))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error Opening DB\n");
		goto end;
	}

	switch_cache_db_execute_sql_callback(dbh, sql, callback, pdata, &errmsg);

	if (errmsg) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "SQL ERR: [%s] %s\n", sql, errmsg);
		free(errmsg);
	}

end:

	switch_cache_db_release_db_handle(&dbh);

	if (mutex) {
		switch_mutex_unlock(mutex);
	}

	return ret;
}

/*****************************************************************************/
/* CHANNEL FUNCTIONS */
/*****************************************************************************/
void skinny_line_perform_set_state(const char *file, const char *func, int line, listener_t *listener, uint32_t line_instance, uint32_t call_id, uint32_t call_state)
{
	switch_event_t *event = NULL;
	switch_assert(listener);

	skinny_device_event(listener, &event, SWITCH_EVENT_CUSTOM, SKINNY_EVENT_CALL_STATE);
	switch_event_add_header(event, SWITCH_STACK_BOTTOM, "Skinny-Line-Instance", "%d", line_instance);
	switch_event_add_header(event, SWITCH_STACK_BOTTOM, "Skinny-Call-Id", "%d", call_id);
	switch_event_add_header(event, SWITCH_STACK_BOTTOM, "Skinny-Call-State", "%d", call_state);
	switch_event_fire(&event);
	send_call_state(listener, call_state, line_instance, call_id);

	skinny_log_l_ffl(listener, file, func, line, SWITCH_LOG_DEBUG,
			"Line %d, Call %d Change State to %s (%d)\n",
			line_instance, call_id,
			skinny_call_state2str(call_state), call_state);
}


struct skinny_line_get_state_helper {
	uint32_t call_state;
};

int skinny_line_get_state_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct skinny_line_get_state_helper *helper = pArg;
	if (helper->call_state == -1) {
		helper->call_state = atoi(argv[0]);
	}
	return 0;
}

uint32_t skinny_line_get_state(listener_t *listener, uint32_t line_instance, uint32_t call_id)
{
	char *line_instance_condition;
	char *call_id_condition;
	char *sql;
	struct skinny_line_get_state_helper helper = {0};

	switch_assert(listener);

	if(line_instance > 0) {
		line_instance_condition = switch_mprintf("line_instance=%d", line_instance);
	} else {
		line_instance_condition = switch_mprintf("1=1");
	}
	switch_assert(line_instance_condition);
	if(call_id > 0) {
		call_id_condition = switch_mprintf("call_id=%d", call_id);
	} else {
		call_id_condition = switch_mprintf("1=1");
	}
	switch_assert(call_id_condition);

	helper.call_state = -1;
	if ((sql = switch_mprintf(
					"SELECT call_state FROM skinny_active_lines "
					"WHERE device_name='%q' AND device_instance=%d "
					"AND %s AND %s "
					"ORDER BY call_state, channel_uuid", /* off hook first */
					listener->device_name, listener->device_instance,
					line_instance_condition, call_id_condition
				 ))) {
		skinny_execute_sql_callback(listener->profile, listener->profile->sql_mutex, sql, skinny_line_get_state_callback, &helper);
		switch_safe_free(sql);
	}
	switch_safe_free(line_instance_condition);
	switch_safe_free(call_id_condition);

	return helper.call_state;
}

struct skinny_line_count_active_helper {
	uint32_t count;
};

int skinny_line_count_active_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct skinny_line_count_active_helper *helper = pArg;
	helper->count++;
	return 0;
}

uint32_t skinny_line_count_active(listener_t *listener)
{
	char *sql;
	struct skinny_line_count_active_helper helper = {0};

	switch_assert(listener);

	helper.count = 0;
	if ((sql = switch_mprintf(
			"SELECT call_state FROM skinny_active_lines "
			"WHERE device_name='%q' AND device_instance=%d "
			"AND call_state not in (%d,%d,%d)",
			listener->device_name, listener->device_instance,
			SKINNY_ON_HOOK, SKINNY_IN_USE_REMOTELY, SKINNY_HOLD
			))) {

		skinny_execute_sql_callback(listener->profile, listener->profile->sql_mutex, sql, skinny_line_count_active_callback, &helper);
		switch_safe_free(sql);
	}

	return helper.count;
}

switch_status_t skinny_tech_set_codec(private_t *tech_pvt, int force)
{
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_channel_t *channel = switch_core_session_get_channel(tech_pvt->session);
	int resetting = 0;

	if (!tech_pvt->iananame) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_ERROR, "No audio codec available\n");
		switch_goto_status(SWITCH_STATUS_FALSE, end);
	}

	if (switch_core_codec_ready(&tech_pvt->read_codec)) {
		if (!force) {
			switch_goto_status(SWITCH_STATUS_SUCCESS, end);
		}
		if (strcasecmp(tech_pvt->read_impl.iananame, tech_pvt->iananame) ||
				tech_pvt->read_impl.samples_per_second != tech_pvt->rm_rate ||
				tech_pvt->codec_ms != (uint32_t)tech_pvt->read_impl.microseconds_per_packet / 1000) {

			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_DEBUG, "Changing Codec from %s@%dms to %s@%dms\n",
					tech_pvt->read_impl.iananame, tech_pvt->read_impl.microseconds_per_packet / 1000,
					tech_pvt->rm_encoding, tech_pvt->codec_ms);

			switch_core_session_lock_codec_write(tech_pvt->session);
			switch_core_session_lock_codec_read(tech_pvt->session);
			resetting = 1;
			switch_core_codec_destroy(&tech_pvt->read_codec);
			switch_core_codec_destroy(&tech_pvt->write_codec);
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_DEBUG, "Already using %s\n", tech_pvt->read_impl.iananame);
			switch_goto_status(SWITCH_STATUS_SUCCESS, end);
		}
	}

	if (switch_core_codec_init(&tech_pvt->read_codec,
							   tech_pvt->iananame,
							   NULL,
							   tech_pvt->rm_fmtp,
							   tech_pvt->rm_rate,
							   tech_pvt->codec_ms,
							   1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE | 0 /* TODO tech_pvt->profile->codec_flags */,
							   NULL, switch_core_session_get_pool(tech_pvt->session)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_ERROR, "Can't load codec?\n");
		switch_goto_status(SWITCH_STATUS_FALSE, end);
	}

	if (switch_core_codec_init(&tech_pvt->write_codec,
							   tech_pvt->iananame,
							   NULL,
							   tech_pvt->rm_fmtp,
							   tech_pvt->rm_rate,
							   tech_pvt->codec_ms,
							   1,
							   SWITCH_CODEC_FLAG_ENCODE | SWITCH_CODEC_FLAG_DECODE | 0 /* TODO tech_pvt->profile->codec_flags */,
							   NULL, switch_core_session_get_pool(tech_pvt->session)) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_ERROR, "Can't load codec?\n");
		switch_goto_status(SWITCH_STATUS_FALSE, end);
	}

	switch_assert(tech_pvt->read_codec.implementation);
	switch_assert(tech_pvt->write_codec.implementation);

	tech_pvt->read_impl = *tech_pvt->read_codec.implementation;
	tech_pvt->write_impl = *tech_pvt->write_codec.implementation;

	switch_core_session_set_read_impl(tech_pvt->session, tech_pvt->read_codec.implementation);
	switch_core_session_set_write_impl(tech_pvt->session, tech_pvt->write_codec.implementation);

	if (switch_rtp_ready(tech_pvt->rtp_session)) {
		switch_assert(tech_pvt->read_codec.implementation);

		if (switch_rtp_change_interval(tech_pvt->rtp_session,
					tech_pvt->read_impl.microseconds_per_packet,
					tech_pvt->read_impl.samples_per_packet
					) != SWITCH_STATUS_SUCCESS) {
			switch_channel_hangup(channel, SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER);
			switch_goto_status(SWITCH_STATUS_FALSE, end);
		}
	}

	tech_pvt->read_frame.rate = tech_pvt->rm_rate;
	//ms = tech_pvt->write_codec.implementation->microseconds_per_packet / 1000;

	if (!switch_core_codec_ready(&tech_pvt->read_codec)) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_ERROR, "Can't load codec?\n");
		switch_goto_status(SWITCH_STATUS_FALSE, end);
	}

	switch_channel_set_flag(channel, CF_AUDIO);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(tech_pvt->session), SWITCH_LOG_DEBUG, "Set Codec %s %s/%ld %d ms %d samples\n",
					  switch_channel_get_name(channel), tech_pvt->iananame, tech_pvt->rm_rate, tech_pvt->codec_ms,
			tech_pvt->read_impl.samples_per_packet);
	tech_pvt->read_frame.codec = &tech_pvt->read_codec;

	tech_pvt->write_codec.agreed_pt = tech_pvt->agreed_pt;
	tech_pvt->read_codec.agreed_pt = tech_pvt->agreed_pt;

	if (force != 2) {
		switch_core_session_set_read_codec(tech_pvt->session, &tech_pvt->read_codec);
		switch_core_session_set_write_codec(tech_pvt->session, &tech_pvt->write_codec);
	}

	/* TODO
	   tech_pvt->fmtp_out = switch_core_session_strdup(tech_pvt->session, tech_pvt->write_codec.fmtp_out);
	 */

	/* TODO
	   if (switch_rtp_ready(tech_pvt->rtp_session)) {
	   switch_rtp_set_default_payload(tech_pvt->rtp_session, tech_pvt->pt);
	   }
	 */

end:
	if (resetting) {
		switch_core_session_unlock_codec_write(tech_pvt->session);
		switch_core_session_unlock_codec_read(tech_pvt->session);
	}

	return status;
}

void tech_init(private_t *tech_pvt, skinny_profile_t *profile, switch_core_session_t *session)
{
	switch_assert(tech_pvt);
	switch_assert(session);

	tech_pvt->read_frame.data = tech_pvt->databuf;
	tech_pvt->read_frame.buflen = sizeof(tech_pvt->databuf);
	switch_mutex_init(&tech_pvt->mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));
	switch_mutex_init(&tech_pvt->flag_mutex, SWITCH_MUTEX_NESTED, switch_core_session_get_pool(session));
	tech_pvt->profile = profile;
	tech_pvt->call_id = ++profile->next_call_id;
	tech_pvt->party_id = tech_pvt->call_id;
	switch_core_session_set_private(session, tech_pvt);
	tech_pvt->session = session;
}

/*
   State methods they get called when the state changes to the specific state
   returning SWITCH_STATUS_SUCCESS tells the core to execute the standard state method next
   so if you fully implement the state you can return SWITCH_STATUS_FALSE to skip it.
 */
switch_status_t channel_on_init(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s CHANNEL INIT\n", switch_channel_get_name(channel));

	/* This does not set the state to routing like most modules do, this now happens in the default state handeler so return FALSE TO BLOCK IT*/
	return SWITCH_STATUS_FALSE;
}

struct channel_on_routing_helper {
	private_t *tech_pvt;
	listener_t *listener;
	uint32_t line_instance;
};

int channel_on_routing_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct channel_on_routing_helper *helper = pArg;
	listener_t *listener = NULL;
	char *label;

	char *device_name = argv[0];
	uint32_t device_instance = atoi(argv[1]);
	/* uint32_t position = atoi(argv[2]); */
	uint32_t line_instance = atoi(argv[3]);
	/* char *label = argv[4]; */
	/* char *value = argv[5]; */
	/* char *caller_name = argv[6]; */
	/* uint32_t ring_on_idle = atoi(argv[7]); */
	/* uint32_t ring_on_active = atoi(argv[8]); */
	/* uint32_t busy_trigger = atoi(argv[9]); */
	/* char *forward_all = argv[10]; */
	/* char *forward_busy = argv[11]; */
	/* char *forward_noanswer = argv[12]; */
	/* uint32_t noanswer_duration = atoi(argv[13]); */
	/* char *channel_uuid = argv[14]; */
	/* uint32_t call_id = atoi(argv[15]); */
	/* uint32_t call_state = atoi(argv[16]); */

	skinny_profile_find_listener_by_device_name_and_instance(helper->tech_pvt->profile, device_name, device_instance, &listener);
	if(listener) {
		if(!strcmp(device_name, helper->listener->device_name)
				&& (device_instance == helper->listener->device_instance)
				&& (line_instance == helper->line_instance)) {/* the calling line */
			helper->tech_pvt->caller_profile->dialplan = switch_core_strdup(helper->tech_pvt->caller_profile->pool, listener->profile->dialplan);
			helper->tech_pvt->caller_profile->context = switch_core_strdup(helper->tech_pvt->caller_profile->pool, listener->profile->context);
			send_dialed_number(listener, helper->tech_pvt->caller_profile->destination_number, line_instance, helper->tech_pvt->call_id);
			skinny_line_set_state(listener, line_instance, helper->tech_pvt->call_id, SKINNY_PROCEED);
			skinny_session_send_call_info(helper->tech_pvt->session, listener, line_instance);
			skinny_session_ring_out(helper->tech_pvt->session, listener, line_instance);
		} else {
			send_set_lamp(listener, SKINNY_BUTTON_LINE, line_instance, SKINNY_LAMP_ON);
			skinny_line_set_state(listener, line_instance, helper->tech_pvt->call_id, SKINNY_IN_USE_REMOTELY);
			send_select_soft_keys(listener, line_instance, helper->tech_pvt->call_id, SKINNY_KEY_SET_IN_USE_HINT, 0xffff);

			label = skinny_textid2raw(SKINNY_TEXTID_IN_USE_REMOTE);
			send_display_prompt_status(listener, 0, label, line_instance, helper->tech_pvt->call_id);
			switch_safe_free(label);

			skinny_session_send_call_info(helper->tech_pvt->session, listener, line_instance);
		}
	}
	return 0;
}

switch_status_t channel_on_routing(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_INBOUND) {
		skinny_action_t action;
		private_t *tech_pvt = switch_core_session_get_private(session);
		char *data = NULL;
		listener_t *listener = NULL;
		struct channel_on_routing_helper helper = {0};
		int digit_timeout;

		if(switch_test_flag(tech_pvt, TFLAG_FORCE_ROUTE)) {
			action = SKINNY_ACTION_PROCESS;
		} else {
			action = skinny_session_dest_match_pattern(session, &data);
		}
		switch(action) {
			case SKINNY_ACTION_PROCESS:
				skinny_profile_find_listener_by_device_name_and_instance(tech_pvt->profile,
						switch_channel_get_variable(channel, "skinny_device_name"),
						atoi(switch_channel_get_variable(channel, "skinny_device_instance")), &listener);
				if (listener) {
					helper.tech_pvt = tech_pvt;
					helper.listener = listener;
					helper.line_instance = atoi(switch_channel_get_variable(channel, "skinny_line_instance"));
					skinny_session_walk_lines(tech_pvt->profile, switch_core_session_get_uuid(session), channel_on_routing_callback, &helper);

					/* clear digit timeout time */
					listener->digit_timeout_time = 0;
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Could not find listener %s:%s for Channel %s\n",
							switch_channel_get_variable(channel, "skinny_device_name"), switch_channel_get_variable(channel, "skinny_device_instance"),
							switch_channel_get_name(channel));
				}

				/* Future bridge should go straight */
				switch_set_flag_locked(tech_pvt, TFLAG_FORCE_ROUTE);
				break;
			case SKINNY_ACTION_WAIT:
				/* for now, wait forever */
				switch_channel_set_state(channel, CS_HIBERNATE);
				skinny_profile_find_listener_by_device_name_and_instance(tech_pvt->profile,
						switch_channel_get_variable(channel, "skinny_device_name"),
						atoi(switch_channel_get_variable(channel, "skinny_device_instance")), &listener);

				if (listener) {
					digit_timeout = listener->profile->digit_timeout;
					if (!zstr(data)) {
						digit_timeout = atoi(data);
						if ( digit_timeout < 100 ) {
							digit_timeout *= 1000;
						}
					}

					listener->digit_timeout_time = switch_mono_micro_time_now() + digit_timeout * 1000;
				} else {
					switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Could not find listener %s:%s for Channel %s\n",
							switch_channel_get_variable(channel, "skinny_device_name"), switch_channel_get_variable(channel, "skinny_device_instance"),
							switch_channel_get_name(channel));

				}

				break;
			case SKINNY_ACTION_DROP:
			default:
				switch_channel_hangup(channel, SWITCH_CAUSE_UNALLOCATED_NUMBER);
		}
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s CHANNEL ROUTING\n", switch_channel_get_name(channel));

	return SWITCH_STATUS_SUCCESS;
}

struct channel_on_execute_helper {
	private_t *tech_pvt;
	listener_t *listener;
	uint32_t line_instance;
};

int channel_on_execute_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct channel_on_routing_helper *helper = pArg;
	listener_t *listener = NULL;

	char *device_name = argv[0];
	uint32_t device_instance = atoi(argv[1]);
	/* uint32_t position = atoi(argv[2]); */
	uint32_t line_instance = atoi(argv[3]);
	/* char *label = argv[4]; */
	/* char *value = argv[5]; */
	/* char *caller_name = argv[6]; */
	/* uint32_t ring_on_idle = atoi(argv[7]); */
	/* uint32_t ring_on_active = atoi(argv[8]); */
	/* uint32_t busy_trigger = atoi(argv[9]); */
	/* char *forward_all = argv[10]; */
	/* char *forward_busy = argv[11]; */
	/* char *forward_noanswer = argv[12]; */
	/* uint32_t noanswer_duration = atoi(argv[13]); */
	/* char *channel_uuid = argv[14]; */
	/* uint32_t call_id = atoi(argv[15]); */
	/* uint32_t call_state = atoi(argv[16]); */

	skinny_profile_find_listener_by_device_name_and_instance(helper->tech_pvt->profile, device_name, device_instance, &listener);
	if(listener) {
		if(!strcmp(device_name, helper->listener->device_name)
				&& (device_instance == helper->listener->device_instance)
				&& (line_instance == helper->line_instance)) {/* the calling line */
			helper->tech_pvt->caller_profile->dialplan = switch_core_strdup(helper->tech_pvt->caller_profile->pool, listener->profile->dialplan);
			helper->tech_pvt->caller_profile->context = switch_core_strdup(helper->tech_pvt->caller_profile->pool, listener->profile->context);

			send_stop_tone(listener, line_instance, helper->tech_pvt->call_id);
		} else {
		}
	}
	return 0;
}

switch_status_t channel_on_execute(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);

	if (switch_channel_direction(channel) == SWITCH_CALL_DIRECTION_INBOUND) {
		private_t *tech_pvt = switch_core_session_get_private(session);
		listener_t *listener = NULL;
		struct channel_on_execute_helper helper = {0};

		skinny_profile_find_listener_by_device_name_and_instance(tech_pvt->profile,
				switch_channel_get_variable(channel, "skinny_device_name"),
				atoi(switch_channel_get_variable(channel, "skinny_device_instance")), &listener);
		if (listener) {
			helper.tech_pvt = tech_pvt;
			helper.listener = listener;
			helper.line_instance = atoi(switch_channel_get_variable(channel, "skinny_line_instance"));
			skinny_session_walk_lines(tech_pvt->profile, switch_core_session_get_uuid(session), channel_on_execute_callback, &helper);
		} else {
			switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Could not find listener %s:%s for Channel %s\n",
					switch_channel_get_variable(channel, "skinny_device_name"), switch_channel_get_variable(channel, "skinny_device_instance"),
					switch_channel_get_name(channel));
		}
	}
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s CHANNEL EXECUTE\n", switch_channel_get_name(channel));

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_on_destroy(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	private_t *tech_pvt = switch_core_session_get_private(session);

	if (tech_pvt) {
		if (switch_core_codec_ready(&tech_pvt->read_codec)) {
			switch_core_codec_destroy(&tech_pvt->read_codec);
		}

		if (switch_core_codec_ready(&tech_pvt->write_codec)) {
			switch_core_codec_destroy(&tech_pvt->write_codec);
		}

		if (switch_rtp_ready(tech_pvt->rtp_session)) {
			switch_rtp_destroy(&tech_pvt->rtp_session);
		}
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s CHANNEL DESTROY\n", switch_channel_get_name(channel));

	return SWITCH_STATUS_SUCCESS;
}

struct skinny_ring_active_calls_helper {
	private_t *tech_pvt;
	listener_t *listener;
};

int skinny_ring_active_calls_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct skinny_ring_active_calls_helper *helper = pArg;
	switch_core_session_t *session;

	/* char *device_name = argv[0]; */
	/* uint32_t device_instance = atoi(argv[1]); */
	/* uint32_t position = atoi(argv[2]); */
	uint32_t line_instance = atoi(argv[3]);
	/* char *label = argv[4]; */
	/* char *value = argv[5]; */
	/* char *caller_name = argv[6]; */
	uint32_t ring_on_idle = atoi(argv[7]);
	/* uint32_t ring_on_active = atoi(argv[8]); */
	/* uint32_t busy_trigger = atoi(argv[9]); */
	/* char *forward_all = argv[10]; */
	/* char *forward_busy = argv[11]; */
	/* char *forward_noanswer = argv[12]; */
	/* uint32_t noanswer_duration = atoi(argv[13]); */
	/* char *channel_uuid = argv[14]; */
	uint32_t call_id = atoi(argv[15]);
	/* uint32_t call_state = atoi(argv[16]); */

	session = skinny_profile_find_session(helper->listener->profile, helper->listener, &line_instance, call_id);

	if(session) {
		/* After going on-hook, start ringing if there is an active call in the SKINNY_RING_IN state */
		skinny_log_l(helper->listener, SWITCH_LOG_DEBUG, "Start Ringer for active Call ID (%d), Line Instance (%d), Line State (%d).\n", call_id, line_instance, skinny_line_get_state(helper->listener,line_instance, call_id));

		send_set_lamp(helper->listener, SKINNY_BUTTON_LINE, line_instance, SKINNY_LAMP_BLINK);

		if ( ring_on_idle ) {
			send_set_ringer(helper->listener, SKINNY_RING_INSIDE, SKINNY_RING_FOREVER, line_instance, call_id);
		} else {
			send_set_ringer(helper->listener, SKINNY_RING_FLASHONLY, SKINNY_RING_FOREVER, line_instance, call_id);
		}

		switch_core_session_rwunlock(session);
	}

	return 0;
}

switch_status_t skinny_ring_active_calls(listener_t *listener)
/* Look for all SKINNY active calls in the SKINNY_RING_IN state and tell them to start ringing */
{
	struct skinny_ring_active_calls_helper helper = {0};
	char *sql;

	helper.listener = listener;

	if ((sql = switch_mprintf(
                    "SELECT skinny_lines.*, channel_uuid, call_id, call_state "
                    "FROM skinny_active_lines "
                    "INNER JOIN skinny_lines "
                    "ON skinny_active_lines.device_name = skinny_lines.device_name "
                    "AND skinny_active_lines.device_instance = skinny_lines.device_instance "
                    "AND skinny_active_lines.line_instance = skinny_lines.line_instance "
                    "WHERE skinny_lines.device_name='%q' AND skinny_lines.device_instance=%d "
                    "AND (call_state=%d)",
                    listener->device_name, listener->device_instance, SKINNY_RING_IN))) {
		skinny_execute_sql_callback(listener->profile, listener->profile->sql_mutex, sql, skinny_ring_active_calls_callback, &helper);
		switch_safe_free(sql);
	}

	return SWITCH_STATUS_SUCCESS;
}

struct channel_on_hangup_helper {
	private_t *tech_pvt;
	switch_call_cause_t cause;
};

int channel_on_hangup_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	struct channel_on_hangup_helper *helper = pArg;
	listener_t *listener = NULL;
	char *label;

	char *device_name = argv[0];
	uint32_t device_instance = atoi(argv[1]);
	/* uint32_t position = atoi(argv[2]); */
	uint32_t line_instance = atoi(argv[3]);
	/* char *label = argv[4]; */
	/* char *value = argv[5]; */
	/* char *caller_name = argv[6]; */
	/* uint32_t ring_on_idle = atoi(argv[7]); */
	/* uint32_t ring_on_active = atoi(argv[8]); */
	/* uint32_t busy_trigger = atoi(argv[9]); */
	/* char *forward_all = argv[10]; */
	/* char *forward_busy = argv[11]; */
	/* char *forward_noanswer = argv[12]; */
	/* uint32_t noanswer_duration = atoi(argv[13]); */
	/* char *channel_uuid = argv[14]; */
	uint32_t call_id = atoi(argv[15]);
	uint32_t call_state = atoi(argv[16]);

	skinny_profile_find_listener_by_device_name_and_instance(helper->tech_pvt->profile, device_name, device_instance, &listener);
	if(listener) {
		if((call_state == SKINNY_PROCEED) || (call_state == SKINNY_CONNECTED)) { /* calling parties */
			send_stop_tone(listener, line_instance, call_id);
			send_set_lamp(listener, SKINNY_BUTTON_LINE, line_instance, SKINNY_LAMP_OFF);
			send_clear_prompt_status(listener, line_instance, call_id);
		}
		send_set_lamp(listener, SKINNY_BUTTON_LINE, line_instance, SKINNY_LAMP_OFF);

		if((call_state == SKINNY_PROCEED) || (call_state == SKINNY_RING_OUT) || (call_state == SKINNY_CONNECTED)) { /* calling parties */
			switch (helper->cause) {
				case SWITCH_CAUSE_UNALLOCATED_NUMBER:
					send_start_tone(listener, SKINNY_TONE_REORDER, 0, line_instance, call_id);
					skinny_session_send_call_info(helper->tech_pvt->session, listener, line_instance);
					label = skinny_textid2raw(SKINNY_TEXTID_UNKNOWN_NUMBER);
					send_display_prompt_status(listener, 0, label, line_instance, call_id);
					switch_safe_free(label);
					break;
				case SWITCH_CAUSE_USER_BUSY:
					send_start_tone(listener, SKINNY_TONE_BUSYTONE, 0, line_instance, call_id);
					label = skinny_textid2raw(SKINNY_TEXTID_BUSY);
					send_display_prompt_status(listener, 0, label, line_instance, call_id);
					switch_safe_free(label);
					break;
				case SWITCH_CAUSE_NORMAL_CLEARING:
					send_clear_prompt_status(listener, line_instance, call_id);
					break;
				default:
					send_display_prompt_status(listener, 0, switch_channel_cause2str(helper->cause), line_instance, call_id);
			}

			skinny_session_stop_media(helper->tech_pvt->session, listener, line_instance);
		}

		skinny_line_set_state(listener, line_instance, call_id, SKINNY_ON_HOOK);
		send_select_soft_keys(listener, line_instance, call_id, SKINNY_KEY_SET_ON_HOOK, 0xffff);
		send_define_current_time_date(listener);
		listener->digit_timeout_time = 0;

		skinny_log_ls(listener, helper->tech_pvt->session, SWITCH_LOG_DEBUG,
			"channel_on_hangup_callback - cause=%s [%d], call_state = %s [%d]\n",
			switch_channel_cause2str(helper->cause), helper->cause,
			skinny_call_state2str(call_state), call_state);

		if ( call_state == SKINNY_RING_OUT && helper->cause == SWITCH_CAUSE_USER_BUSY )
		{
			// don't hang up speaker here
		}
		else if((call_state == SKINNY_PROCEED) || (call_state == SKINNY_RING_OUT) || (call_state == SKINNY_CONNECTED)) { /* calling parties */
			// This is NOT correct, but results in slightly better behavior than before
			// leaving note here to revisit.

			/* re-enabling for testing to bring back bad behavior */
			send_set_speaker_mode(listener, SKINNY_SPEAKER_OFF);
		}
		send_set_ringer(listener, SKINNY_RING_OFF, SKINNY_RING_FOREVER, line_instance, call_id);

        /* After hanging up this call, activate the ringer for any other active incoming calls */
        skinny_ring_active_calls(listener);
	}
	return 0;
}

switch_status_t channel_on_hangup(switch_core_session_t *session)
{
	struct channel_on_hangup_helper helper = {0};
	switch_channel_t *channel = switch_core_session_get_channel(session);
	switch_call_cause_t cause = switch_channel_get_cause(channel);
	private_t *tech_pvt = switch_core_session_get_private(session);
	char *sql;

	switch_clear_flag_locked(tech_pvt, TFLAG_IO);

	skinny_log_s(session, SWITCH_LOG_DEBUG, "%s CHANNEL HANGUP [%s]\n",
		switch_channel_get_name(channel), switch_channel_cause2str(cause));

	helper.tech_pvt= tech_pvt;
	helper.cause= cause;

	skinny_session_walk_lines(tech_pvt->profile, switch_core_session_get_uuid(session), channel_on_hangup_callback, &helper);
	if ((sql = switch_mprintf(
					"DELETE FROM skinny_active_lines WHERE channel_uuid='%q'",
					switch_core_session_get_uuid(session)
				 ))) {
		skinny_execute_sql(tech_pvt->profile, sql, tech_pvt->profile->sql_mutex);
		switch_safe_free(sql);
	}
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_kill_channel(switch_core_session_t *session, int sig)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	private_t *tech_pvt = switch_core_session_get_private(session);

	switch (sig) {
		case SWITCH_SIG_KILL:
			switch_channel_hangup(channel, SWITCH_CAUSE_NORMAL_CLEARING);
			break;
		case SWITCH_SIG_BREAK:
			if (switch_rtp_ready(tech_pvt->rtp_session)) {
				switch_rtp_break(tech_pvt->rtp_session);
			}
			break;
		default:
			break;
	}

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "%s CHANNEL KILL %d\n", switch_channel_get_name(channel), sig);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_on_exchange_media(switch_core_session_t *session)
{
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "CHANNEL LOOPBACK\n");
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_on_soft_execute(switch_core_session_t *session)
{
	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "CHANNEL TRANSMIT\n");
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_send_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf)
{
	private_t *tech_pvt = switch_core_session_get_private(session);
	switch_assert(tech_pvt != NULL);

	switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_DEBUG, "DTMF ON CALL %d [%c]\n", tech_pvt->call_id, dtmf->digit);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_read_frame(switch_core_session_t *session, switch_frame_t **frame, switch_io_flag_t flags, int stream_id)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	private_t *tech_pvt = switch_core_session_get_private(session);

	while (!(tech_pvt->read_codec.implementation && switch_rtp_ready(tech_pvt->rtp_session))) {
		if (switch_channel_ready(channel)) {
			switch_yield(10000);
		} else {
			return SWITCH_STATUS_GENERR;
		}
	}

	tech_pvt->read_frame.datalen = 0;
	switch_set_flag_locked(tech_pvt, TFLAG_READING);

	if (switch_test_flag(tech_pvt, TFLAG_IO)) {
		switch_status_t status;

		switch_assert(tech_pvt->rtp_session != NULL);
		tech_pvt->read_frame.datalen = 0;


		while (switch_test_flag(tech_pvt, TFLAG_IO) && tech_pvt->read_frame.datalen == 0) {
			tech_pvt->read_frame.flags = SFF_NONE;

			status = switch_rtp_zerocopy_read_frame(tech_pvt->rtp_session, &tech_pvt->read_frame, flags);
			if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_BREAK) {
				return SWITCH_STATUS_FALSE;
			}

			//payload = tech_pvt->read_frame.payload;

			if (switch_rtp_has_dtmf(tech_pvt->rtp_session)) {
				switch_dtmf_t dtmf = { 0 };
				switch_rtp_dequeue_dtmf(tech_pvt->rtp_session, &dtmf);
				switch_channel_queue_dtmf(channel, &dtmf);
			}


			if (tech_pvt->read_frame.datalen > 0) {
				size_t bytes = 0;
				int frames = 1;

				if (!switch_test_flag((&tech_pvt->read_frame), SFF_CNG)) {
					if ((bytes = tech_pvt->read_codec.implementation->encoded_bytes_per_packet)) {
						frames = (tech_pvt->read_frame.datalen / bytes);
					}
					tech_pvt->read_frame.samples = (int) (frames * tech_pvt->read_codec.implementation->samples_per_packet);
				}
				break;
			}
		}
	}

	switch_clear_flag_locked(tech_pvt, TFLAG_READING);

	if (tech_pvt->read_frame.datalen == 0) {
		*frame = NULL;
		return SWITCH_STATUS_GENERR;
	}

	*frame = &tech_pvt->read_frame;

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t channel_write_frame(switch_core_session_t *session, switch_frame_t *frame, switch_io_flag_t flags, int stream_id)
{
	private_t *tech_pvt = switch_core_session_get_private(session);
	//switch_frame_t *pframe;
	switch_status_t status = SWITCH_STATUS_SUCCESS;

	if (!switch_test_flag(tech_pvt, TFLAG_IO)) {
		return SWITCH_STATUS_FALSE;
	}
	switch_set_flag_locked(tech_pvt, TFLAG_WRITING);

	switch_rtp_write_frame(tech_pvt->rtp_session, frame);

	switch_clear_flag_locked(tech_pvt, TFLAG_WRITING);

	return status;

}

switch_status_t channel_answer_channel(switch_core_session_t *session)
{
	switch_channel_t *channel = switch_core_session_get_channel(session);
	private_t *tech_pvt = switch_core_session_get_private(session);
	listener_t *listener = NULL;

	skinny_profile_find_listener_by_device_name_and_instance(tech_pvt->profile,
			switch_channel_get_variable(channel, "skinny_device_name"),
			atoi(switch_channel_get_variable(channel, "skinny_device_instance")), &listener);
	if (listener) {
		int x = 0;
		skinny_session_start_media(session, listener, atoi(switch_channel_get_variable(channel, "skinny_line_instance")));
		/* Wait for media */
		while(!switch_test_flag(tech_pvt, TFLAG_IO)) {
			switch_cond_next();
			if (++x > 5000) {
				switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Wait tooo long to answer %s:%s\n",
						switch_channel_get_variable(channel, "skinny_device_name"), switch_channel_get_variable(channel, "skinny_device_instance"));
				return SWITCH_STATUS_FALSE;
			}
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_WARNING, "Unable to find listener to answer %s:%s\n",
				switch_channel_get_variable(channel, "skinny_device_name"), switch_channel_get_variable(channel, "skinny_device_instance"));
	}
	return SWITCH_STATUS_SUCCESS;
}


switch_status_t channel_receive_message(switch_core_session_t *session, switch_core_session_message_t *msg)
{
	private_t *tech_pvt = switch_core_session_get_private(session);

	switch (msg->message_id) {
		case SWITCH_MESSAGE_INDICATE_ANSWER:
			switch_clear_flag_locked(tech_pvt, TFLAG_EARLY_MEDIA);
			return channel_answer_channel(session);

		case SWITCH_MESSAGE_INDICATE_DISPLAY:
			skinny_session_send_call_info_all(session);
			return SWITCH_STATUS_SUCCESS;

		case SWITCH_MESSAGE_INDICATE_PROGRESS:
			if (!switch_test_flag(tech_pvt, TFLAG_EARLY_MEDIA)) {
				/* early media */
				switch_set_flag_locked(tech_pvt, TFLAG_EARLY_MEDIA);
				return channel_answer_channel(session);
			}
			return SWITCH_STATUS_SUCCESS;

		default:
			return SWITCH_STATUS_SUCCESS;

	}

}

/* Make sure when you have 2 sessions in the same scope that you pass the appropriate one to the routines
   that allocate memory or you will have 1 channel with memory allocated from another channel's pool!
 */
switch_call_cause_t channel_outgoing_channel(switch_core_session_t *session, switch_event_t *var_event,
		switch_caller_profile_t *outbound_profile,
		switch_core_session_t **new_session, switch_memory_pool_t **pool, switch_originate_flag_t flags, switch_call_cause_t *cancel_cause)
{
	switch_call_cause_t cause = SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
	switch_core_session_t *nsession = NULL;
	private_t *tech_pvt;

	char *profile_name, *dest;
	skinny_profile_t *profile = NULL;
	char *sql;
	char name[128];
	switch_channel_t *nchannel;
	switch_caller_profile_t *caller_profile;

	if (!outbound_profile || zstr(outbound_profile->destination_number)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "Invalid Destination\n");
		goto error;
	}

	if (!(nsession = switch_core_session_request(skinny_endpoint_interface, SWITCH_CALL_DIRECTION_OUTBOUND, flags, pool))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT, "Error Creating Session\n");
		goto error;
	}

	if (!(tech_pvt = (struct private_object *) switch_core_session_alloc(nsession, sizeof(*tech_pvt)))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_CRIT, "Error Creating Session private object\n");
		goto error;
	}

	if(!(profile_name = switch_core_session_strdup(nsession, outbound_profile->destination_number))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_CRIT, "Error Creating Session Info\n");
		goto error;
	}

	if (!(dest = strchr(profile_name, '/'))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid Skinny URL. Should be skinny/<profile>/<number>.\n");
		cause = SWITCH_CAUSE_INVALID_NUMBER_FORMAT;
		goto error;
	}
	*dest++ = '\0';

	if (!(profile = skinny_find_profile(profile_name))) {
		switch_log_printf(SWITCH_CHANNEL_SESSION_LOG(session), SWITCH_LOG_ERROR, "Invalid Profile %s\n", profile_name);
		cause = SWITCH_CAUSE_UNALLOCATED_NUMBER;
		goto error;
	}

	snprintf(name, sizeof(name), "SKINNY/%s/%s", profile->name, dest);

	nchannel = switch_core_session_get_channel(nsession);
	switch_channel_set_name(nchannel, name);

	tech_init(tech_pvt, profile, nsession);

	caller_profile = switch_caller_profile_clone(nsession, outbound_profile);
	switch_channel_set_caller_profile(nchannel, caller_profile);
	tech_pvt->caller_profile = caller_profile;

	if ((sql = switch_mprintf(
					"INSERT INTO skinny_active_lines "
					"(device_name, device_instance, line_instance, channel_uuid, call_id, call_state) "
					"SELECT device_name, device_instance, line_instance, '%q', %d, %d "
					"FROM skinny_lines "
					"WHERE value='%q'",
					switch_core_session_get_uuid(nsession), tech_pvt->call_id, SKINNY_ON_HOOK, dest
				 ))) {
		skinny_execute_sql(profile, sql, profile->sql_mutex);
		switch_safe_free(sql);
	}

	/* FIXME: ring_lines need BOND before switch_core_session_outgoing_channel() set it */
	if (session) {
		switch_channel_set_variable(switch_core_session_get_channel(session), SWITCH_SIGNAL_BOND_VARIABLE, switch_core_session_get_uuid(nsession));
		switch_channel_set_variable(nchannel, SWITCH_SIGNAL_BOND_VARIABLE, switch_core_session_get_uuid(session));
	}

	cause = skinny_ring_lines(tech_pvt, session);

	if(cause != SWITCH_CAUSE_SUCCESS) {
		goto error;
	}

	*new_session = nsession;

	/* ?? switch_channel_mark_ring_ready(channel); */

	if (switch_channel_get_state(nchannel) == CS_NEW) {
		switch_channel_set_state(nchannel, CS_INIT);
	}

	cause = SWITCH_CAUSE_SUCCESS;
	goto done;

error:
	if (nsession) {
		switch_core_session_destroy(&nsession);
	}

	if (pool) {
		*pool = NULL;
	}


done:

	if (profile) {
		if (cause == SWITCH_CAUSE_SUCCESS) {
			profile->ob_calls++;
		} else {
			profile->ob_failed_calls++;
		}
	}
	return cause;
}

switch_status_t channel_receive_event(switch_core_session_t *session, switch_event_t *event)
{
	return SWITCH_STATUS_SUCCESS;
}



switch_state_handler_table_t skinny_state_handlers = {
	/*.on_init */ channel_on_init,
	/*.on_routing */ channel_on_routing,
	/*.on_execute */ channel_on_execute,
	/*.on_hangup */ channel_on_hangup,
	/*.on_exchange_media */ channel_on_exchange_media,
	/*.on_soft_execute */ channel_on_soft_execute,
	/*.on_consume_media*/ NULL,
	/*.on_hibernate*/ NULL,
	/*.on_reset*/ NULL,
	/*.on_park*/ NULL,
	/*.on_reporting*/ NULL,
	/*.on_destroy*/ channel_on_destroy

};

switch_io_routines_t skinny_io_routines = {
	/*.outgoing_channel */ channel_outgoing_channel,
	/*.read_frame */ channel_read_frame,
	/*.write_frame */ channel_write_frame,
	/*.kill_channel */ channel_kill_channel,
	/*.send_dtmf */ channel_send_dtmf,
	/*.receive_message */ channel_receive_message,
	/*.receive_event */ channel_receive_event
};

/*****************************************************************************/
/* LISTENER FUNCTIONS */
/*****************************************************************************/

uint8_t listener_is_ready(listener_t *listener)
{
	return skinny_globals.running
		&& listener
		&& listener->sock
		&& switch_test_flag(listener, LFLAG_RUNNING)
		&& switch_test_flag(listener->profile, PFLAG_LISTENER_READY)
		&& !switch_test_flag(listener->profile, PFLAG_RESPAWN);
}

static void add_listener(listener_t *listener)
{
	skinny_profile_t *profile;
	switch_assert(listener);
	assert(listener->profile);
	profile = listener->profile;

	switch_mutex_lock(profile->listener_mutex);
	listener->next = profile->listeners;
	profile->listeners = listener;
	switch_mutex_unlock(profile->listener_mutex);
}

static void remove_listener(listener_t *listener)
{
	listener_t *l, *last = NULL;
	skinny_profile_t *profile;
	switch_assert(listener);
	assert(listener->profile);
	profile = listener->profile;

	switch_mutex_lock(profile->listener_mutex);
	for (l = profile->listeners; l; l = l->next) {
		if (l == listener) {
			if (last) {
				last->next = l->next;
			} else {
				profile->listeners = l->next;
			}
		}
		last = l;
	}
	switch_mutex_unlock(profile->listener_mutex);
}


static void walk_listeners(skinny_listener_callback_func_t callback, void *pvt)
{
	switch_hash_index_t *hi;
	void *val;
	skinny_profile_t *profile;

	/* walk listeners */
	switch_mutex_lock(skinny_globals.mutex);
	for (hi = switch_core_hash_first(skinny_globals.profile_hash); hi; hi = switch_core_hash_next(&hi)) {
		switch_core_hash_this(hi, NULL, NULL, &val);
		profile = (skinny_profile_t *) val;

		profile_walk_listeners(profile, callback, pvt);
	}
	switch_mutex_unlock(skinny_globals.mutex);
}

static int flush_listener_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	char *profile_name = argv[0];
	char *value = argv[1];
	char *domain_name = argv[2];
	char *device_name = argv[3];
	char *device_instance = argv[4];

	char *token = switch_mprintf("skinny/%q/%q/%q:%q", profile_name, value, device_name, device_instance);
	switch_core_del_registration(value, domain_name, token);
	switch_safe_free(token);

	return 0;
}

void skinny_lock_device_name(listener_t *listener, char *device_name)
{
	switch_time_t started = 0;
	unsigned int elapsed = 0;
	device_name_lock_t *dnl;

	if ( listener->profile->debug >= 9 ) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "lock device name '%s'\n", device_name);
	}

	started = switch_micro_time_now();

	/* global mutex on hash operations */
	switch_mutex_lock(listener->profile->device_name_lock_mutex);

	dnl = (device_name_lock_t *) switch_core_hash_find(listener->profile->device_name_lock_hash, device_name);
	if ( ! dnl ) {
		if ( listener->profile->debug >= 9 ) {
			skinny_log_l(listener, SWITCH_LOG_DEBUG, "creating device name lock for device name '%s'\n", device_name);
		}
		dnl = switch_core_alloc(listener->profile->pool, sizeof(*dnl));
		switch_mutex_init(&dnl->flag_mutex, SWITCH_MUTEX_NESTED, listener->profile->pool);
		switch_core_hash_insert(listener->profile->device_name_lock_hash, device_name, dnl);
	}

	switch_mutex_unlock(listener->profile->device_name_lock_mutex);

	if ( listener->profile->debug >= 9 ) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "setting device name lock for device name '%s'\n", device_name);
	}
	switch_set_flag_locked(dnl, DNLFLAG_INUSE);

	if ((elapsed = (unsigned int) ((switch_micro_time_now() - started) / 1000)) > 5) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "device name lock took more than 5ms for '%s' (%d)\n", device_name, elapsed);
	}

	if ( listener->profile->debug >= 9 ) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "locked device name '%s'\n", device_name);
	}
}

void skinny_unlock_device_name(listener_t *listener, char *device_name)
{
	switch_time_t started = 0;
	unsigned int elapsed = 0;
	device_name_lock_t *dnl;

	if ( listener->profile->debug >= 9 ) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "unlock device name '%s'\n", device_name);
	}

	started = switch_micro_time_now();

	/* global mutex on hash operations */
	switch_mutex_lock(listener->profile->device_name_lock_mutex);
	dnl = (device_name_lock_t *) switch_core_hash_find(listener->profile->device_name_lock_hash, device_name);
	switch_mutex_unlock(listener->profile->device_name_lock_mutex);

	if ( ! dnl ) {
		skinny_log_l(listener, SWITCH_LOG_WARNING, "request to unlock and no lock structure for '%s'\n", device_name);
		/* since it didn't exist, nothing to unlock, don't bother creating structure now */
	} else {
		if ( listener->profile->debug >= 9 ) {
			skinny_log_l(listener, SWITCH_LOG_DEBUG, "clearing device name lock on '%s'\n", device_name);
		}
		switch_clear_flag_locked(dnl, DNLFLAG_INUSE);
	}

	/* Should we clean up the lock structure here, or does it ever get reclaimed? I don't think memory is released
		so attempting to clear it up here likely would just result in a leak. */

	if ((elapsed = (unsigned int) ((switch_micro_time_now() - started) / 1000)) > 5) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "device name unlock took more than 5ms for '%s' (%d)\n", device_name, elapsed);
	}

	if ( listener->profile->debug >= 9 ) {
		skinny_log_l(listener, SWITCH_LOG_DEBUG, "unlocked device name '%s'\n", device_name);
	}
}

void skinny_clean_device_from_db(listener_t *listener, char *device_name)
{
	if(!zstr(device_name)) {
		skinny_profile_t *profile = listener->profile;
		char *sql;

		skinny_log_l(listener, SWITCH_LOG_DEBUG,
			"Clean device from DB with name '%s'\n",
			device_name);

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_devices "
						"WHERE name='%q'",
						device_name))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_lines "
						"WHERE device_name='%q'",
						device_name))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_buttons "
						"WHERE device_name='%q'",
						device_name))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_active_lines "
						"WHERE device_name='%q'",
						device_name))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

	} else {
		skinny_log_l_msg(listener, SWITCH_LOG_DEBUG,
			"Clean device from DB, missing device name.\n");
	}
}

void skinny_clean_listener_from_db(listener_t *listener)
{
	if(!zstr(listener->device_name)) {
		skinny_profile_t *profile = listener->profile;
		char *sql;

		skinny_log_l(listener, SWITCH_LOG_DEBUG,
			"Clean listener from DB with name '%s' and instance '%d'\n",
			listener->device_name, listener->device_instance);

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_devices "
						"WHERE name='%q' and instance=%d",
						listener->device_name, listener->device_instance))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_lines "
						"WHERE device_name='%q' and device_instance=%d",
						listener->device_name, listener->device_instance))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_buttons "
						"WHERE device_name='%q' and device_instance=%d",
						listener->device_name, listener->device_instance))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

		if ((sql = switch_mprintf(
						"DELETE FROM skinny_active_lines "
						"WHERE device_name='%q' and device_instance=%d",
						listener->device_name, listener->device_instance))) {
			skinny_execute_sql(profile, sql, profile->sql_mutex);
			switch_safe_free(sql);
		}

	} else {
		skinny_log_l_msg(listener, SWITCH_LOG_DEBUG,
			"Clean listener from DB, missing device name.\n");
	}
}

static void flush_listener(listener_t *listener)
{

	if(!zstr(listener->device_name)) {
		skinny_profile_t *profile = listener->profile;
		char *sql;

		if ((sql = switch_mprintf(
						"SELECT '%q', value, '%q', '%q', '%d' "
						"FROM skinny_lines "
						"WHERE device_name='%q' AND device_instance=%d "
						"ORDER BY position",
						profile->name, profile->domain, listener->device_name, listener->device_instance,
						listener->device_name, listener->device_instance
					 ))) {
			skinny_execute_sql_callback(profile, profile->sql_mutex, sql, flush_listener_callback, NULL);
			switch_safe_free(sql);
		}

		skinny_lock_device_name(listener, listener->device_name);
		skinny_clean_listener_from_db(listener);
		skinny_unlock_device_name(listener, listener->device_name);

		strcpy(listener->device_name, "");
	}
}

static int dump_device_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	switch_stream_handle_t *stream = (switch_stream_handle_t *) pArg;

	char *device_name = argv[0];
	char *user_id = argv[1];
	char *instance = argv[2];
	char *ip = argv[3];
	char *type = argv[4];
	char *max_streams = argv[5];
	char *port = argv[6];
	char *codec_string = argv[7];
	char *headset = argv[8];
	char *handset = argv[9];
	char *speaker = argv[10];

	const char *line = "=================================================================================================";
	stream->write_function(stream, "%s\n", line);
	stream->write_function(stream, "DeviceName    \t%s\n", switch_str_nil(device_name));
	stream->write_function(stream, "UserId        \t%s\n", user_id);
	stream->write_function(stream, "Instance      \t%s\n", instance);
	stream->write_function(stream, "IP            \t%s\n", ip);
	stream->write_function(stream, "DeviceTypeId  \t%s\n", type);
	stream->write_function(stream, "DeviceType    \t%s\n", skinny_device_type2str(atoi(type)));
	stream->write_function(stream, "MaxStreams    \t%s\n", max_streams);
	stream->write_function(stream, "Port          \t%s\n", port);
	stream->write_function(stream, "Codecs        \t%s\n", codec_string);
	stream->write_function(stream, "HeadsetId     \t%s\n", headset);
	if (headset) {
		stream->write_function(stream, "Headset       \t%s\n", skinny_accessory_state2str(atoi(headset)));
	}
	stream->write_function(stream, "HandsetId     \t%s\n", handset);
	if (handset) {
		stream->write_function(stream, "Handset       \t%s\n", skinny_accessory_state2str(atoi(handset)));
	}
	stream->write_function(stream, "SpeakerId     \t%s\n", speaker);
	if (speaker) {
		stream->write_function(stream, "Speaker       \t%s\n", skinny_accessory_state2str(atoi(speaker)));
	}
	stream->write_function(stream, "%s\n", line);

	return 0;
}

switch_status_t dump_device(skinny_profile_t *profile, const char *device_name, switch_stream_handle_t *stream)
{
	char *sql;
	if ((sql = switch_mprintf("SELECT name, user_id, instance, ip, type, max_streams, port, codec_string, headset, handset, speaker "
					"FROM skinny_devices WHERE name='%q'",
					device_name))) {
		skinny_execute_sql_callback(profile, profile->sql_mutex, sql, dump_device_callback, stream);
		switch_safe_free(sql);
	}

	return SWITCH_STATUS_SUCCESS;
}


static void close_socket(switch_socket_t **sock, skinny_profile_t *profile)
{
	switch_mutex_lock(profile->sock_mutex);
	if (*sock) {
		switch_socket_shutdown(*sock, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(*sock);
		*sock = NULL;
	}
	switch_mutex_unlock(profile->sock_mutex);
}

static void close_listener_socket(listener_t *listener)
{
	skinny_profile_t *profile;

	if (!listener || !listener->profile) {
		return;
	}
	profile = listener->profile;
	if (skinny_listener_io_quarantined(listener)) {
		/* Leave the quarantined fd open; teardown leaks the listener pool so
		 * the APR socket cleanup does not close it. */
		switch_mutex_lock(profile->sock_mutex);
		listener->sock = NULL;
		switch_mutex_unlock(profile->sock_mutex);
	} else {
		close_socket(&listener->sock, profile);
	}
}

switch_status_t kill_listener(listener_t *listener, void *pvt)
{
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Killing listener %s:%d.\n",
			listener->device_name, listener->device_instance);
	switch_clear_flag_locked(listener, LFLAG_RUNNING);
	close_listener_socket(listener);
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t keepalive_listener(listener_t *listener, void *pvt)
{
	skinny_profile_t *profile;
	switch_assert(listener);
	assert(listener->profile);
	profile = listener->profile;

	listener->expire_time = switch_epoch_time_now(NULL)+profile->keep_alive*110/100;

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t listener_digit_timeout(listener_t *listener)
{
	switch_core_session_t *session = NULL;
	uint32_t line_instance = 1;
	uint32_t call_id = 0;
	switch_channel_t *channel = NULL;
	private_t *tech_pvt = NULL;

	listener->digit_timeout_time = 0;

	session = skinny_profile_find_session(listener->profile, listener, &line_instance, call_id);
	if ( !session )
	{
		line_instance = 0;
		session = skinny_profile_find_session(listener->profile, listener, &line_instance, 0);
	}

	if ( !session)
		return SWITCH_STATUS_FALSE;

	channel = switch_core_session_get_channel(session);
	tech_pvt = switch_core_session_get_private(session);

	if (channel && tech_pvt->session) {
		switch_set_flag_locked(tech_pvt, TFLAG_FORCE_ROUTE);
		switch_channel_set_state(channel, CS_ROUTING);
		listener->digit_timeout_time = 0;
	}

	switch_core_session_rwunlock(session);

	return SWITCH_STATUS_SUCCESS;
}

static void *SWITCH_THREAD_FUNC listener_run(switch_thread_t *thread, void *obj)
{
	listener_t *listener = (listener_t *) obj;
	switch_status_t status;
	skinny_message_t *request = NULL;
	skinny_profile_t *profile;
	int listener_quarantined = 0;

	switch_assert(listener);
	assert(listener->profile);
	profile = listener->profile;

	switch_mutex_lock(profile->listener_mutex);
	profile->listener_threads++;
	switch_mutex_unlock(profile->listener_mutex);

	switch_assert(listener != NULL);

	listener->io_ring = NULL;
	listener->send_ring = NULL;
	listener->send_mutex = NULL;
	__atomic_store_n(&listener->send_ring_failed, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&listener->io_quarantined, 0, __ATOMIC_RELEASE);
	listener->io_traditional_ready = 0;

#if defined(SKINNY_HAVE_IO_URING)
	if (__atomic_load_n(&profile->io_uring, __ATOMIC_ACQUIRE) && !skinny_uring_is_disabled()) {
		listener->io_ring = skinny_uring_create();
		if (!listener->io_ring) {
			skinny_log_l_msg(listener, SWITCH_LOG_WARNING,
					"io_uring_setup failed, falling back to traditional socket IO\n");
			skinny_uring_disable_available("io_uring_setup failed");
		}
	}
#endif
	if (switch_mutex_init(&listener->send_mutex, SWITCH_MUTEX_UNNESTED, listener->pool) != SWITCH_STATUS_SUCCESS) {
		listener->send_mutex = NULL;
	}

	if (profile->non_blocking) {
		switch_socket_opt_set(listener->sock, SWITCH_SO_TCP_NODELAY, TRUE);
	}
#if defined(SKINNY_HAVE_IO_URING)
	if (listener->io_ring) {
		/* Keep the socket blocking; io_uring provides the 200ms timeout and
		 * cancellation without APR's nonblocking+poll emulation. */
		switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, FALSE);
	} else
#endif
	{
		if (profile->non_blocking) {
			switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, TRUE);
		} else {
			switch_socket_opt_set(listener->sock, SWITCH_SO_NONBLOCK, FALSE);
		}
		/* 200 ms to allow reasonably fast reaction on digit timeout */
		switch_socket_timeout_set(listener->sock, 200000);
#if defined(SKINNY_HAVE_IO_URING)
		listener->io_traditional_ready = 1;
#endif
	}

	if (listener->profile->debug > 0) {
		skinny_log_l_msg(listener, SWITCH_LOG_DEBUG, "Connection Open\n");
	}

	listener->connect_time = switch_epoch_time_now(NULL);

	switch_set_flag_locked(listener, LFLAG_RUNNING);
	keepalive_listener(listener, NULL);
	add_listener(listener);

	while (listener_is_ready(listener)) {
		switch_safe_free(request);
		status = skinny_read_packet(listener, &request);

		if (status != SWITCH_STATUS_SUCCESS) {
			switch(status) {
				case SWITCH_STATUS_TIMEOUT:
					if (listener->digit_timeout_time && listener->digit_timeout_time < switch_mono_micro_time_now()) {
						listener_digit_timeout(listener);
						continue;
					}

					skinny_log_l_msg(listener, SWITCH_LOG_DEBUG, "Communication Time Out\n");

					if(listener->expire_time < switch_epoch_time_now(NULL)) {
						switch_event_t *event = NULL;
						/* skinny::expire event */
						skinny_device_event(listener, &event, SWITCH_EVENT_CUSTOM, SKINNY_EVENT_EXPIRE);
						switch_event_fire(&event);
					}
					break;
				default:
					skinny_log_l_msg(listener, SWITCH_LOG_DEBUG, "Communication Error\n");
			}
			switch_safe_free(request);
			switch_clear_flag_locked(listener, LFLAG_RUNNING);
			break;
		}
		if (!listener_is_ready(listener)) {
			switch_safe_free(request);
			break;
		}

		if (!request) {
			continue;
		}

		if (skinny_handle_request(listener, request) != SWITCH_STATUS_SUCCESS) {
			switch_safe_free(request);
			switch_clear_flag_locked(listener, LFLAG_RUNNING);
			break;
		} else {
			switch_safe_free(request);
		}
	}
	switch_safe_free(request);

	remove_listener(listener);

	if (listener->profile->debug > 0) {
		skinny_log_l_msg(listener, SWITCH_LOG_DEBUG, "Communication Complete\n");
	}

	switch_thread_rwlock_wrlock(listener->rwlock);
	flush_listener(listener);

	/* Serialize teardown with the sender, then drain/destroy the send and
	 * read rings before closing the socket so no in-flight request or
	 * concurrent sender can race with socket teardown. */
	if (listener->send_mutex) {
		switch_mutex_lock(listener->send_mutex);
	}
#if defined(SKINNY_HAVE_IO_URING)
	__atomic_store_n(&listener->send_ring_failed, 1, __ATOMIC_RELEASE);
	if (listener->send_ring) {
		if (listener->send_ring->broken || listener->send_ring->leaked) {
			skinny_uring_kill(listener->send_ring);
			skinny_listener_quarantine(listener, "write ring leaked");
			listener_quarantined = 1;
		}
		skinny_uring_destroy(listener->send_ring);
		listener->send_ring = NULL;
	}
	if (listener->io_ring) {
		if (listener->io_ring->broken || listener->io_ring->leaked) {
			skinny_uring_kill(listener->io_ring);
			skinny_listener_quarantine(listener, "read ring leaked");
			listener_quarantined = 1;
		}
		skinny_uring_destroy(listener->io_ring);
		listener->io_ring = NULL;
	}
#endif
	if (skinny_listener_io_quarantined(listener)) {
		listener_quarantined = 1;
	}
	if (listener_quarantined) {
		/* Never close/reuse a socket whose leaked ring may still own a
		 * request; detach the handle but keep the listener pool (which owns
		 * the APR socket cleanup) alive. */
		if (listener->sock) {
			switch_mutex_lock(profile->sock_mutex);
			listener->sock = NULL;
			switch_mutex_unlock(profile->sock_mutex);
		}
	} else if (listener->sock) {
		close_socket(&listener->sock, profile);
	}
	if (listener->send_mutex) {
		switch_mutex_unlock(listener->send_mutex);
	}

	switch_thread_rwlock_unlock(listener->rwlock);

	if (listener->profile->debug > 0) {
		skinny_log_l_msg(listener, SWITCH_LOG_DEBUG, "Communication Closed\n");
	}

	if (listener->pool) {
		if (listener_quarantined) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"skinny: listener[%s:%d] teardown leaked quarantined socket/pool instead of closing it\n",
					skinny_undef_str(listener->device_name), listener->device_instance);
		} else {
			switch_memory_pool_t *pool = listener->pool;
			listener->pool = NULL;
			switch_core_destroy_memory_pool(&pool);
		}
	}

	switch_mutex_lock(profile->listener_mutex);
	profile->listener_threads--;
	switch_mutex_unlock(profile->listener_mutex);

	return NULL;
}

/* Create a thread for the socket and launch it */
static void launch_listener_thread(listener_t *listener)
{
	switch_thread_t *thread;
	switch_threadattr_t *thd_attr = NULL;

	switch_threadattr_create(&thd_attr, listener->pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	switch_thread_create(&thread, thd_attr, listener_run, listener, listener->pool);
}

static int skinny_profile_sock_present(skinny_profile_t *profile)
{
	int present;

	if (!profile || !profile->sock_mutex) {
		return (profile && profile->sock) ? 1 : 0;
	}
	switch_mutex_lock(profile->sock_mutex);
	present = (profile->sock != NULL);
	switch_mutex_unlock(profile->sock_mutex);
	return present;
}

static switch_socket_t *skinny_profile_sock_snapshot(skinny_profile_t *profile)
{
	switch_socket_t *sock = NULL;

	if (!profile) {
		return NULL;
	}
	if (profile->sock_mutex) {
		switch_mutex_lock(profile->sock_mutex);
		sock = profile->sock;
		switch_mutex_unlock(profile->sock_mutex);
	} else {
		sock = profile->sock;
	}
	return sock;
}

static void skinny_wait_profile_sock_closed(skinny_profile_t *profile)
{
	while (skinny_profile_sock_present(profile)) {
		switch_cond_next();
	}
}

static void *SWITCH_THREAD_FUNC skinny_profile_run(switch_thread_t *thread, void *obj)
{
	skinny_profile_t *profile = (skinny_profile_t *) obj;
	switch_status_t rv;
	switch_sockaddr_t *sa;
	switch_socket_t *inbound_socket = NULL;
	listener_t *listener;
	switch_memory_pool_t *tmp_pool = NULL, *listener_pool = NULL;
	uint32_t errs = 0;
	switch_sockaddr_t *local_sa = NULL;
	switch_sockaddr_t *remote_sa = NULL;
#if defined(SKINNY_HAVE_IO_URING)
	struct skinny_io_uring *accept_ring = NULL;
	switch_os_socket_t uring_fd = (switch_os_socket_t) -1;
#endif

	if (switch_core_new_memory_pool(&tmp_pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
		profile->profile_thread_running = 0;
		return NULL;
	}

new_socket:
	while (skinny_globals.running && !skinny_profile_sock_present(profile)) {
		char *listening_ip = NULL;
		switch_socket_t *new_sock = NULL;

		switch_clear_flag_locked(profile, PFLAG_RESPAWN);
		rv = switch_sockaddr_info_get(&sa, profile->ip, SWITCH_UNSPEC, profile->port, 0, tmp_pool);
		if (rv) {
			goto end;
		}
		rv = switch_socket_create(&new_sock, switch_sockaddr_get_family(sa), SOCK_STREAM, SWITCH_PROTO_TCP, tmp_pool);
		if (rv) {
			goto sock_fail;
		}
		rv = switch_socket_opt_set(new_sock, SWITCH_SO_REUSEADDR, 1);
		if (rv) {
			goto sock_fail;
		}
		rv = switch_socket_bind(new_sock, sa);
		if (rv) {
			goto sock_fail;
		}
		rv = switch_socket_listen(new_sock, 5);
		if (rv) {
			goto sock_fail;
		}
		switch_mutex_lock(profile->sock_mutex);
		if (!skinny_globals.running || profile->sock) {
			switch_mutex_unlock(profile->sock_mutex);
			if (new_sock) {
				switch_socket_shutdown(new_sock, SWITCH_SHUTDOWN_READWRITE);
				switch_socket_close(new_sock);
				new_sock = NULL;
			}
			if (!skinny_globals.running) {
				goto end;
			}
			switch_yield(100000);
			continue;
		}
		profile->sock = new_sock;
		new_sock = NULL;
		switch_mutex_unlock(profile->sock_mutex);

		switch_sockaddr_ip_get(&listening_ip, sa);
		if (!profile->ip || strcmp(listening_ip, profile->ip)) {
			profile->ip = switch_core_strdup(profile->pool, listening_ip);
		}
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Socket up listening on %s:%u\n", profile->ip, profile->port);
		break;
sock_fail:
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error! Could not listen on %s:%u\n", profile->ip, profile->port);
		if (new_sock) {
			switch_socket_shutdown(new_sock, SWITCH_SHUTDOWN_READWRITE);
			switch_socket_close(new_sock);
			new_sock = NULL;
		}
		switch_yield(100000);
	}

	if (!skinny_globals.running) {
		goto end;
	}

	switch_set_flag_locked(profile, PFLAG_LISTENER_READY);

	while(skinny_globals.running) {
		int accepted = 0;
		int respawn_requested = 0;
		switch_socket_t *accept_sock = NULL;
#if defined(SKINNY_HAVE_IO_URING)
		int accepted_uring = 0;
		int accept_errno = 0;

		uring_fd = (switch_os_socket_t) -1;
#endif

		inbound_socket = NULL;

		if (switch_core_new_memory_pool(&listener_pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
			goto end;
		}

		accept_sock = skinny_profile_sock_snapshot(profile);
		if (!skinny_globals.running) {
			if (listener_pool) {
				switch_core_destroy_memory_pool(&listener_pool);
				listener_pool = NULL;
			}
			goto end;
		}
		if (!accept_sock) {
			if (switch_test_flag(profile, PFLAG_RESPAWN)) {
				respawn_requested = 1;
			} else {
				if (listener_pool) {
					switch_core_destroy_memory_pool(&listener_pool);
					listener_pool = NULL;
				}
				switch_yield(10000);
				continue;
			}
		}

#if defined(SKINNY_HAVE_IO_URING)
		if (!respawn_requested && __atomic_load_n(&profile->io_uring, __ATOMIC_ACQUIRE) && !skinny_uring_is_disabled()) {
			switch_status_t ast;

			if (!accept_ring) {
				accept_ring = skinny_uring_create();
				if (!accept_ring) {
					skinny_uring_disable_available("io_uring_setup failed");
				}
			}
			if (accept_ring) {
				ast = skinny_uring_accept_op(profile, accept_ring, 500, &uring_fd, &accept_errno);
				if (accept_ring && (accept_ring->leaked || accept_ring->broken)) {
					/* A pending accept may still reference the listener
					 * socket/accept_addr.  Never fall back to traditional
					 * accept or close/reuse that socket: quarantine the
					 * profile listener and stop this accept thread.  The
					 * accept may have completed before the ring was
					 * abandoned; close that accepted descriptor since we are
					 * discarding the connection. */
					if (uring_fd != (switch_os_socket_t) -1) {
						close((int) uring_fd);
						uring_fd = (switch_os_socket_t) -1;
					}
					skinny_uring_kill(accept_ring);
					skinny_profile_accept_quarantine(profile, "accept ring abandoned");
					skinny_uring_disable_available("accept ring abandoned");
					if (listener_pool) {
						switch_core_destroy_memory_pool(&listener_pool);
						listener_pool = NULL;
					}
					goto end;
				}
				if (ast == SWITCH_STATUS_SUCCESS) {
					errs = 0;
					if (!skinny_globals.running) {
						/* Shutdown raced with accept: discard accepted fd in
						 * end cleanup instead of publishing a listener. */
						goto end;
					}
					if (switch_test_flag(profile, PFLAG_RESPAWN)) {
						if (uring_fd != (switch_os_socket_t) -1) {
							close((int) uring_fd);
							uring_fd = (switch_os_socket_t) -1;
						}
						respawn_requested = 1;
					} else {
						accepted = 1;
					}
				} else if (ast == SWITCH_STATUS_TIMEOUT || ast == SWITCH_STATUS_FALSE) {
					if (!skinny_globals.running) {
						goto end;
					}
					if (switch_test_flag(profile, PFLAG_RESPAWN)) {
						respawn_requested = 1;
					} else {
						if (listener_pool) {
							switch_core_destroy_memory_pool(&listener_pool);
							listener_pool = NULL;
						}
						continue;
					}
				} else if (ast == SWITCH_STATUS_NOTIMPL) {
					skinny_uring_destroy(accept_ring);
					accept_ring = NULL;
					skinny_uring_disable_available("accept failed or unsupported");
					if (!skinny_globals.running) {
						goto end;
					}
					if (switch_test_flag(profile, PFLAG_RESPAWN) || !skinny_profile_sock_present(profile)) {
						respawn_requested = 1;
					}
				} else {
					if (!skinny_globals.running) {
						goto end;
					}
					if (switch_test_flag(profile, PFLAG_RESPAWN)) {
						respawn_requested = 1;
					} else {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error [%s]\n", strerror(accept_errno));
						if (++errs > 100) {
							goto end;
						}
						if (listener_pool) {
							switch_core_destroy_memory_pool(&listener_pool);
							listener_pool = NULL;
						}
						continue;
					}
				}
			}
		}
#endif

		if (respawn_requested) {
#if defined(SKINNY_HAVE_IO_URING)
			if (uring_fd != (switch_os_socket_t) -1) {
				close((int) uring_fd);
				uring_fd = (switch_os_socket_t) -1;
			}
#endif
			if (inbound_socket) {
				switch_socket_shutdown(inbound_socket, SWITCH_SHUTDOWN_READWRITE);
				switch_socket_close(inbound_socket);
				inbound_socket = NULL;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Respawn in progress. Waiting for socket to close.\n");
			skinny_wait_profile_sock_closed(profile);
			if (listener_pool) {
				switch_core_destroy_memory_pool(&listener_pool);
				listener_pool = NULL;
			}
			goto new_socket;
		}

		if (!accepted) {
#if defined(SKINNY_HAVE_IO_URING)
			if (uring_fd != (switch_os_socket_t) -1) {
				close((int) uring_fd);
				uring_fd = (switch_os_socket_t) -1;
			}
#endif
			if (!skinny_globals.running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Shutting Down\n");
				goto end;
			}
			if (switch_test_flag(profile, PFLAG_RESPAWN)) {
				respawn_requested = 1;
			} else {
				accept_sock = skinny_profile_sock_snapshot(profile);
				if (!accept_sock) {
					respawn_requested = 1;
				} else if (switch_socket_accept(&inbound_socket, accept_sock, listener_pool)) {
					if (!skinny_globals.running) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Shutting Down\n");
						goto end;
					} else if (switch_test_flag(profile, PFLAG_RESPAWN)) {
						respawn_requested = 1;
					} else {
						/* I wish we could use strerror_r here but its not defined everywhere =/ */
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Socket Error [%s]\n", strerror(errno));
						if (++errs > 100) {
							goto end;
						}
						if (listener_pool) {
							switch_core_destroy_memory_pool(&listener_pool);
							listener_pool = NULL;
						}
						continue;
					}
				} else {
					errs = 0;
				}
			}
			if (respawn_requested) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Respawn in progress. Waiting for socket to close.\n");
				skinny_wait_profile_sock_closed(profile);
				if (listener_pool) {
					switch_core_destroy_memory_pool(&listener_pool);
					listener_pool = NULL;
				}
				goto new_socket;
			}
		}

		/* Shutdown/respawn can race with accept (including uring accept).
		 * Discard any accepted connection before it is wrapped or launched. */
		if (!skinny_globals.running || switch_test_flag(profile, PFLAG_RESPAWN)) {
			if (!skinny_globals.running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Shutting Down\n");
				goto end;
			}
#if defined(SKINNY_HAVE_IO_URING)
			if (uring_fd != (switch_os_socket_t) -1) {
				close((int) uring_fd);
				uring_fd = (switch_os_socket_t) -1;
			}
#endif
			if (inbound_socket) {
				switch_socket_shutdown(inbound_socket, SWITCH_SHUTDOWN_READWRITE);
				switch_socket_close(inbound_socket);
				inbound_socket = NULL;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Respawn in progress. Waiting for socket to close.\n");
			skinny_wait_profile_sock_closed(profile);
			if (listener_pool) {
				switch_core_destroy_memory_pool(&listener_pool);
				listener_pool = NULL;
			}
			goto new_socket;
		}

#if defined(SKINNY_HAVE_IO_URING)
		if (accepted) {
			switch_os_socket_t raw_fd = uring_fd;

			if (switch_os_sock_put(&inbound_socket, &raw_fd, listener_pool) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to wrap accepted socket\n");
				if (uring_fd != (switch_os_socket_t) -1) {
					close((int) uring_fd);
					uring_fd = (switch_os_socket_t) -1;
				}
				accepted = 0;
				accepted_uring = 0;
				if (inbound_socket) {
					switch_socket_close(inbound_socket);
					inbound_socket = NULL;
				}
				if (++errs > 100) {
					goto end;
				}
				if (listener_pool) {
					switch_core_destroy_memory_pool(&listener_pool);
					listener_pool = NULL;
				}
				continue;
			}
			/* Ownership of the descriptor passed to inbound_socket.  Clear
			 * uring_fd so error paths/pool cleanup never close it twice. */
			uring_fd = (switch_os_socket_t) -1;
			accepted_uring = 1;
		}
#endif

		if (!(listener = switch_core_alloc(listener_pool, sizeof(*listener)))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Memory Error\n");
#if defined(SKINNY_HAVE_IO_URING)
			if (uring_fd != (switch_os_socket_t) -1) {
				close((int) uring_fd);
				uring_fd = (switch_os_socket_t) -1;
			}
#endif
			if (inbound_socket) {
				switch_socket_close(inbound_socket);
				inbound_socket = NULL;
			}
			if (listener_pool) {
				switch_core_destroy_memory_pool(&listener_pool);
				listener_pool = NULL;
			}
			break;
		}

		switch_thread_rwlock_create(&listener->rwlock, listener_pool);

		listener->sock = inbound_socket;
		inbound_socket = NULL;
		listener->pool = listener_pool;
		listener_pool = NULL;
		strcpy(listener->device_name, "");
		listener->profile = profile;
		listener->io_ring = NULL;
		listener->send_ring = NULL;
		listener->send_mutex = NULL;
		__atomic_store_n(&listener->send_ring_failed, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&listener->io_quarantined, 0, __ATOMIC_RELEASE);
		listener->io_traditional_ready = 0;

		switch_mutex_init(&listener->flag_mutex, SWITCH_MUTEX_NESTED, listener->pool);

#if defined(SKINNY_HAVE_IO_URING)
		if (accepted_uring) {
			struct sockaddr_storage peer_sa;
			struct sockaddr_storage local_sa_store;
			socklen_t peer_len = sizeof(peer_sa);
			socklen_t local_len = sizeof(local_sa_store);

			int accepted_fd = switch_socket_fd_get(listener->sock);

			memset(&peer_sa, 0, sizeof(peer_sa));
			memset(&local_sa_store, 0, sizeof(local_sa_store));
			if (accepted_fd >= 0 && getpeername(accepted_fd, (struct sockaddr *) &peer_sa, &peer_len) == 0) {
				skinny_format_sockaddr(&peer_sa, listener->remote_ip, sizeof(listener->remote_ip), &listener->remote_port);
			} else {
				listener->remote_ip[0] = '\0';
				listener->remote_port = 0;
			}
			if (accepted_fd >= 0 && getsockname(accepted_fd, (struct sockaddr *) &local_sa_store, &local_len) == 0) {
				skinny_format_sockaddr(&local_sa_store, listener->local_ip, sizeof(listener->local_ip), &listener->local_port);
			} else {
				listener->local_ip[0] = '\0';
				listener->local_port = 0;
			}
		} else
#endif
		{
			switch_socket_addr_get(&remote_sa, SWITCH_TRUE, listener->sock);
			switch_get_addr(listener->remote_ip, sizeof(listener->remote_ip), remote_sa);
			listener->remote_port = switch_sockaddr_get_port(remote_sa);

			switch_socket_addr_get(&local_sa, SWITCH_FALSE, listener->sock);
			switch_get_addr(listener->local_ip, sizeof(listener->local_ip), local_sa);
			listener->local_port = switch_sockaddr_get_port(local_sa);
		}

		if (!skinny_globals.running || switch_test_flag(profile, PFLAG_RESPAWN)) {
			/* Shutdown/respawn won the race after accept and before launch:
			 * close the accepted socket and drop the unpublished listener. */
			close_listener_socket(listener);
			if (listener->pool) {
				switch_memory_pool_t *pool = listener->pool;
				listener->pool = NULL;
				switch_core_destroy_memory_pool(&pool);
			}
			if (!skinny_globals.running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Shutting Down\n");
				goto end;
			}
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_NOTICE, "Respawn in progress. Waiting for socket to close.\n");
			skinny_wait_profile_sock_closed(profile);
			goto new_socket;
		}

		launch_listener_thread(listener);
	}

end:
#if defined(SKINNY_HAVE_IO_URING)
	if (uring_fd != (switch_os_socket_t) -1) {
		close((int) uring_fd);
		uring_fd = (switch_os_socket_t) -1;
	}
	/* Cancel/reap (or abandon) the accept ring before closing the listening
	 * socket so no pending accept can race socket teardown. */
	if (accept_ring) {
		skinny_uring_destroy(accept_ring);
		accept_ring = NULL;
	}
#endif
	if (inbound_socket) {
		switch_socket_shutdown(inbound_socket, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(inbound_socket);
		inbound_socket = NULL;
	}
	if (skinny_profile_accept_quarantined(profile)) {
		/* profile->sock was detached without close by the quarantine helper;
		 * leave it and the owning tmp_pool open so the fd is never reused
		 * while a kernel ACCEPT request may still reference it. */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"skinny: profile[%s] leaving quarantined listening socket open and leaking temp pool\n",
				profile->name);
	} else {
		close_socket(&profile->sock, profile);
	}

	if (tmp_pool) {
		if (skinny_profile_accept_quarantined(profile)) {
			tmp_pool = NULL; /* intentionally leaked to preserve the socket fd */
		} else {
			switch_memory_pool_t *pool = tmp_pool;
			tmp_pool = NULL;
			switch_core_destroy_memory_pool(&pool);
		}
	}

	if (listener_pool) {
		switch_memory_pool_t *pool = listener_pool;
		listener_pool = NULL;
		switch_core_destroy_memory_pool(&pool);
	}

	profile->profile_thread_running = 0;
	return NULL;
}

void launch_skinny_profile_thread(skinny_profile_t *profile) {
	switch_thread_t *thread;
	switch_threadattr_t *thd_attr = NULL;

	switch_threadattr_create(&thd_attr, profile->pool);
	switch_threadattr_detach_set(thd_attr, 1);
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);
	profile->profile_thread_running = 1;
	if (switch_thread_create(&thread, thd_attr, skinny_profile_run, profile, profile->pool) != SWITCH_STATUS_SUCCESS) {
		profile->profile_thread_running = 0;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to start skinny profile thread for %s\n", profile->name);
	}
}

/*****************************************************************************/
/* MODULE FUNCTIONS */
/*****************************************************************************/
switch_endpoint_interface_t *skinny_get_endpoint_interface(void)
{
	return skinny_endpoint_interface;
}

switch_status_t skinny_profile_respawn(skinny_profile_t *profile, int force)
{
	if (force || switch_test_flag(profile, PFLAG_SHOULD_RESPAWN)) {
		switch_clear_flag_locked(profile, PFLAG_SHOULD_RESPAWN);
		switch_set_flag_locked(profile, PFLAG_RESPAWN);
		switch_clear_flag_locked(profile, PFLAG_LISTENER_READY);
		profile_walk_listeners(profile, kill_listener, NULL);
		close_socket(&profile->sock, profile);
	}
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t skinny_profile_set(skinny_profile_t *profile, const char *var, const char *val)
{
	if (!var)
		return SWITCH_STATUS_FALSE;

	if (profile->sock && !strcasecmp(var, "odbc-dsn")) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
				"Skinny profile setting 'odbc-dsn' can't be changed while running\n");
		return SWITCH_STATUS_FALSE;
	}

	if (!strcasecmp(var, "domain")) {
		profile->domain = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "ip")) {
		if (!profile->ip || strcmp(val, profile->ip)) {
			profile->ip = switch_core_strdup(profile->pool, zstr(val) ? NULL : val);
			switch_set_flag_locked(profile, PFLAG_SHOULD_RESPAWN);
		}
	} else if (!strcasecmp(var, "port")) {
		if (atoi(val) != profile->port) {
			profile->port = atoi(val);
			switch_set_flag_locked(profile, PFLAG_SHOULD_RESPAWN);
		}
	} else if (!strcasecmp(var, "patterns-dialplan")) {
		profile->patterns_dialplan = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "patterns-context")) {
		profile->patterns_context = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "dialplan")) {
		profile->dialplan = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "context")) {
		profile->context = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "keep-alive")) {
		profile->keep_alive = atoi(val);
	} else if (!strcasecmp(var, "digit-timeout")) {
		profile->digit_timeout = atoi(val);
	} else if (!strcasecmp(var, "date-format")) {
		memcpy(profile->date_format, val, 6);
	} else if (!strcasecmp(var, "odbc-dsn") && !zstr(val)) {
		profile->odbc_dsn = switch_core_strdup(profile->pool, val);
	} else if (!strcasecmp(var, "debug")) {
		profile->debug = atoi(val);
	} else if (!strcasecmp(var, "auto-restart")) {
		profile->auto_restart = switch_true(val);
	} else if (!strcasecmp(var, "non-blocking")) {
		profile->non_blocking = switch_true(val);
	} else if (!strcasecmp(var, "io-uring")) {
		int enabled = 0;
		if (skinny_parse_io_uring_toggle(val, &enabled)) {
			__atomic_store_n(&profile->io_uring, enabled, __ATOMIC_RELEASE);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"skinny: invalid io-uring value '%s' for profile[%s]; keeping current/default setting\n",
					switch_str_nil(val), profile->name);
		}
	} else if (!strcasecmp(var, "ext-voicemail")) {
		if (!profile->ext_voicemail || strcmp(val, profile->ext_voicemail)) {
			profile->ext_voicemail = switch_core_strdup(profile->pool, val);
		}
	} else if (!strcasecmp(var, "ext-redial")) {
		if (!profile->ext_redial || strcmp(val, profile->ext_redial)) {
			profile->ext_redial = switch_core_strdup(profile->pool, val);
		}
	} else if (!strcasecmp(var, "ext-meetme")) {
		if (!profile->ext_meetme || strcmp(val, profile->ext_meetme)) {
			profile->ext_meetme = switch_core_strdup(profile->pool, val);
		}
	} else if (!strcasecmp(var, "ext-pickup")) {
		if (!profile->ext_pickup || strcmp(val, profile->ext_pickup)) {
			profile->ext_pickup = switch_core_strdup(profile->pool, val);
		}
	} else if (!strcasecmp(var, "ext-cfwdall")) {
		if (!profile->ext_cfwdall || strcmp(val, profile->ext_cfwdall)) {
			profile->ext_cfwdall = switch_core_strdup(profile->pool, val);
		}
	} else {
		return SWITCH_STATUS_FALSE;
	}

	return SWITCH_STATUS_SUCCESS;
}

void profile_walk_listeners(skinny_profile_t *profile, skinny_listener_callback_func_t callback, void *pvt)
{
	listener_t *l;

	switch_mutex_lock(profile->listener_mutex);
	for (l = profile->listeners; l; l = l->next) {
		callback(l, pvt);
	}
	switch_mutex_unlock(profile->listener_mutex);
}

static switch_status_t load_skinny_config(void)
{
	char *cf = "skinny.conf";
	switch_xml_t xcfg, xml, xprofiles, xprofile;
	switch_cache_db_handle_t *dbh = NULL;

	if (!(xml = switch_xml_open_cfg(cf, &xcfg, NULL))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Open of %s failed\n", cf);
		return SWITCH_STATUS_TERM;
	}

	switch_mutex_lock(skinny_globals.mutex);
	if ((xprofiles = switch_xml_child(xcfg, "profiles"))) {
		for (xprofile = switch_xml_child(xprofiles, "profile"); xprofile; xprofile = xprofile->next) {
			char *profile_name = (char *) switch_xml_attr_soft(xprofile, "name");
			switch_xml_t xsettings, xdevice_types, xsoft_key_set_sets;
			if (zstr(profile_name)) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						"<profile> is missing name attribute\n");
				continue;
			}
			if ((xsettings = switch_xml_child(xprofile, "settings"))) {
				switch_memory_pool_t *profile_pool = NULL;
				char dbname[256];
				skinny_profile_t *profile = NULL;
				switch_xml_t param;

				if (switch_core_new_memory_pool(&profile_pool) != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
					return SWITCH_STATUS_TERM;
				}
				profile = switch_core_alloc(profile_pool, sizeof(skinny_profile_t));
				profile->pool = profile_pool;
				profile->name = switch_core_strdup(profile->pool, profile_name);
				profile->auto_restart = SWITCH_TRUE;
				profile->non_blocking = SWITCH_FALSE;
				profile->digit_timeout = 10000; /* 10 seconds */
				__atomic_store_n(&profile->io_uring, 0, __ATOMIC_RELEASE);
				__atomic_store_n(&profile->io_accept_quarantined, 0, __ATOMIC_RELEASE);
				switch_mutex_init(&profile->sql_mutex, SWITCH_MUTEX_NESTED, profile->pool);
				switch_mutex_init(&profile->listener_mutex, SWITCH_MUTEX_NESTED, profile->pool);
				switch_mutex_init(&profile->sock_mutex, SWITCH_MUTEX_NESTED, profile->pool);
				switch_mutex_init(&profile->flag_mutex, SWITCH_MUTEX_NESTED, profile->pool);

				switch_mutex_init(&profile->device_name_lock_mutex, SWITCH_MUTEX_NESTED, profile->pool);

				for (param = switch_xml_child(xsettings, "param"); param; param = param->next) {
					char *var = (char *) switch_xml_attr_soft(param, "name");
					char *val = (char *) switch_xml_attr_soft(param, "value");

					if (skinny_profile_set(profile, var, val) != SWITCH_STATUS_SUCCESS) {
						switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
								"Unable to set skinny setting '%s'. Does it exists?\n", var);
					}
				} /* param */

				/* The environment toggle, when set and non-empty, has final
				 * precedence over the XML param (including disabling it).
				 * Parsing is strict: only recognised true/false tokens
				 * override; invalid values are logged and ignored (keeping
				 * the XML/default value). */
				{
					const char *io_uring_env = getenv("FS_SKINNY_IO_URING");
					if (io_uring_env && *io_uring_env) {
						int enabled = 0;
						if (skinny_parse_io_uring_toggle(io_uring_env, &enabled)) {
							__atomic_store_n(&profile->io_uring, enabled, __ATOMIC_RELEASE);
						} else {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									"skinny: invalid FS_SKINNY_IO_URING value '%s'; keeping XML/default setting\n",
									io_uring_env);
						}
					}
				}
#if !defined(SKINNY_HAVE_IO_URING)
				__atomic_store_n(&profile->io_uring, 0, __ATOMIC_RELEASE);
#endif

				if (!profile->dialplan) {
					skinny_profile_set(profile, "dialplan","XML");
				}

				if (!profile->context) {
					skinny_profile_set(profile, "context","default");
				}

				if (!profile->patterns_dialplan) {
					skinny_profile_set(profile, "patterns-dialplan","XML");
				}

				if (!profile->patterns_context) {
					skinny_profile_set(profile, "patterns-context","skinny-patterns");
				}

				if (!profile->ext_voicemail) {
					skinny_profile_set(profile, "ext-voicemail", "vmain");
				}

				if (!profile->ext_redial) {
					skinny_profile_set(profile, "ext-redial", "redial");
				}

				if (!profile->ext_meetme) {
					skinny_profile_set(profile, "ext-meetme", "conference");
				}

				if (!profile->ext_pickup) {
					skinny_profile_set(profile, "ext-pickup", "pickup");
				}

				if (!profile->ext_cfwdall) {
					skinny_profile_set(profile, "ext-pickup", "cfwdall");
				}

				if (profile->port == 0) {
					profile->port = 2000;
				}

				/* Soft Key Set Sets */
				switch_core_hash_init(&profile->soft_key_set_sets_hash);
				if ((xsoft_key_set_sets = switch_xml_child(xprofile, "soft-key-set-sets"))) {
					switch_xml_t xsoft_key_set_set;
					for (xsoft_key_set_set = switch_xml_child(xsoft_key_set_sets, "soft-key-set-set"); xsoft_key_set_set; xsoft_key_set_set = xsoft_key_set_set->next) {
						char *soft_key_set_set_name = (char *) switch_xml_attr_soft(xsoft_key_set_set, "name");
						if (soft_key_set_set_name) {
							switch_xml_t xsoft_key_set;
							skinny_message_t *message;
							message = switch_core_alloc(profile->pool, 12+sizeof(message->data.soft_key_set));
							message->type = SOFT_KEY_SET_RES_MESSAGE;
							message->length = 4 + sizeof(message->data.soft_key_set);
							message->data.soft_key_set.soft_key_set_offset = 0;
							message->data.soft_key_set.soft_key_set_count = 11;
							message->data.soft_key_set.total_soft_key_set_count = 11;
							for (xsoft_key_set = switch_xml_child(xsoft_key_set_set, "soft-key-set"); xsoft_key_set; xsoft_key_set = xsoft_key_set->next) {
								uint32_t soft_key_set_id;
								if ((soft_key_set_id = skinny_str2soft_key_set(switch_xml_attr_soft(xsoft_key_set, "name"))) != -1) {
									char *val =switch_core_strdup(profile->pool, switch_xml_attr_soft(xsoft_key_set, "value"));
									size_t string_len = strlen(val);
									size_t string_pos, start = 0;
									int field_no = 0;
									if (zstr(val)) {
										continue;
									}
									if (soft_key_set_id > 15) {
										switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
												"soft-key-set name '%s' is greater than 15 in soft-key-set-set '%s' in profile %s.\n",
												switch_xml_attr_soft(xsoft_key_set, "name"), soft_key_set_set_name, profile->name);
										continue;
									}
									for (string_pos = 0; string_pos <= string_len; string_pos++) {
										if ((val[string_pos] == ',') || (string_pos == string_len)) {
											val[string_pos] = '\0';
											if (field_no > 15) {
												switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
														"soft-key-set name '%s' is limited to 16 buttons in soft-key-set-set '%s' in profile %s.\n",
														switch_xml_attr_soft(xsoft_key_set, "name"), soft_key_set_set_name, profile->name);
												break;
											}
											message->data.soft_key_set.soft_key_set[soft_key_set_id].soft_key_template_index[field_no++] = skinny_str2soft_key_event(&val[start]);
											start = string_pos+1;
										}
									}
								} else {
									switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
											"Unknown soft-key-set name '%s' in soft-key-set-set '%s' in profile %s.\n",
											switch_xml_attr_soft(xsoft_key_set, "name"), soft_key_set_set_name, profile->name);
								}
							} /* soft-key-set */
							switch_core_hash_insert(profile->soft_key_set_sets_hash, soft_key_set_set_name, message);
						} else {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									"<soft-key-set-set> is missing a name attribute in profile %s.\n", profile->name);
						}
					} /* soft-key-set-set */
				} else {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							"<soft-key-set-sets> is missing in profile %s.\n", profile->name);
				} /* soft-key-set-sets */
				if (!switch_core_hash_find(profile->soft_key_set_sets_hash, "default")) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
							"Profile %s doesn't have a default <soft-key-set-set>. Profile ignored.\n", profile->name);
					switch_core_destroy_memory_pool(&profile_pool);
					continue;
				}

				/* Device Name Locks */
				switch_core_hash_init(&profile->device_name_lock_hash);

				/* Device types */
				switch_core_hash_init(&profile->device_type_params_hash);
				if ((xdevice_types = switch_xml_child(xprofile, "device-types"))) {
					switch_xml_t xdevice_type;
					for (xdevice_type = switch_xml_child(xdevice_types, "device-type"); xdevice_type; xdevice_type = xdevice_type->next) {
						uint32_t id = skinny_str2device_type(switch_xml_attr_soft(xdevice_type, "id"));
						if (id != 0) {
							char *id_str = switch_mprintf("%d", id);
							skinny_device_type_params_t *params = switch_core_alloc(profile->pool, sizeof(skinny_device_type_params_t));
							for (param = switch_xml_child(xdevice_type, "param"); param; param = param->next) {
								char *var = (char *) switch_xml_attr_soft(param, "name");
								char *val = (char *) switch_xml_attr_soft(param, "value");

								if (!strcasecmp(var, "firmware-version")) {
									snprintf(params->firmware_version, 16, "%s", val);
								}
							} /* param */
							switch_core_hash_insert(profile->device_type_params_hash, id_str, params);
							switch_safe_free(id_str);
						} else {
							switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
									"Unknow device type %s in profile %s.\n", switch_xml_attr_soft(xdevice_type, "id"), profile->name);
						}
					}
				}

				/* Database */
				switch_snprintf(dbname, sizeof(dbname), "skinny_%s", profile->name);
				profile->dbname = switch_core_strdup(profile->pool, dbname);




				if ((dbh = skinny_get_db_handle(profile))) {
					switch_cache_db_test_reactive(dbh, "select count(*) from skinny_devices", NULL, devices_sql);
					switch_cache_db_test_reactive(dbh, "select count(*) from skinny_lines", NULL, lines_sql);
					switch_cache_db_test_reactive(dbh, "select count(*) from skinny_buttons", NULL, buttons_sql);
					switch_cache_db_test_reactive(dbh, "select count(*) from skinny_active_lines", NULL, active_lines_sql);
					switch_cache_db_release_db_handle(&dbh);
				}

				skinny_profile_respawn(profile, 0);

				/* Register profile */
				switch_core_hash_insert(skinny_globals.profile_hash, profile->name, profile);
				profile = NULL;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						"Settings are missing from profile %s.\n", profile_name);
			} /* settings */
		} /* profile */
	}
	switch_xml_free(xml);
	switch_mutex_unlock(skinny_globals.mutex);

	return SWITCH_STATUS_SUCCESS;
}

static void skinny_user_to_device_event_handler(switch_event_t *event)
{
	char *profile_name = switch_event_get_header_nil(event, "Skinny-Profile-Name");
	skinny_profile_t *profile;

	if ((profile = skinny_find_profile(profile_name))) {
		char *device_name = switch_event_get_header_nil(event, "Skinny-Device-Name");
		uint32_t device_instance = atoi(switch_event_get_header_nil(event, "Skinny-Station-Instance"));
		listener_t *listener = NULL;
		skinny_profile_find_listener_by_device_name_and_instance(profile, device_name, device_instance, &listener);
		if(listener) {
			uint32_t message_type = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Message-Id"));
			uint32_t application_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Application-Id"));
			uint32_t line_instance = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Line-Instance"));
			uint32_t call_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Call-Id"));
			uint32_t transaction_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Transaction-Id"));
			uint32_t data_length;
			uint32_t sequence_flag = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Sequence-Flag"));
			uint32_t display_priority = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Display-Priority"));
			uint32_t conference_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Conference-Id"));
			uint32_t app_instance_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-App-Instance-Id"));
			uint32_t routing_id = atoi(switch_event_get_header_nil(event, "Skinny-UserToDevice-Routing-Id"));
			char *data = switch_event_get_body(event);
			if (message_type == 0) {
				message_type = skinny_str2message_type(switch_event_get_header_nil(event, "Skinny-UserToDevice-Message-Id-String"));
			}
			switch(message_type) {
				case USER_TO_DEVICE_DATA_MESSAGE:
					data_length = strlen(data); /* we ignore data_length sent */
					send_data(listener, message_type,
							application_id, line_instance, call_id, transaction_id, data_length,
							data);
					break;
				case USER_TO_DEVICE_DATA_VERSION1_MESSAGE:
					data_length = strlen(data); /* we ignore data_length sent */
					send_extended_data(listener, message_type,
							application_id, line_instance, call_id, transaction_id, data_length,
							sequence_flag, display_priority, conference_id, app_instance_id, routing_id,
							data);
					break;
				default:
					skinny_log_l(listener, SWITCH_LOG_WARNING, "Incorrect message type %s (%d).\n", skinny_message_type2str(message_type), message_type);
			}
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"Device %s:%d in profile '%s' not found.\n", device_name, device_instance, profile_name);
		}
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"Profile '%s' not found.\n", profile_name);
	}
}

static void skinny_call_state_event_handler(switch_event_t *event)
{
	char *subclass;

	if ((subclass = switch_event_get_header_nil(event, "Event-Subclass")) && !strcasecmp(subclass, SKINNY_EVENT_CALL_STATE)) {
		char *profile_name = switch_event_get_header_nil(event, "Skinny-Profile-Name");
		char *device_name = switch_event_get_header_nil(event, "Skinny-Device-Name");
		uint32_t device_instance = atoi(switch_event_get_header_nil(event, "Skinny-Station-Instance"));
		uint32_t line_instance = atoi(switch_event_get_header_nil(event, "Skinny-Line-Instance"));
		uint32_t call_id = atoi(switch_event_get_header_nil(event, "Skinny-Call-Id"));
		uint32_t call_state = atoi(switch_event_get_header_nil(event, "Skinny-Call-State"));
		skinny_profile_t *profile;
		listener_t *listener = NULL;
		char *line_instance_condition, *call_id_condition;
		char *sql;

		if ((profile = skinny_find_profile(profile_name))) {
			skinny_profile_find_listener_by_device_name_and_instance(profile, device_name, device_instance, &listener);
			if(listener) {
				if(line_instance > 0) {
					line_instance_condition = switch_mprintf("line_instance=%d", line_instance);
				} else {
					line_instance_condition = switch_mprintf("1=1");
				}
				switch_assert(line_instance_condition);
				if(call_id > 0) {
					call_id_condition = switch_mprintf("call_id=%d", call_id);
				} else {
					call_id_condition = switch_mprintf("1=1");
				}
				switch_assert(call_id_condition);

				if ((sql = switch_mprintf(
								"UPDATE skinny_active_lines "
								"SET call_state=%d "
								"WHERE device_name='%q' AND device_instance=%d "
								"AND %q AND %q",
								call_state,
								listener->device_name, listener->device_instance,
								line_instance_condition, call_id_condition
							 ))) {
					skinny_execute_sql(listener->profile, sql, listener->profile->sql_mutex);
					switch_safe_free(sql);
				}
				switch_safe_free(line_instance_condition);
				switch_safe_free(call_id_condition);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						"Device %s:%d in profile '%s' not found.\n", device_name, device_instance, profile_name);
			}
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"Profile '%s' not found.\n", profile_name);
		}
	}
}

struct skinny_message_waiting_event_handler_helper {
	skinny_profile_t *profile;
	switch_bool_t yn;
	int total_new_messages;
	int total_saved_messages;
	int total_new_urgent_messages;
	int total_saved_urgent_messages;
};

int skinny_message_waiting_event_handler_callback(void *pArg, int argc, char **argv, char **columnNames)
{
	char *device_name = argv[0];
	uint32_t device_instance = atoi(argv[1]);

	struct skinny_message_waiting_event_handler_helper *helper = pArg;
	listener_t *listener = NULL;

	skinny_profile_find_listener_by_device_name_and_instance(helper->profile,
			device_name, device_instance, &listener);

	if (listener) {
		if (helper->yn == SWITCH_TRUE) {
			char buffer[32];
			char *label;
			send_set_lamp(listener, SKINNY_BUTTON_VOICEMAIL, 0, SKINNY_LAMP_ON);

			label = skinny_textid2raw(SKINNY_TEXTID_YOU_HAVE_VOICEMAIL);
			sprintf(buffer, "%s: (%d/%d urgents)", label, helper->total_new_messages, helper->total_new_urgent_messages);
			switch_safe_free(label);

			send_display_pri_notify(listener, 5, 10, buffer);
		} else {
			send_set_lamp(listener, SKINNY_BUTTON_VOICEMAIL, 0, SKINNY_LAMP_OFF);
			send_clear_prompt_status(listener, 0, 0);
		}
	}
	return 0;
}

static void skinny_message_waiting_event_handler(switch_event_t *event)
{
	char *account, *dup_account, *yn, *host, *user, *count_str;
	char *pname = NULL;
	skinny_profile_t *profile = NULL;
	char *sql;

	if (!(account = switch_event_get_header(event, "mwi-message-account"))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Missing required Header 'MWI-Message-Account'\n");
		return;
	}

	if (!strncmp("sip:", account, 4)) {
		return;
	}

	if (!(yn = switch_event_get_header(event, "mwi-messages-waiting"))) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Missing required Header 'MWI-Messages-Waiting'\n");
		return;
	}
	dup_account = strdup(account);
	switch_assert(dup_account != NULL);
	switch_split_user_domain(dup_account, &user, &host);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "MWI Event received for account %s with messages waiting %s\n", account, yn);

	if ((pname = switch_event_get_header(event, "skinny-profile"))) {
		if (!(profile = skinny_find_profile(pname))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "No profile %s\n", pname);
		}
	}

	if (!profile) {
		if (!host || !(profile = skinny_find_profile_by_domain(host))) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Cannot find profile with domain %s\n", switch_str_nil(host));
			switch_safe_free(dup_account);
			return;
		}
	}

	count_str = switch_event_get_header(event, "mwi-voice-message");

	if ((sql = switch_mprintf(
					"SELECT device_name, device_instance FROM skinny_lines "
					"WHERE value='%q' AND line_instance=1", user))) {
		struct skinny_message_waiting_event_handler_helper helper = {0};
		helper.profile = profile;
		helper.yn = switch_true(yn);
		if (count_str) {
			sscanf(count_str,"%d/%d (%d/%d)",
					&helper.total_new_messages, &helper.total_saved_messages,
					&helper.total_new_urgent_messages, &helper.total_saved_urgent_messages);
		}
		skinny_execute_sql_callback(profile, profile->sql_mutex, sql,  skinny_message_waiting_event_handler_callback, &helper);
		switch_safe_free(sql);
	}

	switch_safe_free(dup_account);
}


static void skinny_trap_event_handler(switch_event_t *event)
{
	const char *cond = switch_event_get_header(event, "condition");


	if (cond && !strcmp(cond, "network-address-change") && skinny_globals.auto_restart) {
		const char *old_ip4 = switch_event_get_header_nil(event, "network-address-previous-v4");
		const char *new_ip4 = switch_event_get_header_nil(event, "network-address-change-v4");
		const char *old_ip6 = switch_event_get_header_nil(event, "network-address-previous-v6");
		const char *new_ip6 = switch_event_get_header_nil(event, "network-address-change-v6");
		switch_hash_index_t *hi;
		const void *var;
		void *val;
		skinny_profile_t *profile;

		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "EVENT_TRAP: IP change detected\n");
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "IP change detected [%s]->[%s] [%s]->[%s]\n", old_ip4, new_ip4, old_ip6, new_ip6);

		switch_mutex_lock(skinny_globals.mutex);
		if (skinny_globals.profile_hash) {
			for (hi = switch_core_hash_first(skinny_globals.profile_hash); hi; hi = switch_core_hash_next(&hi)) {
				switch_core_hash_this(hi, &var, NULL, &val);
				if ((profile = (skinny_profile_t *) val) && profile->auto_restart) {
					if (!strcmp(profile->ip, old_ip4)) {
						skinny_profile_set(profile, "ip", new_ip4);
					} else if (!strcmp(profile->ip, old_ip6)) {
						skinny_profile_set(profile, "ip", new_ip6);
					}
					skinny_profile_respawn(profile, 0);
				}
			}
		}
		switch_mutex_unlock(skinny_globals.mutex);
	}

}

/*****************************************************************************/
SWITCH_MODULE_LOAD_FUNCTION(mod_skinny_load)
{
	switch_hash_index_t *hi;
	/* skinny_globals init */
	memset(&skinny_globals, 0, sizeof(skinny_globals));

	if (switch_core_new_memory_pool(&skinny_globals.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "OH OH no pool\n");
		return SWITCH_STATUS_TERM;
	}
	switch_mutex_init(&skinny_globals.mutex, SWITCH_MUTEX_NESTED, skinny_globals.pool);

	switch_mutex_lock(skinny_globals.mutex);
	switch_core_hash_init(&skinny_globals.profile_hash);
	skinny_globals.running = 1;
	skinny_globals.auto_restart = SWITCH_TRUE;
	switch_mutex_unlock(skinny_globals.mutex);

	/* load_skinny_config does it's own locking */
	load_skinny_config();

	switch_mutex_lock(skinny_globals.mutex);

	/* at least one profile */
	if (switch_core_hash_empty( skinny_globals.profile_hash)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "No profile found!\n");
		return SWITCH_STATUS_TERM;
	}
	/* bind to events */
	if ((switch_event_bind_removable(modname, SWITCH_EVENT_CUSTOM, SKINNY_EVENT_CALL_STATE, skinny_call_state_event_handler, NULL, &skinny_globals.call_state_node) != SWITCH_STATUS_SUCCESS)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't bind our call_state handler!\n");
		return SWITCH_STATUS_TERM;
	}
	if ((switch_event_bind_removable(modname, SWITCH_EVENT_MESSAGE_WAITING, NULL, skinny_message_waiting_event_handler, NULL, &skinny_globals.message_waiting_node) != SWITCH_STATUS_SUCCESS)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Couldn't bind our message waiting handler!\n");
		/* Not such severe to prevent loading */
	}
	if ((switch_event_bind_removable(modname, SWITCH_EVENT_TRAP, NULL, skinny_trap_event_handler, NULL, &skinny_globals.trap_node) != SWITCH_STATUS_SUCCESS)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING, "Couldn't bind our trap handler!\n");
		/* Not such severe to prevent loading */
	}
	if ((switch_event_bind_removable(modname, SWITCH_EVENT_CUSTOM, SKINNY_EVENT_USER_TO_DEVICE, skinny_user_to_device_event_handler, NULL, &skinny_globals.user_to_device_node) != SWITCH_STATUS_SUCCESS)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't bind our user_to_device handler!\n");
		/* Not such severe to prevent loading */
	}

	/* reserve events */
	if (switch_event_reserve_subclass(SKINNY_EVENT_REGISTER) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_REGISTER);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_UNREGISTER) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_UNREGISTER);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_EXPIRE) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_EXPIRE);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_ALARM) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_ALARM);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_CALL_STATE) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_CALL_STATE);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_USER_TO_DEVICE) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_USER_TO_DEVICE);
		return SWITCH_STATUS_TERM;
	}
	if (switch_event_reserve_subclass(SKINNY_EVENT_DEVICE_TO_USER) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Couldn't register subclass %s!\n", SKINNY_EVENT_DEVICE_TO_USER);
		return SWITCH_STATUS_TERM;
	}

	/* connect my internal structure to the blank pointer passed to me */
	*module_interface = switch_loadable_module_create_module_interface(skinny_globals.pool, modname);
	skinny_endpoint_interface = switch_loadable_module_create_interface(*module_interface, SWITCH_ENDPOINT_INTERFACE);
	skinny_endpoint_interface->interface_name = "skinny";
	skinny_endpoint_interface->io_routines = &skinny_io_routines;
	skinny_endpoint_interface->state_handler = &skinny_state_handlers;

	skinny_api_register(module_interface);

	/* launch listeners */
	for (hi = switch_core_hash_first(skinny_globals.profile_hash); hi; hi = switch_core_hash_next(&hi)) {
		void *val;
		skinny_profile_t *profile;

		switch_core_hash_this(hi, NULL, NULL, &val);
		profile = (skinny_profile_t *) val;

		launch_skinny_profile_thread(profile);
	}
	switch_mutex_unlock(skinny_globals.mutex);

	/* indicate that the module should continue to be loaded */
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_MODULE_SHUTDOWN_FUNCTION(mod_skinny_shutdown)
{
	switch_hash_index_t *hi;
	void *val;
	switch_memory_pool_t *pool = skinny_globals.pool;
	switch_mutex_t *mutex = skinny_globals.mutex;
	int sanity = 0;

	skinny_api_unregister();

	/* release events */
	switch_event_unbind(&skinny_globals.user_to_device_node);
	switch_event_unbind(&skinny_globals.call_state_node);
	switch_event_unbind(&skinny_globals.message_waiting_node);
	switch_event_unbind(&skinny_globals.trap_node);
	switch_event_free_subclass(SKINNY_EVENT_REGISTER);
	switch_event_free_subclass(SKINNY_EVENT_UNREGISTER);
	switch_event_free_subclass(SKINNY_EVENT_EXPIRE);
	switch_event_free_subclass(SKINNY_EVENT_ALARM);
	switch_event_free_subclass(SKINNY_EVENT_CALL_STATE);
	switch_event_free_subclass(SKINNY_EVENT_USER_TO_DEVICE);
	switch_event_free_subclass(SKINNY_EVENT_DEVICE_TO_USER);

	switch_mutex_lock(mutex);

	skinny_globals.running = 0;

	/* kill listeners */
	walk_listeners(kill_listener, NULL);

	/* close sockets */
	switch_mutex_lock(skinny_globals.mutex);
	for (hi = switch_core_hash_first(skinny_globals.profile_hash); hi; hi = switch_core_hash_next(&hi)) {
		skinny_profile_t *profile;
		switch_core_hash_this(hi, NULL, NULL, &val);
		profile = (skinny_profile_t *) val;

		close_socket(&profile->sock, profile);

		while (profile->listener_threads) {
			switch_yield(100000);
			walk_listeners(kill_listener, NULL);
			if (++sanity >= 200) {
				break;
			}
		}
		{
			int profile_sanity = 0;
			while (profile->profile_thread_running && profile_sanity < 100) {
				switch_yield(100000);
				profile_sanity++;
			}
			if (profile->profile_thread_running) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
						"skinny: profile %s accept thread still active during shutdown\n", profile->name);
				continue;
			}
		}
		switch_core_destroy_memory_pool(&profile->pool);
	}
	switch_mutex_unlock(skinny_globals.mutex);

	switch_core_hash_destroy(&skinny_globals.profile_hash);
	memset(&skinny_globals, 0, sizeof(skinny_globals));
	switch_mutex_unlock(mutex);
	switch_core_destroy_memory_pool(&pool);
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
