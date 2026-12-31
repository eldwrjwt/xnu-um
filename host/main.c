/*
 * xnu-um: run an XNU (or test) kernel Mach-O as a user-mode kernel inside this Linux process.
 *
 *   xnu-um --kernel <macho> [--mem 2G] [--cpus 4] [--boot-args '...'] [--kext <X.kext|binary|bundle-id>]...
 *          [--kext-bundle X.kext]... [--kc-boot KC] [--kc KC]
 *          [--kext-dir DIR]... [--kext-builtin ID]... [--kext-report FILE|-] [--phys-base 0x800000000] [--host-mem 64M] [--pac auto|raw|sign] [--run-init]
 *          [--allow-undefined] [-v] [--fs root=/path] [--<module-option> value]...
 *   --fs is an alias of the hostfs module option --hostfs; other unknown --name value options are
 *   handed to modules (um_opt_get).
 *
 * Built with -mbranch-protection=none: on arm64 main() disables the PAC keys of the whole process
 * before any other thread exists (see loader/pac.c), so no PAC-signed return address of this frame
 * may be live afterwards.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#define _GNU_SOURCE
#include "runtime/inproc.h"
#include "loader/kc.h"
#include "loader/kext.h"
#include "loader/loader.h"
#include "runtime/runtime_int.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static struct um_hostops g_ops;  /* host-side table (raw pointers) */
/* the copy handed to the kernel (IA-signed for arm64e in sign mode). P-D1: laid out as struct um_hostops_x, so the
   shape D ops sit at UM_HOSTOPS_D_OFF and the bytes between the base table and them stay zero. With D off the size
   stays sizeof(struct um_hostops) and the kernel reads nothing past the base table. */
static struct um_hostops_x g_kx;
#define g_kops (g_kx.u.b)
/* prom24: with shape D off the kernel gets the same table as before P-D1: the base table at offset 0 of g_kx, its
   own size, every slot at its old offset (hostops.h is the live 1402d7cc, 648 bytes). A header change that moves
   this must update UM_HOSTOPS_P24_SIZE on purpose. The staged header (P-M12 in the last reserved slot, no size change;
   P-PCI1's three ops appended) makes it 672; the host fills no PCI op yet, so they reach the kernel as NULL. */
#ifdef UM_HOSTOPS_PCI_SLOT
#define UM_HOSTOPS_P24_SIZE 672u
#else
#define UM_HOSTOPS_P24_SIZE 648u
#endif
_Static_assert(sizeof(struct um_hostops) == UM_HOSTOPS_P24_SIZE, "struct um_hostops size changed against hostops.h 1402d7cc / staged 3b114fe0");
_Static_assert(offsetof(struct um_hostops_x, u) == 0 && offsetof(struct um_hostops_x, u.b) == 0 &&
               sizeof(g_kx.u.b) == sizeof(struct um_hostops) && sizeof(g_kx.u) == UM_HOSTOPS_D_OFF,
               "P-D1: the kernel table must start with the unchanged base table");
static struct um_hostops_d_ops g_ops_d; /* host-side shape D ops (raw pointers), filled by a shape D backend */
static struct um_boot_info g_bi;
static um_kernel_entry_t g_entry;

/* test-only host symbols that images may bind to (exercises two-level and flat binds) */
uint64_t um_host_test_value = 0x5555aaaa1234ull;
/* Host sources (loader/kext.h: the P-K1 table, KC entry and region sources, basement bundles) are only read while
 * the kernel copies them in readPrelinkedExtensions (IOKit start, before bsd_init). The first user address space
 * comes later (um_pmap_as on first activation), so the first as_create releases them. XNU_UM_KEEP_SOURCES=1 keeps
 * them (debug, before/after measurements). */
static int64_t (*g_as_create)(um_as_t *out);
static atomic_int g_src_done;

static void release_sources(const char *when)
{
	if (atomic_exchange(&g_src_done, 1))
		return;
	const char *keep = getenv("XNU_UM_KEEP_SOURCES");
	if (!keep || strcmp(keep, "1")) {
		uint64_t n = um_kext_release_sources();
		if (um_verbose || getenv("XNU_UM_MEMSTAT"))
			um_log("host sources released at %s: %llu KiB", when, (unsigned long long)n >> 10);
	}
	um_memstat_report(when);
}

static int64_t as_create_release(um_as_t *out)
{
	release_sources("the first as_create");
	return g_as_create(out);
}

