/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2021, Anthony Minessale II <anthm@freeswitch.org>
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
 * FreeSWITCH RTP pump microbenchmark (M0)
 *
 */

/*
 * M0 standalone RTP receive microbenchmark -- no FreeSWITCH sources.
 *
 * Receiver variants:
 *   A) one thread per socket, each thread blocks in poll(2) and recv(2)s
 *      its own socket (today's FreeSWITCH thread-per-session model)
 *   B) K poll lanes (kqueue on macOS, epoll on Linux, poll(2) fallback)
 *      feed a per-socket SPSC ring; one consumer thread per socket drains
 *      the ring (the future pump model)
 *
 * The sender runs as a separate process (--sender) so only the receiver's
 * CPU time and context switches are measured.
 */

#if defined(__linux__)
#define _GNU_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/event.h>
#elif defined(__linux__)
#include <sys/epoll.h>
#endif

#define MAGIC_DATA 0x52545031u	/* 'RTP1' */
#define MAGIC_WAKE 0x57414b45u	/* 'WAKE' */
#define PKT_LEN 172				/* 12 byte RTP-ish header + 160 byte G.711 payload */
#define PKT_MAX 2048
#define RING_SLOTS 8			/* power of two not required, see head/tail */
#define MAX_LEGS 8192
#define MAX_EVENTS 256
#define DRAIN_SEC 0.35			/* extra window after the sender stops */

#if defined(__APPLE__)
#define LANE_MECH "kqueue"
#elif defined(__linux__)
#define LANE_MECH "epoll"
#else
#define LANE_MECH "poll"
#endif

typedef struct {
	uint32_t len;
	unsigned char data[PKT_MAX];
} slot_t;

typedef struct leg_s {
	int fd;
	int idx;
	pthread_t tid;

	/* owned by the single consumer (variant A worker or B consumer) */
	uint64_t received;
	uint64_t seq_gaps;
	uint64_t out_of_order;
	uint64_t duplicate;
	uint64_t ring_drops;		/* owned by the lane thread in variant B */
	int has_seq;
	uint32_t last_seq;

	/* variant B ring: exactly one producer lane, one consumer thread */
	pthread_mutex_t lock;
	pthread_cond_t cond;
	int waiting;
	int freeze_req;
	int frozen;
	slot_t *ring;
	uint32_t head;
	uint32_t tail;
} leg_t;

typedef struct {
	int variant;			/* 'A' or 'B' */
	int legs;
	int lanes;
	int pps;
	double seconds;
	double idle;
	int base_port;
	int sender_threads;
	int sender;
	int start_fd;
	int poll_tick_ms;		/* variant A only: today's softtimer tick */
} cfg_t;

typedef struct {
	int id;
	int nlegs;
	leg_t **legs;
	int pfd[2];
	pthread_t tid;
#if defined(__APPLE__)
	int kq;
#elif defined(__linux__)
	int epfd;
#else
	struct pollfd *pfds;
#endif
} lane_t;

typedef struct {
	double wall;
	double utime;
	double stime;
	long nvcsw;
	long nivcsw;
} snap_t;

static atomic_int g_stop;
static atomic_int g_measuring;
static atomic_int g_frozen_count;
static int g_poll_tick_ms = 20;
static char g_exe[PATH_MAX];

/* ------------------------------------------------------------------ */
/* helpers                                                             */
/* ------------------------------------------------------------------ */

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (double)ts.tv_sec + (double)ts.tv_nsec / 1000000000.0;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until(double deadline)
{
	for (;;) {
		double d = deadline - now_sec();
		struct timespec ts;

		if (d <= 0.0) {
			return;
		}

		ts.tv_sec = (time_t)d;
		ts.tv_nsec = (long)((d - (double)ts.tv_sec) * 1000000000.0);

		if (ts.tv_nsec < 0) {
			ts.tv_nsec = 0;
		}

		nanosleep(&ts, NULL);
	}
}

static snap_t snap_rusage(void)
{
	snap_t s;
	struct rusage r;

	memset(&s, 0, sizeof(s));
	getrusage(RUSAGE_SELF, &r);
	s.wall = now_sec();
	s.utime = (double)r.ru_utime.tv_sec + (double)r.ru_utime.tv_usec / 1000000.0;
	s.stime = (double)r.ru_stime.tv_sec + (double)r.ru_stime.tv_usec / 1000000.0;
	s.nvcsw = (long)r.ru_nvcsw;
	s.nivcsw = (long)r.ru_nivcsw;

	return s;
}

