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
 * sofia_io_uring_port.c -- optional io_uring-based su_port event loop for
 * sofia-sip (Linux), selected via su_port_prefer() before profile roots are
 * created.  The su_port object layout and vtable follow the ABI of
 * sofia-sip-ua 1.13.x (the library linked by FreeSWITCH) so that sofia's
 * exported su_base/su_socket/su_pthread port helpers can operate on it.
 * ABI-layout compatibility only; the io_uring reactor below is implemented
 * in FreeSWITCH.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <switch.h>

#if defined(__linux__)

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/io_uring.h>

#include <sofia-sip/su.h>
#include <sofia-sip/su_alloc.h>
#include <sofia-sip/su_wait.h>
#include <sofia-sip/su_types.h>

#include "sofia_io_uring_internal.h"

#ifndef IORING_ENTER_GETEVENTS
#define IORING_ENTER_GETEVENTS (1U << 0)
#endif
#ifndef IORING_ENTER_EXT_ARG
#define IORING_ENTER_EXT_ARG (1U << 3)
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
#ifndef IORING_OP_ASYNC_CANCEL
#define IORING_OP_ASYNC_CANCEL 14
#endif

/* ---- sofia-sip 1.13.x internal port ABI (layout compatibility) ---- */
typedef struct swu_vtable {
	unsigned su_vtable_size;
	void (*su_port_lock)(su_port_t *, char const *);
	void (*su_port_unlock)(su_port_t *, char const *);
	void (*su_port_incref)(su_port_t *, char const *);
	void (*su_port_decref)(su_port_t *, int, char const *);
	struct _GSource *(*su_port_gsource)(su_port_t *);
	int (*su_port_send)(su_port_t *, su_msg_r);
	int (*su_port_register)(su_port_t *, su_root_t *, su_wait_t *,
							su_wakeup_f, su_wakeup_arg_t *, int);
	int (*su_port_unregister)(su_port_t *, su_root_t *, su_wait_t *,
							  su_wakeup_f, su_wakeup_arg_t *);
	int (*su_port_deregister)(su_port_t *, int);
	int (*su_port_unregister_all)(su_port_t *, su_root_t *);
	int (*su_port_eventmask)(su_port_t *, int, int, int);
	void (*su_port_run)(su_port_t *);
	void (*su_port_break)(su_port_t *);
	su_duration_t (*su_port_step)(su_port_t *, su_duration_t);
	int (*su_port_thread)(su_port_t *, int);
	int (*su_port_add_prepoll)(su_port_t *, su_root_t *, su_prepoll_f *,
							   su_prepoll_magic_t *);
	int (*su_port_remove_prepoll)(su_port_t *, su_root_t *);
	su_timer_queue_t *(*su_port_timers)(su_port_t *);
	int (*su_port_multishot)(su_port_t *, int);
	int (*su_port_wait_events)(su_port_t *, su_duration_t);
	int (*su_port_getmsgs)(su_port_t *);
	int (*su_port_getmsgs_from)(su_port_t *, su_port_t *);
	char const *(*su_port_name)(su_port_t const *);
	int (*su_port_start_shared)(su_root_t *, su_clone_r,
								su_root_magic_t *, su_root_init_f,
								su_root_deinit_f);
	void (*su_port_wait)(su_clone_r);
	int (*su_port_execute)(su_task_r const, int (*)(void *), void *, int *);
	su_timer_queue_t *(*su_port_deferrable)(su_port_t *);
	int (*su_port_max_defer)(su_port_t *, su_duration_t *,
							 su_duration_t *);
	int (*su_port_wakeup)(su_port_t *);
	int (*su_port_is_running)(su_port_t const *);
} swu_vtable_t;

typedef struct swu_base_port {
	su_home_t sup_home[1];
	const swu_vtable_t *sup_vtable;
	su_prepoll_f *sup_prepoll;
	su_prepoll_magic_t *sup_pp_magic;
	su_root_t *sup_pp_root;
	su_msg_t *sup_head;
	su_msg_t **sup_tail;
	su_timer_queue_t sup_timers;
	su_timer_queue_t sup_deferrable;
	su_duration_t sup_max_defer;
	unsigned sup_running;
} swu_base_port_t;

typedef struct swu_pthread_port {
	swu_base_port_t sup_base[1];
	struct su_pthread_port_waiting_parent *sup_waiting_parent;
	pthread_t sup_tid;
	pthread_mutex_t sup_obtained[1];
	short sup_thread;
} swu_pthread_port_t;

#define SWU_MBOX_SIZE 2
typedef struct swu_socket_port {
	swu_pthread_port_t sup_base[1];
	int sup_mbox_index;
	su_socket_t sup_mbox[SWU_MBOX_SIZE];
} swu_socket_port_t;

/* exported helpers from libsofia-sip-ua (internal symbols, 1.13.x ABI) */
extern void su_base_port_deinit(su_port_t *self);
extern void su_base_port_break(su_port_t *self);
extern int su_base_port_thread(su_port_t const *self, int op);
extern void su_base_port_incref(su_port_t *self, char const *who);
extern int su_base_port_decref(su_port_t *self, int blocking, char const *who);
extern struct _GSource *su_base_port_gsource(su_port_t *self);
extern int su_base_port_send(su_port_t *self, su_msg_r rmsg);
extern void su_base_port_run(su_port_t *self);
extern su_duration_t su_base_port_step(su_port_t *self, su_duration_t tout);
extern int su_base_port_add_prepoll(su_port_t *self, su_root_t *root,
									su_prepoll_f *, su_prepoll_magic_t *);
extern int su_base_port_remove_prepoll(su_port_t *self, su_root_t *root);
extern su_timer_queue_t *su_base_port_timers(su_port_t *self);
extern int su_base_port_multishot(su_port_t *self, int multishot);
extern int su_base_port_getmsgs(su_port_t *self);
extern int su_base_port_getmsgs_from(su_port_t *self, su_port_t *from);
extern int su_base_port_start_shared(su_root_t *root, su_clone_r clone,
									 su_root_magic_t *magic,
									 su_root_init_f init,
									 su_root_deinit_f deinit);
extern su_timer_queue_t *su_base_port_deferrable(su_port_t *self);
extern int su_base_port_max_defer(su_port_t *self, su_duration_t *ret,
								  su_duration_t *set);
extern int su_base_port_is_running(su_port_t const *self);
extern void su_pthread_port_deinit(su_port_t *self);
extern void su_pthread_port_lock(su_port_t *self, char const *who);
extern void su_pthread_port_unlock(su_port_t *self, char const *who);
extern void su_pthread_port_wait(su_clone_r rclone);
extern int su_pthread_port_thread(su_port_t *self, int op);
extern int su_pthread_port_execute(su_task_r const task, int (*)(void *),
								   void *, int *);
extern int su_pthreaded_port_start(su_port_create_f *create, su_root_t *parent,
								   su_clone_r return_clone,
								   su_root_magic_t *magic,
								   su_root_init_f init,
								   su_root_deinit_f deinit);