#if UM_HOSTOPS_VERSION >= 6
/* P-K4: the kernel says when it has copied the boot kexts (kernels without it: the first as_create above) */
static void op_boot_phase(uint32_t phase)
{
	if (phase == UM_BOOT_KEXTS_COPIED)
		release_sources("boot_phase(UM_BOOT_KEXTS_COPIED)");
}

/* P-BI1: filled (runtime/bootext.c) after the kexts are linked, before the kernel runs */
static const struct um_boot_ext *op_boot_ext(void) { return um_boot_ext_get(); }

/* P-G8: phys_discard on GPU-window pa punches the GPU memfd, P-PERF5: on slide-window pa the RAM memfd past RAM; RAM
   pa go to the module's op (skas) */
static int64_t (*g_pd_next)(uint64_t pa, uint64_t size);
static int64_t op_phys_discard(uint64_t pa, uint64_t size)
{
	if (um_gpu_pa_in_window(pa, size))
		return um_gpu_discard(pa, size);
	if (um_slide_pa_in_window(pa, size)) /* P-PERF5 (a): a freed slide run */
		return um_slide_discard(pa, size);
	if (um_nat_pa_in_window(pa, size))   /* P-G1: native pages, punched in their own memfd */
		return um_nat_discard(pa, size);
	return g_pd_next ? g_pd_next(pa, size) : -45; /* Darwin ENOTSUP: RAM discard is off (skas) */
}
#endif

/* Image snapshot cache (loader/imgcache.c): XNU_UM_IMGCACHE=DIR, =0 for off; default: <d>/scratch/imgcache for the
 * nearest ancestor d of the kernel file (or of this executable) that has a scratch/ directory (the work tree,
 * /k in containers). Without one, images are mapped from the files themselves. */
static void image_cache_init(const char *kernel)
{
	const char *e = getenv("XNU_UM_IMGCACHE");
	char d[4096];
	if (e && !strcmp(e, "0"))
		return;
	if (e && *e) {
		if (um_image_set_cache_dir(e))
			um_log("XNU_UM_IMGCACHE=%s: cannot create it (%s); mapping images from their files", e, strerror(errno));
		return;
	}
	const char *from[2] = { kernel, "/proc/self/exe" };
	for (int i = 0; i < 2; i++) {
		if (!realpath(from[i], d))
			continue;
		for (char *sl = strrchr(d, '/'); sl; sl = strrchr(d, '/')) {
			struct stat st;
			*sl = 0;
			char c[4200];
			snprintf(c, sizeof(c), "%s/scratch", d);
			if (!stat(c, &st) && S_ISDIR(st.st_mode)) {
				snprintf(c, sizeof(c), "%s/scratch/imgcache", d);
				if (!um_image_set_cache_dir(c)) {
					if (um_verbose) um_log("image snapshots in %s", c);
					return;
				}
			}
		}
	}
	if (um_verbose)
		um_log("no image snapshot cache (set XNU_UM_IMGCACHE=DIR): images are mapped from their files");
}

static int64_t host_test_add(int64_t a, int64_t b) { return a + b + 1000; }

/* boot-args for the log: the value of each um_slide_fixed= word (SLIDE_SHARE's per-host-boot seed) becomes <seed>.
   Returns a malloc'd copy (NULL on no memory: the caller prints nothing). */
static char *bootargs_for_log(const char *ba)
{
	static const char key[] = "um_slide_fixed=";
	const size_t kl = sizeof(key) - 1, n = strlen(ba);
	char *o = malloc(2 * n + 8), *d = o;
	if (!o)
		return NULL;
	for (const char *s = ba; *s;) {
		if ((s == ba || s[-1] == ' ') && !strncmp(s, key, kl)) {
			memcpy(d, key, kl);
			d += kl;
			memcpy(d, "<seed>", 6);
			d += 6;
			for (s += kl; *s && *s != ' '; s++)
				;
			continue;
		}
		*d++ = *s++;
	}
	*d = 0;
	return o;
}
static const struct um_hostsym g_hostsyms[] = {
	{ "_um_host_test_value", (uint64_t)(uintptr_t)&um_host_test_value },
	{ "_um_host_test_add", (uint64_t)(uintptr_t)&host_test_add },
};

