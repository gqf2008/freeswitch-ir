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
 * switch_media_plane_pvt.h -- phase 1 private contract structures (v4.3)
 */
#ifndef SWITCH_MEDIA_PLANE_PVT_H
#define SWITCH_MEDIA_PLANE_PVT_H

#include <switch.h>

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic ignored "-Wpedantic"
#endif
#include "switch_media_plane.h"
#include <stdatomic.h>
#include <stdint.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>

SWITCH_BEGIN_EXTERN_C

#define SMP_MAX_SLOTS 32768
#define SMP_MAX_LANES 64
#define SMP_MAX_RTCP_EVENT_BYTES 2048
#define SMP_RTCP_EVENT_FIXED sizeof(smp_rtcp_event_t)

#define SMP_ROLE_RTP_INOUT 0u
#define SMP_ROLE_RTCP_INPUT 1u
#define SMP_ROLE_CONTROL_FD 2u
#define SMP_ROLE_RESERVED_MAX 7u

#define SMP_SLOT_BITS 16u
#define SMP_ROLE_BITS 3u
#define SMP_GEN_SHIFT (SMP_SLOT_BITS + SMP_ROLE_BITS)
#define SMP_GEN_MASK ((1ULL << (64u - SMP_GEN_SHIFT)) - 1ULL)

#define SMP_TOKEN_MAKE(slot, role, gen) \
	(((uint64_t)((gen) & SMP_GEN_MASK) << SMP_GEN_SHIFT) | \
	 ((uint64_t)((role) & 7u) << SMP_SLOT_BITS) | (uint64_t)((slot) & 0xFFFFu))
#define SMP_TOKEN_SLOT(tok) ((uint32_t)((tok) & 0xFFFFu))
#define SMP_TOKEN_ROLE(tok) ((uint32_t)(((tok) >> SMP_SLOT_BITS) & 7u))
#define SMP_TOKEN_GEN(tok) ((uint64_t)(((tok) >> SMP_GEN_SHIFT) & SMP_GEN_MASK))

#define SMP_PENDING_BREAK         (1u << 0)
#define SMP_PENDING_KILL          (1u << 1)
#define SMP_PENDING_RTCP_EVENT    (1u << 2)
#define SMP_PENDING_FAULT         (1u << 3)
#define SMP_PENDING_COORD         (1u << 4)
#define SMP_PENDING_CONTROL       (1u << 5)

#define SMP_FAULT_RTCP_OVERFLOW   (1u << 0)
#define SMP_FAULT_RTCP_OVERFLOW_V (1u << 1)
#define SMP_FAULT_PAYLOAD_LEN     (1u << 2)
#define SMP_FAULT_BAD_PT          (1u << 3)
#define SMP_FAULT_SOCKET_FATAL    (1u << 4)
#define SMP_FAULT_LANE_FAULT      (1u << 5)

#define SMP_SLOT_FREE 0u
#define SMP_SLOT_ACTIVE 1u
#define SMP_SLOT_RETIRED 2u
#define SMP_SLOT_QUARANTINE 3u

#define SMP_LEG_ACTIVE 1u
#define SMP_LEG_REMOVED 0u
#define SMP_LEG_REMOVING 2u

#define SMP_CMD_PAIR_ADD 1u
#define SMP_CMD_QUIESCE 2u
#define SMP_CMD_REMOVE 3u
#define SMP_CMD_RTCP_GENERATE 4u
#define SMP_CMD_ACTIVITY_QUERY 5u
#define SMP_CMD_TX_CTL 6u
#define SMP_CMD_RESET_ACTIVITY 7u

typedef struct smp_wake {
	_Atomic uint32_t pending_bits;
	_Atomic uint32_t fault_bits;
	_Atomic int refcount;
	int wake_rd;
	int wake_wr;
} smp_wake_t;

typedef struct smp_cmd {
	uint32_t type;
	uint32_t pair_token;
	uint32_t leg_slot;
	uint32_t leg_generation;
	uint32_t arg0;
	uint32_t arg1;
	uint64_t seq;
	uint64_t coord_token;
} smp_cmd_t;

