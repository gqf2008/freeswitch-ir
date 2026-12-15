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
#include <switch.h>

#if defined(__linux__)

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <linux/io_uring.h>

#include <sofia-sip/su.h>
#include <sofia-sip/su_alloc.h>
#include <sofia-sip/su_wait.h>
#include <sofia-sip/su_types.h>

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
	uint64_t poll_ud;
	int poll_armed;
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
} swu_port_t;

#define SWU_CANCEL_UD (~(uint64_t)0)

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

static void swu_reg_cancel(swu_port_t *self, struct swu_reg *ser)
{
	struct io_uring_sqe *sqe;
	if (!ser || !ser->poll_armed) return;
	if (ser->poll_ud) {
		sqe = swu_ring_get_sqe(&self->ring);
		if (sqe) {
			sqe->opcode = IORING_OP_ASYNC_CANCEL;
			sqe->fd = -1;
			sqe->addr = ser->poll_ud;
			sqe->user_data = SWU_CANCEL_UD;
			swu_uring_sqe_zero_off_flags(sqe);
		}
	}
	ser->poll_armed = 0;
	ser->poll_ud = 0;
}

static int swu_reg_arm(swu_port_t *self, struct swu_reg *ser)
{
	struct io_uring_sqe *sqe;
	uint64_t ud;
	if (!ser || !ser->cb || ser->wait[0].fd < 0) return -1;
	sqe = swu_ring_get_sqe(&self->ring);
	if (!sqe) return -1;
	ud = ((uint64_t) (++self->poll_gen) << 32) | (uint32_t) ser->id;
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = ser->wait[0].fd;
	swu_uring_sqe_flags32(sqe, (uint32_t) (ser->wait[0].events & (POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP)));
	sqe->user_data = ud;
	ser->poll_ud = ud;
	ser->poll_armed = 1;
	return 0;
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
	ser->poll_ud = 0;
	ser->poll_armed = 0;
	self->indices[id] = ser;
	self->registers++;
	self->n_registrations++;
	if (swu_reg_arm(self, ser) != 0) {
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
	swu_reg_cancel(self, ser);
	if (destroy_wait) su_wait_destroy(&ser->wait[0]);
	ser->cb = NULL;
	ser->arg = NULL;
	ser->root = NULL;
	ser->poll_ud = 0;
	ser->poll_armed = 0;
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
	swu_reg_cancel(self, ser);
	ser->wait[0].events = (short) events;
	if (socket >= 0) ser->wait[0].fd = socket;
	return swu_reg_arm(self, ser);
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
	unsigned submit_n = self->ring.queued;
	unsigned sqh, head, tail, processed = 0;
	unsigned version = self->registers;
	unsigned flags = 0;
	unsigned min_complete = 0;
	long ret = 0;
	struct swu_ts ts;
	struct swu_getevents_arg arg;
	if (!self || self->ring.fd < 0) return -1;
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
		if (errno == ETIME || errno == EINTR) return 0;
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
		idx = (unsigned) (ud & 0xffffffffu);
		if (idx == 0 || idx > self->max_index) continue;
		ser = self->indices[idx];
		if (!ser || !ser->cb || ser->poll_ud != ud) continue;
		ser->poll_armed = 0;
		ser->poll_ud = 0;
		if (res == -ECANCELED) continue;
		events = res >= 0 ? (res & (POLLIN | POLLOUT | POLLPRI | POLLERR | POLLHUP | POLLNVAL)) : (POLLERR | POLLHUP);
		ser->wait[0].revents = (short) events;
		{
			su_root_magic_t *magic = ser->root ? su_root_magic(ser->root) : NULL;
			ser->cb(magic, ser->wait, ser->arg);
		}
		processed++;
		if (ser->cb && ser->poll_ud == 0) swu_reg_arm(self, ser);
		if (version != self->registers) break;
	}
	__atomic_store_n(self->ring.cq_head, head, __ATOMIC_RELEASE);
	if (self->ring.queued) swu_ring_submit(&self->ring);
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
	su_socket_port_deinit((su_port_t *) self);
	swu_ring_exit(&self->ring);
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
	su_base_port_step,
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
	if (swu_ring_init(&self->ring) != 0) {
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
	self->multishot = 1;
	self->size_indices = 64;
	self->indices = su_zalloc((su_home_t *) self, self->size_indices * sizeof(*self->indices));
	if (!self->indices ||
		su_home_destructor((su_home_t *) self, swu_port_deinit) < 0 ||
		su_socket_port_init((su_port_t *) self, &swu_vtable) < 0) {
		swu_ring_exit(&self->ring);
		su_home_unref((su_home_t *) self);
		return su_epoll_port_create();
	}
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

SWITCH_DECLARE(void) switch_sofia_io_uring_port_install(void)
{
	static int installed = 0;
	const char *env;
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
							  "sofia: invalid FS_SIP_IO_URING value \"%s\"; keeping default su_port selection\n", env);
		}
	}
	su_port_prefer(swu_port_create, swu_clone_start);
	installed = 1;
	switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_INFO, "sofia: io_uring su_port installed\n");
}

#else /* !__linux__ */

SWITCH_DECLARE(void) switch_sofia_io_uring_port_install(void)
{
}

#endif