static void snap_delta(const snap_t *a, const snap_t *b, double *cpu, double *utime, double *stime,
					   long *nvcsw, long *nivcsw, double *wall)
{
	*utime = b->utime - a->utime;
	*stime = b->stime - a->stime;
	*cpu = *utime + *stime;
	*nvcsw = b->nvcsw - a->nvcsw;
	*nivcsw = b->nivcsw - a->nivcsw;
	*wall = b->wall - a->wall;
}

static void count_seq(leg_t *L, uint32_t seq)
{
	uint32_t expected;

	L->received++;

	if (!L->has_seq) {
		L->has_seq = 1;
		L->last_seq = seq;
		return;
	}

	expected = L->last_seq + 1;

	if (seq == expected) {
		L->last_seq = seq;
	} else if ((int32_t)(seq - expected) > 0) {
		/* forward gap: packets went missing somewhere */
		L->seq_gaps += (uint64_t)(seq - expected);
		L->last_seq = seq;
	} else if (seq == L->last_seq) {
		L->duplicate++;
	} else {
		L->out_of_order++;
	}
}

static void child_exec(int start_fd, const cfg_t *cfg)
{
	char legs_s[32], pps_s[32], sec_s[64], port_s[32], fd_s[32], variant_s[8];
	char *argv[32];
	int i;
	int fd;

	snprintf(legs_s, sizeof(legs_s), "%d", cfg->legs);
	snprintf(pps_s, sizeof(pps_s), "%d", cfg->pps);
	snprintf(sec_s, sizeof(sec_s), "%g", cfg->seconds);
	snprintf(port_s, sizeof(port_s), "%d", cfg->base_port);
	snprintf(fd_s, sizeof(fd_s), "%d", start_fd);
	snprintf(variant_s, sizeof(variant_s), "%c", cfg->variant);

	i = 0;
	argv[i++] = g_exe;
	argv[i++] = "--sender";
	argv[i++] = "--legs";
	argv[i++] = legs_s;
	argv[i++] = "--pps";
	argv[i++] = pps_s;
	argv[i++] = "--seconds";
	argv[i++] = sec_s;
	argv[i++] = "--base-port";
	argv[i++] = port_s;
	argv[i++] = "--start-fd";
	argv[i++] = fd_s;
	argv[i++] = "--variant";
	argv[i++] = variant_s;
	argv[i++] = NULL;

	/* do not hold copies of the receiver's sockets in the sender process */
	for (fd = 3; fd < 16384; fd++) {
		if (fd != start_fd) {
			close(fd);
		}
	}

	execv(g_exe, argv);
	fprintf(stderr, "bench: execv(%s) failed: %s\n", g_exe, strerror(errno));
	_exit(127);
}

static void resolve_exe(const char *argv0)
{
	char tmp[PATH_MAX];

	if (realpath(argv0, g_exe)) {
		return;
	}

#if defined(__APPLE__)
	{
		uint32_t size = (uint32_t)sizeof(tmp);

		if (_NSGetExecutablePath(tmp, &size) == 0 && realpath(tmp, g_exe)) {
			return;
		}
	}
#elif defined(__linux__)
	{
		ssize_t n = readlink("/proc/self/exe", tmp, sizeof(tmp) - 1);

		if (n > 0) {
			tmp[n] = '\0';
			if (realpath(tmp, g_exe)) {
				return;
			}
		}
	}
#endif

	snprintf(g_exe, sizeof(g_exe), "%s", argv0);
}

/* ------------------------------------------------------------------ */
/* sender process                                                      */
/* ------------------------------------------------------------------ */

