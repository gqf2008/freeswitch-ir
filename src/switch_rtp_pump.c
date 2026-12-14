/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2025, Anthony Minessale II <anthm@freeswitch.org>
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
 *
 * switch_rtp_pump.c -- RTP socket I/O pump
 *
 * A small set of threads own APR pollsets (kqueue/epoll underneath) and
 * recvfrom() the RTP/RTCP sockets attached to them. Every attached entry is a
 * single-producer / single-consumer ring: exactly one pump lane produces, the
 * owning session thread consumes with switch_rtp_pump_pop(). The pump never
 * parses packets; it only moves datagrams (and, for TX offload, sendto()s
 * packets already built by the session thread).
 */

#include <switch.h>
#include "private/switch_rtp_pump.h"

#include <fspr_poll.h>
#include <fspr_portable.h>

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

#ifndef WIN32
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#include <unistd.h>
#endif

#define SWITCH_RTP_PUMP_DEFAULT_SLOTS		16
#define SWITCH_RTP_PUMP_MAX_SLOTS			256
#define SWITCH_RTP_PUMP_MAX_THREADS			256
#define SWITCH_RTP_PUMP_MAX_DATAGRAM		2048
#define SWITCH_RTP_PUMP_POLLSET_SIZE		1024	/* max descriptors returned per poll; also below FD_SETSIZE */
#define SWITCH_RTP_PUMP_POLL_TIMEOUT		100000	/* microseconds; idle wakeup period */
#define SWITCH_RTP_PUMP_BARRIER_WAIT		200000	/* microseconds per barrier wait */
#define SWITCH_RTP_PUMP_BARRIER_TRIES		50		/* ~10 seconds before giving up */
#define SWITCH_RTP_PUMP_DRAIN_SIZE			256

#ifdef WIN32

switch_status_t switch_rtp_pump_global_init(switch_memory_pool_t *pool, int threads, int slots)
{
	(void) pool;
	(void) threads;
	(void) slots;

	return SWITCH_STATUS_NOTIMPL;
}

void switch_rtp_pump_global_shutdown(void)
{
}

switch_status_t switch_rtp_pump_attach(switch_rtp_pump_entry_t **entry, int rtp_fd, int rtcp_fd,
									   int rtp_out_fd, int rtcp_out_fd)
{
	(void) rtp_fd;
	(void) rtcp_fd;
	(void) rtp_out_fd;
	(void) rtcp_out_fd;

	if (entry) {
		*entry = NULL;
	}

	return SWITCH_STATUS_NOTIMPL;
}

void switch_rtp_pump_detach(switch_rtp_pump_entry_t **entry)
{
	if (entry) {
		*entry = NULL;
	}
}

switch_status_t switch_rtp_pump_pop(switch_rtp_pump_entry_t *entry, void *buf, size_t *len,
													struct sockaddr_storage *src, int *is_rtcp,
													switch_interval_time_t timeout_us)
{
	(void) entry;
	(void) buf;
	(void) len;
	(void) src;
	(void) is_rtcp;
	(void) timeout_us;

	return SWITCH_STATUS_NOTIMPL;
}

void switch_rtp_pump_get_stats(switch_rtp_pump_entry_t *entry, switch_rtp_pump_entry_stats_t *out)
{
	(void) entry;

	if (out) {
		memset(out, 0, sizeof(*out));
	}
}

int switch_rtp_pump_enabled(void)
{
	return 0;
}

switch_status_t switch_rtp_pump_peek(switch_rtp_pump_entry_t *entry, int *is_rtcp)
{
	(void) entry;
	(void) is_rtcp;
	return SWITCH_STATUS_TIMEOUT;
}

int switch_rtp_pump_hold(switch_rtp_pump_entry_t *entry)
{
	(void) entry;
	return 0;
}

void switch_rtp_pump_release(switch_rtp_pump_entry_t *entry)
{
	(void) entry;
}

void switch_rtp_pump_wake(switch_rtp_pump_entry_t *entry)
{
	(void) entry;
}

switch_status_t switch_rtp_pump_tx_push(switch_rtp_pump_entry_t *entry, const void *data, size_t len,
													const struct sockaddr_storage *dst, int is_rtcp)
{
	(void) entry;
	(void) data;
	(void) len;
	(void) dst;
	(void) is_rtcp;
	return SWITCH_STATUS_NOTIMPL;
}

void switch_rtp_pump_get_tx_stats(switch_rtp_pump_entry_t *entry, uint64_t *packets, uint64_t *drops)
{
	(void) entry;
	if (packets) *packets = 0;
	if (drops) *drops = 0;
}

#else /* !WIN32 */

typedef struct switch_rtp_pump_slot_s {
	size_t len;
	int is_rtcp;
	int family;
	struct sockaddr_storage src;
	unsigned char data[SWITCH_RTP_PUMP_MAX_DATAGRAM];
} switch_rtp_pump_slot_t;

typedef struct switch_rtp_pump_tx_slot_s {
	size_t len;
	int is_rtcp;
	struct sockaddr_storage dst;
	unsigned char data[SWITCH_RTP_PUMP_MAX_DATAGRAM];
} switch_rtp_pump_tx_slot_t;

