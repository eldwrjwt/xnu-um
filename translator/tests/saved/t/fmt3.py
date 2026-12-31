# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# fmt3.py COMMAND ...: small tools for the *-in.sh (form of a64_saved.h version 4, of struct hint in help.c)
#   show FILE...            units, blocks, starts that can not be saved, bytes; which blocks are twice in all of them
#   stat DIR FILE...        how many starts of the hints in DIR the files have
#   again DIR FILE...       how many starts of the hints in DIR the files say can not be saved
#   rest FILE               the blocks of all units but the first two, which swap exchanges
#   split HINT N DIR        the hint's starts in N hints DIR/01.., each with every Nth
#   without HINT FILE OUT  the hint without the starts that FILE says can not be saved
#   flip FILE unit|first|directory   one byte changed in every unit, in the first, or in the directory
#   swap FILE              the directory's entries 0 and 1 point to each other's record, with right sums
#   maps OUT COMMAND...     runs it; how the saved files are mapped
#   peak OUT COMMAND...     runs it, output to OUT and OUTe; prints the largest private memory (RssAnon, asked every 0.2 ms) in KiB, and its exit code
#   where OUT COMMAND...   runs it; the mappings that hold its written private pages when they are most
#   cut FILE OUT COMMAND... runs it; as soon as FILE is mapped the process is stopped, FILE cut to one page, and it goes on
import os, signal, struct, subprocess, sys, time
HINT = '<8s5I4xQQII32s'
UNIT = struct.Struct('<q8I8s8s')

TABLE = []
for i in range(256):
    for k in range(8):
        i = i >> 1 ^ 0x82F63B78 if i & 1 else i >> 1
    TABLE.append(i)
def crc_sum(b):         # CRC32C and the length
    c = 0xffffffff
    for x in b:
        c = c >> 8 ^ TABLE[(c ^ x) & 255]
    return struct.pack('<II', c ^ 0xffffffff, len(b))

def read(p):
    b = open(p, 'rb').read()
    magic, version, size, total = struct.unpack_from('<8sIIQ', b)
    assert magic == b'A64SAVE\n' and version == 4 and total == len(b), (p, magic, version, total, len(b))
    ua, un, pa, pn, ra, rn = struct.unpack_from('<6I', b, 56)
    units = [UNIT.unpack_from(b, size + ua + UNIT.size * i) for i in range(un)]
    pcs = []
    for u in units:
        first, n = u[5], u[6]
        pcs += [u[0] + 4 * x for x in struct.unpack_from('<%dH' % n, b, size + pa + 2 * first)]
    refused = struct.unpack_from('<%dI' % rn, b, size + ra)
    return b, size, ua, units, pcs, refused

def start(out, command):
    return subprocess.Popen(command, stdout=open(out, 'wb'), stderr=open(out + 'e', 'wb'))

c, a = sys.argv[1], sys.argv[2:]
if c == 'show':
    seen, twice = set(), 0
    for p in a:
        b, size, ua, units, pcs, refused = read(p)
        assert len(pcs) == len(set(pcs)), 'a block twice in one file'
        twice += len(seen & set(pcs)); seen |= set(pcs)
        print(p.split('/')[-1][-14:], len(units), 'units', len(pcs), 'blocks', len(refused), 'refused', len(b), 'bytes, directory', struct.unpack_from('<I', b, 80)[0])
    print('all', len(seen), 'blocks,', twice, 'twice')
elif c == 'stat':
    want, have = {}, set()
    for f in os.listdir(a[0]):
        b = open(a[0] + '/' + f, 'rb').read(); h = struct.unpack_from(HINT, b); at = struct.calcsize(HINT)
        for x in struct.unpack_from('<%dI' % h[2], b, at + h[3]):
            want[b[at:at + h[3]].rstrip(b'\0').decode(), 4 * x] = 1
    for p in a[1:]:
        have |= set(read(p)[4])
    print(len(os.listdir(a[0])), 'hints,', len(want), 'different starts,', sum(k[1] in have for k in want), 'of them in the files')
    for k in [k for k in want if k[1] not in have][:12]:
        print(' ', k[0], hex(k[1]), 'not in them')
elif c == 'rest':       # the blocks of all units but the first two
    print(sum(u[6] for u in read(a[0])[3][2:]))
elif c == 'again':
    no, want = set(), []
    for p in a[1:]:
        no |= set(read(p)[5])
    for f in os.listdir(a[0]):
        b = open(a[0] + '/' + f, 'rb').read(); h = struct.unpack_from(HINT, b); want += struct.unpack_from('<%dI' % h[2], b, struct.calcsize(HINT) + h[3])
    assert no or len(a) == 2, 'no file says that anything can not be saved'
    print(sum(x in no for x in want))
elif c == 'split':
    b = open(a[0], 'rb').read(); n = int(a[1]); h = list(struct.unpack_from(HINT, b)); at = struct.calcsize(HINT)
    path, starts = b[at:at + h[3]], struct.unpack_from('<%dI' % h[2], b, at + h[3])
    os.makedirs(a[2])
    for i in range(n):
        s = starts[i::n]; h[2] = len(s)
        open('%s/%02d' % (a[2], i), 'wb').write(struct.pack(HINT, *h) + path + struct.pack('<%dI' % len(s), *s))
