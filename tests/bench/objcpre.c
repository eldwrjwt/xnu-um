/*
 * objcpre: are the dyld shared cache's objc and Swift pre-optimizations in effect in an xnu-um guest? (macOS only;
 * built by build.sh). Everything goes through dlopen / dlsym (no SDK).
 *
 *   objcpre dyld     dyld's own view, from its private SPI: whether the cache is optimized / locally built, whether
 *                    some cached image is overridden by a file on disk (objc and Swift both drop cache optimizations
 *                    for it), the Swift optimizations version, the prespecializations data pointer, dyld's objc
 *                    selector table (a known selector looked up in it), the cache path and range
 *   objcpre run      objc work of our own: dlopen Foundation + AppKit (map_images: selector fixups, class
 *                    registration), then class_respondsToSelector + class_getInstanceMethod on every registered
 *                    class (realization, method-list search), twice. Run it with and without
 *                    OBJC_DISABLE_PREOPTIMIZATION=YES: if the pre-optimizations are in effect, disabling them costs
 *                    time; OBJC_PRINT_PREOPTIMIZATION=YES prints libobjc's own verdict on stderr.
 * Output "@@PERF op ..." lines.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "darwin.h"

struct dtimeval { long tv_sec; int tv_usec; };
struct drusage {
	struct dtimeval ru_utime, ru_stime;
	long ru_rest[14];
};
int getrusage(int, struct drusage *);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
#define RTLD_DEFAULT ((void *)-2)

static struct mach_timebase_info tb;
static double now_ms(void) { return (double)(mach_absolute_time() * tb.numer / tb.denom) / 1e6; }
static double cpu_ms(void)
{
	struct drusage r;
	getrusage(0, &r);
	return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000.0 + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1000.0;
}

static void say_bool(const char *name)
{
	unsigned char (*f)(void) = (unsigned char (*)(void))dlsym(RTLD_DEFAULT, name);
	if (f == NULL)
		dprintf(1, "@@PERF op dyld %s absent\n", name);
	else
		dprintf(1, "@@PERF op dyld %s %d\n", name, f() & 1);
}

static int cmd_dyld(void)
{
	say_bool("_dyld_shared_cache_optimized");
	say_bool("_dyld_shared_cache_is_locally_built");
	say_bool("dyld_shared_cache_some_image_overridden");
	uint32_t (*ver)(void) = (uint32_t (*)(void))dlsym(RTLD_DEFAULT, "_dyld_swift_optimizations_version");
	if (ver == NULL)
		dprintf(1, "@@PERF op dyld _dyld_swift_optimizations_version absent\n");
	else
		dprintf(1, "@@PERF op dyld _dyld_swift_optimizations_version %u\n", ver());
	void *(*pre)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "_dyld_get_swift_prespecialized_data");
	if (pre == NULL)
		dprintf(1, "@@PERF op dyld _dyld_get_swift_prespecialized_data absent\n");
	else
		dprintf(1, "@@PERF op dyld _dyld_get_swift_prespecialized_data %p\n", pre());
	dprintf(1, "@@PERF op dyld _dyld_find_protocol_conformance %s\n",
	    dlsym(RTLD_DEFAULT, "_dyld_find_protocol_conformance") ? "present" : "absent");
	void *(*sel)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "_dyld_get_objc_selector");
	if (sel == NULL)
		dprintf(1, "@@PERF op dyld _dyld_get_objc_selector absent\n");
	else
		dprintf(1, "@@PERF op dyld _dyld_get_objc_selector(alloc) %p (description) %p\n", sel("alloc"), sel("description"));
	const char *(*path)(void) = (const char *(*)(void))dlsym(RTLD_DEFAULT, "dyld_shared_cache_file_path");
	if (path != NULL) {
		const char *p = path();
		dprintf(1, "@@PERF op dyld dyld_shared_cache_file_path %s\n", p ? p : "(null)");
	}
	void *(*range)(size_t *) = (void *(*)(size_t *))dlsym(RTLD_DEFAULT, "_dyld_get_shared_cache_range");
	if (range != NULL) {
		size_t len = 0;
		void *b = range(&len);
		dprintf(1, "@@PERF op dyld _dyld_get_shared_cache_range %p len %lu\n", b, (unsigned long)len);
	}
	return 0;
}

static int cmd_run(void)
{
	double t0 = now_ms(), c0 = cpu_ms();
	void *objc = dlopen("/usr/lib/libobjc.A.dylib", 1);
	void *fw1 = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", 1);
	void *fw2 = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", 1);
	double t1 = now_ms(), c1 = cpu_ms();
	if (objc == NULL || fw1 == NULL || fw2 == NULL) {
		dprintf(1, "@@PERF op run dlopen failed objc %p foundation %p appkit %p\n", objc, fw1, fw2);
		return 1;
	}
	int (*getlist)(void **, int) = (int (*)(void **, int))dlsym(objc, "objc_getClassList");
	void *(*selreg)(const char *) = (void *(*)(const char *))dlsym(objc, "sel_registerName");
	unsigned char (*resp)(void *, void *) = (unsigned char (*)(void *, void *))dlsym(objc, "class_respondsToSelector");
	void *(*gim)(void *, void *) = (void *(*)(void *, void *))dlsym(objc, "class_getInstanceMethod");
	if (getlist == NULL || selreg == NULL || resp == NULL || gim == NULL) {
		dprintf(1, "@@PERF op run objc symbols missing\n");
		return 1;
	}
	int n = getlist(NULL, 0);
	void **cls = malloc(sizeof(void *) * (size_t)(n + 16));
	if (cls == NULL)
		return 1;
	n = getlist(cls, n + 16);
	double t2 = now_ms();
	void *sa = selreg("description"), *sb = selreg("isEqual:"), *sc = selreg("xnuUmNoSuchSelector");
	double pass[2], pcpu[2];
	long hits = 0;
	for (int k = 0; k < 2; k++) {
		double a = now_ms(), ac = cpu_ms();
		for (int i = 0; i < n; i++) {
			hits += resp(cls[i], sa) ? 1 : 0;
			hits += gim(cls[i], sb) ? 1 : 0;
			hits += resp(cls[i], sc) ? 1 : 0;
		}
		pass[k] = now_ms() - a;
		pcpu[k] = cpu_ms() - ac;
	}
	dprintf(1, "@@PERF op run classes %d dlopen_ms %.1f dlopen_cpu_ms %.1f classlist_ms %.1f pass1_ms %.1f pass1_cpu_ms %.1f"
	    " pass2_ms %.1f pass2_cpu_ms %.1f hits %ld total_cpu_ms %.1f\n", n, t1 - t0, c1 - c0, t2 - t1, pass[0], pcpu[0],
	    pass[1], pcpu[1], hits, cpu_ms() - c0);
	free(cls);
	return 0;
}

int main(int argc, char **argv)
{
	mach_timebase_info(&tb);
	if (argc > 1 && strcmp(argv[1], "dyld") == 0)
		return cmd_dyld();
	if (argc > 1 && strcmp(argv[1], "run") == 0)
		return cmd_run();
	dprintf(2, "usage: objcpre dyld | run\n");
	return 2;
}
