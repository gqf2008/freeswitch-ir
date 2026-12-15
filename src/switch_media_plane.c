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
 * switch_media_plane.c -- event-loop media data plane (v4.3 core primitives)
 */
#include <switch.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "private/switch_media_plane_pvt.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/uio.h>
#include <stddef.h>
#if defined(__linux__)
#include <sys/epoll.h>
#include <linux/io_uring.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
#include <sys/event.h>
#endif

typedef char smp_leg_hot_offset_check[(offsetof(smp_leg_t, hot) == 32) ? 1 : -1];
typedef char smp_leg_size_alignment_check[(sizeof(smp_leg_t) % 64 == 0) ? 1 : -1];

static _Atomic int g_plane_state = SMP_STATE_UNINIT;
static _Atomic int g_starting = 0;
static switch_media_plane_config_t g_plane_cfg;
static smp_lane_t g_lanes[SMP_MAX_LANES];
static uint32_t g_lanes_count = 0;
static _Atomic uint32_t g_pair_counter = 0;
static _Atomic uint32_t g_active_pairs = 0;

struct switch_media_plane_pair {
	smp_lane_t *lane;
	smp_leg_t *a;
	smp_leg_t *b;
	uint32_t token;
};

static int smp_snapshot_export_public(const smp_snapshot_t *s, switch_rtp_media_plane_snapshot_t *out);
static void smp_leg_disconnect(smp_leg_t *leg);
static void smp_leg_export_activity(smp_leg_t *leg, switch_rtp_media_plane_snapshot_t *out);
static void smp_leg_rtcp_rx_rtp(smp_leg_t *leg, uint32_t in_ssrc, uint32_t seq, uint32_t ts, uint64_t now_ns);
static void smp_leg_rtcp_parse_rx(smp_leg_t *leg, const unsigned char *data, uint32_t len);
static void smp_leg_rtcp_tick(smp_leg_t *leg, uint64_t now_ns);
static void smp_lane_rtcp_leg_add(smp_lane_t *lane, smp_leg_t *leg);
static void smp_lane_rtcp_leg_remove(smp_lane_t *lane, smp_leg_t *leg);
static void smp_lane_active_leg_add(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t i;
	if (!lane || !leg || !lane->active_legs) return;
	pthread_mutex_lock(&lane->active_legs_mutex);
	for (i = 0; i < lane->active_legs_n; i++) {
		if (lane->active_legs[i] == leg) {
			pthread_mutex_unlock(&lane->active_legs_mutex);
			return;
		}
	}
	if (lane->active_legs_n < SMP_MAX_SLOTS) {
		lane->active_legs[lane->active_legs_n++] = leg;
	}
	pthread_mutex_unlock(&lane->active_legs_mutex);
}

static void smp_lane_active_leg_remove(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t i;
	if (!lane || !leg || !lane->active_legs) return;
	pthread_mutex_lock(&lane->active_legs_mutex);
	for (i = 0; i < lane->active_legs_n; i++) {
		if (lane->active_legs[i] == leg) {
			lane->active_legs[i] = lane->active_legs[lane->active_legs_n - 1];
			lane->active_legs_n--;
			break;
		}
	}
	pthread_mutex_unlock(&lane->active_legs_mutex);
}

static void smp_lane_rtcp_tick_all(smp_lane_t *lane, uint64_t now_ns);
static void smp_leg_publish_pair(smp_leg_t *leg);
static void smp_leg_request_snapshot(smp_leg_t *leg);
#if defined(__linux__)
static void smp_lane_publish_requested(smp_lane_t *lane);
#endif

#if defined(__linux__)
static int smp_uring_setup_lane(smp_lane_t *lane);
static void *smp_lane_thread_uring(void *arg);
static void smp_uring_destroy_lane(smp_lane_t *lane);
static void smp_uring_finalize_leg(smp_lane_t *lane, smp_leg_t *leg);
#endif

static switch_status_t smp_add_pair_impl(const switch_rtp_media_plane_info_t *a,
										 const switch_rtp_media_plane_info_t *b,
										 uint32_t pair_token,
										 smp_wake_t *wake_a, smp_wake_t *wake_b,
										 switch_media_plane_pair_t **out_pair);
static pthread_mutex_t g_plane_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;

SWITCH_DECLARE(void) switch_media_plane_config_init(switch_media_plane_config_t *cfg)
{
	if (!cfg) return;
	memset(cfg, 0, sizeof(*cfg));
	cfg->enabled = 0;
	cfg->threads = 1;
	cfg->max_legs_per_lane = 1024;
	cfg->max_fds_per_lane = 2048;
	cfg->batch = 1;
	cfg->max_events = 256;
	cfg->control_timeout_ms = 50;
	cfg->heartbeat_ms = 10;
	cfg->fault_timeout_ms = 500;
	cfg->coordinator_tick_ms = 50;
	cfg->key_ring = 128;
	cfg->normal_ring = 256;
	cfg->rtcp_ring_cap = 4;
	cfg->control_check_packets = 64;
	cfg->backend = 0;
}

SWITCH_DECLARE(switch_status_t) switch_media_plane_start(const switch_media_plane_config_t *cfg)
{
	int expected;
	uint32_t i;
	if (!cfg) return SWITCH_STATUS_FALSE;
	if (cfg->threads < 1 || cfg->threads > SMP_MAX_LANES ||
		cfg->max_legs_per_lane < 1 || cfg->max_legs_per_lane > 8192 ||
		cfg->max_fds_per_lane < 1 || cfg->max_fds_per_lane > SMP_MAX_SLOTS ||
		cfg->batch < 1 || cfg->batch > 32 ||
		cfg->max_events < 64 || cfg->max_events > 1024 ||
		cfg->control_timeout_ms < 10 || cfg->control_timeout_ms > 200 ||
		cfg->heartbeat_ms < 1 || cfg->heartbeat_ms > 500 ||
		cfg->fault_timeout_ms < 100 || cfg->fault_timeout_ms > 5000 ||
		cfg->key_ring < 64 || cfg->key_ring > 256 ||
		cfg->normal_ring < 16 || cfg->normal_ring > 4096 ||
		cfg->rtcp_ring_cap < 1 || cfg->rtcp_ring_cap > 8 ||
		cfg->control_check_packets < 1 || cfg->control_check_packets > 4096 ||
		cfg->coordinator_tick_ms < 10 || cfg->coordinator_tick_ms > 500) {
		return SWITCH_STATUS_FALSE;
	}
	{
		int starting = 0;
		if (!atomic_compare_exchange_strong(&g_starting, &starting, 1)) return SWITCH_STATUS_FALSE;
		expected = (int) atomic_load(&g_plane_state);
		if (expected != SMP_STATE_UNINIT && expected != SMP_STATE_STOPPED) {
			atomic_store(&g_starting, 0);
			return SWITCH_STATUS_FALSE;
		}
	}
	g_plane_cfg = *cfg;
	g_lanes_count = (uint32_t) cfg->threads;
	for (i = 0; i < g_lanes_count; i++) {
		if (smp_lane_init(&g_lanes[i], i, (uint32_t) cfg->max_events) != SWITCH_STATUS_SUCCESS) {
			uint32_t j;
			for (j = 0; j < i; j++) smp_lane_destroy(&g_lanes[j]);
			g_lanes_count = 0;
			atomic_store(&g_starting, 0);
			return SWITCH_STATUS_GENERR;
		}
	}
	for (i = 0; i < g_lanes_count; i++) {
		if (smp_lane_start(&g_lanes[i]) != SWITCH_STATUS_SUCCESS) {
			uint32_t j;
			for (j = 0; j <= i; j++) smp_lane_destroy(&g_lanes[j]);
			g_lanes_count = 0;
			atomic_store(&g_starting, 0);
			return SWITCH_STATUS_GENERR;
		}
	}
	atomic_store_explicit(&g_plane_state, SMP_STATE_RUNNING, memory_order_release);
	atomic_store(&g_starting, 0);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) switch_media_plane_stop(void)
{
	uint32_t i;
	int expected = SMP_STATE_RUNNING;
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	if (!atomic_compare_exchange_strong(&g_plane_state, &expected, SMP_STATE_DRAINING)) {
		pthread_mutex_unlock(&g_plane_lifecycle_mutex);
		return;
	}
	for (i = 0; i < g_lanes_count; i++) {
		smp_lane_stop(&g_lanes[i]);
	}
	for (i = 0; i < g_lanes_count; i++) {
		smp_lane_destroy(&g_lanes[i]);
	}
	g_lanes_count = 0;
	atomic_store(&g_plane_state, SMP_STATE_STOPPED);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
}

SWITCH_DECLARE(switch_media_plane_state_t) switch_media_plane_get_state(void)
{
	return (switch_media_plane_state_t) atomic_load(&g_plane_state);
}

SWITCH_DECLARE(int) switch_media_plane_lane_count(void)
{
	if (atomic_load(&g_plane_state) != SMP_STATE_RUNNING) return 0;
	return g_plane_cfg.threads;
}

SWITCH_DECLARE(switch_bool_t) switch_media_plane_enabled(void)
{
	return atomic_load(&g_plane_state) == SMP_STATE_RUNNING ? SWITCH_TRUE : SWITCH_FALSE;
}

SWITCH_DECLARE(uint32_t) switch_media_plane_active_pairs(void)
{
	return atomic_load_explicit(&g_active_pairs, memory_order_acquire);
}

SWITCH_DECLARE(void) switch_media_plane_get_totals(switch_media_plane_totals_t *totals)
{
	int i;
	if (!totals) return;
	memset(totals, 0, sizeof(*totals));
	if (g_lanes_count <= 0) return;
	for (i = 0; i < g_lanes_count && i < SMP_MAX_LANES; i++) {
		uint64_t success, drop, attempt;
		totals->rx_rtp_valid += atomic_load_explicit(&g_lanes[i].pub_rx_valid, memory_order_relaxed);
		/* Read completion counters before attempt so a sampled snapshot keeps
		 * success + drop <= attempt despite concurrent publication. */
		success = atomic_load_explicit(&g_lanes[i].pub_tx_success, memory_order_relaxed);
		drop = atomic_load_explicit(&g_lanes[i].pub_tx_drop, memory_order_relaxed);
		attempt = atomic_load_explicit(&g_lanes[i].pub_tx_attempt, memory_order_relaxed);
		totals->tx_rtp_success += success;
		totals->tx_rtp_drop += drop;
		totals->tx_rtp_attempt += attempt;
	}
}

static switch_status_t smp_add_pair_impl(const switch_rtp_media_plane_info_t *a,
										 const switch_rtp_media_plane_info_t *b,
										 uint32_t pair_token,
										 smp_wake_t *wake_a, smp_wake_t *wake_b,
										 switch_media_plane_pair_t **out_pair)
{
	smp_leg_t *la, *lb;
	switch_media_plane_pair_t *pair;
	uint32_t idx;
	if (!out_pair || !a || !b) return SWITCH_STATUS_FALSE;
	if (atomic_load(&g_plane_state) != SMP_STATE_RUNNING || g_lanes_count == 0) return SWITCH_STATUS_FALSE;
	if (a->fd < 0 || b->fd < 0 || a->fd == b->fd) return SWITCH_STATUS_FALSE;
	if (!((a->payload_type == 0 || a->payload_type == 8) && a->payload_type == b->payload_type &&
		  a->frame_len == 160 && b->frame_len == 160)) return SWITCH_STATUS_FALSE;
	if (a->peer_addr_len <= 0 || b->peer_addr_len <= 0 ||
		a->peer_addr_len > (int) sizeof(struct sockaddr_storage) ||
		b->peer_addr_len > (int) sizeof(struct sockaddr_storage)) return SWITCH_STATUS_FALSE;
	if ((a->rtcp_enabled && (a->rtcp_fd < 0 || a->rtcp_fd == a->fd ||
		 a->rtcp_peer_addr_len <= 0 ||
		 a->rtcp_peer_addr_len > (int) sizeof(a->rtcp_peer_addr) ||
		 a->rtcp_peer_addr_len > (int) sizeof(struct sockaddr_storage))) ||
		(b->rtcp_enabled && (b->rtcp_fd < 0 || b->rtcp_fd == b->fd ||
		 b->rtcp_peer_addr_len <= 0 ||
		 b->rtcp_peer_addr_len > (int) sizeof(b->rtcp_peer_addr) ||
		 b->rtcp_peer_addr_len > (int) sizeof(struct sockaddr_storage)))) return SWITCH_STATUS_FALSE;
	if ((a->rtcp_enabled &&
		 ((const struct sockaddr *) a->peer_addr)->sa_family != ((const struct sockaddr *) a->rtcp_peer_addr)->sa_family) ||
		(b->rtcp_enabled &&
		 ((const struct sockaddr *) b->peer_addr)->sa_family != ((const struct sockaddr *) b->rtcp_peer_addr)->sa_family)) {
		return SWITCH_STATUS_FALSE;
	}
	if (a->rtcp_enabled && b->rtcp_enabled) {
		if (a->rtcp_fd == b->rtcp_fd || a->rtcp_fd == b->fd || b->rtcp_fd == a->fd) {
			return SWITCH_STATUS_FALSE;
		}
	} else if (a->rtcp_enabled) {
		if (a->rtcp_fd == b->fd) return SWITCH_STATUS_FALSE;
	} else if (b->rtcp_enabled) {
		if (b->rtcp_fd == a->fd) return SWITCH_STATUS_FALSE;
	}
	/* Assign pairs to lanes in small contiguous chunks so a lane's legs stay
	 * packed in the leg pool (better TLB/cache locality) while remaining
	 * balanced across lanes over time. */
	idx = (atomic_fetch_add_explicit(&g_pair_counter, 1, memory_order_relaxed) / 32u) % g_lanes_count;
	la = smp_leg_create(a->fd, pair_token, a->rtcp_enabled ? (uint32_t) g_plane_cfg.rtcp_ring_cap : 0);
	lb = smp_leg_create(b->fd, pair_token, b->rtcp_enabled ? (uint32_t) g_plane_cfg.rtcp_ring_cap : 0);
	if (!la || !lb) {
		if (la) smp_leg_release(la);
		if (lb) smp_leg_release(lb);
		return SWITCH_STATUS_GENERR;
	}
	smp_leg_configure(la, (const struct sockaddr *) a->peer_addr, (socklen_t) a->peer_addr_len,
					  a->rtcp_enabled ? (const struct sockaddr *) a->rtcp_peer_addr : NULL,
					  a->rtcp_enabled ? (socklen_t) a->rtcp_peer_addr_len : 0,
					  a->ssrc, a->seq, a->last_write_ts, a->payload_type, a->frame_len);
	smp_leg_configure(lb, (const struct sockaddr *) b->peer_addr, (socklen_t) b->peer_addr_len,
					  b->rtcp_enabled ? (const struct sockaddr *) b->rtcp_peer_addr : NULL,
					  b->rtcp_enabled ? (socklen_t) b->rtcp_peer_addr_len : 0,
					  b->ssrc, b->seq, b->last_write_ts, b->payload_type, b->frame_len);
	if (a->rtcp_enabled && a->rtcp_fd >= 0) smp_leg_set_rtcp_fd(la, a->rtcp_fd);
	if (b->rtcp_enabled && b->rtcp_fd >= 0) smp_leg_set_rtcp_fd(lb, b->rtcp_fd);
	smp_leg_seed_activity(la, a->last_media_us, a->media_timeout);
	smp_leg_seed_activity(lb, b->last_media_us, b->media_timeout);
	smp_leg_seed_rtcp(la, a);
	smp_leg_seed_rtcp(lb, b);
	/* Install wake handles before legs become visible to the lane thread. */
	if (wake_a) smp_leg_set_wake(la, wake_a);
	if (wake_b) smp_leg_set_wake(lb, wake_b);
	pair = calloc(1, sizeof(*pair));
	if (!pair) {
		smp_leg_release(la);
		smp_leg_release(lb);
		return SWITCH_STATUS_GENERR;
	}
	if (smp_lane_add_pair(&g_lanes[idx], la, lb) != SWITCH_STATUS_SUCCESS) {
		free(pair);
		smp_leg_release(la);
		smp_leg_release(lb);
		return SWITCH_STATUS_GENERR;
	}
	pair->lane = &g_lanes[idx];
	pair->a = la;
	pair->b = lb;
	pair->token = pair_token;
	atomic_fetch_add_explicit(&g_active_pairs, 1, memory_order_release);
	*out_pair = pair;
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(switch_status_t) switch_media_plane_add_pair(const switch_rtp_media_plane_info_t *a,
															const switch_rtp_media_plane_info_t *b,
															uint32_t pair_token,
															switch_media_plane_pair_t **out_pair)
{
	switch_status_t st;
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	st = smp_add_pair_impl(a, b, pair_token, NULL, NULL, out_pair);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
	return st;
}

switch_status_t switch_media_plane_add_pair_wake(const switch_rtp_media_plane_info_t *a,
												 const switch_rtp_media_plane_info_t *b,
												 uint32_t pair_token,
												 smp_wake_t *wake_a, smp_wake_t *wake_b,
												 switch_media_plane_pair_t **out_pair)
{
	switch_status_t st;
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	st = smp_add_pair_impl(a, b, pair_token, wake_a, wake_b, out_pair);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
	return st;
}

static void smp_reap_dead_leg(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t slots[2];
	int si;
	int claimed = 0;
	if (!lane || !leg) return;
	if (atomic_load_explicit(&leg->state, memory_order_acquire) == SMP_LEG_REMOVED) return;
	slots[0] = leg->rtp_slot;
	slots[1] = leg->rtcp_slot;
	for (si = 0; si < 2; si++) {
		uint32_t sl = slots[si];
		if (sl > 0 && sl < SMP_MAX_SLOTS) {
			smp_slot_entry_t *se = &lane->slots[sl];
			smp_leg_t *old;
			atomic_store_explicit(&se->state, SMP_SLOT_RETIRED, memory_order_release);
			old = __atomic_exchange_n(&lane->legs[sl], (smp_leg_t *) NULL, __ATOMIC_ACQ_REL);
			if (si == 0 && old == leg) claimed = 1;
			atomic_store_explicit(&se->state, SMP_SLOT_FREE, memory_order_release);
		}
	}
	if (!claimed) return;
	atomic_store_explicit(&leg->state, SMP_LEG_REMOVED, memory_order_release);
	smp_lane_active_leg_remove(lane, leg);
	smp_lane_rtcp_leg_remove(lane, leg);
	smp_leg_release(leg); /* lane active reference */
	if (leg->uring_op_ref) {
		leg->uring_op_ref = 0;
		smp_leg_release(leg);
	}
}

#if defined(__linux__)
static void smp_lane_purge_remove_q(smp_lane_t *lane, smp_leg_t *leg)
{
	int i;
	if (!lane || !leg) return;
	pthread_mutex_lock(&lane->remove_mutex);
	for (i = 0; i < lane->remove_q_n; ) {
		if (lane->remove_q[i] == leg) {
			smp_leg_t *drop = lane->remove_q[i];
			lane->remove_q[i] = lane->remove_q[lane->remove_q_n - 1];
			lane->remove_q_n--;
			if (drop) smp_leg_release(drop);
		} else {
			i++;
		}
	}
	pthread_mutex_unlock(&lane->remove_mutex);
}
#endif

static switch_status_t smp_remove_pair_impl(switch_media_plane_pair_t *pair,
											switch_rtp_media_plane_snapshot_t *sa,
											switch_rtp_media_plane_snapshot_t *sb)
{
	int tries;
	smp_lane_t *lane;
	int removed_a = 0, removed_b = 0;
	switch_status_t status = SWITCH_STATUS_TIMEOUT;
	if (sa) memset(sa, 0, sizeof(*sa));
	if (sb) memset(sb, 0, sizeof(*sb));
	if (!pair) return SWITCH_STATUS_FALSE;
	lane = pair->lane;
	atomic_store_explicit(&pair->a->state, SMP_LEG_REMOVING, memory_order_release);
	atomic_store_explicit(&pair->b->state, SMP_LEG_REMOVING, memory_order_release);
	{
		int enqueued = 0;
		for (tries = 0; !enqueued; tries++) {
			pthread_mutex_lock(&lane->remove_mutex);
			if (lane->remove_q_n + 2 <= SMP_MAX_SLOTS) {
				smp_leg_ref(pair->a);
				smp_leg_ref(pair->b);
				lane->remove_q[lane->remove_q_n++] = pair->a;
				lane->remove_q[lane->remove_q_n++] = pair->b;
				enqueued = 1;
			}
			pthread_mutex_unlock(&lane->remove_mutex);
			if (!enqueued) {
				if (atomic_load_explicit(&lane->thread_exited, memory_order_acquire)) {
					status = SWITCH_STATUS_GENERR;
					break;
				}
				smp_lane_wake(lane);
				usleep(1000);
			}
		}
		if (enqueued) {
			atomic_store_explicit(&lane->remove_pending, 1, memory_order_release);
		}
	}
	smp_lane_wake(lane);
	if (status != SWITCH_STATUS_GENERR) {
		for (tries = 0; ; tries++) {
			if (atomic_load_explicit(&pair->a->state, memory_order_acquire) == SMP_LEG_REMOVED &&
				atomic_load_explicit(&pair->b->state, memory_order_acquire) == SMP_LEG_REMOVED) break;
			if (atomic_load_explicit(&lane->thread_exited, memory_order_acquire)) {
				if (lane->backend == 0) {
					smp_reap_dead_leg(lane, pair->a);
					smp_reap_dead_leg(lane, pair->b);
				} else {
#if defined(__linux__)
					smp_uring_finalize_leg(lane, pair->a);
					smp_uring_finalize_leg(lane, pair->b);
					smp_lane_purge_remove_q(lane, pair->a);
					smp_lane_purge_remove_q(lane, pair->b);
#else
					status = SWITCH_STATUS_TIMEOUT;
#endif
				}
				break;
			}
			if ((tries % 50) == 0) smp_lane_wake(lane);
			usleep(1000);
		}
	}
	if (lane->backend == 1 && atomic_load_explicit(&lane->thread_exited, memory_order_acquire)) {
		if (atomic_load_explicit(&pair->a->state, memory_order_acquire) != SMP_LEG_REMOVED) {
#if defined(__linux__)
			smp_uring_finalize_leg(lane, pair->a);
			smp_lane_purge_remove_q(lane, pair->a);
#endif
		}
		if (atomic_load_explicit(&pair->b->state, memory_order_acquire) != SMP_LEG_REMOVED) {
#if defined(__linux__)
			smp_uring_finalize_leg(lane, pair->b);
			smp_lane_purge_remove_q(lane, pair->b);
#endif
		}
	}
	removed_a = atomic_load_explicit(&pair->a->state, memory_order_acquire) == SMP_LEG_REMOVED;
	removed_b = atomic_load_explicit(&pair->b->state, memory_order_acquire) == SMP_LEG_REMOVED;
	if (removed_a && removed_b) status = SWITCH_STATUS_SUCCESS;
	if (removed_a) smp_leg_publish(pair->a);
	if (removed_b) smp_leg_publish(pair->b);
	if (removed_a) smp_leg_rtcp_publish(pair->a);
	if (removed_b) smp_leg_rtcp_publish(pair->b);
	if (sa && removed_a) {
		smp_snapshot_export_public(&pair->a->snap, sa);
		smp_leg_export_activity(pair->a, sa);
		sa->media_timeout = atomic_load_explicit(&pair->a->media_timeout, memory_order_relaxed);
		(void) smp_leg_export_rtcp(pair->a, sa);
	}
	if (sb && removed_b) {
		smp_snapshot_export_public(&pair->b->snap, sb);
		smp_leg_export_activity(pair->b, sb);
		sb->media_timeout = atomic_load_explicit(&pair->b->media_timeout, memory_order_relaxed);
		(void) smp_leg_export_rtcp(pair->b, sb);
	}
	if (removed_a) smp_leg_disconnect(pair->a);
	if (removed_b) smp_leg_disconnect(pair->b);
	smp_leg_release(pair->a);
	smp_leg_release(pair->b);
	atomic_fetch_sub_explicit(&g_active_pairs, 1, memory_order_acq_rel);
	free(pair);
	return status;
}

SWITCH_DECLARE(void) switch_media_plane_remove_pair(switch_media_plane_pair_t *pair)
{
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	(void) smp_remove_pair_impl(pair, NULL, NULL);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
}

SWITCH_DECLARE(switch_status_t) switch_media_plane_remove_pair_ex(switch_media_plane_pair_t *pair,
														  switch_rtp_media_plane_snapshot_t *a,
														  switch_rtp_media_plane_snapshot_t *b)
{
	switch_status_t st;
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	st = smp_remove_pair_impl(pair, a, b);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
	return st;
}

SWITCH_DECLARE(void) switch_media_plane_get_pair_snapshot(switch_media_plane_pair_t *pair,
													   switch_rtp_media_plane_snapshot_t *a,
													   switch_rtp_media_plane_snapshot_t *b)
{
	if (!pair) {
		if (a) memset(a, 0, sizeof(*a));
		if (b) memset(b, 0, sizeof(*b));
		return;
	}
	if (a) {
		memset(a, 0, sizeof(*a));
		smp_leg_request_snapshot(pair->a);
		if (smp_snapshot_export_public(&pair->a->snap, a)) {
			smp_leg_export_activity(pair->a, a);
			a->media_timeout = atomic_load_explicit(&pair->a->media_timeout, memory_order_relaxed);
			(void) smp_leg_export_rtcp(pair->a, a);
		}
	}
	if (b) {
		memset(b, 0, sizeof(*b));
		smp_leg_request_snapshot(pair->b);
		if (smp_snapshot_export_public(&pair->b->snap, b)) {
			smp_leg_export_activity(pair->b, b);
			b->media_timeout = atomic_load_explicit(&pair->b->media_timeout, memory_order_relaxed);
			(void) smp_leg_export_rtcp(pair->b, b);
		}
	}
}

SWITCH_DECLARE(uint32_t) switch_media_plane_pair_downgrade_bits(switch_media_plane_pair_t *pair, uint32_t mask)
{
	uint32_t bits = 0;
	if (!pair) return 0;
	if (pair->a) bits |= atomic_load_explicit(&pair->a->snap.downgrade_reason, memory_order_relaxed);
	if (pair->b) bits |= atomic_load_explicit(&pair->b->snap.downgrade_reason, memory_order_relaxed);
	return bits & mask;
}

SWITCH_DECLARE(void *) switch_media_plane_pair_acquire_leg(switch_media_plane_pair_t *pair, int leg)
{
	if (!pair || (leg != 0 && leg != 1)) return NULL;
	return (void *) smp_leg_ref(leg ? pair->b : pair->a);
}

SWITCH_DECLARE(void) switch_media_plane_leg_release(void *leg_handle)
{
	if (leg_handle) smp_leg_release((smp_leg_t *) leg_handle);
}

SWITCH_DECLARE(switch_status_t) switch_media_plane_leg_pop_rtcp(void *leg_handle,
														switch_media_plane_rtcp_event_t *out)
{
	smp_leg_t *leg = (smp_leg_t *) leg_handle;
	if (!leg || !out) return SWITCH_STATUS_FALSE;
	if (!smp_rtcp_ring_pop(&leg->rtcp_ring, out)) return SWITCH_STATUS_TIMEOUT;
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(uint32_t) switch_media_plane_leg_discard_rtcp(void *leg_handle)
{
	smp_leg_t *leg = (smp_leg_t *) leg_handle;
	smp_rtcp_event_t ev;
	uint32_t dropped = 0;
	if (!leg) return 0;
	while (smp_rtcp_ring_pop(&leg->rtcp_ring, &ev)) dropped++;
	if (dropped) {
		leg->hot.stale_event_drops += dropped;
		smp_leg_publish(leg);
	}
	return dropped;
}

SWITCH_DECLARE(switch_status_t) switch_media_plane_leg_snapshot(void *leg_handle,
														switch_rtp_media_plane_snapshot_t *out)
{
	smp_leg_t *leg = (smp_leg_t *) leg_handle;
	if (!leg || !out) return SWITCH_STATUS_FALSE;
	memset(out, 0, sizeof(*out));
	smp_leg_request_snapshot(leg);
	if (!smp_snapshot_export_public(&leg->snap, out)) return SWITCH_STATUS_FALSE;
	smp_leg_export_activity(leg, out);
	out->media_timeout = atomic_load_explicit(&leg->media_timeout, memory_order_relaxed);
	(void) smp_leg_export_rtcp(leg, out);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) switch_media_plane_leg_set_media_timeout(void *leg_handle, uint32_t ms)
{
	smp_leg_t *leg = (smp_leg_t *) leg_handle;
	if (!leg) return;
	atomic_store_explicit(&leg->media_timeout, ms, memory_order_release);
}

SWITCH_DECLARE(uint64_t) smp_now_mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

SWITCH_DECLARE(uint64_t) switch_media_plane_now_ns(void)
{
	return smp_now_mono_ns();
}

#if defined(__linux__)
static inline uint64_t smp_mono_ns_fast(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}
#endif

/* ---------------- wake object ---------------- */

SWITCH_DECLARE(smp_wake_t *) smp_wake_create(void)
{
	int fds[2];
	smp_wake_t *w;
	if (pipe(fds) != 0) return NULL;
	if (fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK) < 0 ||
		fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK) < 0) {
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) < 0 || fcntl(fds[1], F_SETFD, FD_CLOEXEC) < 0) {
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	atomic_init(&w->pending_bits, 0);
	atomic_init(&w->fault_bits, 0);
	atomic_init(&w->refcount, 1);
	w->wake_rd = fds[0];
	w->wake_wr = fds[1];
	return w;
}

