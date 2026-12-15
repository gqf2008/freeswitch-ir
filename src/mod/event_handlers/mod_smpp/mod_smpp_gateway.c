/*
* FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
* Copyright (C) 2005-2015, Anthony Minessale II <anthm@freeswitch.org>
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
* William King <william.king@quentustech.com>
*
* mod_smpp.c -- smpp client and server implementation using libsmpp
*
* using libsmpp from: http://cgit.osmocom.org/libsmpp/
*
*/


#include <mod_smpp.h>

static void *SWITCH_THREAD_FUNC mod_smpp_gateway_read_thread(switch_thread_t *thread, void *obj);

/* Gateway lifecycle flags may be observed by the reader, sender and teardown
 * threads; keep all accesses atomic and socket pointer lookups guarded by
 * io_mutex.  Blocking socket I/O never holds io_mutex: it takes a reference to
 * the socket under io_mutex, runs outside the lock, and releases it
 * afterwards.  Teardown detaches the socket under io_mutex, shuts it down
 * outside the lock to wake blocked I/O, waits for active references to drain,
 * and only then closes it (unless quarantined). */

/* Strict io-uring toggle parser shared by XML and environment settings.
 * Returns 1 if value is a recognised true/false token, 0 otherwise. */
int mod_smpp_parse_io_uring_toggle(const char *value, int *enabled)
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

static int mod_smpp_gateway_running(mod_smpp_gateway_t *gateway)
{
	return gateway && __atomic_load_n(&gateway->running, __ATOMIC_ACQUIRE) != 0;
}

static void mod_smpp_gateway_set_running(mod_smpp_gateway_t *gateway, int running)
{
	if (gateway) {
		__atomic_store_n(&gateway->running, running ? 1u : 0u, __ATOMIC_RELEASE);
	}
}

static int mod_smpp_gateway_thread_running(mod_smpp_gateway_t *gateway)
{
	return gateway && __atomic_load_n(&gateway->thread_running, __ATOMIC_ACQUIRE) != 0;
}

static void mod_smpp_gateway_set_thread_running(mod_smpp_gateway_t *gateway, int running)
{
	if (gateway) {
		__atomic_store_n(&gateway->thread_running, running ? 1 : 0, __ATOMIC_RELEASE);
	}
}

static void mod_smpp_gateway_set_io_uring_enabled(mod_smpp_gateway_t *gateway, int enabled)
{
	if (gateway) {
		__atomic_store_n(&gateway->io_uring, enabled ? 1 : 0, __ATOMIC_RELEASE);
	}
}

static int mod_smpp_gateway_io_quarantined(mod_smpp_gateway_t *gateway)
{
	return gateway && __atomic_load_n(&gateway->io_quarantined, __ATOMIC_ACQUIRE) != 0;
}

static void mod_smpp_gateway_socket_release(mod_smpp_gateway_t *gateway)
{
	if (!gateway) {
		return;
	}
	if (gateway->io_mutex) {
		switch_mutex_lock(gateway->io_mutex);
		if (gateway->active_io > 0) {
			gateway->active_io--;
		}
		if (gateway->active_io == 0 && gateway->io_cond) {
			switch_thread_cond_broadcast(gateway->io_cond);
		}
		switch_mutex_unlock(gateway->io_mutex);
	} else if (gateway->active_io > 0) {
		gateway->active_io--;
	}
}

static switch_socket_t *mod_smpp_gateway_socket_acquire(mod_smpp_gateway_t *gateway, int *out_quarantined)
{
	switch_socket_t *sock = NULL;

	if (out_quarantined) {
		*out_quarantined = 0;
	}
	if (!gateway) {
		return NULL;
	}
	if (gateway->io_mutex) {
		switch_mutex_lock(gateway->io_mutex);
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		if (out_quarantined) {
			*out_quarantined = 1;
		}
	} else if (gateway->socket) {
		sock = gateway->socket;
		gateway->active_io++;
	}
	if (gateway->io_mutex) {
		switch_mutex_unlock(gateway->io_mutex);
	}
	return sock;
}

/* Detach the current socket under io_mutex, shutdown outside the lock to wake
 * blocked traditional/io_uring waiters, wait for in-flight references to
 * drain, then close unless the gateway is quarantined.  Returns 1 when a
 * quarantined socket was intentionally left open. */
static int mod_smpp_gateway_close_socket(mod_smpp_gateway_t *gateway)
{
	switch_socket_t *sock = NULL;
	int quarantined = 0;

	if (!gateway) {
		return 0;
	}
	if (gateway->io_mutex) {
		switch_mutex_lock(gateway->io_mutex);
	}
	sock = gateway->socket;
	gateway->socket = NULL;
	if (gateway->io_mutex) {
		switch_mutex_unlock(gateway->io_mutex);
	}
	if (!sock) {
		return 0;
	}

	switch_socket_shutdown(sock, SWITCH_SHUTDOWN_READWRITE);
	if (gateway->io_mutex) {
		int waited = 0;
		switch_mutex_lock(gateway->io_mutex);
		while (gateway->active_io > 0 && waited < 5000) {
			if (gateway->io_cond) {
				if (switch_thread_cond_timedwait(gateway->io_cond, gateway->io_mutex, 100000) == SWITCH_STATUS_TIMEOUT) {
					waited += 100;
				}
			} else {
				switch_mutex_unlock(gateway->io_mutex);
				switch_yield(10000);
				waited += 10;
				switch_mutex_lock(gateway->io_mutex);
			}
		}
		if (gateway->active_io > 0) {
			/* Never close a socket another thread may still be using. */
			__atomic_store_n(&gateway->io_quarantined, 1, __ATOMIC_RELEASE);
			mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
		}
		quarantined = mod_smpp_gateway_io_quarantined(gateway) || gateway->active_io > 0;
		switch_mutex_unlock(gateway->io_mutex);
	} else {
		quarantined = mod_smpp_gateway_io_quarantined(gateway) || gateway->active_io > 0;
	}
	if (quarantined) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"smpp: gateway[%s] socket is quarantined; leaving fd open instead of closing\n", gateway->name);
		return 1;
	}
	switch_socket_close(sock);
	return 0;
}

/*****************************************************************************/
/* OPTIONAL io_uring SOCKET IO (Linux, opt-in)                               */
/*****************************************************************************/
/*
 * mod_smpp keeps one blocking reader thread per gateway plus synchronous
 * senders.  When enabled with the gateway parameter "io-uring" or the
 * FS_SMPP_IO_URING environment variable, self-managed TCP connect, send and
 * recv are submitted through raw io_uring syscalls.  Toggle parsing is strict
 * (1/true/yes/on and 0/false/no/off, case-insensitive); XML sets the base
 * value (default off), a valid non-empty environment value overrides XML, and
 * an invalid or empty environment value leaves the XML value unchanged.
 *
 *  - gateway->recv_ring is used by connect/authenticate/read (the connect
 *    caller and the read thread never overlap: connect runs either during
 *    gateway creation before the read thread starts, or from the read thread
 *    itself during reconnect).
 *  - gateway->send_ring is used by senders and serialized by send_mutex so
 *    ASCII PDUs are never interleaved and the ring has a single user.
 *  - gateway->io_mutex guards only socket pointer/lifecycle state and
 *    in-flight socket references.  Blocking reads/sends and io_uring
 *    submission/waiting run outside io_mutex with a socket reference held;
 *    teardown detaches the socket, shutdown()s it outside the lock to wake
 *    waiters, waits for references to drain, and only then closes it.
 *  - If a ring is abandoned/leaked while a request may still be owned by the
 *    kernel, the gateway is sticky-quarantined: the fd is never closed/reused
 *    and traditional I/O is refused for that socket, preventing duplicate or
 *    reordered bytes.
 *  - Every request has a unique user_data generation; CQEs with other
 *    user_data values are ignored.  Kernel-targeted data buffers, connect_addr
 *    and timeout_ts are owned by the ring, not caller stack buffers.
 *    wait_op() reaps the operation and any timeout/cancel requests before
 *    returning.  On timeout it submits IORING_OP_ASYNC_CANCEL, retries
 *    transient cancel results, and waits for the target's CQE.  If cancel is
 *    unsupported (EINVAL/ENOSYS/EOPNOTSUPP/EPERM/EACCES) or the ring fails
 *    while a request is still pending, the ring and its kernel-referenced
 *    allocations are abandoned/leaked intentionally rather than freed under a
 *    pending request.
 *  - EINTR/EAGAIN are retried, partial sends advance and retry, partial
 *    receives are accumulated by the exact-length helpers, EOF is reported
 *    as an error.  recv waits for shutdown() to wake it on gateway teardown.
 *  - <linux/io_uring.h> availability is probed with __has_include (with no
 *    unconditional include fallback), and the setup/enter syscall numbers
 *    must be defined.  The required opcodes (including POLL_ADD and
 *    ASYNC_CANCEL) are verified at ring creation via IORING_REGISTER_PROBE.
 *    If the header or syscall numbers are missing, setup/probe fails, or an
 *    opcode is rejected (EINVAL/ENOSYS/EOPNOTSUPP/EPERM/EACCES), the gateway
 *    disables io_uring and uses the original blocking APR/switch_socket path.
 *    The traditional path remains the default and the non-Linux/no-header
 *    fallback.
 */
