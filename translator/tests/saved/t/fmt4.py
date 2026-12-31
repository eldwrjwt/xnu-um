# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# fmt4.py: for refuse-in.sh
#   watch OUT DIR DIR COMMAND...   runs it, output to OUT and OUTe; prints how often anybody opened a folder or a file in it (the kernel's count), and its exit code.
#                                  BLOCK=PATH: that one has no rights at all while it runs (a watch can not be put on it later)
#   cost OUT COMMAND...            runs it; time, CPU time and the largest resident memory of it or one of its children (files it has mapped included)
#   flag FILE OUT NUMBER           our own test program with this flag in its code directories. Nothing else is changed: the pages keep their hashes, and the
#                                  hash of the directory is made from the file at each start
import ctypes, os, resource, struct, subprocess, sys, time
def cost(out, cmd):
    t = time.monotonic()
    p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=200)     # a pipe: the worker may not write to files
    t, rc = time.monotonic() - t, p.returncode
    open(out, 'wb').write(p.stdout)
    r = resource.getrusage(resource.RUSAGE_CHILDREN)
    print('%.0f ms, CPU %.0f ms, largest process %d KiB, rc %d' % (t * 1000, (r.ru_utime + r.ru_stime) * 1000, r.ru_maxrss, rc))
def watch(out, dirs, cmd):
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_NONBLOCK | os.O_CLOEXEC)
    assert fd >= 0
    for d in dirs:
        assert libc.inotify_add_watch(fd, d.encode(), 0x20) >= 0, d     # IN_OPEN
    block = os.environ.pop('BLOCK', None)
    if block:
        mode = os.stat(block).st_mode & 0o7777
        os.chmod(block, 0)
    try:
        with open(out, 'wb') as o, open(out + 'e', 'wb') as e:
            rc = subprocess.run(cmd, stdout=o, stderr=e, timeout=200).returncode
    finally:
        if block:
            os.chmod(block, mode)
    n = 0
    while True:
        try:
            b = os.read(fd, 1 << 20)
        except BlockingIOError:
            break
        at = 0
        while at < len(b):
            _, mask, _, size = struct.unpack_from('<iIII', b, at)
            assert not mask & 0x4000, 'the kernel lost some'
            n += 1
            at += 16 + size
    print(n, rc)
def flag(src, dst, number):
    b, at, n = bytearray(open(src, 'rb').read()), 0, 0
    while (at := b.find(b'\xfa\xde\x0c\x02', at)) >= 0:
        size, version, flags = struct.unpack_from('>3I', b, at + 4)
        if 64 <= size <= len(b) - at and version >> 16 == 2:
            struct.pack_into('>I', b, at + 12, flags | number)
            n += 1
        at += 4
    assert n, 'no code directory'
    open(dst, 'wb').write(b)
    os.chmod(dst, 0o755)
a = sys.argv
if a[1] == 'watch':
    watch(a[2], a[3:5], a[5:])
elif a[1] == 'flag':
    flag(a[2], a[3], int(a[4], 16))
elif a[1] == 'cost':
    cost(a[2], a[3:])
else:
    sys.exit('?')