typedef struct smp_ring_slot {
	_Atomic uint32_t seq;
	smp_cmd_t cmd;
} smp_ring_slot_t;

typedef struct smp_mpsc_ring {
	uint32_t cap;
	uint32_t mask;
	_Atomic uint32_t enqueue_pos;
	_Atomic uint32_t dequeue_pos;
	smp_ring_slot_t *slots;
} smp_mpsc_ring_t;

enum {
	SMP_COMP_INIT = 0,
	SMP_COMP_ENQUEUED = 1,
	SMP_COMP_RUNNING = 2,
	SMP_COMP_DONE = 3,
	SMP_COMP_FAILED = 4,
	SMP_COMP_CANCELLED = 5
};

typedef struct smp_completion {
	_Atomic uint32_t state;
	_Atomic int refcount;
	_Atomic int result;
	_Atomic uint64_t seq;
	_Atomic uint64_t generation;
	_Atomic uint32_t coord_token;
	smp_wake_t *wake;
} smp_completion_t;

typedef switch_media_plane_rtcp_event_t smp_rtcp_event_t;

typedef struct smp_rtcp_ring {
	uint32_t cap;
	_Atomic uint64_t head;
	_Atomic uint64_t tail;
	smp_rtcp_event_t *slots;
} smp_rtcp_ring_t;

typedef struct smp_snapshot {
	_Atomic uint64_t version;
	_Atomic uint64_t last_rx_ns;
	_Atomic uint64_t last_tx_ns;
	_Atomic uint64_t last_activity_ns;
	_Atomic uint32_t last_activity_valid;
	_Atomic uint32_t ssrc;
	_Atomic uint32_t next_seq;
	_Atomic uint32_t last_sent_ts;
	_Atomic uint32_t last_in_seq;
	_Atomic uint32_t last_in_seq_valid;
	_Atomic uint32_t last_in_ts;
	_Atomic uint64_t inbound_packets;
	_Atomic uint64_t inbound_bytes;
	_Atomic uint64_t outbound_packets;
	_Atomic uint64_t outbound_bytes;
	_Atomic uint64_t sr_packet_count_total;
	_Atomic uint64_t sr_octet_count_total;
	_Atomic uint32_t rtp_since_last_report;
	_Atomic uint64_t tx_drops;
	_Atomic uint64_t rx_drops;
	_Atomic uint64_t quiesce_drops;
	_Atomic uint64_t bad_version;
	_Atomic uint64_t bad_ccxp;
	_Atomic uint64_t bad_pt;
	_Atomic uint64_t bad_frame_len;
	_Atomic uint64_t source_drops;
	_Atomic uint64_t short_drops;
	_Atomic uint64_t oversize_drops;
	_Atomic uint64_t stale_event_drops;
	_Atomic uint64_t rtcp_event_drops;
	_Atomic uint64_t input_ssrc_changes;
	_Atomic uint32_t downgrade_reason;
} smp_snapshot_t;

typedef struct smp_rtcp_pub {
	_Atomic uint64_t version;
	_Atomic uint32_t enabled;
	_Atomic uint32_t interval_ms;
	_Atomic uint32_t ssrc;
	_Atomic uint32_t peer_ssrc;
	_Atomic uint32_t packet_count;
	_Atomic uint32_t octet_count;
	_Atomic uint32_t last_rpt_ts;
	_Atomic uint32_t last_rpt_ext_seq;
	_Atomic uint32_t last_rpt_cycle;
	_Atomic uint32_t period_pkt_count;
	_Atomic uint32_t pkt_count;
	_Atomic uint32_t sent_pkt_count;
	_Atomic uint32_t rtcp_rtp_count;
	_Atomic uint32_t high_ext_seq_recv;
	_Atomic uint32_t cycle;
	_Atomic uint32_t bad_seq;
	_Atomic uint32_t base_seq;
	_Atomic uint32_t cum_lost;
	_Atomic uint32_t last_recv_lsr_local;
	_Atomic uint32_t last_recv_lsr_peer;
	_Atomic uint32_t init;
	_Atomic uint32_t last_pkt_tsdiff;
	_Atomic uint64_t inter_jitter_bits;
	_Atomic uint32_t rtcp_sent_packets;
	_Atomic uint64_t rtcp_last_sent_us;
	_Atomic uint32_t rtp_since_last_report;
	_Atomic uint64_t rtcp_tx_drops;
} smp_rtcp_pub_t;