static int sender_main(const cfg_t *cfg, int start_fd)
{
	unsigned char pkt[PKT_LEN];
	uint32_t magic = MAGIC_DATA;
	uint64_t t0n, endn, period;
	uint64_t *next;
	uint32_t *seq;
	struct sockaddr_in *dst;
	uint64_t sent = 0, errors = 0;
	double t0, elapsed;
	char c;
	ssize_t rr;
	int fd, i, n = cfg->legs;

	do {
		rr = read(start_fd, &c, 1);
	} while (rr < 0 && errno == EINTR);

	if (rr != 1) {
		fprintf(stderr, "bench sender: start pipe closed\n");
		return 1;
	}

	close(start_fd);
	signal(SIGPIPE, SIG_IGN);

	period = (uint64_t)(1000000000.0 / (double)(cfg->pps > 0 ? cfg->pps : 1));

	if (period == 0) {
		period = 1;
	}

	next = calloc((size_t)n, sizeof(*next));
	seq = calloc((size_t)n, sizeof(*seq));
	dst = calloc((size_t)n, sizeof(*dst));

	if (!next || !seq || !dst) {
		fprintf(stderr, "bench sender: out of memory\n");
		return 1;
	}

	fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0) {
		perror("bench sender: socket");
		return 1;
	}

	for (i = 0; i < n; i++) {
		memset(&dst[i], 0, sizeof(dst[i]));
		dst[i].sin_family = AF_INET;
		dst[i].sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		dst[i].sin_port = htons((uint16_t)(cfg->base_port + i));
	}

	memset(pkt, 0, sizeof(pkt));
	memcpy(pkt, &magic, 4);
	memset(pkt + 8, 0x5a, PKT_LEN - 8);

	t0 = now_sec();
	t0n = now_ns();
	endn = t0n + (uint64_t)(cfg->seconds * 1000000000.0);

	/* de-phase the legs across one period so the aggregate is smooth */
	for (i = 0; i < n; i++) {
		next[i] = t0n + ((uint64_t)i * period) / (uint64_t)n;
	}

	while (now_ns() < endn) {
		uint64_t now = now_ns();
		uint64_t earliest = UINT64_MAX;
		uint64_t sleep_ns;
		struct timespec ts;

		for (i = 0; i < n; i++) {
			if (next[i] <= now) {
				uint32_t s = seq[i]++;

				memcpy(pkt + 4, &s, 4);

				if (sendto(fd, pkt, PKT_LEN, 0, (struct sockaddr *)&dst[i], sizeof(dst[i])) < 0) {
					errors++;
				} else {
					sent++;
				}

				next[i] += period;

				/* never build a catch-up burst */
				if (next[i] < now + period) {
					next[i] = now + period;
				}
			}

			if (next[i] < earliest) {
				earliest = next[i];
			}
		}

		now = now_ns();

		if (earliest == UINT64_MAX || earliest <= now) {
			sleep_ns = 20000ULL;
		} else {
			sleep_ns = earliest - now;
		}

		if (sleep_ns > 2000000ULL) {
			sleep_ns = 2000000ULL;
		}

		if (sleep_ns < 20000ULL) {
			sleep_ns = 20000ULL;
		}

		ts.tv_sec = (time_t)(sleep_ns / 1000000000ULL);
		ts.tv_nsec = (long)(sleep_ns % 1000000000ULL);
		nanosleep(&ts, NULL);
	}

	elapsed = now_sec() - t0;

	printf("SENDER legs=%d pps_target=%d sent=%" PRIu64 " errors=%" PRIu64
		   " elapsed=%.3f actual_pps=%.1f\n",
		   n, cfg->pps, sent, errors, elapsed, elapsed > 0.0 ? (double)sent / elapsed : 0.0);
	fflush(stdout);

	close(fd);

	return 0;
}

/* ------------------------------------------------------------------ */
/* receiver: sockets                                                   */
/* ------------------------------------------------------------------ */

static int setup_legs(const cfg_t *cfg, leg_t *legs)
{
	int i;

	for (i = 0; i < cfg->legs; i++) {
		struct sockaddr_in sa;
		leg_t *L = &legs[i];
		int fd, fl, one = 1;

		fd = socket(AF_INET, SOCK_DGRAM, 0);

		if (fd < 0) {
			perror("bench: receiver socket");
			return -1;
		}

		setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

		memset(&sa, 0, sizeof(sa));
		sa.sin_family = AF_INET;
		sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		sa.sin_port = htons((uint16_t)(cfg->base_port + i));

		if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
			fprintf(stderr, "bench: bind 127.0.0.1:%d failed: %s (try another --base-port)\n",
					cfg->base_port + i, strerror(errno));
			close(fd);
			return -1;
		}

		fl = fcntl(fd, F_GETFL);

		if (fl >= 0) {
			fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		}

		memset(L, 0, sizeof(*L));
		L->fd = fd;
		L->idx = i;

		if (cfg->variant == 'B') {
			pthread_mutex_init(&L->lock, NULL);
			pthread_cond_init(&L->cond, NULL);
			L->ring = calloc(RING_SLOTS, sizeof(slot_t));

			if (!L->ring) {
				fprintf(stderr, "bench: out of memory for ring\n");
				return -1;
			}
		}
	}

	return 0;
}

static int make_wake_socket(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	return fd;
}

static void wake_all(const cfg_t *cfg, int fd, uint32_t magic)
{
	unsigned char pkt[8];
	struct sockaddr_in sa;
	int i;

	memcpy(pkt, &magic, 4);
	memset(pkt + 4, 0, 4);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	for (i = 0; i < cfg->legs; i++) {
		sa.sin_port = htons((uint16_t)(cfg->base_port + i));
		sendto(fd, pkt, sizeof(pkt), 0, (struct sockaddr *)&sa, sizeof(sa));
	}
}

/* ------------------------------------------------------------------ */
/* variant A: one poll thread per socket                               */
/* ------------------------------------------------------------------ */