extern int su_socket_port_init(su_port_t *, void const *);
extern void su_socket_port_deinit(su_port_t *);
extern int su_socket_port_wakeup(su_port_t *);
extern su_port_t *su_epoll_port_create(void);
extern char const *su_port_name(su_port_t const *port);

#ifdef SU_HAVE_PTHREADS
#undef SU_ENABLE_MULTISHOT_POLL
#endif

struct swu_ring {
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
	unsigned queued;
	unsigned sq_tail_local;
};

struct swu_reg {
	struct swu_reg *next;
	su_wakeup_f cb;
	su_wakeup_arg_t *arg;
	su_root_t *root;
	int id;
	su_wait_t wait[1];
	short poll_events;
	uint64_t poll_ud;
	int poll_armed;
	uint64_t cancel_ud;
	int need_arm;
	int need_cancel;
	int destroy_wait;
};

/* io_uring user_data tags: the top two bits distinguish the CQE type. */
#define SWU_UD_TAG_MASK   (3ULL << 62)
#define SWU_UD_TAG_POLL   (0ULL << 62)
#define SWU_UD_TAG_ASYNC  (1ULL << 62)
#define SWU_UD_TAG_WAKE   (2ULL << 62)
#define SWU_UD_TAG_CANCEL (3ULL << 62)

struct swu_async_slot {
	unsigned active;
	unsigned cancel_queued;
	uint32_t gen;
	uint64_t token;
	swu_async_done_f done;
	void *arg;
};

struct swu_async_req {
	struct swu_async_req *next;
	struct io_uring_sqe sqe;
	uint64_t user_data;
	int canceled;
};

typedef struct swu_port {
	swu_socket_port_t base[1];
	struct swu_ring ring;
	swu_vtable_t const *vtable;
	unsigned registers;
	unsigned max_index;
	unsigned size_indices;
	int n_registrations;
	unsigned multishot;
	uint32_t poll_gen;
	struct swu_reg **indices;
	struct swu_reg *free_regs;
	int wake_fd;
	int wake_armed;
	int shutting_down;
	int api_users;
	pthread_t owner_thread;
	int owner_valid;
	struct swu_port *live_next;
	pthread_mutex_t pending_mu;
	struct swu_async_req *pending_head;
	struct swu_async_req **pending_tail;
	unsigned pending_items;
	pthread_mutex_t async_mu;
	struct swu_async_slot *async_slots;
	unsigned async_cap;
} swu_port_t;

#define SWU_CANCEL_UD (~(uint64_t)0)
#define SWU_UD_WAKE SWU_UD_TAG_WAKE

struct swu_global_stats {
	uint64_t async_submitted;
	uint64_t async_completed;
	uint64_t async_cancelled;
	uint64_t cancel_pending;
	uint64_t cancel_sqe;
	uint64_t pending_enqueued;
	uint64_t wakeups;
};
static struct swu_global_stats g_swu_stats;
static int g_io_uring_port_installed;
static pthread_mutex_t g_live_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_live_cv = PTHREAD_COND_INITIALIZER;
static swu_port_t *g_live_ports;

static void swu_stat_inc(uint64_t *p)
{
	__atomic_add_fetch(p, 1, __ATOMIC_RELAXED);
}

struct swu_ts {
	int64_t sec;
	int64_t nsec;
};

struct swu_getevents_arg {
	uint64_t sigmask;
	uint32_t sigmask_sz;
	uint32_t pad;
	uint64_t ts;
};

static void swu_port_deinit(void *arg);

static int swu_ring_init(struct swu_ring *r)
{
	struct io_uring_params p;
	size_t sq_sz, cq_sz;
	int fd;
	memset(r, 0, sizeof(*r));
	r->fd = -1;
	memset(&p, 0, sizeof(p));
	fd = (int) syscall(__NR_io_uring_setup, 1024, &p);
	if (fd < 0) return -1;
	r->fd = fd;
	r->entries = p.sq_entries;
	sq_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (cq_sz > sq_sz) sq_sz = cq_sz;
	}
	r->sq_ring_sz = sq_sz;
	r->cq_ring_sz = cq_sz;
	r->sq_ring = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
	if (r->sq_ring == MAP_FAILED) goto fail;
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		r->cq_ring = r->sq_ring;
	} else {
		r->cq_ring = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
		if (r->cq_ring == MAP_FAILED) goto fail;
	}
	r->sqes_mem_sz = p.sq_entries * sizeof(struct io_uring_sqe);
	r->sqes_mem = mmap(NULL, r->sqes_mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
	if (r->sqes_mem == MAP_FAILED) goto fail;
	r->sq_head = (unsigned *) ((char *) r->sq_ring + p.sq_off.head);
	r->sq_tail = (unsigned *) ((char *) r->sq_ring + p.sq_off.tail);
	r->sq_mask = (unsigned *) ((char *) r->sq_ring + p.sq_off.ring_mask);
	r->sq_array = (unsigned *) ((char *) r->sq_ring + p.sq_off.array);
	r->sqes = (struct io_uring_sqe *) r->sqes_mem;
	r->cq_head = (unsigned *) ((char *) r->cq_ring + p.cq_off.head);
	r->cq_tail = (unsigned *) ((char *) r->cq_ring + p.cq_off.tail);
	r->cq_mask = (unsigned *) ((char *) r->cq_ring + p.cq_off.ring_mask);
	r->cqes = (struct io_uring_cqe *) ((char *) r->cq_ring + p.cq_off.cqes);
	__atomic_store_n(r->sq_head, 0, __ATOMIC_RELAXED);
	__atomic_store_n(r->sq_tail, 0, __ATOMIC_RELAXED);
	__atomic_store_n(r->cq_head, 0, __ATOMIC_RELAXED);
	__atomic_store_n(r->cq_tail, 0, __ATOMIC_RELAXED);
	return 0;
fail:
	if (r->sqes_mem && r->sqes_mem != MAP_FAILED) munmap(r->sqes_mem, r->sqes_mem_sz);
	if (r->cq_ring && r->cq_ring != MAP_FAILED && r->cq_ring != r->sq_ring) munmap(r->cq_ring, r->cq_ring_sz);
	if (r->sq_ring && r->sq_ring != MAP_FAILED) munmap(r->sq_ring, r->sq_ring_sz);
	if (fd >= 0) close(fd);
	memset(r, 0, sizeof(*r));
	r->fd = -1;
	return -1;
}

static void swu_ring_exit(struct swu_ring *r)
{
	if (!r || r->fd < 0) return;
	if (r->sqes_mem && r->sqes_mem != MAP_FAILED) munmap(r->sqes_mem, r->sqes_mem_sz);
	if (r->cq_ring && r->cq_ring != MAP_FAILED && r->cq_ring != r->sq_ring) munmap(r->cq_ring, r->cq_ring_sz);
	if (r->sq_ring && r->sq_ring != MAP_FAILED) munmap(r->sq_ring, r->sq_ring_sz);
	close(r->fd);
	r->fd = -1;
}

