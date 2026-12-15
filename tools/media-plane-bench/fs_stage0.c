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
 * fs_stage0.c -- production-faithful media-plane Stage 0 benchmark.
 *
 * Creates real FreeSWITCH sessions, real core-media RTP engines (switch_rtp),
 * real switch_ivr_multi_threaded_bridge() calls, and real UDP peers in a child
 * process.  Measures whole-process CPU (getrusage RUSAGE_SELF) of the
 * FreeSWITCH-side process only.
 *
 * Modes:
 *   proxy                  : CF_PROXY_MEDIA same-codec relay (production proxy_media)
 *   normal --timer ticking : ordinary bridge, default softtimer ticking
 *   normal --timer notick  : ordinary bridge, rtp_notimer_during_bridge=true
 */

#include <switch.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/wait.h>
#include <sys/resource.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include "switch_media_plane.h"

#define MAX_CALLS 5000
#define MAX_LEGS 10000

static switch_endpoint_interface_t bench_ep;
static switch_io_routines_t bench_io;
static switch_state_handler_table_t bench_state;

typedef struct {
	unsigned long long rx_count;
	unsigned long long bad_ver;
	unsigned long long bad_pt;
	unsigned long long bad_len;
	unsigned long long seq_gaps;
	unsigned long long ts_jumps;
	unsigned long long ssrc_changes;
	unsigned long long payload_mismatch;
	unsigned long long bad_ccxp;
	unsigned long long bad_frame_len;
	unsigned long long source_drops;
	unsigned long long marker_mismatch;
	unsigned long long seq_map_mismatch;
	unsigned long long ts_map_mismatch;
	unsigned long long ssrc_map_mismatch;
	unsigned long long pt_map_mismatch;
	unsigned long long duplicate_packets;
	unsigned long long out_of_order;
	unsigned short last_seq;
	uint32_t last_ts;
	uint32_t last_ssrc;
	int has_seq;
} leg_rx_stats_t;

typedef struct {
	char pad0[64];
	unsigned long long tx;
	unsigned long long tx_errors;
	unsigned long long rx;
	unsigned long long rx_bad;
	unsigned long long tx_m;
	unsigned long long rx_m;
	unsigned long long lat_samples;
	unsigned long long lat_clipped;
	unsigned long long lat_buckets[64];
	char pad1[64];
} __attribute__((aligned(64))) worker_stats_t;

typedef struct {
	volatile int go;
	volatile int stop_tx;
	volatile int quit;
	volatile int measure_epoch;
	volatile uint32_t trim_start_us;
	volatile uint32_t trim_len_us;
	volatile int inject_bad_pt_leg; /* gi + 1; peer sends 3 wrong-PT packets */
	volatile int inject_bad_pt_done;
	volatile int inject_close_leg;  /* gi + 1; peer closes its socket */
	volatile int inject_close_done;
	volatile int inject_burst_leg;  /* gi + 1; peer sends a burst of valid RTP */
	volatile int inject_burst_done;
	volatile int inject_rtcp_leg;   /* gi + 1; peer sends one RTCP RR */
	volatile int inject_rtcp_done;
	volatile int inject_rtcp_burst_leg; /* gi + 1; peer sends an RR burst */
	volatile int inject_rtcp_burst_done;
	unsigned long long tx_total;
	unsigned long long tx_errors;
	unsigned long long rx_total;
	unsigned long long rx_bad;
	unsigned long long rtcp_tx_total;
	unsigned long long rtcp_rx_total;
	unsigned long long lat_buckets[64];
	unsigned long long lat_samples;
	unsigned long long lat_clipped;
	/* per-peer-worker cacheline-isolated shards */
	worker_stats_t wstats[32];
	unsigned long long rx_per_leg[MAX_LEGS];
	leg_rx_stats_t leg_stats[MAX_LEGS];
	struct sockaddr_in fs_addr[MAX_LEGS];
} shared_stats_t;

typedef struct {
	int fd;
	int rtcp_fd;
	struct sockaddr_in addr;
	struct sockaddr_in rtcp_addr;
	struct sockaddr_in fs_addr;
	switch_port_t fs_port;
	int call_idx;
	int side;
} peer_leg_t;

typedef struct {
	switch_core_session_t *sa;
	switch_core_session_t *sb;
	switch_channel_t *cha;
	switch_channel_t *chb;
	switch_rtp_t *rtpa;
	switch_rtp_t *rtpb;
	pthread_t bridge_thread;
	int bridge_started;
} call_t;

typedef struct {
	int calls;
	int measure_secs;
	int warmup_secs;
	int idle_secs;
	int pps;
	int proxy;
	int ticking;
	const char *rtcp_mode;
	int verify_control;
	const char *json_path;
	const char *conf_dir;
} cfg_t;

static cfg_t g_cfg;
static call_t g_calls[MAX_CALLS];
static peer_leg_t g_peer_legs[MAX_LEGS];
static shared_stats_t *g_shared;
static int g_worker_idx;
static int g_have_shared;

/* ------------------------- benchmark endpoint ------------------------- */

static switch_status_t bench_read_frame(switch_core_session_t *session, switch_frame_t **frame,
										switch_io_flag_t flags, int stream_id)
{
	return switch_core_media_read_frame(session, frame, flags, stream_id, SWITCH_MEDIA_TYPE_AUDIO);
}

static switch_status_t bench_write_frame(switch_core_session_t *session, switch_frame_t *frame,
										 switch_io_flag_t flags, int stream_id)
{
	return switch_core_media_write_frame(session, frame, flags, stream_id, SWITCH_MEDIA_TYPE_AUDIO);
}

static switch_status_t bench_receive_message(switch_core_session_t *session, switch_core_session_message_t *msg)
{
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t bench_kill_channel(switch_core_session_t *session, int sig)
{
	return SWITCH_STATUS_SUCCESS;
}

static switch_status_t bench_send_dtmf(switch_core_session_t *session, const switch_dtmf_t *dtmf)
{
	return SWITCH_STATUS_SUCCESS;
}

static switch_call_cause_t bench_outgoing_channel(switch_core_session_t *session, switch_event_t *var_event,
												  switch_caller_profile_t *outbound_profile,
												  switch_core_session_t **new_session, switch_memory_pool_t **pool,
												  switch_originate_flag_t flags, switch_call_cause_t *cancel_cause)
{
	return SWITCH_CAUSE_DESTINATION_OUT_OF_ORDER;
}

static switch_status_t bench_on_init(switch_core_session_t *session)
{
	switch_channel_t *ch = switch_core_session_get_channel(session);

	switch_channel_set_flag(ch, CF_AUDIO);
	switch_channel_set_state(ch, CS_CONSUME_MEDIA);
	return SWITCH_STATUS_FALSE;
}

static void init_core(const char *confdir)
{
	const char *err = NULL;
	static char libdir[1024] = "";
	Dl_info info;
	const char *slash;
	const char *dirs[] = {
		"/tmp/fs_stage0_rt/mod", "/tmp/fs_stage0_rt/log", "/tmp/fs_stage0_rt/run",
		"/tmp/fs_stage0_rt/db", "/tmp/fs_stage0_rt/rec", "/tmp/fs_stage0_rt/sounds",
		"/tmp/fs_stage0_rt/cache", "/tmp/fs_stage0_rt/scripts", "/tmp/fs_stage0_rt/htdocs",
		"/tmp/fs_stage0_rt/grammar", "/tmp/fs_stage0_rt/fonts", "/tmp/fs_stage0_rt/images",
		"/tmp/fs_stage0_rt/storage", "/tmp/fs_stage0_rt/data", "/tmp/fs_stage0_rt/localstate",
		"/tmp/fs_stage0_rt/certs", NULL
	};
	int di;

	if (dladdr((void *) switch_core_init, &info) && info.dli_fname) {
		strncpy(libdir, info.dli_fname, sizeof(libdir) - 1);
		slash = strrchr(libdir, '/');
		if (slash) {
			libdir[slash - libdir] = '\0';
		} else {
			strcpy(libdir, ".");
		}
	} else {
		strcpy(libdir, ".");
	}
	mkdir("/tmp/fs_stage0_rt", 0700);
	for (di = 0; dirs[di]; di++) {
		mkdir(dirs[di], 0700);
	}
	SWITCH_GLOBAL_dirs.base_dir = strdup("/tmp/fs_stage0_rt");
	SWITCH_GLOBAL_dirs.conf_dir = strdup(confdir);
	SWITCH_GLOBAL_dirs.mod_dir = strdup("/tmp/fs_stage0_rt/mod");
	SWITCH_GLOBAL_dirs.lib_dir = strdup(libdir);
	SWITCH_GLOBAL_dirs.log_dir = strdup("/tmp/fs_stage0_rt/log");
	SWITCH_GLOBAL_dirs.run_dir = strdup("/tmp/fs_stage0_rt/run");
	SWITCH_GLOBAL_dirs.db_dir = strdup("/tmp/fs_stage0_rt/db");
	SWITCH_GLOBAL_dirs.temp_dir = strdup("/tmp");
	SWITCH_GLOBAL_dirs.recordings_dir = strdup("/tmp/fs_stage0_rt/rec");
	SWITCH_GLOBAL_dirs.sounds_dir = strdup("/tmp/fs_stage0_rt/sounds");
	SWITCH_GLOBAL_dirs.cache_dir = strdup("/tmp/fs_stage0_rt/cache");
	SWITCH_GLOBAL_dirs.script_dir = strdup("/tmp/fs_stage0_rt/scripts");
	SWITCH_GLOBAL_dirs.htdocs_dir = strdup("/tmp/fs_stage0_rt/htdocs");
	SWITCH_GLOBAL_dirs.grammar_dir = strdup("/tmp/fs_stage0_rt/grammar");
	SWITCH_GLOBAL_dirs.fonts_dir = strdup("/tmp/fs_stage0_rt/fonts");
	SWITCH_GLOBAL_dirs.images_dir = strdup("/tmp/fs_stage0_rt/images");
	SWITCH_GLOBAL_dirs.storage_dir = strdup("/tmp/fs_stage0_rt/storage");
	SWITCH_GLOBAL_dirs.data_dir = strdup("/tmp/fs_stage0_rt/data");
	SWITCH_GLOBAL_dirs.localstate_dir = strdup("/tmp/fs_stage0_rt/localstate");
	SWITCH_GLOBAL_dirs.certs_dir = strdup("/tmp/fs_stage0_rt/certs");
	switch_core_set_globals();
	if (switch_core_init_and_modload(SCF_LOG_DISABLE, SWITCH_TRUE, &err) != SWITCH_STATUS_SUCCESS) {
		fprintf(stderr, "fs_stage0: core init failed: %s\n", err ? err : "?");
		exit(1);
	}
	switch_core_session_limit(MAX_CALLS * 2 + 100);
}

static void setup_endpoint(void)
{
	switch_memory_pool_t *pool = NULL;

	if (switch_core_new_memory_pool(&pool) != SWITCH_STATUS_SUCCESS) {
		fprintf(stderr, "fs_stage0: pool failed\n");
		exit(1);
	}
	memset(&bench_io, 0, sizeof(bench_io));
	bench_io.outgoing_channel = bench_outgoing_channel;
	bench_io.read_frame = bench_read_frame;
	bench_io.write_frame = bench_write_frame;
	bench_io.kill_channel = bench_kill_channel;
	bench_io.send_dtmf = bench_send_dtmf;
	bench_io.receive_message = bench_receive_message;
	memset(&bench_state, 0, sizeof(bench_state));
	bench_state.on_init = bench_on_init;
	memset(&bench_ep, 0, sizeof(bench_ep));
	bench_ep.interface_name = "bench";
	bench_ep.io_routines = &bench_io;
	bench_ep.state_handler = &bench_state;
	switch_thread_rwlock_create(&bench_ep.rwlock, pool);
	switch_mutex_init(&bench_ep.reflock, SWITCH_MUTEX_NESTED, pool);
	bench_ep.refs = 0;
	bench_ep.parent = switch_core_alloc(pool, sizeof(*bench_ep.parent));
	bench_ep.parent->module_name = "bench";
	bench_ep.parent->pool = pool;
	switch_thread_rwlock_create(&bench_ep.parent->rwlock, pool);
	bench_ep.parent->refs = 0;
}

/* ------------------------- peer / media setup ------------------------- */

static int bind_peer(peer_leg_t *leg)
{
	int fd;
	int rfd = -1;
	socklen_t alen;
	int bufsz = 1 << 20;
	int rtcp_on = g_cfg.rtcp_mode && !strcmp(g_cfg.rtcp_mode, "on");
	int tries;

	leg->rtcp_fd = -1;
	for (tries = 0; tries < 64; tries++) {
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd < 0) {
			return -1;
		}
		setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
		setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
		memset(&leg->addr, 0, sizeof(leg->addr));
		leg->addr.sin_family = AF_INET;
		leg->addr.sin_addr.s_addr = htonl(0x7f000001);
		leg->addr.sin_port = 0;
		alen = sizeof(leg->addr);
		if (bind(fd, (struct sockaddr *) &leg->addr, sizeof(leg->addr)) != 0 ||
			getsockname(fd, (struct sockaddr *) &leg->addr, &alen) != 0) {
			close(fd);
			return -1;
		}
		if (!rtcp_on) break;
		{
			uint16_t rport = (uint16_t) (ntohs(leg->addr.sin_port) + 1);
			if (rport < 2) {
				close(fd);
				continue;
			}
			rfd = socket(AF_INET, SOCK_DGRAM, 0);
			if (rfd < 0) {
				close(fd);
				return -1;
			}
			setsockopt(rfd, SOL_SOCKET, SO_RCVBUF, &bufsz, sizeof(bufsz));
			setsockopt(rfd, SOL_SOCKET, SO_SNDBUF, &bufsz, sizeof(bufsz));
			memset(&leg->rtcp_addr, 0, sizeof(leg->rtcp_addr));
			leg->rtcp_addr.sin_family = AF_INET;
			leg->rtcp_addr.sin_addr.s_addr = htonl(0x7f000001);
			leg->rtcp_addr.sin_port = htons(rport);
			if (bind(rfd, (struct sockaddr *) &leg->rtcp_addr, sizeof(leg->rtcp_addr)) == 0) {
				break;
			}
			close(rfd);
			rfd = -1;
		}
		close(fd);
		fd = -1;
	}
	if (fd < 0) return -1;
	leg->fd = fd;
	leg->rtcp_fd = rfd;
	return 0;
}