#if defined(__linux__) && defined(__has_include)
# if __has_include(<linux/io_uring.h>) && __has_include(<sys/syscall.h>)
#  include <linux/io_uring.h>
#  include <sys/syscall.h>
#  if defined(__NR_io_uring_setup) && defined(__NR_io_uring_enter)
#   define MOD_SMPP_HAVE_IO_URING 1
#  endif
# endif
#endif

#if defined(MOD_SMPP_HAVE_IO_URING)

#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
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
#ifndef IORING_OP_NOP
#define IORING_OP_NOP 0
#endif
#ifndef IORING_OP_POLL_ADD
#define IORING_OP_POLL_ADD 6
#endif
#ifndef IORING_OP_TIMEOUT
#define IORING_OP_TIMEOUT 11
#endif
#ifndef IORING_OP_ASYNC_CANCEL
#define IORING_OP_ASYNC_CANCEL 14
#endif
#ifndef IORING_OP_CONNECT
#define IORING_OP_CONNECT 16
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

static int mod_smpp_gateway_io_uring_enabled(mod_smpp_gateway_t *gateway)
{
	return gateway && __atomic_load_n(&gateway->io_uring, __ATOMIC_ACQUIRE) != 0;
}

/* CQE/error results that mean the kernel rejects the operation rather than a
 * fatal connection condition; -EPERM/-EACCES commonly come from seccomp or
 * io_uring_disabled and are treated as unsupported fallback too. */
static int mod_smpp_uring_errno_unsupported(int err)
{
	return err == EINVAL || err == ENOSYS || err == EOPNOTSUPP || err == EPERM || err == EACCES;
}

/* Sticky per-gateway quarantine: once any ring is abandoned/leaked the kernel
 * may still own a request on this socket, so traditionally reading/writing the
 * same socket could duplicate or reorder bytes.  Keep the fd open (never close
 * or reuse it from here) and refuse all further socket I/O. */
