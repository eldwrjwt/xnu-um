// Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
// scxx.cc: what the static a64run needs of the C++ library beside string.cpp, memory.cpp, hash.cpp and algorithm.cpp: new and delete, the two kinds of mutex, and the ends.
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <time.h>

extern "C" {
int as_again_lock(pthread_mutex_t *);
int as_again_try(pthread_mutex_t *);
int as_again_unlock(pthread_mutex_t *);
void __cxa_pure_virtual() {
    std::fprintf(stderr, "a64run: a function without a body was called\n");
    std::abort();
}
}

static void* must(void* p) {
    if (!p) {
        std::fprintf(stderr, "a64run: out of memory\n");
        std::abort();
    }
    return p;
}
void* operator new(std::size_t n) { return must(std::malloc(n)); }
void* operator new[](std::size_t n) { return must(std::malloc(n)); }
void* operator new(std::size_t n, const std::nothrow_t&) noexcept { return std::malloc(n); }
void* operator new[](std::size_t n, const std::nothrow_t&) noexcept { return std::malloc(n); }
void* operator new(std::size_t n, std::align_val_t a) { return must(aligned_alloc(static_cast<std::size_t>(a), n)); }
void* operator new[](std::size_t n, std::align_val_t a) { return must(aligned_alloc(static_cast<std::size_t>(a), n)); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
const std::nothrow_t std::nothrow{};

[[noreturn]] void std::terminate() noexcept {
    std::fprintf(stderr, "a64run: the C++ part can not go on\n");
    std::abort();
}

// the engine's own error class comes from this one; nothing is ever thrown
std::exception::~exception() noexcept {}
const char* std::exception::what() const noexcept { return "exception"; }

_LIBCPP_BEGIN_NAMESPACE_STD
[[noreturn]] void __throw_system_error(int e, const char* what) {
    std::fprintf(stderr, "a64run: the C++ part can not go on: %s, error %d\n", what, e);
    std::abort();
}

[[noreturn]] void __libcpp_verbose_abort(const char* m, ...) {
    char b[512];
    va_list ap;
    va_start(ap, m);
    std::vsnprintf(b, sizeof b, m, ap);
    va_end(ap);
    std::fprintf(stderr, "a64run: the C++ part can not go on: %s\n", b);
    std::abort();
}

void this_thread::sleep_for(const chrono::nanoseconds& ns) {
    if (ns.count() <= 0)
        return;
    const timespec t{static_cast<time_t>(ns.count() / 1000000000), static_cast<long>(ns.count() % 1000000000)};
    nanosleep(&t, nullptr);  // ending early is no harm: every caller looks again
}

mutex::~mutex() noexcept {}
void mutex::lock() { pthread_mutex_lock(native_handle()); }
bool mutex::try_lock() noexcept { return !pthread_mutex_trylock(native_handle()); }
void mutex::unlock() noexcept { pthread_mutex_unlock(native_handle()); }

recursive_mutex::recursive_mutex() { __m_ = PTHREAD_MUTEX_INITIALIZER; }
recursive_mutex::~recursive_mutex() {}
void recursive_mutex::lock() { as_again_lock(&__m_); }
bool recursive_mutex::try_lock() noexcept { return !as_again_try(&__m_); }
void recursive_mutex::unlock() noexcept { as_again_unlock(&__m_); }
_LIBCPP_END_NAMESPACE_STD
