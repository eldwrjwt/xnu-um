/*
 * Copyright (c) 2000 Apple Computer, Inc. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. The rights granted to you under the License
 * may not be used to create, or enable the creation or redistribution of,
 * unlawful or unlicensed copies of an Apple operating system, or to
 * circumvent, violate, or enable the circumvention or violation of, any
 * terms of an Apple operating system software license agreement.
 *
 * Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*      Copyright (c) 1992 NeXT Computer, Inc.  All rights reserved.
 *
 * km.m - kernel keyboard/monitor module, procedural interface.
 */
/*
 * xnu-um console tty (the "km" device behind /dev/console): replaces bsd/dev/i386/km.c (xnu-12377.121.6).
 * Modifications Copyright (c) 2026 xnu-um contributors (tty agent); the modifications are also offered under
 * SPDX-License-Identifier: BSD-2-Clause-Patent.
 * UM-COMPONENT: bsd
 *
 * The console is the host terminal (hostops console_write / console_read, x86_64/um_serial.c). What differs
 * from km.c, and why:
 *  - Output: the line discipline's bytes go to the host unchanged through um_console_out(). km.c masked
 *    every byte with 0x7f (no UTF-8) and sent it through console_write(), whose _cnputc adds '\r' before
 *    each '\n' again (ONLCR has already done that).
 *  - Input: cons_cinput() passes the byte as unsigned char. km.c passed a (signed) char, which l_rint
 *    sign-extends: any byte >= 0x80 (UTF-8) then carries TTY_ERRORMASK bits, which ttyinput() reads as a
 *    BREAK, so BRKINT flushed the queues and sent SIGINT.
 *  - Window size: the host terminal's (hostops v6 console_winsize, P-T2), else the boot-args um_tty_rows /
 *    um_tty_cols (tools/run-macos.sh passes them), else 24x80. When the host has a terminal, it is polled
 *    4 times a second while the console is open; when the host size changes, t_winsize is set to it and the
 *    foreground process group gets SIGWINCH, as a terminal emulator's TIOCSWINSZ does. TIOCSWINSZ is allowed
 *    (km.c returned EINVAL), so `stty rows R cols C` works too; it holds until the host size changes again.
 *  - t_dev is /dev/console's device number (0, 0) instead of km's (12, 0) (with um_tty_cons.c), so ps names
 *    the controlling terminal "console" instead of "??".
 *  - No video console probing (PE_current_console), no O_POPUP.
 * Everything else (open/close/read/write/ioctl through linesw, CLOCAL forced, carrier always on, the
 * deferred-output timeout) is km.c's.
 */
#if defined(__x86_64__)

#include <sys/param.h>
#include <sys/tty.h>

#include <machine/cons.h>
#include <sys/conf.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/fcntl.h>          /* for kmopen */
#include <sys/errno.h>
#include <sys/proc.h>           /* for kmopen */
#include <sys/signalvar.h>      /* tty_pgsignal_locked (P-T2 SIGWINCH) */
#include <sys/msgbuf.h>
#include <sys/time.h>
#include <dev/kmreg_com.h>
#include <pexpert/pexpert.h>

extern int hz;

extern void console_write_char(char);
extern void um_console_out(const char *buf, unsigned long len);   /* x86_64/um_serial.c */
extern int um_console_winsize(unsigned short *rows, unsigned short *cols); /* x86_64/um_serial.c, P-T2 */

void    kminit(void);
void    cons_cinput(char ch);

struct tty *km_tty[1] = { 0 };
int initialized = 0;

static int kmoutput(struct tty *tp);
static void kmstart(struct tty *tp);

/*
 * t_dev of the console tty: /dev/console's own device number (cdevsw[0], cn*), not km's (12, 0), so the session's
 * s_ttydev / kinfo_proc e_tdev name /dev/console (ps: TT "console"). um_tty_cons.c reaches km through (12, 0).
 */
#define UM_CONS_DEV makedev(0, 0)

static unsigned short um_tty_rows = 24, um_tty_cols = 80;

/* P-T2: host terminal size polling. um_wsz_last = the host size last applied (rows << 16 | cols); 0 = none yet */
#define UM_WSZ_POLL_TICKS (hz / 4)
static uint32_t um_wsz_last;
static int um_wsz_polling;      /* the timeout is armed (from the first open on; only if the host has a terminal) */

