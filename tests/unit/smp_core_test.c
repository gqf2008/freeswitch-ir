#include <switch.h>
#include "private/switch_media_plane_pvt.h"
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <sched.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

typedef struct { void *leg; _Atomic int stop; int calls; } snap_race_t;
static void *snap_race_thread(void *arg)
{
	snap_race_t *a = arg;
	switch_rtp_media_plane_snapshot_t snap;
	while (!atomic_load(&a->stop)) {
		if (switch_media_plane_leg_snapshot(a->leg, &snap) == SWITCH_STATUS_SUCCESS) a->calls++;
		sched_yield();
	}
	return NULL;
}

typedef struct { smp_mpsc_ring_t *r; int base; int count; } prod_arg_t;
typedef struct { smp_rtcp_ring_t *r; int count; int *failed; } rtcp_ring_arg_t;
static void *rtcp_ring_prod(void *arg)
{
	rtcp_ring_arg_t *a = arg;
	smp_rtcp_event_t ev;
	int i;
	for (i = 0; i < a->count; i++) {
		memset(&ev, 0, sizeof(ev));
		ev.len = (uint32_t) i;
		ev.fresh = 1;
		while (!smp_rtcp_ring_push(a->r, &ev)) sched_yield();
	}
	return NULL;
}
static void *rtcp_ring_cons(void *arg)
{
	rtcp_ring_arg_t *a = arg;
	smp_rtcp_event_t ev;
	int i;
	for (i = 0; i < a->count; i++) {
		while (!smp_rtcp_ring_pop(a->r, &ev)) sched_yield();
		if (ev.len != (uint32_t) i || ev.fresh != 1) {
			__atomic_store_n(a->failed, 1, __ATOMIC_RELEASE);
			break;
		}
	}
	return NULL;
}
static void *producer(void *arg)
{
	prod_arg_t *p = arg;
	int done = 0;
	while (done < p->count) {
		smp_cmd_t c;
		memset(&c, 0, sizeof(c));
		c.type = SMP_CMD_PAIR_ADD;
		c.seq = (uint64_t) (p->base + done);
		if (smp_mpsc_push(p->r, &c)) done++;
	}
	return NULL;
}

