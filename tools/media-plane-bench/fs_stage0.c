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
	unsigned short last_seq;
	uint32_t last_ts;
	uint32_t last_ssrc;
	int has_seq;
} leg_rx_stats_t;

typedef struct {
	volatile int go;
	volatile int stop_tx;
	volatile int quit;
	unsigned long long tx_total;
	unsigned long long tx_errors;
	unsigned long long rx_total;
	unsigned long long rx_bad;
	unsigned long long rx_per_leg[MAX_LEGS];
	leg_rx_stats_t leg_stats[MAX_LEGS];
	struct sockaddr_in fs_addr[MAX_LEGS];
} shared_stats_t;

typedef struct {
	int fd;
	struct sockaddr_in addr;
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
	const char *json_path;
	const char *conf_dir;
} cfg_t;

static cfg_t g_cfg;
static call_t g_calls[MAX_CALLS];
static peer_leg_t g_peer_legs[MAX_LEGS];
static shared_stats_t *g_shared;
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
	socklen_t alen;
	int bufsz = 1 << 20;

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
	leg->fd = fd;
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
	snprintf(sdp, sizeof(sdp),
			 "v=0\n"
			 "o=bench 1 1 IN IP4 127.0.0.1\n"
			 "s=-\n"
			 "c=IN IP4 127.0.0.1\n"
			 "t=0 0\n"
			 "m=audio %u RTP/AVP 0\n"
			 "a=rtpmap:0 PCMU/8000\n", peer_port);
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