struct switch_rtp_pump_entry_s {
	switch_memory_pool_t *pool;
	switch_mutex_t *lock;
	switch_thread_cond_t *cond;
	int lane;
	int dead;
	int waiting;
	int wake;
	int refs;
	int rtp_fd;
	int rtcp_fd;
	int rtp_out_fd;
	int rtcp_out_fd;
	switch_file_t *rtp_file;	/* fd wrappers for the pollset; the fds stay owned by the caller */
	switch_file_t *rtcp_file;
	switch_pollfd_t *rtp_pollfd;
	switch_pollfd_t *rtcp_pollfd;
	uint32_t head;		/* producer index, owned by the pump lane */
	uint32_t tail;		/* consumer index, owned by the session thread */
	uint32_t nslots;
	switch_rtp_pump_slot_t *slots;

	/* TX offload: producers enqueue, the lane drains and sendto()s. */
	switch_rtp_pump_tx_slot_t *tx_slots;
	uint32_t tx_nslots;
	uint32_t tx_head;	/* producer index */
	uint32_t tx_tail;	/* lane index */
	struct switch_rtp_pump_entry_s *tx_next;		/* lane work list, under lane->tx_lock */
	struct switch_rtp_pump_entry_s *tx_local_next;	/* drain-local list, lane thread only */
	struct switch_rtp_pump_entry_s *reg_next;		/* global registry, under lifecycle_lock */
	int tx_listed;
	uint64_t tx_packets;
	uint64_t tx_drops;
	uint64_t packets;
	uint64_t packets_rtcp;
	uint64_t drops;
	uint64_t wakeups;
	uint32_t max_depth;
};

typedef struct switch_rtp_pump_lane_s {
	int index;
	int alive;
	switch_pollset_t *pollset;
	switch_thread_t *thread;
	switch_file_t *pipe_in;
	switch_file_t *pipe_out;
	switch_pollfd_t *pipe_pollfd;
	uint64_t epoch;
	switch_thread_cond_t *cond;
	switch_mutex_t *tx_lock;		/* protects tx_head */
	struct switch_rtp_pump_entry_s *tx_head;
} switch_rtp_pump_lane_t;

static struct {
	int running;
	int threads;
	int slots;
	switch_memory_pool_t *pool;
	switch_mutex_t *lock;			/* protects running/epoch/alive and the barrier cond */
	switch_mutex_t *lifecycle_lock;	/* serializes init/shutdown/attach/detach */
	switch_rtp_pump_lane_t *lanes;
	int lane_count;
	struct switch_rtp_pump_entry_s *entries;	/* registry, under lifecycle_lock */
} PUMP_GLOBALS;

/* running is read by session threads (attach/tx_push/enabled) while
 * stop_lanes_locked() clears it under PUMP_GLOBALS.lock; take the same lock so
 * those reads are synchronized with shutdown.  lock is NULL only before the
 * first init (and is never cleared by shutdown). */
static int switch_rtp_pump_is_running(void)
{
	int running = 0;

	if (PUMP_GLOBALS.lock) {
		switch_mutex_lock(PUMP_GLOBALS.lock);
		running = PUMP_GLOBALS.running;
		switch_mutex_unlock(PUMP_GLOBALS.lock);
	}

	return running;
}

static void switch_rtp_pump_set_running(int running)
{
	if (PUMP_GLOBALS.lock) {
		switch_mutex_lock(PUMP_GLOBALS.lock);
		PUMP_GLOBALS.running = running;
		switch_mutex_unlock(PUMP_GLOBALS.lock);
	} else {
		PUMP_GLOBALS.running = running;
	}
}

static void switch_rtp_pump_lane_wake(switch_rtp_pump_lane_t *lane)
{
	char c = 1;
	switch_size_t bytes = 1;

	if (lane && lane->pipe_out) {
		switch_file_write(lane->pipe_out, &c, &bytes);
	}
}

static void switch_rtp_pump_lane_drain(switch_rtp_pump_lane_t *lane)
{
	char buf[SWITCH_RTP_PUMP_DRAIN_SIZE];
	switch_size_t bytes;

	if (!lane || !lane->pipe_in) {
		return;
	}

	for (;;) {
		bytes = sizeof(buf);
		if (switch_file_read(lane->pipe_in, buf, &bytes) != SWITCH_STATUS_SUCCESS || bytes == 0) {
			break;
		}
	}
}

static int switch_rtp_pump_lane_barrier(switch_rtp_pump_lane_t *lane)
{
	uint64_t target;
	int tries = 0;
	int gave_up = 0;

	if (!lane) {
		return 1;
	}

	switch_mutex_lock(PUMP_GLOBALS.lock);
	target = lane->epoch + 1;
	switch_mutex_unlock(PUMP_GLOBALS.lock);

	/* Wake the lane out of pollset_poll so it can finish the iteration that
	 * may still hold a copy of one of our descriptors. */
	switch_rtp_pump_lane_wake(lane);

	switch_mutex_lock(PUMP_GLOBALS.lock);
	while (lane->alive && lane->epoch < target && tries < SWITCH_RTP_PUMP_BARRIER_TRIES) {
		if (switch_thread_cond_timedwait(lane->cond, PUMP_GLOBALS.lock,
										 SWITCH_RTP_PUMP_BARRIER_WAIT) != SWITCH_STATUS_SUCCESS) {
			tries++;
		}
	}
	gave_up = lane->alive && lane->epoch < target;
	switch_mutex_unlock(PUMP_GLOBALS.lock);

	if (gave_up) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_CRIT,
						  "RTP pump: lane %d did not acknowledge detach; leaking the entry instead of freeing it\n", lane->index);
		return 0;
	}

	return 1;
}

