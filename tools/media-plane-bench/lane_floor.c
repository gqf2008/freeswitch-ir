/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * lane_floor.c -- Linux multi-lane RTP relay floor (epoll vs recvmmsg/sendmmsg).
 * Models N legs (peer socket + alias RTP socket), paced 50pps/leg, minimal
 * 12-byte RTP parse/rewrite, and sends back to the partner peer over the same
 * socket fd.  Peer traffic runs in forked worker processes (CPU not counted).
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_LEGS 12000
#define MAX_LANES 32
#define MAX_EVENTS 1024
#define MAX_BATCH 32

typedef struct {
	_Atomic int go;
	_Atomic int stop_tx;
	_Atomic int quit;
	_Atomic unsigned long long tx_total;
	_Atomic unsigned long long tx_errors;
	_Atomic unsigned long long rx_total;
	_Atomic unsigned long long rx_bad;
	_Atomic unsigned long long lat_buckets[64];
	_Atomic unsigned long long lat_samples;
	_Atomic unsigned long long lat_clipped;
} shared_t;

typedef struct {
	int idx;
	int start;
	int count;
	int epfd;
	unsigned long long rx;
	unsigned long long tx;
	unsigned long long tx_err;
	unsigned long long events;
	unsigned long long polls;
	unsigned long long recvmmsg_calls;
	unsigned long long sendmmsg_calls;
	unsigned long long batches_gt1;
	unsigned long long stale;
} lane_arg_t;

typedef struct {
	int mode; /* 0=epoll recvfrom/sendto, 1=recvmmsg/sendmmsg */
	int legs;
	int lanes;
	int batch;
	int pps;
	int seconds;
	int warmup;
	int base_fs;
	int base_peer;
	int maxevents;
} cfg_t;

static cfg_t g_cfg;
static int g_fs_fd[MAX_LEGS];
static int g_peer_fd[MAX_LEGS];
static struct sockaddr_in g_peer_addr[MAX_LEGS];
static shared_t *g_sh;

static double mono_sec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static double cpu_sec(void)
{
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	return (double) r.ru_utime.tv_sec + (double) r.ru_utime.tv_usec / 1e6 +
		(double) r.ru_stime.tv_sec + (double) r.ru_stime.tv_usec / 1e6;
}