static void
um_wsz_poll(void *arg)
{
	struct tty *tp = (struct tty *)arg;
	unsigned short r, c;

	if (um_console_winsize(&r, &c) == 0) {
		uint32_t cur = ((uint32_t)r << 16) | c;

		tty_lock(tp);
		if (cur != um_wsz_last) {
			um_wsz_last = cur;
			if ((tp->t_state & TS_ISOPEN) &&
			    (tp->t_winsize.ws_row != r || tp->t_winsize.ws_col != c)) {
				tp->t_winsize.ws_row = r;
				tp->t_winsize.ws_col = c;
				tty_pgsignal_locked(tp, SIGWINCH, 1);
			}
		}
		tty_unlock(tp);
	}
	timeout(um_wsz_poll, arg, UM_WSZ_POLL_TICKS);
}

void
kminit(void)
{
	unsigned int v;

	km_tty[0] = ttymalloc();
	km_tty[0]->t_dev = UM_CONS_DEV;
	if (PE_parse_boot_argn("um_tty_rows", &v, sizeof(v)) && v > 0 && v < 10000) {
		um_tty_rows = (unsigned short)v;
	}
	if (PE_parse_boot_argn("um_tty_cols", &v, sizeof(v)) && v > 0 && v < 10000) {
		um_tty_cols = (unsigned short)v;
	}
	initialized = 1;
}

int
kmopen(dev_t dev, int flag, __unused int devtype, proc_t pp)
{
	int unit;
	struct tty *tp;
	int ret;

	unit = minor(dev);
	if (unit >= 1) {
		return ENXIO;
	}

	tp = km_tty[unit];

	tty_lock(tp);

	tp->t_oproc = kmstart;
	tp->t_param = NULL;
	tp->t_dev = UM_CONS_DEV;

	if (!(tp->t_state & TS_ISOPEN)) {
		tp->t_iflag = TTYDEF_IFLAG;
		tp->t_oflag = TTYDEF_OFLAG;
		tp->t_cflag = (CREAD | CS8 | CLOCAL);
		tp->t_lflag = TTYDEF_LFLAG;
		tp->t_ispeed = tp->t_ospeed = TTYDEF_SPEED;
		termioschars(&tp->t_termios);
		ttsetwater(tp);
	} else if ((tp->t_state & TS_XCLUDE) && proc_suser(pp)) {
		ret = EBUSY;
		goto out;
	}

	tp->t_state |= TS_CARR_ON; /* lie and say carrier exists and is on. */

	ret = ((*linesw[tp->t_line].l_open)(UM_CONS_DEV, tp));
	/*
	 * ttyopen() clears t_winsize on the first open: give it the host terminal's size. A size set with
	 * TIOCSWINSZ stays until the last close.
	 */
	if (ret == 0 && tp->t_winsize.ws_row == 0 && tp->t_winsize.ws_col == 0) {
		unsigned short r, c;

		if (um_console_winsize(&r, &c) == 0) {
			um_wsz_last = ((uint32_t)r << 16) | c;
		} else {
			r = um_tty_rows;
			c = um_tty_cols;
		}
		tp->t_winsize.ws_row = r;
		tp->t_winsize.ws_col = c;
	}
	if (ret == 0 && !um_wsz_polling && um_wsz_last != 0) {
		um_wsz_polling = 1;     /* the host has a terminal: follow its size from now on */
		timeout(um_wsz_poll, tp, UM_WSZ_POLL_TICKS);
	}

out:
	tty_unlock(tp);

	return ret;
}

int
kmclose(dev_t dev, int flag, __unused int mode, __unused proc_t p)
{
	int ret;
	struct tty *tp = km_tty[minor(dev)];

	tty_lock(tp);
	ret = (*linesw[tp->t_line].l_close)(tp, flag);
	ttyclose(tp);
	tty_unlock(tp);

	return ret;
}

int
kmread(dev_t dev, struct uio *uio, int ioflag)
{
	int ret;
	struct tty *tp = km_tty[minor(dev)];

	tty_lock(tp);
	ret = (*linesw[tp->t_line].l_read)(tp, uio, ioflag);
	tty_unlock(tp);

	return ret;
}

