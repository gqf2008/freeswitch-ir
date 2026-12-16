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
 * switch_channel_pvt.h -- internal lock-free channel flag view for the
 * fast media-plane bridge coordinator.
 */
#ifndef SWITCH_CHANNEL_PVT_H
#define SWITCH_CHANNEL_PVT_H

#include <switch.h>
#include <stdint.h>

SWITCH_BEGIN_EXTERN_C

#define SWITCH_CHANNEL_COORD_FLAG_TRANSFER  (1u << 0)
#define SWITCH_CHANNEL_COORD_FLAG_NOT_READY (1u << 1)

SWITCH_DECLARE(uint32_t) switch_channel_test_coord_flags(switch_channel_t *channel);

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