static switch_core_session_t *create_media_session(const char *name, uint16_t peer_port,
												   int proxy, int notimer, switch_port_t *local_port,
												   switch_rtp_t **rtp_out)
{
	switch_core_session_t *session;
	switch_channel_t *ch;
	switch_memory_pool_t *pool;
	switch_caller_profile_t *cp;
	switch_core_media_params_t *mparams;
	switch_media_handle_t *smh = NULL;
	char sdp[512];
	char rtcp_line[64] = "";
	uint8_t match, proceed = 0;
	const char *port_var;

	session = switch_core_session_request(&bench_ep, SWITCH_CALL_DIRECTION_INBOUND, SOF_NO_LIMITS, NULL);
	if (!session) {
		return NULL;
	}
	pool = switch_core_session_get_pool(session);
	switch_core_session_add_stream(session, NULL);
	ch = switch_core_session_get_channel(session);
	switch_channel_set_name(ch, name);
	cp = switch_caller_profile_new(pool, "bench", NULL, "bench", "1000", "127.0.0.1",
								   NULL, NULL, NULL, "bench", "default", "1000");
	if (cp) {
		switch_channel_set_caller_profile(ch, cp);
	}
	switch_channel_set_flag(ch, CF_AUDIO);
	if (notimer) {
		switch_channel_set_variable(ch, "rtp_notimer_during_bridge", "true");
	}
	switch_channel_set_variable(ch, "absolute_codec_string", "PCMU");
	switch_channel_set_variable(ch, "rtp_timer_name", "soft");
	switch_channel_set_variable(ch, "disable_rtp_auto_adjust", "true");

	mparams = switch_core_session_alloc(session, sizeof(*mparams));
	mparams->inbound_codec_string = switch_core_session_strdup(session, "PCMU");
	mparams->outbound_codec_string = switch_core_session_strdup(session, "PCMU");
	mparams->rtpip = switch_core_session_strdup(session, "127.0.0.1");
	mparams->timer_name = switch_core_session_strdup(session, "soft");
	if (switch_media_handle_create(&smh, session, mparams) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}
	if (g_cfg.rtcp_mode && !strcmp(g_cfg.rtcp_mode, "on")) {
		snprintf(rtcp_line, sizeof(rtcp_line), "a=rtcp:%u\n", (unsigned int) (peer_port + 1));
	}
	snprintf(sdp, sizeof(sdp),
			 "v=0\n"
			 "o=bench 1 1 IN IP4 127.0.0.1\n"
			 "s=-\n"
			 "c=IN IP4 127.0.0.1\n"
			 "t=0 0\n"
			 "m=audio %u RTP/AVP 0\n"
			 "%s"
			 "a=rtpmap:0 PCMU/8000\n"
			 "a=ssrc:1234 cname:bench\n", peer_port, rtcp_line);
	if (switch_core_media_prepare_codecs(session, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}
	match = switch_core_media_negotiate_sdp(session, sdp, &proceed, SDP_OFFER);
	if (match != 1) {
		return NULL;
	}
	if (switch_core_media_choose_ports(session, SWITCH_TRUE, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}
	if (proxy) {
		/* proxy_media is selected after codec negotiation; activate_rtp takes the proxy branch */
		switch_channel_set_flag(ch, CF_PROXY_MEDIA);
	}
	if (switch_core_media_activate_rtp(session) != SWITCH_STATUS_SUCCESS) {
		return NULL;
	}
	port_var = switch_channel_get_variable(ch, SWITCH_LOCAL_MEDIA_PORT_VARIABLE);
	if (!port_var) {
		return NULL;
	}
	*local_port = (switch_port_t) atoi(port_var);
	if (rtp_out) {
		*rtp_out = switch_core_media_get_rtp_session(session, SWITCH_MEDIA_TYPE_AUDIO);
	}
	switch_channel_set_flag(ch, CF_ANSWERED);
	switch_channel_set_state(ch, CS_CONSUME_MEDIA);
	return session;
}

/* ------------------------- bridge thread ------------------------- */

static void *bridge_main(void *arg)
{
	call_t *c = arg;

	switch_ivr_multi_threaded_bridge(c->sa, c->sb, NULL, NULL, NULL);
	return NULL;
}

/* ------------------------- child peer process ------------------------- */

static double mono_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000ULL + (uint64_t) ts.tv_nsec;
}

static void lat_record(uint32_t tsend_us)
{
	uint32_t nsend_us = (uint32_t) (mono_ns() / 1000ULL);
	uint32_t delta = nsend_us - tsend_us;
	unsigned long long dus, b = 0;
	if (delta < 1000000u) {
		dus = delta;
		while (dus > 1ULL && b < 63ULL) {
			dus >>= 1;
			b++;
		}
		__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].lat_buckets[b], 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].lat_samples, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].lat_clipped, 1, __ATOMIC_RELAXED);
	}
}

static struct pollfd g_child_pfds[MAX_LEGS * 2];
static unsigned long long g_child_seq[MAX_LEGS];
static double g_child_next_send[MAX_LEGS];
static unsigned char g_child_pkt_buf[MAX_LEGS * 2048];