static void usage(void)
{
	fprintf(stderr,
	        "usage: xnu-um --kernel <macho> [--mem 2G] [--cpus N] [--boot-args '...'] [--kext <X.kext|binary|bundle-id>]...\n"
	        "              [--kext-bundle X.kext]...\n"
	        "              [--kext-dir DIR]... [--kext-builtin BUNDLE-ID]... [--kext-report FILE|-]\n"
	        "              [--kc-boot BootKernelExtensions.kc] [--kc SystemKernelExtensions.kc] [--kext-builtins builtin-kexts.json]\n"
	        "              [--phys-base ADDR] [--host-mem 64M] [--pac auto|raw|sign] [--run-init] [--kernel-prot booter|segments]\n"
	        "              [--allow-undefined] [-v] [--fs root=/path,...] [--<module-option> VALUE]...\n");
	exit(2);
}

static uint64_t parse_size(const char *s)
{
	char *e;
	unsigned long long v = strtoull(s, &e, 0);
	switch (*e) {
	case 'k': case 'K': v <<= 10; break;
	case 'm': case 'M': v <<= 20; break;
	case 'g': case 'G': v <<= 30; break;
	case 0: break;
	default: fprintf(stderr, "xnu-um: bad size '%s'\n", s); exit(2);
	}
	return v;
}

static void boot_cpu(uint32_t cpu, void *arg)
{
	(void)cpu; (void)arg;
	g_bi.host_now_ns_at_boot = um_now_ns();
	g_entry(&g_kops, &g_bi);
	um_host_abort("kernel entry returned");
}

static enum um_pac_mode setup_pac(const char *want)
{
	enum um_pac_mode m = UM_PAC_AUTO;
	if (want && !strcmp(want, "raw")) m = UM_PAC_RAW;
	else if (want && !strcmp(want, "sign")) m = UM_PAC_SIGN;
#if defined(__aarch64__)
	if (m != UM_PAC_SIGN) {
#ifndef PR_PAC_SET_ENABLED_KEYS
#define PR_PAC_SET_ENABLED_KEYS 60
#endif
		unsigned long keys = (1ul << 0) | (1ul << 1) | (1ul << 2) | (1ul << 3); /* IA IB DA DB */
		if (prctl(PR_PAC_SET_ENABLED_KEYS, keys, 0, 0, 0) == 0) {
			if (um_verbose)
				um_log("PAC keys disabled for the process: auth fixups written raw");
			return UM_PAC_RAW;
		}
		if (um_verbose)
			um_log("PR_PAC_SET_ENABLED_KEYS failed (%s): auth fixups %s", strerror(errno),
			       um_pac_process_enabled() ? "signed with the process keys" : "raw (no PAC)");
	}
#endif
	return m;
}

