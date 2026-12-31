#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Scripted RFB 3.8 client for the xnu-um display0 viewer socket (host/backends/display/vnc.c).

  python3 -I tests/gpu/vnc_client.py SOCKET [options] [ACTION ...]

Connects to the unix socket (never TCP), does the RFB handshake (security None), asks for the whole screen,
then runs the actions in order and writes the screen as PNG wherever asked:

  png:FILE            write the current framebuffer (with the cursor composited) as PNG
  wait:SEC            keep the connection, request incremental updates and apply them for SEC seconds
  move:X,Y            pointer to X,Y (absolute)
  click:X,Y           move, press and release the left button
  rclick:X,Y          the same with the right button
  scroll:N            N wheel notches (negative: down)
  dclick:X,Y[,MS]     double click: two left clicks MS ms apart (default 120; press to press)
  drag:X1,Y1,X2,Y2[,N]  press the left button at X1,Y1, move to X2,Y2 in N steps (default 20, 30 ms each), release
  down:X,Y, up:X,Y    move, then press or release the left button only
  hold:NAME,SEC       press one key, keep it down SEC seconds (one key-down: the guest does the auto-repeat), release
  settle:MAX[,MS[,PX]]  wait until the screen settles: no MS ms (default 3000) with more than PX damaged pixels
                      (default 20000, so a blinking caret does not count), at most MAX seconds. Use it after a
                      full-screen toggle, a Space switch or an app launch: macOS drops keys typed while a Space
                      transition animates (boots 165, 171: every key reached IOHIDFamily, the window server lost them)
  type:TEXT           type TEXT ('\\n' is Return, '\\t' Tab, '\\b' BackSpace). Each character goes as its keysym
                      (Latin-1, or Unicode 0x1000000+cp), with the modifiers a US (default) or German (--kbd de)
                      client keyboard would hold for it: e.g. --kbd de sends '/' as Shift+'/', '@' as AltGr+'@' 
  key:NAME[+NAME..]   press a chord and release it, e.g. key:Super_L+a, key:Return, key:Left, key:F5
  keydown:NAME, keyup:NAME   press or release one key (hold a modifier across other actions)
  idle:SEC            like wait, and print the bytes and updates received (measure an attached idle viewer)
  cut:TEXT            set the client clipboard (classic ClientCutText, Latin-1; '?' for anything else)
  cutx:TEXT           --xclip: announce a UTF-8 clipboard (Extended Clipboard notify; the server requests it)
  cutxp:TEXT          --xclip: send a UTF-8 clipboard unsolicited (Extended Clipboard provide)
  cutxhex:HEX         --xclip: provide these raw bytes as the text (invalid UTF-8 tests)
  cutn:N              classic ClientCutText of N bytes of 'a' (size cap tests)
  xraw:HEX            a ClientCutText with a negative length and this payload (malformed-message tests)
  clipwait:SEC        pump until the server sends a clipboard (or SEC); prints it (escaped) and its size
  setsize:W,H         --extdesk: SetDesktopSize W x H (one screen)
  setsizeraw:HEX      --extdesk: a SetDesktopSize message of these raw bytes after the type (malformed-message tests)
  sizewait:SEC        pump until the server answers a SetDesktopSize (ExtendedDesktopSize reason 1) or SEC, then
                      until the framebuffer has the answered size (or SEC); prints the status and the size
  TEXT is unescaped like type ('\\n', '\\u20ac', ...)