static int swu_ring_submit(struct swu_ring *r)
{
	unsigned to_submit, sqh;
	long ret;
	if (!r || r->queued == 0) return 0;
	to_submit = r->queued;
	__atomic_store_n(r->sq_tail, r->sq_tail_local, __ATOMIC_RELEASE);
	ret = syscall(__NR_io_uring_enter, r->fd, to_submit, 0, 0, NULL, 0);
	sqh = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_tail_local >= sqh && r->sq_tail_local - sqh <= r->entries) {
		r->queued = r->sq_tail_local - sqh;
	}
	return ret < 0 ? -1 : 0;
}

static struct io_uring_sqe *swu_ring_get_sqe(struct swu_ring *r)
{
	unsigned tail, head, idx;
	if (!r || r->fd < 0) return NULL;
	head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
	if (r->sq_tail_local - head >= r->entries) {
		if (swu_ring_submit(r) != 0) return NULL;
		head = __atomic_load_n(r->sq_head, __ATOMIC_ACQUIRE);
		if (r->sq_tail_local - head >= r->entries) return NULL;
	}
	tail = r->sq_tail_local;
	idx = tail & *r->sq_mask;
	r->sq_array[idx] = idx;
	r->sq_tail_local = tail + 1;
	r->queued++;
	memset(&r->sqes[idx], 0, sizeof(r->sqes[idx]));
	return &r->sqes[idx];
}

/* The flags union member is aliased by rw_flags across kernel header
 * versions; avoid relying on newer names such as poll32_events. */
static void swu_uring_sqe_flags32(struct io_uring_sqe *sqe, uint32_t flags)
{
	sqe->rw_flags = (int32_t) flags;
}

static void swu_uring_sqe_zero_off_flags(struct io_uring_sqe *sqe)
{
	sqe->off = 0;
	swu_uring_sqe_flags32(sqe, 0);
}

static __thread swu_port_t *swu_tls_loop_port;

/* The port's SQ/CQ ring is single-producer: only the thread stepping this
 * port touches the SQ ring directly.  Remember that owner thread so
 * submissions made between steps on the owner thread (e.g. a synchronous
 * tport_tsend from the same sofia thread) can use the ring directly instead
 * of taking the cross-thread pending queue + eventfd wake path. */
static void swu_port_set_owner(swu_port_t *self)
{
	pthread_t tid = pthread_self();
	if (__atomic_load_n(&self->owner_valid, __ATOMIC_RELAXED) &&
		pthread_equal(self->owner_thread, tid)) return;
	self->owner_thread = tid;
	__atomic_store_n(&self->owner_valid, 1, __ATOMIC_RELEASE);
}

static int swu_port_on_owner_thread(swu_port_t *self)
{
	if (swu_tls_loop_port == self) return 1;
	if (!__atomic_load_n(&self->owner_valid, __ATOMIC_ACQUIRE)) return 0;
	return pthread_equal(self->owner_thread, pthread_self()) != 0;
}

static int swu_is_ouring_port(su_port_t *port)
{
	swu_port_t *self = (swu_port_t *) port;
	swu_port_t *p;
	int found = 0;
	if (!port) return 0;
	/* Compare pointer values against the live registry without dereferencing
	 * a potentially stale handle. */
	pthread_mutex_lock(&g_live_mu);
	for (p = g_live_ports; p; p = p->live_next) {
		if (p == self) { found = 1; break; }
	}
	pthread_mutex_unlock(&g_live_mu);
	return found;
}

int swu_port_is_io_uring(su_port_t *port)
{
	return swu_is_ouring_port(port);
}

static int swu_ring_put_sqe(swu_port_t *self, const struct io_uring_sqe *in, uint64_t user_data)
{
	struct io_uring_sqe *sqe = swu_ring_get_sqe(&self->ring);
	if (!sqe) return -1;
	*sqe = *in;
	sqe->user_data = user_data;
	return 0;
}

static int swu_pending_enqueue(swu_port_t *self, const struct io_uring_sqe *sqe, uint64_t user_data)
{
	struct swu_async_req *req;
	uint64_t one = 1;
	if (__atomic_load_n(&self->shutting_down, __ATOMIC_ACQUIRE)) return -1;
	req = calloc(1, sizeof(*req));
	if (!req) return -1;
	req->sqe = *sqe;
	req->user_data = user_data;
	pthread_mutex_lock(&self->pending_mu);
	req->next = NULL;
	*self->pending_tail = req;
	self->pending_tail = &req->next;
	__atomic_add_fetch(&self->pending_items, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&self->pending_mu);
	if (self->wake_fd >= 0) {
		ssize_t n = write(self->wake_fd, &one, sizeof(one));
		(void) n;
	}
	swu_stat_inc(&g_swu_stats.pending_enqueued);
	return 0;
}

/* Called on the su_port thread only. */
static int swu_async_alloc_slot(swu_port_t *self, swu_async_done_f done, void *arg, uint64_t *token)
{
	unsigned i;
	struct swu_async_slot *slot = NULL;
	pthread_mutex_lock(&self->async_mu);
	for (i = 0; i < self->async_cap; i++) {
		if (!self->async_slots[i].active) { slot = &self->async_slots[i]; break; }
	}
	if (!slot) {
		unsigned ncap = self->async_cap ? self->async_cap * 2 : 64;
		struct swu_async_slot *ns = realloc(self->async_slots, ncap * sizeof(*ns));
		if (!ns) { pthread_mutex_unlock(&self->async_mu); return -1; }
		memset(ns + self->async_cap, 0, (ncap - self->async_cap) * sizeof(*ns));
		self->async_slots = ns;
		slot = &self->async_slots[self->async_cap];
		i = self->async_cap;
		self->async_cap = ncap;
	}
	slot->active = 1;
	slot->cancel_queued = 0;
	slot->gen = (slot->gen + 1) & 0x3fffffffU;
	if (!slot->gen) slot->gen = 1;
	slot->done = done;
	slot->arg = arg;
	slot->token = SWU_UD_TAG_ASYNC | ((uint64_t) slot->gen << 32) | (uint32_t) i;
	*token = slot->token;
	pthread_mutex_unlock(&self->async_mu);
	return 0;
}

static void swu_async_complete_token(swu_port_t *self, uint64_t token, int res)
{
	unsigned idx, gen;
	struct swu_async_slot *slot;
	swu_async_done_f done = NULL;
	void *arg = NULL;
	if ((token & SWU_UD_TAG_MASK) != SWU_UD_TAG_ASYNC) return;
	idx = (unsigned) (token & 0xffffffffU);
	gen = (unsigned) ((token >> 32) & 0x3fffffffU);
	pthread_mutex_lock(&self->async_mu);
	if (idx >= self->async_cap) { pthread_mutex_unlock(&self->async_mu); return; }
	slot = &self->async_slots[idx];
	if (!slot->active || slot->token != token || slot->gen != gen) {
		pthread_mutex_unlock(&self->async_mu);
		return;
	}
	done = slot->done;
	arg = slot->arg;
	slot->active = 0;
	slot->token = 0;
	slot->done = NULL;
	slot->arg = NULL;
	pthread_mutex_unlock(&self->async_mu);
	swu_stat_inc(&g_swu_stats.async_completed);
	if (done) done(arg, res);
}