static void *poll_worker(void *arg)
{
	leg_t *L = arg;
	struct pollfd pfd;

	pfd.fd = L->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;

	for (;;) {
		int r = poll(&pfd, 1, g_poll_tick_ms > 0 ? g_poll_tick_ms : -1);

		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}

		if (r == 0) {
			/* softtimer tick: today's FreeSWITCH wakes every session thread */
			continue;
		}

		for (;;) {
			unsigned char buf[PKT_MAX];
			ssize_t n = recv(L->fd, buf, sizeof(buf), 0);
			uint32_t magic, seq;

			if (n < 0) {
				if (errno == EINTR) {
					continue;
				}
				break;			/* EAGAIN or a real error */
			}

			if (n < 8) {
				continue;
			}

			memcpy(&magic, buf, 4);
			memcpy(&seq, buf + 4, 4);

			if (magic == MAGIC_WAKE) {
				if (!L->frozen) {
					L->frozen = 1;
					atomic_fetch_add(&g_frozen_count, 1);
				}

				if (atomic_load(&g_stop)) {
					break;
				}

				continue;
			}

			if (magic != MAGIC_DATA) {
				continue;
			}

			if (!atomic_load(&g_measuring)) {
				continue;
			}

			count_seq(L, seq);
		}

		if (atomic_load(&g_stop)) {
			break;
		}
	}

	return NULL;
}

/* ------------------------------------------------------------------ */
/* variant B: poll lanes + SPSC ring + per-socket consumer             */
/* ------------------------------------------------------------------ */

static void push_pkt(leg_t *L, const unsigned char *buf, uint32_t len)
{
	pthread_mutex_lock(&L->lock);

	if ((uint32_t)(L->head - L->tail) >= RING_SLOTS) {
		L->ring_drops++;
	} else {
		slot_t *s = &L->ring[L->head % RING_SLOTS];

		s->len = len;
		memcpy(s->data, buf, len);
		L->head++;

		if (L->waiting) {
			pthread_cond_signal(&L->cond);
		}
	}

	pthread_mutex_unlock(&L->lock);
}

static void drain_leg(leg_t *L)
{
	unsigned char buf[PKT_MAX];

	for (;;) {
		ssize_t n = recv(L->fd, buf, sizeof(buf), 0);
		uint32_t magic;

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			return;
		}

		if (n < 8) {
			continue;
		}

		memcpy(&magic, buf, 4);

		if (magic != MAGIC_DATA) {
			continue;
		}

		push_pkt(L, buf, (uint32_t)n);
	}
}

static void *consumer_thread(void *arg)
{
	leg_t *L = arg;

	for (;;) {
		pthread_mutex_lock(&L->lock);

		while (L->head == L->tail && !atomic_load(&g_stop) && !L->freeze_req) {
			L->waiting = 1;
			pthread_cond_wait(&L->cond, &L->lock);
			L->waiting = 0;
		}

		if (atomic_load(&g_stop) && L->head == L->tail && !L->freeze_req) {
			pthread_mutex_unlock(&L->lock);
			break;
		}

		while (L->head != L->tail) {
			slot_t *s = &L->ring[L->tail % RING_SLOTS];
			uint32_t magic, seq;

			L->tail++;

			if (s->len < 8) {
				continue;
			}

			memcpy(&magic, s->data, 4);
			memcpy(&seq, s->data + 4, 4);

			if (magic == MAGIC_DATA) {
				count_seq(L, seq);
			}
		}

		if (L->freeze_req) {
			L->freeze_req = 0;

			if (!L->frozen) {
				L->frozen = 1;
				atomic_fetch_add(&g_frozen_count, 1);
			}
		}

		pthread_mutex_unlock(&L->lock);
	}

	return NULL;
}