int main(int argc, char **argv)
{
#ifdef UM_FAST
	um_ip_share_self(argc, &argv);   /* fast mode: data and bss become shared memory (ipsync.c) */
#endif
	const char *kernel = NULL, *bootargs = "", *pac = NULL;
	const char *kexts[256], *kdirs[16], *kreport = NULL, *kcpath[2] = { NULL, NULL }, *kbuiltins = NULL;
	unsigned nkext = 0, nkdir = 0;
	int run_init = 0, allow_undef = 0, kprot_strict = 0, host_mem_set = 0;
	struct um_runtime_cfg cfg = { .ncpus = 1, .mem_size = 2ull << 30, .phys_base = 0x800000000ull,
	                              .host_mem = 64ull << 20, .vcpu_stack = 8ull << 20 };
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
#define TAKE() do { if (!v) usage(); i++; } while (0)
		if (!strcmp(a, "--kernel")) { TAKE(); kernel = v; }
		else if (!strcmp(a, "--mem")) { TAKE(); cfg.mem_size = parse_size(v); }
		else if (!strcmp(a, "--cpus")) { TAKE(); cfg.ncpus = (uint32_t)strtoul(v, NULL, 0); }
		else if (!strcmp(a, "--boot-args")) { TAKE(); bootargs = v; }
		else if (!strcmp(a, "--kext")) { TAKE(); if (nkext < 256) kexts[nkext++] = v; else { fprintf(stderr, "xnu-um: at most 256 --kext\n"); exit(2); } }
		else if (!strcmp(a, "--kext-bundle")) {
			/* a loose (non-KC) MH_KEXT_BUNDLE kext: like --kext, but only a bundle directory */
			TAKE();
			struct stat st;
			if (stat(v, &st) || !S_ISDIR(st.st_mode)) { fprintf(stderr, "xnu-um: --kext-bundle %s: not a .kext directory\n", v); exit(2); }
			if (nkext < 256) kexts[nkext++] = v; else { fprintf(stderr, "xnu-um: at most 256 --kext\n"); exit(2); }
		}
		else if (!strcmp(a, "--kext-dir")) { TAKE(); if (nkdir < 16) kdirs[nkdir++] = v; else { fprintf(stderr, "xnu-um: at most 16 --kext-dir\n"); exit(2); } }
		else if (!strcmp(a, "--kext-builtin")) { TAKE(); um_kext_builtin(v); }
		else if (!strcmp(a, "--kext-report")) { TAKE(); kreport = v; }
		else if (!strcmp(a, "--kc-boot")) { TAKE(); kcpath[0] = v; }
		else if (!strcmp(a, "--kc")) { TAKE(); kcpath[1] = v; }
		else if (!strcmp(a, "--kext-builtins")) { TAKE(); kbuiltins = v; }
		else if (!strcmp(a, "--phys-base")) { TAKE(); cfg.phys_base = parse_size(v); }
		else if (!strcmp(a, "--host-mem")) { TAKE(); cfg.host_mem = parse_size(v); host_mem_set = 1; }
		else if (!strcmp(a, "--pac")) { TAKE(); pac = v; }
		else if (!strcmp(a, "--fs")) { TAKE(); um_opts_add("hostfs", v); } /* alias of --hostfs */
		else if (!strcmp(a, "--run-init")) run_init = 1;
		else if (!strcmp(a, "--kernel-prot")) { TAKE(); kprot_strict = !strcmp(v, "segments"); } /* booter|segments */
		else if (!strcmp(a, "--allow-undefined")) allow_undef = 1;
		else if (!strcmp(a, "-v")) um_verbose = 1;
		else if (!strcmp(a, "-h") || !strcmp(a, "--help")) usage();
		else if (!strncmp(a, "--", 2) && a[2]) {
			const char *eq = strchr(a, '=');
			if (eq) {
				um_opts_add(strndup(a + 2, (size_t)(eq - a - 2)), eq + 1);
			} else {
				TAKE();
				um_opts_add(a + 2, v);
			}
		} else {
			usage();
		}
#undef TAKE
	}
	if (!kernel || !cfg.ncpus || cfg.ncpus > UM_MAX_CPUS)
		usage();

	enum um_pac_mode pacmode = setup_pac(pac);
	if (um_runtime_init(&cfg))
		exit(1);
	if (um_ip_on)   /* fast mode only; arm64 links no inproc.c */
		um_ip_init();
	um_runtime_fill_ops(&g_ops);
	um_loader_add_hostsyms(g_hostsyms, sizeof(g_hostsyms) / sizeof(g_hostsyms[0]));
	um_hostops_d_area = &g_ops_d;   /* P-D1: a shape D backend may fill the D ops */
	um_install_modules(&g_ops);
	/* P-PERF20: the 64 MiB host-reserved default is a cap; keep only what the registered devices need (one open
	   each) plus 2 MiB, so the rest is guest RAM. --host-mem N or XNU_UM_HOST_MEM_FIT=0 keeps the full reservation. */
	{
		const char *fit = getenv("XNU_UM_HOST_MEM_FIT");
		if (!host_mem_set && !(fit && !strcmp(fit, "0"))) {
			const uint64_t before = um_physmem_base() + um_physmem_size() - um_phys_avail_end();
			const uint64_t need = um_dev_shm_need();
			const uint64_t end = um_phys_host_fit(need + (2ull << 20));
			const uint64_t after = um_physmem_base() + um_physmem_size() - end;
			if (um_verbose || after != before)
				um_log("host-reserved RAM %llu KiB (devices need %llu KiB), was %llu KiB: guest RAM +%llu KiB",
				       (unsigned long long)(after >> 10), (unsigned long long)(need >> 10),
				       (unsigned long long)(before >> 10), (unsigned long long)((before - after) >> 10));
		}
	}

	char err[512];
	image_cache_init(kernel);
	struct um_image *k = um_image_open(kernel, 0, err, sizeof(err));
	if (!k) {
		um_log("%s", err);
		exit(1);
	}
	struct um_load_opts lo = {
		.alloc = um_phys_image_alloc, .slide_load_commands = 1, .allow_undefined = allow_undef,
		.run_initializers = 0 /* never for the kernel: XNU runs its own C++ init */, .verbose = um_verbose,
		.pac = pacmode,
		/* default like a real booter: kernel image RWX except __LINKEDIT; XNU write-protects its
		   own text later through kmem_protect (works on image ranges). --kernel-prot segments
		   honours segment initprot instead (debug). */
		.booter_rwx = !kprot_strict,
		/* read-only segments (__TEXT, __LINKEDIT) from the kernel file: one page-cache copy for all VMs on the
		   host instead of guest RAM per VM (XNU_UM_SHARE_KERNEL=0: copy them like the rest) */
		.share_file = !getenv("XNU_UM_SHARE_KERNEL") || strcmp(getenv("XNU_UM_SHARE_KERNEL"), "0"),
	};
	/* x86_64 kernel window (hostops v2, P-B1, P-M5): an image linked inside [UM_KIMAGE_BASE, UM_KWIN_END)
	 * (the XNU kernel, linked at UM_KIMAGE_BASE) is mapped exactly at its link address, never slid.
	 * Images linked elsewhere (test kernels linked at 0) are slid to UM_KIMAGE_BASE (first fit above
	 * it). Either way the 2 GiB kext basement [UM_KWIN_BASE, UM_KIMAGE_BASE) stays free for the
	 * kernel's first kmem_reserve. */
	if (um_kwin_enabled()) {
		if (k->vmlo >= UM_KIMAGE_BASE && k->vmhi <= UM_KWIN_END) {
			lo.hint = (void *)(uintptr_t)k->vmlo;
			lo.alloc_ctx = (void *)&um_alloc_exact;
		} else {
			lo.hint = (void *)(uintptr_t)UM_KIMAGE_BASE;
		}
	}
	if (um_image_load(k, &lo, err, sizeof(err))) {
		um_log("loading kernel: %s", err);
		exit(1);
	}
	uint64_t ep = um_image_sym(k, UM_KERNEL_ENTRY_SYMBOL);
	if (!ep) {
		um_log("%s: no %s symbol", kernel, UM_KERNEL_ENTRY_SYMBOL);
		exit(1);
	}
	g_entry = (um_kernel_entry_t)(uintptr_t)ep;
	um_kernel_image = k;
	um_memacct_add("kernel", kernel, k->base, k->map_size);
	if (k->nfrun) {
		int kfd = k->file_path ? open(k->file_path, O_RDONLY | O_CLOEXEC) : -1;
		uint64_t shared = 0;
		for (unsigned i = 0; kfd >= 0 && i < k->nfrun; i++) {
			int r = um_phys_alias_file(kfd, k->pa + (uint64_t)(k->frun[i].va - k->base), k->frun[i].len, k->frun[i].fileoff);
			if (r) {
				um_log("kernel: physmap alias of %#llx+%#llx from the file: error %d", (unsigned long long)k->pa,
				       (unsigned long long)k->frun[i].len, r);
				exit(1);   /* the image VA and its physmap alias would disagree */
			}
			um_filemap_add((uint8_t *)um_physmem_map() + (k->pa + (uint64_t)(k->frun[i].va - k->base) - um_physmem_base()),
			               k->frun[i].len, k->file_path);
			shared += k->frun[i].len;
		}
		if (kfd >= 0)
			close(kfd);
		if (um_verbose)
			um_log("kernel: %llu KiB of read-only segments mapped from %s (%u runs), not guest RAM",
			       (unsigned long long)shared >> 10, k->file_path, k->nfrun);
	}

	/* An arm64e kernel calls hostops through blraaz (IA key, zero discriminator).  With the keys
	 * disabled (real arm64 Linux, raw mode) that is a plain branch; with live keys (qemu-aarch64,
	 * sign mode) the kernel-facing table must hold IA-signed pointers.  Pointers flowing the other
	 * way (cpu_start entry, irq_entry) are stripped by the runtime. */