SWITCH_DECLARE(smp_wake_t *) smp_wake_ref(smp_wake_t *w)
{
	if (w) atomic_fetch_add_explicit(&w->refcount, 1, memory_order_relaxed);
	return w;
}

SWITCH_DECLARE(void) smp_wake_release(smp_wake_t *w)
{
	if (!w) return;
	if (atomic_fetch_sub_explicit(&w->refcount, 1, memory_order_acq_rel) == 1) {
		if (w->wake_rd >= 0) close(w->wake_rd);
		if (w->wake_wr >= 0) close(w->wake_wr);
		free(w);
	}
}

SWITCH_DECLARE(void) smp_wake_signal(smp_wake_t *w, uint32_t pending, uint32_t fault)
{
	unsigned char b = 1;
	ssize_t n;
	if (!w) return;
	if (pending) atomic_fetch_or_explicit(&w->pending_bits, pending, memory_order_release);
	if (fault) atomic_fetch_or_explicit(&w->fault_bits, fault, memory_order_release);
	if (pending || fault) {
		do {
			n = write(w->wake_wr, &b, 1);
		} while (n < 0 && errno == EINTR);
		(void) n; /* EAGAIN means a wake byte is already pending */
	}
}

SWITCH_DECLARE(uint32_t) smp_wake_consume(smp_wake_t *w, uint32_t *faults)
{
	unsigned char buf[64];
	uint32_t pending;
	while (read(w->wake_rd, buf, sizeof(buf)) > 0) {
		/* drain wake pipe */
	}
	pending = atomic_exchange_explicit(&w->pending_bits, 0, memory_order_acq_rel);
	if (faults) *faults = atomic_load_explicit(&w->fault_bits, memory_order_acquire);
	return pending;
}

SWITCH_DECLARE(int) smp_wake_wait(smp_wake_t *w, int timeout_ms)
{
	struct pollfd pfd;
	int r;
	if (!w) return -1;
	pfd.fd = w->wake_rd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	r = poll(&pfd, 1, timeout_ms);
	if (r > 0 && (pfd.revents & POLLIN)) {
		unsigned char buf[64];
		while (read(w->wake_rd, buf, sizeof(buf)) > 0) {
		}
	}
	return r;
}

/* ---------------- Vyukov bounded MPSC ---------------- */

SWITCH_DECLARE(switch_status_t) smp_mpsc_init(smp_mpsc_ring_t *r, uint32_t cap)
{
	uint32_t i;
	if (!r || cap < 2 || (cap & (cap - 1)) != 0) return SWITCH_STATUS_FALSE;
	memset(r, 0, sizeof(*r));
	r->cap = cap;
	r->mask = cap - 1;
	r->slots = calloc(cap, sizeof(*r->slots));
	if (!r->slots) return SWITCH_STATUS_GENERR;
	for (i = 0; i < cap; i++) {
		atomic_init(&r->slots[i].seq, i);
	}
	atomic_init(&r->enqueue_pos, 0);
	atomic_init(&r->dequeue_pos, 0);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) smp_mpsc_destroy(smp_mpsc_ring_t *r)
{
	if (!r) return;
	free(__atomic_load_n(&r->slots, __ATOMIC_ACQUIRE));
	__atomic_store_n(&r->slots, NULL, __ATOMIC_RELEASE);
	r->cap = 0;
}

SWITCH_DECLARE(int) smp_mpsc_push(smp_mpsc_ring_t *r, const smp_cmd_t *cmd)
{
	uint32_t pos;
	uint64_t spins = 0;
	if (!r || !r->slots || !cmd) return 0;
	pos = atomic_load_explicit(&r->enqueue_pos, memory_order_relaxed);
	for (;;) {
		smp_ring_slot_t *slot = &r->slots[pos & r->mask];
		uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
		int32_t diff = (int32_t) (seq - pos);
		if (diff == 0) {
			if (atomic_compare_exchange_weak_explicit(&r->enqueue_pos, &pos, pos + 1,
													  memory_order_acq_rel, memory_order_relaxed)) {
				memcpy(&slot->cmd, cmd, sizeof(*cmd));
				atomic_store_explicit(&slot->seq, pos + 1, memory_order_release);
				return 1;
			}
			if (++spins > 64) return 0;
		} else if (diff < 0) {
			return 0; /* full */
		} else {
			pos = atomic_load_explicit(&r->enqueue_pos, memory_order_relaxed);
			if (++spins > 64) return 0;
		}
	}
}

SWITCH_DECLARE(int) smp_mpsc_pop(smp_mpsc_ring_t *r, smp_cmd_t *cmd)
{
	uint32_t pos;
	if (!r || !r->slots || !cmd) return 0;
	pos = atomic_load_explicit(&r->dequeue_pos, memory_order_relaxed);
	for (;;) {
		smp_ring_slot_t *slot = &r->slots[pos & r->mask];
		uint32_t seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
		if (seq != pos + 1) return 0;
		if (atomic_compare_exchange_weak_explicit(&r->dequeue_pos, &pos, pos + 1,
												  memory_order_acq_rel, memory_order_relaxed)) {
			memcpy(cmd, &slot->cmd, sizeof(*cmd));
			atomic_store_explicit(&slot->seq, pos + r->cap, memory_order_release);
			return 1;
		}
	}
}

/* ---------------- completion ---------------- */

SWITCH_DECLARE(smp_completion_t *) smp_completion_create(smp_wake_t *wake, uint64_t seq)
{
	smp_completion_t *c = calloc(1, sizeof(*c));
	if (!c) return NULL;
	atomic_init(&c->state, SMP_COMP_INIT);
	atomic_init(&c->refcount, 1);
	atomic_init(&c->result, 0);
	atomic_init(&c->seq, seq);
	atomic_init(&c->generation, 0);
	atomic_init(&c->coord_token, 0);
	c->wake = wake ? smp_wake_ref(wake) : NULL;
	return c;
}

SWITCH_DECLARE(smp_completion_t *) smp_completion_ref(smp_completion_t *c)
{
	if (c) atomic_fetch_add_explicit(&c->refcount, 1, memory_order_relaxed);
	return c;
}

SWITCH_DECLARE(void) smp_completion_release(smp_completion_t *c)
{
	if (!c) return;
	if (atomic_fetch_sub_explicit(&c->refcount, 1, memory_order_acq_rel) == 1) {
		if (c->wake) smp_wake_release(c->wake);
		free(c);
	}
}

SWITCH_DECLARE(int) smp_completion_enqueue(smp_completion_t *c)
{
	uint32_t expected = SMP_COMP_INIT;
	if (!c) return 0;
	if (!atomic_compare_exchange_strong_explicit(&c->state, &expected, SMP_COMP_ENQUEUED,
												 memory_order_acq_rel, memory_order_acquire)) return 0;
	smp_completion_ref(c); /* lane reference; released by finish */
	return 1;
}

SWITCH_DECLARE(int) smp_completion_try_run(smp_completion_t *c)
{
	uint32_t expected = SMP_COMP_ENQUEUED;
	if (!c) return 0;
	return atomic_compare_exchange_strong_explicit(&c->state, &expected, SMP_COMP_RUNNING,
												   memory_order_acq_rel, memory_order_acquire);
}

SWITCH_DECLARE(int) smp_completion_cancel(smp_completion_t *c)
{
	uint32_t expected = SMP_COMP_ENQUEUED;
	if (!c) return 0;
	if (!atomic_compare_exchange_strong_explicit(&c->state, &expected, SMP_COMP_CANCELLED,
												 memory_order_acq_rel, memory_order_acquire)) return 0;
	if (c->wake) smp_wake_signal(c->wake, SMP_PENDING_CONTROL, 0);
	smp_completion_release(c); /* lane reference will never be consumed */
	return 1;
}

SWITCH_DECLARE(void) smp_completion_finish(smp_completion_t *c, int result, int failed)
{
	if (!c) return;
	atomic_store_explicit(&c->result, result, memory_order_relaxed);
	atomic_store_explicit(&c->state, failed ? SMP_COMP_FAILED : SMP_COMP_DONE, memory_order_release);
	if (c->wake) smp_wake_signal(c->wake, SMP_PENDING_CONTROL, 0);
	smp_completion_release(c); /* release lane's reference */
}

/* ---------------- RTCP ring ---------------- */

SWITCH_DECLARE(switch_status_t) smp_rtcp_ring_init(smp_rtcp_ring_t *r, uint32_t cap)
{
	smp_rtcp_event_t *slots;
	if (!r || cap < 1 || cap > 8) return SWITCH_STATUS_FALSE;
	memset(r, 0, sizeof(*r));
	slots = calloc(cap, sizeof(*slots));
	if (!slots) return SWITCH_STATUS_MEMERR;
	r->cap = cap;
	r->slots = slots;
	atomic_init(&r->head, 0);
	atomic_init(&r->tail, 0);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) smp_rtcp_ring_destroy(smp_rtcp_ring_t *r)
{
	if (!r) return;
	free(r->slots);
	r->slots = NULL;
	r->cap = 0;
}

SWITCH_DECLARE(int) smp_rtcp_ring_push(smp_rtcp_ring_t *r, const smp_rtcp_event_t *ev)
{
	uint64_t h, t;
	if (!r || !r->slots || r->cap < 1 || !ev) return 0;
	h = atomic_load_explicit(&r->head, memory_order_relaxed);
	t = atomic_load_explicit(&r->tail, memory_order_acquire);
	if (h - t >= r->cap) return 0;
	memcpy(&r->slots[h % r->cap], ev, sizeof(*ev));
	atomic_store_explicit(&r->head, h + 1, memory_order_release);
	return 1;
}

SWITCH_DECLARE(int) smp_rtcp_ring_pop(smp_rtcp_ring_t *r, smp_rtcp_event_t *out)
{
	uint64_t h, t;
	smp_rtcp_event_t *slots;
	if (!r || !r->slots || !out) return 0;
	t = atomic_load_explicit(&r->tail, memory_order_relaxed);
	h = atomic_load_explicit(&r->head, memory_order_acquire);
	if (h == t) return 0;
	slots = r->slots;
	memcpy(out, &slots[t % r->cap], sizeof(*out));
	atomic_store_explicit(&r->tail, t + 1, memory_order_release);
	return 1;
}

/* ---------------- leg / snapshot / token ---------------- */

#if defined(__linux__)
#define SMP_LEG_POOL_CAP 16384
static smp_leg_t *g_leg_pool;
static uint32_t *g_leg_free;
static uint32_t g_leg_pool_cap;
static uint32_t g_leg_free_n;
static pthread_once_t g_leg_pool_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_leg_pool_mutex = PTHREAD_MUTEX_INITIALIZER;