/* Receive directly into the producer-owned slot: no stack bounce buffer and
 * no second copy.  MSG_DONTWAIT keeps the caller's socket blocking for send. */
static void switch_rtp_pump_handle_entry(switch_rtp_pump_entry_t *entry, const switch_pollfd_t *pfd)
{
	int fd;
	int is_rtcp = 0;
	int pushed = 0;

	if (entry->rtcp_file && pfd->desc.f == entry->rtcp_file) {
		fd = entry->rtcp_fd;
		is_rtcp = 1;
	} else {
		fd = entry->rtp_fd;
	}

	if (fd < 0) {
		return;
	}

	/* Holding the entry lock across recvmsg() is what lets detach() know that
	 * no receive is in flight for this entry. */
	switch_mutex_lock(entry->lock);
	if (entry->dead) {
		switch_mutex_unlock(entry->lock);
		return;
	}

	for (;;) {
		switch_rtp_pump_slot_t *slot;
		struct sockaddr_storage src;
		struct iovec iov;
		struct msghdr msg;
		ssize_t bytes;
		uint32_t depth = entry->head - entry->tail;

		if (depth >= entry->nslots) {
			/* Ring full: leave the rest in the kernel until the consumer drains. */
			break;
		}

		slot = &entry->slots[entry->head % entry->nslots];
		memset(&src, 0, sizeof(src));
		memset(&msg, 0, sizeof(msg));
		iov.iov_base = slot->data;
		iov.iov_len = sizeof(slot->data);
		msg.msg_name = &src;
		msg.msg_namelen = sizeof(src);
		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;

		bytes = recvmsg(fd, &msg, MSG_DONTWAIT);

		if (bytes < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;	/* EAGAIN/EWOULDBLOCK or transient error: back to poll */
		}

		if (msg.msg_flags & MSG_TRUNC) {
			/* Oversized datagram: never deliver a truncated packet. */
			entry->drops++;
			continue;
		}

		slot->len = (size_t) bytes;
		slot->is_rtcp = is_rtcp;
		slot->family = src.ss_family;
		memcpy(&slot->src, &src, sizeof(src));
		entry->head++;

		depth = entry->head - entry->tail;
		if (depth > entry->max_depth) {
			entry->max_depth = depth;
		}

		if (is_rtcp) {
			entry->packets_rtcp++;
		} else {
			entry->packets++;
		}

		pushed = 1;
	}

	if (pushed && entry->waiting) {
		entry->wakeups++;
		switch_thread_cond_signal(entry->cond);
	}

	switch_mutex_unlock(entry->lock);
}

/* Drain every entry the lane has been asked to transmit.  Producers append to
 * the lane list and wake the lane via its self-pipe. */
/* Drain every entry the lane has been asked to transmit.  The work list is
 * spliced under lane->tx_lock; each element is referenced before that lock is
 * released so detach() cannot free it underneath this walk. */
static void switch_rtp_pump_lane_drain_tx(switch_rtp_pump_lane_t *lane)
{
	struct switch_rtp_pump_entry_s *list, *run = NULL, *e, *next;

	if (!lane || !lane->tx_lock) {
		return;
	}

	switch_mutex_lock(lane->tx_lock);
	list = lane->tx_head;
	lane->tx_head = NULL;

	while (list) {
		e = list;
		list = e->tx_next;		/* lane work list link */
		e->tx_next = NULL;
		e->tx_listed = 0;

		if (switch_rtp_pump_hold((switch_rtp_pump_entry_t *) e)) {
			e->tx_local_next = run;
			run = e;
		}
	}
	switch_mutex_unlock(lane->tx_lock);

	for (e = run; e; e = next) {
		next = e->tx_local_next;
		e->tx_local_next = NULL;

		for (;;) {
			switch_rtp_pump_tx_slot_t *slot;
			struct sockaddr_storage dst;
			socklen_t slen;
			ssize_t sent;
			int fd;

			switch_mutex_lock(e->lock);
			if (e->tx_head == e->tx_tail || e->dead || !e->tx_slots) {
				switch_mutex_unlock(e->lock);
				break;
			}

			slot = &e->tx_slots[e->tx_tail % e->tx_nslots];
			fd = slot->is_rtcp ? (e->rtcp_out_fd >= 0 ? e->rtcp_out_fd : e->rtp_out_fd) : e->rtp_out_fd;
			if (fd < 0) {
				fd = slot->is_rtcp ? e->rtcp_fd : e->rtp_fd;
			}

			memcpy(&dst, &slot->dst, sizeof(dst));
			slen = (dst.ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);

			if (fd >= 0) {
				sent = sendto(fd, (const char *) slot->data, slot->len, 0, (const struct sockaddr *) &dst, slen);
				if (sent >= 0) {
					e->tx_packets++;
				} else {
					e->tx_drops++;
				}
			}

			e->tx_tail++;
			switch_mutex_unlock(e->lock);
		}

		/* A producer may have appended after the ring looked empty. */
		switch_mutex_lock(lane->tx_lock);
		switch_mutex_lock(e->lock);
		if (!e->dead && e->tx_head != e->tx_tail && !e->tx_listed) {
			e->tx_next = lane->tx_head;
			lane->tx_head = e;
			e->tx_listed = 1;
		}
		switch_mutex_unlock(e->lock);
		switch_mutex_unlock(lane->tx_lock);

		switch_rtp_pump_release((switch_rtp_pump_entry_t *) e);
	}
}