int
kmwrite(dev_t dev, struct uio *uio, int ioflag)
{
	int ret;
	struct tty *tp = km_tty[minor(dev)];

	tty_lock(tp);
	ret = (*linesw[tp->t_line].l_write)(tp, uio, ioflag);
	tty_unlock(tp);

	return ret;
}

int
kmioctl(dev_t dev, u_long cmd, caddr_t data, int flag, proc_t p)
{
	int error = 0;
	struct tty *tp = km_tty[minor(dev)];
	struct winsize *wp;

	tty_lock(tp);

	switch (cmd) {
	case KMIOCSIZE:
		wp = (struct winsize *)data;
		*wp = tp->t_winsize;
		break;

	/* Bodge in the CLOCAL flag as the km device is always local */
	case TIOCSETA_32:
	case TIOCSETAW_32:
	case TIOCSETAF_32:
	{
		struct termios32 *t = (struct termios32 *)data;
		t->c_cflag |= CLOCAL;
		/* No Break */
	}
		goto fallthrough;
	case TIOCSETA_64:
	case TIOCSETAW_64:
	case TIOCSETAF_64:
	{
		struct user_termios *t = (struct user_termios *)data;
		t->c_cflag |= CLOCAL;
		/* No Break */
	}
fallthrough:
	default:
		/* TIOCSWINSZ / TIOCGWINSZ included: ttioctl_locked keeps t_winsize and signals SIGWINCH */
		error = (*linesw[tp->t_line].l_ioctl)(tp, cmd, data, flag, p);
		if (ENOTTY != error) {
			break;
		}
		error = ttioctl_locked(tp, cmd, data, flag, p);
		break;
	}

	tty_unlock(tp);

	return error;
}

/*
 * kmputc: one character to the console (callers outside the tty layer). '\n' gets a '\r' before it, as in km.c.
 */
int
kmputc(__unused dev_t dev, char c)
{
	if (initialized) {
		if (c == '\n') {
			console_write_char('\r');
		}
		console_write_char(c);
	}

	return 0;
}

/*
 * t_oproc for this driver; called from within the line discipline
 *
 * Locks:	Assumes tp is locked on entry, remains locked on exit
 */
static void
kmstart(struct tty *tp)
{
	if (tp->t_state & (TS_TIMEOUT | TS_BUSY | TS_TTSTOP)) {
		goto out;
	}
	if (tp->t_outq.c_cc == 0) {
		goto out;
	}
	tp->t_state |= TS_BUSY;
	kmoutput(tp);
	return;

out:
	(*linesw[tp->t_line].l_start)(tp);
	return;
}

static void
kmtimeout(void *arg)
{
	struct tty      *tp = (struct tty *)arg;

	tty_lock(tp);
	(void)kmoutput(tp);
	tty_unlock(tp);
}

/*
 * kmoutput: drain the output queue to the host console, bytes unchanged.
 *
 * Locks:	Assumes tp is locked on entry, remains locked on exit
 */
static int
kmoutput(struct tty *tp)
{
	unsigned char   buf[256];
	int             cc;

	while (tp->t_outq.c_cc > 0) {
		cc = ndqb(&tp->t_outq, 0);
		if (cc == 0) {
			break;
		}
		cc = min(cc, (int)sizeof(buf));
		(void) q_to_b(&tp->t_outq, buf, cc);
		um_console_out((const char *)buf, (unsigned long)cc);
	}
	if (tp->t_outq.c_cc > 0) {
		timeout(kmtimeout, tp, hz);
	}
	tp->t_state &= ~TS_BUSY;
	/* Start the output processing for the line discipline */
	(*linesw[tp->t_line].l_start)(tp);

	return 0;
}

/*
 * cons_cinput: a character from the polled serial console (osfmk/console/serial_general.c
 * serial_keyboard_poll) into the line discipline.
 *
 * Locks:       Assumes that the tty_lock() is NOT held on the tp.
 */
void
cons_cinput(char ch)
{
	struct tty *tp = km_tty[0];     /* XXX */

	tty_lock(tp);
	(*linesw[tp->t_line].l_rint)((unsigned char)ch, tp);
	tty_unlock(tp);
}

#endif /* __x86_64__ */
