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
 * switch_media_plane_wake.h -- internal per-session media-plane wake object.
 */
#ifndef SWITCH_MEDIA_PLANE_WAKE_H
#define SWITCH_MEDIA_PLANE_WAKE_H

#include <switch.h>
#include <stdint.h>

SWITCH_BEGIN_EXTERN_C

#ifndef SMP_PENDING_BREAK
#define SMP_PENDING_BREAK (1u << 0)
#endif
#ifndef SMP_PENDING_KILL
#define SMP_PENDING_KILL (1u << 1)
#endif
#ifndef SMP_PENDING_CONTROL
#define SMP_PENDING_CONTROL (1u << 5)
#endif
#ifndef SMP_PENDING_RTCP_EVENT
#define SMP_PENDING_RTCP_EVENT (1u << 2)
#endif
#ifndef SMP_PENDING_FAULT
#define SMP_PENDING_FAULT (1u << 3)
#endif

typedef struct smp_wake smp_wake_t;

void switch_core_session_media_plane_wake_ensure(switch_core_session_t *session);
smp_wake_t *switch_core_session_media_plane_wake_handle(switch_core_session_t *session);
void switch_core_session_media_plane_wake_arm(switch_core_session_t *session, int armed);
int switch_core_session_media_plane_wake_wait(switch_core_session_t *session, int timeout_ms);
void switch_core_session_media_plane_wake_signal(switch_core_session_t *session, uint32_t pending, uint32_t fault);
uint32_t switch_core_session_media_plane_wake_consume(switch_core_session_t *session, uint32_t *faults);
void switch_rtp_media_plane_bind_leg_handle(switch_rtp_t *rtp_session, void *leg_handle);
uint32_t switch_rtp_media_plane_pending(switch_rtp_t *rtp_session);
uint32_t switch_core_session_media_plane_pending_events(switch_core_session_t *session);
int switch_media_plane_coordinator_tick_ms(void);
SWITCH_DECLARE(void) switch_media_plane_leg_set_media_timeout(void *leg_handle, uint32_t ms);
SWITCH_DECLARE(switch_status_t) switch_rtp_media_plane_export_and_wait(switch_rtp_t *rtp_session,
																	 switch_rtp_media_plane_info_t *info);
switch_status_t switch_media_plane_add_pair_wake(const switch_rtp_media_plane_info_t *a,
												 const switch_rtp_media_plane_info_t *b,
												 uint32_t pair_token,
												 smp_wake_t *wake_a, smp_wake_t *wake_b,
												 switch_media_plane_pair_t **out_pair);

SWITCH_END_EXTERN_C

#endif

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
