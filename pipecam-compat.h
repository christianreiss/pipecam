/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Out-of-tree build compatibility for pipecam.
 *
 * The driver is written against the current mainline API.  This header is
 * force-included by the out-of-tree Makefile and papers over the few API
 * differences on older kernels, so that pipecam.c itself can stay identical
 * to the upstream submission.  It is not part of the upstream patch.
 */
#ifndef PIPECAM_COMPAT_H
#define PIPECAM_COMPAT_H

#include <linux/slab.h>

/* kzalloc_obj() arrived in Linux 7.0. */
#ifndef kzalloc_obj
#define kzalloc_obj(P) kzalloc(sizeof(P), GFP_KERNEL)
#endif

#endif /* PIPECAM_COMPAT_H */