static struct pollfd g_child_pfds[MAX_LEGS];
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

	if (payload_len < 12) {
		payload_len = 12;
	}
	pkt_len = 12 + (int) payload_len;
	if (pkt_len > 2048 || start_idx < 0 || count < 0 || start_idx + count > MAX_LEGS) {
		return 1;
	}
	memset(pfds, 0, sizeof(*pfds) * (size_t) count);
	for (i = 0; i < count; i++) {
		int gi = start_idx + i;
		peer_leg_t *leg = &g_peer_legs[gi];
		int fl = fcntl(leg->fd, F_GETFL, 0);
		if (fl >= 0) {
			fcntl(leg->fd, F_SETFL, fl | O_NONBLOCK);
		}
		pfds[i].fd = leg->fd;
		pfds[i].events = POLLIN;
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

	while (!__atomic_load_n(&g_shared->quit, __ATOMIC_ACQUIRE)) {
		double now = mono_sec();
		int timeout_ms = 1;
		int r;

		if (next_tick > now) {
			double d = (next_tick - now) * 1000.0;
			timeout_ms = d < 1.0 ? 1 : (d > 5.0 ? 5 : (int) d);
		}
		r = poll(pfds, (nfds_t) count, timeout_ms);
		if (r > 0) {
			for (i = 0; i < count; i++) {
				int gi = start_idx + i;
				if (!(pfds[i].revents & (POLLIN | POLLERR))) {
					continue;
				}
				for (;;) {
					ssize_t n = recv(pfds[i].fd, rbuf, sizeof(rbuf), 0);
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
						__atomic_fetch_add(&g_shared->rx_total, 1, __ATOMIC_RELAXED);
						g_shared->rx_per_leg[gi]++;
						ls->rx_count++;
						seq_n = (uint16_t) ((rbuf[2] << 8) | rbuf[3]);
						ts = ((uint32_t) rbuf[4] << 24) | ((uint32_t) rbuf[5] << 16) |
							((uint32_t) rbuf[6] << 8) | (uint32_t) rbuf[7];
						ssrc = ((uint32_t) rbuf[8] << 24) | ((uint32_t) rbuf[9] << 16) |
							((uint32_t) rbuf[10] << 8) | (uint32_t) rbuf[11];
						if ((rbuf[1] & 0x7f) != 0) {
							ls->bad_pt++;
						}
						if ((int) n != pkt_len) {
							ls->bad_len++;
						}
						if (ls->has_seq) {
							if ((uint16_t) (seq_n != (uint16_t) (ls->last_seq + 1))) {
								ls->seq_gaps++;
							}
							if (ts != ls->last_ts + (uint32_t) (uint32_t) samples) {
								ls->ts_jumps++;
							}
							if (ssrc != ls->last_ssrc) {
								ls->ssrc_changes++;
							}
						}
						ls->last_seq = seq_n;
						ls->last_ts = ts;
						ls->last_ssrc = ssrc;
						ls->has_seq = 1;
						if ((int) n == pkt_len) {
							for (j = 12; j < pkt_len; j++) {
								if (rbuf[j] != expected) {
									mismatch = 1;
									break;
								}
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
							__atomic_fetch_add(&g_shared->rx_bad, 1, __ATOMIC_RELAXED);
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
			if (!__atomic_load_n(&g_shared->stop_tx, __ATOMIC_ACQUIRE)) {
				for (i = 0; i < count; i++) {
					int gi = start_idx + i;
					if (now >= next_send[i]) {
						unsigned char *p = pkt_buf + (size_t) i * 2048;
						uint16_t s16 = htons((uint16_t) (seq[i] & 0xffff));
						uint32_t ts32 = htonl((uint32_t) (seq[i] * (uint32_t) samples));
						uint32_t ssrc32 = htonl(0x10000000u + (uint32_t) gi);
						ssize_t n;
						memcpy(p + 2, &s16, 2);
						memcpy(p + 4, &ts32, 4);
						memcpy(p + 8, &ssrc32, 4);
						n = sendto(g_peer_legs[gi].fd, p, (size_t) pkt_len, 0,
								   (struct sockaddr *) &g_shared->fs_addr[gi], sizeof(g_shared->fs_addr[gi]));
						if (n == pkt_len) {
							__atomic_fetch_add(&g_shared->tx_total, 1, __ATOMIC_RELAXED);
						} else {
							__atomic_fetch_add(&g_shared->tx_errors, 1, __ATOMIC_RELAXED);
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
			"--seconds S --warmup S --idle S --pps P --json FILE --conf DIR [--peer-workers N]\n");
}

int main(int argc, char **argv)
{
	int i, nlegs;
	int active = 0;
	struct rusage r_warm0, r_meas0, r_meas1, r_idle0, r_idle1;
	unsigned long long tx_warm, rx_warm, tx_meas, rx_meas, rx_idle, tx_idle;
	double cpu_meas, cpu_idle, wall_meas, wall_idle;
	int path_ok = 1;
	int sessions_created = 0, rtp_ready = 0, pump_legs = 0, proxy_legs = 0;
	int timer_legs = 0, notimer_flag_legs = 0;
	uint64_t stats_in = 0, stats_out = 0;
	int legs_forwarded = 0;
	double min_rx = -1.0, max_rx = 0.0;
	unsigned long long tx_final, rx_final, bad_final, tx_err_final;
	unsigned long long o_bad_ver = 0, o_bad_pt = 0, o_bad_len = 0, o_seq_gaps = 0, o_ts_jumps = 0,
		o_ssrc_changes = 0, o_payload_mismatch = 0;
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
			int rc = child_run(s0, s1 - s0);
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
		while (mono_sec() < deadline && __atomic_load_n(&g_shared->tx_total, __ATOMIC_RELAXED) == 0) {
			usleep(1000);
		}
	}
	if (g_cfg.warmup_secs > 0) {
		usleep((useconds_t) g_cfg.warmup_secs * 1000000);
	}

	getrusage(RUSAGE_SELF, &r_warm0);
	tx_warm = __atomic_load_n(&g_shared->tx_total, __ATOMIC_RELAXED);
	rx_warm = __atomic_load_n(&g_shared->rx_total, __ATOMIC_RELAXED);
	{
		double w0 = mono_sec();
		usleep((useconds_t) g_cfg.measure_secs * 1000000);
		wall_meas = mono_sec() - w0;
	}
	getrusage(RUSAGE_SELF, &r_meas1);
	tx_meas = __atomic_load_n(&g_shared->tx_total, __ATOMIC_RELAXED);
	rx_meas = __atomic_load_n(&g_shared->rx_total, __ATOMIC_RELAXED);
	cpu_meas = proc_cpu_sec(&r_meas1) - proc_cpu_sec(&r_warm0);
	maxrss_kb = r_meas1.ru_maxrss;
#ifdef __APPLE__
	maxrss_kb /= 1024;
#endif
	/* snapshot before stop? r_meas0 needed; use r_warm0 as baseline; */
	(void) r_meas0;

	__atomic_store_n(&g_shared->stop_tx, 1, __ATOMIC_RELEASE);
	usleep(100000);
	getrusage(RUSAGE_SELF, &r_idle0);
	{
		double w0 = mono_sec();
		usleep((useconds_t) (g_cfg.idle_secs > 0 ? g_cfg.idle_secs : 0) * 1000000);
		wall_idle = mono_sec() - w0;
	}
	getrusage(RUSAGE_SELF, &r_idle1);
	cpu_idle = proc_cpu_sec(&r_idle1) - proc_cpu_sec(&r_idle0);
	tx_idle = __atomic_load_n(&g_shared->tx_total, __ATOMIC_RELAXED);
	rx_idle = __atomic_load_n(&g_shared->rx_total, __ATOMIC_RELAXED);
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

	tx_final = __atomic_load_n(&g_shared->tx_total, __ATOMIC_RELAXED);
	rx_final = __atomic_load_n(&g_shared->rx_total, __ATOMIC_RELAXED);
	bad_final = __atomic_load_n(&g_shared->rx_bad, __ATOMIC_RELAXED);
	tx_err_final = __atomic_load_n(&g_shared->tx_errors, __ATOMIC_RELAXED);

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
	}
	if (!stats_in || !stats_out || legs_forwarded != nlegs || rx_meas <= rx_warm || tx_meas <= tx_warm ||
		o_bad_ver != 0 || o_bad_pt != 0 || o_bad_len != 0) {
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
				"  \"mode\": \"%s\",\n"
				"  \"timer\": \"%s\",\n"
				"  \"calls\": %d,\n"
				"  \"legs\": %d,\n"
				"  \"pps_per_leg\": %d,\n"
				"  \"peer_workers\": %d,\n"
				"  \"seconds\": %d,\n"
				"  \"warmup_seconds\": %d,\n"
				"  \"idle_seconds\": %d,\n"
				"  \"wall_measure_s\": %.6f,\n"
				"  \"wall_idle_s\": %.6f,\n"
				"  \"cpu_measure_s\": %.6f,\n"
				"  \"cpu_idle_s\": %.6f,\n"
				"  \"tx_packets\": %llu,\n"
				"  \"rx_packets\": %llu,\n"
				"  \"tx_pps_actual\": %.3f,\n"
				"  \"rx_pps_actual\": %.3f,\n"
				"  \"cpu_us_per_rx_pkt\": %.4f,\n"
				"  \"cpu_us_per_processed_pkt\": %.4f,\n"
				"  \"cores_used\": %.6f,\n"
				"  \"core_percent_per_leg\": %.6f,\n"
				"  \"idle_cores\": %.6f,\n"
				"  \"idle_core_percent_per_leg\": %.6f,\n"
				"  \"loadavg1_start\": %.2f,\n"
				"  \"loadavg1_end\": %.2f,\n"
				"  \"fs_maxrss_kb\": %ld,\n"
				"  \"peer_cpu_s\": %.4f,\n"
				"  \"ctx_vol\": %ld,\n"
				"  \"ctx_invol\": %ld,\n"
				"  \"ctx_per_rx_pkt\": %.4f,\n"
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
				"    \"rtp_stats_out_packets\": %llu\n"
				"  },\n"
				"  \"oracle\": {\n"
				"    \"ok\": %s,\n"
				"    \"rx_packets\": %llu,\n"
				"    \"bad_version\": %llu,\n"
				"    \"bad_pt\": %llu,\n"
				"    \"bad_len\": %llu,\n"
				"    \"seq_gaps\": %llu,\n"
				"    \"ts_jumps\": %llu,\n"
				"    \"ssrc_changes\": %llu,\n"
				"    \"payload_mismatch\": %llu\n"
				"  }\n"
				"}\n",
				g_cfg.proxy ? "proxy" : "normal",
				g_cfg.ticking ? "ticking" : "notick",
				g_cfg.calls, nlegs, g_cfg.pps, peer_workers, g_cfg.measure_secs, g_cfg.warmup_secs, g_cfg.idle_secs,
				wall_meas, wall_idle, cpu_meas, cpu_idle,
				dtx, drx,
				wall_meas > 0.0 ? (double) dtx / wall_meas : 0.0,
				wall_meas > 0.0 ? (double) drx / wall_meas : 0.0,
				us_per_rx, us_per_proc, cores, pct_per_leg,
				idle_cores, idle_pct_per_leg,
				la_start, la_end, maxrss_kb, peer_cpu,
				r_meas1.ru_nvcsw - r_warm0.ru_nvcsw,
				r_meas1.ru_nivcsw - r_warm0.ru_nivcsw,
				drx ? (double) (r_meas1.ru_nvcsw - r_warm0.ru_nvcsw + r_meas1.ru_nivcsw - r_warm0.ru_nivcsw) / (double) drx : 0.0,
				path_ok ? "true" : "false", sessions_created, rtp_ready, pump_legs, proxy_legs,
				timer_legs, notimer_flag_legs, active, legs_forwarded,
				min_rx < 0 ? 0.0 : min_rx, max_rx, bad_final, tx_err_final,
				(unsigned long long) stats_in, (unsigned long long) stats_out,
				(o_bad_ver == 0 && o_bad_pt == 0 && o_bad_len == 0 &&
				 o_ssrc_changes == 0 && o_payload_mismatch == 0) ? "true" : "false",
				rx_final, o_bad_ver, o_bad_pt, o_bad_len, o_seq_gaps, o_ts_jumps, o_ssrc_changes, o_payload_mismatch);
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