static int bind_udp(int port)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	int rcvbuf = 1 << 20;
	struct sockaddr_in a;
	if (fd < 0) return -1;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(0x7f000001);
	a.sin_port = htons((uint16_t) port);
	if (bind(fd, (struct sockaddr *) &a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void *lane_main(void *arg)
{
	lane_arg_t *la = (lane_arg_t *) arg;
	struct epoll_event *evs = calloc((size_t) g_cfg.maxevents, sizeof(*evs));
	socklen_t alen;
	unsigned char bufs[MAX_BATCH][2048];
	unsigned long long seq[MAX_LANES > 0 ? 12000 / 1 : 1];
	unsigned long long *lseq = calloc(MAX_LEGS, sizeof(*lseq));
	int i;
	(void) alen;
	if (!evs || !lseq) return NULL;
	la->epfd = epoll_create1(0);
	for (i = la->start; i < la->start + la->count; i++) {
		struct epoll_event ev;
		memset(&ev, 0, sizeof(ev));
		ev.events = EPOLLIN;
		ev.data.u32 = (uint32_t) i;
		if (epoll_ctl(la->epfd, EPOLL_CTL_ADD, g_fs_fd[i], &ev) != 0) {
			perror("epoll_ctl");
			return NULL;
		}
	}
	while (!atomic_load_explicit(&g_sh->go, memory_order_acquire) &&
		   !atomic_load_explicit(&g_sh->quit, memory_order_acquire)) {
		usleep(1000);
	}
	while (!atomic_load_explicit(&g_sh->quit, memory_order_acquire)) {
		int nr = epoll_wait(la->epfd, evs, g_cfg.maxevents, 10);
		int j;
		la->polls++;
		if (nr <= 0) continue;
		for (j = 0; j < nr; j++) {
			int gi = (int) evs[j].data.u32;
			int partner = gi ^ 1;
			int fd;
			int got;
			la->events++;
			if (gi < la->start || gi >= la->start + la->count) {
				la->stale++;
				continue;
			}
			fd = g_fs_fd[gi];
			if (g_cfg.mode == 0) {
				struct sockaddr_in from;
				socklen_t fl = sizeof(from);
				ssize_t n = recvfrom(fd, bufs[0], sizeof(bufs[0]), MSG_DONTWAIT,
									 (struct sockaddr *) &from, &fl);
				if (n >= 12) {
					bufs[0][1] = (unsigned char) (bufs[0][1] & 0x80);
					lseq[gi]++;
					bufs[0][2] = (unsigned char) ((lseq[gi] >> 8) & 0xff);
					bufs[0][3] = (unsigned char) (lseq[gi] & 0xff);
					ssize_t s = sendto(fd, bufs[0], (size_t) n, MSG_DONTWAIT,
									   (struct sockaddr *) &g_peer_addr[partner],
									   sizeof(g_peer_addr[partner]));
					if (s == n) la->tx++; else la->tx_err++;
					la->rx++;
				}
			} else {
				struct mmsghdr in_m[MAX_BATCH];
				struct iovec in_iov[MAX_BATCH];
				struct mmsghdr out_m[MAX_BATCH];
				struct iovec out_iov[MAX_BATCH];
				int b;
				memset(in_m, 0, sizeof(in_m));
				for (b = 0; b < g_cfg.batch; b++) {
					in_iov[b].iov_base = bufs[b];
					in_iov[b].iov_len = sizeof(bufs[b]);
					in_m[b].msg_hdr.msg_iov = &in_iov[b];
					in_m[b].msg_hdr.msg_iovlen = 1;
				}
				got = recvmmsg(fd, in_m, (unsigned int) g_cfg.batch, MSG_DONTWAIT, NULL);
				la->recvmmsg_calls++;
				if (got <= 0) continue;
				if (got > 1) la->batches_gt1++;
				{
					int nsend = 0;
					for (b = 0; b < got; b++) {
						if (in_m[b].msg_len < 12) continue;
						bufs[b][1] = (unsigned char) (bufs[b][1] & 0x80);
						lseq[gi]++;
						bufs[b][2] = (unsigned char) ((lseq[gi] >> 8) & 0xff);
						bufs[b][3] = (unsigned char) (lseq[gi] & 0xff);
						out_iov[nsend].iov_base = bufs[b];
						out_iov[nsend].iov_len = in_m[b].msg_len;
						memset(&out_m[nsend], 0, sizeof(out_m[nsend]));
						out_m[nsend].msg_hdr.msg_iov = &out_iov[nsend];
						out_m[nsend].msg_hdr.msg_iovlen = 1;
						out_m[nsend].msg_hdr.msg_name = &g_peer_addr[partner];
						out_m[nsend].msg_hdr.msg_namelen = sizeof(g_peer_addr[partner]);
						nsend++;
					}
					if (got > 0) {
						la->rx += (unsigned long long) got;
						if (nsend > 0) {
							int sent;
							la->sendmmsg_calls++;
							sent = sendmmsg(fd, out_m, (unsigned int) nsend, MSG_DONTWAIT);
							if (sent > 0) la->tx += (unsigned long long) sent;
							if (sent < nsend) la->tx_err += (unsigned long long) (nsend - (sent > 0 ? sent : 0));
						}
					}
				}
			}
		}
	}
	free(evs);
	free(lseq);
	(void) seq;
	return NULL;
}

static int peer_run(int start, int count)
{
	struct pollfd *pfds = calloc((size_t) count, sizeof(*pfds));
	unsigned long long *sseq = calloc((size_t) count, sizeof(*sseq));
	double *next_send = calloc((size_t) count, sizeof(*next_send));
	unsigned char pkt[172];
	double period = 1.0 / (double) g_cfg.pps;
	double samples = 8000.0 / (double) g_cfg.pps;
	int i;
	double t0, next_tick;
	unsigned char rbuf[2048];
	if (!pfds || !sseq || !next_send) return 1;
	memset(pkt, 0x5a, sizeof(pkt));
	pkt[0] = 0x80; pkt[1] = 0x00;
	for (i = 0; i < count; i++) {
		int gi = start + i;
		int fl = fcntl(g_peer_fd[gi], F_GETFL, 0);
		if (fl >= 0) fcntl(g_peer_fd[gi], F_SETFL, fl | O_NONBLOCK);
		pfds[i].fd = g_peer_fd[gi];
		pfds[i].events = POLLIN;
	}
	while (!atomic_load_explicit(&g_sh->go, memory_order_acquire) &&
		   !atomic_load_explicit(&g_sh->quit, memory_order_acquire)) usleep(1000);
	t0 = mono_sec();
	for (i = 0; i < count; i++) next_send[i] = t0 + (period * (double) i) / (double) (count ? count : 1);
	next_tick = t0;
	while (!atomic_load_explicit(&g_sh->quit, memory_order_acquire)) {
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
				int gi = start + i;
				if (!(pfds[i].revents & (POLLIN | POLLERR))) continue;
				for (;;) {
					ssize_t n = recv(pfds[i].fd, rbuf, sizeof(rbuf), 0);
					if (n <= 0) break;
					if (n >= 20 && (rbuf[0] & 0xc0) == 0x80) {
						uint64_t tsent = 0;
						uint64_t nsent;
						double nowd = mono_sec();
						memcpy(&tsent, rbuf + 12, 8);
						nsent = (uint64_t) (nowd * 1e9);
						if (nsent > tsent && nsent - tsent < 1000000000ULL) {
							unsigned long long dus = (nsent - tsent) / 1000ULL;
							unsigned long long b = 0;
							while (dus > 1ULL && b < 63) { dus >>= 1; b++; }
							atomic_fetch_add_explicit(&g_sh->lat_buckets[b], 1, memory_order_relaxed);
							atomic_fetch_add_explicit(&g_sh->lat_samples, 1, memory_order_relaxed);
						} else if (nsent > tsent) {
							atomic_fetch_add_explicit(&g_sh->lat_clipped, 1, memory_order_relaxed);
						}
						atomic_fetch_add_explicit(&g_sh->rx_total, 1, memory_order_relaxed);
					} else if (n >= 12 && (rbuf[0] & 0xc0) == 0x80) {
						atomic_fetch_add_explicit(&g_sh->rx_total, 1, memory_order_relaxed);
					} else {
						atomic_fetch_add_explicit(&g_sh->rx_bad, 1, memory_order_relaxed);
					}
					(void) gi;
				}
			}
		}
		now = mono_sec();
		if (now >= next_tick) {
			next_tick += 0.001;
			if (next_tick < now) next_tick = now + 0.001;
			if (!atomic_load_explicit(&g_sh->stop_tx, memory_order_acquire)) {
				for (i = 0; i < count; i++) {
					int gi = start + i;
					if (now >= next_send[i]) {
						struct sockaddr_in dst;
						unsigned char p[172];
						uint16_t s16 = htons((uint16_t) (sseq[i] & 0xffff));
						uint32_t ts32 = htonl((uint32_t) (sseq[i] * (uint32_t) samples));
						uint64_t tsend = (uint64_t) (now * 1e9);
						memcpy(p, pkt, sizeof(p));
						memcpy(p + 2, &s16, 2);
						memcpy(p + 4, &ts32, 4);
						memcpy(p + 12, &tsend, 8);
						memset(&dst, 0, sizeof(dst));
						dst.sin_family = AF_INET;
						dst.sin_addr.s_addr = htonl(0x7f000001);
						dst.sin_port = htons((uint16_t) (g_cfg.base_fs + gi));
						if (sendto(g_peer_fd[gi], p, sizeof(p), 0,
								   (struct sockaddr *) &dst, sizeof(dst)) == (ssize_t) sizeof(p)) {
							atomic_fetch_add_explicit(&g_sh->tx_total, 1, memory_order_relaxed);
						} else {
							atomic_fetch_add_explicit(&g_sh->tx_errors, 1, memory_order_relaxed);
						}
						sseq[i]++;
						next_send[i] += period;
						if (next_send[i] < now) next_send[i] = now + period;
					}
				}
			}
		}
	}
	free(pfds); free(sseq); free(next_send);
	return 0;
}