static void mod_smpp_gateway_quarantine(mod_smpp_gateway_t *gateway, const char *reason)
{
	int expected = 0;
	switch_socket_t *sock = NULL;

	if (!gateway) {
		return;
	}
	if (!__atomic_compare_exchange_n(&gateway->io_quarantined, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
			"smpp: gateway[%s] io_uring state unresolved (%s); quarantining socket and refusing traditional socket IO\n",
			gateway->name, reason ? reason : "fatal ring error");

	/* Take a socket reference so a concurrent teardown cannot close it until
	 * shutdown() has woken local blocked waits.  shutdown() is not close(); it
	 * only wakes waiters and leaves the fd/APR socket quarantined. */
	if (gateway->io_mutex) {
		switch_mutex_lock(gateway->io_mutex);
		if (gateway->socket) {
			sock = gateway->socket;
			gateway->active_io++;
		}
		switch_mutex_unlock(gateway->io_mutex);
	} else if (gateway->socket) {
		sock = gateway->socket;
		gateway->active_io++;
	}
	if (sock) {
		switch_socket_shutdown(sock, SWITCH_SHUTDOWN_READWRITE);
		mod_smpp_gateway_socket_release(gateway);
	}
}

#define MOD_SMPP_URING_ENTRIES 64
#define MOD_SMPP_URING_PROBE_OPS 64
#define MOD_SMPP_CONNECT_TIMEOUT_MS 3000
#define MOD_SMPP_SEND_TIMEOUT_MS 1000

struct mod_smpp_uring_probe_op {
	uint8_t op;
	uint8_t resv;
	uint16_t flags;
	uint32_t resv2;
};

struct mod_smpp_uring_probe {
	uint8_t last_op;
	uint8_t ops_len;
	uint16_t resv;
	uint32_t resv2[3];
	struct mod_smpp_uring_probe_op ops[MOD_SMPP_URING_PROBE_OPS];
};

/* Matches struct __kernel_timespec used by IORING_OP_TIMEOUT (16 bytes). */
struct mod_smpp_uring_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct mod_smpp_uring {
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
	struct sockaddr_storage connect_addr;
	socklen_t connect_addrlen;
	struct mod_smpp_uring_timespec timeout_ts;
};

static uint64_t mod_smpp_uring_next_ud(struct mod_smpp_uring *r)
{
	uint64_t ud;

	do {
		ud = ++r->next_ud;
	} while (ud == 0);
	return ud;
}

static int mod_smpp_uring_enter(struct mod_smpp_uring *r, unsigned submit, unsigned min_complete)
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

static int mod_smpp_uring_probe(int fd)
{
#ifdef __NR_io_uring_register
	static const unsigned char required[] = {
		IORING_OP_POLL_ADD,
		IORING_OP_TIMEOUT,
		IORING_OP_ASYNC_CANCEL,
		IORING_OP_CONNECT,
		IORING_OP_SEND,
		IORING_OP_RECV
	};
	struct mod_smpp_uring_probe *probe;
	long ret;
	size_t i;

	probe = calloc(1, sizeof(*probe));
	if (!probe) {
		return 0;
	}
	do {
		ret = syscall(__NR_io_uring_register, fd, IORING_REGISTER_PROBE, probe, MOD_SMPP_URING_PROBE_OPS);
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

static struct mod_smpp_uring *mod_smpp_uring_create(void)
{
	struct mod_smpp_uring *r;
	struct io_uring_params p;
	size_t sq_sz, cq_sz;
	int fd;

	r = calloc(1, sizeof(*r));
	if (!r) {
		return NULL;
	}
	r->fd = -1;
	memset(&p, 0, sizeof(p));
	fd = (int) syscall(__NR_io_uring_setup, MOD_SMPP_URING_ENTRIES, &p);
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
	if (!mod_smpp_uring_probe(fd)) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"smpp: required io_uring opcodes unsupported; disabling io_uring\n");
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

static void mod_smpp_uring_destroy(struct mod_smpp_uring *r)
{
	if (!r) {
		return;
	}
	if (r->leaked) {
		/* Pending kernel requests may still reference the ring mappings,
		 * timeout_ts, connect_addr or stage_buf.  Leak them intentionally. */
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
 * free any kernel-referenced allocation (mappings, timeout_ts, connect_addr,
 * stage_buf).  Mark the ring broken so callers disable/fall back, and let
 * destroy() leak the ring intentionally. */
static void mod_smpp_uring_abandon(struct mod_smpp_uring *r, const char *reason)
{
	if (!r) {
		return;
	}
	if (!r->leaked) {
		r->leaked = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"smpp: abandoning io_uring ring (%s); leaking ring state to keep pending requests valid\n",
				reason ? reason : "fatal ring error");
	}
	r->broken = 1;
}

static void mod_smpp_uring_kill(struct mod_smpp_uring *r)
{
	mod_smpp_uring_abandon(r, "fatal ring error");
}

static int mod_smpp_uring_peek_cqe(struct mod_smpp_uring *r, struct io_uring_cqe *out)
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

static void mod_smpp_uring_cqe_advance(struct mod_smpp_uring *r)
{
	unsigned head;

	head = __atomic_load_n(r->cq_head, __ATOMIC_RELAXED);
	__atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
}

static struct io_uring_sqe *mod_smpp_uring_get_sqe(struct mod_smpp_uring *r)
{
	unsigned head, tail, idx;

	if (!r || r->fd < 0 || r->broken) {
		return NULL;
	}
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_tail_local - head >= r->entries) {
		unsigned pending = r->sq_tail_local - head;
		if (pending == 0 || mod_smpp_uring_enter(r, pending, 0) < 0) {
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

static int mod_smpp_uring_submit_sqe(struct mod_smpp_uring *r, struct io_uring_sqe *sqe)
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
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (head == tail_before) {
		r->sq_tail_local = tail_before;
		__atomic_store_n(r->sq_tail, r->sq_tail_local, __ATOMIC_RELEASE);
	} else {
		/* The kernel may already own the SQE and its buffer; never let the
		   ring be unmapped/freed from under it. */
		mod_smpp_uring_abandon(r, "submit completion state unknown");
	}
	return -1;
}

/* All kernel-touched buffers are owned by the ring.  If the ring has to be
 * abandoned because a request cannot be cancelled/reaped, these allocations
 * are leaked together with the ring instead of being freed under the kernel. */
static int mod_smpp_uring_stage(struct mod_smpp_uring *r, const void *src, switch_size_t len)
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

static int mod_smpp_uring_submit_recv(struct mod_smpp_uring *r, int fd, void *buf, switch_size_t len, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	(void) buf;
	if (mod_smpp_uring_stage(r, NULL, len) != 0) {
		return -1;
	}
	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	if (len > 0x7fffffffU) {
		len = 0x7fffffffU;
	}
	sqe->opcode = IORING_OP_RECV;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) r->stage_buf;
	sqe->len = (uint32_t) len;
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_submit_send(struct mod_smpp_uring *r, int fd, const void *buf, switch_size_t len, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	if (mod_smpp_uring_stage(r, buf, len) != 0) {
		return -1;
	}
	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	if (len > 0x7fffffffU) {
		len = 0x7fffffffU;
	}
	sqe->opcode = IORING_OP_SEND;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) r->stage_buf;
	sqe->len = (uint32_t) len;
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_submit_connect(struct mod_smpp_uring *r, int fd, const struct sockaddr *addr,
		socklen_t addrlen, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	if (!r || !addr || addrlen == 0 || addrlen > sizeof(r->connect_addr)) {
		return -1;
	}
	memset(&r->connect_addr, 0, sizeof(r->connect_addr));
	memcpy(&r->connect_addr, addr, addrlen);
	r->connect_addrlen = addrlen;
	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	sqe->opcode = IORING_OP_CONNECT;
	sqe->fd = fd;
	sqe->addr = (uint64_t) (uintptr_t) &r->connect_addr;
	sqe->off = (uint64_t) r->connect_addrlen;
	sqe->len = 0;
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_submit_poll(struct mod_smpp_uring *r, int fd, unsigned events, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = fd;
	sqe->poll_events = (uint16_t) events; /* old-UAPI-compatible field */
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_submit_timeout(struct mod_smpp_uring *r, int timeout_ms, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	r->timeout_ts.tv_sec = timeout_ms / 1000;
	r->timeout_ts.tv_nsec = (int64_t) (timeout_ms % 1000) * 1000000LL;
	sqe->opcode = IORING_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (uint64_t) (uintptr_t) &r->timeout_ts;
	sqe->len = 1; /* count: complete after one timeout */
	sqe->off = 0; /* reserved, must be zero */
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_submit_cancel(struct mod_smpp_uring *r, uint64_t target_ud, uint64_t *ud_out)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;

	sqe = mod_smpp_uring_get_sqe(r);
	if (!sqe) {
		return -1;
	}
	ud = mod_smpp_uring_next_ud(r);
	sqe->opcode = IORING_OP_ASYNC_CANCEL;
	sqe->fd = -1;
	sqe->addr = target_ud;
	sqe->user_data = ud;
	if (mod_smpp_uring_submit_sqe(r, sqe) != 0) {
		return -1;
	}
	*ud_out = ud;
	return 0;
}

static int mod_smpp_uring_wait_any(struct mod_smpp_uring *r)
{
	struct io_uring_cqe cqe;
	long ret;

	if (!r || r->fd < 0) {
		return -1;
	}
	if (mod_smpp_uring_peek_cqe(r, &cqe)) {
		return 0;
	}
	for (;;) {
		ret = syscall(__NR_io_uring_enter, r->fd, 0, 1, IORING_ENTER_GETEVENTS, NULL, 0);
		if (ret >= 0) {
			if (mod_smpp_uring_peek_cqe(r, &cqe)) {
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

static int mod_smpp_uring_wait_op(struct mod_smpp_uring *r, uint64_t op_ud, int timeout_ms, int *out_res, int *out_timed_out)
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
		if (mod_smpp_uring_submit_timeout(r, timeout_ms, &timeout_ud) != 0) {
			mod_smpp_uring_abandon(r, "timeout submission failed");
			return -1;
		}
		timeout_armed = 1;
	}

	for (;;) {
		while (mod_smpp_uring_peek_cqe(r, &cqe)) {
			uint64_t ud = cqe.user_data;
			int res = cqe.res;

			mod_smpp_uring_cqe_advance(r);
			if (ud == op_ud) {
				have_op = 1;
				op_res = res;
			} else if (timeout_armed && ud == timeout_ud) {
				have_timeout = 1;
				timeout_res = res;
			} else if (cancel_state == 1 && ud == cancel_ud) {
				cancel_state = 2;
				if (mod_smpp_uring_errno_unsupported(-res)) {
					/* Cancel is unsupported.  If the main operation already
					 * completed, only the timeout request remains pending and
					 * references r->timeout_ts; leak the ring so it stays valid
					 * while still returning the operation result. */
					if (cancel_kind == 1 && have_op) {
						mod_smpp_uring_abandon(r, "async cancel unsupported");
						*out_res = op_res;
						return 0;
					}
					mod_smpp_uring_abandon(r, "async cancel unsupported");
					return -1;
				}
				if (res == -EINTR || res == -EAGAIN || res == -EBUSY) {
					if (++cancel_retries > 16) {
						mod_smpp_uring_abandon(r, "async cancel retries exhausted");
						return -1;
					}
					cancel_state = 0; /* retry submission */
				} else if (res < 0 && res != -ENOENT && res != -EALREADY) {
					/* Unexpected cancel failure: unless both target(s) were
					 * already reaped, do not free ring-referenced state. */
					if (!((cancel_kind == 2 && have_op) || (cancel_kind == 1 && have_op && have_timeout))) {
						mod_smpp_uring_abandon(r, "async cancel failed");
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
				mod_smpp_uring_abandon(r, "timeout opcode failed");
				return -1;
			}
			/* Timeout expired: cancel the operation and wait for its CQE. */
			cancel_kind = 2;
			cancel_target = op_ud;
			cancel_state = 0;
		}

		if (cancel_kind && cancel_state == 0) {
			if (mod_smpp_uring_submit_cancel(r, cancel_target, &cancel_ud) == 0) {
				cancel_state = 1;
				cancel_submit_tries = 0;
			} else if (r->broken || r->leaked) {
				mod_smpp_uring_abandon(r, "cancel submission failed");
				return -1;
			} else if (++cancel_submit_tries >= 8) {
				mod_smpp_uring_abandon(r, "cancel submission retries exhausted");
				return -1;
			} else {
				switch_yield(1000);
				continue;
			}
		}

		if (mod_smpp_uring_wait_any(r) != 0) {
			mod_smpp_uring_abandon(r, "ring wait failed");
			return -1;
		}
	}
}

static void mod_smpp_gateway_disable_io_uring(mod_smpp_gateway_t *gateway, const char *reason)
{
	int expected = 1;

	if (!gateway) {
		return;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
		return;
	}
	if (!__atomic_compare_exchange_n(&gateway->io_uring, &expected, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
			"smpp: io_uring unavailable for gateway[%s] (%s); falling back to traditional socket IO\n",
			gateway->name, reason ? reason : "unsupported");
}

/* Caller holds send_mutex when the gateway has one.  Traditional sends never
 * hold io_mutex across the blocking switch_socket_send(): the socket is
 * referenced under io_mutex, sent outside it, and released afterwards so
 * destroy/reconnect can shutdown() to wake a blocked sender and close only
 * after the reference drains. */
static switch_status_t mod_smpp_gateway_send_buffer_locked(mod_smpp_gateway_t *gateway, const char *buf, switch_size_t *len)
{
	switch_size_t total, sent = 0;
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	int fallback = 0;
	switch_socket_t *sock = NULL;

	if (!gateway || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	total = *len;
	if (total == 0) {
		return SWITCH_STATUS_SUCCESS;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		*len = 0;
		return SWITCH_STATUS_FALSE;
	}
	if (mod_smpp_gateway_io_uring_enabled(gateway) && gateway->send_ring && gateway->io_mutex) {
		while (sent < total) {
			uint64_t op_ud = 0;
			int fd = -1;
			int submitted = 0;
			int res = 0;
			int timed_out = 0;
			int err;

			if (mod_smpp_gateway_io_quarantined(gateway)) {
				status = SWITCH_STATUS_FALSE;
				break;
			}
			sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
			if (!sock) {
				status = SWITCH_STATUS_FALSE;
				break;
			}
			fd = switch_socket_fd_get(sock);
			if (fd >= 0) {
				submitted = (mod_smpp_uring_submit_send(gateway->send_ring, fd, buf + sent,
							total - sent, &op_ud) == 0);
			}
			if (!submitted) {
				int broken = gateway->send_ring->broken || gateway->send_ring->leaked;

				if (broken) {
					mod_smpp_uring_kill(gateway->send_ring);
					mod_smpp_gateway_quarantine(gateway, "send submit ring failure");
					status = SWITCH_STATUS_FALSE;
				} else if (sent == 0) {
					fallback = 1;
				} else {
					status = SWITCH_STATUS_FALSE;
				}
				mod_smpp_gateway_socket_release(gateway);
				break;
			}
			if (mod_smpp_uring_wait_op(gateway->send_ring, op_ud, MOD_SMPP_SEND_TIMEOUT_MS, &res, &timed_out) != 0) {
				mod_smpp_uring_kill(gateway->send_ring);
				mod_smpp_gateway_quarantine(gateway, "send ring failure");
				mod_smpp_gateway_socket_release(gateway);
				status = SWITCH_STATUS_FALSE;
				break;
			}
			if (gateway->send_ring->broken || gateway->send_ring->leaked) {
				/* Operation completed but cancel/timeout ownership could not be
				 * confirmed; the ring is abandoned, so never fall back. */
				mod_smpp_gateway_quarantine(gateway, "send ring abandoned");
				mod_smpp_gateway_socket_release(gateway);
				status = SWITCH_STATUS_FALSE;
				break;
			}
			mod_smpp_gateway_socket_release(gateway);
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
			if (mod_smpp_uring_errno_unsupported(err)) {
				mod_smpp_gateway_disable_io_uring(gateway, "send unsupported");
				if (sent == 0 && !mod_smpp_gateway_io_quarantined(gateway)) {
					fallback = 1;
				} else {
					status = SWITCH_STATUS_FALSE;
				}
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
		if (!fallback) {
			*len = sent;
			return status;
		}
		if (mod_smpp_gateway_io_quarantined(gateway)) {
			*len = sent;
			return SWITCH_STATUS_FALSE;
		}
		/* Fall through to the traditional socket send while still holding
		 * send_mutex so PDUs cannot interleave with concurrent senders. */
	}
	sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
	if (!sock) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
	} else {
		status = switch_socket_send(sock, buf, len);
		mod_smpp_gateway_socket_release(gateway);
	}
	return status;
}

static switch_status_t mod_smpp_gateway_send_buffer(mod_smpp_gateway_t *gateway, const char *buf, switch_size_t *len)
{
	switch_status_t status;
	int send_locked = 0;

	if (!gateway || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	if (gateway->send_mutex) {
		switch_mutex_lock(gateway->send_mutex);
		send_locked = 1;
	}
	status = mod_smpp_gateway_send_buffer_locked(gateway, buf, len);
	if (send_locked) {
		switch_mutex_unlock(gateway->send_mutex);
	}
	return status;
}

static switch_status_t mod_smpp_uring_recv_exact(mod_smpp_gateway_t *gateway, char *buf, switch_size_t want)
{
	switch_size_t got = 0;
	switch_socket_t *sock = NULL;
	switch_status_t status = SWITCH_STATUS_GENERR;
	int fd = -1;

	if (!mod_smpp_gateway_io_uring_enabled(gateway) || !gateway->recv_ring || !gateway->io_mutex) {
		return SWITCH_STATUS_NOTIMPL;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		return SWITCH_STATUS_GENERR;
	}
	if (want == 0) {
		return SWITCH_STATUS_SUCCESS;
	}
	sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
	if (!sock) {
		return SWITCH_STATUS_GENERR;
	}
	fd = switch_socket_fd_get(sock);
	if (fd < 0) {
		mod_smpp_gateway_socket_release(gateway);
		return SWITCH_STATUS_GENERR;
	}
	while (got < want) {
		uint64_t op_ud = 0;
		int submitted = 0;
		int res = 0;
		int timed_out = 0;
		int err;

		if (mod_smpp_gateway_io_quarantined(gateway)) {
			status = SWITCH_STATUS_GENERR;
			break;
		}
		submitted = (mod_smpp_uring_submit_recv(gateway->recv_ring, fd, buf + got, want - got, &op_ud) == 0);
		if (!submitted) {
			if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
				mod_smpp_uring_kill(gateway->recv_ring);
				mod_smpp_gateway_quarantine(gateway, "recv submit ring failure");
				status = SWITCH_STATUS_GENERR;
			} else {
				status = (got == 0) ? SWITCH_STATUS_NOTIMPL : SWITCH_STATUS_GENERR;
			}
			break;
		}
		if (mod_smpp_uring_wait_op(gateway->recv_ring, op_ud, 0, &res, &timed_out) != 0) {
			mod_smpp_uring_kill(gateway->recv_ring);
			mod_smpp_gateway_quarantine(gateway, "recv ring failure");
			status = SWITCH_STATUS_GENERR;
			break;
		}
		if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
			mod_smpp_gateway_quarantine(gateway, "recv ring abandoned");
			status = SWITCH_STATUS_GENERR;
			break;
		}
		if (timed_out) {
			continue;
		}
		if (res > 0) {
			switch_size_t n = (switch_size_t) res;
			switch_size_t need = want - got;
			if (n > need) {
				n = need;
			}
			if (n && gateway->recv_ring->stage_buf) {
				memcpy(buf + got, gateway->recv_ring->stage_buf, n);
			}
			got += n;
			continue;
		}
		if (res == 0) {
			status = SWITCH_STATUS_FALSE;
			break;
		}
		err = -res;
		if (err == EINTR) {
			continue;
		}
		if (err == EAGAIN || err == EWOULDBLOCK) {
			switch_yield(10000);
			continue;
		}
		if (mod_smpp_uring_errno_unsupported(err)) {
			status = (got == 0) ? SWITCH_STATUS_NOTIMPL : SWITCH_STATUS_GENERR;
			break;
		}
		status = (switch_status_t) err;
		break;
	}
	mod_smpp_gateway_socket_release(gateway);
	return status;
}

static int mod_smpp_gateway_socket_error(switch_socket_t *sock)
{
	int err = 0;
	socklen_t len = sizeof(err);
	int fd = sock ? switch_socket_fd_get(sock) : -1;

	if (fd >= 0) {
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (void *) &err, &len) != 0) {
			err = errno;
		}
	} else {
		err = EBADF;
	}
	return err;
}

static switch_status_t mod_smpp_gateway_uring_connect(mod_smpp_gateway_t *gateway, int *unsupported, int *need_reset)
{
	struct addrinfo hints;
	struct addrinfo *ai = NULL;
	char portbuf[16];
	uint64_t op_ud = 0;
	uint64_t poll_ud = 0;
	switch_socket_t *sock = NULL;
	switch_status_t status = SWITCH_STATUS_GENERR;
	int fd = -1;
	int submitted = 0;
	int result = 0;
	int poll_submitted = 0;
	int poll_res = 0;
	int timed_out = 0;
	int err = 0;

	*unsupported = 0;
	*need_reset = 0;
	if (!mod_smpp_gateway_io_uring_enabled(gateway) || !gateway->recv_ring || !gateway->io_mutex) {
		return SWITCH_STATUS_NOTIMPL;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		return SWITCH_STATUS_GENERR;
	}
	if (!mod_smpp_gateway_running(gateway)) {
		return SWITCH_STATUS_FALSE;
	}
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET; /* mirrors switch_sockaddr_info_get(..., SWITCH_INET, ...) */
	hints.ai_socktype = SOCK_STREAM;
	snprintf(portbuf, sizeof(portbuf), "%u", gateway->port);
	if (getaddrinfo(gateway->host, portbuf, &hints, &ai) != 0 || !ai) {
		/* Let the traditional path use the pre-resolved switch_sockaddr_t. */
		if (ai) {
			freeaddrinfo(ai);
		}
		return SWITCH_STATUS_NOTIMPL;
	}

	sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
	if (!sock) {
		status = SWITCH_STATUS_FALSE;
		goto done;
	}
	if (!mod_smpp_gateway_running(gateway)) {
		status = SWITCH_STATUS_FALSE;
		goto done;
	}
	if (!ai->ai_addr || ai->ai_addrlen == 0) {
		status = SWITCH_STATUS_NOTIMPL;
		goto done;
	}
	fd = switch_socket_fd_get(sock);
	if (fd < 0) {
		status = SWITCH_STATUS_NOTIMPL;
		goto done;
	}
	submitted = (mod_smpp_uring_submit_connect(gateway->recv_ring, fd,
				(const struct sockaddr *) ai->ai_addr, (socklen_t) ai->ai_addrlen, &op_ud) == 0);
	if (!submitted) {
		if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
			mod_smpp_uring_kill(gateway->recv_ring);
			mod_smpp_gateway_quarantine(gateway, "connect submit ring failure");
			status = SWITCH_STATUS_GENERR;
		} else {
			status = SWITCH_STATUS_NOTIMPL;
		}
		goto done;
	}
	/* Once submitted, the kernel may have started a nonblocking connect on
	 * this socket; a later traditional fallback must use a fresh socket. */
	*need_reset = 1;
	if (mod_smpp_uring_wait_op(gateway->recv_ring, op_ud, MOD_SMPP_CONNECT_TIMEOUT_MS, &result, &timed_out) != 0) {
		mod_smpp_uring_kill(gateway->recv_ring);
		mod_smpp_gateway_quarantine(gateway, "connect ring failure");
		status = SWITCH_STATUS_GENERR;
		goto done;
	}
	if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
		mod_smpp_gateway_quarantine(gateway, "connect ring abandoned");
		status = SWITCH_STATUS_GENERR;
		goto done;
	}
	if (timed_out) {
		status = SWITCH_STATUS_TIMEOUT;
		goto done;
	}
	if (result == 0) {
		status = mod_smpp_gateway_io_quarantined(gateway) ? SWITCH_STATUS_GENERR : SWITCH_STATUS_SUCCESS;
		goto done;
	}
	if (result == -EINPROGRESS) {
		/* Some kernels complete a nonblocking connect with -EINPROGRESS; wait
		   for writability, then check SO_ERROR. */
		if (!mod_smpp_gateway_running(gateway) || mod_smpp_gateway_io_quarantined(gateway)) {
			status = SWITCH_STATUS_GENERR;
			goto done;
		}
		poll_submitted = (mod_smpp_uring_submit_poll(gateway->recv_ring, fd, POLLOUT, &poll_ud) == 0);
		if (!poll_submitted) {
			if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
				mod_smpp_uring_kill(gateway->recv_ring);
				mod_smpp_gateway_quarantine(gateway, "connect poll submit ring failure");
				status = SWITCH_STATUS_GENERR;
			} else {
				/* Cannot complete the in-progress connect via io_uring poll;
				 * disable/fallback on a fresh socket. */
				status = SWITCH_STATUS_NOTIMPL;
			}
			goto done;
		}
		if (mod_smpp_uring_wait_op(gateway->recv_ring, poll_ud, MOD_SMPP_CONNECT_TIMEOUT_MS, &poll_res, &timed_out) != 0) {
			mod_smpp_uring_kill(gateway->recv_ring);
			mod_smpp_gateway_quarantine(gateway, "connect poll ring failure");
			status = SWITCH_STATUS_GENERR;
			goto done;
		}
		if (gateway->recv_ring->broken || gateway->recv_ring->leaked) {
			mod_smpp_gateway_quarantine(gateway, "connect poll ring abandoned");
			status = SWITCH_STATUS_GENERR;
			goto done;
		}
		if (timed_out) {
			status = SWITCH_STATUS_TIMEOUT;
			goto done;
		}
		if (poll_res < 0) {
			err = -poll_res;
			if (mod_smpp_uring_errno_unsupported(err)) {
				/* POLL_ADD unsupported: disable io_uring and fall back to
				 * the traditional connect path on a fresh socket. */
				*unsupported = 1;
				status = SWITCH_STATUS_NOTIMPL;
			} else {
				status = SWITCH_STATUS_GENERR;
			}
			goto done;
		}
		err = mod_smpp_gateway_socket_error(sock);
		if (err != 0) {
			errno = err;
			status = SWITCH_STATUS_GENERR;
			goto done;
		}
		status = mod_smpp_gateway_io_quarantined(gateway) ? SWITCH_STATUS_GENERR : SWITCH_STATUS_SUCCESS;
		goto done;
	}
	err = -result;
	if (mod_smpp_uring_errno_unsupported(err)) {
		*unsupported = 1;
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "smpp: connect io_uring result %d is unsupported\n", err);
		status = SWITCH_STATUS_NOTIMPL;
		goto done;
	}
	errno = err;
	status = SWITCH_STATUS_GENERR;

 done:
	if (sock) {
		mod_smpp_gateway_socket_release(gateway);
	}
	freeaddrinfo(ai);
	return status;
}

#else /* !defined(MOD_SMPP_HAVE_IO_URING) */

static switch_status_t mod_smpp_gateway_send_buffer_locked(mod_smpp_gateway_t *gateway, const char *buf, switch_size_t *len)
{
	switch_status_t status;
	switch_socket_t *sock = NULL;

	if (!gateway || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	if (*len == 0) {
		return SWITCH_STATUS_SUCCESS;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		*len = 0;
		status = SWITCH_STATUS_FALSE;
	} else {
		sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
		if (!sock) {
			*len = 0;
			status = SWITCH_STATUS_FALSE;
		} else {
			status = switch_socket_send(sock, buf, len);
			mod_smpp_gateway_socket_release(gateway);
		}
	}
	return status;
}

static switch_status_t mod_smpp_gateway_send_buffer(mod_smpp_gateway_t *gateway, const char *buf, switch_size_t *len)
{
	switch_status_t status;
	int send_locked = 0;

	if (!gateway || !buf || !len) {
		return SWITCH_STATUS_GENERR;
	}
	if (gateway->send_mutex) {
		switch_mutex_lock(gateway->send_mutex);
		send_locked = 1;
	}
	status = mod_smpp_gateway_send_buffer_locked(gateway, buf, len);
	if (send_locked) {
		switch_mutex_unlock(gateway->send_mutex);
	}
	return status;
}

#endif /* defined(MOD_SMPP_HAVE_IO_URING) */

switch_status_t mod_smpp_gateway_create(mod_smpp_gateway_t **gw, char *name, char *host, int port, int debug, char *system_id,
										char *password, char *system_type, char *profile, int io_uring) {
	mod_smpp_gateway_t *gateway = NULL;
	switch_memory_pool_t *pool = NULL;

  	switch_core_new_memory_pool(&pool);

	gateway = switch_core_alloc(pool, sizeof(mod_smpp_gateway_t));

	gateway->pool = pool;
	mod_smpp_gateway_set_running(gateway, 1);
	gateway->sequence = 1;
	gateway->name = name ? switch_core_strdup(gateway->pool, name) : "default";
	gateway->host = host ? switch_core_strdup(gateway->pool, host) : "localhost";
	gateway->port = port ? port : 8000;
	gateway->debug = debug;
	gateway->system_id = system_id ? switch_core_strdup(gateway->pool, system_id) : "username";
	gateway->password = password ? switch_core_strdup(gateway->pool, password) : "password";
	gateway->system_type = system_type ? switch_core_strdup(gateway->pool, system_type) : "freeswitch_smpp";
	gateway->profile = profile ? switch_core_strdup(gateway->pool, profile) : "default";
	gateway->recv_ring = NULL;
	gateway->send_ring = NULL;
	gateway->io_mutex = NULL;
	gateway->send_mutex = NULL;
	gateway->io_cond = NULL;
	gateway->active_io = 0;
	__atomic_store_n(&gateway->io_quarantined, 0, __ATOMIC_RELEASE);
	mod_smpp_gateway_set_thread_running(gateway, 0);

	/* The environment toggle, when set and non-empty, has final precedence
	 * over the XML param (including disabling it).  Parsing is strict: only
	 * recognised true/false tokens override; invalid values are logged and
	 * ignored (keeping the XML/default value). */
	mod_smpp_gateway_set_io_uring_enabled(gateway, io_uring ? 1 : 0);
	{
		const char *io_uring_env = getenv("FS_SMPP_IO_URING");
		if (io_uring_env && *io_uring_env) {
			int enabled = 0;
			if (mod_smpp_parse_io_uring_toggle(io_uring_env, &enabled)) {
				mod_smpp_gateway_set_io_uring_enabled(gateway, enabled);
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						"smpp: invalid FS_SMPP_IO_URING value '%s'; keeping XML/default setting\n", io_uring_env);
			}
		}
	}
#if !defined(MOD_SMPP_HAVE_IO_URING)
	mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
#endif

	switch_mutex_init(&(gateway->conn_mutex), SWITCH_MUTEX_UNNESTED, mod_smpp_globals.pool);
	switch_mutex_init(&(gateway->io_mutex), SWITCH_MUTEX_UNNESTED, mod_smpp_globals.pool);
	switch_mutex_init(&(gateway->send_mutex), SWITCH_MUTEX_UNNESTED, mod_smpp_globals.pool);
	if (switch_thread_cond_create(&gateway->io_cond, mod_smpp_globals.pool) != SWITCH_STATUS_SUCCESS) {
		gateway->io_cond = NULL;
	}

#if defined(MOD_SMPP_HAVE_IO_URING)
	if (mod_smpp_gateway_io_uring_enabled(gateway)) {
		gateway->recv_ring = mod_smpp_uring_create();
		if (gateway->recv_ring) {
			gateway->send_ring = mod_smpp_uring_create();
		}
		if (!gateway->recv_ring || !gateway->send_ring) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
					"smpp: io_uring_setup failed for gateway[%s]; falling back to traditional socket IO\n", gateway->name);
			if (gateway->recv_ring) {
				mod_smpp_uring_destroy(gateway->recv_ring);
				gateway->recv_ring = NULL;
			}
			if (gateway->send_ring) {
				mod_smpp_uring_destroy(gateway->send_ring);
				gateway->send_ring = NULL;
			}
			mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
		}
	}
#endif

	if ( switch_sockaddr_info_get(&(gateway->socketaddr), gateway->host, SWITCH_INET,
								  gateway->port, 0, mod_smpp_globals.pool) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to get socketaddr info\n");
		goto err;
	}

	if ( switch_socket_create(&(gateway->socket), switch_sockaddr_get_family(gateway->socketaddr),
							  SOCK_STREAM, SWITCH_PROTO_TCP, gateway->pool) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create the socket\n");
		goto err;
	}

	if (mod_smpp_gateway_connect(gateway) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to connect to gateway[%s]\n", gateway->name);
		goto err;
	}

	/* Start gateway read thread */
	switch_threadattr_create(&(gateway->thd_attr), mod_smpp_globals.pool);
	switch_threadattr_detach_set(gateway->thd_attr, 1);
	switch_threadattr_stacksize_set(gateway->thd_attr, SWITCH_THREAD_STACKSIZE);
	mod_smpp_gateway_set_thread_running(gateway, 1);
	if (switch_thread_create(&(gateway->thread), gateway->thd_attr, mod_smpp_gateway_read_thread, (void *) gateway, mod_smpp_globals.pool) != SWITCH_STATUS_SUCCESS) {
		mod_smpp_gateway_set_thread_running(gateway, 0);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to start read thread for gateway[%s]\n", gateway->name);
		goto err;
	}

	switch_core_hash_insert(mod_smpp_globals.gateways, name, (void *) gateway);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Gateway %s created\n", gateway->host);

	*gw = gateway;
	return SWITCH_STATUS_SUCCESS;

 err:
	mod_smpp_gateway_destroy(&gateway);
	return SWITCH_STATUS_GENERR;

}

switch_status_t mod_smpp_gateway_authenticate(mod_smpp_gateway_t *gateway) {
    bind_transceiver_t *req_b = calloc(sizeof(bind_transceiver_t), 1);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_event_t *event = NULL;
	switch_size_t write_len = 0;
	unsigned int command_id = 0;
	uint8_t local_buffer[1024] = {0};
	int local_buffer_len = 1024;

    req_b->command_length   = 0;
    req_b->command_id       = BIND_TRANSCEIVER;
    req_b->command_status   = ESME_ROK;
    req_b->addr_npi         = 1;
    req_b->addr_ton         = 1;

	strncpy( (char *)req_b->address_range, gateway->host, sizeof(req_b->address_range));

	if ( gateway->system_id ) {
		snprintf((char *)req_b->system_id, sizeof(req_b->system_id), "%s",  gateway->system_id);
	}

	if ( gateway->password ) {
		snprintf((char *)req_b->password, sizeof(req_b->password), "%s", gateway->password);
	}

	if ( gateway->system_type ) {
		snprintf((char *)req_b->system_type, sizeof(req_b->system_type), "%s", gateway->system_type);
	}

    req_b->interface_version = SMPP_VERSION;

    mod_smpp_gateway_get_next_sequence(gateway, &(req_b->sequence_number));

	// Not thread safe due to smpp34_errno and smpp34_strerror since they are global to running process.
	// The risk here is that the errno and strerror variables will be corrupted due to race conditions if there are errors
    if ( smpp34_pack2( local_buffer, sizeof(local_buffer), &local_buffer_len, (void*)req_b) != 0 ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error in smpp_pack():%d:\n%s\n", smpp34_errno, smpp34_strerror);
		status = SWITCH_STATUS_GENERR;
		goto done;
	}

	write_len = local_buffer_len;

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) req_b);
	}

	if ( mod_smpp_gateway_send_buffer(gateway, (char *) local_buffer, &write_len) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to send on the socket\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    if( write_len != local_buffer_len ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Was not able to send entire buffer\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	/* Receive the response */
	if ( mod_smpp_gateway_connection_read(gateway, &event, &command_id) != SWITCH_STATUS_SUCCESS){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Authentication failed for gateawy[%s]\n", gateway->name);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	} else {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Authentication successful for gateway[%s]\n", gateway->name);
	}

 done:
	if ( (mod_smpp_globals.debug || gateway->debug ) && event ) {
		char *str = NULL;
		switch_event_serialize(event, &str, SWITCH_TRUE);
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Auth response: %s\n", str);
		switch_safe_free(str);
	}

	if ( req_b ) {
		switch_safe_free(req_b);
	}

	return status;
}

static switch_status_t mod_smpp_gateway_create_socket(mod_smpp_gateway_t *gateway)
{
	switch_socket_t *sock = NULL;

	if (!gateway || !gateway->socketaddr || !gateway->pool) {
		return SWITCH_STATUS_GENERR;
	}
	if (switch_socket_create(&sock, switch_sockaddr_get_family(gateway->socketaddr),
				SOCK_STREAM, SWITCH_PROTO_TCP, gateway->pool) != SWITCH_STATUS_SUCCESS) {
		return SWITCH_STATUS_GENERR;
	}
	if (gateway->io_mutex) {
		switch_mutex_lock(gateway->io_mutex);
	}
	if (!mod_smpp_gateway_running(gateway) || mod_smpp_gateway_io_quarantined(gateway) || gateway->socket) {
		if (gateway->io_mutex) {
			switch_mutex_unlock(gateway->io_mutex);
		}
		switch_socket_shutdown(sock, SWITCH_SHUTDOWN_READWRITE);
		switch_socket_close(sock);
		return SWITCH_STATUS_GENERR;
	}
	gateway->socket = sock;
	if (gateway->io_mutex) {
		switch_mutex_unlock(gateway->io_mutex);
	}
	return SWITCH_STATUS_SUCCESS;
}

/* When connecting to a gateway, the first message must be an authentication attempt */
switch_status_t mod_smpp_gateway_connect(mod_smpp_gateway_t *gateway) {
	switch_status_t status;
	int connected = 0;

	if (!gateway) {
		return SWITCH_STATUS_GENERR;
	}
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		return SWITCH_STATUS_GENERR;
	}
	if (!mod_smpp_gateway_running(gateway)) {
		return SWITCH_STATUS_FALSE;
	}
	if (gateway->socket) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Closing existing socket\n");
	}
	/* Never hold io_mutex across shutdown/close or blocking connect: detach,
	 * wake blocked senders/readers, wait for active references to drain, then
	 * close (or quarantine the socket if a ring is leaked). */
	if (mod_smpp_gateway_close_socket(gateway) || mod_smpp_gateway_io_quarantined(gateway)) {
		return SWITCH_STATUS_GENERR;
	}
	if (!mod_smpp_gateway_running(gateway)) {
		return SWITCH_STATUS_FALSE;
	}
	if (mod_smpp_gateway_create_socket(gateway) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create the socket\n");
		return SWITCH_STATUS_GENERR;
	}

#if defined(MOD_SMPP_HAVE_IO_URING)
	{
		int connect_reset_socket = 0;

		if (mod_smpp_gateway_io_uring_enabled(gateway) && gateway->recv_ring) {
			int unsupported = 0;
			int need_reset = 0;

			status = mod_smpp_gateway_uring_connect(gateway, &unsupported, &need_reset);
			if (status == SWITCH_STATUS_SUCCESS) {
				connected = 1;
			} else if (status == SWITCH_STATUS_NOTIMPL) {
				if (unsupported || need_reset) {
					mod_smpp_gateway_disable_io_uring(gateway, unsupported ? "connect unsupported" : "connect fallback");
					connect_reset_socket = need_reset;
				}
			} else if (status == SWITCH_STATUS_TIMEOUT) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Timed out connecting socket for gateway[%s]\n", gateway->name);
				return SWITCH_STATUS_GENERR;
			} else {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to connect the socket %d\n", status);
				return SWITCH_STATUS_GENERR;
			}
		}
		if (!connected && connect_reset_socket) {
			if (mod_smpp_gateway_close_socket(gateway) || mod_smpp_gateway_io_quarantined(gateway)) {
				return SWITCH_STATUS_GENERR;
			}
			if (!mod_smpp_gateway_running(gateway)) {
				return SWITCH_STATUS_GENERR;
			}
			if (mod_smpp_gateway_create_socket(gateway) != SWITCH_STATUS_SUCCESS) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to create the socket\n");
				return SWITCH_STATUS_GENERR;
			}
		}
	}