static int setup_lane(lane_t *lane, int id, leg_t **members, int nlegs)
{
	int i;

	memset(lane, 0, sizeof(*lane));
	lane->id = id;
	lane->nlegs = nlegs;
	lane->legs = calloc((size_t)nlegs, sizeof(leg_t *));

	if (!lane->legs) {
		return -1;
	}

	for (i = 0; i < nlegs; i++) {
		lane->legs[i] = members[i];
	}

	if (pipe(lane->pfd) < 0) {
		perror("bench: pipe");
		return -1;
	}

	/* the read end is drained between phases; never block there */
	fcntl(lane->pfd[0], F_SETFL, fcntl(lane->pfd[0], F_GETFL) | O_NONBLOCK);

#if defined(__APPLE__)
	lane->kq = kqueue();

	if (lane->kq < 0) {
		perror("bench: kqueue");
		return -1;
	}

	{
		struct kevent ch;

		EV_SET(&ch, (uintptr_t)lane->pfd[0], EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, NULL);
		kevent(lane->kq, &ch, 1, NULL, 0, NULL);

		for (i = 0; i < nlegs; i++) {
			EV_SET(&ch, (uintptr_t)lane->legs[i]->fd, EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0,
				   (void *)lane->legs[i]);
			kevent(lane->kq, &ch, 1, NULL, 0, NULL);
		}
	}
#elif defined(__linux__)
	lane->epfd = epoll_create1(0);

	if (lane->epfd < 0) {
		perror("bench: epoll_create1");
		return -1;
	}

	{
		struct epoll_event e;

		memset(&e, 0, sizeof(e));
		e.events = EPOLLIN;
		e.data.u64 = 0;
		epoll_ctl(lane->epfd, EPOLL_CTL_ADD, lane->pfd[0], &e);

		for (i = 0; i < nlegs; i++) {
			memset(&e, 0, sizeof(e));
			e.events = EPOLLIN;
			e.data.u64 = (uint64_t)(i + 1);
			epoll_ctl(lane->epfd, EPOLL_CTL_ADD, lane->legs[i]->fd, &e);
		}
	}
#else
	lane->pfds = calloc((size_t)nlegs + 1, sizeof(struct pollfd));

	if (!lane->pfds) {
		return -1;
	}

	lane->pfds[0].fd = lane->pfd[0];
	lane->pfds[0].events = POLLIN;

	for (i = 0; i < nlegs; i++) {
		lane->pfds[i + 1].fd = lane->legs[i]->fd;
		lane->pfds[i + 1].events = POLLIN;
	}
#endif

	return 0;
}

static void *lane_thread(void *arg)
{
	lane_t *lane = arg;

#if defined(__APPLE__)
	struct kevent evs[MAX_EVENTS];

	for (;;) {
		int n = kevent(lane->kq, NULL, 0, evs, MAX_EVENTS, NULL);
		int i;

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}

		for (i = 0; i < n; i++) {
			if (evs[i].udata == NULL) {
				return NULL;	/* stop pipe */
			}

			if (evs[i].flags & EV_ERROR) {
				continue;
			}

			drain_leg((leg_t *)evs[i].udata);
		}
	}
#elif defined(__linux__)
	struct epoll_event evs[MAX_EVENTS];

	for (;;) {
		int n = epoll_wait(lane->epfd, evs, MAX_EVENTS, -1);
		int i;

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}

		for (i = 0; i < n; i++) {
			uint64_t u = evs[i].data.u64;

			if (u == 0) {
				return NULL;	/* stop pipe */
			}

			drain_leg(lane->legs[u - 1]);
		}
	}
#else
	for (;;) {
		int n = poll(lane->pfds, (nfds_t)lane->nlegs + 1, -1);
		int i;

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}

		if (lane->pfds[0].revents) {
			return NULL;
		}

		for (i = 1; i <= lane->nlegs; i++) {
			if (lane->pfds[i].revents) {
				drain_leg(lane->legs[i - 1]);
			}
		}
	}
#endif

	return NULL;
}

static void stop_lanes(const cfg_t *cfg, leg_t *legs, lane_t *lanes, int nlanes)
{
	int i;

	/* ask every consumer to take its final snapshot before it exits */
	for (i = 0; i < cfg->legs; i++) {
		leg_t *L = &legs[i];

		pthread_mutex_lock(&L->lock);
		L->freeze_req = 1;
		pthread_cond_broadcast(&L->cond);
		pthread_mutex_unlock(&L->lock);
	}

	for (i = 0; i < nlanes; i++) {
		char c = 'x';

		if (write(lanes[i].pfd[1], &c, 1) < 0) {
			/* the lane may already be gone */
		}
	}
}

static void drain_lane_pipes(lane_t *lanes, int nlanes)
{
	char buf[128];
	int i;

	for (i = 0; i < nlanes; i++) {
		while (read(lanes[i].pfd[0], buf, sizeof(buf)) > 0) {
			/* discard stale stop bytes left by the previous phase */
		}
	}
}

static int start_receivers(const cfg_t *cfg, leg_t *legs, lane_t *lanes, int nlanes,
						   int *workers, int *cons, int *lstarted)
{
	int i;

	*workers = *cons = *lstarted = 0;

	for (i = 0; i < cfg->legs; i++) {
		legs[i].frozen = 0;
		legs[i].freeze_req = 0;
	}

	if (cfg->variant == 'A') {
		for (i = 0; i < cfg->legs; i++) {
			if (pthread_create(&legs[i].tid, NULL, poll_worker, &legs[i]) != 0) {
				fprintf(stderr, "bench: pthread_create(poll worker) failed at leg %d\n", i);
				return -1;
			}
			(*workers)++;
		}
	} else {
		for (i = 0; i < cfg->legs; i++) {
			if (pthread_create(&legs[i].tid, NULL, consumer_thread, &legs[i]) != 0) {
				fprintf(stderr, "bench: pthread_create(consumer) failed at leg %d\n", i);
				return -1;
			}
			(*cons)++;
		}

		for (i = 0; i < nlanes; i++) {
			if (pthread_create(&lanes[i].tid, NULL, lane_thread, &lanes[i]) != 0) {
				fprintf(stderr, "bench: pthread_create(lane) failed at lane %d\n", i);
				return -1;
			}
			(*lstarted)++;
		}
	}

	return 0;
}

