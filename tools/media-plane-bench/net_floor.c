/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2026, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * net_floor.c -- Linux/macOS UDP loopback CPU floor calibrator for Stage 0.
 * Modes:
 *   recv        single-thread tight recv() loop, unthrottled sender flood
 *   relay       single-thread recv()+sendto() loop, unthrottled sender flood
 *   recvmmsg    Linux: recvmmsg() + sendmmsg() batched loop (single socket)
 *   epoll-recv  Linux: N sockets, epoll_wait + one recvfrom per ready fd at pps
 *   epoll-relay Linux: N sockets, epoll_wait + recvfrom + sendto at pps
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/mman.h>
#endif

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

static int bind_udp(uint16_t port, int rcvbuf)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a;
	if (fd < 0) {
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(0x7f000001);
	a.sin_port = htons(port);
	if (bind(fd, (struct sockaddr *) &a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int run_flood(const char *mode, int n, int port)
{
	int fd = bind_udp((uint16_t) port, 1 << 20);
	int out_fd = -1;
	struct sockaddr_in d;
	pid_t pid;
	unsigned char buf[2048];
	long long cnt = 0;
	double c0, t0;
	pid_t st;
	if (fd < 0) {
		perror("bind");
		return 1;
	}
	{
		struct timeval tv = { 0, 200000 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	}
	if (!strcmp(mode, "relay")) {
		out_fd = socket(AF_INET, SOCK_DGRAM, 0);
		memset(&d, 0, sizeof(d));
		d.sin_family = AF_INET;
		d.sin_addr.s_addr = htonl(0x7f000001);
		d.sin_port = htons((uint16_t) (port + 1000));
	}
	pid = fork();
	if (pid == 0) {
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		unsigned char pkt[172];
		struct sockaddr_in dst;
		int i;
		memset(pkt, 0x5a, sizeof(pkt));
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_addr.s_addr = htonl(0x7f000001);
		dst.sin_port = htons((uint16_t) port);
		for (i = 0; i < n; i++) {
			(void) sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *) &dst, sizeof(dst));
		}
		_exit(0);
	}
	t0 = mono_sec();
	c0 = cpu_sec();
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), 0);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		cnt++;
		if (out_fd >= 0) {
			(void) sendto(out_fd, buf, (size_t) r, 0, (struct sockaddr *) &d, sizeof(d));
		}
	}
	{
		double c1 = cpu_sec();
		double wall = mono_sec() - t0;
		waitpid(pid, &st, 0);
		printf("{\"mode\":\"%s\",\"sent_target\":%d,\"recv\":%lld,\"wall_s\":%.4f,"
			   "\"cpu_s\":%.4f,\"cpu_us_pkt\":%.4f}\n",
			   mode, n, cnt, wall, c1 - c0, cnt ? (c1 - c0) * 1e6 / (double) cnt : 0.0);
	}
	close(fd);
	if (out_fd >= 0) {
		close(out_fd);
	}
	return 0;
}

