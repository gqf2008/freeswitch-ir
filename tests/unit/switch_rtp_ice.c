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
 * switch_rtp_ice.c -- unit tests for ICE behavior of the RTP socket I/O pump
 */

#include <switch.h>
#include <switch_stun.h>
#include <test/switch_test.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>

#define ICE_TEST_USER_LOCAL "localuf"
#define ICE_TEST_USER_REMOTE "remoteuf"
#define ICE_TEST_PWD_LOCAL "localpwd"
#define ICE_TEST_PWD_REMOTE "remotepwd"
#define ICE_TEST_USER_RTP "remoteuf:localuf"
#define ICE_TEST_USER_JINGLE "remoteuflocaluf"

static char g_ice_addr[] = "127.0.0.1";
static char g_ice_transport[] = "UDP";
static char g_ice_type_host[] = "host";
static char g_ice_foundation[] = "1";

typedef struct {
	switch_core_session_t *session;
	switch_channel_t *channel;
	switch_rtp_t *rtp;
	ice_t ice;
	ice_t ice_pending;
	int peer_rtp_fd;
	int peer_rtcp_fd;
	switch_port_t local_rtp_port;
	switch_port_t peer_rtp_port;
	switch_port_t peer_rtcp_port;
} ice_fixture_t;

typedef struct {
	uint16_t type;
	uint32_t cookie;
	unsigned char id[12];
	char ip[64];
	uint16_t port;
	int have_xor;
	char username[128];
	int have_username;
	int have_integrity;
} stun_result_t;

static int udp_bind_loopback(int *fd_out)
{
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);
	int fd;
	int flags;

	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) {
		return -1;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(0x7f000001);
	addr.sin_port = 0;

	if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0 ||
		getsockname(fd, (struct sockaddr *) &addr, &alen) < 0) {
		close(fd);
		return -1;
	}

	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		close(fd);
		return -1;
	}

	*fd_out = fd;
	return 0;
}

static switch_port_t udp_sock_port(int fd)
{
	struct sockaddr_in addr;
	socklen_t alen = sizeof(addr);

	memset(&addr, 0, sizeof(addr));
	if (getsockname(fd, (struct sockaddr *) &addr, &alen) < 0) {
		return 0;
	}

	return (switch_port_t) ntohs(addr.sin_port);
}

static int reserve_port_pair(switch_port_t *port_out)
{
	int attempt;

	for (attempt = 0; attempt < 50; attempt++) {
		struct sockaddr_in addr;
		struct sockaddr_in next;
		socklen_t alen = sizeof(addr);
		int fd1 = -1;
		int fd2 = -1;
		switch_port_t port;

		fd1 = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd1 < 0) {
			return -1;
		}

		memset(&addr, 0, sizeof(addr));
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(0x7f000001);
		addr.sin_port = 0;

		if (bind(fd1, (struct sockaddr *) &addr, sizeof(addr)) < 0 ||
			getsockname(fd1, (struct sockaddr *) &addr, &alen) < 0) {
			close(fd1);
			continue;
		}

		port = (switch_port_t) ntohs(addr.sin_port);
		if (port == 0 || port >= 65534) {
			close(fd1);
			continue;
		}

		fd2 = socket(AF_INET, SOCK_DGRAM, 0);
		if (fd2 < 0) {
			close(fd1);
			return -1;
		}

		memset(&next, 0, sizeof(next));
		next.sin_family = AF_INET;
		next.sin_addr.s_addr = htonl(0x7f000001);
		next.sin_port = htons((uint16_t) (port + 1));

		if (bind(fd2, (struct sockaddr *) &next, sizeof(next)) == 0) {
			close(fd2);
			close(fd1);
			*port_out = port;
			return 0;
		}

		close(fd2);
		close(fd1);
	}

	return -1;
}