static void swu_async_drop_token(swu_port_t *self, uint64_t token)
{
	unsigned idx, gen;
	struct swu_async_slot *slot;
	if ((token & SWU_UD_TAG_MASK) != SWU_UD_TAG_ASYNC) return;
	idx = (unsigned) (token & 0xffffffffU);
	gen = (unsigned) ((token >> 32) & 0x3fffffffU);
	pthread_mutex_lock(&self->async_mu);
	if (idx < self->async_cap) {
		slot = &self->async_slots[idx];
		if (slot->active && slot->token == token && slot->gen == gen) {
			slot->active = 0;
			slot->token = 0;
			slot->done = NULL;
			slot->arg = NULL;
		}
	}
	pthread_mutex_unlock(&self->async_mu);
}

static void swu_pending_drain(swu_port_t *self)
{
	if (__atomic_load_n(&self->pending_items, __ATOMIC_ACQUIRE) == 0) return;
	for (;;) {
		struct swu_async_req *req;
		int canceled, rc = 0;
		uint64_t ud;
		pthread_mutex_lock(&self->pending_mu);
		req = self->pending_head;
		if (!req) {
			pthread_mutex_unlock(&self->pending_mu);
			break;
		}
		canceled = req->canceled;
		ud = req->user_data;
		if (!canceled) {
			rc = swu_ring_put_sqe(self, &req->sqe, ud);
			if (rc != 0) {
				/* Ring temporarily full: keep the request at the head; a
				 * later wait/step pass (after SQ space frees) retries it.
				 * Never synthesize -ENOMEM for accepted I/O. */
				pthread_mutex_unlock(&self->pending_mu);
				break;
			}
		}
		self->pending_head = req->next;
		if (!self->pending_head) self->pending_tail = &self->pending_head;
		__atomic_sub_fetch(&self->pending_items, 1, __ATOMIC_RELEASE);
		pthread_mutex_unlock(&self->pending_mu);
		if (canceled) {
			swu_async_complete_token(self, ud, -ECANCELED);
		}
		free(req);
	}
}

static int swu_pending_cancel(swu_port_t *self, uint64_t token)
{
	struct swu_async_req *req;
	int found = 0;
	pthread_mutex_lock(&self->pending_mu);
	for (req = self->pending_head; req; req = req->next) {
		if (req->user_data == token &&
			(token & SWU_UD_TAG_MASK) == SWU_UD_TAG_ASYNC) {
			req->canceled = 1;
			found = 1;
			break;
		}
	}
	pthread_mutex_unlock(&self->pending_mu);
	return found;
}

static int swu_wake_arm(swu_port_t *self)
{
	struct io_uring_sqe *sqe;
	if (!self || self->wake_fd < 0 || self->wake_armed ||
		__atomic_load_n(&self->shutting_down, __ATOMIC_ACQUIRE)) return 0;
	sqe = swu_ring_get_sqe(&self->ring);
	if (!sqe) return -1;
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = self->wake_fd;
	swu_uring_sqe_flags32(sqe, POLLIN);
	sqe->user_data = SWU_UD_WAKE;
	self->wake_armed = 1;
	return 0;
}

static void swu_wake_drain(swu_port_t *self)
{
	uint64_t val;
	if (!self || self->wake_fd < 0) return;
	while (read(self->wake_fd, &val, sizeof(val)) > 0) {
		/* drained */
	}
}

static int swu_api_enter(swu_port_t *self)
{
	swu_port_t *p;
	int found = 0;
	pthread_mutex_lock(&g_live_mu);
	for (p = g_live_ports; p; p = p->live_next) {
		if (p == self) { found = 1; break; }
	}
	if (!found || __atomic_load_n(&self->shutting_down, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&g_live_mu);
		return 0;
	}
	self->api_users++;
	pthread_mutex_unlock(&g_live_mu);
	return 1;
}

static void swu_api_leave(swu_port_t *self)
{
	pthread_mutex_lock(&g_live_mu);
	self->api_users--;
	if (self->api_users == 0)
		pthread_cond_broadcast(&g_live_cv);
	pthread_mutex_unlock(&g_live_mu);
}

static unsigned swu_async_active_count(swu_port_t *self)
{
	unsigned i, n = 0;
	pthread_mutex_lock(&self->async_mu);
	for (i = 0; i < self->async_cap; i++)
		if (self->async_slots[i].active) n++;
	pthread_mutex_unlock(&self->async_mu);
	return n;
}

static void swu_deinit_drain_cqes(swu_port_t *self)
{
	unsigned head = __atomic_load_n(self->ring.cq_head, __ATOMIC_ACQUIRE);
	unsigned tail = __atomic_load_n(self->ring.cq_tail, __ATOMIC_ACQUIRE);
	while (head != tail) {
		struct io_uring_cqe *cqe = &self->ring.cqes[head & *self->ring.cq_mask];
		uint64_t ud = cqe->user_data;
		int res = cqe->res;
		head++;
		if (ud == SWU_CANCEL_UD) continue;
		if (ud == SWU_UD_WAKE) {
			self->wake_armed = 0;
			swu_wake_drain(self);
			continue;
		}
		if ((ud & SWU_UD_TAG_MASK) == SWU_UD_TAG_ASYNC) {
			swu_async_complete_token(self, ud, res);
		}
	}
	__atomic_store_n(self->ring.cq_head, head, __ATOMIC_RELEASE);
}

static long long swu_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Cancel every outstanding async operation and wait for its CQE before the
 * port frees buffers.  Pending (never submitted) requests are completed with
 * -ESHUTDOWN directly.  On timeout, remaining slots are intentionally left
 * uncompleted (and their owned buffers leaked) rather than freed while the
 * kernel may still reference them. */