typedef struct smp_rtcp_tx {
	smp_rtcp_pub_t pub;
	switch_rtcp_numbers_t stats;
	uint32_t interval_ms;
	uint32_t sent_packets;
	uint64_t last_sent_us;
	uint64_t tx_drops;
	uint64_t outbound_packets_base;
	uint64_t outbound_bytes_base;
	uint32_t remote_ssrc;
	uint8_t enabled;
	uint8_t only_receiver;
	uint8_t send_rr;
	uint8_t jitter_primed;
	uint8_t dirty;
} smp_rtcp_tx_t;

typedef struct smp_slot_entry {
	_Atomic uint32_t state;
	_Atomic uint32_t fd;
	_Atomic uint32_t leg_slot;
	_Atomic uint32_t role;
	_Atomic uint64_t generation;
	_Atomic int registered_fd;
} smp_slot_entry_t;

typedef struct __attribute__((aligned(64))) smp_leg {
	/* Cache line 0: per-packet header plus inbound hot state (32+32 = 64B). */
	_Atomic uint32_t state;
	int sock_fd;
	uint16_t frame_len;
	uint16_t uring_inflight;
	uint8_t pt;
	uint8_t conn_owned;
	uint16_t _pad_hdr;
	struct smp_leg *partner;
	void *uring;
	/* Lane-local hot state: only the lane thread mutates; published
	 * periodically.  Inbound counters occupy bytes 32..63 of the first cache
	 * line; outbound counters and per-packet header metadata occupy bytes
	 * 64..127 of the second line. */
	struct {
		uint64_t inbound_packets;
		uint64_t inbound_bytes;
		uint64_t last_rx_ns;
		uint64_t last_activity_ns;
		uint64_t outbound_packets;
		uint64_t outbound_bytes;
		uint64_t last_tx_ns;
		uint32_t ssrc;
		uint32_t next_seq;
		uint32_t last_sent_ts;
		uint32_t rtp_since_last_report;
		uint32_t last_activity_valid;
		uint32_t last_in_seq;
		uint32_t last_in_seq_valid;
		uint32_t last_in_ts;
		uint32_t in_ssrc;
		uint32_t in_ssrc_valid;
		uint64_t tx_drops;
		uint64_t rx_drops;
		uint64_t quiesce_drops;
		uint64_t bad_version;
		uint64_t bad_ccxp;
		uint64_t bad_pt;
		uint64_t bad_frame_len;
		uint64_t source_drops;
		uint64_t short_drops;
		uint64_t oversize_drops;
		uint64_t stale_event_drops;
		uint64_t rtcp_event_drops;
		uint64_t input_ssrc_changes;
		uint32_t downgrade_reason;
	} hot;
	/* cold configuration/state used by control and RTCP paths */
	_Atomic int refcount;
	uint32_t lane_idx;
	uint32_t slot_idx;
	uint32_t pair_token;
	uint32_t rtp_slot;
	uint32_t rtcp_slot;
	int rtcp_fd;
	_Atomic uint32_t media_timeout;
	uint8_t rtcp_conn_owned;
	void *uring_rtcp;
	_Atomic uint64_t activity_ns;
	_Atomic uint32_t activity_valid;
	uint8_t uring_kinds;
	uint8_t uring_cancel_issued;
	uint8_t uring_op_ref;
	uint8_t uring_rtp_pending;
	uint8_t uring_rtcp_pending;
	uint16_t uring_rtp_errors;
	uint16_t uring_rtcp_errors;
	uint16_t send_errors;
	uint64_t bad_pt_times[3];
	uint64_t bad_len_times[3];
	uint8_t bad_pt_n;
	uint8_t bad_len_n;
	uint64_t generation;
	uint64_t rtp_token;
	uint64_t rtcp_token;
	struct sockaddr_storage peer_addr;
	socklen_t peer_addr_len;
	struct sockaddr_storage rtcp_peer_addr;
	socklen_t rtcp_peer_addr_len;
	smp_rtcp_ring_t rtcp_ring;
	smp_rtcp_tx_t *rtcp_tx;
	_Atomic uint32_t snap_req;
	_Atomic uint32_t snap_pub;
	smp_snapshot_t snap;
	smp_wake_t *wake;
} smp_leg_t;