static void smp_leg_pool_init_once(void)
{
	size_t bytes = (size_t) SMP_LEG_POOL_CAP * sizeof(smp_leg_t);
	size_t alloc_sz = bytes + (2u * 1024u * 1024u);
	void *raw = mmap(NULL, alloc_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uintptr_t aligned;
	if (raw == MAP_FAILED) return;
	aligned = ((uintptr_t) raw + (2u * 1024u * 1024u) - 1) & ~((uintptr_t) (2u * 1024u * 1024u) - 1);
	madvise((void *) aligned, bytes, MADV_HUGEPAGE);
	g_leg_free = malloc(SMP_LEG_POOL_CAP * sizeof(uint32_t));
	if (!g_leg_free) {
		munmap(raw, alloc_sz);
		return;
	}
	g_leg_pool = (smp_leg_t *) aligned;
	g_leg_pool_cap = SMP_LEG_POOL_CAP;
	{
		uint32_t i;
		for (i = 0; i < SMP_LEG_POOL_CAP; i++) g_leg_free[i] = SMP_LEG_POOL_CAP - 1 - i;
		g_leg_free_n = SMP_LEG_POOL_CAP;
	}
}

static smp_leg_t *smp_leg_pool_alloc(void)
{
	smp_leg_t *leg = NULL;
	pthread_once(&g_leg_pool_once, smp_leg_pool_init_once);
	pthread_mutex_lock(&g_leg_pool_mutex);
	if (g_leg_free_n > 0) {
		uint32_t idx = g_leg_free[--g_leg_free_n];
		leg = &g_leg_pool[idx];
	}
	pthread_mutex_unlock(&g_leg_pool_mutex);
	if (leg) {
		memset(leg, 0, sizeof(*leg));
		return leg;
	}
	{
		void *ptr = NULL;
		if (posix_memalign(&ptr, 64, sizeof(smp_leg_t)) != 0) return NULL;
		memset(ptr, 0, sizeof(smp_leg_t));
		return (smp_leg_t *) ptr;
	}
}

static void smp_leg_pool_free(smp_leg_t *leg)
{
	if (leg && g_leg_pool && leg >= g_leg_pool && leg < g_leg_pool + g_leg_pool_cap) {
		uint32_t idx = (uint32_t) (leg - g_leg_pool);
		pthread_mutex_lock(&g_leg_pool_mutex);
		if (g_leg_free_n < g_leg_pool_cap) g_leg_free[g_leg_free_n++] = idx;
		pthread_mutex_unlock(&g_leg_pool_mutex);
		return;
	}
	free(leg);
}
static smp_leg_t *smp_leg_alloc_storage(void) { return smp_leg_pool_alloc(); }
static void smp_leg_free_storage(smp_leg_t *leg) { smp_leg_pool_free(leg); }
#else
static smp_leg_t *smp_leg_alloc_storage(void)
{
	void *ptr = NULL;
	if (posix_memalign(&ptr, 64, sizeof(smp_leg_t)) != 0) return NULL;
	memset(ptr, 0, sizeof(smp_leg_t));
	return (smp_leg_t *) ptr;
}
static void smp_leg_free_storage(smp_leg_t *leg) { free(leg); }
#endif

static void smp_rtcp_tx_init(smp_rtcp_tx_t *tx)
{
	if (!tx) return;
	memset(tx, 0, sizeof(*tx));
	atomic_init(&tx->pub.version, 0);
	atomic_init(&tx->pub.enabled, 0);
	atomic_init(&tx->pub.interval_ms, 0);
	atomic_init(&tx->pub.ssrc, 0);
	atomic_init(&tx->pub.peer_ssrc, 0);
	atomic_init(&tx->pub.packet_count, 0);
	atomic_init(&tx->pub.octet_count, 0);
	atomic_init(&tx->pub.last_rpt_ts, 0);
	atomic_init(&tx->pub.last_rpt_ext_seq, 0);
	atomic_init(&tx->pub.last_rpt_cycle, 0);
	atomic_init(&tx->pub.period_pkt_count, 0);
	atomic_init(&tx->pub.pkt_count, 0);
	atomic_init(&tx->pub.sent_pkt_count, 0);
	atomic_init(&tx->pub.rtcp_rtp_count, 0);
	atomic_init(&tx->pub.high_ext_seq_recv, 0);
	atomic_init(&tx->pub.cycle, 0);
	atomic_init(&tx->pub.bad_seq, 0);
	atomic_init(&tx->pub.base_seq, 0);
	atomic_init(&tx->pub.cum_lost, 0);
	atomic_init(&tx->pub.last_recv_lsr_local, 0);
	atomic_init(&tx->pub.last_recv_lsr_peer, 0);
	atomic_init(&tx->pub.init, 0);
	atomic_init(&tx->pub.last_pkt_tsdiff, 0);
	atomic_init(&tx->pub.inter_jitter_bits, 0);
	atomic_init(&tx->pub.rtcp_sent_packets, 0);
	atomic_init(&tx->pub.rtcp_last_sent_us, 0);
	atomic_init(&tx->pub.rtp_since_last_report, 0);
	atomic_init(&tx->pub.rtcp_tx_drops, 0);
}

SWITCH_DECLARE(smp_leg_t *) smp_leg_create(int sock_fd, uint32_t pair_token, uint32_t rtcp_cap)
{
	smp_leg_t *leg = smp_leg_alloc_storage();
	if (!leg) return NULL;
	atomic_init(&leg->refcount, 1);
	atomic_init(&leg->state, SMP_LEG_ACTIVE);
	leg->sock_fd = sock_fd;
	leg->rtcp_fd = -1;
	leg->pair_token = pair_token;
	leg->wake = NULL;
	leg->rtp_slot = 0;
	leg->rtcp_slot = 0;
	atomic_init(&leg->activity_ns, 0);
	atomic_init(&leg->activity_valid, 0);
	atomic_init(&leg->snap_req, 0);
	atomic_init(&leg->snap_pub, 0);
#define SMP_INIT_SNAP(field) atomic_init(&leg->snap.field, 0)
	SMP_INIT_SNAP(version);
	SMP_INIT_SNAP(last_rx_ns);
	SMP_INIT_SNAP(last_tx_ns);
	SMP_INIT_SNAP(last_activity_ns);
	SMP_INIT_SNAP(last_activity_valid);
	SMP_INIT_SNAP(ssrc);
	SMP_INIT_SNAP(next_seq);
	SMP_INIT_SNAP(last_sent_ts);
	SMP_INIT_SNAP(last_in_seq);
	SMP_INIT_SNAP(last_in_seq_valid);
	SMP_INIT_SNAP(last_in_ts);
	SMP_INIT_SNAP(inbound_packets);
	SMP_INIT_SNAP(inbound_bytes);
	SMP_INIT_SNAP(outbound_packets);
	SMP_INIT_SNAP(outbound_bytes);
	SMP_INIT_SNAP(sr_packet_count_total);
	SMP_INIT_SNAP(sr_octet_count_total);
	SMP_INIT_SNAP(rtp_since_last_report);
	SMP_INIT_SNAP(tx_drops);
	SMP_INIT_SNAP(rx_drops);
	SMP_INIT_SNAP(quiesce_drops);
	SMP_INIT_SNAP(bad_version);
	SMP_INIT_SNAP(bad_ccxp);
	SMP_INIT_SNAP(bad_pt);
	SMP_INIT_SNAP(bad_frame_len);
	SMP_INIT_SNAP(source_drops);
	SMP_INIT_SNAP(short_drops);
	SMP_INIT_SNAP(oversize_drops);
	SMP_INIT_SNAP(stale_event_drops);
	SMP_INIT_SNAP(rtcp_event_drops);
	SMP_INIT_SNAP(input_ssrc_changes);
	SMP_INIT_SNAP(downgrade_reason);
#undef SMP_INIT_SNAP
	if (rtcp_cap) {
		if (smp_rtcp_ring_init(&leg->rtcp_ring, rtcp_cap) != SWITCH_STATUS_SUCCESS) {
			smp_leg_free_storage(leg);
			return NULL;
		}
		leg->rtcp_tx = calloc(1, sizeof(*leg->rtcp_tx));
		if (!leg->rtcp_tx) {
			smp_rtcp_ring_destroy(&leg->rtcp_ring);
			smp_leg_free_storage(leg);
			return NULL;
		}
		smp_rtcp_tx_init(leg->rtcp_tx);
	}
	return leg;
}

SWITCH_DECLARE(smp_leg_t *) smp_leg_ref(smp_leg_t *leg)
{
	if (leg) atomic_fetch_add_explicit(&leg->refcount, 1, memory_order_relaxed);
	return leg;
}

SWITCH_DECLARE(void) smp_leg_release(smp_leg_t *leg)
{
	if (!leg) return;
	if (atomic_fetch_sub_explicit(&leg->refcount, 1, memory_order_acq_rel) == 1) {
		if (leg->wake) smp_wake_release(leg->wake);
		smp_rtcp_ring_destroy(&leg->rtcp_ring);
		free(leg->rtcp_tx);
		leg->rtcp_tx = NULL;
		smp_leg_free_storage(leg);
	}
}

SWITCH_DECLARE(void) smp_snapshot_write_begin(smp_snapshot_t *s)
{
	atomic_fetch_add_explicit(&s->version, 1, memory_order_acq_rel); /* odd */
}

SWITCH_DECLARE(void) smp_snapshot_write_end(smp_snapshot_t *s)
{
	atomic_fetch_add_explicit(&s->version, 1, memory_order_release); /* even */
}

SWITCH_DECLARE(int) smp_snapshot_read(const smp_snapshot_t *s, smp_snapshot_t *out)
{
	int tries;
	if (!s || !out) return 0;
	for (tries = 0; tries < 4096; tries++) {
		uint64_t v1 = atomic_load_explicit(&s->version, memory_order_acquire);
		if (v1 & 1u) continue;
#define SMP_COPY_ATOMIC(field) \
		atomic_store_explicit(&out->field, atomic_load_explicit(&s->field, memory_order_relaxed), memory_order_relaxed)
		SMP_COPY_ATOMIC(last_rx_ns);
		SMP_COPY_ATOMIC(last_tx_ns);
		SMP_COPY_ATOMIC(last_activity_ns);
		SMP_COPY_ATOMIC(last_activity_valid);
		SMP_COPY_ATOMIC(ssrc);
		SMP_COPY_ATOMIC(next_seq);
		SMP_COPY_ATOMIC(last_sent_ts);
		SMP_COPY_ATOMIC(last_in_seq);
		SMP_COPY_ATOMIC(last_in_seq_valid);
		SMP_COPY_ATOMIC(last_in_ts);
		SMP_COPY_ATOMIC(inbound_packets);
		SMP_COPY_ATOMIC(inbound_bytes);
		SMP_COPY_ATOMIC(outbound_packets);
		SMP_COPY_ATOMIC(outbound_bytes);
		SMP_COPY_ATOMIC(sr_packet_count_total);
		SMP_COPY_ATOMIC(sr_octet_count_total);
		SMP_COPY_ATOMIC(rtp_since_last_report);
		SMP_COPY_ATOMIC(tx_drops);
		SMP_COPY_ATOMIC(rx_drops);
		SMP_COPY_ATOMIC(quiesce_drops);
		SMP_COPY_ATOMIC(bad_version);
		SMP_COPY_ATOMIC(bad_ccxp);
		SMP_COPY_ATOMIC(bad_pt);
		SMP_COPY_ATOMIC(bad_frame_len);
		SMP_COPY_ATOMIC(source_drops);
		SMP_COPY_ATOMIC(short_drops);
		SMP_COPY_ATOMIC(oversize_drops);
		SMP_COPY_ATOMIC(stale_event_drops);
		SMP_COPY_ATOMIC(rtcp_event_drops);
		SMP_COPY_ATOMIC(input_ssrc_changes);
		SMP_COPY_ATOMIC(downgrade_reason);
#undef SMP_COPY_ATOMIC
		atomic_thread_fence(memory_order_acquire);
		if (atomic_load_explicit(&s->version, memory_order_relaxed) == v1) {
			atomic_store_explicit(&out->version, v1, memory_order_relaxed);
			return 1;
		}
	}
	return 0;
}

static int smp_snapshot_export_public(const smp_snapshot_t *s, switch_rtp_media_plane_snapshot_t *out)
{
	smp_snapshot_t tmp;
	if (!out) return 0;
	memset(out, 0, sizeof(*out));
	if (!s) return 0;
	memset(&tmp, 0, sizeof(tmp));
	if (!smp_snapshot_read(s, &tmp)) return 0;
	out->valid = 1;
	out->publish_seq = atomic_load_explicit(&tmp.version, memory_order_relaxed);
#define SMP_PUB(field) out->field = atomic_load_explicit(&tmp.field, memory_order_relaxed)
	SMP_PUB(last_rx_ns);
	SMP_PUB(last_tx_ns);
	SMP_PUB(last_activity_ns);
	SMP_PUB(last_activity_valid);
	SMP_PUB(last_in_seq);
	SMP_PUB(last_in_seq_valid);
	SMP_PUB(last_in_ts);
	SMP_PUB(ssrc);
	SMP_PUB(next_seq);
	SMP_PUB(last_sent_ts);
	SMP_PUB(inbound_packets);
	SMP_PUB(inbound_bytes);
	SMP_PUB(outbound_packets);
	SMP_PUB(outbound_bytes);
	SMP_PUB(sr_packet_count_total);
	SMP_PUB(sr_octet_count_total);
	SMP_PUB(rtp_since_last_report);
	SMP_PUB(tx_drops);
	SMP_PUB(rx_drops);
	SMP_PUB(quiesce_drops);
	SMP_PUB(bad_version);
	SMP_PUB(bad_ccxp);
	SMP_PUB(bad_pt);
	SMP_PUB(bad_frame_len);
	SMP_PUB(source_drops);
	SMP_PUB(short_drops);
	SMP_PUB(oversize_drops);
	SMP_PUB(stale_event_drops);
	SMP_PUB(rtcp_event_drops);
	SMP_PUB(input_ssrc_changes);
	SMP_PUB(downgrade_reason);
#undef SMP_PUB
	return 1;
}

SWITCH_DECLARE(int) smp_token_valid(const smp_slot_entry_t *entry, uint32_t slot,
									uint32_t role, uint64_t gen, int fd)
{
	if (!entry || slot >= SMP_MAX_SLOTS || role > SMP_ROLE_RESERVED_MAX) return 0;
	if (atomic_load_explicit(&entry->state, memory_order_acquire) != SMP_SLOT_ACTIVE) return 0;
	if (atomic_load_explicit(&entry->role, memory_order_relaxed) != role) return 0;
	if (atomic_load_explicit(&entry->generation, memory_order_relaxed) != gen) return 0;
	if (fd >= 0 && atomic_load_explicit(&entry->registered_fd, memory_order_relaxed) != fd) return 0;
	return 1;
}

/* ---------------- leg configuration ---------------- */

SWITCH_DECLARE(void) smp_leg_configure(smp_leg_t *leg, const struct sockaddr *peer, socklen_t peer_len,
									   const struct sockaddr *rtcp_peer, socklen_t rtcp_peer_len,
									   uint32_t ssrc, uint32_t next_seq, uint32_t last_ts,
									   uint8_t pt, uint16_t frame_len)
{
	if (!leg) return;
	if (peer && peer_len > 0 && peer_len <= (socklen_t) sizeof(leg->peer_addr)) {
		memcpy(&leg->peer_addr, peer, peer_len);
		leg->peer_addr_len = peer_len;
	}
	if (rtcp_peer && rtcp_peer_len > 0 && rtcp_peer_len <= (socklen_t) sizeof(leg->rtcp_peer_addr)) {
		memcpy(&leg->rtcp_peer_addr, rtcp_peer, rtcp_peer_len);
		leg->rtcp_peer_addr_len = rtcp_peer_len;
	}
	leg->pt = pt;
	leg->frame_len = frame_len;
	leg->hot.ssrc = ssrc;
	leg->hot.next_seq = next_seq;
	leg->hot.last_sent_ts = last_ts;
	atomic_store_explicit(&leg->snap.ssrc, ssrc, memory_order_relaxed);
	atomic_store_explicit(&leg->snap.next_seq, next_seq, memory_order_relaxed);
	atomic_store_explicit(&leg->snap.last_sent_ts, last_ts, memory_order_relaxed);
	atomic_store_explicit(&leg->snap.last_activity_valid, 0, memory_order_relaxed);
}

SWITCH_DECLARE(void) smp_leg_set_rtcp_fd(smp_leg_t *leg, int rtcp_fd)
{
	if (leg) leg->rtcp_fd = rtcp_fd;
}

SWITCH_DECLARE(void) smp_leg_seed_activity(smp_leg_t *leg, uint64_t last_media_us, uint32_t media_timeout)
{
	uint64_t ns = 0;
	uint32_t valid = 0;
	if (!leg) return;
	atomic_store_explicit(&leg->media_timeout, media_timeout, memory_order_release);
	if (last_media_us) {
		uint64_t now_ns = smp_now_mono_ns();
		uint64_t now_us = (uint64_t) switch_micro_time_now();
		uint64_t delta_ns = now_us >= last_media_us ? (now_us - last_media_us) * 1000ULL : 0;
		ns = now_ns > delta_ns ? now_ns - delta_ns : now_ns;
		valid = 1;
	}
	leg->hot.last_activity_ns = ns;
	leg->hot.last_activity_valid = valid;
	atomic_store_explicit(&leg->activity_ns, ns, memory_order_relaxed);
	atomic_store_explicit(&leg->activity_valid, valid, memory_order_release);
}

static void smp_leg_mark_activity(smp_leg_t *leg, uint64_t now_ns)
{
	if (!leg) return;
	leg->hot.last_activity_ns = now_ns;
	leg->hot.last_activity_valid = 1;
	atomic_store_explicit(&leg->activity_ns, now_ns, memory_order_relaxed);
	atomic_store_explicit(&leg->activity_valid, 1u, memory_order_release);
}

static int smp_errno_transient(int err)
{
	return err == EAGAIN || err == EINTR || err == ENOBUFS || err == ECONNREFUSED;
}

/* Returns 1 if the error should be retried/ignored; 0 means the socket is
 * marked fatal (caller publishes the leg). */
static int smp_leg_socket_error(smp_leg_t *leg, int err, uint16_t *counter)
{
	if (!leg || !counter) return 0;
	if (!smp_errno_transient(err)) {
		leg->hot.downgrade_reason |= SMP_FAULT_SOCKET_FATAL;
		smp_leg_publish_pair(leg);
		if (leg->wake) smp_wake_signal(leg->wake, SMP_PENDING_FAULT, SMP_FAULT_SOCKET_FATAL);
		*counter = 0;
		return 0;
	}
	if (err == ECONNREFUSED) {
		if (++*counter >= 64) {
			leg->hot.downgrade_reason |= SMP_FAULT_SOCKET_FATAL;
			smp_leg_publish_pair(leg);
			if (leg->wake) smp_wake_signal(leg->wake, SMP_PENDING_FAULT, SMP_FAULT_SOCKET_FATAL);
			*counter = 0;
			return 0;
		}
	} else {
		*counter = 0;
	}
	return 1;
}

/* Sliding 100ms window: three malformed-header packets escalate to a
 * reliable downgrade bit (the caller publishes the leg). */
static int smp_leg_note_bad_header(smp_leg_t *leg, int kind)
{
	uint64_t now;
	uint64_t *times;
	uint8_t *n;
	uint32_t bit;
	if (!leg) return 0;
	now = smp_now_mono_ns();
	times = kind == 0 ? leg->bad_pt_times : leg->bad_len_times;
	n = kind == 0 ? &leg->bad_pt_n : &leg->bad_len_n;
	bit = kind == 0 ? SMP_FAULT_BAD_PT : SMP_FAULT_PAYLOAD_LEN;
	if (*n < 3) {
		times[*n] = now;
		(*n)++;
	} else {
		times[0] = times[1];
		times[1] = times[2];
		times[2] = now;
	}
	if (*n == 3 && now >= times[0] && (now - times[0]) <= 100000000ULL &&
		!(leg->hot.downgrade_reason & bit)) {
		leg->hot.downgrade_reason |= bit;
		if (leg->partner) leg->partner->hot.downgrade_reason |= bit;
		smp_leg_publish_pair(leg);
		if (leg->wake) smp_wake_signal(leg->wake, SMP_PENDING_FAULT, bit);
		return 1;
	}
	return 0;
}

static int smp_leg_track_in_ssrc(smp_leg_t *leg, uint32_t in_ssrc)
{
	if (!leg) return 0;
	if (!leg->hot.in_ssrc_valid) {
		leg->hot.in_ssrc = in_ssrc;
		leg->hot.in_ssrc_valid = 1;
		return 0;
	}
	if (leg->hot.in_ssrc != in_ssrc) {
		leg->hot.in_ssrc = in_ssrc;
		leg->hot.input_ssrc_changes++;
		return 1;
	}
	return 0;
}

static void smp_leg_publish_pair(smp_leg_t *leg)
{
	smp_leg_publish(leg);
	if (leg && leg->partner) smp_leg_publish(leg->partner);
}

static void smp_leg_export_activity(smp_leg_t *leg, switch_rtp_media_plane_snapshot_t *out)
{
	uint32_t valid;
	uint64_t ns = 0;
	if (!leg || !out) return;
	valid = atomic_load_explicit(&leg->activity_valid, memory_order_acquire);
	if (valid) ns = atomic_load_explicit(&leg->activity_ns, memory_order_relaxed);
	out->last_activity_ns = valid ? ns : 0;
	out->last_activity_valid = valid ? 1u : 0u;
}

SWITCH_DECLARE(void) smp_leg_set_partner(smp_leg_t *a, smp_leg_t *b)
{
	if (a) a->partner = b;
	if (b) b->partner = a;
}

SWITCH_DECLARE(void) smp_leg_set_wake(smp_leg_t *leg, smp_wake_t *wake)
{
	if (!leg) return;
	if (leg->wake) smp_wake_release(leg->wake);
	leg->wake = wake ? smp_wake_ref(wake) : NULL;
}

int switch_media_plane_coordinator_tick_ms(void)
{
	int ms = g_plane_cfg.coordinator_tick_ms;
	if (ms < 10) ms = 50;
	if (ms > 500) ms = 500;
	return ms;
}

SWITCH_DECLARE(void) smp_leg_publish(smp_leg_t *leg)
{
	smp_snapshot_t *s;
	uint32_t req = 0;
	if (!leg) return;
	s = &leg->snap;
	if (g_plane_cfg.backend == 1) req = atomic_load_explicit(&leg->snap_req, memory_order_acquire);
	smp_snapshot_write_begin(s);
	atomic_store_explicit(&s->last_rx_ns, leg->hot.last_rx_ns, memory_order_relaxed);
	atomic_store_explicit(&s->last_tx_ns, leg->hot.last_tx_ns, memory_order_relaxed);
	atomic_store_explicit(&s->last_activity_ns, leg->hot.last_activity_ns, memory_order_relaxed);
	atomic_store_explicit(&s->last_activity_valid, leg->hot.last_activity_valid ? 1u : 0u, memory_order_relaxed);
	atomic_store_explicit(&s->ssrc, leg->hot.ssrc, memory_order_relaxed);
	atomic_store_explicit(&s->next_seq, leg->hot.next_seq, memory_order_relaxed);
	atomic_store_explicit(&s->last_sent_ts, leg->hot.last_sent_ts, memory_order_relaxed);
	atomic_store_explicit(&s->last_in_seq, leg->hot.last_in_seq, memory_order_relaxed);
	atomic_store_explicit(&s->last_in_seq_valid, leg->hot.last_in_seq_valid, memory_order_relaxed);
	atomic_store_explicit(&s->last_in_ts, leg->hot.last_in_ts, memory_order_relaxed);
	atomic_store_explicit(&s->inbound_packets, leg->hot.inbound_packets, memory_order_relaxed);
	atomic_store_explicit(&s->inbound_bytes, leg->hot.inbound_bytes, memory_order_relaxed);
	atomic_store_explicit(&s->outbound_packets, leg->hot.outbound_packets, memory_order_relaxed);
	atomic_store_explicit(&s->outbound_bytes, leg->hot.outbound_bytes, memory_order_relaxed);
	{
		uint64_t op = leg->hot.outbound_packets;
		uint64_t ob = leg->hot.outbound_bytes;
		uint64_t sop = op, sob = ob;
		uint64_t hdr_bytes;
		uint32_t since;
		if (leg->rtcp_tx && leg->rtcp_tx->enabled) {
			sop += leg->rtcp_tx->outbound_packets_base;
			sob += leg->rtcp_tx->outbound_bytes_base;
		}
		hdr_bytes = sop * 12u;
		since = (leg->rtcp_tx && leg->rtcp_tx->enabled) ?
			(uint32_t) leg->rtcp_tx->stats.sent_pkt_count : (uint32_t) op;
		atomic_store_explicit(&s->sr_packet_count_total, sop, memory_order_relaxed);
		atomic_store_explicit(&s->sr_octet_count_total, sob > hdr_bytes ? sob - hdr_bytes : 0, memory_order_relaxed);
		atomic_store_explicit(&s->rtp_since_last_report, since, memory_order_relaxed);
		(void) op;
		(void) ob;
	}
	atomic_store_explicit(&s->tx_drops, leg->hot.tx_drops, memory_order_relaxed);
	atomic_store_explicit(&s->rx_drops, leg->hot.rx_drops, memory_order_relaxed);
	atomic_store_explicit(&s->quiesce_drops, leg->hot.quiesce_drops, memory_order_relaxed);
	atomic_store_explicit(&s->bad_version, leg->hot.bad_version, memory_order_relaxed);
	atomic_store_explicit(&s->bad_ccxp, leg->hot.bad_ccxp, memory_order_relaxed);
	atomic_store_explicit(&s->bad_pt, leg->hot.bad_pt, memory_order_relaxed);
	atomic_store_explicit(&s->bad_frame_len, leg->hot.bad_frame_len, memory_order_relaxed);
	atomic_store_explicit(&s->source_drops, leg->hot.source_drops, memory_order_relaxed);
	atomic_store_explicit(&s->short_drops, leg->hot.short_drops, memory_order_relaxed);
	atomic_store_explicit(&s->oversize_drops, leg->hot.oversize_drops, memory_order_relaxed);
	atomic_store_explicit(&s->stale_event_drops, leg->hot.stale_event_drops, memory_order_relaxed);
	atomic_store_explicit(&s->rtcp_event_drops, leg->hot.rtcp_event_drops, memory_order_relaxed);
	atomic_store_explicit(&s->input_ssrc_changes, leg->hot.input_ssrc_changes, memory_order_relaxed);
	atomic_store_explicit(&s->downgrade_reason, leg->hot.downgrade_reason, memory_order_relaxed);
	smp_snapshot_write_end(s);
	if (g_plane_cfg.backend == 1) atomic_store_explicit(&leg->snap_pub, req, memory_order_release);
}

static void smp_leg_request_snapshot(smp_leg_t *leg)
{
	uint32_t target;
	smp_lane_t *lane;
	int tries;
	int wake;
	if (!leg || g_plane_cfg.backend != 1) return;
	if (atomic_load_explicit(&leg->media_timeout, memory_order_acquire) > 0) return; /* timeout legs use heartbeat publishes */
	pthread_mutex_lock(&g_plane_lifecycle_mutex);
	if (atomic_load_explicit(&g_plane_state, memory_order_acquire) != SMP_STATE_RUNNING ||
		atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE ||
		leg->lane_idx >= g_lanes_count || leg->lane_idx >= SMP_MAX_LANES) {
		pthread_mutex_unlock(&g_plane_lifecycle_mutex);
		return;
	}
	lane = &g_lanes[leg->lane_idx];
	if (!lane || lane->backend != 1 || atomic_load_explicit(&lane->thread_exited, memory_order_acquire)) {
		pthread_mutex_unlock(&g_plane_lifecycle_mutex);
		return;
	}
	target = atomic_fetch_add_explicit(&leg->snap_req, 1u, memory_order_acq_rel) + 1u;
	if ((int32_t) (atomic_load_explicit(&leg->snap_pub, memory_order_acquire) - target) >= 0) {
		pthread_mutex_unlock(&g_plane_lifecycle_mutex);
		return;
	}
	wake = (atomic_exchange_explicit(&lane->stats_req_pending, 1u, memory_order_acq_rel) == 0u);
	if (wake) smp_lane_wake(lane);
	pthread_mutex_unlock(&g_plane_lifecycle_mutex);
	for (tries = 0; tries < 200; tries++) {
		if ((int32_t) (atomic_load_explicit(&leg->snap_pub, memory_order_acquire) - target) >= 0) return;
		if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) return;
		if (atomic_load_explicit(&g_plane_state, memory_order_acquire) != SMP_STATE_RUNNING) return;
		usleep(20);
	}
}