#endif

	if (!connected) {
		switch_socket_t *sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
		if (!sock || !mod_smpp_gateway_running(gateway)) {
			if (sock) {
				mod_smpp_gateway_socket_release(gateway);
			}
			return SWITCH_STATUS_GENERR;
		}
		status = switch_socket_connect(sock, gateway->socketaddr);
		mod_smpp_gateway_socket_release(gateway);
		if (status != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to connect the socket %d\n", status);
			return SWITCH_STATUS_GENERR;
		}
		if (mod_smpp_gateway_io_quarantined(gateway)) {
			return SWITCH_STATUS_GENERR;
		}
	}

	if (!mod_smpp_gateway_running(gateway) || mod_smpp_gateway_io_quarantined(gateway)) {
		return SWITCH_STATUS_GENERR;
	}
	if ( mod_smpp_gateway_authenticate(gateway) != SWITCH_STATUS_SUCCESS ) {
		return SWITCH_STATUS_GENERR;
	}

	return SWITCH_STATUS_SUCCESS;
}

/* Caller does not hold io_mutex; a per-read socket reference keeps the fd alive
 * across blocking/io_uring receive without blocking teardown shutdown(). */
switch_status_t mod_smpp_gateway_connection_read(mod_smpp_gateway_t *gateway, switch_event_t **event, unsigned int *command_id)
{
	switch_size_t read_len = 4; /* Default to reading only the first 4 bytes to read how large the PDU is */
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	uint8_t *local_buffer = calloc(2048, 1);
	uint32_t *local_buffer32 = (uint32_t *) local_buffer; /* TODO: Convert this into a union */
	switch_event_t *evt = NULL;
	generic_nack_t *gennack = NULL;
    char data[2048] = {0}; /* local buffer for unpacked PDU */
	int err = 0;
	int sock_held = 0;
	switch_socket_t *sock = NULL;

#if defined(MOD_SMPP_HAVE_IO_URING)
	if (mod_smpp_gateway_io_uring_enabled(gateway) && gateway->recv_ring && !mod_smpp_gateway_io_quarantined(gateway)) {
		switch_status_t uring_status = mod_smpp_uring_recv_exact(gateway, (char *) local_buffer, 4);

		if (uring_status == SWITCH_STATUS_NOTIMPL) {
			/* No bytes were consumed and no kernel request remains; disable
			 * io_uring and use the traditional path. */
			mod_smpp_gateway_disable_io_uring(gateway, "recv unsupported");
			read_len = 4;
		} else if (uring_status == SWITCH_STATUS_SUCCESS) {
			uint32_t total_len = ntohl(*local_buffer32);
			uint32_t body_len;

			if (total_len > 1500 || total_len < 4) {
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Corrupted PDU size from gateway [%s]\n", gateway->name);
				switch_goto_status(SWITCH_STATUS_GENERR, done);
			}
			body_len = total_len - 4;
			if (body_len > 0) {
				switch_status_t body_status = mod_smpp_uring_recv_exact(gateway, (char *) local_buffer + 4, body_len);
				if (body_status != SWITCH_STATUS_SUCCESS) {
					switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to recv on the socket\n");
					switch_goto_status(SWITCH_STATUS_GENERR, done);
				}
			}
			read_len = body_len;
			goto unpack;
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to recv on the socket\n");
			switch_goto_status(SWITCH_STATUS_GENERR, done);
		}
	}
#endif

	/* Read from socket.  Hold a socket reference across both blocking recvs so
	 * teardown can wake us with shutdown() but cannot close the socket until
	 * this read completes. */
	/* TODO: Add/Expand support for partial reads */
	if (mod_smpp_gateway_io_quarantined(gateway)) {
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}
	sock = mod_smpp_gateway_socket_acquire(gateway, NULL);
	if ( !sock ) {
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}
	sock_held = 1;
	if ( switch_socket_recv(sock, (char *) local_buffer, &read_len) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to recv on the socket\n");
	    switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	if ( read_len != 4 ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error in recv(PEEK) %d\n", (unsigned int )read_len);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	read_len = ntohl(*local_buffer32 );

	if ( read_len > 1500 ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Corrupted PDU size from gateway [%s]\n", gateway->name);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	if ( ( status = switch_socket_recv(sock, (char *) local_buffer + 4, &read_len)) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to recv on the socket %d\n", status);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

#if defined(MOD_SMPP_HAVE_IO_URING)
unpack:
#endif
	if ( smpp34_unpack2((void *)data, local_buffer, read_len + 4) ) {
		err++;
	}

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) data);
	}

	gennack = (generic_nack_t *) data;
	*command_id = gennack->command_id;

	if (err && *command_id != SUBMIT_SM_RESP) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,  "smpp: error decoding the receive buffer:%d:%s\n", smpp34_errno, smpp34_strerror);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	switch(*command_id) {
	case BIND_TRANSCEIVER_RESP:
		if ( gennack->command_status != ESME_ROK ) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Authentication Failure %d\n", gennack->command_status);
		}
		break;
	case DELIVER_SM:
		if ( gennack->command_status == ESME_ROK ) {
			deliver_sm_t *res = (deliver_sm_t *) data;

			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "New SMS received from[%s] to[%s] message[%s]\n",
							  res->source_addr, res->destination_addr, res->short_message);

			mod_smpp_message_decode(gateway, res, &evt);
		}
		break;
	case ENQUIRE_LINK:
	case ENQUIRE_LINK_RESP:
	case SUBMIT_SM_RESP:
		switch (gennack->command_status) {
		case ESME_ROK:
			//AOK
			break;
		case ESME_RINVSRCADR:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Invalid Source Addr ID: %u\n", *command_id);
			break;
		case ESME_RINVDSTADR:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Invalid Dest Addr ID: %u\n", *command_id);
			break;
		default:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Undocumented Error 0X%.8x ID: %u\n", gennack->command_status, *command_id);
			break;
		}

		break;
	default:
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unrecognized Command ID: %u\n", *command_id);
	}

	/* Only need to create/expand the event if it is one of the PDU's that we care about */
	if (evt) {
		*event = evt;
	}

 done:
	if (sock_held) {
		mod_smpp_gateway_socket_release(gateway);
	}
	switch_safe_free(local_buffer);
	return status;
}