#if defined(__linux__)
static int run_recvmmsg(int n, int port)
{
	int fd = bind_udp((uint16_t) port, 1 << 20);
	int out_fd = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in d;
	pid_t pid, st;
	struct mmsghdr in_msgs[32];
	struct mmsghdr out_msgs[32];
	struct iovec in_iov[32];
	struct iovec out_iov[32];
	unsigned char bufs[32][2048];
	long long cnt = 0;
	double c0, t0;
	int i;
	if (fd < 0) {
		perror("bind");
		return 1;
	}
	{
		struct timeval tv = { 0, 200000 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	}
	memset(&d, 0, sizeof(d));
	d.sin_family = AF_INET;
	d.sin_addr.s_addr = htonl(0x7f000001);
	d.sin_port = htons((uint16_t) (port + 1000));
	for (i = 0; i < 32; i++) {
		memset(&in_msgs[i], 0, sizeof(in_msgs[i]));
		memset(&out_msgs[i], 0, sizeof(out_msgs[i]));
		in_iov[i].iov_base = bufs[i];
		in_iov[i].iov_len = sizeof(bufs[i]);
		in_msgs[i].msg_hdr.msg_iov = &in_iov[i];
		in_msgs[i].msg_hdr.msg_iovlen = 1;
	}
	pid = fork();
	if (pid == 0) {
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		unsigned char pkt[172];
		struct sockaddr_in dst;
		int j;
		memset(pkt, 0x5a, sizeof(pkt));
		memset(&dst, 0, sizeof(dst));
		dst.sin_family = AF_INET;
		dst.sin_addr.s_addr = htonl(0x7f000001);
		dst.sin_port = htons((uint16_t) port);
		for (j = 0; j < n; j++) {
			(void) sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *) &dst, sizeof(dst));
		}
		_exit(0);
	}
	t0 = mono_sec();
	c0 = cpu_sec();
	for (;;) {
		int got = recvmmsg(fd, in_msgs, 32, 0, NULL);
		if (got < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		for (i = 0; i < got; i++) {
			out_iov[i].iov_base = in_iov[i].iov_base;
			out_iov[i].iov_len = in_msgs[i].msg_len;
			memset(&out_msgs[i].msg_hdr, 0, sizeof(out_msgs[i].msg_hdr));
			out_msgs[i].msg_hdr.msg_iov = &out_iov[i];
			out_msgs[i].msg_hdr.msg_iovlen = 1;
			out_msgs[i].msg_hdr.msg_name = &d;
			out_msgs[i].msg_hdr.msg_namelen = sizeof(d);
		}
		(void) sendmmsg(out_fd, out_msgs, (unsigned int) got, 0);
		cnt += got;
	}
	{
		double c1 = cpu_sec();
		double wall = mono_sec() - t0;
		waitpid(pid, &st, 0);
		printf("{\"mode\":\"recvmmsg\",\"sent_target\":%d,\"recv\":%lld,\"wall_s\":%.4f,"
			   "\"cpu_s\":%.4f,\"cpu_us_pkt\":%.4f}\n",
			   n, cnt, wall, c1 - c0, cnt ? (c1 - c0) * 1e6 / (double) cnt : 0.0);
	}
	close(fd);
	close(out_fd);
	return 0;
}

typedef struct {
	volatile int go;
	volatile int stop;
	unsigned long long sent;
} shm_t;