#if defined(__linux__)
static void smp_lane_publish_requested(smp_lane_t *lane)
{
	smp_leg_t *chunk[128];
	uint32_t off = 0;
	if (!lane || !atomic_exchange_explicit(&lane->stats_req_pending, 0u, memory_order_acq_rel)) return;
	for (;;) {
		uint32_t i, n;
		pthread_mutex_lock(&lane->active_legs_mutex);
		if (off >= lane->active_legs_n) {
			pthread_mutex_unlock(&lane->active_legs_mutex);
			break;
		}
		n = lane->active_legs_n - off;
		if (n > (uint32_t) (sizeof(chunk) / sizeof(chunk[0]))) n = (uint32_t) (sizeof(chunk) / sizeof(chunk[0]));
		for (i = 0; i < n; i++) chunk[i] = lane->active_legs[off + i];
		off += n;
		pthread_mutex_unlock(&lane->active_legs_mutex);
		for (i = 0; i < n; i++) {
			smp_leg_t *pl = chunk[i];
			if (!pl) continue;
			if (atomic_load_explicit(&pl->state, memory_order_acquire) != SMP_LEG_ACTIVE) continue;
			if (atomic_load_explicit(&pl->snap_req, memory_order_acquire) !=
				atomic_load_explicit(&pl->snap_pub, memory_order_acquire)) {
				smp_leg_publish(pl);
			}
		}
	}
}
#endif

/* ---------------- lane RTCP state / generation ---------------- */

struct smp_rtcp_report_block {
	uint32_t ssrc;
	unsigned int fraction:8;
	int lost:24;
	uint32_t highest_sequence_number_received;
	uint32_t jitter;
	uint32_t lsr;
	uint32_t dlsr;
};

struct smp_rtcp_sender_info {
	uint32_t ntp_msw;
	uint32_t ntp_lsw;
	uint32_t ts;
	uint32_t pc;
	uint32_t oc;
};

struct smp_rtcp_sender_report {
	uint32_t ssrc;
	struct smp_rtcp_sender_info sender_info;
	struct smp_rtcp_report_block report_block;
};

struct smp_rtcp_receiver_report {
	uint32_t ssrc;
	struct smp_rtcp_report_block report_block;
};

struct smp_sdes_unit {
	unsigned char type;
	unsigned char length;
	char value[];
};

static uint32_t smp_be32(const unsigned char *p)
{
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
		((uint32_t) p[2] << 8) | (uint32_t) p[3];
}

static uint32_t smp_calc_local_lsr_now(void)
{
	switch_time_t now = switch_micro_time_now();
	uint32_t sec = (uint32_t) (now / 1000000);
	uint32_t ntp_sec = sec + 2208988800UL;
	uint32_t ntp_usec = (uint32_t) (now - ((switch_time_t) sec * 1000000));
	return (uint32_t) (ntp_usec * 0.065536) | (ntp_sec & 0x0000ffffu) << 16;
}

static void smp_leg_rtcp_pub_begin(smp_rtcp_pub_t *p)
{
	atomic_fetch_add_explicit(&p->version, 1, memory_order_acq_rel);
}

static void smp_leg_rtcp_pub_end(smp_rtcp_pub_t *p)
{
	atomic_fetch_add_explicit(&p->version, 1, memory_order_release);
}

SWITCH_DECLARE(void) smp_leg_rtcp_publish(smp_leg_t *leg)
{
	smp_rtcp_tx_t *tx;
	smp_rtcp_pub_t *p;
	double jitter = 0.0;
	uint64_t jitter_bits = 0;
	uint32_t since;
	if (!leg || !leg->rtcp_tx) return;
	tx = leg->rtcp_tx;
	p = &tx->pub;
	jitter = tx->stats.inter_jitter;
	memcpy(&jitter_bits, &jitter, sizeof(jitter_bits));
	since = (uint32_t) tx->stats.sent_pkt_count;
	smp_leg_rtcp_pub_begin(p);
	atomic_store_explicit(&p->enabled, tx->enabled ? 1u : 0u, memory_order_relaxed);
	atomic_store_explicit(&p->interval_ms, tx->interval_ms, memory_order_relaxed);
	atomic_store_explicit(&p->ssrc, tx->stats.ssrc, memory_order_relaxed);
	atomic_store_explicit(&p->peer_ssrc, tx->stats.peer_ssrc, memory_order_relaxed);
	atomic_store_explicit(&p->packet_count, tx->stats.packet_count, memory_order_relaxed);
	atomic_store_explicit(&p->octet_count, tx->stats.octet_count, memory_order_relaxed);
	atomic_store_explicit(&p->last_rpt_ts, tx->stats.last_rpt_ts, memory_order_relaxed);
	atomic_store_explicit(&p->last_rpt_ext_seq, tx->stats.last_rpt_ext_seq, memory_order_relaxed);
	atomic_store_explicit(&p->last_rpt_cycle, tx->stats.last_rpt_cycle, memory_order_relaxed);
	atomic_store_explicit(&p->period_pkt_count, tx->stats.period_pkt_count, memory_order_relaxed);
	atomic_store_explicit(&p->pkt_count, tx->stats.pkt_count, memory_order_relaxed);
	atomic_store_explicit(&p->sent_pkt_count, tx->stats.sent_pkt_count, memory_order_relaxed);
	atomic_store_explicit(&p->rtcp_rtp_count, tx->stats.rtcp_rtp_count, memory_order_relaxed);
	atomic_store_explicit(&p->high_ext_seq_recv, tx->stats.high_ext_seq_recv, memory_order_relaxed);
	atomic_store_explicit(&p->cycle, tx->stats.cycle, memory_order_relaxed);
	atomic_store_explicit(&p->bad_seq, tx->stats.bad_seq, memory_order_relaxed);
	atomic_store_explicit(&p->base_seq, tx->stats.base_seq, memory_order_relaxed);
	atomic_store_explicit(&p->cum_lost, tx->stats.cum_lost, memory_order_relaxed);
	atomic_store_explicit(&p->last_recv_lsr_local, tx->stats.last_recv_lsr_local, memory_order_relaxed);
	atomic_store_explicit(&p->last_recv_lsr_peer, tx->stats.last_recv_lsr_peer, memory_order_relaxed);
	atomic_store_explicit(&p->init, tx->stats.init, memory_order_relaxed);
	atomic_store_explicit(&p->last_pkt_tsdiff, tx->stats.last_pkt_tsdiff, memory_order_relaxed);
	atomic_store_explicit(&p->inter_jitter_bits, jitter_bits, memory_order_relaxed);
	atomic_store_explicit(&p->rtcp_sent_packets, tx->sent_packets, memory_order_relaxed);
	atomic_store_explicit(&p->rtcp_last_sent_us, tx->last_sent_us, memory_order_relaxed);
	atomic_store_explicit(&p->rtp_since_last_report, since, memory_order_relaxed);
	atomic_store_explicit(&p->rtcp_tx_drops, tx->tx_drops, memory_order_relaxed);
	smp_leg_rtcp_pub_end(p);
}

SWITCH_DECLARE(int) smp_leg_export_rtcp(smp_leg_t *leg, switch_rtp_media_plane_snapshot_t *out)
{
	smp_rtcp_tx_t *tx;
	smp_rtcp_pub_t *p;
	uint64_t v1, v2, jitter_bits;
	double jitter;
	int tries;
	if (!leg || !out || !leg->rtcp_tx) return 0;
	tx = leg->rtcp_tx;
	p = &tx->pub;
	for (tries = 0; tries < 4096; tries++) {
		v1 = atomic_load_explicit(&p->version, memory_order_acquire);
		if (v1 & 1u) continue;
		out->rtcp_enabled = atomic_load_explicit(&p->enabled, memory_order_relaxed);
		out->rtcp_interval = atomic_load_explicit(&p->interval_ms, memory_order_relaxed);
		out->rtcp.ssrc = atomic_load_explicit(&p->ssrc, memory_order_relaxed);
		out->rtcp.peer_ssrc = atomic_load_explicit(&p->peer_ssrc, memory_order_relaxed);
		out->rtcp.packet_count = atomic_load_explicit(&p->packet_count, memory_order_relaxed);
		out->rtcp.octet_count = atomic_load_explicit(&p->octet_count, memory_order_relaxed);
		out->rtcp.last_rpt_ts = atomic_load_explicit(&p->last_rpt_ts, memory_order_relaxed);
		out->rtcp.last_rpt_ext_seq = atomic_load_explicit(&p->last_rpt_ext_seq, memory_order_relaxed);
		out->rtcp.last_rpt_cycle = (uint16_t) atomic_load_explicit(&p->last_rpt_cycle, memory_order_relaxed);
		out->rtcp.period_pkt_count = (uint16_t) atomic_load_explicit(&p->period_pkt_count, memory_order_relaxed);
		out->rtcp.pkt_count = (uint16_t) atomic_load_explicit(&p->pkt_count, memory_order_relaxed);
		out->rtcp.sent_pkt_count = (uint16_t) atomic_load_explicit(&p->sent_pkt_count, memory_order_relaxed);
		out->rtcp.rtcp_rtp_count = atomic_load_explicit(&p->rtcp_rtp_count, memory_order_relaxed);
		out->rtcp.high_ext_seq_recv = atomic_load_explicit(&p->high_ext_seq_recv, memory_order_relaxed);
		out->rtcp.cycle = (uint16_t) atomic_load_explicit(&p->cycle, memory_order_relaxed);
		out->rtcp.bad_seq = atomic_load_explicit(&p->bad_seq, memory_order_relaxed);
		out->rtcp.base_seq = (uint16_t) atomic_load_explicit(&p->base_seq, memory_order_relaxed);
		out->rtcp.cum_lost = atomic_load_explicit(&p->cum_lost, memory_order_relaxed);
		out->rtcp.last_recv_lsr_local = atomic_load_explicit(&p->last_recv_lsr_local, memory_order_relaxed);
		out->rtcp.last_recv_lsr_peer = atomic_load_explicit(&p->last_recv_lsr_peer, memory_order_relaxed);
		out->rtcp.init = atomic_load_explicit(&p->init, memory_order_relaxed);
		out->rtcp.last_pkt_tsdiff = atomic_load_explicit(&p->last_pkt_tsdiff, memory_order_relaxed);
		jitter_bits = atomic_load_explicit(&p->inter_jitter_bits, memory_order_relaxed);
		memcpy(&jitter, &jitter_bits, sizeof(jitter));
		out->rtcp.inter_jitter = jitter;
		out->rtcp_sent_packets = atomic_load_explicit(&p->rtcp_sent_packets, memory_order_relaxed);
		out->rtcp_last_sent_us = atomic_load_explicit(&p->rtcp_last_sent_us, memory_order_relaxed);
		out->rtp_since_last_report = atomic_load_explicit(&p->rtp_since_last_report, memory_order_relaxed);
		out->rtcp_tx_drops = atomic_load_explicit(&p->rtcp_tx_drops, memory_order_relaxed);
		atomic_thread_fence(memory_order_acquire);
		v2 = atomic_load_explicit(&p->version, memory_order_relaxed);
		if (v2 == v1) {
			out->rtcp_publish_seq = v1;
			return 1;
		}
	}
	memset(&out->rtcp, 0, sizeof(out->rtcp));
	out->rtcp_enabled = 0;
	out->rtcp_sent_packets = 0;
	out->rtcp_interval = 0;
	out->rtcp_last_sent_us = 0;
	out->rtcp_tx_drops = 0;
	out->rtcp_publish_seq = 0;
	return 0;
}

static void smp_lane_rtcp_stats_reset(smp_rtcp_tx_t *tx, uint32_t in_ssrc, uint16_t seq, uint64_t now_ns)
{
	switch_rtcp_numbers_t *st;
	if (!tx) return;
	st = &tx->stats;
	st->ssrc = in_ssrc;
	st->last_rpt_ts = (uint32_t) (now_ns / 125000ULL);
	st->init = 1;
	st->last_rpt_ext_seq = 0;
	st->last_rpt_cycle = 0;
	st->last_pkt_tsdiff = 0;
	st->inter_jitter = 0;
	st->cycle = 0;
	st->high_ext_seq_recv = seq;
	st->base_seq = seq;
	st->bad_seq = (1u << 16) + 1u;
	st->cum_lost = 0;
	st->period_pkt_count = 0;
	st->sent_pkt_count = 0;
	st->pkt_count = 0;
	st->rtcp_rtp_count = 0;
	tx->jitter_primed = 0;
}

static void smp_leg_rtcp_rx_rtp(smp_leg_t *leg, uint32_t in_ssrc, uint32_t seq, uint32_t ts, uint64_t now_ns)
{
	smp_rtcp_tx_t *tx;
	switch_rtcp_numbers_t *st;
	uint16_t pkt_seq;
	uint16_t max_seq;
	uint16_t seq_diff;
	uint32_t pkt_tsdiff;
	uint32_t diff;
	if (!leg || !leg->rtcp_tx || !leg->rtcp_tx->enabled) return;
	tx = leg->rtcp_tx;
	st = &tx->stats;
	pkt_seq = (uint16_t) seq;
	max_seq = (uint16_t) (st->high_ext_seq_recv & 0xffffu);
	seq_diff = (uint16_t) (pkt_seq - max_seq);
	if (seq_diff < 3000) {
		uint32_t ext;
		if (pkt_seq < max_seq) st->cycle++;
		ext = ((uint32_t) st->cycle << 16) | pkt_seq;
		if (ext > st->high_ext_seq_recv) st->high_ext_seq_recv = ext;
	} else if (seq_diff <= (uint16_t) (65536 - 100)) {
		if ((uint32_t) pkt_seq == st->bad_seq) {
			smp_lane_rtcp_stats_reset(tx, in_ssrc, pkt_seq, now_ns);
		} else {
			st->bad_seq = (uint32_t) ((pkt_seq + 1) & 0xffffu);
		}
		return;
	}
	if (in_ssrc != st->ssrc || !st->init) {
		smp_lane_rtcp_stats_reset(tx, in_ssrc, pkt_seq, now_ns);
	}
	st->period_pkt_count++;
	st->pkt_count++;
	{
		uint32_t arrival = (uint32_t) (now_ns / 125000ULL);
		int32_t d = (int32_t) (arrival - ts);
		if (d < 0) d = -d;
		pkt_tsdiff = (uint32_t) d;
	}
	if (st->pkt_count < 2 || !tx->jitter_primed) {
		st->last_pkt_tsdiff = pkt_tsdiff;
		tx->jitter_primed = 1;
	} else {
		int32_t d = (int32_t) (pkt_tsdiff - st->last_pkt_tsdiff);
		if (d < 0) d = -d;
		diff = (uint32_t) d;
		st->last_pkt_tsdiff = pkt_tsdiff;
		st->inter_jitter += (((double) diff - st->inter_jitter) / 16.0);
	}
	tx->dirty = 1;
}

static void smp_leg_rtcp_parse_rx(smp_leg_t *leg, const unsigned char *data, uint32_t len)
{
	smp_rtcp_tx_t *tx;
	switch_rtcp_numbers_t *st;
	uint32_t off = 0;
	int changed = 0;
	if (!leg || !data || !leg->rtcp_tx || !leg->rtcp_tx->enabled) return;
	tx = leg->rtcp_tx;
	st = &tx->stats;
	while (off + 4 <= len) {
		uint8_t pt = data[off + 1];
		uint32_t plen = (((uint32_t) data[off + 2] << 8) | (uint32_t) data[off + 3]) * 4u + 4u;
		if (plen < 4u || plen > len - off) break;
		if (pt == _RTCP_PT_SR && plen >= 28u) {
			uint32_t ssrc = smp_be32(data + off + 4);
			uint32_t ntp_msw = smp_be32(data + off + 8);
			uint32_t ntp_lsw = smp_be32(data + off + 12);
			uint32_t lsr = ((ntp_lsw & 0xffff0000u) >> 16) | ((ntp_msw & 0x0000ffffu) << 16);
			st->peer_ssrc = ssrc;
			st->packet_count = smp_be32(data + off + 20);
			st->octet_count = smp_be32(data + off + 24);
			st->last_recv_lsr_peer = htonl(lsr);
			st->last_recv_lsr_local = smp_calc_local_lsr_now();
			changed = 1;
		} else if (pt == _RTCP_PT_RR && plen >= 8u) {
			st->peer_ssrc = smp_be32(data + off + 4);
			changed = 1;
		}
		off += plen;
	}
	if (changed) {
		tx->dirty = 1;
		smp_leg_rtcp_publish(leg);
		tx->dirty = 0;
	}
}

SWITCH_DECLARE(void) smp_leg_seed_rtcp(smp_leg_t *leg, const switch_rtp_media_plane_info_t *info)
{
	smp_rtcp_tx_t *tx;
	if (!leg || !leg->rtcp_tx || !info) return;
	tx = leg->rtcp_tx;
	tx->enabled = (info->rtcp_enabled && leg->rtcp_fd >= 0) ? 1u : 0u;
	tx->interval_ms = info->rtcp_interval;
	tx->sent_packets = info->rtcp_sent_packets;
	tx->last_sent_us = info->rtcp_last_sent_us;
	tx->remote_ssrc = info->remote_ssrc;
	tx->only_receiver = info->rtcp_only_receiver ? 1u : 0u;
	tx->send_rr = 0;
	tx->stats = info->rtcp;
	tx->tx_drops = info->rtcp_tx_drops;
	tx->outbound_packets_base = info->outbound_packets_base;
	tx->outbound_bytes_base = info->outbound_bytes_base;
	tx->jitter_primed = 0;
	tx->stats.last_pkt_tsdiff = 0;
	if (info->last_in_ts) leg->hot.last_in_ts = info->last_in_ts;
	smp_leg_publish(leg);
	smp_leg_rtcp_publish(leg);
	tx->dirty = 0;
}

static void smp_rtcp_fill_sender_info(const smp_leg_t *leg, const smp_rtcp_tx_t *tx,
									  struct smp_rtcp_sender_info *si)
{
	switch_time_t now = switch_micro_time_now();
	uint32_t sec = (uint32_t) (now / 1000000);
	uint32_t ntp_sec = sec + 2208988800UL;
	uint32_t ntp_usec = (uint32_t) (now - ((switch_time_t) sec * 1000000));
	uint64_t total_packets = leg->hot.outbound_packets + tx->outbound_packets_base;
	uint64_t total_bytes = leg->hot.outbound_bytes + tx->outbound_bytes_base;
	uint64_t hdr_bytes = total_packets * (uint64_t) sizeof(switch_rtp_hdr_t);
	uint64_t oc = total_bytes > hdr_bytes ? total_bytes - hdr_bytes : 0;
	si->ntp_msw = htonl(ntp_sec);
	si->ntp_lsw = htonl((uint32_t) (ntp_usec * (double) (((uint64_t) 1) << 32) * 1.0e-6));
	si->ts = htonl(leg->hot.last_sent_ts);
	si->pc = htonl((uint32_t) total_packets);
	si->oc = htonl((uint32_t) oc);
}

static void smp_rtcp_fill_report_block(smp_rtcp_tx_t *tx, struct smp_rtcp_report_block *rb, int16_t extra_expected)
{
	switch_rtcp_numbers_t *st = &tx->stats;
	uint32_t expected_pkt;
	int32_t pkt_lost;
	uint32_t dlsr = 0;
	if (st->rtcp_rtp_count == 0) {
		expected_pkt = st->high_ext_seq_recv - st->base_seq + 1u;
	} else {
		expected_pkt = st->high_ext_seq_recv - st->last_rpt_ext_seq + extra_expected;
	}
	pkt_lost = (int32_t) expected_pkt - (int32_t) st->period_pkt_count;
	if (pkt_lost < 0) pkt_lost = 0;
	st->cum_lost = st->cum_lost + (uint32_t) pkt_lost;
	if (expected_pkt > 0 && pkt_lost > 0) {
		rb->fraction = (pkt_lost == (int32_t) expected_pkt ? 255u : (uint8_t) ((uint32_t) pkt_lost * 256u / expected_pkt));
	} else {
		rb->fraction = 0;
	}
#if SWITCH_BYTE_ORDER == __BIG_ENDIAN
	rb->lost = st->cum_lost;
#else
	rb->lost = htonl(st->cum_lost) >> 8;
#endif
	rb->highest_sequence_number_received = htonl(st->high_ext_seq_recv);
	rb->jitter = htonl((uint32_t) st->inter_jitter);
	if (st->last_recv_lsr_local) {
		uint32_t lsr_now = smp_calc_local_lsr_now();
		if (lsr_now > st->last_recv_lsr_local) dlsr = lsr_now - st->last_recv_lsr_local;
	}
	rb->lsr = st->last_recv_lsr_peer;
	rb->dlsr = htonl(dlsr);
	if (st->peer_ssrc) {
		rb->ssrc = htonl(st->peer_ssrc);
	} else {
		rb->ssrc = htonl(tx->remote_ssrc);
	}
	st->rtcp_rtp_count++;
}