static void *SWITCH_THREAD_FUNC mod_smpp_gateway_read_thread(switch_thread_t *thread, void *obj)
{
	mod_smpp_gateway_t *gateway = (mod_smpp_gateway_t *) obj;

	while ( mod_smpp_gateway_running(gateway) && !mod_smpp_gateway_io_quarantined(gateway) ) {
		switch_event_t *event = NULL;
		unsigned int command_id = 0;

		if ( mod_smpp_gateway_connection_read(gateway, &event, &command_id) != SWITCH_STATUS_SUCCESS) {
			if ( mod_smpp_gateway_io_quarantined(gateway) ) {
				break;
			}
			if ( mod_smpp_gateway_running(gateway) ) {
				if ( mod_smpp_gateway_connect(gateway) != SWITCH_STATUS_SUCCESS) {
					int i;
					for (i = 0; i < 10 && mod_smpp_gateway_running(gateway) && !mod_smpp_gateway_io_quarantined(gateway); i++) {
						switch_sleep(100 * 1000);
					}
				}
			}
			if (mod_smpp_gateway_io_quarantined(gateway)) {
				break;
			}
			continue;
		}

		if ( (mod_smpp_globals.debug || gateway->debug) && event) {
			char *str = NULL;
			switch_event_serialize(event, &str, 0);
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "Received message[%d]:\n%s\n\n", command_id, str);
			switch_safe_free(str);
		}

		switch(command_id) {
		case BIND_TRANSCEIVER_RESP:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Why did we get an unexpected authentication response?\n");
			break;
		case ENQUIRE_LINK:
			mod_smpp_gateway_send_enquire_link_response(gateway);
			break;
		case DELIVER_SM:
			if ( event ) {
				char *str = NULL;
				switch_event_serialize(event, &str, SWITCH_TRUE);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "Inbound SMS packet event: \n%s\n\n", str);
				switch_safe_free(str);
			}

			mod_smpp_gateway_send_deliver_sm_response(gateway, event);

			switch_core_chat_send("smpp", event);
			switch_event_destroy(&event);
			/* Fire message to the chat plan, then respond */
			break;
		case SUBMIT_SM_RESP:
		case ENQUIRE_LINK_RESP:
			break;
		default:
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unknown command_id[%d]\n", command_id);
			if ( event ) {
				char *str = NULL;
				switch_event_serialize(event, &str, SWITCH_FALSE);
				switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unknown packet event: %s\n", str);
				switch_safe_free(str);
			}
		}
	}
	mod_smpp_gateway_set_thread_running(gateway, 0);
	return 0;
}