static int child_run(int start_idx, int count)
{
	struct pollfd *pfds = g_child_pfds;
	unsigned long long *seq = g_child_seq;
	double *next_send = g_child_next_send;
	int i;
	double period = 1.0 / (double) g_cfg.pps;
	double samples = 8000.0 / (double) g_cfg.pps;
	double payload_len = 8000.0 / (double) g_cfg.pps;
	unsigned char *pkt_buf = g_child_pkt_buf;
	int pkt_len;
	double t0, next_tick;
	unsigned char rbuf[2048];
	int rtcp_on = g_cfg.rtcp_mode && !strcmp(g_cfg.rtcp_mode, "on");
	int burst_sent = 0;

	if (payload_len < 12) {
		payload_len = 12;
	}
	pkt_len = 12 + (int) payload_len;
	if (pkt_len > 2048 || start_idx < 0 || count < 0 || start_idx + count > MAX_LEGS) {
		return 1;
	}
	memset(pfds, 0, sizeof(*pfds) * (size_t) (count * 2));
	for (i = 0; i < MAX_LEGS; i++) {
		if (i < start_idx || i >= start_idx + count) {
			if (g_peer_legs[i].fd >= 0) {
				close(g_peer_legs[i].fd);
				g_peer_legs[i].fd = -1;
			}
			if (g_peer_legs[i].rtcp_fd >= 0) {
				close(g_peer_legs[i].rtcp_fd);
				g_peer_legs[i].rtcp_fd = -1;
			}
		}
	}
	for (i = 0; i < count; i++) {
		int gi = start_idx + i;
		peer_leg_t *leg = &g_peer_legs[gi];
		pfds[i].fd = leg->fd;
		pfds[i].events = POLLIN;
		pfds[count + i].fd = (rtcp_on && leg->rtcp_fd >= 0) ? leg->rtcp_fd : -1;
		pfds[count + i].events = POLLIN;
		seq[i] = 0;
		/* per-leg packet: valid RTP v2 PCMU, payload pattern includes leg id */
		memset(pkt_buf + (size_t) i * 2048, (unsigned char) (0x40 + (gi & 0x3f)), (size_t) pkt_len);
		pkt_buf[(size_t) i * 2048] = 0x80;
		pkt_buf[(size_t) i * 2048 + 1] = 0x00;
	}
	while (!__atomic_load_n(&g_shared->go, __ATOMIC_ACQUIRE) &&
		   !__atomic_load_n(&g_shared->quit, __ATOMIC_ACQUIRE)) {
		usleep(1000);
	}
	t0 = mono_sec();
	for (i = 0; i < count; i++) {
		next_send[i] = t0 + (period * (double) i) / (double) (count ? count : 1);
	}
	next_tick = t0;
	if (rtcp_on) {
		for (i = 0; i < count; i++) {
			int gi = start_idx + i;
			peer_leg_t *leg = &g_peer_legs[gi];
			struct sockaddr_in dst;
			unsigned char rr[12];
			ssize_t sn;
			if (leg->rtcp_fd < 0) continue;
			dst = g_shared->fs_addr[gi];
			dst.sin_port = htons((uint16_t) (ntohs(dst.sin_port) + 1));
			memset(rr, 0, sizeof(rr));
			rr[0] = 0x80; rr[1] = 201; rr[2] = 0; rr[3] = 2;
			rr[4] = 0x11; rr[5] = 0x22; rr[6] = 0x33; rr[7] = (unsigned char) (gi & 0xff);
			sn = sendto(leg->rtcp_fd, rr, sizeof(rr), 0, (struct sockaddr *) &dst, sizeof(dst));
			if (sn == (ssize_t) sizeof(rr)) {
				__atomic_fetch_add(&g_shared->rtcp_tx_total, 1, __ATOMIC_RELAXED);
			}
		}
	}

	while (!__atomic_load_n(&g_shared->quit, __ATOMIC_ACQUIRE)) {
		double now = mono_sec();
		int timeout_ms = 1;
		int r;

		if (next_tick > now) {
			double d = (next_tick - now) * 1000.0;
			timeout_ms = d < 1.0 ? 1 : (d > 5.0 ? 5 : (int) d);
		}
		r = poll(pfds, (nfds_t) (rtcp_on ? count * 2 : count), timeout_ms);
		if (r > 0) {
			if (rtcp_on) {
				for (i = 0; i < count; i++) {
					if (pfds[count + i].fd < 0 || !(pfds[count + i].revents & (POLLIN | POLLERR))) {
						continue;
					}
					for (;;) {
						ssize_t rn = recv(pfds[count + i].fd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
						if (rn <= 0) break;
						if (rn >= 4 && (rbuf[0] >> 6) == 2) {
							__atomic_fetch_add(&g_shared->rtcp_rx_total, 1, __ATOMIC_RELAXED);
						}
					}
				}
			}
			for (i = 0; i < count; i++) {
				int gi = start_idx + i;
				if (!(pfds[i].revents & (POLLIN | POLLERR))) {
					continue;
				}
				for (;;) {
					ssize_t n = recv(pfds[i].fd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
					if (n <= 0) {
						break;
					}
					if (n >= 12 && (rbuf[0] & 0xc0) == 0x80) {
						leg_rx_stats_t *ls = &g_shared->leg_stats[gi];
						uint16_t seq_n;
						uint32_t ts, ssrc;
						int j;
						int mismatch = 0;
						unsigned char expected = (unsigned char) (0x40 + ((gi ^ 1) & 0x3f));
						__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].rx, 1, __ATOMIC_RELAXED);
						g_shared->rx_per_leg[gi]++;
						ls->rx_count++;
						seq_n = (uint16_t) ((rbuf[2] << 8) | rbuf[3]);
						ts = ((uint32_t) rbuf[4] << 24) | ((uint32_t) rbuf[5] << 16) |
							((uint32_t) rbuf[6] << 8) | (uint32_t) rbuf[7];
						ssrc = ((uint32_t) rbuf[8] << 24) | ((uint32_t) rbuf[9] << 16) |
							((uint32_t) rbuf[10] << 8) | (uint32_t) rbuf[11];
						{
							uint32_t epmark = 0;
							uint32_t tsend_us = 0;
							uint32_t tstart = __atomic_load_n(&g_shared->trim_start_us, __ATOMIC_ACQUIRE);
							uint32_t tlen = __atomic_load_n(&g_shared->trim_len_us, __ATOMIC_ACQUIRE);
							if (n >= 20) {
								memcpy(&epmark, rbuf + 16, 4);
								memcpy(&tsend_us, rbuf + 12, 4);
							}
							if (epmark == 1u && tlen > 0u && (uint32_t) (tsend_us - tstart) < tlen) {
								__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].rx_m, 1, __ATOMIC_RELAXED);
							}
						}
						if ((rbuf[0] & 0x3f) != 0) {
							ls->bad_ccxp++;
						}
						if ((rbuf[1] & 0x7f) != 0) {
							ls->bad_pt++;
							ls->pt_map_mismatch++;
						}
						if ((rbuf[1] & 0x80) != 0) {
							ls->marker_mismatch++;
						}
						if ((int) n != pkt_len) {
							ls->bad_len++;
							ls->bad_frame_len++;
						}
						if (ls->has_seq) {
							int16_t sdiff = (int16_t) (seq_n - ls->last_seq);
							if (sdiff == 0) {
								ls->duplicate_packets++;
							} else if (sdiff != 1) {
								ls->seq_gaps++;
								ls->seq_map_mismatch++;
								if (sdiff < 0) ls->out_of_order++;
							}
							if (ts != ls->last_ts + (uint32_t) (uint32_t) samples) {
								ls->ts_jumps++;
								ls->ts_map_mismatch++;
							}
							if (ssrc != ls->last_ssrc) {
								ls->ssrc_changes++;
								ls->ssrc_map_mismatch++;
							}
						}
						ls->last_seq = seq_n;
						ls->last_ts = ts;
						ls->last_ssrc = ssrc;
						ls->has_seq = 1;
						if ((int) n == pkt_len) {
							uint32_t tsend;
							uint32_t epmark = 0;
							uint32_t tstart = __atomic_load_n(&g_shared->trim_start_us, __ATOMIC_ACQUIRE);
							uint32_t tlen = __atomic_load_n(&g_shared->trim_len_us, __ATOMIC_ACQUIRE);
							uint64_t pat = 0x0101010101010101ULL * (uint64_t) expected;
							memcpy(&tsend, rbuf + 12, 4);
							memcpy(&epmark, rbuf + 16, 4);
							if (epmark == 1u && tlen > 0u && (uint32_t) (tsend - tstart) < tlen) lat_record(tsend);
							for (j = 20; j + 8 <= pkt_len; j += 8) {
								uint64_t v;
								memcpy(&v, rbuf + j, sizeof(v));
								if (v != pat) { mismatch = 1; break; }
							}
							for (; !mismatch && j < pkt_len; j++) {
								if (rbuf[j] != expected) mismatch = 1;
							}
							if (mismatch) {
								ls->payload_mismatch++;
							}
						}
					} else {
						int gi_bad = start_idx + i;
						if (n >= 12) {
							g_shared->leg_stats[gi_bad].bad_ver++;
						} else {
							__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].rx_bad, 1, __ATOMIC_RELAXED);
						}
					}
				}
			}
		}
		now = mono_sec();
		if (now >= next_tick) {
			next_tick += 0.001;
			if (next_tick < now) {
				next_tick = now + 0.001;
			}
			/* Test-only deterministic injections (verify-control mode). */
			for (i = 0; i < count; i++) {
				int gi = start_idx + i;
				peer_leg_t *leg = &g_peer_legs[gi];
				unsigned char *p = pkt_buf + (size_t) i * 2048;
				if (__atomic_load_n(&g_shared->inject_close_leg, __ATOMIC_ACQUIRE) == gi + 1 &&
					(leg->fd >= 0 || leg->rtcp_fd >= 0)) {
					if (leg->fd >= 0) {
						close(leg->fd);
						leg->fd = -1;
						pfds[i].fd = -1;
					}
					if (leg->rtcp_fd >= 0) {
						close(leg->rtcp_fd);
						leg->rtcp_fd = -1;
						pfds[count + i].fd = -1;
					}
					__atomic_store_n(&g_shared->inject_close_done, gi + 1, __ATOMIC_RELEASE);
				}
				if (__atomic_load_n(&g_shared->inject_bad_pt_leg, __ATOMIC_ACQUIRE) == gi + 1 &&
					leg->fd >= 0 &&
					__atomic_exchange_n(&g_shared->inject_bad_pt_done, 3, __ATOMIC_ACQ_REL) == 0) {
					int k;
					for (k = 0; k < 3; k++) {
						uint16_t s16 = htons((uint16_t) (seq[i] & 0xffff));
						uint32_t ts32 = htonl((uint32_t) (seq[i] * (uint32_t) samples));
						uint32_t ssrc32 = htonl(0x10000000u + (uint32_t) gi);
						memcpy(p + 2, &s16, 2);
						memcpy(p + 4, &ts32, 4);
						memcpy(p + 8, &ssrc32, 4);
						p[1] = 9;
						(void) sendto(leg->fd, p, (size_t) pkt_len, 0,
									  (struct sockaddr *) &g_shared->fs_addr[gi], sizeof(g_shared->fs_addr[gi]));
						p[1] = 0;
						seq[i]++;
					}
				}
				if (__atomic_load_n(&g_shared->inject_burst_leg, __ATOMIC_ACQUIRE) == gi + 1 &&
					leg->fd >= 0 && burst_sent < 128) {
					uint16_t s16 = htons((uint16_t) (seq[i] & 0xffff));
					uint32_t ts32 = htonl((uint32_t) (seq[i] * (uint32_t) samples));
					uint32_t ssrc32 = htonl(0x10000000u + (uint32_t) gi);
					uint32_t ep32 = 0;
					uint32_t tsend = (uint32_t) (mono_ns() / 1000ULL);
					memcpy(p + 2, &s16, 2);
					memcpy(p + 4, &ts32, 4);
					memcpy(p + 8, &ssrc32, 4);
					memcpy(p + 12, &tsend, 4);
					memcpy(p + 16, &ep32, 4);
					(void) sendto(leg->fd, p, (size_t) pkt_len, 0,
								  (struct sockaddr *) &g_shared->fs_addr[gi], sizeof(g_shared->fs_addr[gi]));
					seq[i]++;
					burst_sent++;
					if (burst_sent >= 128) {
						__atomic_store_n(&g_shared->inject_burst_done, 1, __ATOMIC_RELEASE);
					}
				}
				if (rtcp_on && leg->rtcp_fd >= 0) {
					struct sockaddr_in dst = g_shared->fs_addr[gi];
					unsigned char rr[12];
					unsigned long long tag;
					dst.sin_port = htons((uint16_t) (ntohs(dst.sin_port) + 1));
					memset(rr, 0, sizeof(rr));
					rr[0] = 0x80;
					rr[1] = 201;
					rr[2] = 0;
					rr[3] = 2;
					tag = 0x55000000u + (unsigned long long) (unsigned int) gi;
					memcpy(rr + 4, &tag, 4);
					if (__atomic_load_n(&g_shared->inject_rtcp_leg, __ATOMIC_ACQUIRE) == gi + 1 &&
						__atomic_exchange_n(&g_shared->inject_rtcp_done, 1, __ATOMIC_ACQ_REL) == 0) {
						(void) sendto(leg->rtcp_fd, rr, sizeof(rr), 0,
									  (struct sockaddr *) &dst, sizeof(dst));
					}
					if (__atomic_load_n(&g_shared->inject_rtcp_burst_leg, __ATOMIC_ACQUIRE) == gi + 1 &&
						__atomic_exchange_n(&g_shared->inject_rtcp_burst_done, 1, __ATOMIC_ACQ_REL) == 0) {
						int k;
						for (k = 0; k < 512; k++) {
							(void) sendto(leg->rtcp_fd, rr, sizeof(rr), 0,
										  (struct sockaddr *) &dst, sizeof(dst));
						}
					}
				}
			}
			if (!__atomic_load_n(&g_shared->stop_tx, __ATOMIC_ACQUIRE)) {
				for (i = 0; i < count; i++) {
					int gi = start_idx + i;
					if (now >= next_send[i]) {
						unsigned char *p = pkt_buf + (size_t) i * 2048;
						uint16_t s16 = htons((uint16_t) (seq[i] & 0xffff));
						uint32_t ts32 = htonl((uint32_t) (seq[i] * (uint32_t) samples));
						uint32_t ssrc32 = htonl(0x10000000u + (uint32_t) gi);
						ssize_t n = -1;
						uint32_t tsend = (uint32_t) (mono_ns() / 1000ULL);
						int ep = __atomic_load_n(&g_shared->measure_epoch, __ATOMIC_ACQUIRE);
						uint32_t ep32 = (uint32_t) ep;
						memcpy(p + 2, &s16, 2);
						memcpy(p + 4, &ts32, 4);
						memcpy(p + 8, &ssrc32, 4);
						memcpy(p + 12, &tsend, 4);
						memcpy(p + 16, &ep32, 4);
						if (g_peer_legs[gi].fd >= 0) {
							int tries;
							for (tries = 0; tries < 4; tries++) {
								n = sendto(g_peer_legs[gi].fd, p, (size_t) pkt_len, 0,
										   (struct sockaddr *) &g_shared->fs_addr[gi], sizeof(g_shared->fs_addr[gi]));
								if (n == pkt_len || (errno != EAGAIN && errno != ENOBUFS && errno != EINTR && errno != EPERM)) break;
							}
						}
						if (n == pkt_len) {
							uint32_t tstart = __atomic_load_n(&g_shared->trim_start_us, __ATOMIC_ACQUIRE);
							uint32_t tlen = __atomic_load_n(&g_shared->trim_len_us, __ATOMIC_ACQUIRE);
							__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].tx, 1, __ATOMIC_RELAXED);
							if (ep == 1 && tlen > 0u && (uint32_t) (tsend - tstart) < tlen)
								__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].tx_m, 1, __ATOMIC_RELAXED);
						} else if (g_peer_legs[gi].fd >= 0) {
							int e = errno;
							__atomic_fetch_add(&g_shared->wstats[g_worker_idx & 31].tx_errors, 1, __ATOMIC_RELAXED);
							fprintf(stderr, "fs_stage0: peer send error gi=%d errno=%d\n", gi, e);
						}
						seq[i]++;
						next_send[i] += period;
						if (next_send[i] < now) {
							next_send[i] = now + period;
						}
					}
				}
			}
		}
	}
	return 0;
}

/* ------------------------- measurement helpers ------------------------- */

static double proc_cpu_sec(struct rusage *ru)
{
	return (double) ru->ru_utime.tv_sec + (double) ru->ru_utime.tv_usec / 1e6 +
		(double) ru->ru_stime.tv_sec + (double) ru->ru_stime.tv_usec / 1e6;
}

static int count_bridged(int n, int *active)
{
	int i, up = 0;

	for (i = 0; i < n; i++) {
		if (g_calls[i].cha && switch_channel_test_flag(g_calls[i].cha, CF_BRIDGED) &&
			g_calls[i].chb && switch_channel_test_flag(g_calls[i].chb, CF_BRIDGED)) {
			up++;
		}
	}
	*active = up;
	return up;
}