typedef struct smp_lane {
	uint32_t lane_idx;
	int epfd;
	int wake_rd;
	int wake_wr;
	pthread_t thread;
	int started;
	_Atomic int stop;
	_Atomic int drain;
	_Atomic uint64_t heartbeat_ns;
	_Atomic uint32_t stats_req_pending;
	_Atomic uint64_t coord_token;
	_Atomic uint32_t coord_owner;
	smp_mpsc_ring_t key_ring;
	smp_mpsc_ring_t normal_ring;
	smp_slot_entry_t *slots;
	smp_leg_t **legs;
	smp_leg_t **rtcp_legs;
	uint32_t rtcp_legs_n;
	pthread_mutex_t rtcp_legs_mutex;
	smp_leg_t **active_legs;
	uint32_t active_legs_n;
	pthread_mutex_t active_legs_mutex;
	uint64_t last_rtcp_tick_ns;
	uint32_t max_events;
	uint64_t generation_counter;
	pthread_mutex_t remove_mutex;
	smp_leg_t **remove_q;
	int remove_q_n;
	pthread_mutex_t add_mutex;
	smp_leg_t **add_q;
	int add_q_n;
	int backend;
	void *uring_ctx;
	_Atomic int add_pending;
	_Atomic int remove_pending;
	_Atomic int remove_retry;
	_Atomic int thread_exited;
	/* lane-thread-local relay counters; published periodically */
	uint64_t stat_rx_valid;
	uint64_t stat_tx_attempt;
	uint64_t stat_tx_success;
	uint64_t stat_tx_drop;
	_Atomic uint64_t pub_rx_valid;
	_Atomic uint64_t pub_tx_attempt;
	_Atomic uint64_t pub_tx_success;
	_Atomic uint64_t pub_tx_drop;
} smp_lane_t;

SWITCH_DECLARE(smp_wake_t *) smp_wake_create(void);
SWITCH_DECLARE(smp_wake_t *) smp_wake_ref(smp_wake_t *w);
SWITCH_DECLARE(void) smp_wake_release(smp_wake_t *w);
SWITCH_DECLARE(void) smp_wake_signal(smp_wake_t *w, uint32_t pending, uint32_t fault);
SWITCH_DECLARE(uint32_t) smp_wake_consume(smp_wake_t *w, uint32_t *faults);
SWITCH_DECLARE(int) smp_wake_wait(smp_wake_t *w, int timeout_ms);

SWITCH_DECLARE(switch_status_t) smp_mpsc_init(smp_mpsc_ring_t *r, uint32_t cap);
SWITCH_DECLARE(void) smp_mpsc_destroy(smp_mpsc_ring_t *r);
SWITCH_DECLARE(int) smp_mpsc_push(smp_mpsc_ring_t *r, const smp_cmd_t *cmd);
SWITCH_DECLARE(int) smp_mpsc_pop(smp_mpsc_ring_t *r, smp_cmd_t *cmd);

SWITCH_DECLARE(smp_completion_t *) smp_completion_create(smp_wake_t *wake, uint64_t seq);
SWITCH_DECLARE(smp_completion_t *) smp_completion_ref(smp_completion_t *c);
SWITCH_DECLARE(void) smp_completion_release(smp_completion_t *c);
SWITCH_DECLARE(int) smp_completion_enqueue(smp_completion_t *c);
SWITCH_DECLARE(int) smp_completion_try_run(smp_completion_t *c);
SWITCH_DECLARE(int) smp_completion_cancel(smp_completion_t *c);
SWITCH_DECLARE(void) smp_completion_finish(smp_completion_t *c, int result, int failed);

