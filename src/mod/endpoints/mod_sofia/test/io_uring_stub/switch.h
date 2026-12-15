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
 * Minimal FreeSWITCH logging shim for the standalone packet io_uring tport
 * smoke test.  The shim sources only use switch_log_printf(); compiling them
 * against this header keeps the test independent of libfreeswitch.
 */
#ifndef SWITCH_H
#define SWITCH_H
#include <stddef.h>
#define SWITCH_CHANNEL_LOG 0
#define SWITCH_LOG_WARNING 3
#define SWITCH_LOG_INFO 4
#define SWITCH_DECLARE(x) x
int switch_log_printf(int channel, int level, const char *fmt, ...);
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