static void usage(void)
{
	fprintf(stderr,
			"Usage: fs_stage0 [--cthis] --calls N --mode proxy|normal --timer ticking|notick "
			"--seconds S --warmup S --idle S --pps P --json FILE --conf DIR [--peer-workers N] [--rtcp off|on] [--verify-control]\n");
}

static unsigned long long peer_stat_sum(int which, int n)
{
	unsigned long long v = 0;
	int i;
	for (i = 0; i < n && i < 32; i++) {
		worker_stats_t *ws = &g_shared->wstats[i];
		switch (which) {
		case 0: v += __atomic_load_n(&ws->tx, __ATOMIC_RELAXED); break;
		case 1: v += __atomic_load_n(&ws->tx_errors, __ATOMIC_RELAXED); break;
		case 2: v += __atomic_load_n(&ws->rx, __ATOMIC_RELAXED); break;
		case 3: v += __atomic_load_n(&ws->rx_bad, __ATOMIC_RELAXED); break;
		case 4: v += __atomic_load_n(&ws->lat_samples, __ATOMIC_RELAXED); break;
		case 5: v += __atomic_load_n(&ws->lat_clipped, __ATOMIC_RELAXED); break;
		}
	}
	return v;
}

static void peer_lat_snapshot(unsigned long long out[64], int n)
{
	int b, w;
	for (b = 0; b < 64; b++) {
		unsigned long long v = 0;
		for (w = 0; w < n && w < 32; w++) v += __atomic_load_n(&g_shared->wstats[w].lat_buckets[b], __ATOMIC_RELAXED);
		out[b] = v;
	}
}

static unsigned long long peer_lat_samples(int n) { return peer_stat_sum(4, n); }
static unsigned long long peer_lat_clipped(int n) { return peer_stat_sum(5, n); }
static void sum_fs_rtp_stats(unsigned long long *in, unsigned long long *out)
{
	int i;
	unsigned long long si = 0, so = 0;
	for (i = 0; i < g_cfg.calls; i++) {
		switch_core_session_t *ss[2] = { g_calls[i].sa, g_calls[i].sb };
		int j;
		for (j = 0; j < 2; j++) {
			switch_rtp_stats_t *st = switch_core_media_get_stats(ss[j], SWITCH_MEDIA_TYPE_AUDIO, NULL);
			if (st) {
				si += st->inbound.packet_count;
				so += st->outbound.packet_count;
			}
		}
	}
	*in = si;
	*out = so;
}

static int conf_is_io_uring(void)
{
	char path[1024];
	char buf[65536];
	int fd;
	ssize_t n;
	if (!g_cfg.conf_dir) return 0;
	snprintf(path, sizeof(path), "%s/freeswitch.xml", g_cfg.conf_dir);
	fd = open(path, O_RDONLY);
	if (fd < 0) return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return 0;
	buf[n] = '\0';
	return strstr(buf, "rtp-dataplane-backend") != NULL && strstr(buf, "io_uring") != NULL;
}

static int conf_coordinator_tick_ms(void)
{
	char path[1024];
	char buf[65536];
	char *p;
	int fd;
	ssize_t n;
	int ms = 50;
	if (!g_cfg.conf_dir) return ms;
	snprintf(path, sizeof(path), "%s/freeswitch.xml", g_cfg.conf_dir);
	fd = open(path, O_RDONLY);
	if (fd < 0) return ms;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) return ms;
	buf[n] = '\0';
	p = strstr(buf, "rtp-dataplane-coordinator-tick-ms");
	if (p) {
		char *v = strstr(p, "value=");
		if (v) {
			v = strchr(v, '"');
			if (v) ms = atoi(v + 1);
		}
	}
	return ms;
}

static int g_setup_signal_token;
static volatile int g_rtcp_event_count;
static uint64_t g_direct_t0_ns;
#define DIRECT_WINDOW_MS 400

static void test_rtcp_event_cb(switch_event_t *event)
{
	(void) event;
	__atomic_fetch_add(&g_rtcp_event_count, 1, __ATOMIC_RELAXED);
}

static int wait_active_drop(uint32_t before, int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	uint32_t pairs;
	for (;;) {
		pairs = switch_media_plane_active_pairs();
		if (pairs < before) break;
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL control wake %s waited %.1fms (pairs=%u before=%u)\n",
					name, (double) (mono_ns() - t0) / 1e6,
					(unsigned int) pairs, (unsigned int) before);
			return 0;
		}
		usleep(200);
	}
	if (pairs != before - 1) {
		fprintf(stderr, "FAIL control wake %s unexpected pairs=%u before=%u\n",
				name, (unsigned int) pairs, (unsigned int) before);
		return 0;
	}
	fprintf(stderr, "ok control wake %s %.1fms\n", name, (double) (mono_ns() - t0) / 1e6);
	return 1;
}

static int wait_direct_drop(uint32_t before, int max_ms, const char *name)
{
	double elapsed = (double) (mono_ns() - g_direct_t0_ns) / 1e6;
	int remaining;
	if (elapsed >= (double) DIRECT_WINDOW_MS) {
		fprintf(stderr, "FAIL direct wake %s started after coordinator window (%.1fms)\n",
				name, elapsed);
		return 0;
	}
	remaining = DIRECT_WINDOW_MS - (int) elapsed;
	if (remaining < 1) remaining = 1;
	if (max_ms > remaining) max_ms = remaining;
	return wait_active_drop(before, max_ms, name);
}

static int wait_rtp_flag(switch_rtp_t *rtp, switch_rtp_flag_t flag, int want,
						 int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	for (;;) {
		int got = switch_rtp_test_flag(rtp, flag) ? 1 : 0;
		if (got == want) {
			fprintf(stderr, "ok %s effect flag=%d\n", name, want);
			return 1;
		}
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL %s effect expected flag=%d got=%d after %dms\n",
					name, want, got, max_ms);
			return 0;
		}
		usleep(100);
	}
}

static int wait_channel_down(switch_channel_t *ch, int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	for (;;) {
		if (switch_channel_down_nosig(ch)) {
			fprintf(stderr, "ok %s channel-down %.1fms\n", name,
					(double) (mono_ns() - t0) / 1e6);
			return 1;
		}
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL %s channel not down after %dms\n", name, max_ms);
			return 0;
		}
		usleep(200);
	}
}

static switch_port_t pick_free_udp_port(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in sa;
	socklen_t sl = sizeof(sa);
	switch_port_t port = 0;
	if (fd < 0) return 0;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(0x7f000001);
	if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) == 0 &&
		getsockname(fd, (struct sockaddr *) &sa, &sl) == 0) {
		port = ntohs(sa.sin_port);
	}
	close(fd);
	return port;
}

static int wait_rtp_owned_and_remote(switch_rtp_t *rtp, switch_port_t want_port, int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	for (;;) {
		int state = switch_rtp_media_plane_get_state(rtp);
		if (state == SWITCH_RTP_MEDIA_PLANE_SESSION_OWNED &&
			switch_rtp_get_remote_port(rtp) == want_port) {
			fprintf(stderr, "ok %s effect port=%u\n", name, (unsigned int) want_port);
			return 1;
		}
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL %s effect state=%d port=%u after %dms\n",
					name, state, (unsigned int) switch_rtp_get_remote_port(rtp), max_ms);
			return 0;
		}
		usleep(100);
	}
}

static int test_local_addr_effect(switch_rtp_t *rtp, switch_port_t old_port, switch_port_t new_port,
								  int rtcp_on, int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	int fd;
	struct sockaddr_in sa;
	for (;;) {
		if (switch_rtp_media_plane_get_state(rtp) == SWITCH_RTP_MEDIA_PLANE_SESSION_OWNED &&
			switch_rtp_ready(rtp)) break;
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL %s effect rtp not ready/owned\n", name);
			return 0;
		}
		usleep(100);
	}
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(0x7f000001);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return 0;
	sa.sin_port = htons(old_port);
	if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
		fprintf(stderr, "FAIL %s effect old port %u still bound errno=%d\n",
				name, (unsigned int) old_port, errno);
		close(fd);
		return 0;
	}
	close(fd);
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return 0;
	sa.sin_port = htons(new_port);
	if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) == 0) {
		fprintf(stderr, "FAIL %s effect new port %u not bound\n", name, (unsigned int) new_port);
		close(fd);
		return 0;
	}
	close(fd);
	if (rtcp_on) {
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd < 0) return 0;
		sa.sin_port = htons((switch_port_t) (old_port + 1));
		if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) != 0) {
			fprintf(stderr, "FAIL %s effect old rtcp port %u still bound errno=%d\n",
					name, (unsigned int) (old_port + 1), errno);
			close(fd);
			return 0;
		}
		close(fd);
		fd = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd < 0) return 0;
		sa.sin_port = htons((switch_port_t) (new_port + 1));
		if (bind(fd, (struct sockaddr *) &sa, sizeof(sa)) == 0) {
			fprintf(stderr, "FAIL %s effect new rtcp port %u not bound\n",
					name, (unsigned int) (new_port + 1));
			close(fd);
			return 0;
		}
		close(fd);
	}
	fprintf(stderr, "ok %s effect old port freed new port bound (%u%s)\n", name,
			(unsigned int) new_port, rtcp_on ? " + rtcp" : "");
	return 1;
}

static int wait_shared_int(volatile int *p, int want, int max_ms, const char *name)
{
	uint64_t t0 = mono_ns();
	for (;;) {
		if (__atomic_load_n(p, __ATOMIC_ACQUIRE) == want) return 1;
		if ((double) (mono_ns() - t0) / 1e6 > (double) max_ms) {
			fprintf(stderr, "FAIL %s waited for %d got %d after %dms\n",
					name, want, __atomic_load_n(p, __ATOMIC_ACQUIRE), max_ms);
			return 0;
		}
		usleep(100);
	}
}

static int test_stale_stats_snapshot(switch_rtp_t *rtp)
{
	switch_rtp_media_plane_snapshot_t snap;
	switch_rtp_stats_t *st;
	uint64_t p1, p2;
	memset(&snap, 0, sizeof(snap));
	snap.valid = 1;
	snap.publish_seq = 1000000;
	snap.inbound_packets = 1000000;
	snap.inbound_bytes = 100000000;
	snap.outbound_packets = 1000000;
	snap.outbound_bytes = 100000000;
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	st = switch_rtp_get_stats(rtp, NULL);
	if (!st) return 0;
	p1 = st->inbound.packet_count;
	/* Older published snapshot must be ignored, not regress the baseline. */
	memset(&snap, 0, sizeof(snap));
	snap.valid = 1;
	snap.publish_seq = 999999;
	snap.inbound_packets = 500000;
	snap.inbound_bytes = 50000000;
	snap.outbound_packets = 500000;
	snap.outbound_bytes = 50000000;
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	/* Next new publication must add only its 1-packet delta. */
	memset(&snap, 0, sizeof(snap));
	snap.valid = 1;
	snap.publish_seq = 1000001;
	snap.inbound_packets = 1000001;
	snap.inbound_bytes = 100000100;
	snap.outbound_packets = 1000001;
	snap.outbound_bytes = 100000100;
	switch_rtp_media_plane_sync_stats(rtp, &snap);
	st = switch_rtp_get_stats(rtp, NULL);
	if (!st) return 0;
	p2 = st->inbound.packet_count;
	if (p2 - p1 != 1) {
		fprintf(stderr, "FAIL stale stats snapshot delta=%llu expected 1\n",
				(unsigned long long) (p2 - p1));
		return 0;
	}
	fprintf(stderr, "ok stale stats snapshot guarded\n");
	return 1;
}

static int queue_test_private_event(switch_core_session_t *session)
{
	switch_event_t *ev = NULL;
	if (switch_event_create(&ev, SWITCH_EVENT_PRIVATE_COMMAND) != SWITCH_STATUS_SUCCESS || !ev)
		return 0;
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "call-command", "hangup");
	return switch_core_session_queue_private_event(session, &ev, SWITCH_FALSE) == SWITCH_STATUS_SUCCESS;
}

static int queue_test_event(switch_core_session_t *session)
{
	switch_event_t *ev = NULL;
	if (switch_event_create(&ev, SWITCH_EVENT_CUSTOM) != SWITCH_STATUS_SUCCESS || !ev)
		return 0;
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "Event-Subclass", "bench::control");
	switch_event_add_header_string(ev, SWITCH_STACK_BOTTOM, "bench-control", "1");
	return switch_core_session_queue_event(session, &ev) == SWITCH_STATUS_SUCCESS;
}