/*
 * Stop and join the receiver threads. Joining is what makes the per-thread
 * rusage (notably voluntary context switches on Darwin) visible in
 * getrusage(RUSAGE_SELF), so the caller snapshots *after* this returns.
 */
static void stop_receivers(const cfg_t *cfg, leg_t *legs, lane_t *lanes, int workers, int cons, int lstarted, int wakefd)
{
	int i;

	atomic_store(&g_stop, 1);

	if (cfg->variant == 'A') {
		wake_all(cfg, wakefd, MAGIC_WAKE);

		for (i = 0; i < workers; i++) {
			pthread_join(legs[i].tid, NULL);
		}
	} else {
		stop_lanes(cfg, legs, lanes, lstarted);

		for (i = 0; i < lstarted; i++) {
			pthread_join(lanes[i].tid, NULL);
		}

		for (i = 0; i < cons; i++) {
			pthread_join(legs[i].tid, NULL);
		}
	}
}

/* ------------------------------------------------------------------ */
/* receiver driver                                                     */
/* ------------------------------------------------------------------ */

static int run_receiver(const cfg_t *cfg)
{
	leg_t *legs = NULL;
	lane_t *lanes = NULL;
	int nlanes = cfg->variant == 'B' ? cfg->lanes : 0;
	int workers = 0, cons = 0, lstarted = 0;
	int sp[2] = {-1, -1};
	int wakefd = -1;
	pid_t pid = -1;
	uint64_t packets = 0, seq_gaps = 0, ooo = 0, dup = 0, ring_drops = 0;
	double load_wall = 0.0, load_cpu = 0.0, load_ut = 0.0, load_st = 0.0;
	long load_vol = 0, load_invol = 0;
	double idle_wall = 0.0, idle_cpu = 0.0;
	long idle_vol = 0, idle_invol = 0;
	snap_t r0, r1;
	double t_load0;
	int frozen = 0;
	int i, rc = 1;
	struct rlimit rl;

	atomic_store(&g_measuring, 1);
	atomic_store(&g_stop, 0);
	atomic_store(&g_frozen_count, 0);
	g_poll_tick_ms = cfg->poll_tick_ms;

	getrlimit(RLIMIT_NOFILE, &rl);
	rl.rlim_cur = rl.rlim_max;

	if (rl.rlim_cur < 8192) {
		rl.rlim_cur = 8192;
	}

	setrlimit(RLIMIT_NOFILE, &rl);

	legs = calloc((size_t)cfg->legs, sizeof(leg_t));

	if (!legs) {
		fprintf(stderr, "bench: out of memory\n");
		goto out;
	}

	if (setup_legs(cfg, legs) != 0) {
		goto out;
	}

	if (nlanes > 0) {
		lanes = calloc((size_t)nlanes, sizeof(lane_t));

		if (!lanes) {
			goto out;
		}
	}

	if (pipe(sp) < 0) {
		perror("bench: pipe");
		goto out;
	}

	fcntl(sp[0], F_SETFD, 0);	/* keep it open across exec */

	pid = fork();

	if (pid < 0) {
		perror("bench: fork");
		goto out;
	}

	if (pid == 0) {
		close(sp[1]);
		child_exec(sp[0], cfg);
		_exit(127);
	}

	close(sp[0]);
	sp[0] = -1;

	/* lane state is allocated once and reused by the idle phase */
	for (i = 0; i < nlanes; i++) {
		leg_t **members = calloc((size_t)cfg->legs, sizeof(leg_t *));
		int j, k = 0;

		if (!members) {
			goto out;
		}

		for (j = i; j < cfg->legs; j += nlanes) {
			members[k++] = &legs[j];
		}

		if (setup_lane(&lanes[i], i, members, k) != 0) {
			free(members);
			goto out;
		}

		free(members);
	}

	if (start_receivers(cfg, legs, lanes, nlanes, &workers, &cons, &lstarted) != 0) {
		goto out;
	}

	wakefd = make_wake_socket();

	if (wakefd < 0) {
		perror("bench: wake socket");
		goto out;
	}

	/* let the receivers reach their blocking primitive before measuring */
	{
		struct timespec ts = {0, 20000000};

		nanosleep(&ts, NULL);
	}

	/* t0: everything is armed; release the sender */
	r0 = snap_rusage();

	if (write(sp[1], "g", 1) != 1) {
		perror("bench: start pipe write");
		goto out;
	}

	close(sp[1]);
	sp[1] = -1;

	t_load0 = now_sec();
	sleep_until(t_load0 + cfg->seconds + DRAIN_SEC);

	atomic_store(&g_measuring, 0);
	stop_receivers(cfg, legs, lanes, workers, cons, lstarted, wakefd);
	frozen = atomic_load(&g_frozen_count);
	r1 = snap_rusage();
	snap_delta(&r0, &r1, &load_cpu, &load_ut, &load_st, &load_vol, &load_invol, &load_wall);
	workers = cons = lstarted = 0;

	/* idle phase: fresh receiver threads, no traffic at all */
	if (cfg->idle > 0.0) {
		snap_t r2, r2b, r3;
		double iu, is;

		atomic_store(&g_stop, 0);
		atomic_store(&g_measuring, 0);
		atomic_store(&g_frozen_count, 0);
		drain_lane_pipes(lanes, nlanes);

		if (start_receivers(cfg, legs, lanes, nlanes, &workers, &cons, &lstarted) != 0) {
			goto out;
		}

		{
			struct timespec ts = {0, 50000000};

			nanosleep(&ts, NULL);
		}

		r2 = snap_rusage();
		sleep_until(r2.wall + cfg->idle);
		r2b = snap_rusage();

		stop_receivers(cfg, legs, lanes, workers, cons, lstarted, wakefd);
		r3 = snap_rusage();
		workers = cons = lstarted = 0;

		/* CPU is live-accounted; context switches become complete at join */
		snap_delta(&r2, &r2b, &idle_cpu, &iu, &is, &idle_vol, &idle_invol, &idle_wall);
		idle_vol = r3.nvcsw - r2.nvcsw;
		idle_invol = r3.nivcsw - r2.nivcsw;
	}

	/* reap the sender */
	if (pid > 0) {
		int st = 0;
		double deadline = now_sec() + 3.0;

		for (;;) {
			pid_t w = waitpid(pid, &st, WNOHANG);

			if (w == pid || w < 0 || now_sec() > deadline) {
				break;
			}

			nanosleep(&(struct timespec){0, 5000000}, NULL);
		}

		pid = -1;
	}

	for (i = 0; i < cfg->legs; i++) {
		packets += legs[i].received;
		seq_gaps += legs[i].seq_gaps;
		ooo += legs[i].out_of_order;
		dup += legs[i].duplicate;
		ring_drops += legs[i].ring_drops;
	}

	printf("RESULT variant=%c legs=%d lanes=%d pps_target=%d seconds=%.3f load_wall=%.3f"
		   " packets=%" PRIu64 " recv_pps=%.1f cpu_s=%.6f utime_s=%.6f stime_s=%.6f"
		   " ctx_vol=%ld ctx_invol=%ld cpu_us_pkt=%.3f"
		   " seq_gaps=%" PRIu64 " out_of_order=%" PRIu64 " dup=%" PRIu64
		   " ring_drops=%" PRIu64 " drops=%" PRIu64
		   " idle_s=%.3f idle_cpu_s=%.6f idle_ctx_vol=%ld idle_ctx_invol=%ld"
		   " frozen=%d/%d\n",
		   cfg->variant, cfg->legs, nlanes, cfg->pps, cfg->seconds, load_wall,
		   packets, cfg->seconds > 0.0 ? (double)packets / cfg->seconds : 0.0,
		   load_cpu, load_ut, load_st, load_vol, load_invol,
		   packets > 0 ? load_cpu * 1000000.0 / (double)packets : 0.0,
		   seq_gaps, ooo, dup, ring_drops, seq_gaps + ring_drops,
		   idle_wall, idle_cpu, idle_vol, idle_invol, frozen, cfg->legs);
	fflush(stdout);

	rc = 0;

 out:
	if (pid > 0) {
		int st = 0;

		kill(pid, SIGTERM);
		waitpid(pid, &st, 0);
	}

	if (sp[0] >= 0) {
		close(sp[0]);
	}

	if (sp[1] >= 0) {
		close(sp[1]);
	}

	if (wakefd >= 0) {
		close(wakefd);
	}

	if (lanes) {
		for (i = 0; i < nlanes; i++) {
#if defined(__APPLE__)
			if (lanes[i].kq > 0) {
				close(lanes[i].kq);
			}
#elif defined(__linux__)
			if (lanes[i].epfd > 0) {
				close(lanes[i].epfd);
			}
#else
			free(lanes[i].pfds);
#endif
			if (lanes[i].pfd[0] > 0) {
				close(lanes[i].pfd[0]);
			}
			if (lanes[i].pfd[1] > 0) {
				close(lanes[i].pfd[1]);
			}
			free(lanes[i].legs);
		}
		free(lanes);
	}

	if (legs) {
		for (i = 0; i < cfg->legs; i++) {
			if (legs[i].fd > 0) {
				close(legs[i].fd);
			}
			if (cfg->variant == 'B') {
				pthread_mutex_destroy(&legs[i].lock);
				pthread_cond_destroy(&legs[i].cond);
				free(legs[i].ring);
			}
		}
		free(legs);
	}

	return rc;
}

