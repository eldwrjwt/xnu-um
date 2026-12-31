/*
 * xnu-um loader internals.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#ifndef UM_LOADER_INT_H
#define UM_LOADER_INT_H
#include "loader.h"
#include <stddef.h>
#include <stdint.h>

void um_seterr(char *err, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int um_parse_header(struct um_image *im, char *err, size_t errlen);
int um_seg_is_pagezero(const struct um_seg *g);
uint32_t um_host_cputype(void);

/* fixups.c-backed appliers (apply.c) */
int um_apply_chained(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen);
int um_apply_dyldinfo(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen);
int um_apply_relocs(struct um_image *im, const struct um_load_opts *o, char *err, size_t errlen);
/* resolve a bind; returns 0 ok (value in *out), -1 missing */
int um_resolve(struct um_image *im, int32_t lib_ordinal, const char *name, int weak, uint64_t *out);
uint64_t um_image_mh_rt(const struct um_image *im);
void *um_image_ptr(struct um_image *im, uint64_t vmaddr, uint64_t len); /* runtime ptr for unslid vmaddr */
/* island allocation (stubs / GOT slots near the image); NULL when full */
uint8_t *um_island_alloc(struct um_image *im, uint64_t size);
/* run address of host bytes inside an image's mapping (adds run_delta) */
uint64_t um_image_run_of(const struct um_image *im, const void *p);

#endif