switch_status_t mod_smpp_gateway_send_enquire_link_response(mod_smpp_gateway_t *gateway)
{
    enquire_link_resp_t *enquire_resp = calloc(sizeof(enquire_link_resp_t), 1);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_size_t write_len = 0;
	uint8_t local_buffer[128] = {0};
	int local_buffer_len = sizeof(local_buffer);

    enquire_resp->command_length   = 0;
    enquire_resp->command_id       = ENQUIRE_LINK_RESP;
    enquire_resp->command_status   = ESME_ROK;

    mod_smpp_gateway_get_next_sequence(gateway, &(enquire_resp->sequence_number));

    if ( smpp34_pack2( local_buffer, sizeof(local_buffer), &local_buffer_len, (void*)enquire_resp) != 0 ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error in smpp_pack():%d:\n%s\n", smpp34_errno, smpp34_strerror);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	write_len = local_buffer_len;

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) enquire_resp);
	}

	if ( mod_smpp_gateway_send_buffer(gateway, (char *) local_buffer, &write_len) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to send on the socket\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    if( write_len != local_buffer_len ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Was not able to send entire buffer\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

 done:
	switch_safe_free(enquire_resp);

	return status;
}

switch_status_t mod_smpp_gateway_send_deliver_sm_response(mod_smpp_gateway_t *gateway, switch_event_t *event)
{
    deliver_sm_resp_t *deliver_sm_resp = calloc(sizeof(deliver_sm_resp_t), 1);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_size_t write_len = 0;
	uint8_t local_buffer[128] = {0};
	int local_buffer_len = sizeof(local_buffer);

    deliver_sm_resp->command_length   = 0;
    deliver_sm_resp->command_id       = DELIVER_SM_RESP;
    deliver_sm_resp->command_status   = ESME_ROK;
/*	deliver_sm_resp->message_id       = 0;  Not used. calloc defaults to 0 */
	deliver_sm_resp->sequence_number  = atoi(switch_event_get_header(event, "sequence_number"));

    if ( smpp34_pack2( local_buffer, sizeof(local_buffer), &local_buffer_len, (void*)deliver_sm_resp) != 0 ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error in smpp_pack():%d:\n%s\n", smpp34_errno, smpp34_strerror);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	write_len = local_buffer_len;

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) deliver_sm_resp);
	}

	if ( mod_smpp_gateway_send_buffer(gateway, (char *) local_buffer, &write_len) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to send on the socket\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    if( write_len != local_buffer_len ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Was not able to send entire buffer\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

 done:
	switch_safe_free(deliver_sm_resp);
	return status;
}

static switch_status_t mod_smpp_gateway_send_unbind_locked(mod_smpp_gateway_t *gateway, int send_locked)
{
    unbind_t *unbind_req = calloc(sizeof(unbind_t), 1);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_size_t write_len = 0;
	uint8_t local_buffer[128] = {0};
	int local_buffer_len = sizeof(local_buffer);

    if (!gateway || !unbind_req) {
		switch_safe_free(unbind_req);
		return SWITCH_STATUS_GENERR;
	}
    unbind_req->command_length   = 0;
    unbind_req->command_id       = UNBIND;
    unbind_req->command_status   = ESME_ROK;

    mod_smpp_gateway_get_next_sequence(gateway, &(unbind_req->sequence_number));

    if ( smpp34_pack2( local_buffer, sizeof(local_buffer), &local_buffer_len, (void*)unbind_req) != 0 ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Error in smpp_pack():%d:\n%s\n", smpp34_errno, smpp34_strerror);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	write_len = local_buffer_len;

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) unbind_req);
	}

	if ((send_locked ? mod_smpp_gateway_send_buffer_locked(gateway, (char *) local_buffer, &write_len)
				: mod_smpp_gateway_send_buffer(gateway, (char *) local_buffer, &write_len)) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to send on the socket\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    if( write_len != local_buffer_len ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Was not able to send entire buffer\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

 done:
	switch_safe_free(unbind_req);

	return status;
}

switch_status_t mod_smpp_gateway_destroy(mod_smpp_gateway_t **gw)
{
	mod_smpp_gateway_t *gateway = NULL;
	switch_memory_pool_t *pool = NULL;
	int quarantined = 0;

	if ( !gw || !*gw ) {
		return SWITCH_STATUS_SUCCESS;
	}

	gateway = *gw;

	switch_core_hash_delete(mod_smpp_globals.gateways, gateway->name);

	mod_smpp_gateway_set_running(gateway, 0);

#if defined(MOD_SMPP_HAVE_IO_URING)
	if ((gateway->recv_ring && (gateway->recv_ring->leaked || gateway->recv_ring->broken)) ||
		(gateway->send_ring && (gateway->send_ring->leaked || gateway->send_ring->broken))) {
		__atomic_store_n(&gateway->io_quarantined, 1, __ATOMIC_RELEASE);
		mod_smpp_gateway_set_io_uring_enabled(gateway, 0);
	}
#endif

	if (!mod_smpp_gateway_io_quarantined(gateway)) {
		if (!gateway->send_mutex) {
			mod_smpp_gateway_send_unbind_locked(gateway, 0);
		} else if (switch_mutex_trylock(gateway->send_mutex) == SWITCH_STATUS_SUCCESS) {
			mod_smpp_gateway_send_unbind_locked(gateway, 1);
			switch_mutex_unlock(gateway->send_mutex);
		} else {
			/* A sender is blocked or in flight; skip unbind so close_socket()
			 * can shutdown() and wake it instead of waiting behind send_mutex. */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG,
					"smpp: gateway[%s] sender active; skipping unbind during teardown\n", gateway->name);
		}
	}

	/* Detach/shutdown/wait for active I/O outside io_mutex; if a ring was
	 * leaked this quarantines and leaves the socket open. */
	mod_smpp_gateway_close_socket(gateway);
	if (gateway->io_mutex) {
		int active;
		switch_mutex_lock(gateway->io_mutex);
		active = gateway->active_io;
		switch_mutex_unlock(gateway->io_mutex);
		if (active > 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
					"smpp: gateway[%s] still has %d active socket I/O operation(s); teardown failed\n",
					gateway->name, active);
			return SWITCH_STATUS_TIMEOUT;
		}
	} else if (gateway->active_io > 0) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
				"smpp: gateway[%s] still has active socket I/O; teardown failed\n", gateway->name);
		return SWITCH_STATUS_TIMEOUT;
	}

	if (gateway->thread) {
		int waited = 0;
		while (mod_smpp_gateway_thread_running(gateway) && waited < 5000) {
			switch_yield(10 * 1000);
			waited += 10;
		}
		if (mod_smpp_gateway_thread_running(gateway)) {
			/* Do not free the gateway pool/mutexes or report success while
			 * module code can still run on the reader thread.  Leave all
			 * state intact so the caller can fail teardown without unloading
			 * the module (which would make the running thread UAF). */
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR,
					"smpp: gateway[%s] reader thread still active; teardown failed\n", gateway->name);
			return SWITCH_STATUS_TIMEOUT;
		}
	}

	mod_smpp_gateway_set_io_uring_enabled(gateway, 0);