static void fixture_cleanup(ice_fixture_t *fx)
{
	if (fx->rtp) {
		switch_rtp_destroy(&fx->rtp);
	}

	if (fx->session) {
		if (fx->channel) {
			switch_channel_hangup(fx->channel, SWITCH_CAUSE_NORMAL_CLEARING);
		}
		switch_core_session_rwunlock(fx->session);
		fx->session = NULL;
		fx->channel = NULL;
	}

	if (fx->peer_rtp_fd >= 0) {
		close(fx->peer_rtp_fd);
		fx->peer_rtp_fd = -1;
	}

	if (fx->peer_rtcp_fd >= 0) {
		close(fx->peer_rtcp_fd);
		fx->peer_rtcp_fd = -1;
	}
}

static int fixture_init(ice_fixture_t *fx, int with_rtcp, int rtcp_mux)
{
	switch_call_cause_t cause;
	switch_rtp_flag_t flags[SWITCH_RTP_FLAG_INVALID] = { 0 };
	const char *err = NULL;
	switch_status_t status;

	memset(fx, 0, sizeof(*fx));
	fx->peer_rtp_fd = -1;
	fx->peer_rtcp_fd = -1;

	status = switch_ivr_originate(NULL, &fx->session, &cause, "null/+15553334444", 2, NULL, NULL, NULL, NULL, NULL,
								  SOF_NONE, NULL, NULL);
	if (status != SWITCH_STATUS_SUCCESS || !fx->session) {
		return -1;
	}

	fx->channel = switch_core_session_get_channel(fx->session);
	if (!fx->channel) {
		return -1;
	}

	if (udp_bind_loopback(&fx->peer_rtp_fd) != 0) {
		return -1;
	}
	fx->peer_rtp_port = udp_sock_port(fx->peer_rtp_fd);

	if (with_rtcp && !rtcp_mux) {
		if (udp_bind_loopback(&fx->peer_rtcp_fd) != 0) {
			return -1;
		}
		fx->peer_rtcp_port = udp_sock_port(fx->peer_rtcp_fd);
	} else {
		fx->peer_rtcp_port = fx->peer_rtp_port;
	}

	if (reserve_port_pair(&fx->local_rtp_port) != 0) {
		return -1;
	}

	fx->rtp = switch_rtp_new(g_ice_addr, fx->local_rtp_port, g_ice_addr, fx->peer_rtp_port, 0, 8000,
							 20 * 1000, flags, "soft", &err, switch_core_session_get_pool(fx->session), 0, 0);
	if (!fx->rtp) {
		return -1;
	}

	if (with_rtcp) {
		if (switch_rtp_activate_rtcp(fx->rtp, 5, fx->peer_rtcp_port, rtcp_mux ? SWITCH_TRUE : SWITCH_FALSE) !=
			SWITCH_STATUS_SUCCESS) {
			return -1;
		}
	}

	return 0;
}

static void add_ice_candidate(ice_t *ice, int idx, ice_proto_t proto, switch_port_t port, uint32_t priority)
{
	icand_t *cand = &ice->cands[idx][proto];

	cand->foundation = g_ice_foundation;
	cand->component_id = (proto == IPR_RTP) ? 1 : 2;
	cand->transport = g_ice_transport;
	cand->priority = priority;
	cand->con_addr = g_ice_addr;
	cand->con_port = port;
	cand->cand_type = g_ice_type_host;
	cand->ready = 0;
	cand->responsive = 0;
	cand->use_candidate = 0;

	if (ice->cand_idx[proto] <= idx) {
		ice->cand_idx[proto] = idx + 1;
	}
	if (idx == 0) {
		ice->chosen[proto] = 0;
	}
}

static void ice_params_init(ice_t *ice, switch_port_t rtp_port, switch_port_t rtcp_port)
{
	memset(ice, 0, sizeof(*ice));
	add_ice_candidate(ice, 0, IPR_RTP, rtp_port, 2130706431u);
	if (rtcp_port) {
		add_ice_candidate(ice, 0, IPR_RTCP, rtcp_port, 2130706430u);
	}
}