static void swu_port_drain_async(swu_port_t *self)
{
	struct swu_async_req *list, *req;
	long long deadline = swu_now_ms() + 2000;
	if (self->ring.fd < 0) return;
	pthread_mutex_lock(&self->pending_mu);
	list = self->pending_head;
	self->pending_head = NULL;
	self->pending_tail = &self->pending_head;
	__atomic_store_n(&self->pending_items, 0, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&self->pending_mu);
	while (list) {
		req = list;
		list = req->next;
		if ((req->user_data & SWU_UD_TAG_MASK) == SWU_UD_TAG_ASYNC)
			swu_async_complete_token(self, req->user_data, -ESHUTDOWN);
		free(req);
	}
	if (self->ring.queued) swu_ring_submit(&self->ring);
	swu_deinit_drain_cqes(self);
	for (;;) {
		unsigned i;
		int err;
		if (swu_async_active_count(self) == 0) break;
		for (i = 0; i < self->async_cap; i++) {
			struct swu_async_slot *slot = &self->async_slots[i];
			struct io_uring_sqe sqe;
			int active;
			uint64_t token;
			pthread_mutex_lock(&self->async_mu);
			active = slot->active && !slot->cancel_queued;
			token = slot->token;
			pthread_mutex_unlock(&self->async_mu);
			if (!active) continue;
			memset(&sqe, 0, sizeof(sqe));
			sqe.opcode = IORING_OP_ASYNC_CANCEL;
			sqe.fd = -1;
			sqe.addr = token;
			sqe.user_data = SWU_CANCEL_UD;
			swu_uring_sqe_zero_off_flags(&sqe);
			if (swu_ring_put_sqe(self, &sqe, SWU_CANCEL_UD) != 0) break;
			pthread_mutex_lock(&self->async_mu);
			if (slot->active && slot->token == token) slot->cancel_queued = 1;
			pthread_mutex_unlock(&self->async_mu);
		}
		if (self->ring.queued) swu_ring_submit(&self->ring);
		swu_deinit_drain_cqes(self);
		if (swu_async_active_count(self) == 0) break;
		if (swu_now_ms() >= deadline) break;
		{
			struct swu_ts ts;
			struct swu_getevents_arg arg;
			memset(&ts, 0, sizeof(ts));
			memset(&arg, 0, sizeof(arg));
			ts.nsec = 50LL * 1000000LL;
			arg.ts = (uint64_t) (uintptr_t) &ts;
			err = (int) syscall(__NR_io_uring_enter, self->ring.fd, 0, 1,
							 IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG,
							 &arg, sizeof(arg));
			if (err < 0 && errno != ETIME && errno != EINTR) break;
		}
		swu_deinit_drain_cqes(self);
	}
}

int swu_port_async_submit(su_port_t *port, const struct io_uring_sqe *sqe,
						  swu_async_done_f done, void *arg, uint64_t *token)
{
	swu_port_t *self;
	uint64_t tok;
	if (!port || !sqe || !done || !token) {
		errno = EINVAL;
		return -1;
	}
	self = (swu_port_t *) port;
	if (!swu_api_enter(self)) {
		errno = ESHUTDOWN;
		return -1;
	}
	if (swu_async_alloc_slot(self, done, arg, &tok) != 0) {
		swu_api_leave(self);
		errno = ENOMEM;
		return -1;
	}
	/* Publish the token before the request can be drained by the su_port
	 * thread, so callers can store it in their op/arg without racing the
	 * completion callback. */
	*token = tok;
	if (!swu_port_on_owner_thread(self) || swu_ring_put_sqe(self, sqe, tok) != 0) {
		if (swu_pending_enqueue(self, sqe, tok) != 0) {
			*token = 0;
			swu_async_drop_token(self, tok);
			swu_api_leave(self);
			errno = EBUSY;
			return -1;
		}
	}
	swu_stat_inc(&g_swu_stats.async_submitted);
	swu_api_leave(self);
	return 0;
}

int swu_port_async_cancel(su_port_t *port, uint64_t token)
{
	swu_port_t *self;
	struct io_uring_sqe sqe;
	if (!port || !token) { errno = EINVAL; return -1; }
	self = (swu_port_t *) port;
	if (!swu_api_enter(self)) { errno = ESHUTDOWN; return -1; }
	if (swu_pending_cancel(self, token)) {
		swu_stat_inc(&g_swu_stats.cancel_pending);
		swu_stat_inc(&g_swu_stats.async_cancelled);
		swu_api_leave(self);
		return 0;
	}
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_ASYNC_CANCEL;
	sqe.fd = -1;
	sqe.addr = token;
	sqe.user_data = SWU_CANCEL_UD;
	swu_uring_sqe_zero_off_flags(&sqe);
	if (!swu_port_on_owner_thread(self) || swu_ring_put_sqe(self, &sqe, SWU_CANCEL_UD) != 0) {
		if (swu_pending_enqueue(self, &sqe, SWU_CANCEL_UD) != 0) {
			swu_api_leave(self);
			errno = ENOMEM;
			return -1;
		}
	}
	swu_stat_inc(&g_swu_stats.cancel_sqe);
	swu_stat_inc(&g_swu_stats.async_cancelled);
	swu_api_leave(self);
	return 0;
}

static int swu_reg_cancel(swu_port_t *self, struct swu_reg *ser)
{
	struct io_uring_sqe sqe;
	struct io_uring_sqe *out;
	uint64_t ud;
	if (!ser || !ser->poll_armed || !ser->poll_ud) {
		if (ser) {
			ser->poll_armed = 0;
			ser->poll_ud = 0;
			ser->need_cancel = 0;
			ser->cancel_ud = 0;
		}
		return 0;
	}
	ud = ser->poll_ud;
	memset(&sqe, 0, sizeof(sqe));
	sqe.opcode = IORING_OP_ASYNC_CANCEL;
	sqe.fd = -1;
	sqe.addr = ud;
	sqe.user_data = SWU_CANCEL_UD;
	swu_uring_sqe_zero_off_flags(&sqe);
	out = swu_ring_get_sqe(&self->ring);
	if (out) {
		*out = sqe;
	} else if (swu_pending_enqueue(self, &sqe, SWU_CANCEL_UD) != 0) {
		/* Preserve the exact target until either the cancel is queued or
		 * the old poll CQE retires.  Never retry against a newer token. */
		ser->cancel_ud = ud;
		ser->need_cancel = 1;
		return -1;
	}
	ser->poll_armed = 0;
	ser->poll_ud = 0;
	ser->cancel_ud = ud;
	ser->need_cancel = 0;
	return 0;
}

static int swu_reg_arm(swu_port_t *self, struct swu_reg *ser)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;
	if (!ser || !ser->cb || ser->wait[0].fd < 0) return -1;
	sqe = swu_ring_get_sqe(&self->ring);
	if (!sqe) {
		ser->need_arm = 1;
		return -1;
	}
	ud = ((uint64_t) ((++self->poll_gen) & 0x3fffffffU) << 32) | (uint32_t) ser->id;
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = ser->wait[0].fd;
	swu_uring_sqe_flags32(sqe, (uint32_t) (ser->poll_events & (POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP)));
	sqe->user_data = ud;
	ser->poll_ud = ud;
	ser->poll_armed = 1;
	ser->cancel_ud = 0;
	ser->need_arm = 0;
	return 0;
}

static void swu_reg_retry(swu_port_t *self)
{
	unsigned i;
	for (i = 1; i <= self->max_index; i++) {
		struct swu_reg *ser = self->indices[i];
		if (!ser) continue;
		if (ser->need_cancel) {
			/* If the old CQE already retired and a newer poll was armed,
			 * drop this stale retry instead of cancelling the new token,
			 * then still allow a pending arm retry below. */
			if (ser->cb && ser->cancel_ud && ser->poll_ud != ser->cancel_ud) {
				ser->need_cancel = 0;
				ser->cancel_ud = 0;
			} else if (swu_reg_cancel(self, ser) != 0) {
				continue;
			}
		}
		if (ser->cb && ser->need_arm) {
			if (swu_reg_arm(self, ser) != 0) continue;
		}
	}
}

static void swu_port_decref(su_port_t *base, int blocking, char const *who)
{
	(void) su_base_port_decref(base, blocking, who);
}

