/*
 * FreeSWITCH Modular Media Switching Software Library / Soft-Switch Application
 * Copyright (C) 2005-2025, Anthony Minessale II <anthm@freeswitch.org>
 *
 * Version: MPL 1.1
 *
 * The contents of this file are subject to the Mozilla Public License Version
 * 1.1 (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 * http://www.mozilla.org/MPL/
 *
 * switch_rtp_pvt.h -- RTP private controls shared between core and switch_rtp.c
 */

#ifndef SWITCH_RTP_PVT_H
#define SWITCH_RTP_PVT_H

#include <switch.h>

#if defined(__GNUC__) || defined(__clang__)
#define SWITCH_RTP_PUMP_HIDDEN __attribute__((visibility("hidden")))
#else
#define SWITCH_RTP_PUMP_HIDDEN
#endif

SWITCH_BEGIN_EXTERN_C

/* rtp-pump-mode: 0 = off, 1 = timer driven, 2 = relay (packet driven) */
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_set_pump_mode(int mode);

/* rtp-pump-tx: 0 = off, 1 = proxy/passthru only, 2 = all sends */
SWITCH_RTP_PUMP_HIDDEN void switch_rtp_set_pump_tx_mode(int mode);

SWITCH_END_EXTERN_C

#endif /* SWITCH_RTP_PVT_H */