static unsigned long long call_stats_sum(call_t *c)
{
	unsigned long long sum = 0;
	switch_core_session_t *ss[2] = { c->sa, c->sb };
	int j;
	for (j = 0; j < 2; j++) {
		switch_rtp_stats_t *st = switch_core_media_get_stats(ss[j], SWITCH_MEDIA_TYPE_AUDIO, NULL);
		if (st) sum += (unsigned long long) st->inbound.packet_count + st->outbound.packet_count;
	}
	return sum;
}

static int run_control_tests(void)
{
	uint32_t before;
	unsigned long long st0, st1;
	uint64_t t0;
	int ok = 1;
	int rtcp_on = g_cfg.rtcp_mode && !strcmp(g_cfg.rtcp_mode, "on");
	int event_bound = 0;
	int tick_ms = conf_coordinator_tick_ms();

	if (g_cfg.calls < 22) {
		fprintf(stderr, "FAIL verify-control needs --calls >= 22\n");
		return 0;
	}
	if (tick_ms < 400) {
		fprintf(stderr, "FAIL verify-control requires rtp-dataplane-coordinator-tick-ms >= 400 "
				"(got %d); use tools/media-plane-bench/conf-stage1-verify-*\n", tick_ms);
		return 0;
	}
	if (!g_setup_signal_token) {
		fprintf(stderr, "FAIL verify-control setup backlog token missing\n");
		return 0;
	}
	if (switch_media_plane_active_pairs() != (uint32_t) g_cfg.calls) {
		fprintf(stderr, "FAIL verify-control initial active_pairs=%u calls=%d\n",
				(unsigned int) switch_media_plane_active_pairs(), g_cfg.calls);
		return 0;
	}

	/* Live stats while LANE_OWNED: get_stats must sync from leg snapshot. */
	st0 = call_stats_sum(&g_calls[0]);
	st1 = st0;
	{
		int tries;
		for (tries = 0; tries < 50; tries++) {
			usleep(10000);
			st1 = call_stats_sum(&g_calls[0]);
			if (st1 > st0) break;
		}
	}
	if (st1 <= st0) {
		fprintf(stderr, "FAIL live stats did not advance %llu -> %llu states=%d/%d\n",
				st0, st1,
				switch_rtp_media_plane_get_state(g_calls[0].rtpa),
				switch_rtp_media_plane_get_state(g_calls[0].rtpb));
		ok = 0;
	} else {
		fprintf(stderr, "ok live stats %llu -> %llu\n", st0, st1);
	}

	/* RTCP receive event wake while LANE_OWNED: one injected RR must be
	 * processed into a RECV_RTCP_MESSAGE event without leaving the lane. */
	if (rtcp_on && ok) {
		int ev0, ev1;
		int tries;
		if (switch_event_bind("fs_stage0_verify", SWITCH_EVENT_RECV_RTCP_MESSAGE, NULL,
							  test_rtcp_event_cb, NULL) == SWITCH_STATUS_SUCCESS)
			event_bound = 1;
		if (!event_bound) {
			fprintf(stderr, "FAIL rtcp-event bind\n");
			ok = 0;
		} else {
			usleep(20000);
			ev0 = __atomic_load_n(&g_rtcp_event_count, __ATOMIC_ACQUIRE);
			__atomic_store_n(&g_shared->inject_rtcp_done, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_shared->inject_rtcp_leg, 0 * 2 + 1, __ATOMIC_RELEASE);
			ev1 = ev0;
			for (tries = 0; tries < 60; tries++) {
				usleep(5000);
				ev1 = __atomic_load_n(&g_rtcp_event_count, __ATOMIC_ACQUIRE);
				if (ev1 > ev0) break;
			}
			if (ev1 <= ev0) {
				fprintf(stderr, "FAIL rtcp-event wake no event after 300ms\n");
				ok = 0;
			} else {
				fprintf(stderr, "ok rtcp-event wake events=%u\n",
						(unsigned int) (ev1 - ev0));
				if (switch_media_plane_active_pairs() != (uint32_t) g_cfg.calls) {
					fprintf(stderr, "FAIL rtcp-event changed active pairs\n");
					ok = 0;
				}
			}
		}
	}

	/* Coordinator fallback first (no direct wake).  With the verify config
	 * (tick=500ms), the coordinator pass that drops this pair establishes a
	 * known phase: all direct-wake tests below must complete within 400ms,
	 * before the next coordinator pass, so they cannot be masked by fallback. */
	if (ok) {
		before = switch_media_plane_active_pairs();
		switch_channel_set_flag(g_calls[11].cha, CF_TRANSFER);
		if (!wait_active_drop(before, 900, "transfer-coordinator")) {
			ok = 0;
			g_direct_t0_ns = mono_ns();
		} else {
			g_direct_t0_ns = mono_ns();
		}
	}

	if (ok) {
		before = switch_media_plane_active_pairs();
		switch_channel_hangup(g_calls[1].cha, SWITCH_CAUSE_NORMAL_CLEARING);
		if (!wait_direct_drop(before, 50, "hangup-a")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		switch_channel_hangup(g_calls[2].chb, SWITCH_CAUSE_NORMAL_CLEARING);
		if (!wait_direct_drop(before, 50, "hangup-b")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		switch_channel_set_flag(g_calls[3].cha, CF_TRANSFER);
		switch_channel_set_state(g_calls[3].cha, CS_PARK);
		if (!wait_direct_drop(before, 50, "transfer-wake")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		/* Preserve the transient BREAK flag for inspection: CF_TRANSFER makes the
		 * outer bridge exit after handoff before a legacy read can consume it. */
		switch_channel_set_flag(g_calls[4].cha, CF_TRANSFER);
		switch_rtp_break(g_calls[4].rtpa);
		if (!wait_direct_drop(before, 50, "rtp-break")) ok = 0;
		else if (!wait_rtp_flag(g_calls[4].rtpa, SWITCH_RTP_FLAG_BREAK, 1, 200, "rtp-break")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		switch_rtp_kill_socket(g_calls[5].rtpa);
		if (!wait_direct_drop(before, 50, "rtp-kill")) ok = 0;
		else if (!wait_rtp_flag(g_calls[5].rtpa, SWITCH_RTP_FLAG_IO, 0, 200, "rtp-kill")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		if (switch_core_session_queue_indication(g_calls[6].sa, SWITCH_MESSAGE_INDICATE_HOLD) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL queue message\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "message-queue")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		if (!queue_test_private_event(g_calls[7].sa)) {
			fprintf(stderr, "FAIL queue private event\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "private-event")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		if (!queue_test_event(g_calls[8].sa)) {
			fprintf(stderr, "FAIL queue event\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "event-queue")) ok = 0;
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		if (switch_core_session_queue_signal_data(g_calls[16].sa, &g_setup_signal_token) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL queue signal data\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "signal-data")) ok = 0;
	}
	if (ok && !rtcp_on) {
		before = switch_media_plane_active_pairs();
		if (switch_rtp_activate_rtcp(g_calls[9].rtpa, 100, 0, SWITCH_FALSE) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL runtime activate_rtcp\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "rtcp-activate")) {
			ok = 0;
		} else if (!wait_rtp_flag(g_calls[9].rtpa, SWITCH_RTP_FLAG_ENABLE_RTCP, 1, 200, "rtcp-activate")) {
			ok = 0;
		}
	}
	if (ok) {
		const char *err = NULL;
		before = switch_media_plane_active_pairs();
		if (switch_rtp_set_remote_address(g_calls[17].rtpa, "127.0.0.1", 41001, 0, SWITCH_TRUE, &err) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL deferred remote-addr call: %s\n", err ? err : "unknown");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "remote-addr")) {
			ok = 0;
		} else if (!wait_rtp_owned_and_remote(g_calls[17].rtpa, 41001, 200, "remote-addr")) {
			ok = 0;
		}
	}
	if (ok) {
		before = switch_media_plane_active_pairs();
		if (switch_rtp_udptl_mode(g_calls[18].rtpa) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL deferred udptl-mode call\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "udptl-mode")) {
			ok = 0;
		} else if (!wait_rtp_flag(g_calls[18].rtpa, SWITCH_RTP_FLAG_UDPTL, 1, 200, "udptl-mode")) {
			ok = 0;
		}
	}
	if (ok) {
		const char *err = NULL;
		switch_port_t old_port = g_peer_legs[19 * 2].fs_port;
		switch_port_t new_port = pick_free_udp_port();
		before = switch_media_plane_active_pairs();
		if (!old_port) {
			fprintf(stderr, "FAIL deferred local-addr missing local port\n");
			ok = 0;
		} else if (!new_port || new_port == old_port) {
			fprintf(stderr, "FAIL deferred local-addr no distinct free port\n");
			ok = 0;
		} else if (switch_rtp_set_local_address(g_calls[19].rtpa, "127.0.0.1", new_port, &err) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL deferred local-addr call: %s\n", err ? err : "unknown");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "local-addr")) {
			ok = 0;
		} else if (!test_local_addr_effect(g_calls[19].rtpa, old_port, new_port, rtcp_on, 200, "local-addr")) {
			ok = 0;
		} else if (rtcp_on) {
			/* Same-endpoint refresh must rebuild (not keep) the RTCP socket that
			 * switch_rtp_kill_socket() shut down. */
			int ev0, ev1, tries;
			const char *err2 = NULL;
			__atomic_store_n(&g_shared->fs_addr[19 * 2].sin_port, htons(new_port), __ATOMIC_RELEASE);
			if (switch_rtp_set_local_address(g_calls[19].rtpa, "127.0.0.1", new_port, &err2) != SWITCH_STATUS_SUCCESS) {
				fprintf(stderr, "FAIL same-endpoint local-addr refresh: %s\n", err2 ? err2 : "unknown");
				ok = 0;
			} else {
				usleep(20000);
				ev0 = __atomic_load_n(&g_rtcp_event_count, __ATOMIC_ACQUIRE);
				__atomic_store_n(&g_shared->inject_rtcp_done, 0, __ATOMIC_RELEASE);
				__atomic_store_n(&g_shared->inject_rtcp_leg, 19 * 2 + 1, __ATOMIC_RELEASE);
				ev1 = ev0;
				for (tries = 0; tries < 60; tries++) {
					usleep(5000);
					ev1 = __atomic_load_n(&g_rtcp_event_count, __ATOMIC_ACQUIRE);
					if (ev1 > ev0) break;
				}
				if (ev1 <= ev0) {
					fprintf(stderr, "FAIL same-endpoint rtcp refresh did not deliver event\n");
					ok = 0;
				} else {
					fprintf(stderr, "ok same-endpoint rtcp refresh event\n");
				}
			}
		}
	}
	if (ok) {
		/* Side-B (responder) pending RTP bit: break on rtpb, flag preserved. */
		before = switch_media_plane_active_pairs();
		switch_channel_set_flag(g_calls[20].chb, CF_TRANSFER);
		switch_rtp_break(g_calls[20].rtpb);
		if (!wait_direct_drop(before, 50, "rtp-break-b")) ok = 0;
		else if (!wait_rtp_flag(g_calls[20].rtpb, SWITCH_RTP_FLAG_BREAK, 1, 200, "rtp-break-b")) ok = 0;
	}
	if (ok) {
		/* Side-B (responder) queued control indication. */
		before = switch_media_plane_active_pairs();
		if (switch_core_session_queue_indication(g_calls[21].sb, SWITCH_MESSAGE_INDICATE_HOLD) != SWITCH_STATUS_SUCCESS) {
			fprintf(stderr, "FAIL queue message-b\n");
			ok = 0;
		} else if (!wait_direct_drop(before, 50, "message-queue-b")) ok = 0;
	}
	if (ok) {
		/* Downgrade wake: peer sends 3 wrong-PT packets immediately. */
		before = switch_media_plane_active_pairs();
		__atomic_store_n(&g_shared->inject_bad_pt_done, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&g_shared->inject_bad_pt_leg, 12 * 2 + 1, __ATOMIC_RELEASE);
		if (!wait_direct_drop(before, 200, "downgrade-bad-pt")) ok = 0;
	}
	if (ok) {
		/* Fatal socket fault: close peer B, then inject a packet burst from
		 * peer A so 64 consecutive ECONNREFUSED sends escalate promptly. */
		if (conf_is_io_uring()) {
			before = switch_media_plane_active_pairs();
			__atomic_store_n(&g_shared->inject_close_done, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&g_shared->inject_close_leg, 13 * 2 + 2, __ATOMIC_RELEASE);
			if (!wait_shared_int(&g_shared->inject_close_done, 13 * 2 + 2, 100, "peer-close")) {
				ok = 0;
			} else {
				__atomic_store_n(&g_shared->inject_burst_done, 0, __ATOMIC_RELEASE);
				__atomic_store_n(&g_shared->inject_burst_leg, 13 * 2 + 1, __ATOMIC_RELEASE);
				if (!wait_direct_drop(before, 300, "fault-socket-fatal")) {
					ok = 0;
				} else if (!wait_channel_down(g_calls[13].cha, 200, "fault-hangup")) {
					ok = 0;
				}
			}
		} else {
			fprintf(stderr, "skip fault-socket-fatal (non-io_uring backend)\n");
		}
	}
	if (ok && rtcp_on) {
		/* RTCP overflow downgrade: ring capacity is 1 in verify configs. */
		before = switch_media_plane_active_pairs();
		__atomic_store_n(&g_shared->inject_rtcp_burst_done, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&g_shared->inject_rtcp_burst_leg, 14 * 2 + 1, __ATOMIC_RELEASE);
		if (!wait_direct_drop(before, 300, "rtcp-overflow-downgrade")) ok = 0;
	}

	/* media_timeout wake and boundary: stop peer traffic, arm 100ms timeout. */
	if (ok) {
		uint64_t elapsed_ms;
		switch_call_cause_t cause_a, cause_b;
		switch_rtp_set_media_timeout(g_calls[10].rtpa, 100);
		switch_rtp_set_media_timeout(g_calls[10].rtpb, 100);
		__atomic_store_n(&g_shared->stop_tx, 1, __ATOMIC_RELEASE);
		t0 = mono_ns();
		usleep(20000);
		if (ok && !test_stale_stats_snapshot(g_calls[12].rtpa)) ok = 0;
		for (;;) {
			cause_a = switch_channel_get_cause(g_calls[10].cha);
			cause_b = switch_channel_get_cause(g_calls[10].chb);
			if (cause_a == SWITCH_CAUSE_MEDIA_TIMEOUT || cause_b == SWITCH_CAUSE_MEDIA_TIMEOUT)
				break;
			elapsed_ms = (mono_ns() - t0) / 1000000ULL;
			if (elapsed_ms > 800) break;
			usleep(1000);
		}
		elapsed_ms = (mono_ns() - t0) / 1000000ULL;
		if (cause_a != SWITCH_CAUSE_MEDIA_TIMEOUT && cause_b != SWITCH_CAUSE_MEDIA_TIMEOUT) {
			fprintf(stderr, "FAIL media_timeout cause a=%d b=%d elapsed=%llums\n",
					(int) cause_a, (int) cause_b, (unsigned long long) elapsed_ms);
			ok = 0;
		} else if (elapsed_ms < 90 || elapsed_ms > 500) {
			fprintf(stderr, "FAIL media_timeout boundary elapsed=%llums\n",
					(unsigned long long) elapsed_ms);
			ok = 0;
		} else {
			fprintf(stderr, "ok media_timeout wake elapsed=%llums\n",
					(unsigned long long) elapsed_ms);
		}
	}
	if (event_bound) {
		(void) switch_event_unbind_callback(test_rtcp_event_cb);
	}
	if (ok) {
		printf("PASS stage1 control wake verification\n");
	} else {
		printf("FAIL stage1 control wake verification\n");
	}
	return ok;
}

static unsigned long long peer_m_sum(int which, int n)
{
	unsigned long long v = 0;
	int i;
	for (i = 0; i < n && i < 32; i++) {
		worker_stats_t *ws = &g_shared->wstats[i];
		if (which == 0) v += __atomic_load_n(&ws->tx_m, __ATOMIC_RELAXED);
		else v += __atomic_load_n(&ws->rx_m, __ATOMIC_RELAXED);
	}
	return v;
}

int main(int argc, char **argv)
{
	int i, nlegs;
	int active = 0;
	struct rusage r_warm0, r_meas0, r_meas1, r_idle0, r_idle1;
	unsigned long long tx_warm, rx_warm, tx_meas, rx_meas, rx_idle, tx_idle;
	unsigned long long fs_in0 = 0, fs_out0 = 0, fs_in1 = 0, fs_out1 = 0;
	unsigned long long fs_rx_win = 0, fs_tx_attempt_win = 0, fs_tx_success_win = 0, fs_tx_drop_win = 0;
	switch_media_plane_totals_t lt0, lt1;
	double cpu_meas, cpu_idle, wall_meas, wall_idle;
	int path_ok = 1;
	int oracle_ok = 0;
	int sessions_created = 0, rtp_ready = 0, pump_legs = 0, proxy_legs = 0;
	int timer_legs = 0, notimer_flag_legs = 0;
	uint64_t stats_in = 0, stats_out = 0;
	int legs_forwarded = 0;
	double min_rx = -1.0, max_rx = 0.0;
	unsigned long long tx_final, rx_final, bad_final, tx_err_final;
	unsigned long long o_bad_ver = 0, o_bad_pt = 0, o_bad_len = 0, o_seq_gaps = 0, o_ts_jumps = 0,
		o_ssrc_changes = 0, o_payload_mismatch = 0;
	unsigned long long o_bad_ccxp = 0, o_bad_frame_len = 0, o_source_drops = 0, o_marker_mismatch = 0,
		o_seq_map = 0, o_ts_map = 0, o_ssrc_map = 0, o_pt_map = 0, o_dup = 0, o_ooo = 0;
	unsigned long long lat_b0[64], lat_b1[64];
	unsigned long long lat_clipped0 = 0, lat_clipped1 = 0;
	double lat_p50 = 0.0, lat_p99 = 0.0, lat_p999 = 0.0;
	unsigned long long lat_meas_samples = 0;
	pid_t peer_pids[64];
	int peer_workers = 0;
	int peer_forked = 0;
	double la_start = 0.0, la_end = 0.0, peer_cpu = 0.0;
	long maxrss_kb = 0;

	memset(&g_cfg, 0, sizeof(g_cfg));
	g_cfg.calls = 10;
	g_cfg.measure_secs = 4;
	g_cfg.warmup_secs = 1;
	g_cfg.idle_secs = 0;
	g_cfg.pps = 50;
	g_cfg.proxy = 0;
	g_cfg.ticking = 1;
	g_cfg.rtcp_mode = "off";
	g_cfg.verify_control = 0;
	g_cfg.conf_dir = "tools/media-plane-bench/conf";
	setbuf(stdout, NULL);
	setbuf(stderr, NULL);
	{
		double la[1] = { 0.0 };
		if (getloadavg(la, 1) > 0) {
			la_start = la[0];
		}
	}

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
		if (!strcmp(a, "--calls") && v) { g_cfg.calls = atoi(v); i++; }
		else if (!strcmp(a, "--mode") && v) { g_cfg.proxy = !strcmp(v, "proxy"); i++; }
		else if (!strcmp(a, "--timer") && v) { g_cfg.ticking = !strcmp(v, "ticking"); i++; }
		else if (!strcmp(a, "--seconds") && v) { g_cfg.measure_secs = atoi(v); i++; }
		else if (!strcmp(a, "--warmup") && v) { g_cfg.warmup_secs = atoi(v); i++; }
		else if (!strcmp(a, "--idle") && v) { g_cfg.idle_secs = atoi(v); i++; }
		else if (!strcmp(a, "--pps") && v) { g_cfg.pps = atoi(v); i++; }
		else if (!strcmp(a, "--json") && v) { g_cfg.json_path = v; i++; }
		else if (!strcmp(a, "--conf") && v) { g_cfg.conf_dir = v; i++; }
		else if (!strcmp(a, "--peer-workers") && v) { peer_workers = atoi(v); i++; }
		else if (!strcmp(a, "--rtcp") && v) { g_cfg.rtcp_mode = v; i++; }
		else if (!strcmp(a, "--verify-control")) { g_cfg.verify_control = 1; }
		else if (!strcmp(a, "--help")) { usage(); return 0; }
		else { fprintf(stderr, "unknown arg: %s\n", a); usage(); return 2; }
	}
	if (g_cfg.calls < 1 || g_cfg.calls > MAX_CALLS || g_cfg.pps < 1 || g_cfg.measure_secs < 1) {
		usage();
		return 2;
	}
	nlegs = g_cfg.calls * 2;
	if (peer_workers <= 0) {
		peer_workers = (nlegs + 999) / 1000;
		if (peer_workers < 1) peer_workers = 1;
	}
	if (peer_workers > 32) peer_workers = 32;
	g_shared = mmap(NULL, sizeof(*g_shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_shared == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	memset(g_shared, 0, sizeof(*g_shared));
	g_have_shared = 1;

	/* Bind all peer sockets and fork the sender/receiver peer before the
	 * FreeSWITCH process creates thousands of session/bridge threads. */
	for (i = 0; i < MAX_LEGS; i++) {
		g_peer_legs[i].fd = -1;
		g_peer_legs[i].rtcp_fd = -1;
	}
	for (i = 0; i < g_cfg.calls; i++) {
		int ia = i * 2, ib = i * 2 + 1;
		if (bind_peer(&g_peer_legs[ia]) != 0 || bind_peer(&g_peer_legs[ib]) != 0) {
			fprintf(stderr, "fs_stage0: bind peer failed at call %d\n", i);
			path_ok = 0;
			break;
		}
		g_peer_legs[ia].call_idx = i;
		g_peer_legs[ia].side = 0;
		g_peer_legs[ib].call_idx = i;
		g_peer_legs[ib].side = 1;
	}
	if (!path_ok) {
		goto out;
	}
	for (i = 0; i < peer_workers; i++) {
		int s0 = (int) ((long) nlegs * i / peer_workers);
		int s1 = (int) ((long) nlegs * (i + 1) / peer_workers);
		pid_t pid = fork();
		if (pid == 0) {
			int rc;
			g_worker_idx = i;
			if (getenv("FS_PEER_NICE")) nice(atoi(getenv("FS_PEER_NICE")));
			rc = child_run(s0, s1 - s0);
			_exit(rc);
		}
		if (pid < 0) {
			perror("fork");
			path_ok = 0;
			break;
		}
		peer_pids[i] = pid;
		peer_forked++;
	}
	/* Peer sockets are owned exclusively by the worker children; close the
	 * parent's copies so peer-side close/SOCKET_FATAL injection is observable. */
	for (i = 0; i < nlegs; i++) {
		if (g_peer_legs[i].fd >= 0) {
			close(g_peer_legs[i].fd);
			g_peer_legs[i].fd = -1;
		}
		if (g_peer_legs[i].rtcp_fd >= 0) {
			close(g_peer_legs[i].rtcp_fd);
			g_peer_legs[i].rtcp_fd = -1;
		}
	}
	if (!path_ok || peer_forked == 0) {
		goto out;
	}
	{
		/* ensure children see peer socket array and wait for go */
		__sync_synchronize();
	}

	init_core(g_cfg.conf_dir);
	setup_endpoint();

	for (i = 0; i < g_cfg.calls; i++) {
		char aname[64], bname[64];
		switch_port_t a_port = 0, b_port = 0;
		int ia = i * 2, ib = i * 2 + 1;

		snprintf(aname, sizeof(aname), "stage0-%d-a", i);
		snprintf(bname, sizeof(bname), "stage0-%d-b", i);
		g_calls[i].sa = create_media_session(aname, ntohs(g_peer_legs[ia].addr.sin_port),
											 g_cfg.proxy, !g_cfg.ticking, &a_port, &g_calls[i].rtpa);
		g_calls[i].sb = create_media_session(bname, ntohs(g_peer_legs[ib].addr.sin_port),
											 g_cfg.proxy, !g_cfg.ticking, &b_port, &g_calls[i].rtpb);
		if (!g_calls[i].sa || !g_calls[i].sb) {
			fprintf(stderr, "fs_stage0: session setup failed at call %d\n", i);
			path_ok = 0;
			break;
		}
		g_peer_legs[ia].fs_port = a_port;
		g_peer_legs[ib].fs_port = b_port;
		memset(&g_shared->fs_addr[ia], 0, sizeof(g_shared->fs_addr[ia]));
		g_shared->fs_addr[ia].sin_family = AF_INET;
		g_shared->fs_addr[ia].sin_addr.s_addr = htonl(0x7f000001);
		g_shared->fs_addr[ia].sin_port = htons(a_port);
		memset(&g_shared->fs_addr[ib], 0, sizeof(g_shared->fs_addr[ib]));
		g_shared->fs_addr[ib].sin_family = AF_INET;
		g_shared->fs_addr[ib].sin_addr.s_addr = htonl(0x7f000001);
		g_shared->fs_addr[ib].sin_port = htons(b_port);
		g_calls[i].cha = switch_core_session_get_channel(g_calls[i].sa);
		g_calls[i].chb = switch_core_session_get_channel(g_calls[i].sb);
		sessions_created += 2;
	}
	__sync_synchronize();
	if (sessions_created != nlegs) {
		path_ok = 0;
		goto out;
	}

	/* Stage a setup-time control backlog for the pre-LANE_OWNED drain test. */
	g_setup_signal_token = 0;
	if (g_cfg.verify_control && g_cfg.calls >= 17 &&
		switch_core_session_queue_signal_data(g_calls[15].sa, &g_setup_signal_token) == SWITCH_STATUS_SUCCESS) {
		g_setup_signal_token = 0x5a17;
	}

	/* Start peer RTP pacing before bridge threads enter their media loops so
	 * no bridge thread can hit a zero-traffic read timeout during setup. */
	__atomic_store_n(&g_shared->go, 1, __ATOMIC_RELEASE);
	for (i = 0; i < g_cfg.calls; i++) {
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 256 * 1024);
		if (switch_core_session_thread_launch(g_calls[i].sb) != SWITCH_STATUS_SUCCESS) {
			path_ok = 0;
		}
		if (pthread_create(&g_calls[i].bridge_thread, &attr, bridge_main, &g_calls[i]) != 0) {
			path_ok = 0;
		} else {
			g_calls[i].bridge_started = 1;
		}
		pthread_attr_destroy(&attr);
	}
	if (!path_ok) {
		goto out;
	}

	/* Wait for every bridge to be established */
	{
		double deadline = mono_sec() + 10.0;
		while (mono_sec() < deadline) {
			count_bridged(g_cfg.calls, &active);
			if (active == g_cfg.calls) {
				break;
			}
			usleep(1000);
		}
		if (active != g_cfg.calls) {
			fprintf(stderr, "fs_stage0: only %d/%d bridges active\n", active, g_cfg.calls);
			path_ok = 0;
			goto out;
		}
	}

	/* Path proof: inspect flags/stats before traffic (RTP created and distinct paths) */
	for (i = 0; i < g_cfg.calls; i++) {
		switch_rtp_t *rtps[2] = { g_calls[i].rtpa, g_calls[i].rtpb };
		switch_channel_t *chs[2] = { g_calls[i].cha, g_calls[i].chb };
		int j;
		for (j = 0; j < 2; j++) {
			if (rtps[j] && switch_rtp_ready(rtps[j])) {
				rtp_ready++;
			}
			if (!rtps[j] || switch_rtp_test_flag(rtps[j], SWITCH_RTP_FLAG_PUMP)) {
				pump_legs++;
			}
			if (chs[j] && switch_channel_test_flag(chs[j], CF_PROXY_MEDIA)) {
				proxy_legs++;
			}
			if (rtps[j] && switch_rtp_test_flag(rtps[j], SWITCH_RTP_FLAG_USE_TIMER)) {
				timer_legs++;
			}
			if (chs[j] && switch_channel_test_flag(chs[j], CF_NOTIMER_DURING_BRIDGE)) {
				notimer_flag_legs++;
			}
		}
	}
	if (rtp_ready != nlegs || pump_legs != 0) {
		path_ok = 0;
	}
	if (g_cfg.proxy) {
		if (proxy_legs != nlegs) {
			path_ok = 0;
		}
	} else if (proxy_legs != 0) {
		path_ok = 0;
	}

	__atomic_store_n(&g_shared->go, 1, __ATOMIC_RELEASE);
	/* wait for traffic to start */
	{
		double deadline = mono_sec() + 5.0;
		while (mono_sec() < deadline && peer_stat_sum(0, peer_forked) == 0) {
			usleep(1000);
		}
	}
	if (g_cfg.warmup_secs > 0) {
		usleep((useconds_t) g_cfg.warmup_secs * 1000000);
	}
	if (g_cfg.verify_control) {
		path_ok = run_control_tests();
		goto out;
	}

	memset(&lt0, 0, sizeof(lt0));
	memset(&lt1, 0, sizeof(lt1));
	(void) r_meas0;
	/* Measurement window with 10ms trim at both ends: trim_start_us marks the
	 * first packet send time included in tx/rx/latency counters, epoch 1
	 * separates the window from warmup/idle, and stop_tx + drain makes the loss
	 * denominator exact even when queue depth is changing. */
	{
		uint64_t t0_ns = mono_ns();
		uint32_t tlen = (uint32_t) ((uint64_t) g_cfg.measure_secs * 1000000ULL > 20000ULL ?
									(uint64_t) g_cfg.measure_secs * 1000000ULL - 20000ULL : 0ULL);
		__atomic_store_n(&g_shared->trim_len_us, tlen, __ATOMIC_RELEASE);
		__atomic_store_n(&g_shared->trim_start_us, (uint32_t) (t0_ns / 1000ULL + 10000ULL), __ATOMIC_RELEASE);
		__atomic_store_n(&g_shared->measure_epoch, 1, __ATOMIC_RELEASE);
		usleep(10000);
	}
	if (g_cfg.proxy) {
		switch_media_plane_get_totals(&lt0);
	}
	sum_fs_rtp_stats(&fs_in0, &fs_out0);
	getrusage(RUSAGE_SELF, &r_warm0);
	{
		int li;
		peer_lat_snapshot(lat_b0, peer_forked);
		lat_clipped0 = peer_lat_clipped(peer_forked);
	}
	{
		double w0 = mono_sec();
		useconds_t body_us = (useconds_t) ((uint64_t) g_cfg.measure_secs * 1000000ULL > 20000ULL ?
										  (uint64_t) g_cfg.measure_secs * 1000000ULL - 20000ULL : 0ULL);
		usleep(body_us);
		wall_meas = mono_sec() - w0;
	}
	getrusage(RUSAGE_SELF, &r_meas1);
	__atomic_store_n(&g_shared->measure_epoch, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_shared->stop_tx, 1, __ATOMIC_RELEASE);
	cpu_meas = proc_cpu_sec(&r_meas1) - proc_cpu_sec(&r_warm0);
	maxrss_kb = r_meas1.ru_maxrss;
#ifdef __APPLE__
	maxrss_kb /= 1024;
#endif
	{
		unsigned long long last = peer_m_sum(1, peer_forked);
		double d0 = mono_sec();
		int stable = 0;
		while (mono_sec() - d0 < 2.0) {
			unsigned long long cur;
			usleep(10000);
			cur = peer_m_sum(1, peer_forked);
			if (cur == last) {
				if (++stable >= 5) break;
			} else {
				stable = 0;
				last = cur;
			}
		}
	}
	tx_warm = 0;
	rx_warm = 0;
	tx_meas = peer_m_sum(0, peer_forked);
	rx_meas = peer_m_sum(1, peer_forked);
	if (g_cfg.proxy) {
		switch_media_plane_get_totals(&lt1);
	}
	sum_fs_rtp_stats(&fs_in1, &fs_out1);
	{
		unsigned long long lrx = lt1.rx_rtp_valid >= lt0.rx_rtp_valid ? lt1.rx_rtp_valid - lt0.rx_rtp_valid : 0;
		unsigned long long lta = lt1.tx_rtp_attempt >= lt0.tx_rtp_attempt ? lt1.tx_rtp_attempt - lt0.tx_rtp_attempt : 0;
		unsigned long long lts = lt1.tx_rtp_success >= lt0.tx_rtp_success ? lt1.tx_rtp_success - lt0.tx_rtp_success : 0;
		unsigned long long ltd = lt1.tx_rtp_drop >= lt0.tx_rtp_drop ? lt1.tx_rtp_drop - lt0.tx_rtp_drop : 0;
		if (g_cfg.proxy && switch_media_plane_enabled() && (lta || lts || lrx)) {
			fs_rx_win = lrx;
			fs_tx_attempt_win = lta;
			fs_tx_success_win = lts;
			fs_tx_drop_win = ltd;
		} else {
			fs_rx_win = fs_in1 >= fs_in0 ? fs_in1 - fs_in0 : 0;
			fs_tx_attempt_win = fs_out1 >= fs_out0 ? fs_out1 - fs_out0 : 0;
			fs_tx_success_win = fs_tx_attempt_win;
			fs_tx_drop_win = 0;
		}
	}
	{
		int li;
		unsigned long long ltot = 0, cum = 0;
		{
			unsigned long long lat_now[64];
			peer_lat_snapshot(lat_now, peer_forked);
			for (li = 0; li < 64; li++) {
				lat_b1[li] = lat_now[li] - lat_b0[li];
				ltot += lat_b1[li];
			}
		}
		lat_meas_samples = ltot;
		lat_clipped1 = peer_lat_clipped(peer_forked) - lat_clipped0;
		if (ltot > 0) {
			int g50 = 0, g99 = 0, g999 = 0;
			for (li = 0; li < 64; li++) {
				cum += lat_b1[li];
				if (!g50 && cum * 100 >= ltot * 50) { lat_p50 = (double) (1ULL << li); g50 = 1; }
				if (!g99 && cum * 100 >= ltot * 99) { lat_p99 = (double) (1ULL << li); g99 = 1; }
				if (!g999 && cum * 1000 >= ltot * 999) { lat_p999 = (double) (1ULL << li); g999 = 1; }
			}
		}
	}
	usleep(100000);
	getrusage(RUSAGE_SELF, &r_idle0);
	{
		double w0 = mono_sec();
		usleep((useconds_t) (g_cfg.idle_secs > 0 ? g_cfg.idle_secs : 0) * 1000000);
		wall_idle = mono_sec() - w0;
	}
	getrusage(RUSAGE_SELF, &r_idle1);
	cpu_idle = proc_cpu_sec(&r_idle1) - proc_cpu_sec(&r_idle0);
	tx_idle = peer_stat_sum(0, 32);
	rx_idle = peer_stat_sum(2, 32);
	__atomic_store_n(&g_shared->quit, 1, __ATOMIC_RELEASE);
	for (i = 0; i < peer_forked; i++) {
		struct rusage r_child;
		memset(&r_child, 0, sizeof(r_child));
		if (wait4(peer_pids[i], NULL, 0, &r_child) > 0) {
			peer_cpu += proc_cpu_sec(&r_child);
		}
	}
	{
		double la[1] = { 0.0 };
		if (getloadavg(la, 1) > 0) {
			la_end = la[0];
		}
	}

	tx_final = peer_stat_sum(0, 32);
	rx_final = peer_stat_sum(2, 32);
	bad_final = peer_stat_sum(3, peer_forked);
	tx_err_final = peer_stat_sum(1, peer_forked);

	for (i = 0; i < nlegs; i++) {
		double r = (double) g_shared->rx_per_leg[i];
		if (r > 0.0) {
			legs_forwarded++;
		}
		if (min_rx < 0.0 || r < min_rx) min_rx = r;
		if (r > max_rx) max_rx = r;
	}
	for (i = 0; i < g_cfg.calls; i++) {
		switch_core_session_t *ss[2] = { g_calls[i].sa, g_calls[i].sb };
		int j;
		for (j = 0; j < 2; j++) {
			switch_rtp_stats_t *st = switch_core_media_get_stats(ss[j], SWITCH_MEDIA_TYPE_AUDIO, NULL);
			if (st) {
				stats_in += st->inbound.packet_count;
				stats_out += st->outbound.packet_count;
			}
		}
	}
	for (i = 0; i < nlegs; i++) {
		leg_rx_stats_t *ls = &g_shared->leg_stats[i];
		o_bad_ver += ls->bad_ver;
		o_bad_pt += ls->bad_pt;
		o_bad_len += ls->bad_len;
		o_seq_gaps += ls->seq_gaps;
		o_ts_jumps += ls->ts_jumps;
		o_ssrc_changes += ls->ssrc_changes;
		o_payload_mismatch += ls->payload_mismatch;
		o_bad_ccxp += ls->bad_ccxp;
		o_bad_frame_len += ls->bad_frame_len;
		o_source_drops += ls->source_drops;
		o_marker_mismatch += ls->marker_mismatch;
		o_seq_map += ls->seq_map_mismatch;
		o_ts_map += ls->ts_map_mismatch;
		o_ssrc_map += ls->ssrc_map_mismatch;
		o_pt_map += ls->pt_map_mismatch;
		o_dup += ls->duplicate_packets;
		o_ooo += ls->out_of_order;
	}
	oracle_ok = (o_bad_ver == 0 && o_bad_pt == 0 && o_bad_len == 0 && o_bad_ccxp == 0 &&
		o_bad_frame_len == 0 && o_source_drops == 0 && o_marker_mismatch == 0 &&
		o_seq_gaps == 0 && o_ts_jumps == 0 && o_ssrc_changes == 0 && o_payload_mismatch == 0 &&
		o_seq_map == 0 && o_ts_map == 0 && o_ssrc_map == 0 && o_pt_map == 0 &&
		o_dup == 0 && o_ooo == 0 &&
		(g_cfg.proxy || !g_cfg.ticking ? (o_ts_jumps == 0) : 1));
	if (!stats_in || !stats_out || legs_forwarded != nlegs || rx_meas <= rx_warm || tx_meas <= tx_warm ||
		!oracle_ok || tx_err_final != 0) {
		path_ok = 0;
	}
	if (switch_media_plane_enabled() && g_cfg.proxy &&
		switch_media_plane_active_pairs() != (uint32_t) g_cfg.calls) {
		path_ok = 0;
	}
	if (g_cfg.proxy == 0) {
		if (g_cfg.ticking && (timer_legs != nlegs)) {
			path_ok = 0;
		}
		if (!g_cfg.ticking && (timer_legs != 0 || notimer_flag_legs != nlegs)) {
			path_ok = 0;
		}
	}

	{
		unsigned long long dtx = tx_meas - tx_warm;
		unsigned long long drx = rx_meas - rx_warm;
		double cpu_us = cpu_meas * 1e6;
		double us_per_rx = drx ? cpu_us / (double) drx : 0.0;
		double us_per_proc = (dtx + drx) ? cpu_us / (double) (dtx + drx) : 0.0;
		double cores = wall_meas > 0.0 ? cpu_meas / wall_meas : 0.0;
		double pct_per_leg = nlegs ? cores * 100.0 / (double) nlegs : 0.0;
		double idle_cores = wall_idle > 1e-9 ? cpu_idle / wall_idle : 0.0;
		double idle_pct_per_leg = nlegs ? idle_cores * 100.0 / (double) nlegs : 0.0;
		FILE *out = stdout;

		if (g_cfg.json_path) {
			out = fopen(g_cfg.json_path, "w");
			if (!out) {
				perror("fopen json");
				out = stdout;
			}
		}
		fprintf(out,
				"{\n"
				"  \"schema_version\": 1,\n"
				"  \"mode\": \"%s\",\n"
				"  \"timer\": \"%s\",\n"
				"  \"rtcp_mode\": \"%s\",\n"
				"  \"rtcp_packets_tx\": %llu,\n"
				"  \"rtcp_packets_rx\": %llu,\n"
				"  \"calls\": %d,\n"
				"  \"legs\": %d,\n"
				"  \"pps_per_leg\": %d,\n"
				"  \"peer_workers\": %d,\n"
				"  \"seconds\": %d,\n"
				"  \"warmup_seconds\": %d,\n"
				"  \"idle_seconds\": %d,\n"
				"  \"offered_pps\": %d,\n"
				"  \"wall_measure_s\": %.6f,\n"
				"  \"wall_idle_s\": %.6f,\n"
				"  \"cpu_measure_s\": %.6f,\n"
				"  \"cpu_idle_s\": %.6f,\n"
				"  \"tx_packets\": %llu,\n"
				"  \"rx_packets\": %llu,\n"
				"  \"fs_rx_rtp_valid\": %llu,\n"
				"  \"fs_tx_rtp_attempt\": %llu,\n"
				"  \"fs_tx_rtp_success\": %llu,\n"
				"  \"fs_tx_rtp_drop\": %llu,\n"
				"  \"lane_rx_rtp_valid_total\": %llu,\n"
				"  \"lane_tx_rtp_attempt_total\": %llu,\n"
				"  \"lane_tx_rtp_success_total\": %llu,\n"
				"  \"lane_tx_rtp_drop_total\": %llu,\n"
				"  \"peer_tx_rtp\": %llu,\n"
				"  \"peer_rx_forwarded_valid\": %llu,\n"
				"  \"tx_pps_actual\": %.3f,\n"
				"  \"rx_pps_actual\": %.3f,\n"
				"  \"cpu_us_per_rx_pkt\": %.4f,\n"
				"  \"cpu_us_per_peer_forwarded_pkt\": %.4f,\n"
				"  \"cpu_us_per_fs_rx_valid_pkt\": %.4f,\n"
				"  \"cpu_us_per_processed_pkt\": %.4f,\n"
				"  \"cores_used\": %.6f,\n"
				"  \"core_percent_per_leg\": %.6f,\n"
				"  \"idle_cores\": %.6f,\n"
				"  \"idle_core_percent_per_leg\": %.6f,\n"
				"  \"loadavg1_start\": %.2f,\n"
				"  \"loadavg1_end\": %.2f,\n"
				"  \"fs_maxrss_kb\": %ld,\n"
				"  \"rss_peak_kb\": %ld,\n"
				"  \"rss_per_leg_kb\": %.3f,\n"
				"  \"peer_cpu_s\": %.4f,\n"
				"  \"ctx_vol\": %ld,\n"
				"  \"ctx_invol\": %ld,\n"
				"  \"ctx_per_rx_pkt\": %.4f,\n"
				"  \"latency_us\": {\"p50\": %.1f, \"p99\": %.1f, \"p999\": %.1f},\n"
				"  \"lat_samples\": %llu,\n"
				"  \"lat_clipped_over_1s\": %llu,\n"
				"  \"syscalls\": {\"note\": \"not exposed by stage0 harness\"},\n"
				"  \"drops\": {\"tx_packets\": %llu, \"rx_packets\": %llu, \"delta\": %lld},\n"
				"  \"path_proof\": {\n"
				"    \"ok\": %s,\n"
				"    \"sessions\": %d,\n"
				"    \"rtp_ready_legs\": %d,\n"
				"    \"pump_legs\": %d,\n"
				"    \"proxy_flag_legs\": %d,\n"
				"    \"timer_legs\": %d,\n"
				"    \"notimer_flag_legs\": %d,\n"
				"    \"bridges_active\": %d,\n"
				"    \"legs_forwarded\": %d,\n"
				"    \"peer_rx_min\": %.0f,\n"
				"    \"peer_rx_max\": %.0f,\n"
				"    \"peer_rx_bad\": %llu,\n"
				"    \"peer_tx_errors\": %llu,\n"
				"    \"rtp_stats_in_packets\": %llu,\n"
				"    \"rtp_stats_out_packets\": %llu,\n"
				"    \"lane_pairs\": %u,\n"
				"    \"dataplane_enabled\": %d\n"
				"  },\n"
				"  \"oracle\": {\n"
				"    \"ok\": %s,\n"
				"    \"rx_packets\": %llu,\n"
				"    \"bad_version\": %llu,\n"
				"    \"bad_pt\": %llu,\n"
				"    \"bad_len\": %llu,\n"
				"    \"bad_frame_len\": %llu,\n"
				"    \"bad_ccxp\": %llu,\n"
				"    \"source_drops\": %llu,\n"
				"    \"seq_gaps\": %llu,\n"
				"    \"ts_jumps\": %llu,\n"
				"    \"ssrc_changes\": %llu,\n"
				"    \"payload_mismatch\": %llu,\n"
				"    \"marker_mismatch\": %llu,\n"
				"    \"seq_map_mismatch\": %llu,\n"
				"    \"ts_map_mismatch\": %llu,\n"
				"    \"ssrc_map_mismatch\": %llu,\n"
				"    \"pt_map_mismatch\": %llu,\n"
				"    \"duplicate_packets\": %llu,\n"
				"    \"out_of_order\": %llu\n"
				"  }\n"
				"}\n",
				g_cfg.proxy ? "proxy" : "normal",
				g_cfg.ticking ? "ticking" : "notick",
				g_cfg.rtcp_mode ? g_cfg.rtcp_mode : "off",
				(unsigned long long) __atomic_load_n(&g_shared->rtcp_tx_total, __ATOMIC_RELAXED),
				(unsigned long long) __atomic_load_n(&g_shared->rtcp_rx_total, __ATOMIC_RELAXED),
				g_cfg.calls, nlegs, g_cfg.pps, peer_workers, g_cfg.measure_secs, g_cfg.warmup_secs, g_cfg.idle_secs,
				nlegs * g_cfg.pps,
				wall_meas, wall_idle, cpu_meas, cpu_idle,
				dtx, drx, fs_rx_win, fs_tx_attempt_win, fs_tx_success_win, fs_tx_drop_win,
				(unsigned long long) lt1.rx_rtp_valid, (unsigned long long) lt1.tx_rtp_attempt,
				(unsigned long long) lt1.tx_rtp_success, (unsigned long long) lt1.tx_rtp_drop,
				dtx, drx,
				wall_meas > 0.0 ? (double) dtx / wall_meas : 0.0,
				wall_meas > 0.0 ? (double) drx / wall_meas : 0.0,
				us_per_rx, us_per_rx, (dtx && cpu_meas > 0.0) ? cpu_meas * 1e6 / (double) dtx : 0.0,
				us_per_proc, cores, pct_per_leg,
				idle_cores, idle_pct_per_leg,
				la_start, la_end, maxrss_kb, maxrss_kb, nlegs ? (double) maxrss_kb / (double) nlegs : 0.0,
				peer_cpu,
				r_meas1.ru_nvcsw - r_warm0.ru_nvcsw,
				r_meas1.ru_nivcsw - r_warm0.ru_nivcsw,
				drx ? (double) (r_meas1.ru_nvcsw - r_warm0.ru_nvcsw + r_meas1.ru_nivcsw - r_warm0.ru_nivcsw) / (double) drx : 0.0,
				lat_p50, lat_p99, lat_p999,
				lat_meas_samples,
				lat_clipped1,
				dtx, drx, (long long) ((long long) dtx - (long long) drx),
				path_ok ? "true" : "false", sessions_created, rtp_ready, pump_legs, proxy_legs,
				timer_legs, notimer_flag_legs, active, legs_forwarded,
				min_rx < 0 ? 0.0 : min_rx, max_rx, bad_final, tx_err_final,
				(unsigned long long) stats_in, (unsigned long long) stats_out,
				(unsigned int) switch_media_plane_active_pairs(),
				(int) switch_media_plane_enabled(),
				oracle_ok ? "true" : "false",
				rx_final, o_bad_ver, o_bad_pt, o_bad_len, o_bad_frame_len, o_bad_ccxp, o_source_drops,
				o_seq_gaps, o_ts_jumps, o_ssrc_changes, o_payload_mismatch,
				o_marker_mismatch, o_seq_map, o_ts_map, o_ssrc_map, o_pt_map, o_dup, o_ooo);
		if (out != stdout) {
			fclose(out);
		}
	}

out:
	if (!path_ok && sessions_created == nlegs && active == 0) {
		fprintf(stderr, "fs_stage0: setup/path proof failed\n");
	}
	if (peer_forked > 0 && !__atomic_load_n(&g_shared->quit, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&g_shared->quit, 1, __ATOMIC_RELEASE);
		for (i = 0; i < peer_forked; i++) {
			kill(peer_pids[i], SIGTERM);
			waitpid(peer_pids[i], NULL, 0);
		}
	}
	/* Teardown is outside the measured window; avoid blocking on bridge threads
	 * that may still be parked in a legacy proxy/no-timer read loop. */
	fflush(stdout);
	fflush(stderr);
	_exit(path_ok ? 0 : 1);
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
