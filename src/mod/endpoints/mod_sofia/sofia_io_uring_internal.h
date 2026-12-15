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
 * sofia_io_uring_internal.h -- private glue between the io_uring su_port and
 * the sofia-sip tport packet I/O shim (Linux only).
 */
#ifndef MOD_SOFIA_IO_URING_INTERNAL_H
#define MOD_SOFIA_IO_URING_INTERNAL_H

#if defined(__linux__)

#include <switch.h>
#include <stdint.h>
#include <linux/io_uring.h>
#include <sofia-sip/su_wait.h>

typedef void (*swu_async_done_f)(void *arg, int res);

/* Queue one io_uring SQE on the su_port's ring.  The caller must hold a
 * su_port/root reference for the whole submit/cancel call; the live-port
 * registry is a shutdown admission guard, not a substitute for that lease
 * (raw pointer identity alone cannot protect a caller that releases it).
 * The caller owns all memory referenced by sqe and must keep it alive until
 * either done() is invoked or the operation is cancelled and its completion
 * has been observed.  done() is called on the su_port thread with a
 * 0/positive result or -errno, except when su_port teardown exceeds its 2 s
 * drain deadline: remaining active operations are then abandoned with their
 * callbacks uninvoked, and callers must treat every SQE-referenced buffer as
 * permanently leaked. */
int swu_port_async_submit(su_port_t *port, const struct io_uring_sqe *sqe,
                          swu_async_done_f done, void *arg, uint64_t *token);

/* Request cancellation of an async operation by its token.  This only queues
 * the cancel; the original completion callback is still delivered. */
int swu_port_async_cancel(su_port_t *port, uint64_t token);

int swu_port_is_io_uring(su_port_t *port);

/* Packet-I/O hooks called by the su_port when a sofia-sip wait object is
 * registered, its event mask changes, or it is removed.  The event pointer is
 * the poll event mask the su_port is about to arm.  All tport shim entry
 * points and state mutations are owned by the su_port/Sofia root thread;
 * invoking tport send/receive/destroy concurrently from other threads is not
 * supported (the async submit/cancel API itself is cross-thread safe). */
int sipu_tport_on_port_register(su_port_t *port, void *arg, int fd, short *events);
void sipu_tport_on_port_deinit(su_port_t *port);
int sipu_tport_on_port_eventmask(su_port_t *port, void *arg, int fd, short *events);
void sipu_tport_on_port_deregister(void *arg, int fd);

/* Install/uninstall the UDP tport vtable shim.  install() is idempotent. */
void sipu_tport_install(int enabled);

/* True once the replacement UDP vtables have been registered with libsofia-sip. */
int sipu_tport_is_installed(void);

/* Human-readable counters for "sofia io_uring_stats". */
int sipu_tport_format_stats(char *buf, size_t buflen);

#endif /* __linux__ */

#endif /* MOD_SOFIA_IO_URING_INTERNAL_H */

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