elif c == 'without':
    b = open(a[0], 'rb').read(); h = list(struct.unpack_from(HINT, b)); at = struct.calcsize(HINT)
    no = set(read(a[1])[5]); s = [x for x in struct.unpack_from('<%dI' % h[2], b, at + h[3]) if x not in no]
    print('starts', h[2], 'without those that can not be saved', len(s)); assert no and len(s) < h[2]
    h[2] = len(s); open(a[2], 'wb').write(struct.pack(HINT, *h) + b[at:at + h[3]] + struct.pack('<%dI' % len(s), *s))
elif c == 'flip':
    b, size, ua, units, pcs, refused = read(a[0]); b = bytearray(b); code, = struct.unpack_from('<I', b, 96)
    if a[1] == 'code':      # in the code of every unit
        for u in units:
            b[code + u[1] + u[2] // 2] ^= 1
    elif a[1] == 'directory':
        b[size + ua + 9] ^= 1
    else:
        for u in units[:1 if a[1] == 'first' else None]:
            b[u[3] + u[4] // 2] ^= 1
    open(a[0], 'wb').write(b)
elif c == 'swap':     # two units change their records' places, all sums made right again: the directory entry points to another unit
    b, size, ua, units, pcs, refused = read(a[0]); b = bytearray(b); assert len(units) > 1
    x, y = [bytes(b[size + ua + UNIT.size * i + 16:size + ua + UNIT.size * i + 24]) for i in (0, 1)]
    s, t = [bytes(b[size + ua + UNIT.size * i + 40:size + ua + UNIT.size * i + 48]) for i in (0, 1)]
    for i, r, h in ((0, y, t), (1, x, s)):
        at = size + ua + UNIT.size * i; b[at + 16:at + 24] = r; b[at + 40:at + 48] = h
    ds, = struct.unpack_from('<I', b, 80); b[104:112] = crc_sum(b[size:size + ds]); b[112:120] = crc_sum(b[:112])
    open(a[0], 'wb').write(b)
elif c == 'maps':       # maps OUT COMMAND...: runs it; every mapping of a saved file ever seen has one of two forms, and nothing that can be executed can be written except the code cache
    p = start(a[0], a[1:]); seen, wx, ends = {}, set(), []
    while p.poll() is None:
        try:
            for l in open('/proc/%d/maps' % p.pid):
                w = l.split()
                if l.rstrip().endswith('.a64') or '.a64 (deleted)' in l:
                    seen[w[1]] = seen.get(w[1], 0) + 1; ends.append(int(w[0].split('-')[1], 16))
                elif 'w' in w[1] and 'x' in w[1]:
                    wx.add((w[1], ' '.join(w[5:])))
        except OSError:
            continue
        time.sleep(0.0005)
    print('forms', ' '.join(sorted(seen)) or 'none', '; writable and executable:', len(wx), sorted(wx), '; rc', p.returncode)
elif c == 'peak':
    p = start(a[0], a[1:]); most = 0
    while p.poll() is None:
        try:
            for l in open('/proc/%d/status' % p.pid):
                if l.startswith('RssAnon'):
                    most = max(most, int(l.split()[1]))
        except OSError:
            pass
        time.sleep(0.0002)
    print(most, p.returncode)
elif c == 'where':
    p = start(a[0], a[1:]); most, best = 0, []
    while p.poll() is None:
        now, name = [], ''
        try:
            for l in open('/proc/%d/smaps' % p.pid):
                w = l.split()
                if not w[0].endswith(':'):
                    name = ' '.join([w[1]] + w[5:]); size = [int(x, 16) for x in w[0].split('-')]
                elif w[0] == 'Private_Dirty:' and w[1] != '0':
                    now.append((int(w[1]), (size[1] - size[0]) >> 10, name))
        except OSError:
            continue
        if sum(x[0] for x in now) > most:
            most, best = sum(x[0] for x in now), now
        time.sleep(0.001)
    print('private written pages', most, 'KiB, rc', p.returncode)
    for x in sorted(best, reverse=True)[:9]:
        print('   %6d KiB of a mapping of %d KiB: %s' % x)
elif c == 'cut':
    p = start(a[1], a[2:]); name = a[0].split('/')[-1]; done = False
    while p.poll() is None and not done:
        try:
            if name in open('/proc/%d/maps' % p.pid).read():
                os.kill(p.pid, signal.SIGSTOP); os.truncate(a[0], 4096); os.kill(p.pid, signal.SIGCONT); done = True
        except OSError:
            pass
    print('cut while mapped' if done else 'NOT cut', p.wait())
elif c == 'while':       # while FILE replace|remove RIGHTS OUT COMMAND...: as cut, but the file is replaced by a copy, by rename, or removed, as soon as it is mapped with RIGHTS (r-xs or r--p)
    p = start(a[3], a[4:]); name = a[0].split('/')[-1]; done = False
    while p.poll() is None and not done:
        try:
            if any(name in l and a[2] in l for l in open('/proc/%d/maps' % p.pid)):
                os.kill(p.pid, signal.SIGSTOP)
                if a[1] == 'replace':
                    b = open(a[0], 'rb').read(); t = os.path.dirname(a[0]) + '/t'
                    open(t, 'wb').write(b); os.chmod(t, 0o644); os.rename(t, a[0])
                else:
                    os.unlink(a[0])
                gone = any(name in l and a[2] in l and '(deleted)' in l for l in open('/proc/%d/maps' % p.pid))
                os.kill(p.pid, signal.SIGCONT); done = True
        except OSError:
            pass
    print('%s while mapped, the old one is still there: %s;' % (a[1], gone) if done else 'NOT done;', 'rc', p.wait())