static void smp_leg_rtcp_send_packet(smp_leg_t *leg, const unsigned char *pkt, size_t len)
{
	smp_rtcp_tx_t *tx = leg->rtcp_tx;
	ssize_t sent;
	if (leg->rtcp_fd < 0 || leg->rtcp_peer_addr_len <= 0) return;
	if (leg->rtcp_conn_owned) {
		sent = send(leg->rtcp_fd, pkt, len, MSG_DONTWAIT);
	} else {
		sent = sendto(leg->rtcp_fd, pkt, len, MSG_DONTWAIT,
					  (const struct sockaddr *) &leg->rtcp_peer_addr, leg->rtcp_peer_addr_len);
	}
	if (sent != (ssize_t) len) {
		tx->tx_drops++;
		if (sent < 0) {
			switch_log_printf(SWITCH_CHANNEL_LOG, SWITCH_LOG_DEBUG, "media-plane RTCP send failed: %d\n", errno);
		}
	}
}

static void smp_leg_rtcp_tick(smp_leg_t *leg, uint64_t now_ns)
{
	smp_rtcp_tx_t *tx;
	switch_rtcp_numbers_t *st;
	unsigned char pkt[512];
	switch_rtcp_hdr_t *hdr;
	size_t rtcp_bytes;
	int64_t now_us;
	int rate;
	int rtcp_ok = 0;
	int force_send_rr = 0;
	int is_only_receiver = 0;
	uint64_t drops_before;
	if (!leg || !leg->rtcp_tx) return;
	tx = leg->rtcp_tx;
	if (!tx->enabled || leg->rtcp_fd < 0) return;
	if (tx->interval_ms == 0 || leg->hot.downgrade_reason) {
		if (tx->dirty) {
			smp_leg_rtcp_publish(leg);
			tx->dirty = 0;
		}
		return;
	}
	st = &tx->stats;
	now_us = (int64_t) switch_micro_time_now();
	rate = (int) tx->interval_ms;
	if (tx->send_rr) {
		tx->send_rr = 0;
		rtcp_ok = 1;
		force_send_rr = 1;
	}
	if (tx->sent_packets < 4) {
		rate = 4000;
	}
	if (!rtcp_ok && (tx->last_sent_us == 0 ||
					 (int) ((now_us - (int64_t) tx->last_sent_us) / 1000) > rate)) {
		rtcp_ok = 1;
	}
	if (!rtcp_ok) {
		if (tx->dirty) {
			smp_leg_rtcp_publish(leg);
			tx->dirty = 0;
		}
		return;
	}
	tx->last_sent_us = (uint64_t) now_us;
	tx->sent_packets++;
	is_only_receiver = tx->only_receiver ? 1 : 0;
	memset(pkt, 0, sizeof(pkt));
	hdr = (switch_rtcp_hdr_t *) pkt;
	hdr->version = 2;
	hdr->p = 0;
	if (!st->sent_pkt_count || is_only_receiver || force_send_rr) {
		struct smp_rtcp_receiver_report *rr;
		hdr->type = _RTCP_PT_RR;
		hdr->count = 1;
		rr = (struct smp_rtcp_receiver_report *) (pkt + 4);
		rr->ssrc = htonl(leg->hot.ssrc);
		rtcp_bytes = sizeof(switch_rtcp_hdr_t) + sizeof(uint32_t) + sizeof(struct smp_rtcp_report_block);
		smp_rtcp_fill_report_block(tx, &rr->report_block, 0);
	} else {
		struct smp_rtcp_sender_report *sr;
		hdr->type = _RTCP_PT_SR;
		hdr->count = 1;
		sr = (struct smp_rtcp_sender_report *) (pkt + 4);
		sr->ssrc = htonl(leg->hot.ssrc);
		rtcp_bytes = sizeof(switch_rtcp_hdr_t) + sizeof(uint32_t) + sizeof(struct smp_rtcp_sender_info);
		smp_rtcp_fill_sender_info(leg, tx, &sr->sender_info);
		rtcp_bytes += sizeof(struct smp_rtcp_report_block);
		smp_rtcp_fill_report_block(tx, &sr->report_block, 0);
		st->sent_pkt_count = 0;
	}
	hdr->length = htons((uint16_t) (rtcp_bytes / 4) - 1);
	{
		size_t sdes_bytes = sizeof(switch_rtcp_hdr_t) + sizeof(uint32_t);
		unsigned char *sp = pkt + rtcp_bytes;
		switch_rtcp_hdr_t *sdes = (switch_rtcp_hdr_t *) sp;
		uint32_t ssrc_be = htonl(leg->hot.ssrc);
		unsigned char *p;
		struct smp_sdes_unit *unit;
		char value[80];
		sdes->version = 2;
		sdes->p = 0;
		sdes->count = 1;
		sdes->type = _RTCP_PT_SDES;
		memcpy(sp + sizeof(switch_rtcp_hdr_t), &ssrc_be, sizeof(ssrc_be));
		p = sp + sdes_bytes;
		unit = (struct smp_sdes_unit *) p;
		unit->type = _RTCP_SDES_CNAME;
		snprintf(value, sizeof(value), "%x", leg->hot.ssrc);
		unit->length = (unsigned char) strlen(value);
		memcpy(unit->value, value, unit->length);
		sdes_bytes += sizeof(*unit) + unit->length;
		p = sp + sdes_bytes;
		unit = (struct smp_sdes_unit *) p;
		unit->type = _RTCP_SDES_NOTE;
		snprintf(value, sizeof(value), "FreeSWITCH.org -- Come to ClueCon.com");
		unit->length = (unsigned char) strlen(value);
		memcpy(unit->value, value, unit->length);
		sdes_bytes += sizeof(*unit) + unit->length;
		sdes_bytes++;
		sdes_bytes += 4 - (sdes_bytes % 4);
		sdes->length = htons((uint16_t) (sdes_bytes / 4) - 1);
		if (rtcp_bytes + sdes_bytes > sizeof(pkt)) sdes_bytes = sizeof(pkt) - rtcp_bytes;
		rtcp_bytes += sdes_bytes;
	}
	if (hdr->count) {
		st->last_rpt_cycle = st->cycle;
		st->last_rpt_ext_seq = st->high_ext_seq_recv;
		st->last_rpt_ts = (uint32_t) (now_ns / 125000ULL);
		st->period_pkt_count = 0;
	}
	smp_leg_rtcp_publish(leg);
	tx->dirty = 0;
	drops_before = tx->tx_drops;
	smp_leg_rtcp_send_packet(leg, pkt, rtcp_bytes);
	if (tx->tx_drops != drops_before) tx->dirty = 1;
	(void) st;
}

static void smp_lane_rtcp_leg_add(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t i;
	if (!lane || !leg || leg->rtcp_fd < 0 || !leg->rtcp_tx) return;
	pthread_mutex_lock(&lane->rtcp_legs_mutex);
	for (i = 0; i < lane->rtcp_legs_n; i++) {
		if (lane->rtcp_legs[i] == leg) {
			pthread_mutex_unlock(&lane->rtcp_legs_mutex);
			return;
		}
	}
	if (lane->rtcp_legs_n < SMP_MAX_SLOTS) {
		lane->rtcp_legs[lane->rtcp_legs_n++] = leg;
	}
	pthread_mutex_unlock(&lane->rtcp_legs_mutex);
}

static void smp_lane_rtcp_leg_remove(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t i;
	if (!lane || !leg || !lane->rtcp_legs) return;
	pthread_mutex_lock(&lane->rtcp_legs_mutex);
	for (i = 0; i < lane->rtcp_legs_n; i++) {
		if (lane->rtcp_legs[i] == leg) {
			lane->rtcp_legs[i] = lane->rtcp_legs[lane->rtcp_legs_n - 1];
			lane->rtcp_legs_n--;
			break;
		}
	}
	pthread_mutex_unlock(&lane->rtcp_legs_mutex);
}

static void smp_lane_rtcp_tick_all(smp_lane_t *lane, uint64_t now_ns)
{
	smp_leg_t *chunk[128];
	uint32_t off = 0;
	if (!lane || !lane->rtcp_legs) return;
	if (now_ns - lane->last_rtcp_tick_ns < 10000000ULL) return;
	lane->last_rtcp_tick_ns = now_ns;
	for (;;) {
		uint32_t i, n;
		pthread_mutex_lock(&lane->rtcp_legs_mutex);
		if (off >= lane->rtcp_legs_n) {
			pthread_mutex_unlock(&lane->rtcp_legs_mutex);
			break;
		}
		n = lane->rtcp_legs_n - off;
		if (n > (uint32_t) (sizeof(chunk) / sizeof(chunk[0]))) n = (uint32_t) (sizeof(chunk) / sizeof(chunk[0]));
		for (i = 0; i < n; i++) chunk[i] = lane->rtcp_legs[off + i];
		off += n;
		pthread_mutex_unlock(&lane->rtcp_legs_mutex);
		for (i = 0; i < n; i++) {
			smp_leg_t *leg = chunk[i];
			if (leg && atomic_load_explicit(&leg->state, memory_order_acquire) == SMP_LEG_ACTIVE) {
				smp_leg_rtcp_tick(leg, now_ns);
			}
		}
	}
}

/* ---------------- lane poll/relay ---------------- */

static int smp_addr_equal(const struct sockaddr_storage *a, socklen_t alen,
						  const struct sockaddr_storage *b, socklen_t blen)
{
	if (!a || !b || alen == 0 || blen == 0) return 0;
	if (a->ss_family != b->ss_family) return 0;
	if (a->ss_family == AF_INET) {
		const struct sockaddr_in *sa = (const struct sockaddr_in *) a;
		const struct sockaddr_in *sb = (const struct sockaddr_in *) b;
		return sa->sin_port == sb->sin_port && sa->sin_addr.s_addr == sb->sin_addr.s_addr;
	}
	if (a->ss_family == AF_INET6) {
		const struct sockaddr_in6 *sa = (const struct sockaddr_in6 *) a;
		const struct sockaddr_in6 *sb = (const struct sockaddr_in6 *) b;
		return sa->sin6_port == sb->sin6_port && sa->sin6_scope_id == sb->sin6_scope_id &&
			memcmp(&sa->sin6_addr, &sb->sin6_addr, sizeof(sa->sin6_addr)) == 0;
	}
	return 0;
}