#if defined(MOD_SMPP_HAVE_IO_URING)
	if (gateway->recv_ring) {
		if (gateway->recv_ring->leaked) {
			__atomic_store_n(&gateway->io_quarantined, 1, __ATOMIC_RELEASE);
		}
		mod_smpp_uring_destroy(gateway->recv_ring);
		gateway->recv_ring = NULL;
	}
	if (gateway->send_mutex) {
		switch_mutex_lock(gateway->send_mutex);
	}
	if (gateway->send_ring) {
		if (gateway->send_ring->leaked) {
			__atomic_store_n(&gateway->io_quarantined, 1, __ATOMIC_RELEASE);
		}
		mod_smpp_uring_destroy(gateway->send_ring);
		gateway->send_ring = NULL;
	}
	if (gateway->send_mutex) {
		switch_mutex_unlock(gateway->send_mutex);
	}
#endif

	quarantined = mod_smpp_gateway_io_quarantined(gateway);

	if (gateway->io_mutex) {
		switch_mutex_destroy(gateway->io_mutex);
		gateway->io_mutex = NULL;
	}
	if (gateway->send_mutex) {
		switch_mutex_destroy(gateway->send_mutex);
		gateway->send_mutex = NULL;
	}
	if (gateway->conn_mutex) {
		switch_mutex_destroy(gateway->conn_mutex);
		gateway->conn_mutex = NULL;
	}
	if (gateway->io_cond) {
		switch_thread_cond_destroy(gateway->io_cond);
		gateway->io_cond = NULL;
	}

	pool = gateway->pool;
	*gw = NULL;
	if (quarantined) {
		/* The quarantined socket is allocated from the gateway pool and its
		 * APR cleanup closes the fd when the pool is destroyed.  Leak the
		 * pool so the kernel-owned request's descriptor stays open. */
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
				"smpp: gateway[%s] teardown leaked quarantine state/socket instead of closing it\n", gateway->name);
		return SWITCH_STATUS_SUCCESS;
	}
	switch_core_destroy_memory_pool(&pool);
	return SWITCH_STATUS_SUCCESS;
}

