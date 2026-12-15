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
 * switch_media_plane.h -- event-loop media data plane public contract (phase 1)
 */
#ifndef SWITCH_MEDIA_PLANE_H
#define SWITCH_MEDIA_PLANE_H

#include <switch.h>

SWITCH_BEGIN_EXTERN_C

typedef struct switch_media_plane_config {
	int enabled;
	int threads;
	int max_legs_per_lane;
	int max_fds_per_lane;
	int batch;
	int max_events;
	int control_timeout_ms;
	int heartbeat_ms;
	int fault_timeout_ms;
	int coordinator_tick_ms;
	int key_ring;
	int normal_ring;
	int rtcp_ring_cap;
	int control_check_packets;
	int backend; /* 0=epoll/kqueue, 1=io_uring (Linux) */
} switch_media_plane_config_t;

typedef enum switch_media_plane_state {
	SMP_STATE_UNINIT = 0,
	SMP_STATE_RUNNING,
	SMP_STATE_DRAINING,
	SMP_STATE_STOPPED
} switch_media_plane_state_t;

SWITCH_DECLARE(void) switch_media_plane_config_init(switch_media_plane_config_t *cfg);
SWITCH_DECLARE(switch_status_t) switch_media_plane_start(const switch_media_plane_config_t *cfg);
SWITCH_DECLARE(void) switch_media_plane_stop(void);
SWITCH_DECLARE(switch_media_plane_state_t) switch_media_plane_get_state(void);
SWITCH_DECLARE(int) switch_media_plane_lane_count(void);
SWITCH_DECLARE(switch_bool_t) switch_media_plane_enabled(void);

typedef struct switch_media_plane_pair switch_media_plane_pair_t;

#define SWITCH_MEDIA_PLANE_RTCP_EVENT_MAX 2048

typedef struct switch_media_plane_rtcp_event {
	unsigned char data[SWITCH_MEDIA_PLANE_RTCP_EVENT_MAX];
	uint32_t len;
	uint32_t fresh;
	uint32_t rtp_ts;
	uint32_t addrlen;
	unsigned char src[128];
} switch_media_plane_rtcp_event_t;

SWITCH_DECLARE(switch_status_t) switch_media_plane_add_pair(const switch_rtp_media_plane_info_t *a,
															const switch_rtp_media_plane_info_t *b,
															uint32_t pair_token,
															switch_media_plane_pair_t **out_pair);
SWITCH_DECLARE(void) switch_media_plane_remove_pair(switch_media_plane_pair_t *pair);
SWITCH_DECLARE(switch_status_t) switch_media_plane_remove_pair_ex(switch_media_plane_pair_t *pair,
														  switch_rtp_media_plane_snapshot_t *a,
														  switch_rtp_media_plane_snapshot_t *b);
SWITCH_DECLARE(void) switch_media_plane_get_pair_snapshot(switch_media_plane_pair_t *pair,
													   switch_rtp_media_plane_snapshot_t *a,
													   switch_rtp_media_plane_snapshot_t *b);
/* Cheap fault publish check for coordinator polling: returns the OR of both
 * legs' published downgrade bits masked by mask without copying snapshots. */
SWITCH_DECLARE(uint32_t) switch_media_plane_pair_downgrade_bits(switch_media_plane_pair_t *pair, uint32_t mask);
SWITCH_DECLARE(uint64_t) switch_media_plane_now_ns(void);
/* Refcounted leg handle: acquire before pair removal; the handle stays valid
 * after remove_pair until switch_media_plane_leg_release(). */
SWITCH_DECLARE(void *) switch_media_plane_pair_acquire_leg(switch_media_plane_pair_t *pair, int leg);
SWITCH_DECLARE(void) switch_media_plane_leg_release(void *leg_handle);
/* FIFO pop of one RTCP event; returns SWITCH_STATUS_SUCCESS or
 * SWITCH_STATUS_TIMEOUT when the ring is empty. `fresh` is 1 for every
 * queued SR/RR datagram event (SDES/BYE/APP/FB-only are not queued). */
SWITCH_DECLARE(switch_status_t) switch_media_plane_leg_pop_rtcp(void *leg_handle,
														switch_media_plane_rtcp_event_t *out);
SWITCH_DECLARE(uint32_t) switch_media_plane_leg_discard_rtcp(void *leg_handle);
SWITCH_DECLARE(switch_status_t) switch_media_plane_leg_snapshot(void *leg_handle,
														switch_rtp_media_plane_snapshot_t *out);
SWITCH_DECLARE(uint32_t) switch_media_plane_active_pairs(void);

typedef struct switch_media_plane_totals {
	uint64_t rx_rtp_valid;
	uint64_t tx_rtp_attempt;
	uint64_t tx_rtp_success;
	uint64_t tx_rtp_drop;
} switch_media_plane_totals_t;

SWITCH_DECLARE(void) switch_media_plane_get_totals(switch_media_plane_totals_t *totals);

SWITCH_END_EXTERN_C

#endif /* SWITCH_MEDIA_PLANE_H */

/* For Emacs:
 * Local Variables:
 * mode:c
 * indent-tabs-mode:t
 * tab-width:4
 * c-basic-offset:4
 * End:
 * For VIM:
 * vim:set softtabstop=4 shiftwidth=4 tabstop=4:et:
 */