/* ------------------------------------------------------------------ */
/* command line                                                        */
/* ------------------------------------------------------------------ */

static void usage(const char *p)
{
	fprintf(stderr,
			"usage: %s [--variant A|B] [--legs N] [--lanes K] [--pps P] [--seconds S]\n"
			"          [--idle S] [--base-port P] [--sender --start-fd FD]\n"
			"\n"
			"  --variant A   one poll(2) thread per socket (default)\n"
			"  --variant B   K poll lanes + per-socket SPSC ring + consumer thread\n"
			"  --legs N      number of UDP sockets / flows (default 100)\n"
			"  --lanes K     poll lanes for variant B (default 1)\n"
			"  --pps P       packets per second per flow (default 50)\n"
			"  --seconds S   load duration (default 5)\n"
			"  --idle S      idle duration after senders stop (default 0)\n"
			"  --base-port P first loopback port; legs use base..base+N-1 (default 39000)\n"
			"  --poll-tick-ms T  variant A poll timeout, 0 = block forever (default 20,\n"
			"                    matching today's softtimer wakeups)\n"
			"\n"
			"Poll mechanism: %s\n",
			p, LANE_MECH);
}

int main(int argc, char **argv)
{
	cfg_t cfg;
	int i;

	memset(&cfg, 0, sizeof(cfg));
	cfg.variant = 'A';
	cfg.legs = 100;
	cfg.lanes = 1;
	cfg.pps = 50;
	cfg.seconds = 5.0;
	cfg.idle = 0.0;
	cfg.base_port = 39000;
	cfg.sender_threads = 1;
	cfg.start_fd = -1;
	cfg.poll_tick_ms = 20;

	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = i + 1 < argc ? argv[i + 1] : NULL;

		if (!strcmp(a, "--variant") && v) {
			cfg.variant = v[0] == 'B' ? 'B' : 'A';
			i++;
		} else if (!strcmp(a, "--legs") && v) {
			cfg.legs = atoi(v);
			i++;
		} else if (!strcmp(a, "--lanes") && v) {
			cfg.lanes = atoi(v);
			i++;
		} else if (!strcmp(a, "--pps") && v) {
			cfg.pps = atoi(v);
			i++;
		} else if (!strcmp(a, "--seconds") && v) {
			cfg.seconds = atof(v);
			i++;
		} else if (!strcmp(a, "--idle") && v) {
			cfg.idle = atof(v);
			i++;
		} else if (!strcmp(a, "--base-port") && v) {
			cfg.base_port = atoi(v);
			i++;
		} else if (!strcmp(a, "--sender")) {
			cfg.sender = 1;
		} else if (!strcmp(a, "--start-fd") && v) {
			cfg.start_fd = atoi(v);
			i++;
		} else if (!strcmp(a, "--sender-threads") && v) {
			cfg.sender_threads = atoi(v);
			i++;
		} else if (!strcmp(a, "--poll-tick-ms") && v) {
			cfg.poll_tick_ms = atoi(v);
			i++;
		} else if (!strcmp(a, "--help") || !strcmp(a, "-h")) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "bench: unknown argument %s\n", a);
			usage(argv[0]);
			return 2;
		}
	}

	if (cfg.legs < 1 || cfg.legs > MAX_LEGS) {
		fprintf(stderr, "bench: --legs must be 1..%d\n", MAX_LEGS);
		return 2;
	}

	if (cfg.variant == 'B' && cfg.lanes < 1) {
		fprintf(stderr, "bench: --lanes must be >= 1\n");
		return 2;
	}

	if (cfg.base_port < 1 || cfg.base_port + cfg.legs > 65535) {
		fprintf(stderr, "bench: --base-port range does not fit\n");
		return 2;
	}

	if (cfg.sender) {
		if (cfg.start_fd < 0) {
			fprintf(stderr, "bench: --sender requires --start-fd\n");
			return 2;
		}
		return sender_main(&cfg, cfg.start_fd);
	}

	resolve_exe(argv[0]);

	return run_receiver(&cfg);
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
