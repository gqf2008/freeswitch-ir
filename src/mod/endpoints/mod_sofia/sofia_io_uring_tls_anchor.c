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
 * sofia_io_uring_tls_anchor.c -- strong OpenSSL references for static TLS
 * links.  The packet io_uring TLS shim resolves OpenSSL through weak
 * pointers so no-TLS builds keep zero TLS support; a static libsofia archive
 * alone would not necessarily extract all OpenSSL archive members.  This
 * translation unit is compiled only for Linux TLS builds and referenced from
 * sipu_tls_resolve_api() so every table symbol is strongly anchored.
 */
#if defined(__linux__)

#include <stdint.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/err.h>

static volatile void *g_sipu_tls_anchors[18];

void sipu_tls_static_anchor(void)
{
	g_sipu_tls_anchors[0] = (void *) (uintptr_t) BIO_s_mem;
	g_sipu_tls_anchors[1] = (void *) (uintptr_t) BIO_new;
	g_sipu_tls_anchors[2] = (void *) (uintptr_t) BIO_free;
	g_sipu_tls_anchors[3] = (void *) (uintptr_t) BIO_read;
	g_sipu_tls_anchors[4] = (void *) (uintptr_t) BIO_write;
	g_sipu_tls_anchors[5] = (void *) (uintptr_t) BIO_ctrl;
	g_sipu_tls_anchors[6] = (void *) (uintptr_t) SSL_set_bio;
	g_sipu_tls_anchors[7] = (void *) (uintptr_t) SSL_read;
	g_sipu_tls_anchors[8] = (void *) (uintptr_t) SSL_write;
	g_sipu_tls_anchors[9] = (void *) (uintptr_t) SSL_get_error;
	g_sipu_tls_anchors[10] = (void *) (uintptr_t) SSL_pending;
	g_sipu_tls_anchors[11] = (void *) (uintptr_t) SSL_shutdown;
	g_sipu_tls_anchors[12] = (void *) (uintptr_t) SSL_get_shutdown;
	g_sipu_tls_anchors[13] = (void *) (uintptr_t) SSL_is_init_finished;
	g_sipu_tls_anchors[14] = (void *) (uintptr_t) SSL_free;
	g_sipu_tls_anchors[15] = (void *) (uintptr_t) SSL_CTX_free;
	g_sipu_tls_anchors[16] = (void *) (uintptr_t) SSL_CTX_up_ref;
	g_sipu_tls_anchors[17] = (void *) (uintptr_t) ERR_clear_error;
}

#endif /* __linux__ */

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