#if defined(__linux__)
static int smp_poll_create(void) { return epoll_create1(0); }
static int smp_poll_add(int pfd, int fd, uint64_t token)
{
	struct epoll_event ev;
	memset(&ev, 0, sizeof(ev));
	ev.events = EPOLLIN;
	ev.data.u64 = token;
	return epoll_ctl(pfd, EPOLL_CTL_ADD, fd, &ev);
}
static int smp_poll_del(int pfd, int fd)
{
	return epoll_ctl(pfd, EPOLL_CTL_DEL, fd, NULL);
}
struct smp_ev { uint64_t token; int fd; };
static int smp_poll_wait(int pfd, struct smp_ev *out, int maxevents, int timeout_ms)
{
	static __thread struct epoll_event *t_evs;
	static __thread int t_cap;
	int n, i, r = -1;
	if (maxevents > t_cap) {
		struct epoll_event *ne = calloc((size_t) maxevents, sizeof(*ne));
		if (!ne) return -1;
		free(t_evs);
		t_evs = ne;
		t_cap = maxevents;
	}
	n = epoll_wait(pfd, t_evs, maxevents, timeout_ms);
	if (n >= 0) {
		for (i = 0; i < n; i++) {
			out[i].token = t_evs[i].data.u64;
			out[i].fd = -1; /* epoll does not return fd; role/slot table owns it */
		}
		r = n;
	}
	return r;
}
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
static int smp_poll_create(void) { return kqueue(); }
static int smp_poll_add(int pfd, int fd, uint64_t token)
{
	struct kevent ke;
	EV_SET(&ke, (uintptr_t) fd, EVFILT_READ, EV_ADD, 0, 0, (void *) (uintptr_t) token);
	return kevent(pfd, &ke, 1, NULL, 0, NULL);
}
static int smp_poll_del(int pfd, int fd)
{
	struct kevent ke;
	EV_SET(&ke, (uintptr_t) fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
	return kevent(pfd, &ke, 1, NULL, 0, NULL);
}
struct smp_ev { uint64_t token; int fd; };
static int smp_poll_wait(int pfd, struct smp_ev *out, int maxevents, int timeout_ms)
{
	static __thread struct kevent *t_evs;
	static __thread int t_cap;
	struct timespec ts;
	int n, i, r = -1;
	if (maxevents > t_cap) {
		struct kevent *ne = calloc((size_t) maxevents, sizeof(*ne));
		if (!ne) return -1;
		free(t_evs);
		t_evs = ne;
		t_cap = maxevents;
	}
	ts.tv_sec = timeout_ms / 1000;
	ts.tv_nsec = (long) (timeout_ms % 1000) * 1000000L;
	n = kevent(pfd, NULL, 0, t_evs, maxevents, &ts);
	if (n >= 0) {
		for (i = 0; i < n; i++) {
			out[i].token = (uint64_t) (uintptr_t) t_evs[i].udata;
			out[i].fd = (int) t_evs[i].ident;
		}
		r = n;
	}
	return r;
}
#else
struct smp_ev { uint64_t token; int fd; };
static int smp_poll_create(void) { return -1; }
static int smp_poll_add(int pfd, int fd, uint64_t token) { (void)pfd; (void)fd; (void)token; return -1; }
static int smp_poll_del(int pfd, int fd) { (void)pfd; (void)fd; return -1; }
static int smp_poll_wait(int pfd, struct smp_ev *out, int maxevents, int timeout_ms)
{ (void)pfd; (void)out; (void)maxevents; (void)timeout_ms; return -1; }
#endif

static uint32_t smp_lane_alloc_slot(smp_lane_t *lane, int fd, uint32_t role, uint32_t leg_slot,
									uint64_t *token_out)
{
	uint32_t i;
	uint64_t gen;
	for (i = 1; i < SMP_MAX_SLOTS; i++) {
		smp_slot_entry_t *e = &lane->slots[i];
		uint32_t expected = SMP_SLOT_FREE;
		if (!atomic_compare_exchange_strong_explicit(&e->state, &expected, SMP_SLOT_RETIRED,
													 memory_order_acq_rel, memory_order_acquire)) {
			continue;
		}
		gen = atomic_fetch_add_explicit(&e->generation, 1, memory_order_acq_rel) + 1;
		gen &= SMP_GEN_MASK;
		if (gen == 0) {
			gen = 1;
			atomic_store_explicit(&e->generation, gen, memory_order_release);
		}
		atomic_store_explicit(&e->fd, (uint32_t) fd, memory_order_relaxed);
		atomic_store_explicit(&e->leg_slot, leg_slot, memory_order_relaxed);
		atomic_store_explicit(&e->role, role, memory_order_relaxed);
		atomic_store_explicit(&e->registered_fd, fd, memory_order_relaxed);
		if (lane->backend == 0 &&
			smp_poll_add(lane->epfd, fd, SMP_TOKEN_MAKE(i, role, gen)) != 0) {
			atomic_store_explicit(&e->state, SMP_SLOT_FREE, memory_order_release);
			return 0;
		}
		if (token_out) *token_out = SMP_TOKEN_MAKE(i, role, gen);
		return i;
	}
	return 0;
}

SWITCH_DECLARE(switch_status_t) smp_lane_init(smp_lane_t *lane, uint32_t idx, uint32_t max_events)
{
	int fds[2];
	smp_slot_entry_t *e0;
	uint64_t tok0;
	if (!lane || idx >= SMP_MAX_LANES) return SWITCH_STATUS_FALSE;
	memset(lane, 0, sizeof(*lane));
	lane->lane_idx = idx;
	lane->epfd = smp_poll_create();
	if (lane->epfd < 0) return SWITCH_STATUS_GENERR;
	if (pipe(fds) != 0) {
		close(lane->epfd);
		lane->epfd = -1;
		return SWITCH_STATUS_GENERR;
	}
	fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
	fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
	lane->wake_rd = fds[0];
	lane->wake_wr = fds[1];
	if (max_events < 64) max_events = 64;
	if (max_events > 1024) max_events = 1024;
	lane->max_events = max_events;
	lane->backend = g_plane_cfg.backend;
	pthread_mutex_init(&lane->remove_mutex, NULL);
	lane->remove_q_n = 0;
	pthread_mutex_init(&lane->add_mutex, NULL);
	lane->add_q_n = 0;
	lane->uring_ctx = NULL;
	lane->slots = calloc(SMP_MAX_SLOTS, sizeof(*lane->slots));
	lane->legs = calloc(SMP_MAX_SLOTS, sizeof(*lane->legs));
	lane->rtcp_legs = calloc(SMP_MAX_SLOTS, sizeof(*lane->rtcp_legs));
	lane->active_legs = calloc(SMP_MAX_SLOTS, sizeof(*lane->active_legs));
	lane->add_q = calloc(SMP_MAX_SLOTS, sizeof(*lane->add_q));
	lane->remove_q = calloc(SMP_MAX_SLOTS, sizeof(*lane->remove_q));
	if (!lane->slots || !lane->legs || !lane->rtcp_legs || !lane->active_legs ||
		!lane->add_q || !lane->remove_q) {
		free(lane->slots);
		free(lane->legs);
		free(lane->rtcp_legs);
		free(lane->active_legs);
		free(lane->add_q);
		free(lane->remove_q);
		close(lane->epfd);
		close(lane->wake_rd);
		close(lane->wake_wr);
		memset(lane, 0, sizeof(*lane));
		lane->epfd = lane->wake_rd = lane->wake_wr = -1;
		return SWITCH_STATUS_GENERR;
	}
	if (smp_mpsc_init(&lane->key_ring, 128) != SWITCH_STATUS_SUCCESS ||
		smp_mpsc_init(&lane->normal_ring, 256) != SWITCH_STATUS_SUCCESS) {
		smp_mpsc_destroy(&lane->key_ring);
		smp_mpsc_destroy(&lane->normal_ring);
		free(lane->slots);
		free(lane->legs);
		free(lane->rtcp_legs);
		free(lane->active_legs);
		free(lane->add_q);
		free(lane->remove_q);
		close(lane->epfd);
		close(lane->wake_rd);
		close(lane->wake_wr);
		return SWITCH_STATUS_GENERR;
	}
	pthread_mutex_init(&lane->rtcp_legs_mutex, NULL);
	lane->rtcp_legs_n = 0;
	pthread_mutex_init(&lane->active_legs_mutex, NULL);
	lane->active_legs_n = 0;
	lane->last_rtcp_tick_ns = 0;
	atomic_init(&lane->stop, 0);
	atomic_init(&lane->drain, 0);
	atomic_init(&lane->remove_retry, 0);
	atomic_init(&lane->thread_exited, 0);
	atomic_init(&lane->heartbeat_ns, smp_now_mono_ns());
	atomic_init(&lane->stats_req_pending, 0);
	atomic_init(&lane->coord_token, 1);
	atomic_init(&lane->coord_owner, 0);
	e0 = &lane->slots[0];
	atomic_init(&e0->state, SMP_SLOT_RETIRED);
	atomic_init(&e0->fd, (uint32_t) lane->wake_rd);
	atomic_init(&e0->leg_slot, 0);
	atomic_init(&e0->role, SMP_ROLE_CONTROL_FD);
	atomic_init(&e0->generation, 1);
	atomic_init(&e0->registered_fd, lane->wake_rd);
	tok0 = SMP_TOKEN_MAKE(0, SMP_ROLE_CONTROL_FD, 1);
	if (smp_poll_add(lane->epfd, lane->wake_rd, tok0) != 0) {
		smp_mpsc_destroy(&lane->key_ring);
		smp_mpsc_destroy(&lane->normal_ring);
		pthread_mutex_destroy(&lane->rtcp_legs_mutex);
		pthread_mutex_destroy(&lane->active_legs_mutex);
		free(lane->slots);
		free(lane->legs);
		free(lane->rtcp_legs);
		free(lane->active_legs);
		free(lane->add_q);
		free(lane->remove_q);
		close(lane->epfd);
		close(lane->wake_rd);
		close(lane->wake_wr);
		return SWITCH_STATUS_GENERR;
	}
	atomic_store_explicit(&e0->state, SMP_SLOT_ACTIVE, memory_order_release);
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) smp_lane_destroy(smp_lane_t *lane)
{
	uint32_t i;
	int had_uring = 0;
	if (!lane) return;
	if (lane->started) smp_lane_stop(lane);
	if (lane->uring_ctx) {
		had_uring = 1;
#if defined(__linux__)
		smp_uring_destroy_lane(lane);
#endif
	}
	if (lane->slots) {
		for (i = 1; i < SMP_MAX_SLOTS; i++) {
			smp_slot_entry_t *e = &lane->slots[i];
			uint32_t st = atomic_load_explicit(&e->state, memory_order_acquire);
			if (st == SMP_SLOT_ACTIVE || st == SMP_SLOT_RETIRED || st == SMP_SLOT_QUARANTINE) {
				int fd = atomic_load_explicit(&e->registered_fd, memory_order_relaxed);
				if (fd >= 0) smp_poll_del(lane->epfd, fd);
				if (atomic_load_explicit(&e->role, memory_order_relaxed) == SMP_ROLE_RTP_INOUT && lane->legs) {
					smp_leg_t *leg = __atomic_exchange_n(&lane->legs[i], (smp_leg_t *) NULL, __ATOMIC_ACQ_REL);
					if (leg) {
						if (leg->uring) {
							if (!had_uring) free(leg->uring);
							leg->uring = NULL;
						}
						if (leg->uring_rtcp) {
							free(leg->uring_rtcp);
							leg->uring_rtcp = NULL;
						}
						{
							int had_op = leg->uring_op_ref;
							leg->uring_op_ref = 0;
							smp_leg_release(leg); /* lane active reference */
							if (had_op) smp_leg_release(leg); /* operation reference */
						}
					}
				}
				atomic_store_explicit(&e->state, SMP_SLOT_FREE, memory_order_release);
			}
		}
	}
	if (lane->remove_q) {
		int qi;
		for (qi = 0; qi < lane->remove_q_n; qi++) {
			if (lane->remove_q[qi]) smp_leg_release(lane->remove_q[qi]);
		}
		lane->remove_q_n = 0;
	}
	smp_mpsc_destroy(&lane->key_ring);
	smp_mpsc_destroy(&lane->normal_ring);
	free(lane->slots);
	free(lane->legs);
	free(lane->rtcp_legs);
	free(lane->active_legs);
	free(lane->add_q);
	free(lane->remove_q);
	pthread_mutex_destroy(&lane->rtcp_legs_mutex);
	pthread_mutex_destroy(&lane->active_legs_mutex);
	if (lane->epfd >= 0) close(lane->epfd);
	if (lane->wake_rd >= 0) close(lane->wake_rd);
	if (lane->wake_wr >= 0) close(lane->wake_wr);
	memset(lane, 0, sizeof(*lane));
	lane->epfd = lane->wake_rd = lane->wake_wr = -1;
}

SWITCH_DECLARE(void) smp_lane_wake(smp_lane_t *lane)
{
	unsigned char b = 1;
	if (!lane || lane->wake_wr < 0) return;
	if (write(lane->wake_wr, &b, 1) < 0) {
		/* EAGAIN means already readable */
	}
}

SWITCH_DECLARE(uint64_t) smp_lane_heartbeat(const smp_lane_t *lane)
{
	if (!lane) return 0;
	return atomic_load_explicit(&lane->heartbeat_ns, memory_order_acquire);
}

static void smp_lane_publish_totals(smp_lane_t *lane)
{
	if (!lane) return;
	atomic_store_explicit(&lane->pub_rx_valid, lane->stat_rx_valid, memory_order_relaxed);
	atomic_store_explicit(&lane->pub_tx_attempt, lane->stat_tx_attempt, memory_order_relaxed);
	atomic_store_explicit(&lane->pub_tx_success, lane->stat_tx_success, memory_order_relaxed);
	atomic_store_explicit(&lane->pub_tx_drop, lane->stat_tx_drop, memory_order_relaxed);
}

static void smp_lane_process_rtp(smp_lane_t *lane, smp_leg_t *leg, int fd)
{
	unsigned char buf[SMP_MAX_RTCP_EVENT_BYTES];
	struct sockaddr_storage from;
	struct msghdr mh;
	struct iovec iov;
	socklen_t flen = sizeof(from);
	uint64_t now_ns;
	uint32_t seq, ssrc, ts, in_seq, in_ssrc, in_ts;
	ssize_t n;
	smp_leg_t *out;
	if (!leg) return;
	memset(&from, 0, sizeof(from));
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_name = &from;
	mh.msg_namelen = sizeof(from);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	n = recvmsg(fd, &mh, MSG_DONTWAIT);
	if (n < 0) {
		(void) smp_leg_socket_error(leg, errno, &leg->uring_rtp_errors);
		return;
	}
	flen = mh.msg_namelen;
	leg->uring_rtp_errors = 0;
	if (leg->hot.downgrade_reason & (SMP_FAULT_BAD_PT | SMP_FAULT_PAYLOAD_LEN)) {
		leg->hot.quiesce_drops++;
		return;
	}
	if ((mh.msg_flags & MSG_TRUNC) || (size_t) n > sizeof(buf)) {
		leg->hot.oversize_drops++;
		return;
	}
	if (n < 12) {
		leg->hot.short_drops++;
		return;
	}
	if ((buf[0] >> 6) != 2u) {
		leg->hot.bad_version++;
		return;
	}
	if (!smp_addr_equal(&leg->peer_addr, leg->peer_addr_len, &from, flen)) {
		leg->hot.source_drops++;
		return;
	}
	if ((buf[0] & 0x3fu) != 0u) {
		leg->hot.bad_ccxp++;
		return;
	}
	if ((buf[1] & 0x7fu) != leg->pt) {
		leg->hot.bad_pt++;
		(void) smp_leg_note_bad_header(leg, 0);
		return;
	}
	if (n != (ssize_t) (12 + leg->frame_len)) {
		leg->hot.bad_frame_len++;
		(void) smp_leg_note_bad_header(leg, 1);
		return;
	}
	now_ns = smp_now_mono_ns();
	in_seq = ((uint32_t) buf[2] << 8) | (uint32_t) buf[3];
	in_ssrc = ((uint32_t) buf[8] << 24) | ((uint32_t) buf[9] << 16) |
		((uint32_t) buf[10] << 8) | (uint32_t) buf[11];
	in_ts = ((uint32_t) buf[4] << 24) | ((uint32_t) buf[5] << 16) |
		((uint32_t) buf[6] << 8) | (uint32_t) buf[7];
	smp_leg_track_in_ssrc(leg, in_ssrc);
	leg->hot.last_in_seq = in_seq;
	leg->hot.last_in_seq_valid = 1;
	leg->hot.last_in_ts = in_ts;
	leg->hot.inbound_packets++;
	leg->hot.inbound_bytes += (uint64_t) n;
	leg->hot.last_rx_ns = now_ns;
	smp_leg_mark_activity(leg, now_ns);
	smp_leg_rtcp_rx_rtp(leg, in_ssrc, in_seq, in_ts, now_ns);
	lane->stat_rx_valid++;
	lane->stat_tx_attempt++;
	out = leg->partner;
	if (!out) return;
	seq = (++out->hot.next_seq) & 0xffffu;
	ssrc = out->hot.ssrc;
	ts = ((uint32_t) buf[4] << 24) | ((uint32_t) buf[5] << 16) |
		((uint32_t) buf[6] << 8) | (uint32_t) buf[7];
	out->hot.last_sent_ts = ts;
	buf[2] = (unsigned char) ((seq >> 8) & 0xff);
	buf[3] = (unsigned char) (seq & 0xff);
	buf[8] = (unsigned char) ((ssrc >> 24) & 0xff);
	buf[9] = (unsigned char) ((ssrc >> 16) & 0xff);
	buf[10] = (unsigned char) ((ssrc >> 8) & 0xff);
	buf[11] = (unsigned char) (ssrc & 0xff);
	if (out->peer_addr_len > 0) {
		ssize_t sent = sendto(out->sock_fd, buf, (size_t) n, MSG_DONTWAIT,
							  (struct sockaddr *) &out->peer_addr, out->peer_addr_len);
		if (sent == n) {
			lane->stat_tx_success++;
			out->send_errors = 0;
			out->hot.outbound_packets++;
			out->hot.outbound_bytes += (uint64_t) n;
			out->hot.last_tx_ns = smp_now_mono_ns();
			if (out->rtcp_tx && out->rtcp_tx->enabled) {
				out->rtcp_tx->stats.sent_pkt_count++;
				out->rtcp_tx->dirty = 1;
			}
		} else {
			lane->stat_tx_drop++;
			out->hot.tx_drops++;
			if (sent < 0) {
				(void) smp_leg_socket_error(out, errno, &out->send_errors);
			}
		}
	}
	(void) lane;
}

SWITCH_DECLARE(int) smp_rtcp_validate_datagram(const unsigned char *data, uint32_t len, uint32_t *fresh_out)
{
	uint32_t off = 0;
	uint32_t fresh = 0;
	if (!data || len < 12u || len > SWITCH_MEDIA_PLANE_RTCP_EVENT_MAX || !fresh_out) return 0;
	while (off + 4 <= len) {
		uint32_t plen;
		uint32_t rc;
		uint8_t pt;
		if ((data[off] >> 6) != 2u) return 0;
		pt = data[off + 1];
		if (pt < 195 || pt > 209) return 0;
		plen = (((uint32_t) data[off + 2] << 8) | (uint32_t) data[off + 3]) * 4u + 4u;
		if (plen < 4u || plen > len - off) return 0;
		{
			uint32_t min_len = 4u;
			if (pt == 200 || pt == 201) {
				rc = (uint32_t) (data[off] & 0x1fu);
				min_len = pt == 200 ? 28u + rc * 24u : 8u + rc * 24u;
				if (plen < min_len) return 0;
				fresh = 1;
			}
			if (data[off] & 0x20u) {
				uint32_t pad, k;
				if (off + plen != len) return 0;
				pad = data[off + plen - 1];
				if (pad < 1u || pad > plen - min_len) return 0;
				for (k = off + plen - pad; k + 1u < off + plen; k++) {
					if (data[k] != 0) return 0;
				}
			}
		}
		off += plen;
	}
	if (off != len) return 0;
	*fresh_out = fresh;
	return 1;
}

static void smp_leg_handle_rtcp(smp_leg_t *leg, const unsigned char *data, uint32_t len,
								const struct sockaddr_storage *from, socklen_t flen)
{
	smp_rtcp_event_t ev;
	uint32_t fresh = 0;
	if (!leg || !data) return;
	if (len > (uint32_t) sizeof(ev.data)) {
		leg->hot.oversize_drops++;
		return;
	}
	if (from && flen > 0 && leg->rtcp_peer_addr_len &&
		!smp_addr_equal(&leg->rtcp_peer_addr, leg->rtcp_peer_addr_len, from, flen)) {
		leg->hot.source_drops++;
		return;
	}
	if (!smp_rtcp_validate_datagram(data, len, &fresh)) {
		leg->hot.rx_drops++;
		return;
	}
	smp_leg_rtcp_parse_rx(leg, data, len);
	smp_leg_mark_activity(leg, smp_now_mono_ns());
	if (!fresh) return;
	memset(&ev, 0, sizeof(ev));
	memcpy(ev.data, data, len);
	ev.len = len;
	ev.fresh = fresh;
	ev.rtp_ts = leg->hot.last_in_ts;
	if (from && flen > 0) {
		ev.addrlen = (uint32_t) (flen <= (socklen_t) sizeof(ev.src) ? flen : (socklen_t) sizeof(ev.src));
		memcpy(ev.src, from, ev.addrlen);
	}
	if (!smp_rtcp_ring_push(&leg->rtcp_ring, &ev)) {
		/* Ring is full: count/drop the triggering datagram and request downgrade
		 * (v4.2 §3); queued FIFO entries remain drainable by the session. */
		leg->hot.rtcp_event_drops++;
		leg->hot.downgrade_reason |= SMP_FAULT_RTCP_OVERFLOW;
		if (leg->partner) leg->partner->hot.downgrade_reason |= SMP_FAULT_RTCP_OVERFLOW;
		smp_leg_publish_pair(leg);
		if (leg->wake) smp_wake_signal(leg->wake, SMP_PENDING_FAULT, SMP_FAULT_RTCP_OVERFLOW);
	} else if (leg->wake) {
		smp_wake_signal(leg->wake, SMP_PENDING_RTCP_EVENT, 0);
	}
}

static void smp_lane_process_rtcp(smp_lane_t *lane, smp_leg_t *leg, int fd)
{
	unsigned char buf[SMP_MAX_RTCP_EVENT_BYTES];
	struct sockaddr_storage from;
	struct msghdr mh;
	struct iovec iov;
	ssize_t n;
	if (!leg) return;
	memset(&from, 0, sizeof(from));
	memset(&mh, 0, sizeof(mh));
	iov.iov_base = buf;
	iov.iov_len = sizeof(buf);
	mh.msg_name = &from;
	mh.msg_namelen = sizeof(from);
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	n = recvmsg(fd, &mh, MSG_DONTWAIT);
	if (n < 0) {
		(void) smp_leg_socket_error(leg, errno, &leg->uring_rtcp_errors);
		return;
	}
	if (n == 0) return;
	leg->uring_rtcp_errors = 0;
	if (mh.msg_flags & MSG_TRUNC) {
		leg->hot.oversize_drops++;
		return;
	}
	smp_leg_handle_rtcp(leg, buf, (uint32_t) n, &from, mh.msg_namelen);
	(void) lane;
}

static void *smp_lane_thread(void *arg)
{
	smp_lane_t *lane = arg;
	struct smp_ev *evs = calloc(lane->max_events, sizeof(*evs));
	unsigned char drainbuf[64];
	if (!evs) {
		atomic_store_explicit(&lane->thread_exited, 1, memory_order_release);
		return NULL;
	}
	while (!atomic_load_explicit(&lane->stop, memory_order_acquire)) {
		int nr, i;
		atomic_store_explicit(&lane->heartbeat_ns, smp_now_mono_ns(), memory_order_release);
		nr = smp_poll_wait(lane->epfd, evs, (int) lane->max_events, 10);
		if (nr < 0) {
			if (errno == EINTR) continue;
			break;
		}
		for (i = 0; i < nr; i++) {
			uint64_t tok = evs[i].token;
			uint32_t slot = SMP_TOKEN_SLOT(tok);
			uint32_t role = SMP_TOKEN_ROLE(tok);
			uint64_t gen = SMP_TOKEN_GEN(tok);
			smp_slot_entry_t *entry;
			int fd;
			smp_leg_t *leg = NULL;
			if (slot >= SMP_MAX_SLOTS) continue;
			entry = &lane->slots[slot];
			if (!smp_token_valid(entry, slot, role, gen, -1)) {
				continue;
			}
			fd = atomic_load_explicit(&entry->registered_fd, memory_order_relaxed);
#if !defined(__linux__)
			if (evs[i].fd >= 0 && evs[i].fd != fd) continue;
#endif
			if (role == SMP_ROLE_CONTROL_FD) {
				while (read(lane->wake_rd, drainbuf, sizeof(drainbuf)) > 0) {
				}
				continue;
			}
			leg = lane->legs[slot];
			if (!leg) continue;
			if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) continue;
			if (role == SMP_ROLE_RTP_INOUT) {
				smp_lane_process_rtp(lane, leg, fd);
				if (slot < SMP_MAX_SLOTS && lane->legs[slot]) {
					smp_leg_t *partner = leg->partner;
					smp_leg_publish(leg);
					if (partner) smp_leg_publish(partner);
				}
			} else if (role == SMP_ROLE_RTCP_INPUT) {
				smp_lane_process_rtcp(lane, leg, fd);
				if (slot < SMP_MAX_SLOTS && lane->legs[slot]) {
					smp_leg_t *partner = leg->partner;
					smp_leg_publish(leg);
					if (partner) smp_leg_publish(partner);
				}
			}
		}
		smp_lane_publish_totals(lane);
		{
			smp_leg_t *rq[64];
			int rqn = 0, ri;
			pthread_mutex_lock(&lane->remove_mutex);
			rqn = lane->remove_q_n;
			if (rqn > 64) rqn = 64;
			for (ri = 0; ri < rqn; ri++) rq[ri] = lane->remove_q[ri];
			if (lane->remove_q_n > rqn) {
				memmove(lane->remove_q, lane->remove_q + rqn,
						(size_t) (lane->remove_q_n - rqn) * sizeof(*lane->remove_q));
			}
			lane->remove_q_n -= rqn;
			pthread_mutex_unlock(&lane->remove_mutex);
			for (ri = 0; ri < rqn; ri++) {
				smp_leg_t *rl = rq[ri];
				uint32_t slots[2] = { rl->rtp_slot, rl->rtcp_slot };
				int si;
				for (si = 0; si < 2; si++) {
					uint32_t sl = slots[si];
					if (sl > 0 && sl < SMP_MAX_SLOTS) {
						smp_slot_entry_t *se = &lane->slots[sl];
						int sf = atomic_load_explicit(&se->registered_fd, memory_order_relaxed);
						atomic_store_explicit(&se->state, SMP_SLOT_RETIRED, memory_order_release);
						if (sf >= 0) smp_poll_del(lane->epfd, sf);
						if (lane->legs[sl] == rl) lane->legs[sl] = NULL;
						atomic_store_explicit(&se->state, SMP_SLOT_FREE, memory_order_release);
					}
				}
				atomic_store_explicit(&rl->state, SMP_LEG_REMOVED, memory_order_release);
				smp_lane_active_leg_remove(lane, rl);
				smp_lane_rtcp_leg_remove(lane, rl);
				smp_leg_release(rl); /* lane active reference */
				smp_leg_release(rl); /* remove queue reference */
			}
		}
		smp_lane_rtcp_tick_all(lane, smp_now_mono_ns());
	}
	free(evs);
	atomic_store_explicit(&lane->thread_exited, 1, memory_order_release);
	return NULL;
}


#if defined(__linux__)
typedef struct smp_uring_leg {
	/* Phase 1 allowlist is fixed 172-byte PCMU/PCMA 20ms RTP; keeping the
	 * receive buffer at 172 bytes lets the hot metadata share its last cache
	 * line and keeps the per-lane leg arena L2-resident.  Larger datagrams
	 * are returned with MSG_TRUNC and dropped as oversize. */
	unsigned char buf[172];
	uint16_t out_slot;
	uint16_t send_len;
	uint64_t rx_ns;
	smp_leg_t *out_leg;
	uint64_t out_gen;
} smp_uring_leg_t;

typedef struct smp_uring_rtcp {
	unsigned char buf[SMP_MAX_RTCP_EVENT_BYTES];
} smp_uring_rtcp_t;

#define SMP_URING_BIT_RTP_RECV  (1u << 0)
#define SMP_URING_BIT_SEND      (1u << 1)
#define SMP_URING_BIT_RTCP_RECV (1u << 2)

typedef struct smp_uring {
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
	smp_uring_leg_t *leg_pool;
	uint32_t *leg_free;
	uint32_t leg_pool_cap;
	uint32_t leg_free_n;
	void *leg_pool_raw;
	size_t leg_pool_bytes;
	struct timespec ts;
	int wake_armed;
	int timeout_armed;
	uint64_t batch_now_ns;
} smp_uring_t;

#ifndef IORING_SETUP_COOP_TASKRUN
#define IORING_SETUP_COOP_TASKRUN (1U << 8)
#endif