#if UM_HOSTOPS_VERSION >= 6
	g_ops.boot_phase = op_boot_phase;
	g_ops.boot_ext = op_boot_ext;
#ifdef UM_HOSTOPS_SMC
	/* P-SMC1: the guest gets an SMC only when the user asked for one: XNU_UM_OSK_FILE (their own key file, read at run
	   time by the smc module, never copied or logged) or --smc. Otherwise the slot stays NULL. */
	{
		const char *osk = getenv("XNU_UM_OSK_FILE");
		if (g_ops.smc_read_key && !(osk && *osk) && !um_opt_get("smc", 0)) {
			g_ops.smc_read_key = NULL;
			um_log("smc: neither XNU_UM_OSK_FILE nor --smc given; smc_read_key left NULL");
		}
	}
#endif
	{
		uint64_t gpa, gsz;
		int gfd;
		uint64_t spa, ssz, soff;
		uint64_t npa, nsz;
		int nfd;
		if (um_gpu_window(&gpa, &gsz, &gfd) || um_slide_window(&spa, &ssz, &soff) || um_nat_window(&npa, &nsz, &nfd) ||
		    g_ops.phys_discard) {
			g_pd_next = g_ops.phys_discard;
			g_ops.phys_discard = op_phys_discard;
		}
	}
