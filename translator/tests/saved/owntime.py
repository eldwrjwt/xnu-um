# Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
# owntime.py FROM TO: copies of the two engine files with the calls of owntime.h put in. Stops if a place is not there exactly once.
import sys
def make(name, changes):
    s = open(sys.argv[1] + '/' + name).read()
    for a, b in changes:
        if s.count(a) != 1:
            sys.exit('error: %s: %d times: %s' % (name, s.count(a), a))
        s = s.replace(a, b)
    open(sys.argv[2] + '/' + name, 'w').write(s)
now = 'clock_gettime(CLOCK_MONOTONIC, &%s);'
make('a64_interface.cpp', [
    ('explicit HeldTime(SavedUse::Held& h) : held(h) { clock_gettime(CLOCK_MONOTONIC, &from); }', 'HeldTime(SavedUse::Held& h, int k) : held(h), kind(k) { clock_gettime(CLOCK_MONOTONIC, &from); }'),
    ('        held.Add(ns);\n', '        held.Add(ns);\n        OwnHeld(kind, ns, own);\n'),
    ('    timespec from;\n};', '    int kind;\n    OwnNow own;  // before `from` is read\n    timespec from;\n};'),
    ('saved_use.open};', 'saved_use.open, 0};'), ('saved_use.close};', 'saved_use.close, 1};'), ('saved_use.give_back};', 'saved_use.give_back, 2};'),
    ('    use = shared.emitter.saved_use;\n', '    use = shared.emitter.saved_use;\n    OwnPrint();\n')])
make('a64_loaded.cpp', [(now % 't0', 'const OwnNow own;\n    ' + now % 't0'), ('    saved_use.load.Add(ns);\n', '    saved_use.load.Add(ns);\n    OwnHeld(3, ns, own);\n')])