int main(int argc, char **argv)
{
	int i, l, workers;
	pthread_t tids[MAX_LANES];
	lane_arg_t args[MAX_LANES];
	pid_t pids[64];
	double cpu0, cpu1, wall;
	unsigned long long tx0, rx0, tx1, rx1, bad;
	int peer_forked = 0;
	double la0 = 0.0, la1 = 0.0;
	double la[1];

	memset(&g_cfg, 0, sizeof(g_cfg));
	g_cfg.mode = 0; g_cfg.legs = 1000; g_cfg.lanes = 1; g_cfg.batch = 16;
	g_cfg.pps = 50; g_cfg.seconds = 2; g_cfg.warmup = 1;
	g_cfg.base_fs = 30000; g_cfg.base_peer = 40000; g_cfg.maxevents = 1024;
	for (i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
		if (!strcmp(a, "--mode") && v) { g_cfg.mode = !strcmp(v, "mmsg") ? 1 : 0; i++; }
		else if (!strcmp(a, "--legs") && v) { g_cfg.legs = atoi(v); i++; }
		else if (!strcmp(a, "--lanes") && v) { g_cfg.lanes = atoi(v); i++; }
		else if (!strcmp(a, "--batch") && v) { g_cfg.batch = atoi(v); i++; }
		else if (!strcmp(a, "--pps") && v) { g_cfg.pps = atoi(v); i++; }
		else if (!strcmp(a, "--seconds") && v) { g_cfg.seconds = atoi(v); i++; }
		else if (!strcmp(a, "--warmup") && v) { g_cfg.warmup = atoi(v); i++; }
		else if (!strcmp(a, "--base-fs") && v) { g_cfg.base_fs = atoi(v); i++; }
		else if (!strcmp(a, "--base-peer") && v) { g_cfg.base_peer = atoi(v); i++; }
		else { fprintf(stderr, "unknown arg %s\n", a); return 2; }
	}
	if (g_cfg.legs < 2 || g_cfg.legs > MAX_LEGS || (g_cfg.legs & 1) ||
		g_cfg.lanes < 1 || g_cfg.lanes > MAX_LANES || g_cfg.batch < 1 || g_cfg.batch > MAX_BATCH ||
		g_cfg.pps < 1 || g_cfg.seconds < 1) {
		fprintf(stderr, "invalid args\n"); return 2;
	}
	g_sh = mmap(NULL, sizeof(*g_sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (g_sh == MAP_FAILED) { perror("mmap"); return 1; }
	memset(g_sh, 0, sizeof(*g_sh));
	for (i = 0; i < g_cfg.legs; i++) {
		g_fs_fd[i] = bind_udp(g_cfg.base_fs + i);
		if (g_fs_fd[i] < 0) { fprintf(stderr, "bind fs %d failed\n", g_cfg.base_fs + i); return 1; }
		/* peer socket is used by forked workers; bind in parent so children inherit */
		int pfd = bind_udp(g_cfg.base_peer + i);
		if (pfd < 0) { fprintf(stderr, "bind peer %d failed\n", g_cfg.base_peer + i); return 1; }
		g_peer_fd[i] = pfd;
		memset(&g_peer_addr[i], 0, sizeof(g_peer_addr[i]));
		g_peer_addr[i].sin_family = AF_INET;
		g_peer_addr[i].sin_addr.s_addr = htonl(0x7f000001);
		g_peer_addr[i].sin_port = htons((uint16_t) (g_cfg.base_peer + i));
	}
	workers = (g_cfg.legs + 999) / 1000;
	if (workers < 1) workers = 1;
	if (workers > 32) workers = 32;
	for (i = 0; i < workers; i++) {
		int s0 = (int) ((long) g_cfg.legs * i / workers);
		int s1 = (int) ((long) g_cfg.legs * (i + 1) / workers);
		pid_t pid = fork();
		if (pid == 0) { _exit(peer_run(s0, s1 - s0)); }
		if (pid < 0) { perror("fork"); return 1; }
		pids[peer_forked++] = pid;
	}
	for (i = 0; i < g_cfg.legs; i++) { close(g_peer_fd[i]); g_peer_fd[i] = -1; }
	for (l = 0; l < g_cfg.lanes; l++) {
		args[l].idx = l;
		args[l].start = (int) ((long) g_cfg.legs * l / g_cfg.lanes);
		args[l].count = (int) ((long) g_cfg.legs * (l + 1) / g_cfg.lanes) - args[l].start;
		memset(&args[l].rx, 0, sizeof(args[l].rx));
		args[l].tx = args[l].events = args[l].polls = 0;
		args[l].recvmmsg_calls = args[l].batches_gt1 = args[l].stale = 0;
		pthread_create(&tids[l], NULL, lane_main, &args[l]);
	}
	usleep(200000);
	if (getloadavg(la, 1) > 0) la0 = la[0];
	atomic_store_explicit(&g_sh->go, 1, memory_order_release);
	if (g_cfg.warmup > 0) usleep((useconds_t) g_cfg.warmup * 1000000);
	cpu0 = cpu_sec();
	tx0 = atomic_load_explicit(&g_sh->tx_total, memory_order_relaxed);
	rx0 = atomic_load_explicit(&g_sh->rx_total, memory_order_relaxed);
	unsigned long long lb0[64], lb1[64];
	for (i = 0; i < 64; i++) lb0[i] = atomic_load_explicit(&g_sh->lat_buckets[i], memory_order_relaxed);
	usleep((useconds_t) g_cfg.seconds * 1000000);
	for (i = 0; i < 64; i++) lb1[i] = atomic_load_explicit(&g_sh->lat_buckets[i], memory_order_relaxed);
	cpu1 = cpu_sec();
	wall = (double) g_cfg.seconds;
	tx1 = atomic_load_explicit(&g_sh->tx_total, memory_order_relaxed);
	rx1 = atomic_load_explicit(&g_sh->rx_total, memory_order_relaxed);
	bad = atomic_load_explicit(&g_sh->rx_bad, memory_order_relaxed);
	atomic_store_explicit(&g_sh->stop_tx, 1, memory_order_release);
	usleep(100000);
	atomic_store_explicit(&g_sh->quit, 1, memory_order_release);
	for (l = 0; l < g_cfg.lanes; l++) pthread_join(tids[l], NULL);
	for (i = 0; i < peer_forked; i++) waitpid(pids[i], NULL, 0);
	if (getloadavg(la, 1) > 0) la1 = la[0];
	{
		unsigned long long dtx = tx1 - tx0, drx = rx1 - rx0;
		double c = cpu1 - cpu0;
		unsigned long long events = 0, polls = 0, rmm = 0, smm = 0, bgt = 0, ltxerr = 0;
		unsigned long long lclip;
		for (l = 0; l < g_cfg.lanes; l++) {
			events += args[l].events; polls += args[l].polls;
			rmm += args[l].recvmmsg_calls; smm += args[l].sendmmsg_calls;
			bgt += args[l].batches_gt1; ltxerr += args[l].tx_err;
		}
		lclip = atomic_load_explicit(&g_sh->lat_clipped, memory_order_relaxed);
		unsigned long long ltot = 0, p50 = 0, p99 = 0, cum = 0;
		int pb = 0, b50 = 0, b99 = 0;
		for (i = 0; i < 64; i++) {
			unsigned long long d = lb1[i] - lb0[i];
			ltot += d;
		}
		for (i = 0; i < 64; i++) {
			unsigned long long d = lb1[i] - lb0[i];
			cum += d;
			if (!b50 && cum * 100 >= ltot * 50) { b50 = i; p50 = 1ULL << i; }
			if (!b99 && cum * 100 >= ltot * 99) { b99 = i; p99 = 1ULL << i; }
		}
		(void) pb;
		printf("{\"mode\":\"%s\",\"legs\":%d,\"lanes\":%d,\"batch\":%d,\"pps_per_fd\":%d,\"seconds\":%d,"
			   "\"offered_pps\":%d,\"tx\":%llu,\"rx\":%llu,\"rx_bad\":%llu,"
			   "\"tx_pps_actual\":%.1f,\"rx_pps_actual\":%.1f,\"cpu_s\":%.4f,\"cores\":%.3f,"
			   "\"cpu_us_pkt\":%.4f,\"cpu_us_per_offered_pkt\":%.4f,"
			   "\"events_cumulative\":%llu,\"polls_cumulative\":%llu,\"recvmmsg_calls_cumulative\":%llu,"
			   "\"sendmmsg_calls_cumulative\":%llu,\"batches_gt1_cumulative\":%llu,"
			   "\"lat_samples\":%llu,\"lat_clipped_over_1s\":%llu,"
			   "\"p50_lower_bound_bucket_us\":%llu,\"p99_lower_bound_bucket_us\":%llu,"
			   "\"tx_errors\":%llu,"
			   "\"loadavg_start\":%.2f,\"loadavg_end\":%.2f}\n",
			   g_cfg.mode ? "mmsg" : "epoll", g_cfg.legs, g_cfg.lanes, g_cfg.batch, g_cfg.pps,
			   g_cfg.seconds, g_cfg.legs * g_cfg.pps, dtx, drx, bad,
			   (double) dtx / wall, (double) drx / wall, c, c / wall,
			   drx ? c * 1e6 / (double) drx : 0.0,
			   ((double) g_cfg.legs * g_cfg.pps > 0.0) ? c * 1e6 / ((double) g_cfg.legs * g_cfg.pps * wall) : 0.0,
			   events, polls, rmm, smm, bgt, ltot, lclip, p50, p99, ltxerr + atomic_load_explicit(&g_sh->tx_errors, memory_order_relaxed), la0, la1);
	}
	fflush(stdout);
	_exit(0);
	return 0;
}