static int smp_uring_init(smp_uring_t *u, unsigned entries)
{
	struct io_uring_params p;
	size_t sq_sz, cq_sz;
	int fd;
	memset(u, 0, sizeof(*u));
	memset(&p, 0, sizeof(p));
	/* Run io_uring task_work cooperatively in the submitting lane instead of
	 * raising IPIs for every completion; kernels before 5.19 reject the flag
	 * with EINVAL, so retry once without it. */
	p.flags = IORING_SETUP_COOP_TASKRUN;
	fd = (int) syscall(__NR_io_uring_setup, entries, &p);
	if (fd < 0 && errno == EINVAL) {
		memset(&p, 0, sizeof(p));
		fd = (int) syscall(__NR_io_uring_setup, entries, &p);
	}
	if (fd < 0) return -1;
	u->fd = fd;
	u->entries = p.sq_entries;
	sq_sz = p.sq_off.array + p.sq_entries * sizeof(unsigned);
	cq_sz = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		if (cq_sz > sq_sz) sq_sz = cq_sz;
	}
	u->sq_ring_sz = sq_sz;
	u->cq_ring_sz = cq_sz;
	u->sq_ring = mmap(0, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
	if (u->sq_ring == MAP_FAILED) goto fail;
	if (p.features & IORING_FEAT_SINGLE_MMAP) {
		u->cq_ring = u->sq_ring;
	} else {
		u->cq_ring = mmap(0, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
		if (u->cq_ring == MAP_FAILED) goto fail;
	}
	u->sqes_mem_sz = p.sq_entries * sizeof(struct io_uring_sqe);
	u->sqes_mem = mmap(0, u->sqes_mem_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
	if (u->sqes_mem == MAP_FAILED) goto fail;
	u->sq_head = (unsigned *) ((char *) u->sq_ring + p.sq_off.head);
	u->sq_tail = (unsigned *) ((char *) u->sq_ring + p.sq_off.tail);
	u->sq_mask = (unsigned *) ((char *) u->sq_ring + p.sq_off.ring_mask);
	u->sq_array = (unsigned *) ((char *) u->sq_ring + p.sq_off.array);
	u->sqes = (struct io_uring_sqe *) u->sqes_mem;
	u->cq_head = (unsigned *) ((char *) u->cq_ring + p.cq_off.head);
	u->cq_tail = (unsigned *) ((char *) u->cq_ring + p.cq_off.tail);
	u->cq_mask = (unsigned *) ((char *) u->cq_ring + p.cq_off.ring_mask);
	u->cqes = (struct io_uring_cqe *) ((char *) u->cq_ring + p.cq_off.cqes);
	atomic_store_explicit((_Atomic unsigned *) u->sq_head, 0, memory_order_relaxed);
	atomic_store_explicit((_Atomic unsigned *) u->sq_tail, 0, memory_order_relaxed);
	atomic_store_explicit((_Atomic unsigned *) u->cq_head, 0, memory_order_relaxed);
	atomic_store_explicit((_Atomic unsigned *) u->cq_tail, 0, memory_order_relaxed);
	u->sq_tail_local = 0;
	return 0;
fail:
	if (u->sqes_mem && u->sqes_mem != MAP_FAILED) munmap(u->sqes_mem, u->sqes_mem_sz);
	if (u->cq_ring && u->cq_ring != MAP_FAILED && u->cq_ring != u->sq_ring) munmap(u->cq_ring, u->cq_ring_sz);
	if (u->sq_ring && u->sq_ring != MAP_FAILED) munmap(u->sq_ring, u->sq_ring_sz);
	if (fd >= 0) close(fd);
	memset(u, 0, sizeof(*u));
	u->fd = -1;
	return -1;
}


static smp_uring_leg_t *smp_uring_alloc_ul(smp_uring_t *u)
{
	smp_uring_leg_t *ul;
	if (u && u->leg_free_n > 0) {
		uint32_t idx = u->leg_free[--u->leg_free_n];
		ul = &u->leg_pool[idx];
		ul->out_slot = 0;
		ul->send_len = 0;
		ul->rx_ns = 0;
		return ul;
	}
	return calloc(1, sizeof(*ul));
}

static void smp_uring_free_ul(smp_uring_t *u, smp_uring_leg_t *ul)
{
	if (!ul) return;
	if (u && u->leg_pool && ul >= u->leg_pool && ul < u->leg_pool + u->leg_pool_cap) {
		uint32_t idx = (uint32_t) (ul - u->leg_pool);
		if (u->leg_free_n < u->leg_pool_cap) u->leg_free[u->leg_free_n++] = idx;
		return;
	}
	free(ul);
}

static void smp_uring_exit(smp_uring_t *u)
{
	if (!u) return;
	if (u->sqes_mem && u->sqes_mem != MAP_FAILED) munmap(u->sqes_mem, u->sqes_mem_sz);
	if (u->cq_ring && u->cq_ring != MAP_FAILED && u->cq_ring != u->sq_ring) munmap(u->cq_ring, u->cq_ring_sz);
	if (u->sq_ring && u->sq_ring != MAP_FAILED) munmap(u->sq_ring, u->sq_ring_sz);
	if (u->fd >= 0) close(u->fd);
	if (u->leg_pool_raw) munmap(u->leg_pool_raw, u->leg_pool_bytes);
	free(u->leg_free);
	free(u);
}

static struct io_uring_sqe *smp_uring_get_sqe(smp_uring_t *u)
{
	unsigned tail = u->sq_tail_local;
	unsigned head = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
	unsigned idx;
	struct io_uring_sqe *sqe;
	if (tail - head >= u->entries) return NULL;
	idx = tail & *u->sq_mask;
	sqe = &u->sqes[idx];
	memset(sqe, 0, sizeof(*sqe));
	u->sq_array[idx] = idx;
	u->sq_tail_local = tail + 1;
	u->queued++;
	return sqe;
}

static int smp_uring_submit(smp_uring_t *u)
{
	int spins = 0;
	if (!u || u->queued == 0) return 0;
	atomic_store_explicit((_Atomic unsigned *) u->sq_tail, u->sq_tail_local, memory_order_release);
	while (u->queued > 0) {
		unsigned want = u->queued;
		unsigned sqh;
		int ret = (int) syscall(__NR_io_uring_enter, u->fd, want, 0, 0, NULL, 0);
		if (ret < 0) {
			if (errno == EINTR && ++spins < 1024) continue;
			sqh = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
			if (u->sq_tail_local >= sqh && u->sq_tail_local - sqh <= u->entries) {
				u->queued = u->sq_tail_local - sqh;
			}
			return -1;
		}
		sqh = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
		if (u->sq_tail_local >= sqh && u->sq_tail_local - sqh <= u->entries) {
			u->queued = u->sq_tail_local - sqh;
		}
		if (u->queued > 0 && ++spins < 1024) continue;
		if (u->queued > 0) return -1;
	}
	return 0;
}

static int smp_uring_get_sqe_retry(smp_uring_t *u, struct io_uring_sqe **out)
{
	*out = smp_uring_get_sqe(u);
	if (*out) return 0;
	if (smp_uring_submit(u) != 0) return -1;
	*out = smp_uring_get_sqe(u);
	return *out ? 0 : -1;
}

static int smp_uring_ensure_sqes(smp_uring_t *u, unsigned need)
{
	unsigned head;
	if (!u) return -1;
	head = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
	if (u->entries - (u->sq_tail_local - head) >= need) return 0;
	if (smp_uring_submit(u) != 0) return -1;
	head = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
	return (u->entries - (u->sq_tail_local - head) >= need) ? 0 : -1;
}

static int smp_uring_arm_recv(smp_lane_t *lane, smp_leg_t *leg, uint32_t slot)
{
	smp_uring_t *u = lane->uring_ctx;
	smp_uring_leg_t *ul = leg->uring;
	struct io_uring_sqe *sqe;
	uint64_t ud;
	if (!u || !ul) return -1;
	if (smp_uring_get_sqe_retry(u, &sqe) != 0) return -1;
	ud = ((uint64_t) (uintptr_t) leg) | 0u;
	sqe->opcode = IORING_OP_RECV;
	sqe->fd = leg->sock_fd;
	sqe->addr = (unsigned long) ul->buf;
	sqe->len = sizeof(ul->buf);
	sqe->msg_flags = MSG_TRUNC;
	sqe->user_data = ud;
	(void) slot;
	return 0;
}

static int smp_uring_arm_rtcp_recv(smp_lane_t *lane, smp_leg_t *leg)
{
	smp_uring_t *u = lane->uring_ctx;
	smp_uring_rtcp_t *ur = leg ? leg->uring_rtcp : NULL;
	struct io_uring_sqe *sqe;
	if (!u || !ur || leg->rtcp_fd < 0) return -1;
	if (smp_uring_get_sqe_retry(u, &sqe) != 0) return -1;
	sqe->opcode = IORING_OP_RECV;
	sqe->fd = leg->rtcp_fd;
	sqe->addr = (unsigned long) ur->buf;
	sqe->len = sizeof(ur->buf);
	sqe->msg_flags = MSG_TRUNC;
	sqe->user_data = ((uint64_t) (uintptr_t) leg) | 5u;
	return 0;
}

static void smp_uring_mark_armed(smp_leg_t *leg, uint8_t bit)
{
	if (!(leg->uring_kinds & bit)) {
		leg->uring_kinds |= bit;
		leg->uring_inflight++;
	}
}

static void smp_uring_clear_armed(smp_leg_t *leg, uint8_t bit)
{
	if (leg->uring_kinds & bit) {
		leg->uring_kinds &= (uint8_t) ~bit;
		if (leg->uring_inflight > 0) leg->uring_inflight--;
	}
}

static int smp_uring_try_arm_rtp(smp_lane_t *lane, smp_leg_t *leg)
{
	smp_uring_t *u = lane ? lane->uring_ctx : NULL;
	if (!u || !leg) return 0;
	if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) return 0;
	if (leg->uring_kinds & SMP_URING_BIT_RTP_RECV) {
		leg->uring_rtp_pending = 0;
		return 1;
	}
	if (!leg->uring) leg->uring = smp_uring_alloc_ul(u);
	if (!leg->uring || smp_uring_arm_recv(lane, leg, leg->rtp_slot) != 0) {
		leg->uring_rtp_pending = 1;
		return 0;
	}
	leg->uring_rtp_pending = 0;
	smp_uring_mark_armed(leg, SMP_URING_BIT_RTP_RECV);
	return 1;
}

static int smp_uring_try_arm_rtcp(smp_lane_t *lane, smp_leg_t *leg)
{
	smp_uring_t *u = lane ? lane->uring_ctx : NULL;
	if (!u || !leg) return 0;
	if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) return 0;
	if (leg->rtcp_fd < 0) return 1;
	if (leg->uring_kinds & SMP_URING_BIT_RTCP_RECV) {
		leg->uring_rtcp_pending = 0;
		return 1;
	}
	if (!leg->uring_rtcp) leg->uring_rtcp = calloc(1, sizeof(smp_uring_rtcp_t));
	if (!leg->uring_rtcp || smp_uring_arm_rtcp_recv(lane, leg) != 0) {
		leg->uring_rtcp_pending = 1;
		return 0;
	}
	leg->uring_rtcp_pending = 0;
	smp_uring_mark_armed(leg, SMP_URING_BIT_RTCP_RECV);
	return 1;
}

static int smp_uring_prep_send_recv_pair(smp_lane_t *lane, smp_leg_t *leg, uint32_t slot,
										 smp_leg_t *out, size_t len)
{
	smp_uring_t *u = lane->uring_ctx;
	smp_uring_leg_t *ul = leg->uring;
	struct io_uring_sqe *s1, *s2;
	uint64_t sud, rud;
	if (!u || !ul || !out) return -1;
	if (smp_uring_ensure_sqes(u, 2) != 0) return -1;
	sud = ((uint64_t) (uintptr_t) leg) | 1u;
	rud = ((uint64_t) (uintptr_t) leg) | 0u;
	s1 = smp_uring_get_sqe(u);
	if (!s1) return -1;
	s1->opcode = IORING_OP_SEND;
	s1->fd = out->sock_fd;
	s1->addr = (unsigned long) ul->buf;
	s1->len = (unsigned int) len;
	s1->msg_flags = 0;
	s1->flags = IOSQE_IO_LINK;
	s1->user_data = sud;
	ul->out_slot = (uint16_t) out->rtp_slot;
	ul->send_len = (uint16_t) len;
	ul->out_leg = out;
	ul->out_gen = out->generation;
	s2 = smp_uring_get_sqe(u);
	if (!s2) return -1;
	s2->opcode = IORING_OP_RECV;
	s2->fd = leg->sock_fd;
	s2->addr = (unsigned long) ul->buf;
	s2->len = sizeof(ul->buf);
	s2->msg_flags = MSG_TRUNC;
	s2->user_data = rud;
	smp_uring_mark_armed(leg, SMP_URING_BIT_SEND);
	smp_uring_mark_armed(leg, SMP_URING_BIT_RTP_RECV);
	(void) slot;
	return 0;
}
static void smp_uring_finalize_leg(smp_lane_t *lane, smp_leg_t *leg)
{
	uint32_t slots[2];
	int si;
	if (!lane || !leg) return;
	if ((uint32_t) leg->lane_idx != lane->lane_idx) return;
	if (atomic_load_explicit(&leg->state, memory_order_acquire) == SMP_LEG_REMOVED) return;
	slots[0] = leg->rtp_slot;
	slots[1] = leg->rtcp_slot;
	for (si = 0; si < 2; si++) {
		uint32_t sl = slots[si];
		if (sl > 0 && sl < SMP_MAX_SLOTS) {
			smp_slot_entry_t *se = &lane->slots[sl];
			int sf = atomic_load_explicit(&se->registered_fd, memory_order_relaxed);
			atomic_store_explicit(&se->state, SMP_SLOT_RETIRED, memory_order_release);
			if (lane->backend == 0 && sf >= 0) smp_poll_del(lane->epfd, sf);
			if (lane->legs[sl] == leg) lane->legs[sl] = NULL;
			atomic_store_explicit(&se->state, SMP_SLOT_FREE, memory_order_release);
		}
	}
	smp_leg_disconnect(leg);
	if (leg->uring) {
		smp_uring_free_ul((smp_uring_t *) lane->uring_ctx, (smp_uring_leg_t *) leg->uring);
		leg->uring = NULL;
	}
	if (leg->uring_rtcp) {
		free(leg->uring_rtcp);
		leg->uring_rtcp = NULL;
	}
	leg->uring_kinds = 0;
	leg->uring_cancel_issued = 0;
	leg->uring_rtp_pending = 0;
	leg->uring_rtcp_pending = 0;
	leg->uring_inflight = 0;
	atomic_store_explicit(&leg->state, SMP_LEG_REMOVED, memory_order_release);
	smp_lane_active_leg_remove(lane, leg);
	smp_lane_rtcp_leg_remove(lane, leg);
	smp_leg_release(leg); /* lane active reference */
	if (leg->uring_op_ref) {
		leg->uring_op_ref = 0;
		smp_leg_release(leg); /* operation reference */
	}
}

static void smp_uring_complete_leg(smp_lane_t *lane, smp_leg_t *leg)
{
	smp_uring_t *u = lane ? lane->uring_ctx : NULL;
	if (!lane || !leg || leg->uring_inflight != 0) return;
	if (leg->uring_cancel_issued && u && u->queued > 0) {
		if (smp_uring_submit(u) != 0) {
			if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_REMOVED) {
				smp_leg_ref(leg);
				pthread_mutex_lock(&lane->remove_mutex);
				if (lane->remove_q_n < SMP_MAX_SLOTS) {
					lane->remove_q[lane->remove_q_n++] = leg;
				} else {
					smp_leg_release(leg);
				}
				pthread_mutex_unlock(&lane->remove_mutex);
				atomic_store_explicit(&lane->remove_pending, 1, memory_order_release);
			}
			return;
		}
	}
	smp_uring_finalize_leg(lane, leg);
}

static void smp_uring_process_queues(smp_lane_t *lane);

static void smp_uring_arm_wake(smp_lane_t *lane)
{
	smp_uring_t *u = lane->uring_ctx;
	struct io_uring_sqe *sqe;
	if (!u || u->wake_armed) return;
	if (smp_uring_get_sqe_retry(u, &sqe) != 0) return;
	sqe->opcode = IORING_OP_POLL_ADD;
	sqe->fd = lane->wake_rd;
	sqe->poll_events = POLLIN;
	sqe->user_data = 2u;
	u->wake_armed = 1;
}

static void smp_uring_arm_timeout(smp_lane_t *lane)
{
	smp_uring_t *u = lane->uring_ctx;
	struct io_uring_sqe *sqe;
	int hb_ms = g_plane_cfg.heartbeat_ms > 0 ? g_plane_cfg.heartbeat_ms : 10;
	if (!u || u->timeout_armed) return;
	if (smp_uring_get_sqe_retry(u, &sqe) != 0) return;
	u->ts.tv_sec = hb_ms / 1000;
	u->ts.tv_nsec = (long) (hb_ms % 1000) * 1000000L;
	sqe->opcode = IORING_OP_TIMEOUT;
	sqe->fd = -1;
	sqe->addr = (unsigned long) &u->ts;
	sqe->len = 1;
	sqe->timeout_flags = 0;
	sqe->user_data = 4u;
	u->timeout_armed = 1;
}

static void smp_uring_handle_cqe(smp_lane_t *lane, struct io_uring_cqe *cqe)
{
	uint64_t ud = cqe->user_data;
	uint32_t kind = (uint32_t) (ud & 7u);
	uint32_t slot;
	smp_leg_t *leg;
	smp_uring_leg_t *ul;
	smp_uring_t *u = (smp_uring_t *) lane->uring_ctx;
	int res = cqe->res;
	if (kind == 2) {
		unsigned char db[64];
		while (read(lane->wake_rd, db, sizeof(db)) > 0) {
		}
		if (u) u->wake_armed = 0;
		if (lane->uring_ctx) {
			smp_uring_process_queues(lane);
			smp_uring_arm_wake(lane);
			smp_lane_publish_requested(lane);
		}
		return;
	}
	if (kind == 4) {
		uint64_t now = smp_now_mono_ns();
		if (u) {
			u->timeout_armed = 0;
			smp_lane_publish_totals(lane);
			{
				smp_leg_t *chunk[128];
				uint32_t off = 0;
				for (;;) {
					uint32_t ci, cn;
					pthread_mutex_lock(&lane->active_legs_mutex);
					if (off >= lane->active_legs_n) {
						pthread_mutex_unlock(&lane->active_legs_mutex);
						break;
					}
					cn = lane->active_legs_n - off;
					if (cn > (uint32_t) (sizeof(chunk) / sizeof(chunk[0])))
						cn = (uint32_t) (sizeof(chunk) / sizeof(chunk[0]));
					for (ci = 0; ci < cn; ci++) chunk[ci] = lane->active_legs[off + ci];
					off += cn;
					pthread_mutex_unlock(&lane->active_legs_mutex);
					for (ci = 0; ci < cn; ci++) {
						smp_leg_t *pl = chunk[ci];
						if (!pl) continue;
						if (atomic_load_explicit(&pl->state, memory_order_acquire) != SMP_LEG_ACTIVE) continue;
						if (pl->uring_rtp_pending) smp_uring_try_arm_rtp(lane, pl);
						if (pl->rtcp_fd >= 0 && pl->uring_rtcp_pending) smp_uring_try_arm_rtcp(lane, pl);
						if (atomic_load_explicit(&pl->media_timeout, memory_order_acquire) > 0) smp_leg_publish(pl);
					}
				}
			}
			if (atomic_exchange(&lane->remove_retry, 0)) {
				atomic_store_explicit(&lane->remove_pending, 1, memory_order_release);
			}
		}
		atomic_store_explicit(&lane->heartbeat_ns, now, memory_order_release);
		smp_uring_arm_timeout(lane);
		return;
	}
	if (kind == 3) return; /* cancel completion */
	leg = (smp_leg_t *) (uintptr_t) (ud & ~(uint64_t) 7u);
	if (!leg) return;
	if (kind == 5) {
		smp_uring_rtcp_t *ur = leg->uring_rtcp;
		int n = res;
		if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) {
			smp_uring_clear_armed(leg, SMP_URING_BIT_RTCP_RECV);
			/* A datagram already consumed by the kernel must still reach the
			 * ring so the session's residual drain observes it after removal. */
			if (n > 0 && ur && (size_t) n <= sizeof(ur->buf)) {
				/* io_uring connects the RTCP fd, so the kernel enforces the
				 * configured peer source; pass that peer as metadata. */
				smp_leg_handle_rtcp(leg, ur->buf, (uint32_t) n,
									(const struct sockaddr_storage *) &leg->rtcp_peer_addr,
									leg->rtcp_peer_addr_len);
				smp_leg_publish(leg);
			}
			smp_uring_complete_leg(lane, leg);
			return;
		}
		smp_uring_clear_armed(leg, SMP_URING_BIT_RTCP_RECV);
		if (n == -ECANCELED) {
			smp_uring_try_arm_rtcp(lane, leg);
			return;
		}
		if (!ur) {
			smp_uring_try_arm_rtcp(lane, leg);
			return;
		}
		if (n < 0) {
			int err = -n;
			leg->hot.rx_drops++;
			if (!smp_leg_socket_error(leg, err, &leg->uring_rtcp_errors)) {
				leg->uring_rtcp_pending = 0;
				smp_leg_publish(leg);
			} else if (err == ECONNREFUSED) {
				leg->uring_rtcp_pending = 1;
			} else {
				if (!smp_uring_try_arm_rtcp(lane, leg)) leg->uring_rtcp_pending = 1;
			}
			return;
		}
		leg->uring_rtcp_errors = 0;
		if ((size_t) n > sizeof(ur->buf)) {
			leg->hot.oversize_drops++;
		} else if (n > 0) {
			/* io_uring connects the RTCP fd, so the kernel has already filtered
			 * the datagram to the configured peer; use that peer as metadata. */
			smp_leg_handle_rtcp(leg, ur->buf, (uint32_t) n,
								(const struct sockaddr_storage *) &leg->rtcp_peer_addr,
								leg->rtcp_peer_addr_len);
			smp_leg_publish(leg);
		}
		smp_uring_try_arm_rtcp(lane, leg);
		return;
	}
	if (kind != 0 && kind != 1) return;
	slot = leg->rtp_slot;
	if (slot == 0 || slot >= SMP_MAX_SLOTS) return;
	ul = leg->uring;
	if (!ul) {
		smp_uring_clear_armed(leg, kind == 0 ? SMP_URING_BIT_RTP_RECV : SMP_URING_BIT_SEND);
		smp_uring_complete_leg(lane, leg);
		return;
	}
	if (atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) {
		smp_uring_clear_armed(leg, kind == 0 ? SMP_URING_BIT_RTP_RECV : SMP_URING_BIT_SEND);
		smp_uring_complete_leg(lane, leg);
		return;
	}
	if (kind == 0) {
		int n = res;
		int ok = 1;
		int downgraded = 0;
		int ssrc_changed = 0;
		unsigned char *b = ul->buf;
		smp_leg_t *out;
		smp_uring_clear_armed(leg, SMP_URING_BIT_RTP_RECV);
		if (leg->hot.downgrade_reason & (SMP_FAULT_BAD_PT | SMP_FAULT_PAYLOAD_LEN)) {
			leg->hot.quiesce_drops++;
			return;
		}
		if (n == -ECANCELED) {
			smp_uring_try_arm_rtp(lane, leg);
			return;
		}
		if (n < 0) {
			int err = -n;
			leg->hot.rx_drops++;
			if (!smp_leg_socket_error(leg, err, &leg->uring_rtp_errors)) {
				leg->uring_rtp_pending = 0;
				smp_leg_publish(leg);
			} else if (err == ECONNREFUSED) {
				leg->uring_rtp_pending = 1;
			} else {
				if (!smp_uring_try_arm_rtp(lane, leg)) leg->uring_rtp_pending = 1;
			}
			return;
		}
		leg->uring_rtp_errors = 0;
		if ((size_t) n > (size_t) SMP_MAX_RTCP_EVENT_BYTES) {
			leg->hot.oversize_drops++; ok = 0;
		} else if (n < 12) {
			if (n > 0) leg->hot.short_drops++;
			ok = 0;
		} else if ((b[0] >> 6) != 2u) {
			leg->hot.bad_version++; ok = 0;
		} else if ((b[0] & 0x3fu) != 0u) {
			leg->hot.bad_ccxp++; ok = 0;
		} else if ((b[1] & 0x7fu) != leg->pt) {
			leg->hot.bad_pt++; ok = 0;
			if (smp_leg_note_bad_header(leg, 0)) {
				downgraded = 1;
				smp_leg_publish_pair(leg);
			}
		} else if (n != (int) (12 + leg->frame_len)) {
			leg->hot.bad_frame_len++; ok = 0;
			if (smp_leg_note_bad_header(leg, 1)) {
				downgraded = 1;
				smp_leg_publish_pair(leg);
			}
		}
		if (!ok) {
			if (!downgraded) smp_uring_try_arm_rtp(lane, leg);
			return;
		}
		{
			uint64_t now_ns = u ? u->batch_now_ns : 0;
			uint32_t in_seq = ((uint32_t) b[2] << 8) | (uint32_t) b[3];
			uint32_t in_ssrc, in_ts;
			uint32_t ts_be;
			if (!now_ns) now_ns = smp_mono_ns_fast();
			ul->rx_ns = now_ns;
			lane->stat_rx_valid++;
			{
				uint32_t ssrc_be;
				memcpy(&ssrc_be, b + 8, 4);
				in_ssrc = ntohl(ssrc_be);
				ssrc_changed = smp_leg_track_in_ssrc(leg, in_ssrc);
			}
			leg->hot.last_in_seq = in_seq;
			leg->hot.last_in_seq_valid = 1;
			memcpy(&ts_be, b + 4, 4);
			in_ts = ntohl(ts_be);
			leg->hot.last_in_ts = in_ts;
			leg->hot.inbound_packets++;
			leg->hot.inbound_bytes += (uint64_t) n;
			leg->hot.last_rx_ns = now_ns;
			smp_leg_mark_activity(leg, now_ns);
			{
				uint64_t rtcp_now_ns = (leg->rtcp_tx && leg->rtcp_tx->enabled) ?
					smp_mono_ns_fast() : now_ns;
				smp_leg_rtcp_rx_rtp(leg, in_ssrc, in_seq, in_ts, rtcp_now_ns);
			}
			if (ssrc_changed) smp_leg_publish(leg);
		}
		out = leg->partner;
		if (!out || atomic_load_explicit(&out->state, memory_order_acquire) != SMP_LEG_ACTIVE) {
			smp_uring_try_arm_rtp(lane, leg);
			return;
		}
		{
			uint32_t seq = (++out->hot.next_seq) & 0xffffu;
			uint32_t ssrc = out->hot.ssrc;
			uint32_t ts_be;
			uint32_t ssrc_be;
			uint16_t seq_be = htons((uint16_t) seq);
			uint32_t ts;
			memcpy(&ts_be, b + 4, 4);
			ts = ntohl(ts_be);
			ssrc_be = htonl(ssrc);
			out->hot.last_sent_ts = ts;
			memcpy(b + 2, &seq_be, 2);
			memcpy(b + 8, &ssrc_be, 4);
		}
		lane->stat_tx_attempt++;
		if (smp_uring_prep_send_recv_pair(lane, leg, slot, out, (size_t) n) != 0) {
			lane->stat_tx_drop++;
			smp_uring_try_arm_rtp(lane, leg);
		}
		return;
	} else {
		/* send completion; linked recv is already queued in the kernel */
		smp_leg_t *out = NULL;
		smp_uring_clear_armed(leg, SMP_URING_BIT_SEND);
		if (ul->out_leg && ul->out_slot < SMP_MAX_SLOTS &&
			lane->legs[ul->out_slot] == ul->out_leg &&
			ul->out_leg->generation == ul->out_gen &&
			atomic_load_explicit(&ul->out_leg->state, memory_order_acquire) == SMP_LEG_ACTIVE) {
			out = ul->out_leg;
		}
		if (out) {
			if (res == (int) ul->send_len) {
				lane->stat_tx_success++;
				out->send_errors = 0;
				out->hot.outbound_packets++;
				out->hot.outbound_bytes += (uint64_t) ul->send_len;
				out->hot.last_tx_ns = ul->rx_ns;
				if (out->rtcp_tx && out->rtcp_tx->enabled) {
					out->rtcp_tx->stats.sent_pkt_count++;
					out->rtcp_tx->dirty = 1;
				}
			} else if (res != -ECANCELED) {
				lane->stat_tx_drop++;
				out->hot.tx_drops++;
				if (res < 0 && !smp_leg_socket_error(out, -res, &out->send_errors)) {
					smp_leg_publish(out);
				}
			}
		}
		ul->out_slot = 0;
		ul->out_leg = NULL;
		ul->out_gen = 0;
		return;
	}
}

