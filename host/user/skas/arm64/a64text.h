/* xnu-um arm64: changed copies of user text pages (a64text.c). SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef UM_A64TEXT_H
#define UM_A64TEXT_H
#include <stdint.h>
struct um_hostops;
void um_a64_text_init(struct um_hostops *ops);
int64_t um_a64_text_copy(uint64_t pa, const void *page);
int64_t um_a64_text_sites(const uint8_t uuid[16], uint64_t size, uint32_t *site, uint32_t n);
/* For an executable mapping of [pa, pa + size) of the file window or guest RAM: how many bytes from pa on come from one
   place. *fd and *off are changed if that is the copy (then one page), else left alone. pa and size are multiples of 16
   KiB. */
uint64_t um_a64_text_run(uint64_t pa, uint64_t size, int *fd, uint64_t *off);
int um_a64_text_has(uint64_t pa);       /* the page has a changed copy */
uint32_t um_a64_text_count(void);       /* copies in use */
#endif