static int swu_port_register(su_port_t *base, su_root_t *root, su_wait_t *wait,
							 su_wakeup_f callback, su_wakeup_arg_t *arg, int priority)
{
	swu_port_t *self = (swu_port_t *) base;
	struct swu_reg *ser = NULL;
	unsigned i, id = 0;
	(void) priority;
	if (!self || !wait || !callback) return -1;
	if (self->free_regs) {
		ser = self->free_regs;
		self->free_regs = ser->next;
		memset(ser, 0, sizeof(*ser));
	}
	if (!ser) {
		ser = su_zalloc((su_home_t *) self, sizeof(*ser));
		if (!ser) return -1;
	}
	for (i = 1; i <= self->max_index; i++) {
		if (!self->indices[i]) { id = i; break; }
	}
	if (!id) {
		unsigned nsize;
		struct swu_reg **ni;
		if (self->max_index + 1 >= self->size_indices) {
			nsize = self->size_indices ? self->size_indices * 2 : 64;
			while (nsize <= self->max_index + 1) nsize *= 2;
			ni = su_realloc((su_home_t *) self, self->indices, nsize * sizeof(*ni));
			if (!ni) return -1;
			self->indices = ni;
			self->size_indices = nsize;
		}
		id = ++self->max_index;
	}
	while (self->size_indices <= id) {
		unsigned nsize = self->size_indices ? self->size_indices * 2 : 64;
		struct swu_reg **ni;
		while (nsize <= id) nsize *= 2;
		ni = su_realloc((su_home_t *) self, self->indices, nsize * sizeof(*ni));
		if (!ni) return -1;
		memset(ni + self->size_indices, 0, (nsize - self->size_indices) * sizeof(*ni));
		self->indices = ni;
		self->size_indices = nsize;
	}
	ser->id = (int) id;
	ser->cb = callback;
	ser->arg = arg;
	ser->root = root;
	ser->wait[0] = *wait;
	ser->poll_events = wait->events;
	ser->poll_ud = 0;
	ser->poll_armed = 0;
	sipu_tport_on_port_register(base, arg, wait->fd, &ser->poll_events);
	self->indices[id] = ser;
	self->registers++;
	self->n_registrations++;
	if (swu_reg_arm(self, ser) != 0) {
		if (arg) sipu_tport_on_port_deregister(arg, wait->fd);
		self->indices[id] = NULL;
		self->n_registrations--;
		self->registers++;
		ser->cb = NULL;
		ser->next = self->free_regs;
		self->free_regs = ser;
		return -1;
	}
	return (int) id;
}

static int swu_port_deregister0(su_port_t *base, int id, int destroy_wait)
{
	swu_port_t *self = (swu_port_t *) base;
	struct swu_reg *ser;
	if (id <= 0 || (unsigned) id > self->max_index) return -1;
	ser = self->indices[id];
	if (!ser || !ser->cb) { errno = ENOENT; return -1; }
	if (ser->arg) sipu_tport_on_port_deregister(ser->arg, ser->wait[0].fd);
	if (swu_reg_cancel(self, ser) != 0) {
		/* Keep this index occupied until the old poll CQE retires; otherwise
		 * a ring-full cancel would leak the kernel request and allow ABA reuse. */
		ser->cb = NULL;
		ser->arg = NULL;
		ser->root = NULL;
		ser->need_arm = 0;
		ser->destroy_wait = destroy_wait;
		self->n_registrations--;
		self->registers++;
		return id;
	}
	if (destroy_wait) su_wait_destroy(&ser->wait[0]);
	ser->cb = NULL;
	ser->arg = NULL;
	ser->root = NULL;
	ser->poll_ud = 0;
	ser->poll_armed = 0;
	ser->need_arm = 0;
	ser->need_cancel = 0;
	ser->cancel_ud = 0;
	self->indices[id] = NULL;
	ser->next = self->free_regs;
	self->free_regs = ser;
	self->n_registrations--;
	self->registers++;
	return id;
}

static int swu_port_deregister(su_port_t *base, int i)
{
	return swu_port_deregister0(base, i, 1);
}

static int swu_port_unregister(su_port_t *base, su_root_t *root, su_wait_t *wait,
							   su_wakeup_f callback, su_wakeup_arg_t *arg)
{
	swu_port_t *self = (swu_port_t *) base;
	unsigned i;
	(void) root; (void) callback;
	for (i = 1; i <= self->max_index; i++) {
		struct swu_reg *ser = self->indices[i];
		if (ser && ser->cb && ser->arg == arg &&
			ser->wait[0].fd == wait->fd && ser->wait[0].events == wait->events) {
			return swu_port_deregister0(base, (int) i, 0);
		}
	}
	errno = ENOENT;
	return -1;
}

static int swu_port_unregister_all(su_port_t *base, su_root_t *root)
{
	swu_port_t *self = (swu_port_t *) base;
	unsigned i;
	int n = 0;
	for (i = 1; i <= self->max_index; i++) {
		struct swu_reg *ser = self->indices[i];
		if (ser && ser->cb && ser->root == root) {
			swu_port_deregister0(base, (int) i, 0);
			n++;
		}
	}
	return n;
}

static int swu_port_eventmask(su_port_t *base, int index, int socket, int events)
{
	swu_port_t *self = (swu_port_t *) base;
	struct swu_reg *ser;
	if (index <= 0 || (unsigned) index > self->max_index) { errno = EBADF; return -1; }
	ser = self->indices[index];
	if (!ser || !ser->cb) { errno = EBADF; return -1; }
	{
		int crc = swu_reg_cancel(self, ser);
		ser->wait[0].events = (short) events;
		if (socket >= 0) ser->wait[0].fd = socket;
		ser->poll_events = (short) events;
		sipu_tport_on_port_eventmask(base, ser->arg, ser->wait[0].fd, &ser->poll_events);
		if (crc != 0) {
			ser->need_arm = 1;
			return 0;
		}
		if (swu_reg_arm(self, ser) != 0) {
			ser->need_arm = 1;
			return 0;
		}
		return 0;
	}
}

static int swu_port_multishot(su_port_t *base, int multishot)
{
	swu_port_t *self = (swu_port_t *) base;
	if (multishot < 0) return (int) self->multishot;
	if (multishot == 0 || multishot == 1) {
		self->multishot = (unsigned) multishot;
		return multishot;
	}
	errno = EINVAL;
	return -1;
}