#endif
	um_slideshare_setup(&g_ops);   /* P-PERF5 (b): NULL unless XNU_UM_SLIDE_SHARE=1 */
	{
		const char *hs = getenv("XNU_UM_HOSTOPS_SIZE");
		int tr = um_hostops_trim(&g_ops, hs);
		if (tr > 0)
			um_log("hostops table cut to %u of %zu bytes (XNU_UM_HOSTOPS_SIZE): later ops absent", g_ops.size,
			       sizeof(g_ops));
		else if (tr < 0)
			um_log("XNU_UM_HOSTOPS_SIZE=%s ignored: needs a multiple of 8 in [%u, %zu]", hs, um_hostops_min_size(),
			       sizeof(g_ops));
	}
	g_kops = g_ops;
	if (g_ops.size >= sizeof(struct um_hostops_x))
		g_kx.d = g_ops_d;      /* P-D1 shape D on (the backend set the size) */
	g_as_create = g_kops.as_create;
	if (g_as_create)
		g_kops.as_create = as_create_release;
	um_hstack_wrap(&g_kops); /* B17: hostops switch to a per-vCPU host stack (runtime/hstack.c) */
	um_hstack_wrap_d(&g_kx.d);
	int sign_ops = 0;
#if defined(__aarch64__)
	sign_ops = k->arm64e && pacmode != UM_PAC_RAW && um_pac_process_enabled();
	if (sign_ops) {
		uint64_t *f = (uint64_t *)(void *)&g_kops.console_write;
		uint64_t *e = (uint64_t *)(void *)(&g_kops + 1);   /* every slot, also those appended after reserved[] */
		for (; f < e; f++)
			if (*f)
				*f = um_pac_sign(*f, 0, 0 /* IA */, 0, 0, UM_PAC_SIGN);
	}