static void smp_uring_process_queues(smp_lane_t *lane)
{
	smp_uring_t *u = lane->uring_ctx;
	smp_leg_t *q[64];
	smp_leg_t *rq[64];
	int qn = 0, i;
	atomic_store_explicit(&lane->add_pending, 0, memory_order_release);
	atomic_store_explicit(&lane->remove_pending, 0, memory_order_release);
	atomic_store_explicit(&lane->remove_retry, 0, memory_order_release);
	for (;;) {
		int progressed = 0;
		int retry_remove = 0;
		pthread_mutex_lock(&lane->add_mutex);
		qn = lane->add_q_n > 64 ? 64 : lane->add_q_n;
		for (i = 0; i < qn; i++) q[i] = lane->add_q[i];
		if (lane->add_q_n > qn) {
			memmove(lane->add_q, lane->add_q + qn, (size_t) (lane->add_q_n - qn) * sizeof(*lane->add_q));
		}
		lane->add_q_n -= qn;
		pthread_mutex_unlock(&lane->add_mutex);
		for (i = 0; i < qn; i++) {
			smp_leg_t *leg = q[i];
			progressed++;
			if (!leg || atomic_load_explicit(&leg->state, memory_order_acquire) != SMP_LEG_ACTIVE) continue;
			if (!leg->uring_op_ref) {
				smp_leg_ref(leg);
				leg->uring_op_ref = 1;
			}
			leg->uring_kinds = 0;
			leg->uring_cancel_issued = 0;
			leg->uring_inflight = 0;
			leg->uring_rtp_pending = 0;
			leg->uring_rtcp_pending = 0;
			leg->uring_rtp_errors = 0;
			leg->uring_rtcp_errors = 0;
			if (u && !leg->uring) leg->uring = smp_uring_alloc_ul(u);
			if (leg->uring) smp_uring_try_arm_rtp(lane, leg);
			else leg->uring_rtp_pending = 1;
			if (leg->rtcp_fd >= 0) smp_uring_try_arm_rtcp(lane, leg);
		}
		pthread_mutex_lock(&lane->remove_mutex);
		qn = lane->remove_q_n > 64 ? 64 : lane->remove_q_n;
		for (i = 0; i < qn; i++) q[i] = lane->remove_q[i];
		if (lane->remove_q_n > qn) {
			memmove(lane->remove_q, lane->remove_q + qn, (size_t) (lane->remove_q_n - qn) * sizeof(*lane->remove_q));
		}
		lane->remove_q_n -= qn;
		pthread_mutex_unlock(&lane->remove_mutex);
		{
			int rn = 0;
			for (i = 0; i < qn; i++) {
				smp_leg_t *leg = q[i];
				int st;
				progressed++;
				if (!leg) continue;
				st = atomic_load_explicit(&leg->state, memory_order_acquire);
				if (st == SMP_LEG_REMOVED || st != SMP_LEG_REMOVING ||
					leg->uring_inflight == 0 || leg->uring_kinds == 0) {
					if (leg->uring_cancel_issued && u && smp_uring_submit(u) != 0) {
						if (rn < 64) rq[rn++] = leg;
						else smp_leg_release(leg);
						continue;
					}
					if (st == SMP_LEG_REMOVING && (leg->uring_inflight == 0 || leg->uring_kinds == 0)) {
						smp_uring_finalize_leg(lane, leg);
					}
					smp_leg_release(leg); /* remove queue reference */
					continue;
				}
				{
					uint8_t need = (uint8_t) (leg->uring_kinds & ~leg->uring_cancel_issued);
					uint8_t issued_now = 0;
					int failed = 0;
					int ci;
					unsigned need_count = 0;
					static const uint8_t bits[3] = {
						SMP_URING_BIT_RTP_RECV, SMP_URING_BIT_SEND, SMP_URING_BIT_RTCP_RECV
					};
					uint64_t targets[3];
					targets[0] = (uint64_t) (uintptr_t) leg;
					targets[1] = ((uint64_t) (uintptr_t) leg) | 1u;
					targets[2] = ((uint64_t) (uintptr_t) leg) | 5u;
					if (need) {
						for (ci = 0; ci < 3; ci++) {
							if (need & bits[ci]) need_count++;
						}
					}
					if (!u && need) failed = 1;
					if (!failed && need && smp_uring_ensure_sqes(u, need_count) != 0) failed = 1;
					for (ci = 0; ci < 3 && !failed; ci++) {
						struct io_uring_sqe *sqe;
						if (!(need & bits[ci])) continue;
						if (smp_uring_get_sqe_retry(u, &sqe) != 0) {
							failed = 1;
							break;
						}
						sqe->opcode = IORING_OP_ASYNC_CANCEL;
						sqe->fd = -1;
						sqe->addr = targets[ci];
						sqe->user_data = 3u;
						issued_now |= bits[ci];
					}
					/* Track prepared SQEs immediately so a submit failure retry
					 * never queues duplicate cancels for the same raw leg pointer.
					 * Do not release the queue reference until the SQ ring has
					 * actually consumed all queued cancels. */
					leg->uring_cancel_issued |= issued_now;
					if (!failed && leg->uring_cancel_issued && u) {
						if (smp_uring_submit(u) != 0) failed = 1;
					}
					if (failed) {
						if (rn < 64) rq[rn++] = leg;
						else smp_leg_release(leg);
						continue;
					}
					smp_leg_release(leg); /* queue ref; CQEs finalize the leg */
				}
			}
			if (rn > 0) {
				pthread_mutex_lock(&lane->remove_mutex);
				for (i = 0; i < rn; i++) {
					if (lane->remove_q_n < SMP_MAX_SLOTS) {
						lane->remove_q[lane->remove_q_n++] = rq[i];
					} else {
						smp_leg_release(rq[i]);
					}
				}
				pthread_mutex_unlock(&lane->remove_mutex);
				atomic_store_explicit(&lane->remove_retry, 1, memory_order_release);
				retry_remove = 1;
			}
		}
		if (u) smp_uring_submit(u);
		if (retry_remove) break;
		if (!progressed) break;
		if (lane->add_q_n == 0 && lane->remove_q_n == 0) break;
	}
}

static int smp_uring_setup_lane(smp_lane_t *lane)
{
	smp_uring_t *u = calloc(1, sizeof(*u));
	if (!u) return -1;
	if (smp_uring_init(u, 16384) != 0) {
		free(u);
		return -1;
	}
	lane->uring_ctx = u;
	{
		uint32_t cap = (uint32_t) g_plane_cfg.max_legs_per_lane;
		size_t bytes, alloc_sz;
		void *raw;
		uintptr_t aligned;
		if (cap < 64) cap = 4096;
		if (cap > 8192) cap = 8192;
		bytes = (size_t) cap * sizeof(smp_uring_leg_t);
		alloc_sz = bytes + (2u * 1024u * 1024u);
		raw = mmap(NULL, alloc_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (raw != MAP_FAILED) {
			aligned = ((uintptr_t) raw + (2u * 1024u * 1024u) - 1) & ~((uintptr_t) (2u * 1024u * 1024u) - 1);
			madvise((void *) aligned, bytes, MADV_HUGEPAGE);
			u->leg_pool = (smp_uring_leg_t *) aligned;
			u->leg_pool_raw = raw;
			u->leg_pool_bytes = alloc_sz;
			u->leg_pool_cap = cap;
			u->leg_free = malloc(cap * sizeof(uint32_t));
			if (u->leg_free) {
				uint32_t i;
				for (i = 0; i < cap; i++) u->leg_free[i] = cap - 1 - i;
				u->leg_free_n = cap;
			} else {
				u->leg_pool = NULL;
				u->leg_pool_cap = 0;
			}
		}
	}
	smp_uring_arm_wake(lane);
	smp_uring_arm_timeout(lane);
	smp_uring_submit(u);
	return 0;
}

static void smp_uring_destroy_lane(smp_lane_t *lane)
{
	if (lane && lane->uring_ctx) {
		smp_uring_exit((smp_uring_t *) lane->uring_ctx);
		lane->uring_ctx = NULL;
	}
}

static void *smp_lane_thread_uring(void *arg)
{
	smp_lane_t *lane = arg;
	smp_uring_t *u = lane->uring_ctx;
	if (!u) {
		atomic_store_explicit(&lane->thread_exited, 1, memory_order_release);
		return NULL;
	}
	while (!atomic_load_explicit(&lane->stop, memory_order_acquire)) {
		unsigned head, tail;
		unsigned processed = 0;
		u->batch_now_ns = smp_mono_ns_fast();
		if (atomic_load_explicit(&lane->add_pending, memory_order_acquire) ||
			atomic_load_explicit(&lane->remove_pending, memory_order_acquire)) {
			smp_uring_process_queues(lane);
		}
		head = atomic_load_explicit((_Atomic unsigned *) u->cq_head, memory_order_acquire);
		tail = atomic_load_explicit((_Atomic unsigned *) u->cq_tail, memory_order_acquire);
		if (head == tail) {
			long pr;
			unsigned submit_n = u->queued;
			unsigned sqh;
			if (submit_n) {
				atomic_store_explicit((_Atomic unsigned *) u->sq_tail, u->sq_tail_local, memory_order_release);
			}
			pr = syscall(__NR_io_uring_enter, u->fd, submit_n, 1, IORING_ENTER_GETEVENTS, NULL, 0);
			sqh = atomic_load_explicit((_Atomic unsigned *) u->sq_head, memory_order_acquire);
			if (u->sq_tail_local >= sqh && u->sq_tail_local - sqh <= u->entries) {
				u->queued = u->sq_tail_local - sqh;
			}
			if (pr < 0 && errno == EINTR) continue;
			head = atomic_load_explicit((_Atomic unsigned *) u->cq_head, memory_order_acquire);
			tail = atomic_load_explicit((_Atomic unsigned *) u->cq_tail, memory_order_acquire);
			if (head == tail) continue;
		}
		while (head != tail) {
			struct io_uring_cqe *cqe = &u->cqes[head & *u->cq_mask];
			smp_uring_handle_cqe(lane, cqe);
			head++;
			processed++;
			if (processed >= 64) {
				atomic_store_explicit((_Atomic unsigned *) u->cq_head, head, memory_order_release);
				smp_uring_submit(u);
				processed = 0;
			}
		}
		atomic_store_explicit((_Atomic unsigned *) u->cq_head, head, memory_order_release);
		if (u->queued >= 64) smp_uring_submit(u);
		smp_lane_publish_totals(lane);
		smp_lane_rtcp_tick_all(lane, smp_mono_ns_fast());
	}
	atomic_store_explicit(&lane->thread_exited, 1, memory_order_release);
	return NULL;
}

#endif /* __linux__ */

SWITCH_DECLARE(switch_status_t) smp_lane_start(smp_lane_t *lane)
{
	if (!lane || lane->started) return SWITCH_STATUS_FALSE;
	atomic_store_explicit(&lane->stop, 0, memory_order_release);
	atomic_store_explicit(&lane->thread_exited, 0, memory_order_release);
#if defined(__linux__)
	if (lane->backend == 1) {
		if (smp_uring_setup_lane(lane) == 0) {
			if (pthread_create(&lane->thread, NULL, smp_lane_thread_uring, lane) != 0) return SWITCH_STATUS_GENERR;
			lane->started = 1;
			return SWITCH_STATUS_SUCCESS;
		}
		lane->backend = 0;
	}
#endif
	if (pthread_create(&lane->thread, NULL, smp_lane_thread, lane) != 0) return SWITCH_STATUS_GENERR;
	lane->started = 1;
	return SWITCH_STATUS_SUCCESS;
}

SWITCH_DECLARE(void) smp_lane_stop(smp_lane_t *lane)
{
	if (!lane || !lane->started) return;
	atomic_store_explicit(&lane->stop, 1, memory_order_release);
	smp_lane_wake(lane);
	pthread_join(lane->thread, NULL);
	smp_lane_publish_totals(lane);
	lane->started = 0;
}

static void smp_leg_disconnect(smp_leg_t *leg)
{
	struct sockaddr unspec;
	if (!leg) return;
	memset(&unspec, 0, sizeof(unspec));
	unspec.sa_family = AF_UNSPEC;
	if (leg->conn_owned) {
		if (connect(leg->sock_fd, &unspec, sizeof(unspec)) == 0 || errno == ENOTCONN) {
			leg->conn_owned = 0;
		}
	}
	if (leg->rtcp_conn_owned && leg->rtcp_fd >= 0) {
		if (connect(leg->rtcp_fd, &unspec, sizeof(unspec)) == 0 || errno == ENOTCONN) {
			leg->rtcp_conn_owned = 0;
		}
	}
}

static void smp_lane_unregister_slot(smp_lane_t *lane, uint32_t sl)
{
	smp_slot_entry_t *e;
	int sf;
	if (!lane || !lane->slots || sl == 0 || sl >= SMP_MAX_SLOTS) return;
	e = &lane->slots[sl];
	sf = atomic_load_explicit(&e->registered_fd, memory_order_relaxed);
	if (lane->backend == 0 && sf >= 0) smp_poll_del(lane->epfd, sf);
	if (lane->legs[sl]) lane->legs[sl] = NULL;
	atomic_store_explicit(&e->state, SMP_SLOT_FREE, memory_order_release);
}

SWITCH_DECLARE(switch_status_t) smp_lane_add_pair(smp_lane_t *lane, smp_leg_t *a, smp_leg_t *b)
{
	struct sockaddr_storage oldpeer;
	socklen_t oldlen;
	uint64_t tok_a = 0, tok_b = 0, tok_ra = 0, tok_rb = 0;
	uint32_t sa = 0, rsa = 0, sb = 0, rsb = 0;
	int refs = 0, queued = 0;
	if (!lane || !a || !b || !lane->slots || !lane->legs) return SWITCH_STATUS_FALSE;
	if (lane->backend == 1) {
		oldlen = sizeof(oldpeer);
		if (getpeername(a->sock_fd, (struct sockaddr *) &oldpeer, &oldlen) == 0) return SWITCH_STATUS_FALSE;
		oldlen = sizeof(oldpeer);
		if (getpeername(b->sock_fd, (struct sockaddr *) &oldpeer, &oldlen) == 0) return SWITCH_STATUS_FALSE;
		if (a->rtcp_fd >= 0) {
			if (a->rtcp_fd == a->sock_fd || a->rtcp_peer_addr_len <= 0) return SWITCH_STATUS_FALSE;
			oldlen = sizeof(oldpeer);
			if (getpeername(a->rtcp_fd, (struct sockaddr *) &oldpeer, &oldlen) == 0) return SWITCH_STATUS_FALSE;
		}
		if (b->rtcp_fd >= 0) {
			if (b->rtcp_fd == b->sock_fd || b->rtcp_peer_addr_len <= 0) return SWITCH_STATUS_FALSE;
			oldlen = sizeof(oldpeer);
			if (getpeername(b->rtcp_fd, (struct sockaddr *) &oldpeer, &oldlen) == 0) return SWITCH_STATUS_FALSE;
		}
		if (connect(a->sock_fd, (const struct sockaddr *) &a->peer_addr, a->peer_addr_len) != 0) {
			return SWITCH_STATUS_GENERR;
		}
		a->conn_owned = 1;
		if (connect(b->sock_fd, (const struct sockaddr *) &b->peer_addr, b->peer_addr_len) != 0) {
			smp_leg_disconnect(a);
			return SWITCH_STATUS_GENERR;
		}
		b->conn_owned = 1;
		if (a->rtcp_fd >= 0) {
			if (connect(a->rtcp_fd, (const struct sockaddr *) &a->rtcp_peer_addr, a->rtcp_peer_addr_len) != 0) {
				smp_leg_disconnect(a);
				smp_leg_disconnect(b);
				return SWITCH_STATUS_GENERR;
			}
			a->rtcp_conn_owned = 1;
		}
		if (b->rtcp_fd >= 0) {
			if (connect(b->rtcp_fd, (const struct sockaddr *) &b->rtcp_peer_addr, b->rtcp_peer_addr_len) != 0) {
				smp_leg_disconnect(a);
				smp_leg_disconnect(b);
				return SWITCH_STATUS_GENERR;
			}
			b->rtcp_conn_owned = 1;
		}
	}
	smp_leg_set_partner(a, b);
	smp_leg_ref(a);
	smp_leg_ref(b);
	refs = 1;
	/* Reserve every slot before making any of them visible to the lane thread. */
	sa = smp_lane_alloc_slot(lane, a->sock_fd, SMP_ROLE_RTP_INOUT, 0, &tok_a);
	if (!sa) goto fail;
	if (a->rtcp_fd >= 0) {
		rsa = smp_lane_alloc_slot(lane, a->rtcp_fd, SMP_ROLE_RTCP_INPUT, sa, &tok_ra);
		if (!rsa) goto fail;
	}
	sb = smp_lane_alloc_slot(lane, b->sock_fd, SMP_ROLE_RTP_INOUT, 0, &tok_b);
	if (!sb) goto fail;
	if (b->rtcp_fd >= 0) {
		rsb = smp_lane_alloc_slot(lane, b->rtcp_fd, SMP_ROLE_RTCP_INPUT, sb, &tok_rb);
		if (!rsb) goto fail;
	}
	a->rtp_slot = sa;
	a->rtp_token = tok_a;
	a->rtcp_slot = rsa;
	a->rtcp_token = tok_ra;
	a->lane_idx = lane->lane_idx;
	a->generation = (uint64_t) SMP_TOKEN_GEN(tok_a);
	b->rtp_slot = sb;
	b->rtp_token = tok_b;
	b->rtcp_slot = rsb;
	b->rtcp_token = tok_rb;
	b->lane_idx = lane->lane_idx;
	b->generation = (uint64_t) SMP_TOKEN_GEN(tok_b);
	if (lane->backend == 1) {
		pthread_mutex_lock(&lane->add_mutex);
		if (lane->add_q_n + 2 <= SMP_MAX_SLOTS) {
			lane->add_q[lane->add_q_n++] = a;
			lane->add_q[lane->add_q_n++] = b;
			queued = 1;
			lane->legs[sa] = a;
			if (rsa) lane->legs[rsa] = a;
			lane->legs[sb] = b;
			if (rsb) lane->legs[rsb] = b;
			atomic_store_explicit(&lane->slots[sa].state, SMP_SLOT_ACTIVE, memory_order_release);
			if (rsa) atomic_store_explicit(&lane->slots[rsa].state, SMP_SLOT_ACTIVE, memory_order_release);
			atomic_store_explicit(&lane->slots[sb].state, SMP_SLOT_ACTIVE, memory_order_release);
			if (rsb) atomic_store_explicit(&lane->slots[rsb].state, SMP_SLOT_ACTIVE, memory_order_release);
		}
		pthread_mutex_unlock(&lane->add_mutex);
		if (!queued) goto fail;
		atomic_store_explicit(&lane->add_pending, 1, memory_order_release);
		smp_lane_wake(lane);
	} else {
		lane->legs[sa] = a;
		if (rsa) lane->legs[rsa] = a;
		lane->legs[sb] = b;
		if (rsb) lane->legs[rsb] = b;
		atomic_store_explicit(&lane->slots[sa].state, SMP_SLOT_ACTIVE, memory_order_release);
		if (rsa) atomic_store_explicit(&lane->slots[rsa].state, SMP_SLOT_ACTIVE, memory_order_release);
		atomic_store_explicit(&lane->slots[sb].state, SMP_SLOT_ACTIVE, memory_order_release);
		if (rsb) atomic_store_explicit(&lane->slots[rsb].state, SMP_SLOT_ACTIVE, memory_order_release);
	}
	smp_lane_active_leg_add(lane, a);
	smp_lane_active_leg_add(lane, b);
	smp_lane_rtcp_leg_add(lane, a);
	smp_lane_rtcp_leg_add(lane, b);
	return SWITCH_STATUS_SUCCESS;
fail:
	if (rsb) smp_lane_unregister_slot(lane, rsb);
	if (sb) smp_lane_unregister_slot(lane, sb);
	if (rsa) smp_lane_unregister_slot(lane, rsa);
	if (sa) smp_lane_unregister_slot(lane, sa);
	smp_leg_disconnect(a);
	smp_leg_disconnect(b);
	if (refs) {
		smp_leg_release(a);
		smp_leg_release(b);
	}
	return SWITCH_STATUS_GENERR;
}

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