Options: --enc raw|hextile|zrle (preferred encoding, default hextile; zrle falls back to hextile), --kbd us|de, --nocursor (do not offer the Cursor
pseudo-encoding: the server blends the cursor), --format 32|16 (ask for a 16 bpp pixel format to exercise
conversion), --xclip (offer the Extended Clipboard pseudo-encoding: UTF-8 clipboard), --extdesk (offer
ExtendedDesktopSize: the viewer may set the size), --quiet.
Prints one summary line per action. Exit 0 when the handshake and the first frame worked.
"""
import os
import select
import zlib
import socket
import struct
import sys
import time
import zlib

KEYSYMS = {
    'BackSpace': 0xff08, 'Tab': 0xff09, 'Return': 0xff0d, 'Escape': 0xff1b, 'Delete': 0xffff,
    'Home': 0xff50, 'Left': 0xff51, 'Up': 0xff52, 'Right': 0xff53, 'Down': 0xff54,
    'Page_Up': 0xff55, 'Page_Down': 0xff56, 'End': 0xff57, 'Insert': 0xff63,
    'Shift_L': 0xffe1, 'Shift_R': 0xffe2, 'Control_L': 0xffe3, 'Control_R': 0xffe4,
    'Caps_Lock': 0xffe5, 'Meta_L': 0xffe7, 'Meta_R': 0xffe8, 'Alt_L': 0xffe9, 'Alt_R': 0xffea,
    'Super_L': 0xffeb, 'Super_R': 0xffec, 'KP_Enter': 0xff8d, 'space': 0x20,
}
for i in range(12):
    KEYSYMS['F%d' % (i + 1)] = 0xffbe + i


XC_TEXT, XC_CAPS, XC_REQUEST, XC_PEEK, XC_NOTIFY, XC_PROVIDE = 1, 1 << 24, 1 << 25, 1 << 26, 1 << 27, 1 << 28


class Rfb:
    def __init__(self, path, enc='hextile', cursor=True, bpp=32, quiet=False, xclip=False, extdesk=False):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(30)
        self.s.connect(path)
        self.quiet = quiet
        self.rx = 0
        self.updates = 0
        self.rects = 0
        self.cursor = None  # (hx, hy, w, h, rgb bytes, mask bytes)
        self.px = self.py = 0
        self.buttons = 0
        self.dmg = []   # (monotonic time, damaged pixels) per framebuffer update
        self.xclip = xclip
        self.scaps = 0          # the server's Extended Clipboard caps
        self.clip = None        # last clipboard from the server: (kind, text)
        self.clip_n = 0
        self.mine = None        # Extended Clipboard: the text we announced
        self.xdesk = []         # ExtendedDesktopSize rects: (reason, status, w, h, screens)
        v = self.recvn(12)
        if not v.startswith(b'RFB 003.'):
            raise SystemExit('not an RFB server: %r' % v)
        self.s.sendall(b'RFB 003.008\n')
        n = self.recvn(1)[0]
        if n == 0:
            raise SystemExit('server refused: %r' % self.reason())
        types = self.recvn(n)
        if 1 not in types:
            raise SystemExit('no security type None offered: %r' % list(types))
        self.s.sendall(b'\x01')
        if struct.unpack('>I', self.recvn(4))[0] != 0:
            raise SystemExit('security failed: %r' % self.reason())
        self.s.sendall(b'\x01')  # shared
        w, h = struct.unpack('>HH', self.recvn(4))
        self.spf = self.recvn(16)
        nl = struct.unpack('>I', self.recvn(4))[0]
        self.name = self.recvn(nl).decode('utf-8', 'replace')
        self.w, self.h = w, h
        self.fb = bytearray(w * h * 3)
        self.bpp = bpp
        if bpp == 16:   # RGB565 little endian
            pf = struct.pack('>BBBBHHHBBBxxx', 16, 16, 0, 1, 31, 63, 31, 11, 5, 0)
            self.s.sendall(b'\x00\x00\x00\x00' + pf)
        self.z = zlib.decompressobj()   # ZRLE: one stream per connection
        self.zin = 0                    # ZRLE: compressed bytes received
        encs = {'hextile': [5, 0], 'zrle': [16, 5, 0]}.get(enc, [0])
        if cursor:
            encs.append(-239)
        encs.append(-223)
        if xclip:
            encs.append(-1063131698)   # 0xC0A1E5CE Extended Clipboard
        if extdesk:
            encs.append(-308)          # ExtendedDesktopSize
        self.s.sendall(struct.pack('>BxH', 2, len(encs)) + b''.join(struct.pack('>i', e) for e in encs))
        self.log('connected: %dx%d "%s" (server pixel format %s), encodings %s' %
                 (w, h, self.name, self.spf[:4].hex(), encs))

    def log(self, m):
        if not self.quiet:
            print(m, flush=True)

    def reason(self):
        n = struct.unpack('>I', self.recvn(4))[0]
        return self.recvn(n)

    def recvn(self, n):
        b = bytearray()
        while len(b) < n:
            c = self.s.recv(n - len(b))
            if not c:
                raise SystemExit('server closed the connection')
            b += c
        self.rx += n
        return bytes(b)

    def request(self, incremental):
        self.s.sendall(struct.pack('>BBHHHH', 3, 1 if incremental else 0, 0, 0, self.w, self.h))

    def pix(self, b):
        """bytes in the client format -> list of (r, g, b)"""
        out = []
        if self.bpp == 32:
            for i in range(0, len(b), 4):
                out.append((b[i + 2], b[i + 1], b[i]))
        else:
            for i in range(0, len(b), 2):
                v = b[i] | b[i + 1] << 8
                out.append((((v >> 11) & 31) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31))
        return out

    def put_rect(self, x, y, w, h, raw):
        B = self.bpp // 8
        if self.bpp == 32:
            for j in range(h):
                row = raw[j * w * 4:(j + 1) * w * 4]
                o = ((y + j) * self.w + x) * 3
                dst = bytearray(w * 3)
                dst[0::3] = row[2::4]
                dst[1::3] = row[1::4]
                dst[2::3] = row[0::4]
                self.fb[o:o + w * 3] = dst
        else:
            p = self.pix(raw)
            for j in range(h):
                o = ((y + j) * self.w + x) * 3
                self.fb[o:o + w * 3] = bytes(c for t in p[j * w:(j + 1) * w] for c in t)
        del B

    def fill(self, x, y, w, h, rgb):
        row = bytes(rgb) * w
        for j in range(h):
            o = ((y + j) * self.w + x) * 3
            self.fb[o:o + w * 3] = row

    def hextile(self, x, y, w, h):
        B = self.bpp // 8
        bg = fg = (0, 0, 0)
        for ty in range(y, y + h, 16):
            th = min(16, y + h - ty)
            for tx in range(x, x + w, 16):
                tw = min(16, x + w - tx)
                se = self.recvn(1)[0]
                if se & 1:
                    self.put_rect(tx, ty, tw, th, self.recvn(tw * th * B))
                    continue
                if se & 2:
                    bg = self.pix(self.recvn(B))[0]
                self.fill(tx, ty, tw, th, bg)
                if se & 4:
                    fg = self.pix(self.recvn(B))[0]
                if se & 8:
                    n = self.recvn(1)[0]
                    for _ in range(n):
                        c = self.pix(self.recvn(B))[0] if se & 16 else fg
                        xy, wh = self.recvn(2)
                        self.fill(tx + (xy >> 4), ty + (xy & 15), (wh >> 4) + 1, (wh & 15) + 1, c)

    def cpix(self, b):
        """CPIXEL bytes -> (r, g, b): 3 bytes (B, G, R) for our 32 bpp format, else as pix()"""
        if self.bpp == 32:
            return (b[2], b[1], b[0])
        return self.pix(b)[0]

    def zrle(self, x, y, w, h):
        n = struct.unpack('>I', self.recvn(4))[0]
        self.zin += n
        d = self.z.decompress(self.recvn(n))
        cp = 3 if self.bpp == 32 else 2
        o = 0
        def take(k):
            nonlocal o
            if o + k > len(d):
                raise SystemExit('ZRLE: short tile data')
            r = d[o:o + k]
            o += k
            return r
        def runlen():
            L = 1
            while True:
                b = take(1)[0]
                L += b
                if b != 255:
                    return L
        for ty in range(y, y + h, 64):
            th = min(64, y + h - ty)
            for tx in range(x, x + w, 64):
                tw = min(64, x + w - tx)
                sub = take(1)[0]
                px = []
                if sub == 0:
                    px = [self.cpix(take(cp)) for _ in range(tw * th)]
                elif sub == 1:
                    self.fill(tx, ty, tw, th, self.cpix(take(cp)))
                    continue
                elif 2 <= sub <= 16:
                    pal = [self.cpix(take(cp)) for _ in range(sub)]
                    bits = 1 if sub == 2 else 2 if sub <= 4 else 4
                    for _ in range(th):
                        row = take((tw * bits + 7) // 8)
                        for i in range(tw):
                            bi = i * bits
                            px.append(pal[(row[bi // 8] >> (8 - bits - bi % 8)) & ((1 << bits) - 1)])
                elif sub == 128:
                    while len(px) < tw * th:
                        c = self.cpix(take(cp))
                        px.extend([c] * runlen())
                elif sub >= 130:
                    pal = [self.cpix(take(cp)) for _ in range(sub - 128)]
                    while len(px) < tw * th:
                        i = take(1)[0]
                        px.extend([pal[i & 127]] * (runlen() if i & 128 else 1))
                else:
                    raise SystemExit('ZRLE: bad subencoding %d' % sub)
                if len(px) != tw * th:
                    raise SystemExit('ZRLE: tile overrun')
                for j in range(th):
                    oo = ((ty + j) * self.w + tx) * 3
                    self.fb[oo:oo + tw * 3] = bytes(c for t in px[j * tw:(j + 1) * tw] for c in t)
        if o != len(d):
            raise SystemExit('ZRLE: %d bytes left over' % (len(d) - o))

    def read_update(self):
        t = self.recvn(1)[0]
        if t == 2:   # Bell
            return False
        if t == 3:   # ServerCutText
            self.recvn(3)
            n = struct.unpack('>i', self.recvn(4))[0]
            if n >= 0:
                self.got_clip('latin1', self.recvn(n).decode('latin-1'))
                return False
            d = self.recvn(-n)
            fl = struct.unpack('>I', d[:4])[0]
            if fl & XC_CAPS:
                self.scaps = fl
                self.xsend(XC_CAPS | XC_REQUEST | XC_PEEK | XC_NOTIFY | XC_PROVIDE | XC_TEXT, struct.pack('>I', 1 << 20))
            elif fl & XC_NOTIFY:
                if fl & XC_TEXT:
                    self.xsend(XC_REQUEST | XC_TEXT)
            elif fl & XC_REQUEST:
                if self.mine is not None:
                    self.xprovide(self.mine.encode('utf-8'))
            elif fl & XC_PROVIDE:
                raw = zlib.decompress(d[4:])
                sz = struct.unpack('>I', raw[:4])[0]
                txt = raw[4:4 + sz]
                self.got_clip('extended', txt.rstrip(b'\0').decode('utf-8', 'replace').replace('\r\n', '\n'))
            return False
        if t != 0:
            raise SystemExit('unexpected server message %d' % t)
        self.recvn(1)
        n = struct.unpack('>H', self.recvn(2))[0]
        B = self.bpp // 8
        area = 0
        for _ in range(n):
            x, y, w, h, e = struct.unpack('>HHHHi', self.recvn(12))
            if e in (0, 5, 16):
                area += w * h
            if e == 0:
                self.put_rect(x, y, w, h, self.recvn(w * h * B))
            elif e == 5:
                self.hextile(x, y, w, h)
            elif e == 16:
                self.zrle(x, y, w, h)
            elif e == -239:
                rgb = self.pix(self.recvn(w * h * B))
                mask = self.recvn((w + 7) // 8 * h)
                self.cursor = (x, y, w, h, rgb, mask)
            elif e == -223:
                self.w, self.h = w, h
                self.fb = bytearray(w * h * 3)
            elif e == -308:
                ns = self.recvn(4)[0]
                scr = [struct.unpack('>IHHHHI', self.recvn(16)) for _ in range(ns)]
                self.xdesk.append((x, y, w, h, scr))
                if (w, h) != (self.w, self.h):
                    self.w, self.h = w, h
                    self.fb = bytearray(w * h * 3)
            else:
                raise SystemExit('unknown encoding %d' % e)
        self.dmg.append((time.monotonic(), area))
        del self.dmg[:-256]
        self.updates += 1
        self.rects += n
        return True

    def got_clip(self, kind, text):
        self.clip = (kind, text)
        self.clip_n += 1

    def xsend(self, flags, data=b''):
        self.s.sendall(struct.pack('>BxxxiI', 6, -(4 + len(data)), flags) + data)

    def xprovide(self, utf8):
        t = utf8.replace(b'\r\n', b'\n').replace(b'\n', b'\r\n') + b'\0'
        self.xsend(XC_PROVIDE | XC_TEXT, zlib.compress(struct.pack('>I', len(t)) + t))

    def cut(self, latin1):
        self.s.sendall(struct.pack('>BxxxI', 6, len(latin1)) + latin1)

    def pump(self, sec):
        """viewer loop: one incremental request outstanding, apply updates, for sec seconds"""
        end = time.monotonic() + sec
        if not getattr(self, 'pending', False):
            self.request(True)
            self.pending = True
        while True:
            left = end - time.monotonic()
            if left <= 0:
                break
            rd, _, _ = select.select([self.s], [], [], left)
            if not rd:
                break
            if self.read_update():   # whole message, blocking (30 s timeout)
                self.request(True)

    def settle(self, maxsec, quiet_ms, px):
        """pump updates until a window of quiet_ms has at most px damaged pixels; returns seconds waited"""
        t0 = time.monotonic()
        while True:
            self.pump(0.1)
            now = time.monotonic()
            busy = [t for t, a in self.dmg if a > px]
            if now - t0 >= quiet_ms / 1000.0 and (not busy or now - busy[-1] >= quiet_ms / 1000.0):
                return now - t0, False
            if now - t0 >= maxsec:
                return now - t0, True

    def first_frame(self):
        self.request(False)
        while not self.read_update():
            pass

    def pointer(self, x, y, buttons=None):
        if buttons is not None:
            self.buttons = buttons
        self.px, self.py = x, y
        self.s.sendall(struct.pack('>BBHH', 5, self.buttons, x, y))

    def key(self, ks, down):
        self.s.sendall(struct.pack('>BBxxI', 4, 1 if down else 0, ks))

    def png(self, path):
        fb = bytearray(self.fb)
        if self.cursor:   # composite the cursor the client would draw at its pointer
            hx, hy, w, h, rgb, mask = self.cursor
            mb = (w + 7) // 8
            for j in range(h):
                for i in range(w):
                    if mask[j * mb + i // 8] & (0x80 >> (i % 8)):
                        X, Y = self.px - hx + i, self.py - hy + j
                        if 0 <= X < self.w and 0 <= Y < self.h:
                            fb[(Y * self.w + X) * 3:(Y * self.w + X) * 3 + 3] = bytes(rgb[j * w + i])
        raw = b''.join(b'\x00' + bytes(fb[y * self.w * 3:(y + 1) * self.w * 3]) for y in range(self.h))
        def chunk(t, d):
            return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
        data = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', self.w, self.h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))
        tmp = path + '.part'
        with open(tmp, 'wb') as f:
            f.write(data)
        os.replace(tmp, path)


SHIFTED = '~!@#$%^&*()_+{}|:"<>?ABCDEFGHIJKLMNOPQRSTUVWXYZ'
# what a German (de) client keyboard holds for a character: Shift, or AltGr (ISO_Level3_Shift); the keysym itself is
# the character either way. Upper-case umlauts are Shift too.
DE_SHIFT = '!"\u00a7$%&/()=?`*\'>;:_' + 'ABCDEFGHIJKLMNOPQRSTUVWXYZ\u00c4\u00d6\u00dc'
DE_ALTGR = '@\u20ac[]{}\\|~\u00b5'


def mods_for(ch, kbd):
    if kbd == 'de':
        return (0xfe03,) if ch in DE_ALTGR else (0xffe1,) if ch in DE_SHIFT else ()
    return (0xffe1,) if ch in SHIFTED else ()


def keysym_of(ch):
    c = ord(ch)
    return {'\n': 0xff0d, '\t': 0xff09, '\b': 0xff08}.get(ch, c if c < 0x100 else 0x1000000 | c)


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    path = argv[1]
    opts = {'enc': 'hextile', 'cursor': True, 'bpp': 32, 'quiet': False}
    kbd = 'us'
    acts = []
    i = 2
    while i < len(argv):
        a = argv[i]
        if a == '--enc':
            opts['enc'] = argv[i + 1]; i += 1
        elif a == '--nocursor':
            opts['cursor'] = False
        elif a == '--format':
            opts['bpp'] = int(argv[i + 1]); i += 1
        elif a == '--kbd':
            kbd = argv[i + 1]; i += 1
        elif a == '--quiet':
            opts['quiet'] = True
        elif a == '--xclip':
            opts['xclip'] = True
        elif a == '--extdesk':
            opts['extdesk'] = True
        else:
            acts.append(a)
        i += 1
    st = os.stat(path)
    print('socket %s mode %o uid %d (we are %d)' % (path, st.st_mode & 0o777, st.st_uid, os.getuid()))
    t0 = time.monotonic()
    r = Rfb(path, **opts)
    r.first_frame()
    print('first frame: %dx%d in %.0f ms, %d bytes, %d rects, cursor %s' %
          (r.w, r.h, (time.monotonic() - t0) * 1000, r.rx, r.rects,
           'none' if not r.cursor else '%dx%d hot %d,%d' % (r.cursor[2], r.cursor[3], r.cursor[0], r.cursor[1])))
    for a in acts:
        k, _, v = a.partition(':')
        rx0, up0, t1 = r.rx, r.updates, time.monotonic()
        if k == 'png':
            r.pump(0.3)
            r.png(v)
            print('png %s' % v)
        elif k in ('wait', 'idle'):
            r.pump(float(v))
            dt = time.monotonic() - t1
            print('%s %.1f s: %d updates, %d bytes (%.0f B/s)' % (k, dt, r.updates - up0, r.rx - rx0, (r.rx - rx0) / dt))
        elif k == 'move':
            x, y = map(int, v.split(','))
            r.pointer(x, y)
            r.pump(0.15)
        elif k in ('click', 'rclick'):
            x, y = map(int, v.split(','))
            b = 1 if k == 'click' else 4
            r.pointer(x, y, 0)
            r.pump(0.1)
            r.pointer(x, y, b)
            r.pump(0.08)
            r.pointer(x, y, 0)
            r.pump(0.25)
            print('%s %d,%d' % (k, x, y))
        elif k == 'dclick':
            f = v.split(',')
            x, y = int(f[0]), int(f[1])
            gap = (int(f[2]) if len(f) > 2 else 120) / 1000.0
            r.pointer(x, y, 0)
            r.pump(0.1)
            for n in range(2):
                tp = time.monotonic()
                r.pointer(x, y, 1)
                r.pump(0.04)
                r.pointer(x, y, 0)
                if n == 0:
                    r.pump(max(0.0, gap - (time.monotonic() - tp)))
            r.pump(0.3)
            print('dclick %d,%d gap %.0f ms' % (x, y, gap * 1000))
        elif k == 'drag':
            f = list(map(int, v.split(',')))
            x1, y1, x2, y2 = f[:4]
            steps = f[4] if len(f) > 4 else 20
            r.pointer(x1, y1, 0)
            r.pump(0.15)
            r.pointer(x1, y1, 1)
            r.pump(0.3)
            for n in range(1, steps + 1):
                r.pointer(x1 + (x2 - x1) * n // steps, y1 + (y2 - y1) * n // steps, 1)
                r.pump(0.03)
            r.pump(0.4)
            r.pointer(x2, y2, 0)
            r.pump(0.3)
            print('drag %d,%d -> %d,%d in %d steps' % (x1, y1, x2, y2, steps))
        elif k in ('down', 'up'):
            x, y = map(int, v.split(','))
            r.pointer(x, y)
            r.pump(0.1)
            r.pointer(x, y, 1 if k == 'down' else 0)
            r.pump(0.1)
            print('%s %d,%d' % (k, x, y))
        elif k == 'settle':
            f = v.split(',')
            dt, timeout = r.settle(float(f[0]), int(f[1]) if len(f) > 1 else 3000, int(f[2]) if len(f) > 2 else 20000)
            print('settle %.1f s%s' % (dt, ' (timeout: still changing)' if timeout else ''))
        elif k == 'hold':
            n, _, sec = v.partition(',')
            ks = KEYSYMS[n] if n in KEYSYMS else ord(n)
            r.key(ks, True)
            r.pump(float(sec))
            r.key(ks, False)
            r.pump(0.3)
            print('held %s %s s' % (n, sec))
        elif k == 'scroll':
            n = int(v)
            for _ in range(abs(n)):
                b = 8 if n > 0 else 16
                r.pointer(r.px, r.py, b)
                r.pointer(r.px, r.py, 0)
            r.pump(0.2)
        elif k == 'type':
            txt = v.encode('latin-1', 'backslashreplace').decode('unicode_escape')
            for ch in txt:
                ks, mods = keysym_of(ch), mods_for(ch, kbd)
                for m in mods:
                    r.key(m, True)
                r.key(ks, True)
                r.key(ks, False)
                for m in mods:
                    r.key(m, False)
                r.pump(0.03)
            r.pump(0.3)
            print('typed %d chars' % len(txt))
        elif k in ('cut', 'cutx', 'cutxp', 'cutxhex', 'cutn', 'xraw'):
            if k == 'xraw':
                b = bytes.fromhex(v)
                r.s.sendall(struct.pack('>Bxxxi', 6, -len(b)) + b)
                n = len(b)
            elif k == 'cutn':
                r.cut(b'a' * int(v))
                n = int(v)
            elif k == 'cutxhex':
                b = bytes.fromhex(v)
                r.xprovide(b)
                n = len(b)
            else:
                txt = v.encode('latin-1', 'backslashreplace').decode('unicode_escape')
                n = len(txt)
                if k == 'cut':
                    r.cut(txt.encode('latin-1', 'replace'))
                elif k == 'cutx':
                    r.mine = txt
                    r.xsend(XC_NOTIFY | XC_TEXT)
                else:
                    r.xprovide(txt.encode('utf-8'))
            r.pump(0.3)
            print('%s %d chars' % (k, n))
        elif k == 'setsize':
            w, h = map(int, v.split(','))
            r.s.sendall(struct.pack('>BxHHBx', 251, w, h, 1) + struct.pack('>IHHHHI', 0, 0, 0, w, h, 0))
            print('setsize %dx%d sent (framebuffer %dx%d)' % (w, h, r.w, r.h))
        elif k == 'setsizeraw':
            r.s.sendall(b'\xfb' + bytes.fromhex(v))
            print('setsizeraw %d bytes sent' % (len(v) // 2))
        elif k == 'sizewait':
            end = time.monotonic() + float(v)
            n0 = len([d for d in r.xdesk if d[0] == 1])
            while len([d for d in r.xdesk if d[0] == 1]) == n0 and time.monotonic() < end:
                r.pump(0.1)
            ans = [d for d in r.xdesk if d[0] == 1][n0:]
            if not ans:
                print('sizewait: no answer in %s s (framebuffer %dx%d)' % (v, r.w, r.h))
            else:
                _, st, w, h, scr = ans[-1]
                while (r.w, r.h) != (w, h) and time.monotonic() < end:
                    r.pump(0.1)
                print('sizewait: status %d, layout %dx%d (%d screen%s), framebuffer %dx%d after %.0f ms' %
                      (st, w, h, len(scr), '' if len(scr) == 1 else 's', r.w, r.h, (time.monotonic() - t1) * 1000))
        elif k == 'clipwait':
            n0, end = r.clip_n, time.monotonic() + float(v)
            while r.clip_n == n0 and time.monotonic() < end:
                r.pump(0.1)
            if r.clip_n == n0:
                print('clipwait: nothing in %s s (server Extended Clipboard caps 0x%x)' % (v, r.scaps))
            else:
                print('clip from server (%s) %d chars: %s' % (r.clip[0], len(r.clip[1]), ascii(r.clip[1])))
        elif k in ('keydown', 'keyup'):
            r.key(KEYSYMS[v] if v in KEYSYMS else ord(v), k == 'keydown')
            r.pump(0.05)
        elif k == 'key':
            syms = [KEYSYMS[n] if n in KEYSYMS else ord(n) for n in v.split('+')]
            for ks in syms:
                r.key(ks, True)
                r.pump(0.03)
            for ks in reversed(syms):
                r.key(ks, False)
            r.pump(0.3)
            print('key %s' % v)
        else:
            raise SystemExit('unknown action %s' % a)
    print('total: %d updates, %d rects, %d bytes in %.1f s%s' % (r.updates, r.rects, r.rx, time.monotonic() - t0,
          ', zrle compressed %d bytes' % r.zin if r.zin else ''))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