#endif
	if (um_verbose && sign_ops)
		um_log("hostops table IA-signed for the arm64e kernel");
	/* P-BI1: the kernel placement and RAM split travel in boot_info only (no kernel reads the old um_kernel_*,
	   um_kext<N>, um_phys_free, um_phys_avail_end boot-args); boot_ext carries kext_info and the windows. */
	char w[128];
	uint64_t kext_info = 0;

	/* kexts (loader/kext.c): linked kxld-style against the kernel image and their OSBundleLibraries closure,
	 * dependencies first. x86_64 placement: first fit in the kernel window just above the image (within
	 * +-2 GiB of kernel text for rel32), never in the kext basement: pmap_bootstrap's first kmem_reserve must
	 * get the whole basement [UM_KWIN_BASE, UM_KIMAGE_BASE) at UM_KWIN_BASE (P-M5), and it counts host kexts as
	 * "below virtual_avail". arm64: plain mmap hint. The kernel side gets the P-K1 table (PROPOSALS.md):
	 * boot-arg um_kext_info=ADDR, plus boot_info.kext_mh[] for the first 16 linked kexts. */
	if (nkext) {
		/* P-B2 builtins: ids our image provides. The image's own um_builtin_kexts[] table is the authority;
		   builtin-kexts.json (default: <kernel dir>/../config/) only adds to it (older images have no table) */
		int nbk = um_kext_builtins_from_kernel(k);
		if (um_verbose) um_log("kexts: %d builtin ids from the kernel image%s", nbk < 0 ? 0 : nbk, nbk < 0 ? " (no table)" : "");
		char bj[4096];
		if (!kbuiltins && (kcpath[0] || kcpath[1])) {
			const char *sl = strrchr(kernel, '/');
			snprintf(bj, sizeof(bj), "%.*s%sconfig/builtin-kexts.json", sl ? (int)(sl - kernel + 1) : 0, kernel, sl ? "../" : "../");
			kbuiltins = access(bj, R_OK) == 0 ? bj : NULL;
		}
		if (kbuiltins) {
			int nb = um_kext_builtin_file(kbuiltins);
			if (nb < 0) um_log("--kext-builtins %s: cannot read", kbuiltins);
			else if (um_verbose) um_log("kexts: %d builtin ids from %s", nb, kbuiltins);
		}
		for (unsigned l = 0; l < 2; l++)
			if (kcpath[l] && um_kc_open((int)l, kcpath[l], err, sizeof(err))) {
				um_log("%s: %s", l ? "--kc" : "--kc-boot", err);
				exit(1);
			}
		for (unsigned i = 0; i < nkdir; i++)
			if (um_kext_add_dir(kdirs[i], err, sizeof(err)))
				um_log("--kext-dir: %s", err);
		for (unsigned i = 0; i < nkext; i++)
			if (um_kc_has(kexts[i])) {
				um_kc_request(kexts[i]);   /* P-G5: a KC entry plus its OSBundleLibraries closure */
			} else if (!um_kext_request(kexts[i], err, sizeof(err))) {
				um_log("--kext %s: %s", kexts[i], err);
				if (!strstr(err, "provided by the kernel"))
					exit(1);
			}
		/* KC entries first (with the KC dependencies of requested bundles), then bundles linked against them.
		   Under our XNU (P-M7 prelink path) bundles are linked to run in the kext basement above the KC block. */
		int fails = 0;
		if (kcpath[0] || kcpath[1]) {
			int nq = um_kext_request_kc_deps();
			if (um_verbose && nq) um_log("kexts: %d bundle dependencies queued from kernel collections", nq);
			struct um_kc_cfg cc = { .kernel = k, .alloc = lo.alloc, .verbose = um_verbose,
			                        .hint = (uint64_t)(uintptr_t)(k->base + k->map_size + 0x4000000) };
			int r = um_kc_load(&cc, err, sizeof(err));
			if (r < 0) { um_log("kernel collection: %s", err); exit(1); }
			fails += r;
		}
		struct um_kext_cfg kc = { .kernel = k, .base = lo, .hint = k->base + k->map_size + 0x100000, .verbose = um_verbose,
		                          .run_base = um_kext_run_base_for(k) };
		kc.base.run_initializers = run_init;
		kc.base.share_file = 0;   /* in-window kexts (older kernels) have no file-backed physmap alias */
		char kerr2[512] = "";
		int bf = um_kext_link_all(&kc, kerr2, sizeof(kerr2));
		if (bf && !fails) snprintf(err, sizeof(err), "%s", kerr2);
		fails += bf;
		FILE *rf = !kreport ? NULL : !strcmp(kreport, "-") ? stderr : fopen(kreport, "w");
		if (rf || um_verbose) {
			um_kext_report(rf ? rf : stderr, 1);
			if (rf && rf != stderr) fclose(rf);
		}
		unsigned nk = 0, nmiss = 0;
		for (struct um_kext *x = um_kext_first(); x; x = x->lnext) {
			nk++;
			nmiss += x->nmissing;
			if (!x->img && !x->src)
				continue;
			/* host bytes of the header (KC entries: the source); P-M8 kernels read um_kext_info instead */
			uint64_t mh = x->img ? (uint64_t)(uintptr_t)x->img->base + (x->img->mh_vmaddr - x->img->vmlo) : x->src;
			if (g_bi.nkexts < sizeof(g_bi.kext_mh) / sizeof(g_bi.kext_mh[0]))
				g_bi.kext_mh[g_bi.nkexts++] = mh;
		}
		/* P-M7/P-M8 kernels copy everything they read from the table: a host source outside guest RAM (released on the
		   first as_create). Older kernels: guest RAM, first fit from the hint (ctx NULL; non-NULL asks exact placement) */
		uint64_t ki = um_kext_build_info(kc.run_base ? NULL : lo.alloc, NULL, k->base + k->map_size + 0x100000);
		if (kcpath[0] || kcpath[1])
			um_kc_release();   /* __PRELINK_INFO trees and symbol indexes: only needed to build the table */
		kext_info = ki;
		if (ki) { /* also in boot_ext; kept until the boot_ext kernel side is promoted */
			snprintf(w, sizeof(w), "um_kext_info=%#llx", (unsigned long long)ki);
			um_boot_append_arg(w);
		}
		um_log("kexts: %u linked or listed (%d failed), %u unresolved imports%s", nk, fails, nmiss,
		       nmiss && !kreport && !um_verbose ? " (details: --kext-report FILE or -v)" : "");
		if (fails && !allow_undef) {
			um_log("kext link failed: %s (pass --allow-undefined to boot anyway)", err);
			exit(1);
		}
	}
	{
		/* the dax and slide boot-args stay (older kernels) until the boot_ext kernel side is promoted */
		struct um_boot_ext_src bx = { .kext_info = kext_info, .user_bootargs = bootargs };
		uint64_t dpa, dsz;
		if (um_dax_window(&dpa, &dsz)) {   /* P-S4: the kernel raises physmap_max over the window (um_dax.c) */
			snprintf(w, sizeof(w), "um_dax_base=%#llx", (unsigned long long)dpa); um_boot_append_arg(w);
			snprintf(w, sizeof(w), "um_dax_size=%#llx", (unsigned long long)dsz); um_boot_append_arg(w);
			bx.dax_base = dpa;
			bx.dax_size = dsz;
		}
		uint64_t spa, ssz, soff;
		if (um_slide_window(&spa, &ssz, &soff)) {   /* P-S9: RAM-backed slide window after the DAX window */
			snprintf(w, sizeof(w), "um_slide_base=%#llx", (unsigned long long)spa); um_boot_append_arg(w);
			snprintf(w, sizeof(w), "um_slide_size=%#llx", (unsigned long long)ssz); um_boot_append_arg(w);
			bx.slide_base = spa;
			bx.slide_size = ssz;
		}
		um_gpu_kernel_window(&bx.gpu_base, &bx.gpu_size);   /* P-G8: boot_ext only, no boot-arg */
#ifdef UM_HOSTOPS_NATIVE
		{   /* P-G1: boot_ext only; with the ops (um_mem_fill_ops sets them exactly when the window exists) */
			int nfd;
			if (!um_nat_window(&bx.nat_base, &bx.nat_size, &nfd))
				bx.nat_base = bx.nat_size = 0;
			else if (um_verbose)
				um_log("native window (P-G1): %#llx+%#llx", (unsigned long long)bx.nat_base,
				       (unsigned long long)bx.nat_size);
		}
#endif
		int nt = um_boot_ext_init(&bx);
		if (um_verbose)
			um_log("boot_ext: kext_info %#llx, dax %#llx+%#llx, slide %#llx+%#llx, gpu %#llx+%#llx, %d tunables",
			       (unsigned long long)bx.kext_info, (unsigned long long)bx.dax_base, (unsigned long long)bx.dax_size,
			       (unsigned long long)bx.slide_base, (unsigned long long)bx.slide_size,
			       (unsigned long long)bx.gpu_base, (unsigned long long)bx.gpu_size, nt);
	}

	g_bi.version = um_hostops_version();
	g_bi.ncpus = cfg.ncpus;
	g_bi.phys_base = um_physmem_base();
	g_bi.phys_size = um_physmem_size();
	g_bi.physmap = um_physmem_map();
	g_bi.host_page_size = (uint64_t)sysconf(_SC_PAGESIZE);
	g_bi.boot_args = um_boot_args_build(bootargs);
	g_bi.device_tree = um_boot_dt(&g_bi.device_tree_size);
	g_bi.cpus = um_cpus_array();
	/* v3 (P-RT4): image placement and RAM split */
	g_bi.kernel_va = (uint64_t)(uintptr_t)k->base;
	g_bi.kernel_pa = k->pa;
	g_bi.kernel_size = k->map_size;
	g_bi.kernel_slide = k->slide;
	g_bi.kernel_mh = k->mh_vmaddr + k->slide;
	g_bi.phys_free = um_phys_boot_end();
	g_bi.phys_avail_end = um_phys_avail_end();
	if (um_verbose) {
		char *lba = bootargs_for_log(g_bi.boot_args);
		um_log("kernel %s entry %#llx, %u vCPUs, %llu MiB RAM at pa %#llx (physmap %p), boot-args \"%s\"", kernel,
		       (unsigned long long)ep, cfg.ncpus, (unsigned long long)(cfg.mem_size >> 20),
		       (unsigned long long)g_bi.phys_base, g_bi.physmap, lba ? lba : "(not shown)");
		free(lba);
	}
	um_image_file_dontneed(k);   /* parsed and linked: its file pages are only needed again for symbol names */
	um_memstat_report("before boot");
	um_memstat_start();
	um_memlog_start();
	um_run_boot_cpu(boot_cpu, NULL);
}