static switch_status_t activate_ice(switch_rtp_t *rtp_session, ice_proto_t proto,
									switch_core_media_ice_type_t type, ice_t *ice_params)
{
	char login[] = ICE_TEST_USER_LOCAL;
	char rlogin[] = ICE_TEST_USER_REMOTE;
	char lpwd[] = ICE_TEST_PWD_LOCAL;
	char rpwd[] = ICE_TEST_PWD_REMOTE;

	return switch_rtp_activate_ice(rtp_session, login, rlogin, lpwd, rpwd, proto, type, ice_params);
}

static size_t build_stun_request(uint8_t *buf, size_t buf_len, const char *username, uint32_t priority,
								 int include_priority, int use_candidate, const char *integrity_key,
								 unsigned char txid[12])
{
	switch_stun_packet_t *packet;

	memset(buf, 0, buf_len);
	packet = switch_stun_packet_build_header(SWITCH_STUN_BINDING_REQUEST, NULL, buf);

	if (include_priority) {
		switch_stun_packet_attribute_add_priority(packet, priority);
	}

	if (username) {
		switch_stun_packet_attribute_add_username(packet, (char *) username, (uint16_t) strlen(username));
	}

	if (use_candidate) {
		switch_stun_packet_attribute_add_use_candidate(packet);
	}

	switch_stun_packet_attribute_add_controlling(packet);

	if (integrity_key) {
		switch_stun_packet_attribute_add_integrity(packet, integrity_key);
		switch_stun_packet_attribute_add_fingerprint(packet);
	}

	memcpy(txid, packet->header.id, 12);

	return (size_t) switch_stun_packet_length(packet);
}

static int parse_stun_result(const uint8_t *raw, size_t len, stun_result_t *out)
{
	uint8_t tmp[2048];
	switch_stun_packet_t *packet;
	switch_stun_packet_attribute_t *attr;
	void *end;

	if (len > sizeof(tmp)) {
		return -1;
	}

	memcpy(tmp, raw, len);
	packet = switch_stun_packet_parse(tmp, (uint32_t) len);
	if (!packet) {
		return -1;
	}

	memset(out, 0, sizeof(*out));
	out->type = packet->header.type;
	out->cookie = packet->header.cookie;
	memcpy(out->id, packet->header.id, 12);
	end = tmp + len;

	switch_stun_packet_first_attribute(packet, attr);
	do {
		switch (attr->type) {
		case SWITCH_STUN_ATTR_XOR_MAPPED_ADDRESS:
			{
				char ip[64] = "";
				uint16_t port = 0;

				if (switch_stun_packet_attribute_get_xor_mapped_address(attr, &packet->header, ip, sizeof(ip), &port)) {
					switch_snprintf(out->ip, sizeof(out->ip), "%s", ip);
					out->port = port;
					out->have_xor = 1;
				}
			}
			break;
		case SWITCH_STUN_ATTR_USERNAME:
			{
				char user[128] = "";

				switch_stun_packet_attribute_get_username(attr, user, sizeof(user));
				switch_snprintf(out->username, sizeof(out->username), "%s", user);
				out->have_username = 1;
			}
			break;
		case SWITCH_STUN_ATTR_MESSAGE_INTEGRITY:
			out->have_integrity = 1;
			break;
		default:
			break;
		}
	} while (switch_stun_packet_next_attribute(attr, end));

	return 0;
}

static int peer_drain_match(int fd, uint16_t want_type, const unsigned char *want_id,
							uint8_t *out_raw, size_t *out_len, struct sockaddr_in *out_src)
{
	for (;;) {
		struct sockaddr_in src;
		socklen_t slen = sizeof(src);
		uint8_t buf[2048];
		ssize_t n;
		uint16_t type;

		memset(&src, 0, sizeof(src));
		n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *) &src, &slen);
		if (n < 0) {
			return 0;
		}

		if (n < 20) {
			continue;
		}

		memcpy(&type, buf, sizeof(type));
		type = ntohs(type);

		if (type == want_type && (!want_id || memcmp(buf + 8, want_id, 12) == 0)) {
			if (out_len) {
				*out_len = (size_t) n;
			}
			if (out_raw) {
				memcpy(out_raw, buf, (size_t) n);
			}
			if (out_src) {
				memcpy(out_src, &src, sizeof(src));
			}
			return 1;
		}
	}
}