int main(void)
{
	smp_wake_t *w;
	smp_completion_t *c;
	smp_rtcp_ring_t rr;
	smp_rtcp_event_t ev;
	smp_leg_t *leg;
	smp_snapshot_t snap, out;
	smp_slot_entry_t entry;
	uint64_t tok;
	uint32_t faults = 0;

	w = smp_wake_create();
	CHECK(w != NULL);
	smp_wake_signal(w, SMP_PENDING_BREAK | SMP_PENDING_RTCP_EVENT, SMP_FAULT_RTCP_OVERFLOW);
	CHECK(smp_wake_consume(w, &faults) == (SMP_PENDING_BREAK | SMP_PENDING_RTCP_EVENT));
	CHECK(faults == SMP_FAULT_RTCP_OVERFLOW);
	CHECK(smp_wake_consume(w, &faults) == 0);
	smp_wake_release(w);

	{
		smp_mpsc_ring_t ring;
		pthread_t th[4];
		prod_arg_t pa[4];
		int seen[4096];
		int i, total = 0;
		CHECK(smp_mpsc_init(&ring, 256) == SWITCH_STATUS_SUCCESS);
		memset(seen, 0, sizeof(seen));
		for (i = 0; i < 4; i++) {
			pa[i].r = &ring; pa[i].base = i * 1000; pa[i].count = 1000;
			pthread_create(&th[i], NULL, producer, &pa[i]);
		}
		while (total < 4000) {
			smp_cmd_t outcmd;
			if (smp_mpsc_pop(&ring, &outcmd)) {
				CHECK(outcmd.seq < 4000);
				CHECK(!seen[outcmd.seq]);
				seen[outcmd.seq] = 1;
				total++;
			}
		}
		for (i = 0; i < 4; i++) pthread_join(th[i], NULL);
		CHECK(total == 4000);
		smp_mpsc_destroy(&ring);
	}

	c = smp_completion_create(NULL, 7);
	CHECK(c != NULL);
	CHECK(smp_completion_enqueue(c));
	CHECK(smp_completion_try_run(c));
	CHECK(!smp_completion_cancel(c));
	smp_completion_finish(c, 42, 0);
	CHECK(atomic_load(&c->state) == SMP_COMP_DONE);
	CHECK(atomic_load(&c->result) == 42);
	smp_completion_release(c); /* producer ref */
	c = smp_completion_create(NULL, 8);
	CHECK(smp_completion_enqueue(c));
	CHECK(smp_completion_cancel(c)); /* releases lane ref */
	CHECK(!smp_completion_try_run(c));
	CHECK(atomic_load(&c->state) == SMP_COMP_CANCELLED);
	smp_completion_release(c); /* producer ref */

	CHECK(smp_rtcp_ring_init(&rr, 4) == SWITCH_STATUS_SUCCESS);
	memset(&ev, 0, sizeof(ev));
	ev.len = 10; ev.fresh = 1;
	{
		int i;
		for (i = 0; i < 4; i++) { ev.len = (uint32_t)(10 + i); CHECK(smp_rtcp_ring_push(&rr, &ev)); }
		CHECK(!smp_rtcp_ring_push(&rr, &ev));
		for (i = 0; i < 4; i++) { CHECK(smp_rtcp_ring_pop(&rr, &ev)); CHECK(ev.len == (uint32_t)(10 + i)); }
		CHECK(!smp_rtcp_ring_pop(&rr, &ev));
	}
	smp_rtcp_ring_destroy(&rr);
	CHECK(smp_rtcp_ring_init(&rr, 5) == SWITCH_STATUS_SUCCESS);
	ev.len = 21; ev.fresh = 1;
	{
		int i;
		for (i = 0; i < 5; i++) { ev.len = (uint32_t)(20 + i); CHECK(smp_rtcp_ring_push(&rr, &ev)); }
		CHECK(!smp_rtcp_ring_push(&rr, &ev));
		for (i = 0; i < 5; i++) { CHECK(smp_rtcp_ring_pop(&rr, &ev)); CHECK(ev.len == (uint32_t)(20 + i)); }
		CHECK(!smp_rtcp_ring_pop(&rr, &ev));
	}
	smp_rtcp_ring_destroy(&rr);
	{
		pthread_t pt, ct;
		rtcp_ring_arg_t pa = { &rr, 5000, NULL };
		rtcp_ring_arg_t ca = { &rr, 5000, NULL };
		int failed = 0;
		CHECK(smp_rtcp_ring_init(&rr, 5) == SWITCH_STATUS_SUCCESS);
		pa.failed = &failed;
		ca.failed = &failed;
		CHECK(pthread_create(&pt, NULL, rtcp_ring_prod, &pa) == 0);
		CHECK(pthread_create(&ct, NULL, rtcp_ring_cons, &ca) == 0);
		pthread_join(pt, NULL);
		pthread_join(ct, NULL);
		CHECK(!failed);
		smp_rtcp_ring_destroy(&rr);
	}

	leg = smp_leg_create(-1, 1, 4);
	CHECK(leg != NULL);
	atomic_store(&leg->snap.ssrc, 0x12345678u);
	atomic_store(&leg->snap.outbound_packets, 99);
	smp_snapshot_write_begin(&leg->snap);
	atomic_store_explicit(&leg->snap.outbound_packets, 100, memory_order_relaxed);
	smp_snapshot_write_end(&leg->snap);
	memset(&out, 0, sizeof(out));
	CHECK(smp_snapshot_read(&leg->snap, &out));
	CHECK(atomic_load(&out.outbound_packets) == 100);
	CHECK(atomic_load(&out.ssrc) == 0x12345678u);
	smp_leg_release(leg);

	memset(&entry, 0, sizeof(entry));
	atomic_init(&entry.state, SMP_SLOT_ACTIVE);
	atomic_init(&entry.role, SMP_ROLE_RTP_INOUT);
	atomic_init(&entry.generation, 7);
	atomic_init(&entry.registered_fd, 12);
	tok = SMP_TOKEN_MAKE(9, SMP_ROLE_RTP_INOUT, 7);
	CHECK(SMP_TOKEN_SLOT(tok) == 9);
	CHECK(SMP_TOKEN_ROLE(tok) == SMP_ROLE_RTP_INOUT);
	CHECK(SMP_TOKEN_GEN(tok) == 7);
	CHECK(smp_token_valid(&entry, 9, SMP_ROLE_RTP_INOUT, 7, 12));
	CHECK(!smp_token_valid(&entry, 9, SMP_ROLE_RTCP_INPUT, 7, 12));
	CHECK(!smp_token_valid(&entry, 9, SMP_ROLE_RTP_INOUT, 8, 12));
	CHECK(!smp_token_valid(&entry, 9, SMP_ROLE_RTP_INOUT, 7, 13));


	{
		smp_lane_t lane;
		smp_leg_t *a, *b;
		int fs_a, fs_b, pa, pb;
		struct sockaddr_in addr, from;
		socklen_t flen;
		unsigned char pkt[172], rbuf[172];
		ssize_t n;
		CHECK(smp_lane_init(&lane, 0, 256) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		{
			struct sockaddr_in fsa_addr, fsb_addr, pa_addr, pb_addr;
			socklen_t l = sizeof(addr);
			CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
			a = smp_leg_create(fs_a, 1, 4);
			b = smp_leg_create(fs_b, 1, 4);
			CHECK(a && b);
			smp_leg_configure(a, (struct sockaddr *) &pa_addr, sizeof(pa_addr), NULL, 0,
							  0x11111111u, 100, 0, 0, 160);
			smp_leg_configure(b, (struct sockaddr *) &pb_addr, sizeof(pb_addr), NULL, 0,
							  0x22222222u, 200, 0, 0, 160);
			CHECK(smp_lane_add_pair(&lane, a, b) == SWITCH_STATUS_SUCCESS);
			CHECK(smp_lane_start(&lane) == SWITCH_STATUS_SUCCESS);
			memset(pkt, 0x55, sizeof(pkt));
			pkt[0] = 0x80; pkt[1] = 0;
			pkt[2] = 0; pkt[3] = 1;
			pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20; /* ts=800 */
			pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pb; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			flen = sizeof(from);
			n = recvfrom(pb, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(rbuf[0] == 0x80 && rbuf[1] == 0);
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 201);
			CHECK(((rbuf[4] << 24) | (rbuf[5] << 16) | (rbuf[6] << 8) | rbuf[7]) == 800);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x22222222u);
			CHECK(memcmp(rbuf + 12, pkt + 12, sizeof(pkt) - 12) == 0);
			/* reverse direction */
			memset(pkt, 0x66, sizeof(pkt)); pkt[0] = 0x80; pkt[1] = 0;
			CHECK(sendto(pb, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsb_addr, sizeof(fsb_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pa; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			n = recvfrom(pa, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 101);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x11111111u);
			{
				smp_snapshot_t out;
				int tries;
				int ok = 0;
				for (tries = 0; tries < 100 && !ok; tries++) {
					memset(&out, 0, sizeof(out));
					if (smp_snapshot_read(&a->snap, &out) &&
						atomic_load(&out.inbound_packets) == 1 &&
						atomic_load(&out.outbound_packets) == 1 &&
						atomic_load(&out.last_activity_valid) == 1) ok = 1;
					else usleep(1000);
				}
				CHECK(ok);
			}
			smp_leg_release(a);
			smp_leg_release(b);
		}
		smp_lane_destroy(&lane);
		close(fs_a); close(fs_b); close(pa); close(pb);
	}

	{
		smp_lane_t lane;
		smp_leg_t *a, *b;
		int fs_a, fs_b, pa, pb;
		struct sockaddr_in addr, from;
		socklen_t flen;
		unsigned char pkt[172], rbuf[172];
		ssize_t n;
		CHECK(smp_lane_init(&lane, 0, 256) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		{
			struct sockaddr_in fsa_addr, fsb_addr, pa_addr, pb_addr;
			socklen_t l = sizeof(addr);
			CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
			a = smp_leg_create(fs_a, 1, 4);
			b = smp_leg_create(fs_b, 1, 4);
			CHECK(a && b);
			smp_leg_configure(a, (struct sockaddr *) &pa_addr, sizeof(pa_addr), NULL, 0,
							  0x11111111u, 100, 0, 0, 160);
			smp_leg_configure(b, (struct sockaddr *) &pb_addr, sizeof(pb_addr), NULL, 0,
							  0x22222222u, 200, 0, 0, 160);
			CHECK(smp_lane_add_pair(&lane, a, b) == SWITCH_STATUS_SUCCESS);
			CHECK(smp_lane_start(&lane) == SWITCH_STATUS_SUCCESS);
			memset(pkt, 0x55, sizeof(pkt));
			pkt[0] = 0x80; pkt[1] = 0;
			pkt[2] = 0; pkt[3] = 1;
			pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20; /* ts=800 */
			pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pb; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			flen = sizeof(from);
			n = recvfrom(pb, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(rbuf[0] == 0x80 && rbuf[1] == 0);
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 201);
			CHECK(((rbuf[4] << 24) | (rbuf[5] << 16) | (rbuf[6] << 8) | rbuf[7]) == 800);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x22222222u);
			CHECK(memcmp(rbuf + 12, pkt + 12, sizeof(pkt) - 12) == 0);
			/* reverse direction */
			memset(pkt, 0x66, sizeof(pkt)); pkt[0] = 0x80; pkt[1] = 0;
			CHECK(sendto(pb, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsb_addr, sizeof(fsb_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pa; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			n = recvfrom(pa, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 101);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x11111111u);
			{
				smp_snapshot_t out;
				memset(&out, 0, sizeof(out));
				CHECK(smp_snapshot_read(&a->snap, &out));
				CHECK(atomic_load(&out.inbound_packets) == 1);
				CHECK(atomic_load(&out.outbound_packets) == 1);
				CHECK(atomic_load(&out.last_activity_valid) == 1);
			}
			smp_leg_release(a);
			smp_leg_release(b);
		}
		smp_lane_destroy(&lane);
		close(fs_a); close(fs_b); close(pa); close(pb);
	}

	{
		smp_lane_t lane;
		smp_leg_t *a, *b;
		int fs_a, fs_b, pa, pb;
		struct sockaddr_in addr, from;
		socklen_t flen;
		unsigned char pkt[172], rbuf[172];
		ssize_t n;
		CHECK(smp_lane_init(&lane, 0, 256) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		{
			struct sockaddr_in fsa_addr, fsb_addr, pa_addr, pb_addr;
			socklen_t l = sizeof(addr);
			CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
			a = smp_leg_create(fs_a, 1, 4);
			b = smp_leg_create(fs_b, 1, 4);
			CHECK(a && b);
			smp_leg_configure(a, (struct sockaddr *) &pa_addr, sizeof(pa_addr), NULL, 0,
							  0x11111111u, 100, 0, 0, 160);
			smp_leg_configure(b, (struct sockaddr *) &pb_addr, sizeof(pb_addr), NULL, 0,
							  0x22222222u, 200, 0, 0, 160);
			CHECK(smp_lane_add_pair(&lane, a, b) == SWITCH_STATUS_SUCCESS);
			CHECK(smp_lane_start(&lane) == SWITCH_STATUS_SUCCESS);
			memset(pkt, 0x55, sizeof(pkt));
			pkt[0] = 0x80; pkt[1] = 0;
			pkt[2] = 0; pkt[3] = 1;
			pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20; /* ts=800 */
			pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pb; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			flen = sizeof(from);
			n = recvfrom(pb, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(rbuf[0] == 0x80 && rbuf[1] == 0);
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 201);
			CHECK(((rbuf[4] << 24) | (rbuf[5] << 16) | (rbuf[6] << 8) | rbuf[7]) == 800);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x22222222u);
			CHECK(memcmp(rbuf + 12, pkt + 12, sizeof(pkt) - 12) == 0);
			/* reverse direction */
			memset(pkt, 0x66, sizeof(pkt)); pkt[0] = 0x80; pkt[1] = 0;
			CHECK(sendto(pb, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsb_addr, sizeof(fsb_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pa; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			n = recvfrom(pa, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 101);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x11111111u);
			{
				smp_snapshot_t out;
				memset(&out, 0, sizeof(out));
				CHECK(smp_snapshot_read(&a->snap, &out));
				CHECK(atomic_load(&out.inbound_packets) == 1);
				CHECK(atomic_load(&out.outbound_packets) == 1);
				CHECK(atomic_load(&out.last_activity_valid) == 1);
			}
			smp_leg_release(a);
			smp_leg_release(b);
		}
		smp_lane_destroy(&lane);
		close(fs_a); close(fs_b); close(pa); close(pb);
	}

	{
		smp_lane_t lane;
		smp_leg_t *a, *b;
		int fs_a, fs_b, pa, pb;
		struct sockaddr_in addr, from;
		socklen_t flen;
		unsigned char pkt[172], rbuf[172];
		ssize_t n;
		CHECK(smp_lane_init(&lane, 0, 256) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		{
			struct sockaddr_in fsa_addr, fsb_addr, pa_addr, pb_addr;
			socklen_t l = sizeof(addr);
			CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0); l = sizeof(addr);
			CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
			a = smp_leg_create(fs_a, 1, 4);
			b = smp_leg_create(fs_b, 1, 4);
			CHECK(a && b);
			smp_leg_configure(a, (struct sockaddr *) &pa_addr, sizeof(pa_addr), NULL, 0,
							  0x11111111u, 100, 0, 0, 160);
			smp_leg_configure(b, (struct sockaddr *) &pb_addr, sizeof(pb_addr), NULL, 0,
							  0x22222222u, 200, 0, 0, 160);
			CHECK(smp_lane_add_pair(&lane, a, b) == SWITCH_STATUS_SUCCESS);
			CHECK(smp_lane_start(&lane) == SWITCH_STATUS_SUCCESS);
			memset(pkt, 0x55, sizeof(pkt));
			pkt[0] = 0x80; pkt[1] = 0;
			pkt[2] = 0; pkt[3] = 1;
			pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20; /* ts=800 */
			pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pb; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			flen = sizeof(from);
			n = recvfrom(pb, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(rbuf[0] == 0x80 && rbuf[1] == 0);
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 201);
			CHECK(((rbuf[4] << 24) | (rbuf[5] << 16) | (rbuf[6] << 8) | rbuf[7]) == 800);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x22222222u);
			CHECK(memcmp(rbuf + 12, pkt + 12, sizeof(pkt) - 12) == 0);
			/* reverse direction */
			memset(pkt, 0x66, sizeof(pkt)); pkt[0] = 0x80; pkt[1] = 0;
			CHECK(sendto(pb, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsb_addr, sizeof(fsb_addr)) == (ssize_t) sizeof(pkt));
			{
				struct pollfd pfd;
				pfd.fd = pa; pfd.events = POLLIN;
				CHECK(poll(&pfd, 1, 500) == 1);
			}
			n = recvfrom(pa, rbuf, sizeof(rbuf), 0, (struct sockaddr *) &from, &flen);
			CHECK(n == (ssize_t) sizeof(pkt));
			CHECK(((rbuf[2] << 8) | rbuf[3]) == 101);
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 | (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x11111111u);
			{
				smp_snapshot_t out;
				memset(&out, 0, sizeof(out));
				CHECK(smp_snapshot_read(&a->snap, &out));
				CHECK(atomic_load(&out.inbound_packets) == 1);
				CHECK(atomic_load(&out.outbound_packets) == 1);
				CHECK(atomic_load(&out.last_activity_valid) == 1);
			}
			smp_leg_release(a);
			smp_leg_release(b);
		}
		smp_lane_destroy(&lane);
		close(fs_a); close(fs_b); close(pa); close(pb);
	}
	{
		smp_lane_t lane;
		smp_leg_t *a, *b;
		int fs_a, fs_b, pa, pb, rfs_a, rpa;
		struct sockaddr_in addr, fsa_addr, fsb_addr, pa_addr, pb_addr, rfs_a_addr, rpa_addr;
		socklen_t l;
		unsigned char sr[28];
		smp_rtcp_event_t ev;
		int tries, got = 0;
		CHECK(smp_lane_init(&lane, 0, 256) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		rfs_a = socket(AF_INET, SOCK_DGRAM, 0);
		rpa = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0 && rfs_a >= 0 && rpa >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rfs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rpa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		l = sizeof(fsa_addr); CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0);
		l = sizeof(fsb_addr); CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0);
		l = sizeof(pa_addr); CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0);
		l = sizeof(pb_addr); CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
		l = sizeof(rfs_a_addr); CHECK(getsockname(rfs_a, (struct sockaddr *) &rfs_a_addr, &l) == 0);
		l = sizeof(rpa_addr); CHECK(getsockname(rpa, (struct sockaddr *) &rpa_addr, &l) == 0);
		a = smp_leg_create(fs_a, 1, 4);
		b = smp_leg_create(fs_b, 1, 0);
		CHECK(a && b);
		smp_leg_configure(a, (struct sockaddr *) &pa_addr, sizeof(pa_addr),
						  (struct sockaddr *) &rpa_addr, sizeof(rpa_addr), 0x11111111u, 100, 0, 0, 160);
		smp_leg_configure(b, (struct sockaddr *) &pb_addr, sizeof(pb_addr),
						  NULL, 0, 0x22222222u, 200, 0, 0, 160);
		smp_leg_set_rtcp_fd(a, rfs_a);
		CHECK(smp_lane_add_pair(&lane, a, b) == SWITCH_STATUS_SUCCESS);
		CHECK(smp_lane_start(&lane) == SWITCH_STATUS_SUCCESS);
		memset(sr, 0, sizeof(sr));
		sr[0] = 0x80; sr[1] = 200; sr[2] = 0; sr[3] = 6;
		sr[4] = 0x11; sr[5] = 0x22; sr[6] = 0x33; sr[7] = 0x44;
		CHECK(sendto(rpa, sr, sizeof(sr), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sr));
		for (tries = 0; tries < 200 && !got; tries++) {
			if (smp_rtcp_ring_pop(&a->rtcp_ring, &ev)) {
				CHECK(ev.len == sizeof(sr));
				CHECK(ev.fresh == 1);
				CHECK(ev.data[0] == 0x80 && ev.data[1] == 200);
				CHECK(ev.addrlen == sizeof(rpa_addr));
				got = 1;
				break;
			}
			usleep(1000);
		}
		CHECK(got);
		smp_lane_stop(&lane);
		smp_leg_release(a);
		smp_leg_release(b);
		smp_lane_destroy(&lane);
		close(fs_a); close(fs_b); close(pa); close(pb); close(rfs_a); close(rpa);
	}
	{
		switch_media_plane_config_t cfg;
		switch_rtp_media_plane_info_t ia, ib;
		switch_rtp_media_plane_snapshot_t sa, sb;
		switch_media_plane_pair_t *pair = NULL;
		int fs_a, fs_b, pa, pb;
		struct sockaddr_in addr, fsa_addr, fsb_addr, pa_addr, pb_addr;
		socklen_t l;
		unsigned char pkt[172];
		struct pollfd pfd;
		uint64_t now_us, seeded_ns;
		int k;
		switch_media_plane_config_init(&cfg);
		cfg.enabled = 1;
		cfg.threads = 1;
		CHECK(switch_media_plane_start(&cfg) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		l = sizeof(fsa_addr); CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0);
		l = sizeof(fsb_addr); CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0);
		l = sizeof(pa_addr); CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0);
		l = sizeof(pb_addr); CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
		memset(&ia, 0, sizeof(ia));
		memset(&ib, 0, sizeof(ib));
		ia.fd = fs_a; ia.ssrc = 0x11111111u; ia.seq = 100; ia.payload_type = 0; ia.frame_len = 160;
		ia.peer_addr_len = (int) sizeof(pa_addr); memcpy(ia.peer_addr, &pa_addr, sizeof(pa_addr));
		ia.media_timeout = 1000;
		now_us = (uint64_t) switch_micro_time_now();
		ia.last_media_us = now_us > 500000ULL ? now_us - 500000ULL : 1;
		ib.fd = fs_b; ib.ssrc = 0x22222222u; ib.seq = 200; ib.payload_type = 0; ib.frame_len = 160;
		ib.peer_addr_len = (int) sizeof(pb_addr); memcpy(ib.peer_addr, &pb_addr, sizeof(pb_addr));
		ib.media_timeout = 1000;
		ib.last_media_us = 0; /* zero sentinel: initially no valid activity */
		CHECK(switch_media_plane_add_pair(&ia, &ib, 77, &pair) == SWITCH_STATUS_SUCCESS);
		CHECK(pair != NULL);
		memset(&sa, 0, sizeof(sa)); memset(&sb, 0, sizeof(sb));
		switch_media_plane_get_pair_snapshot(pair, &sa, &sb);
		CHECK(sa.valid == 1 && sb.valid == 1);
		CHECK(sa.last_activity_valid == 1);
		CHECK(sb.last_activity_valid == 0);
		CHECK(sa.media_timeout == 1000 && sb.media_timeout == 1000);
		seeded_ns = switch_media_plane_now_ns();
		CHECK(seeded_ns > sa.last_activity_ns);
		CHECK((seeded_ns - sa.last_activity_ns) / 1000000ULL >= 400);
		memset(pkt, 0x55, sizeof(pkt));
		pkt[0] = 0x80; pkt[1] = 0; pkt[2] = 0; pkt[3] = 1;
		pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20;
		pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		pfd.fd = pb; pfd.events = POLLIN;
		CHECK(poll(&pfd, 1, 500) == 1);
		{
			unsigned char drain[172];
			CHECK(recvfrom(pb, drain, sizeof(drain), 0, NULL, NULL) == (ssize_t) sizeof(pkt));
		}
		memset(&sa, 0, sizeof(sa)); memset(&sb, 0, sizeof(sb));
		switch_media_plane_get_pair_snapshot(pair, &sa, &sb);
		CHECK(sa.inbound_packets == 1 && sa.inbound_bytes == sizeof(pkt));
		CHECK(sb.outbound_packets == 1 && sb.outbound_bytes == sizeof(pkt));
		CHECK(sb.last_activity_valid == 0);
		CHECK(sb.next_seq == 201);
		CHECK(sa.last_in_seq_valid == 1 && sa.last_in_seq == 1 && sa.last_in_ts == 800);
		memset(&sa, 0, sizeof(sa)); memset(&sb, 0, sizeof(sb));
		CHECK(switch_media_plane_remove_pair_ex(pair, &sa, &sb) == SWITCH_STATUS_SUCCESS);
		CHECK(sa.valid == 1 && sb.valid == 1);
		CHECK(sa.inbound_packets == 1 && sa.inbound_bytes == sizeof(pkt));
		CHECK(sb.outbound_packets == 1 && sb.outbound_bytes == sizeof(pkt));
		CHECK(sb.next_seq == 201 && sb.ssrc == 0x22222222u);
		CHECK(sa.last_activity_valid == 1 && sb.last_activity_valid == 0);
		CHECK(sa.media_timeout == 1000 && sb.media_timeout == 1000);
		CHECK(switch_media_plane_active_pairs() == 0);
		/* second pair proves remove/exits cleanly with zero traffic */
		ia.last_media_us = 0;
		pair = NULL;
		CHECK(switch_media_plane_add_pair(&ia, &ib, 78, &pair) == SWITCH_STATUS_SUCCESS);
		memset(&sa, 0, sizeof(sa)); memset(&sb, 0, sizeof(sb));
		switch_media_plane_get_pair_snapshot(pair, &sa, &sb);
		CHECK(sa.last_activity_valid == 0 && sb.last_activity_valid == 0);
		CHECK(switch_media_plane_remove_pair_ex(pair, &sa, &sb) == SWITCH_STATUS_SUCCESS);
		CHECK(sa.last_activity_valid == 0 && sa.inbound_packets == 0);
		CHECK(switch_media_plane_active_pairs() == 0);
		/* epoll/kqueue downgrade matrix: oversize never downgrades, 3 bad
		 * frame lengths in 100ms do, and post-downgrade packets quiesce. */
		{
			unsigned char big[2100];
			unsigned char longpkt[200];
			pair = NULL;
			CHECK(switch_media_plane_add_pair(&ia, &ib, 80, &pair) == SWITCH_STATUS_SUCCESS);
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			pfd.fd = pb; pfd.events = POLLIN;
			CHECK(poll(&pfd, 1, 500) == 1);
			{
				unsigned char drain[172];
				CHECK(recvfrom(pb, drain, sizeof(drain), 0, NULL, NULL) == (ssize_t) sizeof(pkt));
			}
			{
				unsigned char pkt2[172];
				unsigned char drain[172];
				memcpy(pkt2, pkt, sizeof(pkt));
				pkt2[8] = 0x20; pkt2[9] = 0; pkt2[10] = 0; pkt2[11] = 2;
				CHECK(sendto(pa, pkt2, sizeof(pkt2), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt2));
				CHECK(poll(&pfd, 1, 500) == 1);
				CHECK(recvfrom(pb, drain, sizeof(drain), 0, NULL, NULL) == (ssize_t) sizeof(pkt2));
				CHECK(((uint32_t) drain[8] << 24 | (uint32_t) drain[9] << 16 |
					(uint32_t) drain[10] << 8 | (uint32_t) drain[11]) == 0x22222222u);
			}
			for (k = 0; k < 200; k++) {
				memset(&sa, 0, sizeof(sa));
				switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
				if (sa.valid && sa.input_ssrc_changes == 1) break;
				usleep(1000);
			}
			CHECK(sa.valid == 1 && sa.input_ssrc_changes == 1);
			memcpy(big, pkt, sizeof(pkt));
			memset(big + sizeof(pkt), 0x55, sizeof(big) - sizeof(pkt));
			big[1] = 0;
			for (k = 0; k < 3; k++) {
				CHECK(sendto(pa, big, sizeof(big), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(big));
			}
			usleep(20000);
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			CHECK(sa.valid == 1 && sa.oversize_drops == 3);
			CHECK((sa.downgrade_reason & (SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT |
				SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_PAYLOAD_LEN)) == 0);
			memcpy(longpkt, pkt, sizeof(pkt));
			memset(longpkt + sizeof(pkt), 0x55, sizeof(longpkt) - sizeof(pkt));
			longpkt[1] = 0;
			/* wrong-source malformed-headers must not feed the downgrade window */
			{
				unsigned char badpt[172];
				memcpy(badpt, pkt, sizeof(pkt));
				badpt[1] = 8;
				for (k = 0; k < 3; k++) {
					CHECK(sendto(pb, badpt, sizeof(badpt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(badpt));
				}
				usleep(20000);
				memset(&sa, 0, sizeof(sa));
				switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
				CHECK(sa.valid == 1 && sa.source_drops >= 3);
				CHECK((sa.downgrade_reason & (SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT |
					SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_PAYLOAD_LEN)) == 0);
			}
			/* two short frames + one long frame = 3 bad_frame_len in window */
			CHECK(sendto(pa, pkt, 100, 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) 100);
			CHECK(sendto(pa, pkt, 100, 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) 100);
			CHECK(sendto(pa, longpkt, sizeof(longpkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(longpkt));
			for (k = 0; k < 200; k++) {
				memset(&sa, 0, sizeof(sa));
				switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
				if (sa.valid && (sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_PAYLOAD_LEN)) break;
				usleep(1000);
			}
			CHECK(sa.valid == 1 && (sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_PAYLOAD_LEN) != 0);
			CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
			pfd.fd = pb; pfd.events = POLLIN;
			CHECK(poll(&pfd, 1, 50) == 0);
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			CHECK(sa.valid == 1 && sa.quiesce_drops >= 1);
			CHECK(switch_media_plane_remove_pair_ex(pair, &sa, &sb) == SWITCH_STATUS_SUCCESS);
			CHECK(sa.valid == 1 && sb.valid == 1);
			CHECK(switch_media_plane_active_pairs() == 0);
		}
		switch_media_plane_stop();
		close(fs_a); close(fs_b); close(pa); close(pb);
	}
#if defined(__linux__)
	{
		switch_media_plane_config_t cfg;
		switch_rtp_media_plane_info_t ia, ib;
		switch_rtp_media_plane_snapshot_t sa, sb;
		switch_media_plane_pair_t *pair = NULL;
		int fs_a, fs_b, pa, pb, rfs_a, rfs_b, rpa, rpb;
		struct sockaddr_in addr, fsa_addr, fsb_addr, pa_addr, pb_addr;
		struct sockaddr_in rfs_a_addr, rfs_b_addr, rpa_addr, rpb_addr;
		socklen_t l;
		unsigned char pkt[172], rbuf[172], sr[28];
		struct pollfd pfd;
		int tries;
		uint64_t act_before;
		void *ha = NULL, *hb = NULL;
		smp_rtcp_event_t ev;
		int got_ev = 0;
		switch_media_plane_config_init(&cfg);
		cfg.enabled = 1;
		cfg.threads = 1;
		cfg.backend = 1;
		CHECK(switch_media_plane_start(&cfg) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		rfs_a = socket(AF_INET, SOCK_DGRAM, 0);
		rfs_b = socket(AF_INET, SOCK_DGRAM, 0);
		rpa = socket(AF_INET, SOCK_DGRAM, 0);
		rpb = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0 &&
			  rfs_a >= 0 && rfs_b >= 0 && rpa >= 0 && rpb >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rfs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rfs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rpa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rpb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		l = sizeof(fsa_addr); CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0);
		l = sizeof(fsb_addr); CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0);
		l = sizeof(pa_addr); CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0);
		l = sizeof(pb_addr); CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
		l = sizeof(rfs_a_addr); CHECK(getsockname(rfs_a, (struct sockaddr *) &rfs_a_addr, &l) == 0);
		l = sizeof(rfs_b_addr); CHECK(getsockname(rfs_b, (struct sockaddr *) &rfs_b_addr, &l) == 0);
		l = sizeof(rpa_addr); CHECK(getsockname(rpa, (struct sockaddr *) &rpa_addr, &l) == 0);
		l = sizeof(rpb_addr); CHECK(getsockname(rpb, (struct sockaddr *) &rpb_addr, &l) == 0);
		memset(&ia, 0, sizeof(ia));
		memset(&ib, 0, sizeof(ib));
		ia.fd = fs_a; ia.rtcp_fd = rfs_a; ia.rtcp_enabled = 1;
		ia.ssrc = 0x11111111u; ia.seq = 100; ia.payload_type = 0; ia.frame_len = 160;
		ia.peer_addr_len = (int) sizeof(pa_addr); memcpy(ia.peer_addr, &pa_addr, sizeof(pa_addr));
		ia.rtcp_peer_addr_len = (int) sizeof(rpa_addr); memcpy(ia.rtcp_peer_addr, &rpa_addr, sizeof(rpa_addr));
		ib.fd = fs_b; ib.rtcp_fd = rfs_b; ib.rtcp_enabled = 1;
		ib.ssrc = 0x22222222u; ib.seq = 200; ib.payload_type = 0; ib.frame_len = 160;
		ib.peer_addr_len = (int) sizeof(pb_addr); memcpy(ib.peer_addr, &pb_addr, sizeof(pb_addr));
		ib.rtcp_peer_addr_len = (int) sizeof(rpb_addr); memcpy(ib.rtcp_peer_addr, &rpb_addr, sizeof(rpb_addr));
		ib.rtcp_interval = 100;
		ib.rtcp_sent_packets = 4;
		ib.rtcp_last_sent_us = (uint64_t) switch_micro_time_now();
		ib.rtcp.init = 1;
		ib.rtcp.bad_seq = (1u << 16) + 1u;
		CHECK(switch_media_plane_add_pair(&ia, &ib, 79, &pair) == SWITCH_STATUS_SUCCESS);
		ha = switch_media_plane_pair_acquire_leg(pair, 0);
		hb = switch_media_plane_pair_acquire_leg(pair, 1);
		CHECK(ha != NULL && hb != NULL);
		memset(pkt, 0x55, sizeof(pkt));
		pkt[0] = 0x80; pkt[1] = 0; pkt[2] = 0; pkt[3] = 1;
		pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x03; pkt[7] = 0x20;
		pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		pfd.fd = pb; pfd.events = POLLIN;
		CHECK(poll(&pfd, 1, 1000) == 1);
		CHECK(recvfrom(pb, rbuf, sizeof(rbuf), 0, NULL, NULL) == (ssize_t) sizeof(pkt));
		CHECK(((rbuf[2] << 8) | rbuf[3]) == 201);
		memset(&sa, 0, sizeof(sa));
		switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
		CHECK(sa.valid == 1 && sa.inbound_packets == 1);
		for (tries = 0; tries < 200; tries++) {
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			if (sa.valid && sa.inbound_packets == 1) break;
			usleep(1000);
		}
		CHECK(sa.valid == 1 && sa.inbound_packets == 1);
		{
			struct pollfd spfd;
			unsigned char sr_rx[128];
			int got_sr = 0;
			spfd.fd = rpb;
			spfd.events = POLLIN;
			for (tries = 0; tries < 500 && !got_sr; tries++) {
				spfd.revents = 0;
				if (poll(&spfd, 1, 1) > 0 && (spfd.revents & POLLIN)) {
					ssize_t rn = recvfrom(rpb, sr_rx, sizeof(sr_rx), 0, NULL, NULL);
					if (rn >= 28 && (sr_rx[0] >> 6) == 2 && sr_rx[1] == 200) {
						CHECK(((uint32_t) sr_rx[20] << 24 | (uint32_t) sr_rx[21] << 16 |
							   (uint32_t) sr_rx[22] << 8 | sr_rx[23]) == 1u);
						CHECK(((uint32_t) sr_rx[24] << 24 | (uint32_t) sr_rx[25] << 16 |
							   (uint32_t) sr_rx[26] << 8 | sr_rx[27]) == 160u);
						got_sr = 1;
					}
				}
			}
			CHECK(got_sr);
		}
		{
			unsigned char pkt2[172];
			memcpy(pkt2, pkt, sizeof(pkt));
			pkt2[8] = 0x20; pkt2[9] = 0; pkt2[10] = 0; pkt2[11] = 2;
			CHECK(sendto(pa, pkt2, sizeof(pkt2), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt2));
			pfd.fd = pb; pfd.events = POLLIN;
			CHECK(poll(&pfd, 1, 1000) == 1);
			CHECK(recvfrom(pb, rbuf, sizeof(rbuf), 0, NULL, NULL) == (ssize_t) sizeof(pkt2));
			CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 |
				(uint32_t) rbuf[10] << 8 | (uint32_t) rbuf[11]) == 0x22222222u);
			for (tries = 0; tries < 200; tries++) {
				memset(&sa, 0, sizeof(sa));
				switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
				if (sa.valid && sa.input_ssrc_changes == 1) break;
				usleep(1000);
			}
			CHECK(sa.valid == 1 && sa.input_ssrc_changes == 1);
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
		}
		act_before = sa.last_activity_ns;
		usleep(20000);
		memset(sr, 0, sizeof(sr));
		sr[0] = 0x80; sr[1] = 200; sr[2] = 0; sr[3] = 6;
		sr[4] = 0x11; sr[5] = 0x22; sr[6] = 0x33; sr[7] = 0x44;
		CHECK(sendto(rpa, sr, sizeof(sr), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sr));
		for (tries = 0; tries < 200; tries++) {
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			if (sa.valid && sa.last_activity_ns > act_before) break;
			usleep(1000);
		}
		CHECK(sa.last_activity_ns > act_before);
		CHECK(sa.rtcp_event_drops == 0);
		for (tries = 0; tries < 200; tries++) {
			if (switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_SUCCESS) {
				CHECK(ev.len == sizeof(sr) && ev.fresh == 1 && ev.data[1] == 200);
				got_ev = 1;
				break;
			}
			usleep(1000);
		}
		CHECK(got_ev);
		CHECK(switch_media_plane_pair_downgrade_bits(NULL, SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT) == 0);
		CHECK(switch_media_plane_pair_downgrade_bits(pair, SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT) == 0);
		/* malformed-header downgrade: 3 bad PTs inside 100ms set the bit;
		 * two bad packets plus a >100ms pause do not. */
		{
			unsigned char bad[172];
			int k;
			memcpy(bad, pkt, sizeof(bad));
			bad[1] = 8;
			CHECK(sendto(pa, bad, sizeof(bad), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(bad));
			CHECK(sendto(pa, bad, sizeof(bad), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(bad));
			usleep(20000);
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			CHECK(sa.valid == 1 && (sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT) == 0);
			usleep(120000);
			CHECK(sendto(pa, bad, sizeof(bad), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(bad));
			CHECK(sendto(pa, bad, sizeof(bad), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(bad));
			usleep(20000);
			memset(&sa, 0, sizeof(sa));
			switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
			CHECK(sa.valid == 1 && (sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT) == 0);
			for (k = 0; k < 2; k++) {
				CHECK(sendto(pa, bad, sizeof(bad), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(bad));
			}
			for (k = 0; k < 200; k++) {
				memset(&sa, 0, sizeof(sa));
				switch_media_plane_get_pair_snapshot(pair, &sa, NULL);
				if (sa.valid && (sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT)) break;
				usleep(1000);
			}
			CHECK((sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT) != 0);
		}
		{
			uint32_t bad_bit = SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_BAD_PT;
			CHECK(switch_media_plane_pair_downgrade_bits(NULL, bad_bit) == 0);
			CHECK(switch_media_plane_pair_downgrade_bits(pair, 0) == 0);
			CHECK(switch_media_plane_pair_downgrade_bits(pair, bad_bit) == bad_bit);
			CHECK(switch_media_plane_pair_downgrade_bits(pair, SWITCH_RTP_MEDIA_PLANE_FAULT_SOCKET_FATAL) == 0);
			memset(&sa, 0, sizeof(sa));
			memset(&sb, 0, sizeof(sb));
			switch_media_plane_get_pair_snapshot(pair, &sa, &sb);
			CHECK((sa.downgrade_reason & bad_bit) != 0);
			CHECK((sb.downgrade_reason & bad_bit) != 0);
		}
		{
			snap_race_t race;
			pthread_t rth;
			memset(&race, 0, sizeof(race));
			race.leg = ha;
			atomic_init(&race.stop, 0);
			CHECK(pthread_create(&rth, NULL, snap_race_thread, &race) == 0);
			usleep(1000);
			memset(&sa, 0, sizeof(sa));
			memset(&sb, 0, sizeof(sb));
			CHECK(switch_media_plane_remove_pair_ex(pair, &sa, &sb) == SWITCH_STATUS_SUCCESS);
			atomic_store(&race.stop, 1);
			pthread_join(rth, NULL);
			CHECK(race.calls > 0);
		}
		CHECK(sa.valid == 1 && sb.valid == 1);
		CHECK(sa.inbound_packets == 2 && sa.inbound_bytes == 2 * sizeof(pkt));
		CHECK(sb.outbound_packets == 2 && sb.next_seq == 202);
		CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS && sa.valid == 1);
		switch_media_plane_leg_release(ha);
		switch_media_plane_leg_release(hb);
		CHECK(switch_media_plane_active_pairs() == 0);
		switch_media_plane_stop();
		close(fs_a); close(fs_b); close(pa); close(pb);
		close(rfs_a); close(rfs_b); close(rpa); close(rpb);
	}
#endif
	{
		switch_media_plane_config_t cfg;
		switch_rtp_media_plane_info_t ia, ib;
		switch_rtp_media_plane_snapshot_t sa, sb;
		switch_media_plane_pair_t *pair = NULL;
		void *ha = NULL, *hb = NULL;
		int fs_a, fs_b, pa, pb, rfs_a, rfs_b, rpa, rpb, bads;
		struct sockaddr_in addr, fsa_addr, fsb_addr, pa_addr, pb_addr;
		struct sockaddr_in rfs_a_addr, rfs_b_addr, rpa_addr, rpb_addr;
		socklen_t l;
		unsigned char sr[28], sdes[12], comp[56], bad[28], pkt[172], rr8[8], padbad[28];
		unsigned char rbuf[256];
		switch_media_plane_rtcp_event_t ev;
		struct pollfd pfd;
		int tries, popped;
		int saw_sr = 0;
		uint64_t act0;
		switch_media_plane_config_init(&cfg);
		cfg.enabled = 1;
		cfg.threads = 1;
		cfg.rtcp_ring_cap = 0;
		CHECK(switch_media_plane_start(&cfg) != SWITCH_STATUS_SUCCESS);
		cfg.rtcp_ring_cap = 9;
		CHECK(switch_media_plane_start(&cfg) != SWITCH_STATUS_SUCCESS);
		cfg.rtcp_ring_cap = 2;
		CHECK(switch_media_plane_start(&cfg) == SWITCH_STATUS_SUCCESS);
		fs_a = socket(AF_INET, SOCK_DGRAM, 0);
		fs_b = socket(AF_INET, SOCK_DGRAM, 0);
		pa = socket(AF_INET, SOCK_DGRAM, 0);
		pb = socket(AF_INET, SOCK_DGRAM, 0);
		rfs_a = socket(AF_INET, SOCK_DGRAM, 0);
		rfs_b = socket(AF_INET, SOCK_DGRAM, 0);
		rpa = socket(AF_INET, SOCK_DGRAM, 0);
		rpb = socket(AF_INET, SOCK_DGRAM, 0);
		bads = socket(AF_INET, SOCK_DGRAM, 0);
		CHECK(fs_a >= 0 && fs_b >= 0 && pa >= 0 && pb >= 0 && rfs_a >= 0 && rfs_b >= 0 &&
			  rpa >= 0 && rpb >= 0 && bads >= 0);
		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		CHECK(bind(fs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(fs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(pb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rfs_a, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rfs_b, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rpa, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(rpb, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		CHECK(bind(bads, (struct sockaddr *) &addr, sizeof(addr)) == 0);
		l = sizeof(fsa_addr); CHECK(getsockname(fs_a, (struct sockaddr *) &fsa_addr, &l) == 0);
		l = sizeof(fsb_addr); CHECK(getsockname(fs_b, (struct sockaddr *) &fsb_addr, &l) == 0);
		l = sizeof(pa_addr); CHECK(getsockname(pa, (struct sockaddr *) &pa_addr, &l) == 0);
		l = sizeof(pb_addr); CHECK(getsockname(pb, (struct sockaddr *) &pb_addr, &l) == 0);
		l = sizeof(rfs_a_addr); CHECK(getsockname(rfs_a, (struct sockaddr *) &rfs_a_addr, &l) == 0);
		l = sizeof(rfs_b_addr); CHECK(getsockname(rfs_b, (struct sockaddr *) &rfs_b_addr, &l) == 0);
		l = sizeof(rpa_addr); CHECK(getsockname(rpa, (struct sockaddr *) &rpa_addr, &l) == 0);
		l = sizeof(rpb_addr); CHECK(getsockname(rpb, (struct sockaddr *) &rpb_addr, &l) == 0);
		memset(&ia, 0, sizeof(ia));
		memset(&ib, 0, sizeof(ib));
		ia.fd = fs_a; ia.rtcp_fd = rfs_a; ia.rtcp_enabled = 1;
		ia.ssrc = 0x11111111u; ia.seq = 100; ia.payload_type = 0; ia.frame_len = 160;
		ia.peer_addr_len = (int) sizeof(pa_addr); memcpy(ia.peer_addr, &pa_addr, sizeof(pa_addr));
		ia.rtcp_peer_addr_len = (int) sizeof(rpa_addr); memcpy(ia.rtcp_peer_addr, &rpa_addr, sizeof(rpa_addr));
		ia.remote_ssrc = 0x01010101u;
		ia.rtcp_interval = 100;
		ia.rtcp_sent_packets = 0;
		ia.rtcp_last_sent_us = 0;
		ib.fd = fs_b; ib.rtcp_fd = rfs_b; ib.rtcp_enabled = 1;
		ib.ssrc = 0x22222222u; ib.seq = 200; ib.payload_type = 0; ib.frame_len = 160;
		ib.peer_addr_len = (int) sizeof(pb_addr); memcpy(ib.peer_addr, &pb_addr, sizeof(pb_addr));
		ib.rtcp_peer_addr_len = (int) sizeof(rpb_addr); memcpy(ib.rtcp_peer_addr, &rpb_addr, sizeof(rpb_addr));
		ib.remote_ssrc = 0x33333333u;
		ib.rtcp_interval = 100;
		ib.rtcp_sent_packets = 4;
		ib.rtcp_last_sent_us = (uint64_t) switch_micro_time_now();
		ib.outbound_packets_base = 100;
		ib.outbound_bytes_base = 100 * 172;
		ib.rtcp.init = 1;
		ib.rtcp.bad_seq = (1u << 16) + 1u;
		{
			switch_rtp_media_plane_info_t bad_info = ia;
			bad_info.rtcp_fd = -1;
			CHECK(switch_media_plane_add_pair(&bad_info, &ib, 301, &pair) != SWITCH_STATUS_SUCCESS);
			bad_info = ia;
			bad_info.rtcp_peer_addr_len = 0;
			CHECK(switch_media_plane_add_pair(&bad_info, &ib, 302, &pair) != SWITCH_STATUS_SUCCESS);
		}
		CHECK(switch_media_plane_add_pair(&ia, &ib, 303, &pair) == SWITCH_STATUS_SUCCESS);
		ha = switch_media_plane_pair_acquire_leg(pair, 0);
		hb = switch_media_plane_pair_acquire_leg(pair, 1);
		CHECK(ha != NULL && hb != NULL);
		CHECK(switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_TIMEOUT);
		/* With sent_pkt_count==0 the lane emits an RR report. */
		{
			int got_rr = 0;
			pfd.fd = rpa;
			pfd.events = POLLIN;
			for (tries = 0; tries < 500 && !got_rr; tries++) {
				pfd.revents = 0;
				if (poll(&pfd, 1, 1) > 0 && (pfd.revents & POLLIN)) {
					ssize_t rn = recvfrom(rpa, rbuf, sizeof(rbuf), 0, NULL, NULL);
					if (rn >= 12 && (rbuf[0] >> 6) == 2 && rbuf[1] == 201) {
						CHECK(((uint32_t) rbuf[4] << 24 | (uint32_t) rbuf[5] << 16 |
							   (uint32_t) rbuf[6] << 8 | rbuf[7]) == 0x11111111u);
						CHECK(((uint32_t) rbuf[8] << 24 | (uint32_t) rbuf[9] << 16 |
							   (uint32_t) rbuf[10] << 8 | rbuf[11]) == 0x01010101u);
						got_rr = 1;
					}
				}
			}
			CHECK(got_rr);
		}
		/* Send one RTP packet A->B; lane B must emit an SR on its RTCP fd
		 * with pc/oc from its successful outbound RTP count. */
		memset(pkt, 0x55, sizeof(pkt));
		pkt[0] = 0x80; pkt[1] = 0; pkt[2] = 0; pkt[3] = 1;
		pkt[4] = 0; pkt[5] = 0; pkt[6] = 0x04; pkt[7] = 0xd2;
		pkt[8] = 0x10; pkt[9] = 0; pkt[10] = 0; pkt[11] = 1;
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		pfd.fd = rpb;
		pfd.events = POLLIN;
		for (tries = 0; tries < 500 && !saw_sr; tries++) {
			pfd.revents = 0;
			if (poll(&pfd, 1, 1) > 0 && (pfd.revents & POLLIN)) {
				ssize_t rn = recvfrom(rpb, rbuf, sizeof(rbuf), 0, NULL, NULL);
				if (rn >= 28 && (rbuf[0] >> 6) == 2 && rbuf[1] == 200) {
					CHECK(((uint32_t) rbuf[4] << 24 | (uint32_t) rbuf[5] << 16 |
						   (uint32_t) rbuf[6] << 8 | rbuf[7]) == 0x22222222u);
					CHECK(((uint32_t) rbuf[16] << 24 | (uint32_t) rbuf[17] << 16 |
						   (uint32_t) rbuf[18] << 8 | rbuf[19]) == 0x4d2u);
					CHECK(((uint32_t) rbuf[20] << 24 | (uint32_t) rbuf[21] << 16 |
						   (uint32_t) rbuf[22] << 8 | rbuf[23]) == 101u);
					CHECK(((uint32_t) rbuf[24] << 24 | (uint32_t) rbuf[25] << 16 |
						   (uint32_t) rbuf[26] << 8 | rbuf[27]) == 101u * 160u);
					saw_sr = 1;
				} else {
					CHECK(rn >= 0); /* ignore non-SR/extra UDP */
				}
			}
		}
		CHECK(saw_sr);
		memset(&sb, 0, sizeof(sb));
		CHECK(switch_media_plane_leg_snapshot(hb, &sb) == SWITCH_STATUS_SUCCESS && sb.valid == 1);
		CHECK(sb.rtcp_enabled == 1 && sb.rtcp_sent_packets >= 1 && sb.rtcp_tx_drops == 0);
		CHECK(sb.rtcp.sent_pkt_count == 0 && sb.rtp_since_last_report == 0);
		CHECK(sb.sr_packet_count_total == 101 && sb.sr_octet_count_total == 101u * 160u);
		/* Lane RTCP receive stats track sequence gaps and reset on SSRC change. */
		pkt[2] = 0; pkt[3] = 5;
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		for (tries = 0; tries < 200; tries++) {
			memset(&sa, 0, sizeof(sa));
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.rtcp.pkt_count == 2) break;
			usleep(1000);
		}
		CHECK(sa.rtcp.pkt_count == 2 && sa.rtcp.period_pkt_count == 2);
		CHECK(sa.rtcp.base_seq == 1 && sa.rtcp.high_ext_seq_recv == 5 && sa.rtcp.ssrc == 0x10000001u);
		pkt[8] = 0x10; pkt[9] = 0x10; pkt[10] = 0x10; pkt[11] = 0x10;
		pkt[2] = 0; pkt[3] = 10;
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		for (tries = 0; tries < 200; tries++) {
			memset(&sa, 0, sizeof(sa));
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.rtcp.ssrc == 0x10101010u) break;
			usleep(1000);
		}
		CHECK(sa.rtcp.ssrc == 0x10101010u && sa.rtcp.pkt_count == 1);
		CHECK(sa.rtcp.period_pkt_count == 1 && sa.rtcp.base_seq == 10 && sa.rtcp.high_ext_seq_recv == 10);
		CHECK(sa.input_ssrc_changes == 1);
		/* Large sequence jump: first packet arms bad_seq, matching packet resets
		 * RTCP stats without counting itself, next packet resumes counting. */
		pkt[2] = 0x27; pkt[3] = 0x10; /* seq 10000 */
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		pkt[3] = 0x11; /* seq 10001 == bad_seq */
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		pkt[3] = 0x12; /* seq 10002 */
		CHECK(sendto(pa, pkt, sizeof(pkt), 0, (struct sockaddr *) &fsa_addr, sizeof(fsa_addr)) == (ssize_t) sizeof(pkt));
		for (tries = 0; tries < 200; tries++) {
			memset(&sa, 0, sizeof(sa));
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.rtcp.high_ext_seq_recv == 10002u) break;
			usleep(1000);
		}
		CHECK(sa.rtcp.high_ext_seq_recv == 10002u && sa.rtcp.base_seq == 10001u);
		CHECK(sa.rtcp.pkt_count == 1 && sa.rtcp.period_pkt_count == 1);
		memset(sr, 0, sizeof(sr));
		sr[0] = 0x80; sr[1] = 200; sr[2] = 0; sr[3] = 6;
		sr[4] = 0x11; sr[5] = 0x22; sr[6] = 0x33; sr[7] = 0x44;
		memset(&sa, 0, sizeof(sa));
		CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS && sa.valid == 1);
		act0 = sa.last_activity_ns;
		/* Wrong source is dropped without activity or event. */
		CHECK(sendto(bads, sr, sizeof(sr), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sr));
		for (tries = 0; tries < 200; tries++) {
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.source_drops >= 1) break;
			usleep(1000);
		}
		CHECK(sa.source_drops == 1 && sa.last_activity_ns == act0);
		CHECK(switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_TIMEOUT);
		/* Bad version and bad length are counted as malformed drops. */
		memcpy(bad, sr, sizeof(bad));
		bad[0] = 0x40;
		CHECK(sendto(rpa, bad, sizeof(bad), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(bad));
		memcpy(bad, sr, sizeof(bad));
		bad[3] = 0;
		CHECK(sendto(rpa, bad, sizeof(bad), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(bad));
		memset(rr8, 0, sizeof(rr8));
		rr8[0] = 0x80; rr8[1] = 201; rr8[3] = 1;
		CHECK(sendto(rpa, rr8, sizeof(rr8), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(rr8));
		memcpy(padbad, sr, sizeof(padbad));
		padbad[0] = 0xa0; /* version 2, P=1, invalid padding count 0 */
		CHECK(sendto(rpa, padbad, sizeof(padbad), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(padbad));
		for (tries = 0; tries < 200; tries++) {
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.rx_drops >= 4) break;
			usleep(1000);
		}
		CHECK(sa.rx_drops == 4 && sa.last_activity_ns == act0);
		/* Valid non-SR/RR RTCP marks activity but produces no event. */
		memset(sdes, 0, sizeof(sdes));
		sdes[0] = 0x81; sdes[1] = 202; sdes[2] = 0; sdes[3] = 2;
		sdes[4] = 0x11; sdes[5] = 0x22; sdes[6] = 0x33; sdes[7] = 0x44;
		CHECK(sendto(rpa, sdes, sizeof(sdes), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sdes));
		for (tries = 0; tries < 200; tries++) {
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.last_activity_ns > act0) break;
			usleep(1000);
		}
		CHECK(sa.last_activity_ns > act0);
		CHECK(switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_TIMEOUT);
		/* One fresh SR datagram yields one FIFO event. */
		CHECK(sendto(rpa, sr, sizeof(sr), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sr));
		for (tries = 0; tries < 200; tries++) {
			if (switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_SUCCESS) break;
			usleep(1000);
		}
		CHECK(tries < 200 && ev.len == sizeof(sr) && ev.fresh == 1 && ev.data[1] == 200);
		CHECK(ev.rtp_ts == 0x4d2u);
		CHECK(ev.addrlen == sizeof(rpa_addr) && memcmp(ev.src, &rpa_addr, sizeof(rpa_addr)) == 0);
		/* Compound SR+SR is one event with the full wire datagram. */
		memset(&comp[0], 0, 28); memset(&comp[28], 0, 28);
		comp[0] = 0x80; comp[1] = 200; comp[3] = 6; comp[4] = 0x11;
		comp[28] = 0x80; comp[29] = 200; comp[31] = 6; comp[32] = 0x22;
		CHECK(sendto(rpa, comp, sizeof(comp), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(comp));
		for (tries = 0; tries < 200; tries++) {
			if (switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_SUCCESS) break;
			usleep(1000);
		}
		CHECK(tries < 200 && ev.len == sizeof(comp) && ev.fresh == 1);
		/* Fill the 2-slot ring without draining: third fresh event overflows
		 * and sets reliable downgrade bits on both legs. */
		for (tries = 0; tries < 3; tries++) {
			CHECK(sendto(rpa, sr, sizeof(sr), 0, (struct sockaddr *) &rfs_a_addr, sizeof(rfs_a_addr)) == (ssize_t) sizeof(sr));
		}
		for (tries = 0; tries < 500; tries++) {
			CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS);
			if (sa.rtcp_event_drops >= 1) break;
			usleep(1000);
		}
		CHECK(sa.rtcp_event_drops >= 1);
		CHECK((sa.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_RTCP_OVERFLOW) != 0);
		CHECK(switch_media_plane_leg_snapshot(hb, &sb) == SWITCH_STATUS_SUCCESS);
		CHECK((sb.downgrade_reason & SWITCH_RTP_MEDIA_PLANE_DOWNGRADE_RTCP_OVERFLOW) != 0);
		/* Remove does not wait for drain; handles can still read ring and
		 * snapshot after pair removal. */
		CHECK(switch_media_plane_remove_pair_ex(pair, &sa, &sb) == SWITCH_STATUS_SUCCESS);
		CHECK(switch_media_plane_active_pairs() == 0);
		memset(&sa, 0, sizeof(sa));
		CHECK(switch_media_plane_leg_snapshot(ha, &sa) == SWITCH_STATUS_SUCCESS && sa.valid == 1);
		popped = 0;
		while (switch_media_plane_leg_pop_rtcp(ha, &ev) == SWITCH_STATUS_SUCCESS) {
			CHECK(ev.fresh == 1 && ev.len == sizeof(sr));
			popped++;
		}
		CHECK(popped == 2);
		switch_media_plane_leg_release(ha);
		switch_media_plane_leg_release(hb);
		CHECK(switch_media_plane_active_pairs() == 0);
		switch_media_plane_stop();
		close(fs_a); close(fs_b); close(pa); close(pb);
		close(rfs_a); close(rfs_b); close(rpa); close(rpb); close(bads);
	}
	{
		switch_media_plane_config_t cfg;
		switch_media_plane_config_init(&cfg);
		CHECK(cfg.threads == 1 && cfg.key_ring == 128 && cfg.heartbeat_ms == 10);
		CHECK(switch_media_plane_start(&cfg) == SWITCH_STATUS_SUCCESS);
		CHECK(switch_media_plane_enabled());
		CHECK(switch_media_plane_lane_count() == 1);
		switch_media_plane_stop();
		CHECK(!switch_media_plane_enabled());
	}
	(void) snap;
	printf("smp_core_test PASS\n");
	return 0;
}
