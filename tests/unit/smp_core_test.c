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

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

typedef struct { smp_mpsc_ring_t *r; int base; int count; } prod_arg_t;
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
		socklen_t alen = sizeof(addr), flen;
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
		socklen_t alen = sizeof(addr), flen;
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
		socklen_t alen = sizeof(addr), flen;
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