static void *SWITCH_THREAD_FUNC switch_rtp_pump_lane_main(switch_thread_t *thread, void *obj)
{
	switch_rtp_pump_lane_t *lane = (switch_rtp_pump_lane_t *) obj;
	const switch_pollfd_t *result = NULL;
	int32_t num = 0;
	int32_t i;

	(void) thread;

	for (;;) {
		switch_status_t status;

		if (!switch_rtp_pump_is_running()) {
			break;
		}

		num = 0;
		result = NULL;
		status = switch_pollset_poll(lane->pollset, SWITCH_RTP_PUMP_POLL_TIMEOUT, &num, &result);

		if (status != SWITCH_STATUS_SUCCESS && status != SWITCH_STATUS_TIMEOUT) {
			/* Do not spin if the pollset is broken; retry shortly. */
			switch_micro_sleep(1000);
		}

		for (i = 0; result && i < num; i++) {
			const switch_pollfd_t *pfd = &result[i];

			if (!pfd->client_data) {
				/* lane self-pipe */
				switch_rtp_pump_lane_drain(lane);
				continue;
			}

			if (!(pfd->rtnevents & SWITCH_POLLIN)) {
				continue;
			}

			switch_rtp_pump_handle_entry((switch_rtp_pump_entry_t *) pfd->client_data, pfd);
		}

		/* Transmit anything producers queued since the last iteration. */
		switch_rtp_pump_lane_drain_tx(lane);

		/* End of one poll iteration: publish it for detach()/barrier(). */
		switch_mutex_lock(PUMP_GLOBALS.lock);
		lane->epoch++;
		switch_thread_cond_broadcast(lane->cond);
		switch_mutex_unlock(PUMP_GLOBALS.lock);
	}

	switch_mutex_lock(PUMP_GLOBALS.lock);
	lane->alive = 0;
	lane->epoch++;
	switch_thread_cond_broadcast(lane->cond);
	switch_mutex_unlock(PUMP_GLOBALS.lock);

	return NULL;
}

/* Caller holds lifecycle_lock. Stops and joins every lane, keeps the pool. */
static void switch_rtp_pump_stop_lanes_locked(void)
{
	int i;

	switch_mutex_lock(PUMP_GLOBALS.lock);
	PUMP_GLOBALS.running = 0;
	if (PUMP_GLOBALS.lanes) {
		for (i = 0; i < PUMP_GLOBALS.lane_count; i++) {
			switch_rtp_pump_lane_wake(&PUMP_GLOBALS.lanes[i]);
		}
	}
	switch_mutex_unlock(PUMP_GLOBALS.lock);

	if (PUMP_GLOBALS.lanes) {
		for (i = 0; i < PUMP_GLOBALS.lane_count; i++) {
			if (PUMP_GLOBALS.lanes[i].thread) {
				switch_status_t status;
				switch_thread_join(&status, PUMP_GLOBALS.lanes[i].thread);
				PUMP_GLOBALS.lanes[i].thread = NULL;
			}
		}
	}
}

/* Frees the pump pool and forgets the pump-owned locks. No threads may run. */
static void switch_rtp_pump_free_pool(void)
{
	switch_memory_pool_t *pool = PUMP_GLOBALS.pool;

	switch_rtp_pump_set_running(0);

	PUMP_GLOBALS.pool = NULL;
	PUMP_GLOBALS.lock = NULL;
	PUMP_GLOBALS.lifecycle_lock = NULL;
	PUMP_GLOBALS.lanes = NULL;
	PUMP_GLOBALS.lane_count = 0;
	PUMP_GLOBALS.threads = 0;
	PUMP_GLOBALS.slots = 0;

	if (pool) {
		switch_core_destroy_memory_pool(&pool);
	}
}

/* Build a poll descriptor for a raw fd wrapped as a switch_file_t. The pump
 * never reads or closes these descriptors with file I/O; pollset_* only uses
 * desc.f->filedes. */
static switch_pollfd_t *switch_rtp_pump_make_pollfd(switch_memory_pool_t *pool, switch_file_t *file, void *client_data)
{
	switch_pollfd_t *pfd = switch_core_alloc(pool, sizeof(*pfd));

	if (!pfd) {
		return NULL;
	}

	pfd->p = pool;
	pfd->desc_type = SWITCH_POLL_FILE;
	pfd->reqevents = SWITCH_POLLIN;
	pfd->desc.f = file;
	pfd->client_data = client_data;

	return pfd;
}

/* Remove an entry from the lane and make it inert.  Sets dead before touching
 * the TX work list, waits for consumer references, and returns the barrier
 * result: the caller must NOT free the entry when this returns 0. */