switch_status_t mod_smpp_gateway_get_next_sequence(mod_smpp_gateway_t *gateway, uint32_t *seq)
{

	switch_mutex_lock(gateway->conn_mutex);
	gateway->sequence++;
	*seq = gateway->sequence;
	switch_mutex_unlock(gateway->conn_mutex);

	return SWITCH_STATUS_SUCCESS;
}

switch_status_t mod_smpp_gateway_send_message(mod_smpp_gateway_t *gateway, switch_event_t *message) {
	mod_smpp_message_t *msg = NULL;
	uint8_t local_buffer[1024];
	int local_buffer_len = sizeof(local_buffer);
	switch_status_t status = SWITCH_STATUS_SUCCESS;
	switch_size_t write_len = 0;

	if ( mod_smpp_message_create(gateway, message, &msg) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Unable to send message due to message_create failure\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    memset(local_buffer, 0, sizeof(local_buffer));

    if( smpp34_pack2( local_buffer, sizeof(local_buffer),	&local_buffer_len, (void*)&(msg->req)) != 0 ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Unable to encode message:%d:\n%s\n", smpp34_errno, smpp34_strerror);
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	write_len = local_buffer_len;

	if ( mod_smpp_gateway_get_next_sequence(gateway, &(msg->req.sequence_number)) ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to fetch next gateway sequence number\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

	if ( mod_smpp_globals.debug || gateway->debug ) {
		mod_smpp_dump_pdu((void *) &(msg->req));
	}

	if ( mod_smpp_gateway_send_buffer(gateway, (char *) local_buffer, &write_len) != SWITCH_STATUS_SUCCESS ) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "Failed to send on the socket\n");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

    if ( write_len != local_buffer_len ){
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "smpp: Did not send all of message to gateway");
		switch_goto_status(SWITCH_STATUS_GENERR, done);
	}

 done:
	mod_smpp_message_destroy(&msg);
	return status;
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