static int swu_port_wait_events(su_port_t *base, su_duration_t tout)
{
	swu_port_t *self = (swu_port_t *) base;
	unsigned submit_n;
	unsigned sqh, head, tail, processed = 0;
	unsigned version;
	unsigned flags = 0;
	unsigned min_complete = 0;
	long ret = 0;
	struct swu_ts ts;
	struct swu_getevents_arg arg;
	swu_port_t *prev_tls;
	if (!self || self->ring.fd < 0) return -1;
	prev_tls = swu_tls_loop_port;
	swu_port_set_owner(self);
	swu_tls_loop_port = self;
	swu_pending_drain(self);
	swu_reg_retry(self);
	if (swu_wake_arm(self) != 0) {
		if (self->ring.queued) swu_ring_submit(&self->ring);
		if (swu_wake_arm(self) != 0) {
			/* Do not block forever without a wake poll armed. */
			tout = 0;
		}
	}
	version = self->registers;
	submit_n = self->ring.queued;
	if (submit_n) {
		__atomic_store_n(self->ring.sq_tail, self->ring.sq_tail_local, __ATOMIC_RELEASE);
	}
	memset(&ts, 0, sizeof(ts));
	memset(&arg, 0, sizeof(arg));
	if (tout == 0) {
		/* non-blocking flush/check */
		if (submit_n) {
			ret = syscall(__NR_io_uring_enter, self->ring.fd, submit_n, 0, 0, NULL, 0);
		}
	} else {
		flags = IORING_ENTER_GETEVENTS;
		min_complete = 1;
		if (tout > 0) {
			ts.sec = (int64_t) (tout / 1000);
			ts.nsec = (int64_t) (tout % 1000) * 1000000LL;
			arg.ts = (uint64_t) (uintptr_t) &ts;
			flags |= IORING_ENTER_EXT_ARG;
			ret = syscall(__NR_io_uring_enter, self->ring.fd, submit_n, min_complete, flags, &arg, sizeof(arg));
		} else {
			ret = syscall(__NR_io_uring_enter, self->ring.fd, submit_n, min_complete, flags, NULL, 0);
		}
	}
	sqh = __atomic_load_n(self->ring.sq_head, __ATOMIC_ACQUIRE);
	if (self->ring.sq_tail_local >= sqh && self->ring.sq_tail_local - sqh <= self->ring.entries) {
		self->ring.queued = self->ring.sq_tail_local - sqh;
	}
	if (ret < 0) {
		int saved_errno = errno;
		swu_reg_retry(self);
		swu_pending_drain(self);
		(void) swu_wake_arm(self);
		swu_tls_loop_port = prev_tls;
		errno = saved_errno;
		if (saved_errno == ETIME || saved_errno == EINTR) return 0;
		return -1;
	}
	head = __atomic_load_n(self->ring.cq_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(self->ring.cq_tail, __ATOMIC_ACQUIRE);
	while (head != tail && processed < (self->multishot ? 64u : 1u)) {
		struct io_uring_cqe *cqe = &self->ring.cqes[head & *self->ring.cq_mask];
		uint64_t ud = cqe->user_data;
		int res = cqe->res;
		unsigned idx;
		struct swu_reg *ser;
		int events;
		head++;
		if (ud == SWU_CANCEL_UD) continue;
		if (ud == SWU_UD_WAKE) {
			self->wake_armed = 0;
			swu_stat_inc(&g_swu_stats.wakeups);
			swu_wake_drain(self);
			swu_pending_drain(self);
			(void) swu_wake_arm(self);
			processed++;
			continue;
		}
		if ((ud & SWU_UD_TAG_MASK) == SWU_UD_TAG_ASYNC) {
			swu_async_complete_token(self, ud, res);
			processed++;
			if (version != self->registers) break;
			continue;
		}
		if ((ud & SWU_UD_TAG_MASK) != SWU_UD_TAG_POLL) continue;
		idx = (unsigned) (ud & 0xffffffffu);
		if (idx == 0 || idx > self->max_index) continue;
		ser = self->indices[idx];
		if (ser && !ser->cb && ser->cancel_ud == ud) {
			/* Deregistered registration: the old poll has now retired;
			 * only now may its index/wait object be recycled. */
			self->indices[idx] = NULL;
			ser->poll_armed = 0;
			ser->poll_ud = 0;
			ser->cancel_ud = 0;
			ser->need_cancel = 0;
			if (ser->destroy_wait) su_wait_destroy(&ser->wait[0]);
			ser->next = self->free_regs;
			self->free_regs = ser;
			continue;
		}
		if (!ser || !ser->cb || ser->poll_ud != ud) continue;
		ser->poll_armed = 0;
		ser->poll_ud = 0;
		if (ser->cancel_ud == ud) {
			ser->cancel_ud = 0;
			ser->need_cancel = 0;
		}
		if (res == -ECANCELED) continue;
		events = res >= 0 ? (res & (POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP | POLLNVAL)) : (POLLERR | POLLHUP);
		ser->wait[0].revents = (short) events;
		{
			su_root_magic_t *magic = ser->root ? su_root_magic(ser->root) : NULL;
			ser->cb(magic, ser->wait, ser->arg);
		}
		processed++;
		if (ser->cb && ser->poll_ud == 0 && self->indices[idx] == ser) {
			if (swu_reg_arm(self, ser) != 0) ser->need_arm = 1;
		}
		if (version != self->registers) break;
	}
	__atomic_store_n(self->ring.cq_head, head, __ATOMIC_RELEASE);
	swu_reg_retry(self);
	swu_pending_drain(self);
	(void) swu_wake_arm(self);
	if (self->ring.queued) swu_ring_submit(&self->ring);
	swu_tls_loop_port = prev_tls;
	return (int) processed;
}

static char const *swu_port_name(su_port_t const *base)
{
	(void) base;
	return "io_uring";
}

static void swu_port_deinit(void *arg)
{
	swu_port_t *self = (swu_port_t *) arg;
	if (!self) return;
	pthread_mutex_lock(&g_live_mu);
	__atomic_store_n(&self->shutting_down, 1, __ATOMIC_RELEASE);
	{
		swu_port_t **pp = &g_live_ports;
		while (*pp && *pp != self) pp = &(*pp)->live_next;
		if (*pp == self) *pp = self->live_next;
		self->live_next = NULL;
	}
	while (self->api_users > 0)
		pthread_cond_wait(&g_live_cv, &g_live_mu);
	pthread_mutex_unlock(&g_live_mu);
	sipu_tport_on_port_deinit((su_port_t *) self);
	swu_port_drain_async(self);
	su_socket_port_deinit((su_port_t *) self);
	{
		unsigned i;
		for (i = 1; i <= self->max_index; i++) {
			struct swu_reg *ser = self->indices ? self->indices[i] : NULL;
			if (ser && !ser->cb && ser->destroy_wait) {
				su_wait_destroy(&ser->wait[0]);
				ser->destroy_wait = 0;
			}
		}
	}
	swu_ring_exit(&self->ring);
	if (self->wake_fd >= 0) close(self->wake_fd);
	self->wake_fd = -1;
	pthread_mutex_destroy(&self->pending_mu);
	pthread_mutex_destroy(&self->async_mu);
	free(self->async_slots);
	self->async_slots = NULL;
	self->async_cap = 0;
}

static su_duration_t swu_port_step(su_port_t *base, su_duration_t tout)
{
	swu_port_t *self = (swu_port_t *) base;
	swu_port_t *prev = swu_tls_loop_port;
	su_duration_t ret;
	swu_port_set_owner(self);
	swu_tls_loop_port = self;
	ret = su_base_port_step(base, tout);
	swu_tls_loop_port = prev;
	return ret;
}

static swu_vtable_t const swu_vtable = {
	sizeof(swu_vtable),
	su_pthread_port_lock,
	su_pthread_port_unlock,
	su_base_port_incref,
	swu_port_decref,
	su_base_port_gsource,
	su_base_port_send,
	swu_port_register,
	swu_port_unregister,
	swu_port_deregister,
	swu_port_unregister_all,
	swu_port_eventmask,
	su_base_port_run,
	su_base_port_break,
	swu_port_step,
	su_pthread_port_thread,
	su_base_port_add_prepoll,
	su_base_port_remove_prepoll,
	su_base_port_timers,
	swu_port_multishot,
	swu_port_wait_events,
	su_base_port_getmsgs,
	su_base_port_getmsgs_from,
	swu_port_name,
	su_base_port_start_shared,
	su_pthread_port_wait,
	su_pthread_port_execute,
	su_base_port_deferrable,
	su_base_port_max_defer,
	su_socket_port_wakeup,
	su_base_port_is_running,
};

su_port_t *swu_port_create(void)
{
	swu_port_t *self;
	self = su_home_new(sizeof(*self));
	if (!self) return NULL;
	memset((char *) self + sizeof(self->base), 0, sizeof(*self) - sizeof(self->base));
	self->ring.fd = -1;
	self->wake_fd = -1;
	self->pending_tail = &self->pending_head;
	if (swu_ring_init(&self->ring) != 0) {
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	self->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (self->wake_fd < 0) {
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	if (pthread_mutex_init(&self->pending_mu, NULL) != 0) {
		close(self->wake_fd);
		self->wake_fd = -1;
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	if (pthread_mutex_init(&self->async_mu, NULL) != 0) {
		pthread_mutex_destroy(&self->pending_mu);
		close(self->wake_fd);
		self->wake_fd = -1;
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	self->multishot = 1;
	self->size_indices = 64;
	self->indices = su_zalloc((su_home_t *) self, self->size_indices * sizeof(*self->indices));
	if (!self->indices || swu_wake_arm(self) != 0 ||
		su_socket_port_init((su_port_t *) self, &swu_vtable) < 0) {
		pthread_mutex_destroy(&self->pending_mu);
		pthread_mutex_destroy(&self->async_mu);
		close(self->wake_fd);
		self->wake_fd = -1;
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	if (su_home_destructor((su_home_t *) self, swu_port_deinit) < 0) {
		su_socket_port_deinit((su_port_t *) self);
		pthread_mutex_destroy(&self->pending_mu);
		pthread_mutex_destroy(&self->async_mu);
		close(self->wake_fd);
		self->wake_fd = -1;
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	pthread_mutex_lock(&g_live_mu);
	self->live_next = g_live_ports;
	g_live_ports = self;
	pthread_mutex_unlock(&g_live_mu);
	return (su_port_t *) self;
}

int swu_clone_start(su_root_t *parent, su_clone_r return_clone,
					su_root_magic_t *magic, su_root_init_f init,
					su_root_deinit_f deinit)
{
	return su_pthreaded_port_start(swu_port_create, parent, return_clone, magic, init, deinit);
}

/* Strict io_uring toggle parser: only 1/true/yes/on and 0/false/no/off are
 * recognised (case-insensitive). Returns 1 when value is a valid token. */
static int swu_parse_io_uring_toggle(const char *value, int *enabled)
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

/* Keep the mod_sofia DSO mapped for the process lifetime once it publishes
 * process-global su_port/tport callbacks into libsofia-sip.  A failed later
 * load step would otherwise make FreeSWITCH dlclose the module while
 * libsofia-sip still holds pointers into it. */
#ifndef SIPU_TEST_STANDALONE
static int swu_pin_module(void)
{
	static void *pin_handle;
	Dl_info info;
	void *addr;
	if (pin_handle) return 1;
	addr = __extension__ (void *) (uintptr_t) &swu_pin_module;
	if (!dladdr(addr, &info) || !info.dli_fname) return 0;
	pin_handle = dlopen(info.dli_fname, RTLD_NOW);
	if (!pin_handle) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: cannot pin module DSO %s; io_uring disabled\n", info.dli_fname);
		return 0;
	}
	return 1;
}
#endif

SWITCH_DECLARE(void) switch_sofia_io_uring_port_install(void)
{
	static int installed = 0;
	const char *env;
	const char *packet;
	if (installed) return;
	env = getenv("FS_SIP_IO_URING");
	if (env && *env) {
		int enabled = 0;
		if (swu_parse_io_uring_toggle(env, &enabled)) {
			if (!enabled) {
				return;
			}
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "sofia: invalid FS_SIP_IO_URING value \"%s\"; disabling io_uring su_port\n", env);
			return;
		}
	}
#ifndef SIPU_TEST_STANDALONE
	if (!swu_pin_module()) {
		switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
						  "sofia: refusing io_uring without a pinned module DSO; using legacy su_port\n");
		return;
	}
#endif
	su_port_prefer(swu_port_create, swu_clone_start);
	installed = 1;
	g_io_uring_port_installed = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "sofia: io_uring su_port installed\n");
	packet = getenv("FS_SIP_IO_URING_PACKET");
	if (packet && *packet) {
		int enabled = 0;
		if (swu_parse_io_uring_toggle(packet, &enabled)) {
			sipu_tport_install(enabled);
		} else {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_WARNING,
							  "sofia: invalid FS_SIP_IO_URING_PACKET value \"%s\"; packet io_uring disabled\n", packet);
			sipu_tport_install(0);
		}
	} else {
		sipu_tport_install(0);
	}
}

int switch_sofia_io_uring_can_unload(void)
{
	/* su_port_prefer() stores a callback into this module for the lifetime of
	 * libsofia-sip, and registered replacement vtables also point here. */
	return !g_io_uring_port_installed && !sipu_tport_is_installed();
}

int switch_sofia_io_uring_stats(char *buf, size_t len)
{
	int n = sipu_tport_format_stats(buf, len);
	if (n < 0) return n;
	if ((size_t) n < len) {
		int n2 = snprintf(buf + n, len - (size_t) n,
						  "su_port async: submitted=%llu completed=%llu cancelled=%llu cancel_pending=%llu cancel_sqe=%llu pending=%llu wakeups=%llu\n",
						  (unsigned long long) __atomic_load_n(&g_swu_stats.async_submitted, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.async_completed, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.async_cancelled, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.cancel_pending, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.cancel_sqe, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.pending_enqueued, __ATOMIC_RELAXED),
						  (unsigned long long) __atomic_load_n(&g_swu_stats.wakeups, __ATOMIC_RELAXED));
		if (n2 > 0) n += n2;
	}
	return n;
}

#else /* !__linux__ */

int switch_sofia_io_uring_can_unload(void)
{
	return 1;
}

SWITCH_DECLARE(void) switch_sofia_io_uring_port_install(void)
{
}

int switch_sofia_io_uring_stats(char *buf, size_t len)
{
	(void) buf; (void) len;
	return -1;
}

#endif