static void peer_drain_flush(int fd)
{
	peer_drain_match(fd, 0xffff, NULL, NULL, NULL, NULL);
}

static int pump_wait_stun(switch_rtp_t *rtp_session, int peer_fd, uint16_t want_type,
						  const unsigned char *want_id, uint8_t *out_raw, size_t *out_len,
						  struct sockaddr_in *out_src, int timeout_ms)
{
	switch_time_t deadline = switch_time_now() + (switch_time_t) timeout_ms * 1000;

	while (switch_time_now() < deadline) {
		uint8_t buf[2048];
		uint32_t len = sizeof(buf);
		switch_payload_t pt = 0;
		switch_frame_flag_t ff = 0;

		switch_rtp_read(rtp_session, buf, &len, &pt, &ff, 0);

		if (peer_drain_match(peer_fd, want_type, want_id, out_raw, out_len, out_src)) {
			return 1;
		}

		switch_micro_sleep(1000);
	}

	return peer_drain_match(peer_fd, want_type, want_id, out_raw, out_len, out_src);
}

static int fixture_attach_pump(ice_fixture_t *fx)
{
	int i;

	for (i = 0; i < 50; i++) {
		uint8_t buf[2048];
		uint32_t len = sizeof(buf);
		switch_payload_t pt = 0;
		switch_frame_flag_t ff = 0;

		switch_rtp_read(fx->rtp, buf, &len, &pt, &ff, 0);

		if (switch_rtp_test_flag(fx->rtp, SWITCH_RTP_FLAG_PUMP)) {
			return 1;
		}

		switch_micro_sleep(2000);
	}

	return 0;
}

static int check_response(const uint8_t *raw, size_t raw_len, const unsigned char *txid,
						  switch_port_t expect_port, const char *expect_ip,
						  stun_result_t *result_out, const char *integrity_key,
						  int expect_integrity)
{
	stun_result_t result;

	if (parse_stun_result(raw, raw_len, &result) != 0) {
		return 0;
	}
	if (result.type != SWITCH_STUN_BINDING_RESPONSE) {
		return 0;
	}
	if (memcmp(result.id, txid, 12) != 0) {
		return 0;
	}
	if (!result.have_xor || strcmp(result.ip, expect_ip) != 0 || result.port != expect_port) {
		return 0;
	}
	if (integrity_key) {
		if (switch_stun_packet_verify_integrity(raw, (uint32_t) raw_len, integrity_key) != SWITCH_STATUS_SUCCESS) {
			return 0;
		}
		if (!result.have_integrity) {
			return 0;
		}
	} else if (expect_integrity != result.have_integrity) {
		return 0;
	}

	if (result_out) {
		*result_out = result;
	}

	return 1;
}

