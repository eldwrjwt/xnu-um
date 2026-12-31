/* Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent */
/* For the test build "own" only (owntime.py puts the calls in): each hold of the engine's lock by the clock, in the thread's own processor time, and how often the thread
 * lost its processor in it (involuntary) or waited for something (voluntary). Called with the engine's lock held, so nothing here needs another. */
#pragma once
#include <sys/resource.h>
#include <time.h>
#include <cstdint>
#include <cstdio>
struct OwnNow {
    std::int64_t own;
    long lost, waited, faults;
    OwnNow() {
        timespec t;
        rusage u;
        getrusage(RUSAGE_THREAD, &u);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        own = t.tv_sec * 1000000000ll + t.tv_nsec, lost = u.ru_nivcsw, waited = u.ru_nvcsw, faults = u.ru_minflt;
    }
};
struct OwnKind {
    long long n, clock, own;             // all of them
    long long most, most_own;            // the longest by the clock, and the same one in own time
    long most_lost, most_waited;
    long long own_most, own_faults;      // the longest in own time, and its page faults (after a fork each first write to a page is one)
    long long faults;                    // of all of them
    long long own_over, own_over_faults;  // more than 1 ms of own time, and the page faults in them
    long long over, over_clock, over_own;  // those of more than 1 ms by the clock
    long long over_lost, over_waited, over_neither;  // how many of them lost the processor (and did not wait), waited, did neither
};
inline OwnKind own_kinds[4];
inline void OwnHeld(int kind, std::uint64_t clock, const OwnNow& a) {
    const OwnNow b;
    const long long ns = static_cast<long long>(clock), own = b.own - a.own;
    const long lost = b.lost - a.lost, waited = b.waited - a.waited;
    OwnKind& k = own_kinds[kind];
    k.n++, k.clock += ns, k.own += own;
    if (ns > k.most)
        k.most = ns, k.most_own = own, k.most_lost = lost, k.most_waited = waited;
    const long faults = b.faults - a.faults;
    k.faults += faults;
    if (own > k.own_most)
        k.own_most = own, k.own_faults = faults;
    if (own > 1000000)
        k.own_over++, k.own_over_faults += faults;
    if (ns > 1000000) {
        k.over++, k.over_clock += ns, k.over_own += own;
        (waited ? k.over_waited : lost ? k.over_lost : k.over_neither)++;
    }
}
inline void OwnPrint() {
    static const char* const names[] = {"open", "close", "give-back", "first-use"};
    for (int i = 0; i < 4; i++) {
        const OwnKind& k = own_kinds[i];
        std::fprintf(stderr, "own: %s: %lld holds, clock %lld us, own %lld us; longest clock %lld us, own in it %lld us, lost %ld, waited %ld; longest own %lld us, over 1 ms %lld;"
            " over 1 ms by the clock %lld: clock %lld us, own %lld us, lost the processor %lld, waited %lld, neither %lld; page faults: all holds %lld, the longest own %lld, those over 1 ms of own time %lld\n", names[i], k.n, k.clock / 1000, k.own / 1000,
            k.most / 1000, k.most_own / 1000, k.most_lost, k.most_waited, k.own_most / 1000, k.own_over, k.over, k.over_clock / 1000, k.over_own / 1000, k.over_lost, k.over_waited, k.over_neither, k.faults, k.own_faults, k.own_over_faults);
    }
}