static int switch_rtp_pump_remove_entry_locked(switch_rtp_pump_lane_t *lane, switch_rtp_pump_entry_t *entry)
{
	if (!lane || !entry) {
		return 1;
	}

	if (lane->pollset) {
		if (entry->rtp_pollfd) {
			switch_pollset_remove(lane->pollset, entry->rtp_pollfd);
		}
		if (entry->rtcp_pollfd) {
			switch_pollset_remove(lane->pollset, entry->rtcp_pollfd);
		}
	}

	if (entry->lock) {
		if (lane->tx_lock) {
			switch_mutex_lock(lane->tx_lock);
		}

		switch_mutex_lock(entry->lock);
		entry->dead = 1;

		/* Unlink from the lane TX work list while both locks are held. */
		if (lane->tx_lock) {
			struct switch_rtp_pump_entry_s **pp;

			for (pp = &lane->tx_head; *pp; pp = &(*pp)->tx_next) {
				if (*pp == entry) {
					*pp = entry->tx_next;
					break;
				}
			}
			entry->tx_next = NULL;
			entry->tx_listed = 0;
		}

		if (entry->cond) {
			switch_thread_cond_broadcast(entry->cond);
		}
		switch_mutex_unlock(entry->lock);

		if (lane->tx_lock) {
			switch_mutex_unlock(lane->tx_lock);
		}

		if (entry->cond) {
			switch_mutex_lock(entry->lock);
			while (entry->refs > 0) {
				switch_thread_cond_wait(entry->cond, entry->lock);
			}
			switch_mutex_unlock(entry->lock);
		}
	}

	return switch_rtp_pump_lane_barrier(lane);
}

/* Caller holds lifecycle_lock. */
static void switch_rtp_pump_unlink_registry_locked(switch_rtp_pump_entry_t *entry)
{
	switch_rtp_pump_entry_t **pp;

	for (pp = &PUMP_GLOBALS.entries; *pp; pp = &(*pp)->reg_next) {
		if (*pp == entry) {
			*pp = entry->reg_next;
			break;
		}
	}
	entry->reg_next = NULL;
}

switch_status_t switch_rtp_pump_global_init(switch_memory_pool_t *pool, int threads, int slots)
{
	int i;
	switch_threadattr_t *thd_attr = NULL;

	(void) pool;

	if (threads <= 0) {
		return SWITCH_STATUS_SUCCESS;	/* disabled */
	}

	if (switch_rtp_pump_is_running()) {
		return SWITCH_STATUS_SUCCESS;
	}

	if (PUMP_GLOBALS.pool) {
		/* A previous shutdown kept the pool for process-lifetime safety.
		 * An explicit re-init (tests / embedded restart) reclaims it first. */
		switch_rtp_pump_free_pool();
	}

	if (slots <= 0) {
		slots = SWITCH_RTP_PUMP_DEFAULT_SLOTS;
	} else if (slots > SWITCH_RTP_PUMP_MAX_SLOTS) {
		slots = SWITCH_RTP_PUMP_MAX_SLOTS;
	}

	if (threads > SWITCH_RTP_PUMP_MAX_THREADS) {
		threads = SWITCH_RTP_PUMP_MAX_THREADS;
	}

	if (switch_core_new_memory_pool(&PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create memory pool\n");
		return SWITCH_STATUS_MEMERR;
	}

	PUMP_GLOBALS.threads = threads;
	PUMP_GLOBALS.slots = slots;
	PUMP_GLOBALS.entries = NULL;

	if (switch_mutex_init(&PUMP_GLOBALS.lock, SWITCH_MUTEX_DEFAULT, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS ||
		switch_mutex_init(&PUMP_GLOBALS.lifecycle_lock, SWITCH_MUTEX_DEFAULT, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create mutex\n");
		switch_rtp_pump_free_pool();
		return SWITCH_STATUS_MEMERR;
	}

	switch_mutex_lock(PUMP_GLOBALS.lifecycle_lock);

	if (switch_threadattr_create(&thd_attr, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create thread attributes\n");
		goto fail;
	}
	switch_threadattr_stacksize_set(thd_attr, SWITCH_THREAD_STACKSIZE);

	PUMP_GLOBALS.lanes = switch_core_alloc(PUMP_GLOBALS.pool, sizeof(*PUMP_GLOBALS.lanes) * threads);
	if (!PUMP_GLOBALS.lanes) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot allocate lanes\n");
		goto fail;
	}
	memset(PUMP_GLOBALS.lanes, 0, sizeof(*PUMP_GLOBALS.lanes) * threads);
	PUMP_GLOBALS.lane_count = threads;

	for (i = 0; i < threads; i++) {
		switch_rtp_pump_lane_t *lane = &PUMP_GLOBALS.lanes[i];

		lane->index = i;

		if (switch_thread_cond_create(&lane->cond, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create lane cond\n");
			goto fail;
		}

		if (switch_mutex_init(&lane->tx_lock, SWITCH_MUTEX_DEFAULT, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create lane tx lock\n");
			goto fail;
		}

		if (switch_pollset_create(&lane->pollset, SWITCH_RTP_PUMP_POLLSET_SIZE, PUMP_GLOBALS.pool,
								  APR_POLLSET_THREADSAFE) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create pollset\n");
			goto fail;
		}

		if (switch_file_pipe_create(&lane->pipe_in, &lane->pipe_out, PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create self-pipe\n");
			goto fail;
		}
		switch_file_pipe_timeout_set(lane->pipe_in, 0);
		switch_file_pipe_timeout_set(lane->pipe_out, 0);

		lane->pipe_pollfd = switch_core_alloc(PUMP_GLOBALS.pool, sizeof(*lane->pipe_pollfd));
		if (!lane->pipe_pollfd) {
			goto fail;
		}
		lane->pipe_pollfd->p = PUMP_GLOBALS.pool;
		lane->pipe_pollfd->desc_type = SWITCH_POLL_FILE;
		lane->pipe_pollfd->reqevents = SWITCH_POLLIN;
		lane->pipe_pollfd->desc.f = lane->pipe_in;
		lane->pipe_pollfd->client_data = NULL;

		if (switch_pollset_add(lane->pollset, lane->pipe_pollfd) != SWITCH_STATUS_SUCCESS) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot register self-pipe\n");
			goto fail;
		}

		lane->alive = 1;
	}

	switch_rtp_pump_set_running(1);

	for (i = 0; i < threads; i++) {
		if (switch_thread_create(&PUMP_GLOBALS.lanes[i].thread, thd_attr,
								 switch_rtp_pump_lane_main, &PUMP_GLOBALS.lanes[i],
								 PUMP_GLOBALS.pool) != SWITCH_STATUS_SUCCESS) {
			PUMP_GLOBALS.lanes[i].thread = NULL;
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot start lane thread\n");
			goto fail;
		}
	}

	switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);

	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "RTP pump started: %d lane(s), %d slot(s)\n",
					  PUMP_GLOBALS.threads, PUMP_GLOBALS.slots);

	return SWITCH_STATUS_SUCCESS;

 fail:
	switch_rtp_pump_stop_lanes_locked();
	switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);
	switch_rtp_pump_free_pool();

	return SWITCH_STATUS_GENERR;
}

void switch_rtp_pump_global_shutdown(void)
{
	switch_rtp_pump_entry_t *e;

	if (!PUMP_GLOBALS.lifecycle_lock) {
		return;
	}

	switch_mutex_lock(PUMP_GLOBALS.lifecycle_lock);

	if (!PUMP_GLOBALS.pool) {
		switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);
		return;
	}

	/* Wake every consumer that may be parked in pop() and mark its entry dead. */
	for (e = PUMP_GLOBALS.entries; e; e = e->reg_next) {
		if (e->lock) {
			switch_mutex_lock(e->lock);
			e->dead = 1;
			if (e->cond) {
				switch_thread_cond_broadcast(e->cond);
			}
			switch_mutex_unlock(e->lock);
		}
	}

	switch_rtp_pump_stop_lanes_locked();
	switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);

	/* Deliberately do NOT destroy the pump pool, lanes, pollsets or the
	 * lifecycle lock.  Late attach/detach/tx_push calls after this point
	 * become harmless no-ops instead of use-after-free; the pool is
	 * process-lifetime storage. */
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "RTP pump stopped (lane storage kept for process lifetime)\n");
}