SWITCH_DECLARE(switch_status_t) smp_rtcp_ring_init(smp_rtcp_ring_t *r, uint32_t cap);
SWITCH_DECLARE(void) smp_rtcp_ring_destroy(smp_rtcp_ring_t *r);
SWITCH_DECLARE(int) smp_rtcp_ring_push(smp_rtcp_ring_t *r, const smp_rtcp_event_t *ev);
SWITCH_DECLARE(int) smp_rtcp_ring_pop(smp_rtcp_ring_t *r, smp_rtcp_event_t *out);

SWITCH_DECLARE(smp_leg_t *) smp_leg_create(int sock_fd, uint32_t pair_token, uint32_t rtcp_cap);
SWITCH_DECLARE(smp_leg_t *) smp_leg_ref(smp_leg_t *leg);
SWITCH_DECLARE(void) smp_leg_release(smp_leg_t *leg);
SWITCH_DECLARE(uint64_t) smp_now_mono_ns(void);
SWITCH_DECLARE(void) smp_snapshot_write_begin(smp_snapshot_t *s);
SWITCH_DECLARE(void) smp_snapshot_write_end(smp_snapshot_t *s);
SWITCH_DECLARE(int) smp_snapshot_read(const smp_snapshot_t *s, smp_snapshot_t *out);

SWITCH_DECLARE(int) smp_token_valid(const smp_slot_entry_t *entry, uint32_t slot,
									uint32_t role, uint64_t gen, int fd);

SWITCH_DECLARE(void) smp_leg_configure(smp_leg_t *leg, const struct sockaddr *peer, socklen_t peer_len,
									   const struct sockaddr *rtcp_peer, socklen_t rtcp_peer_len,
									   uint32_t ssrc, uint32_t next_seq, uint32_t last_ts,
									   uint8_t pt, uint16_t frame_len);
SWITCH_DECLARE(void) smp_leg_set_rtcp_fd(smp_leg_t *leg, int rtcp_fd);
SWITCH_DECLARE(void) smp_leg_seed_activity(smp_leg_t *leg, uint64_t last_media_us, uint32_t media_timeout);
SWITCH_DECLARE(void) smp_leg_seed_rtcp(smp_leg_t *leg, const switch_rtp_media_plane_info_t *info);
SWITCH_DECLARE(void) smp_leg_rtcp_publish(smp_leg_t *leg);
SWITCH_DECLARE(int) smp_leg_export_rtcp(smp_leg_t *leg, switch_rtp_media_plane_snapshot_t *out);
SWITCH_DECLARE(int) smp_rtcp_validate_datagram(const unsigned char *data, uint32_t len, uint32_t *fresh_out);
SWITCH_DECLARE(void) smp_leg_set_partner(smp_leg_t *a, smp_leg_t *b);
SWITCH_DECLARE(void) smp_leg_set_wake(smp_leg_t *leg, smp_wake_t *wake);
SWITCH_DECLARE(void) smp_leg_publish(smp_leg_t *leg);

SWITCH_DECLARE(switch_status_t) smp_lane_init(smp_lane_t *lane, uint32_t idx, uint32_t max_events);
SWITCH_DECLARE(void) smp_lane_destroy(smp_lane_t *lane);
SWITCH_DECLARE(switch_status_t) smp_lane_start(smp_lane_t *lane);
SWITCH_DECLARE(void) smp_lane_stop(smp_lane_t *lane);
SWITCH_DECLARE(switch_status_t) smp_lane_add_pair(smp_lane_t *lane, smp_leg_t *a, smp_leg_t *b);
SWITCH_DECLARE(void) smp_lane_wake(smp_lane_t *lane);
SWITCH_DECLARE(uint64_t) smp_lane_heartbeat(const smp_lane_t *lane);

SWITCH_END_EXTERN_C

#endif /* SWITCH_MEDIA_PLANE_PVT_H */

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
