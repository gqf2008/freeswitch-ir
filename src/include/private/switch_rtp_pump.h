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
 * switch_rtp_pump.h -- RTP socket I/O pump (private API)
 *
 * This header is private to libfreeswitch and is not installed. The pump moves
 * the recvfrom() of an RTP/RTCP socket pair out of the session thread into a
 * small set of pollset threads; each attached entry is a single-producer /
 * single-consumer ring drained by the owning session thread.
 */

#ifndef SWITCH_RTP_PUMP_H
#define SWITCH_RTP_PUMP_H

#include <switch.h>

#if defined(__GNUC__) || defined(__clang__)
#define SWITCH_RTP_PUMP_HIDDEN __attribute__((visibility("hidden")))
#else
#define SWITCH_RTP_PUMP_HIDDEN
#endif

#ifndef WIN32
#include <sys/types.h>
#include <sys/socket.h>
#endif

SWITCH_BEGIN_EXTERN_C

typedef struct switch_rtp_pump_entry_s switch_rtp_pump_entry_t;

typedef struct {
	uint64_t packets;
	uint64_t packets_rtcp;
	uint64_t drops;
	uint64_t wakeups;
	uint32_t max_depth;
} switch_rtp_pump_entry_stats_t;

/*!
  \brief Start the pump. threads <= 0 leaves the pump disabled.
  \param pool unused; the pump owns its own memory (kept for API stability)
  \param threads number of pollset lanes (one pollset + one thread per lane)
  \param slots per-entry ring depth, defaults to 16 when <= 0
  \return SWITCH_STATUS_SUCCESS when started or when disabled, error otherwise
*/
SWITCH_RTP_PUMP_HIDDEN switch_status_t switch_rtp_pump_global_init(switch_memory_pool_t *pool, int threads, int slots);

/*!
  \brief Stop the pump, wake every lane via its self-pipe and join all threads.
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_global_shutdown(void);

/*!
  \brief Attach an RTP/RTCP socket pair to a pump lane (lane = rtp_fd % threads).
  \param entry the new entry, set on success
  \param rtp_fd RTP input socket descriptor owned by the caller
  \param rtcp_fd RTCP input socket descriptor, or -1
  \param rtp_out_fd RTP output socket descriptor, or -1 to reuse rtp_fd
  \param rtcp_out_fd RTCP output socket descriptor, or -1 to reuse rtcp_fd
  \return SWITCH_STATUS_SUCCESS on success, SWITCH_STATUS_FALSE if the pump is disabled
*/
SWITCH_RTP_PUMP_HIDDEN switch_status_t switch_rtp_pump_attach(switch_rtp_pump_entry_t **entry, int rtp_fd, int rtcp_fd,
									   int rtp_out_fd, int rtcp_out_fd);

/*!
  \brief Detach and free an entry. Safe while the lane is blocked in poll.
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_detach(switch_rtp_pump_entry_t **entry);

/*!
  \brief Pop one datagram from the entry ring.
  \param len in: capacity of buf, out: datagram length
  \param timeout_us 0 = non-blocking, < 0 = block forever, > 0 = timed wait
  \return SWITCH_STATUS_SUCCESS when a datagram was returned,
          SWITCH_STATUS_TIMEOUT when the ring stayed empty, SWITCH_STATUS_FALSE when detached
*/
SWITCH_RTP_PUMP_HIDDEN switch_status_t switch_rtp_pump_pop(switch_rtp_pump_entry_t *entry, void *buf, size_t *len,
													struct sockaddr_storage *src, int *is_rtcp,
													switch_interval_time_t timeout_us);

/*!
  \brief Peek the type of the next queued datagram without consuming it.
  \return SWITCH_STATUS_SUCCESS when a datagram is queued (is_rtcp set),
          SWITCH_STATUS_TIMEOUT when the ring is empty.
*/
SWITCH_RTP_PUMP_HIDDEN switch_status_t switch_rtp_pump_peek(switch_rtp_pump_entry_t *entry, int *is_rtcp);

/*!
  \brief Take a consumer reference so detach() waits for in-flight pop() calls.
  \note pop()/peek() require a held reference; detach() must not free an entry
        while a consumer is inside those calls.
  \return non-zero on success, 0 when the entry is already detached.
*/
SWITCH_RTP_PUMP_HIDDEN int switch_rtp_pump_hold(switch_rtp_pump_entry_t *entry);

/*!
  \brief Drop a consumer reference taken with switch_rtp_pump_hold().
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_release(switch_rtp_pump_entry_t *entry);

/*!
  \brief Wake a consumer blocked in pop() without producing a datagram.
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_wake(switch_rtp_pump_entry_t *entry);

/*!
  \brief Queue an already-built datagram for the pump lane to sendto().
  \param entry attached entry (caller holds a reference)
  \param dst raw destination address
  \param is_rtcp non-zero to send on the RTCP socket
  \return SWITCH_STATUS_SUCCESS when queued, FALSE when full/detached
*/
SWITCH_RTP_PUMP_HIDDEN switch_status_t switch_rtp_pump_tx_push(switch_rtp_pump_entry_t *entry, const void *data, size_t len,
														const struct sockaddr_storage *dst, int is_rtcp);

/*!
  \brief Read the TX counters of an entry (they are not reset).
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_get_tx_stats(switch_rtp_pump_entry_t *entry, uint64_t *packets, uint64_t *drops);

/*!
  \brief Copy the entry counters into out.
*/
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_pump_get_stats(switch_rtp_pump_entry_t *entry, switch_rtp_pump_entry_stats_t *out);

/*!
  \brief Whether the pump was started successfully.
*/
SWITCH_RTP_PUMP_HIDDEN int switch_rtp_pump_enabled(void);

SWITCH_END_EXTERN_C

#endif /* SWITCH_RTP_PUMP_H */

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