switch_status_t switch_rtp_pump_attach(switch_rtp_pump_entry_t **entry, int rtp_fd, int rtcp_fd,
									   int rtp_out_fd, int rtcp_out_fd)
{
	switch_rtp_pump_entry_t *e = NULL;
	switch_rtp_pump_lane_t *lane = NULL;
	switch_memory_pool_t *pool = NULL;
	fspr_os_file_t os_fd;
	switch_status_t status = SWITCH_STATUS_FALSE;
	uint32_t lane_index;

	if (!entry) {
		return SWITCH_STATUS_FALSE;
	}
	*entry = NULL;

	if (rtp_fd < 0 || !switch_rtp_pump_is_running() || !PUMP_GLOBALS.lifecycle_lock || !PUMP_GLOBALS.lanes) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(PUMP_GLOBALS.lifecycle_lock);

	if (!switch_rtp_pump_is_running() || !PUMP_GLOBALS.lanes) {
		status = SWITCH_STATUS_FALSE;
		goto done;
	}

	lane_index = ((uint32_t) rtp_fd) % (uint32_t) PUMP_GLOBALS.threads;
	lane = &PUMP_GLOBALS.lanes[lane_index];

	if (switch_core_new_memory_pool(&pool) != SWITCH_STATUS_SUCCESS) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_ERROR, "RTP pump: cannot create entry pool\n");
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	e = switch_core_alloc(pool, sizeof(*e));
	if (!e) {
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	e->pool = pool;
	e->lane = (int) lane_index;
	e->rtp_fd = rtp_fd;
	e->rtcp_fd = rtcp_fd;
	e->rtp_out_fd = rtp_out_fd >= 0 ? rtp_out_fd : rtp_fd;
	e->rtcp_out_fd = rtcp_out_fd >= 0 ? rtcp_out_fd : rtcp_fd;
	e->nslots = (uint32_t) PUMP_GLOBALS.slots;
	e->tx_nslots = e->nslots;
	e->slots = switch_core_alloc(pool, sizeof(*e->slots) * e->nslots);
	if (!e->slots) {
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	if (switch_mutex_init(&e->lock, SWITCH_MUTEX_DEFAULT, pool) != SWITCH_STATUS_SUCCESS ||
		switch_thread_cond_create(&e->cond, pool) != SWITCH_STATUS_SUCCESS) {
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	os_fd = (fspr_os_file_t) rtp_fd;
	if (fspr_os_pipe_put((fspr_file_t **) &e->rtp_file, &os_fd, pool) != SWITCH_STATUS_SUCCESS ||
		!(e->rtp_pollfd = switch_rtp_pump_make_pollfd(pool, e->rtp_file, e))) {
		status = SWITCH_STATUS_MEMERR;
		goto done;
	}

	if (switch_pollset_add(lane->pollset, e->rtp_pollfd) != SWITCH_STATUS_SUCCESS) {
		status = SWITCH_STATUS_GENERR;
		goto done;
	}

	if (rtcp_fd >= 0) {
		os_fd = (fspr_os_file_t) rtcp_fd;
		if (fspr_os_pipe_put((fspr_file_t **) &e->rtcp_file, &os_fd, pool) != SWITCH_STATUS_SUCCESS ||
			!(e->rtcp_pollfd = switch_rtp_pump_make_pollfd(pool, e->rtcp_file, e))) {
			status = SWITCH_STATUS_MEMERR;
			goto done;
		}

		if (switch_pollset_add(lane->pollset, e->rtcp_pollfd) != SWITCH_STATUS_SUCCESS) {
			status = SWITCH_STATUS_GENERR;
			goto done;
		}
	}

	e->reg_next = PUMP_GLOBALS.entries;
	PUMP_GLOBALS.entries = e;

	*entry = e;
	e = NULL;
	status = SWITCH_STATUS_SUCCESS;

 done:
	if (e) {
		/* If the lane barrier times out, do not free an entry the lane may
		 * still reference. */
		if (!switch_rtp_pump_remove_entry_locked(lane, e)) {
			pool = NULL;
		}
	}
	switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);

	if (pool && status != SWITCH_STATUS_SUCCESS) {
		switch_core_destroy_memory_pool(&pool);
	}

	return status;
}

void switch_rtp_pump_detach(switch_rtp_pump_entry_t **entry)
{
	switch_rtp_pump_entry_t *e;
	switch_memory_pool_t *pool;

	if (!entry || !(e = *entry)) {
		return;
	}
	*entry = NULL;

	if (PUMP_GLOBALS.lifecycle_lock) {
		switch_mutex_lock(PUMP_GLOBALS.lifecycle_lock);
		switch_rtp_pump_unlink_registry_locked(e);
		switch_mutex_unlock(PUMP_GLOBALS.lifecycle_lock);
	}

	if (PUMP_GLOBALS.lanes && e->lane >= 0 && e->lane < PUMP_GLOBALS.lane_count) {
		switch_rtp_pump_lane_t *lane = &PUMP_GLOBALS.lanes[e->lane];

		/* The barrier can time out; in that case the lane might still hold a
		 * pointer to this entry, so leak it instead of freeing it. */
		if (!switch_rtp_pump_remove_entry_locked(lane, e)) {
			return;
		}
	}

	pool = e->pool;
	e->pool = NULL;
	if (pool) {
		switch_core_destroy_memory_pool(&pool);
	}
}

switch_status_t switch_rtp_pump_pop(switch_rtp_pump_entry_t *entry, void *buf, size_t *len,
													struct sockaddr_storage *src, int *is_rtcp,
													switch_interval_time_t timeout_us)
{
	switch_rtp_pump_slot_t *slot;
	switch_status_t status;
	switch_time_t deadline = 0;
	switch_interval_time_t wait;

	if (!entry || !buf || !len) {
		return SWITCH_STATUS_FALSE;
	}

	if (timeout_us > 0) {
		deadline = switch_time_now() + timeout_us;
	}

	switch_mutex_lock(entry->lock);

	for (;;) {
		if (entry->head != entry->tail) {
			size_t bytes;

			entry->wake = 0;	/* data wins over a pending break request */
			slot = &entry->slots[entry->tail % entry->nslots];
			bytes = slot->len;
			if (bytes > *len) {
				bytes = *len;	/* never overrun the caller buffer */
			}

			if (bytes) {
				memcpy(buf, slot->data, bytes);
			}
			if (src) {
				memcpy(src, &slot->src, sizeof(*src));
			}
			if (is_rtcp) {
				*is_rtcp = slot->is_rtcp;
			}
			*len = bytes;
			entry->tail++;

			switch_mutex_unlock(entry->lock);
			return SWITCH_STATUS_SUCCESS;
		}

		if (entry->dead) {
			switch_mutex_unlock(entry->lock);
			return SWITCH_STATUS_FALSE;
		}

		if (entry->wake) {
			entry->wake = 0;
			switch_mutex_unlock(entry->lock);
			return SWITCH_STATUS_BREAK;
		}

		if (timeout_us == 0) {
			switch_mutex_unlock(entry->lock);
			return SWITCH_STATUS_TIMEOUT;
		}

		entry->waiting = 1;

		if (timeout_us < 0) {
			status = switch_thread_cond_wait(entry->cond, entry->lock);
		} else {
			wait = deadline - switch_time_now();
			if (wait <= 0) {
				status = SWITCH_STATUS_TIMEOUT;
			} else {
				status = switch_thread_cond_timedwait(entry->cond, entry->lock, wait);
			}
		}

		entry->waiting = 0;

		if (status == SWITCH_STATUS_TIMEOUT) {
			switch_mutex_unlock(entry->lock);
			return SWITCH_STATUS_TIMEOUT;
		}
	}
}

switch_status_t switch_rtp_pump_peek(switch_rtp_pump_entry_t *entry, int *is_rtcp)
{
	if (!entry) {
		return SWITCH_STATUS_FALSE;
	}

	switch_mutex_lock(entry->lock);

	if (entry->head != entry->tail) {
		if (is_rtcp) {
			*is_rtcp = entry->slots[entry->tail % entry->nslots].is_rtcp;
		}
		switch_mutex_unlock(entry->lock);
		return SWITCH_STATUS_SUCCESS;
	}

	switch_mutex_unlock(entry->lock);
	return SWITCH_STATUS_TIMEOUT;
}

int switch_rtp_pump_hold(switch_rtp_pump_entry_t *entry)
{
	int ok = 0;

	if (!entry) {
		return 0;
	}

	switch_mutex_lock(entry->lock);
	if (!entry->dead) {
		entry->refs++;
		ok = 1;
	}
	switch_mutex_unlock(entry->lock);

	return ok;
}

void switch_rtp_pump_release(switch_rtp_pump_entry_t *entry)
{
	if (!entry) {
		return;
	}

	switch_mutex_lock(entry->lock);
	if (entry->refs > 0) {
		entry->refs--;
	}
	if (entry->dead && entry->refs == 0 && entry->cond) {
		switch_thread_cond_broadcast(entry->cond);
	}
	switch_mutex_unlock(entry->lock);
}

void switch_rtp_pump_wake(switch_rtp_pump_entry_t *entry)
{
	if (!entry) {
		return;
	}

	switch_mutex_lock(entry->lock);
	entry->wake = 1;
	if (entry->cond) {
		switch_thread_cond_broadcast(entry->cond);
	}
	switch_mutex_unlock(entry->lock);
}

switch_status_t switch_rtp_pump_tx_push(switch_rtp_pump_entry_t *entry, const void *data, size_t len,
													const struct sockaddr_storage *dst, int is_rtcp)
{
	switch_rtp_pump_lane_t *lane;
	switch_rtp_pump_tx_slot_t *slot;
	int wake = 0;

	if (!entry || !data || !len || len > SWITCH_RTP_PUMP_MAX_DATAGRAM || !dst) {
		return SWITCH_STATUS_FALSE;
	}

	if (!switch_rtp_pump_is_running() || !PUMP_GLOBALS.lanes || entry->lane < 0 || entry->lane >= PUMP_GLOBALS.lane_count) {
		return SWITCH_STATUS_FALSE;
	}

	lane = &PUMP_GLOBALS.lanes[entry->lane];
	if (!lane->tx_lock) {
		return SWITCH_STATUS_FALSE;
	}

	/* lane->tx_lock -> entry->lock is the global order; the lane uses the same. */
	switch_mutex_lock(lane->tx_lock);
	switch_mutex_lock(entry->lock);

	if (entry->dead) {
		switch_mutex_unlock(entry->lock);
		switch_mutex_unlock(lane->tx_lock);
		return SWITCH_STATUS_FALSE;
	}

	if (!entry->tx_slots) {
		/* Allocate the TX ring lazily: most legs never use TX offload. */
		uint32_t nslots = (uint32_t) PUMP_GLOBALS.slots;

		entry->tx_slots = switch_core_alloc(entry->pool, sizeof(*entry->tx_slots) * nslots);
		if (!entry->tx_slots) {
			entry->tx_drops++;
			switch_mutex_unlock(entry->lock);
			switch_mutex_unlock(lane->tx_lock);
			return SWITCH_STATUS_FALSE;
		}
		entry->tx_nslots = nslots;
	}

	if ((entry->tx_head - entry->tx_tail) >= entry->tx_nslots) {
		entry->tx_drops++;
		switch_mutex_unlock(entry->lock);
		switch_mutex_unlock(lane->tx_lock);
		return SWITCH_STATUS_FALSE;
	}

	slot = &entry->tx_slots[entry->tx_head % entry->tx_nslots];
	slot->len = len;
	slot->is_rtcp = is_rtcp;
	memcpy(&slot->dst, dst, sizeof(slot->dst));
	memcpy(slot->data, data, len);
	entry->tx_head++;

	if (!entry->tx_listed) {
		entry->tx_next = lane->tx_head;
		lane->tx_head = entry;
		entry->tx_listed = 1;
		wake = 1;
	}

	switch_mutex_unlock(entry->lock);
	switch_mutex_unlock(lane->tx_lock);

	/* One wake per batch, not one syscall per packet. */
	if (wake) {
		switch_rtp_pump_lane_wake(lane);
	}

	return SWITCH_STATUS_SUCCESS;
}

void switch_rtp_pump_get_tx_stats(switch_rtp_pump_entry_t *entry, uint64_t *packets, uint64_t *drops)
{
	if (packets) {
		*packets = 0;
	}
	if (drops) {
		*drops = 0;
	}

	if (!entry) {
		return;
	}

	switch_mutex_lock(entry->lock);
	if (packets) {
		*packets = entry->tx_packets;
	}
	if (drops) {
		*drops = entry->tx_drops;
	}
	switch_mutex_unlock(entry->lock);
}

void switch_rtp_pump_get_stats(switch_rtp_pump_entry_t *entry, switch_rtp_pump_entry_stats_t *out)
{
	if (!out) {
		return;
	}

	memset(out, 0, sizeof(*out));

	if (!entry) {
		return;
	}

	switch_mutex_lock(entry->lock);
	out->packets = entry->packets;
	out->packets_rtcp = entry->packets_rtcp;
	out->drops = entry->drops;
	out->wakeups = entry->wakeups;
	out->max_depth = entry->max_depth;
	switch_mutex_unlock(entry->lock);
}

int switch_rtp_pump_enabled(void)
{
	return switch_rtp_pump_is_running() ? 1 : 0;
}

#endif /* WIN32 */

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