FST_CORE_BEGIN("./conf")
{
FST_SUITE_BEGIN(switch_rtp_ice)
{
FST_SETUP_BEGIN()
{
	fst_requires_module("mod_loopback");
}
FST_SETUP_END()

FST_TEARDOWN_BEGIN()
{
}
FST_TEARDOWN_END()

	FST_TEST_BEGIN(test_ice_pump_eligibility_and_activation_order)
	{
		ice_fixture_t fx;
		ice_t bad_ice;
		switch_status_t status;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 0, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_elig;
		}

		memset(&bad_ice, 0, sizeof(bad_ice));
		bad_ice.cand_idx[IPR_RTP] = 1;
		bad_ice.chosen[IPR_RTP] = 0;
		bad_ice.cands[0][IPR_RTP].con_addr = NULL;
		bad_ice.cands[0][IPR_RTP].con_port = 0;

		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &bad_ice);
		fst_xcheck(status == SWITCH_STATUS_FALSE, "activate_ice rejects vanilla candidate without addr/port");

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds with valid candidate");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) == 0, "pump not attached before first read");

		fst_xcheck(fixture_attach_pump(&fx), "pump attaches when ICE is active");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "PUMP flag set with ICE active");

		/* Re-activation after the pump is attached (re-INVITE) must not detach it. */
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "re-activate_ice succeeds while pump attached");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "pump stays attached across ICE re-activation");

		fst_xcheck(fixture_attach_pump(&fx), "pump still attached after another read");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "PUMP flag still set after read");

		/* Switching to a path that owns the socket detaches the pump. */
		switch_rtp_set_flag(fx.rtp, SWITCH_RTP_FLAG_VIDEO);
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) == 0, "VIDEO flag detaches pump");

	 done_elig:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_stun_binding_over_pump)
	{
		ice_fixture_t fx;
		uint8_t req[512];
		size_t req_len;
		unsigned char txid[12];
		uint8_t raw[2048];
		size_t raw_len = 0;
		struct sockaddr_in src;
		stun_result_t result;
		int got;
		switch_status_t status;
		int i;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 0, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_bind;
		}

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds");
		fst_xcheck(fixture_attach_pump(&fx), "pump attaches for ICE session");

		peer_drain_flush(fx.peer_rtp_fd);

		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706431u, 1, 1, NULL, txid);
		fst_xcheck(req_len >= 20, "STUN Binding Request built");
		fst_xcheck(sendto(fx.peer_rtp_fd, req, req_len, 0, (struct sockaddr *) &(struct sockaddr_in) {
					 .sin_family = AF_INET,
					 .sin_addr.s_addr = htonl(0x7f000001),
					 .sin_port = htons(fx.local_rtp_port)
				 }, sizeof(struct sockaddr_in)) == (ssize_t) req_len, "send STUN Binding Request");

		got = pump_wait_stun(fx.rtp, fx.peer_rtp_fd, SWITCH_STUN_BINDING_RESPONSE, txid, raw, &raw_len, &src, 2000);
		fst_xcheck(got, "pump forwarded STUN Binding Request and returned a response");
		if (got) {
			fst_xcheck(check_response(raw, raw_len, txid, fx.peer_rtp_port, g_ice_addr, &result, ICE_TEST_PWD_LOCAL, 1), "STUN Binding Response contents valid");
			fst_xcheck(ntohs(src.sin_port) == fx.local_rtp_port, "response came from RTP local port");
			fst_xcheck(src.sin_addr.s_addr == htonl(0x7f000001), "response came from loopback");
			fst_xcheck(switch_stun_packet_verify_integrity(raw, (uint32_t) raw_len, ICE_TEST_PWD_LOCAL) ==
					   SWITCH_STATUS_SUCCESS, "vanilla response carries valid MESSAGE-INTEGRITY");
		}
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "pump remains attached after STUN");

		/* Pump still forwards an ordinary RTP datagram after the ICE exchange. */
		{
			uint8_t rtp_pkt[12 + 4];
			uint32_t len = 0;
			switch_payload_t pt = 0;
			switch_frame_flag_t ff = 0;
			ssize_t sent;

			memset(rtp_pkt, 0, sizeof(rtp_pkt));
			rtp_pkt[0] = 0x80;
			rtp_pkt[1] = 0; /* PCMU */
			rtp_pkt[2] = 0;
			rtp_pkt[3] = 1;
			rtp_pkt[4] = 0;
			rtp_pkt[5] = 0;
			rtp_pkt[6] = 0;
			rtp_pkt[7] = 160;
			rtp_pkt[8] = 0x11;
			rtp_pkt[9] = 0x22;
			rtp_pkt[10] = 0x33;
			rtp_pkt[11] = 0x44;
			rtp_pkt[12] = 0x55;
			rtp_pkt[13] = 0x66;
			rtp_pkt[14] = 0x77;
			rtp_pkt[15] = 0x88;

			sent = sendto(fx.peer_rtp_fd, rtp_pkt, sizeof(rtp_pkt), 0,
						  (struct sockaddr *) &(struct sockaddr_in) {
							  .sin_family = AF_INET,
							  .sin_addr.s_addr = htonl(0x7f000001),
							  .sin_port = htons(fx.local_rtp_port)
						  }, sizeof(struct sockaddr_in));
			fst_xcheck(sent == (ssize_t) sizeof(rtp_pkt), "send RTP after ICE over pump");

			for (i = 0; i < 50; i++) {
				uint8_t buf[2048];

				len = sizeof(buf);
				pt = 0;
				ff = 0;
				status = switch_rtp_read(fx.rtp, buf, &len, &pt, &ff, 0);
				if (status == SWITCH_STATUS_SUCCESS && len == 4 && pt == 0 && memcmp(buf, "\x55\x66\x77\x88", 4) == 0) {
					break;
				}
				switch_micro_sleep(2000);
			}
			fst_xcheck(i < 50, "RTP payload delivered through pump while ICE active");
		}

	 done_bind:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_stun_integrity_over_pump)
	{
		ice_fixture_t fx;
		uint8_t req[512];
		size_t req_len;
		unsigned char txid_bad[12];
		unsigned char txid_wrong[12];
		unsigned char txid_good[12];
		uint8_t raw[2048];
		size_t raw_len = 0;
		struct sockaddr_in src;
		stun_result_t result;
		struct sockaddr_in local;
		int got;
		switch_status_t status;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 0, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_integrity;
		}

		switch_channel_set_variable(fx.channel, "ice_verify_message_integrity", "true");

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds with integrity verification");
		fst_xcheck(fixture_attach_pump(&fx), "pump attaches with integrity verification enabled");

		memset(&local, 0, sizeof(local));
		local.sin_family = AF_INET;
		local.sin_addr.s_addr = htonl(0x7f000001);
		local.sin_port = htons(fx.local_rtp_port);

		/* Unsigned Binding Request must be dropped before any ICE state changes. */
		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706431u, 1, 1, NULL, txid_bad);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(fx.peer_rtp_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send unsigned STUN Binding Request");
		got = pump_wait_stun(fx.rtp, fx.peer_rtp_fd, SWITCH_STUN_BINDING_RESPONSE, txid_bad, raw, &raw_len, &src, 300);
		fst_xcheck(!got, "unsigned STUN Binding Request is dropped");

		/* Wrong password must also be dropped. */
		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706431u, 1, 1, "wrongpass", txid_wrong);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(fx.peer_rtp_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send wrong-key STUN Binding Request");
		got = pump_wait_stun(fx.rtp, fx.peer_rtp_fd, SWITCH_STUN_BINDING_RESPONSE, txid_wrong, raw, &raw_len, &src, 300);
		fst_xcheck(!got, "wrong-key STUN Binding Request is dropped");

		/* Correctly signed Binding Request is accepted and answered with an integrity-protected response. */
		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706431u, 1, 1, ICE_TEST_PWD_LOCAL, txid_good);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(fx.peer_rtp_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send signed STUN Binding Request");
		got = pump_wait_stun(fx.rtp, fx.peer_rtp_fd, SWITCH_STUN_BINDING_RESPONSE, txid_good, raw, &raw_len, &src, 2000);
		fst_xcheck(got, "signed STUN Binding Request gets a response");
		if (got) {
			fst_xcheck(check_response(raw, raw_len, txid_good, fx.peer_rtp_port, g_ice_addr, &result, ICE_TEST_PWD_LOCAL, 1), "signed STUN response contents valid");
			fst_xcheck(ntohs(src.sin_port) == fx.local_rtp_port, "signed response came from RTP local port");
		}

	 done_integrity:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_google_jingle_over_pump)
	{
		ice_fixture_t fx;
		uint8_t req[512];
		size_t req_len;
		unsigned char txid[12];
		uint8_t raw[2048];
		size_t raw_len = 0;
		struct sockaddr_in src;
		struct sockaddr_in local;
		stun_result_t result;
		int got;
		switch_status_t status;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 0, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_jingle;
		}

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_GOOGLE_JINGLE, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds for ICE_GOOGLE_JINGLE");
		fst_xcheck(fixture_attach_pump(&fx), "pump attaches for ICE_GOOGLE_JINGLE session");

		memset(&local, 0, sizeof(local));
		local.sin_family = AF_INET;
		local.sin_addr.s_addr = htonl(0x7f000001);
		local.sin_port = htons(fx.local_rtp_port);

		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_JINGLE, 0, 0, 1, NULL, txid);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(fx.peer_rtp_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send jingle STUN Binding Request");

		got = pump_wait_stun(fx.rtp, fx.peer_rtp_fd, SWITCH_STUN_BINDING_RESPONSE, txid, raw, &raw_len, &src, 2000);
		fst_xcheck(got, "jingle STUN Binding Request gets a response over pump");
		if (got) {
			fst_xcheck(check_response(raw, raw_len, txid, fx.peer_rtp_port, g_ice_addr, &result, NULL, 0), "jingle response contents valid and unsigned");
			fst_xcheck(ntohs(src.sin_port) == fx.local_rtp_port, "jingle response came from RTP local port");
			if (result.have_username) {
				fst_check_string_equals(result.username, ICE_TEST_USER_JINGLE);
			} else {
				fst_xcheck(0, "jingle response carries USERNAME attribute");
			}
		}
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "pump remains attached for jingle ICE");

	 done_jingle:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_candidate_switch_from_staged_source)
	{
		ice_fixture_t fx;
		uint8_t req[512];
		size_t req_len;
		unsigned char txid[12];
		uint8_t raw[2048];
		size_t raw_len = 0;
		struct sockaddr_in src;
		struct sockaddr_in local;
		stun_result_t result;
		int peer2_fd = -1;
		switch_port_t peer2_port;
		int got;
		switch_status_t status;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 0, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_switch;
		}

		if (udp_bind_loopback(&peer2_fd) != 0) {
			fst_xcheck(0, "bind second peer socket failed");
			fixture_cleanup(&fx);
			goto done_switch;
		}
		peer2_port = udp_sock_port(peer2_fd);

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		add_ice_candidate(&fx.ice, 1, IPR_RTP, peer2_port, 2130706400u);
		fst_xcheck(fx.ice.cand_idx[IPR_RTP] == 2, "two RTP candidates configured");
		fst_xcheck(fx.ice.chosen[IPR_RTP] == 0, "initial candidate is peer 1");

		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds with two candidates");
		fst_xcheck(fixture_attach_pump(&fx), "pump attaches before candidate switch");

		memset(&local, 0, sizeof(local));
		local.sin_family = AF_INET;
		local.sin_addr.s_addr = htonl(0x7f000001);
		local.sin_port = htons(fx.local_rtp_port);

		/* Binding Request arrives from candidate 1 (a different port on the same host),
		 * carrying USE-CANDIDATE; the staged raw source address must drive the switch. */
		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706400u, 1, 1, NULL, txid);
		peer_drain_flush(peer2_fd);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(peer2_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send STUN from alternate candidate");

		got = pump_wait_stun(fx.rtp, peer2_fd, SWITCH_STUN_BINDING_RESPONSE, txid, raw, &raw_len, &src, 2000);
		fst_xcheck(got, "response sent back to alternate candidate source address");
		if (got) {
			fst_xcheck(check_response(raw, raw_len, txid, peer2_port, g_ice_addr, &result, ICE_TEST_PWD_LOCAL, 1), "alternate-candidate response contents valid");
			fst_xcheck(ntohs(src.sin_port) == fx.local_rtp_port, "response came from RTP local port");
		}

		fst_xcheck(fx.ice.cands[1][IPR_RTP].use_candidate == 1, "USE-CANDIDATE flagged candidate 1");
		fst_xcheck(fx.ice.cands[0][IPR_RTP].use_candidate == 0, "candidate 0 not flagged");
		fst_xcheck(fx.ice.chosen[IPR_RTP] == 1, "chosen candidate switched based on source address");
		fst_xcheck(fx.ice.cands[1][IPR_RTP].con_port == peer2_port, "chosen candidate port updated from source");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "pump remains attached after switch");

	 done_switch:
		if (peer2_fd >= 0) {
			close(peer2_fd);
		}
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_rtcp_stun_over_pump)
	{
		ice_fixture_t fx;
		uint8_t req[512];
		size_t req_len;
		unsigned char txid[12];
		uint8_t raw[2048];
		size_t raw_len = 0;
		struct sockaddr_in src;
		struct sockaddr_in local;
		stun_result_t result;
		int got;
		switch_status_t status;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 1, 0) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_rtcp;
		}

		ice_params_init(&fx.ice, fx.peer_rtp_port, fx.peer_rtcp_port);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate RTP ICE");
		status = activate_ice(fx.rtp, IPR_RTCP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate RTCP ICE");
		fst_xcheck(fixture_attach_pump(&fx), "pump attaches to RTP and RTCP sockets");

		memset(&local, 0, sizeof(local));
		local.sin_family = AF_INET;
		local.sin_addr.s_addr = htonl(0x7f000001);
		local.sin_port = htons((uint16_t) (fx.local_rtp_port + 1));

		req_len = build_stun_request(req, sizeof(req), ICE_TEST_USER_RTP, 2130706430u, 1, 1, NULL, txid);
		peer_drain_flush(fx.peer_rtcp_fd);
		peer_drain_flush(fx.peer_rtp_fd);
		fst_xcheck(sendto(fx.peer_rtcp_fd, req, req_len, 0, (struct sockaddr *) &local, sizeof(local)) ==
				   (ssize_t) req_len, "send STUN Binding Request to RTCP port");

		got = pump_wait_stun(fx.rtp, fx.peer_rtcp_fd, SWITCH_STUN_BINDING_RESPONSE, txid, raw, &raw_len, &src, 2000);
		fst_xcheck(got, "pump forwarded RTCP STUN and returned a response");
		if (got) {
			fst_xcheck(check_response(raw, raw_len, txid, fx.peer_rtcp_port, g_ice_addr, &result,
									  ICE_TEST_PWD_LOCAL, 1), "RTCP STUN response contents valid");
			fst_xcheck(ntohs(src.sin_port) == (uint16_t) (fx.local_rtp_port + 1), "response came from RTCP local port");
			fst_xcheck(src.sin_addr.s_addr == htonl(0x7f000001), "RTCP response came from loopback");
		}
		fst_xcheck(fx.ice.cands[0][IPR_RTCP].use_candidate == 1, "RTCP candidate flagged USE-CANDIDATE");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) != 0, "pump remains attached for RTCP ICE");

	 done_rtcp:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

	FST_TEST_BEGIN(test_ice_rtcp_mux_excluded_from_pump)
	{
		ice_fixture_t fx;
		switch_status_t status;
		int i;

		memset(&fx, 0, sizeof(fx));
		fx.peer_rtp_fd = -1;
		fx.peer_rtcp_fd = -1;

		if (fixture_init(&fx, 1, 1) != 0) {
			fst_xcheck(0, "fixture_init failed");
			fixture_cleanup(&fx);
			goto done_mux;
		}

		ice_params_init(&fx.ice, fx.peer_rtp_port, 0);
		status = activate_ice(fx.rtp, IPR_RTP, ICE_VANILLA, &fx.ice);
		fst_xcheck(status == SWITCH_STATUS_SUCCESS, "activate_ice succeeds with RTCP-MUX");
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_RTCP_MUX) != 0, "RTCP_MUX flag set");

		for (i = 0; i < 3; i++) {
			uint8_t buf[2048];
			uint32_t len = sizeof(buf);
			switch_payload_t pt = 0;
			switch_frame_flag_t ff = 0;

			switch_rtp_read(fx.rtp, buf, &len, &pt, &ff, 0);
		}
		fst_xcheck(switch_rtp_test_flag(fx.rtp, SWITCH_RTP_FLAG_PUMP) == 0,
				   "RTCP-MUX session is not attached to pump even with ICE");

	 done_mux:
		fixture_cleanup(&fx);
	}
	FST_TEST_END()

}
FST_SUITE_END()
}
FST_CORE_END()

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