static int run_epoll(const char *mode, int nfds, int base_port, int pps, int seconds)
{
	shm_t *sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int *fds;
	int epfd;
	int sink_fd = -1;
	struct sockaddr_in sink_addr;
	struct epoll_event evs[1024];
	struct pollfd *unused = NULL;
	pid_t pid, st;
	double c0, t0;
	long long cnt = 0;
	int i;
	(void) unused;
	if (sh == MAP_FAILED) {
		return 1;
	}
	memset(sh, 0, sizeof(*sh));
	fds = calloc((size_t) nfds, sizeof(*fds));
	if (!fds) {
		return 1;
	}
	for (i = 0; i < nfds; i++) {
		fds[i] = bind_udp((uint16_t) (base_port + i), 1 << 16);
		if (fds[i] < 0) {
			fprintf(stderr, "net_floor: bind %d failed: %s\n", base_port + i, strerror(errno));
			return 1;
		}
	}
	if (!strcmp(mode, "epoll-relay")) {
		sink_fd = socket(AF_INET, SOCK_DGRAM, 0);
		memset(&sink_addr, 0, sizeof(sink_addr));
		sink_addr.sin_family = AF_INET;
		sink_addr.sin_addr.s_addr = htonl(0x7f000001);
		sink_addr.sin_port = htons((uint16_t) (base_port + nfds));
		(void) bind(sink_fd, (struct sockaddr *) &sink_addr, sizeof(sink_addr));
	}
	pid = fork();
	if (pid == 0) {
		int s = socket(AF_INET, SOCK_DGRAM, 0);
		unsigned char pkt[172];
		struct timespec ts;
		double period = 1.0 / (double) (pps > 0 ? pps : 50);
		double t0c, next_tick;
		double *next = calloc((size_t) nfds, sizeof(*next));
		memset(pkt, 0x5a, sizeof(pkt));
		while (!__atomic_load_n(&sh->go, __ATOMIC_ACQUIRE) && !__atomic_load_n(&sh->stop, __ATOMIC_ACQUIRE)) {
			usleep(1000);
		}
		t0c = mono_sec();
		for (i = 0; i < nfds; i++) {
			next[i] = t0c + (period * (double) i) / (double) (nfds ? nfds : 1);
		}
		next_tick = t0c;
		while (!__atomic_load_n(&sh->stop, __ATOMIC_ACQUIRE)) {
			double now = mono_sec();
			if (now >= next_tick) {
				next_tick += 0.001;
				if (next_tick < now) {
					next_tick = now + 0.001;
				}
				for (i = 0; i < nfds; i++) {
					if (now >= next[i]) {
						struct sockaddr_in dst;
						memset(&dst, 0, sizeof(dst));
						dst.sin_family = AF_INET;
						dst.sin_addr.s_addr = htonl(0x7f000001);
						dst.sin_port = htons((uint16_t) (base_port + i));
						if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *) &dst, sizeof(dst)) > 0) {
							__atomic_fetch_add(&sh->sent, 1, __ATOMIC_RELAXED);
						}
						next[i] += period;
						if (next[i] < now) {
							next[i] = now + period;
						}
					}
				}
			}
			ts.tv_sec = 0;
			ts.tv_nsec = 500000;
			nanosleep(&ts, NULL);
		}
		_exit(0);
	}
	epfd = epoll_create1(0);
	for (i = 0; i < nfds; i++) {
		struct epoll_event ev;
		memset(&ev, 0, sizeof(ev));
		ev.events = EPOLLIN;
		ev.data.u32 = (uint32_t) i;
		epoll_ctl(epfd, EPOLL_CTL_ADD, fds[i], &ev);
	}
	__atomic_store_n(&sh->go, 1, __ATOMIC_RELEASE);
	t0 = mono_sec();
	c0 = cpu_sec();
	while (mono_sec() - t0 < (double) seconds) {
		int nr = epoll_wait(epfd, evs, 1024, 10);
		int j;
		for (j = 0; j < nr; j++) {
			unsigned char buf[2048];
			uint32_t idx = evs[j].data.u32;
			ssize_t r = recv(fds[idx], buf, sizeof(buf), MSG_DONTWAIT);
			if (r > 0) {
				cnt++;
				if (sink_fd >= 0) {
					(void) sendto(sink_fd, buf, (size_t) r, MSG_DONTWAIT,
								  (struct sockaddr *) &sink_addr, sizeof(sink_addr));
				}
			}
		}
	}
	{
		double c1 = cpu_sec();
		double wall = mono_sec() - t0;
		__atomic_store_n(&sh->stop, 1, __ATOMIC_RELEASE);
		waitpid(pid, &st, 0);
		printf("{\"mode\":\"%s\",\"fds\":%d,\"pps_per_fd\":%d,\"seconds\":%d,"
			   "\"sent\":%llu,\"recv\":%lld,\"wall_s\":%.4f,\"cpu_s\":%.4f,"
			   "\"cpu_us_pkt\":%.4f,\"actual_pps\":%.1f}\n",
			   mode, nfds, pps, seconds, __atomic_load_n(&sh->sent, __ATOMIC_RELAXED),
			   cnt, wall, c1 - c0, cnt ? (c1 - c0) * 1e6 / (double) cnt : 0.0,
			   wall > 0.0 ? (double) cnt / wall : 0.0);
	}
	close(epfd);
	if (sink_fd >= 0) close(sink_fd);
	for (i = 0; i < nfds; i++) close(fds[i]);
	free(fds);
	return 0;
}
#endif

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "recv";
	int count = argc > 2 ? atoi(argv[2]) : 100000;
	int port = argc > 3 ? atoi(argv[3]) : 45601;
	int pps = argc > 4 ? atoi(argv[4]) : 50;
	int seconds = argc > 5 ? atoi(argv[5]) : 2;

	if (!strcmp(mode, "recv") || !strcmp(mode, "relay")) {
		return run_flood(mode, count, port);
	}
#if defined(__linux__)
	if (!strcmp(mode, "recvmmsg")) {
		return run_recvmmsg(count, port);
	}
	if (!strcmp(mode, "epoll-recv") || !strcmp(mode, "epoll-relay")) {
		return run_epoll(mode, count, port, pps, seconds);
	}
#else
	fprintf(stderr, "net_floor: mode %s is Linux-only\n", mode);
	return 2;
#endif
	(void) pps;
	(void) seconds;
	fprintf(stderr, "unknown mode %s\n", mode);
	return 2;
}
