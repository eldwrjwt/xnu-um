/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * What host.c does for its arm64 programs: svc #0x80 with the number in x16. 1 (exit) and 4 (write) as on Darwin. */
#ifndef PAGES_SERV_H
#define PAGES_SERV_H
#define SERV_EXIT 1
#define SERV_WRITE 4
#define SERV_THREAD 0x7001	/* fn, argument, top of the stack: a new thread; it ends when fn returns */
#define SERV_JOIN 0x7002	/* wait for all of them */
#define SERV_MEMORY 0x7003	/* address, size, right: new zero pages there */
#define SERV_RIGHT 0x7004	/* address, size, right: for existing pages. Waits until every thread has left translated code once */
#define SERV_FAULT 0x7005	/* the next refused access of this thread is noted and stepped over; x0: where its struct fault goes */
#define SERV_MODE 0x7006	/* 1: guest addresses are not host addresses */
#define SERV_MOVE 0x7007	/* address of memory of one page: it gets other host memory, with the same contents. Where guest addresses are host addresses: nothing */
#define SERV_COPY 0x7008	/* to, from, size (256 at most): copied by the host as a system call does it. x0: 1, or 0 when it was refused */
#define SERV_FORK 0x7009	/* address of memory of one page: a child copies out of and into it, moves it, looks again and ends. x0: 1 when all was right */
enum { RIGHT_NONE, RIGHT_READ, RIGHT_WRITE };	/* RIGHT_WRITE: and to read */
struct fault { unsigned long long count, addr, write, pc, x[31], sp; };
#endif
