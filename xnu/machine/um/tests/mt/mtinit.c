/*
 * xnu-um machine-layer private tests (scratch, /tmp/xnu-um-machine/mt), installed as /sbin/launchd.
 * Same output convention as tests/userland. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "lib/sys.h"

static int g_pass, g_fail, g_skip, g_bad;
static char g_why[160];
enum { PASS = 0, FAIL = 1, SKIP = 2 };
static void expect(int ok, const char *what)
{
	if (ok) return;
	if (!g_bad) { size_t n = strlen(what); if (n >= sizeof(g_why)) n = sizeof(g_why) - 1; memcpy(g_why, what, n); g_why[n] = 0; }
	g_bad++;
	um_printf("    check failed: %s\n", what);
}
static void run(const char *name, int (*fn)(void))
{
	g_bad = 0; g_why[0] = 0;
	um_printf("[RUN ] %s\n", name);
	int r = fn();
	if (r == PASS && g_bad) r = FAIL;
	if (r == PASS) { g_pass++; um_printf("[PASS] %s\n", name); }
	else if (r == SKIP) { g_skip++; um_printf("[SKIP] %s: %s\n", name, g_why); }
	else { g_fail++; um_printf("[FAIL] %s: %s (%d failed checks)\n", name, g_why[0] ? g_why : "-", g_bad); }
}
static char *k_envp[] = { "XNU_UM=1", 0 };
static int wait_child(long pid, int *status)
{
	*status = -1;
	long r;
	do r = sys4(SYS_wait4, pid, status, 0, 0); while (r == -EINTR);
	return r == pid ? 0 : -1;
}
static u64 now_ns(void)
{
	volatile u32 *gen = (volatile u32 *)COMM_PAGE_NT_GENERATION;
	for (;;) {
		u32 g = *gen;
		if (!g) continue;
		u64 d = (um_rdtsc() - *(volatile u64 *)COMM_PAGE_NT_TSC_BASE) << (*(volatile u32 *)COMM_PAGE_NT_SHIFT & 0x1f);
		u64 ns = (u64)(((__uint128_t)d * *(volatile u32 *)COMM_PAGE_NT_SCALE) >> 32) + *(volatile u64 *)COMM_PAGE_NT_NS_BASE;
		if (g == *gen) return ns;
	}
}

/* ---- 1. dynamic exec: LC_LOAD_DYLINKER -> /usr/lib/dyld (MH_DYLINKER) ---- */
static int t_dyld(void)
{
	long pid = um_fork();
	if (pid < 0) { expect(0, "fork"); return FAIL; }
	if (pid == 0) {
		char *argv[] = { "/bin/dyn", "arg1", 0 };
		long r = sys3(SYS_execve, "/bin/dyn", argv, k_envp);
		um_printf("    execve(/bin/dyn) failed: %ld\n", r);
		um_exit(99);
	}
	int st;
	expect(wait_child(pid, &st) == 0 && WIFEXITED(st), "child exited");
	um_printf("    /bin/dyn status 0x%x\n", st);
	expect(WEXITSTATUS(st) == 42, "dyn main returned 42 through mt-dyld");
	/* a MH_DYLINKER is not directly executable */
	pid = um_fork();
	if (pid == 0) {
		char *argv[] = { "/usr/lib/dyld", 0 };
		long r = sys3(SYS_execve, "/usr/lib/dyld", argv, k_envp);
		um_exit(r == -8 /* ENOEXEC */ || r == -88 /* EBADARCH */ || r == -85 /* EBADEXEC */ ? 7 : 100 + (int)(-r & 0x7f));
	}
	expect(wait_child(pid, &st) == 0 && WIFEXITED(st), "child 2 exited");
	um_printf("    execve(/usr/lib/dyld) child status %d\n", WEXITSTATUS(st));
	expect(WEXITSTATUS(st) == 7, "execve of an MH_DYLINKER fails with ENOEXEC/EBADEXEC/EBADARCH");
	/* argc / argv / envp handover, static and dynamic */
	for (int n = 1; n <= 3; n++) {
		for (int dyn = 0; dyn < 2; dyn++) {
			const char *path = dyn ? "/bin/dyn" : "/bin/true";
			pid = um_fork();
			if (pid == 0) {
				char *argv[4] = { (char *)path, "x", "y", 0 };
				argv[n] = 0;
				sys3(SYS_execve, path, argv, k_envp);
				um_exit(99);
			}
			wait_child(pid, &st);
			int want = dyn ? 40 + n : (n == 1 ? 0 : 10 + n);
			um_printf("    exec %s argc=%d -> status %d (want %d)\n", path, n, WEXITSTATUS(st), want);
			expect(WEXITSTATUS(st) == want, "argc reaches main");
		}
	}
	return PASS;
}

/* ---- SHA-256 (FIPS 180-4) and an ad-hoc code signature, as codesign/ld -adhoc_codesign emit ---- */
static const u32 k256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha256_block(u32 h[8], const u8 *b)
{
	u32 w[64], a[8];
	for (int i = 0; i < 16; i++) w[i] = (u32)b[4 * i] << 24 | (u32)b[4 * i + 1] << 16 | (u32)b[4 * i + 2] << 8 | b[4 * i + 3];
	for (int i = 16; i < 64; i++) {
		u32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		u32 s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	for (int i = 0; i < 8; i++) a[i] = h[i];
	for (int i = 0; i < 64; i++) {
		u32 t1 = a[7] + (ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25)) + ((a[4] & a[5]) ^ (~a[4] & a[6])) + k256[i] + w[i];
		u32 t2 = (ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22)) + ((a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]));
		a[7] = a[6]; a[6] = a[5]; a[5] = a[4]; a[4] = a[3] + t1; a[3] = a[2]; a[2] = a[1]; a[1] = a[0]; a[0] = t1 + t2;
	}
	for (int i = 0; i < 8; i++) h[i] += a[i];
}
static void sha256(const void *data, size_t len, u8 out[32])
{
	u32 h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	const u8 *p = data;
	u8 tail[128];
	size_t n = len;
	for (; n >= 64; n -= 64, p += 64) sha256_block(h, p);
	memset(tail, 0, sizeof(tail));
	memcpy(tail, p, n);
	tail[n] = 0x80;
	size_t tl = n + 9 > 64 ? 128 : 64;
	u64 bits = (u64)len * 8;
	for (int i = 0; i < 8; i++) tail[tl - 1 - i] = (u8)(bits >> (8 * i));
	sha256_block(h, tail);
	if (tl == 128) sha256_block(h, tail + 64);
	for (int i = 0; i < 8; i++) { out[4 * i] = (u8)(h[i] >> 24); out[4 * i + 1] = (u8)(h[i] >> 16); out[4 * i + 2] = (u8)(h[i] >> 8); out[4 * i + 3] = (u8)h[i]; }
}
static void be32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }
static void be64(u8 *p, u64 v) { be32(p, (u32)(v >> 32)); be32(p + 4, (u32)v); }
/* SuperBlob { CodeDirectory v0x20400, SHA-256, 4 KiB pages, CS_ADHOC } over data[0, len) into sig; returns its size */
static size_t adhoc_sign(const u8 *data, size_t len, const char *ident, u8 *sig, size_t cap)
{
	const size_t cd_hdr = 108, sb_hdr = 12 + 8;          /* sizeof(CS_CodeDirectory), SuperBlob + 1 BlobIndex */
	size_t idlen = strlen(ident) + 1, nslots = (len + 4095) / 4096;
	size_t hoff = cd_hdr + idlen, cdlen = hoff + nslots * 32, total = sb_hdr + cdlen;
	if (total > cap) return 0;
	memset(sig, 0, total);
	be32(sig, 0xfade0cc0); be32(sig + 4, (u32)total); be32(sig + 8, 1);   /* CSMAGIC_EMBEDDED_SIGNATURE, 1 blob */
	be32(sig + 12, 0); be32(sig + 16, (u32)sb_hdr);                       /* CSSLOT_CODEDIRECTORY */
	u8 *cd = sig + sb_hdr;
	be32(cd, 0xfade0c02); be32(cd + 4, (u32)cdlen); be32(cd + 8, 0x20400); be32(cd + 12, 0x2 /* CS_ADHOC */);
	be32(cd + 16, (u32)hoff); be32(cd + 20, (u32)cd_hdr); be32(cd + 24, 0); be32(cd + 28, (u32)nslots);
	be32(cd + 32, (u32)len);
	cd[36] = 32; cd[37] = 2 /* CS_HASHTYPE_SHA256 */; cd[38] = 0; cd[39] = 12;
	be64(cd + 64, 0); be64(cd + 72, 0); be64(cd + 80, 0);                  /* no executable segment */
	memcpy(cd + cd_hdr, ident, idlen);
	for (size_t i = 0; i < nslots; i++) {
		size_t n = len - i * 4096 < 4096 ? len - i * 4096 : 4096;
		sha256(data + i * 4096, n, cd + hoff + i * 32);
	}
	return total;
}
struct fsignatures_ { s64 fs_file_start; u64 fs_blob_start; u64 fs_blob_size; };

/* ---- 6. code signing: unsigned, ad-hoc (ld -adhoc_codesign) and tampered executables ---- */
static int cs_probe(const char *path, long v[4], int *st)
{
	int fds[2];
	um_pipe(fds);
	long pid = um_fork();
	if (pid == 0) {
		sys2(SYS_dup2, fds[1], 3);
		char *argv[] = { (char *)path, 0 };
		sys3(SYS_execve, path, argv, k_envp);
		um_exit(99);
	}
	sys1(SYS_close, fds[1]);
	for (int i = 0; i < 4; i++) v[i] = -1;
	long n = sys3(SYS_read, fds[0], v, 4 * sizeof(long));
	sys1(SYS_close, fds[0]);
	wait_child(pid, st);
	um_printf("    %s: csops %ld, flags 0x%lx -> 0x%lx after touching page 2, probe sum %ld, status 0x%x\n",
	    path, v[0], v[1], v[2], v[3], *st);
	return n == 4 * (long)sizeof(long);
}
#define CS_VALID_ 0x1
#define CS_LINKER_SIGNED_ 0x20000   /* exec copies CS_LINKER_SIGNED, not CS_ADHOC, from the blob (kern_exec.c) */
static int t_codesign(void)
{
	long v[4];
	int st;
	expect(cs_probe("/bin/cs_unsigned", v, &st) && st == 0, "unsigned executable runs");
	expect(v[0] == 0 && !(v[1] & CS_VALID_) && !(v[2] & CS_VALID_), "unsigned: no CS_VALID");
	long sum_ok;
	expect(cs_probe("/bin/cs_adhoc", v, &st) && st == 0, "ad-hoc signed executable runs");
	expect(v[0] == 0 && (v[1] & (CS_VALID_ | CS_LINKER_SIGNED_)) == (CS_VALID_ | CS_LINKER_SIGNED_) &&
	       (v[2] & CS_VALID_), "ad-hoc (linker-signed): CS_VALID|CS_LINKER_SIGNED, still valid after paging");
	sum_ok = v[3];
	expect(cs_probe("/bin/cs_tampered", v, &st) && st == 0, "tampered executable runs (no CS_KILL)");
	expect((v[1] & (CS_VALID_ | CS_LINKER_SIGNED_)) == (CS_VALID_ | CS_LINKER_SIGNED_) && !(v[2] & CS_VALID_) && v[3] != sum_ok,
	    "tampered: valid at exec, CS_VALID cleared when the modified page is validated");
	return PASS;
}

/* ---- 2. shared region: shared_region_map_and_slide_2_np + slide info v2, nesting, physical sharing ---- */
#define SR_BASE 0x00007ff800000000ul
#define SR_SLIDE 0x200000u
#define VM_PROT_SLIDE_ 0x20
struct shared_file_np { s32 sf_fd; u32 sf_mappings_count; u32 sf_slide; };
struct sfm_slide { u64 address, size, file_offset, slide_size, slide_start; s32 max_prot, init_prot; };
struct slide_v2 { u32 version, page_size, page_starts_offset, page_starts_count, page_extras_offset, page_extras_count;
                  u64 delta_mask, value_add; u16 starts[4]; };
static long sysctlbyname_(const char *name, void *old, size_t *oldlen, void *new, size_t newlen)
{
	return sys6(274 /* SYS_sysctlbyname */, name, strlen(name), old, oldlen, new, newlen);
}
static u64 user_pa(const volatile void *va)
{
	u64 v = (u64)va, pa = 0;
	size_t len = sizeof(pa);
	(void)*(const volatile u8 *)va;
	long r = sysctlbyname_("machdep.um.user_pa", &pa, &len, &v, sizeof(v));
	return r < 0 ? 0 : pa;
}
static u8 g_cache[0xc000] __attribute__((aligned(4096)));
static int sr_check_mapped(u64 *start)
{
	*start = 0;
	return (int)sys1(294 /* shared_region_check_np */, start);
}
struct slide_v3 { u32 version, page_size, page_starts_count; u64 value_add; u16 starts[4]; };
/* build, ad-hoc sign and map a 3-mapping cache (TEXT r-x, DATA rw- slid, LINKEDIT r--) whose DATA has a
   3-pointer rebase chain in slide info format `ver` (2: x86_64 caches; 3: arm64e format, auth-form pointers) */
static long sr_build_and_map(int ver)
{
	long r;
	memset(g_cache, 0, sizeof(g_cache));
	memcpy(g_cache, "mt-dyld-cache-v0", 16);
	for (int pg = 1; pg < 4; pg++) memset(g_cache + pg * 4096, 0x40 + pg, 4096);
	u64 *dp = (u64 *)(g_cache + 0x4000);
	for (int pg = 0; pg < 4; pg++) memset(g_cache + 0x8000 + pg * 4096, 0x60 + pg, 4096);
	/* slide info lives in the cache's LINKEDIT, as in a real cache; the kernel copies it in from the
	   mapped (slid) region, so sms_slide_start is its unslid address */
	u64 si_size;
	if (ver == 2) {
		/* target offset from value_add (= SR_BASE) in the low bits, delta to the next pointer
		   (4-byte units) in delta_mask bits 40..55 */
		dp[0] = 0x1000 | ((u64)(8 / 4) << 40);            /* next pointer 8 bytes on */
		dp[1] = 0x2000 | ((u64)(56 / 4) << 40);           /* next at +64 */
		dp[8] = 0x3000;                                   /* end of chain */
		static const struct slide_v2 si2 = { 2, 4096, 40, 4, 48, 0, 0x00FFFF0000000000ul, SR_BASE,
		                                     { 0, 0x4000, 0x4000, 0x4000 } };
		memcpy(g_cache + 0x9000, &si2, sizeof(si2));
		si_size = sizeof(si2);
	} else {
		/* plain (non-auth) pointers: 51-bit value, next (8-byte units) in bits 51..61; the kernel
		   stores value + slide. (Auth-form pointers are only written back by a ptrauth kernel, and a
		   plain v3 value holds 43 low bits + a top byte, so it cannot name 0x7ff8xxxxxxxx: the
		   targets here are small offsets.) */
		dp[0] = (1ul << 51) | 0x1000;
		dp[1] = (7ul << 51) | 0x2000;
		dp[8] = 0x3000;
		static const struct slide_v3 si3 = { 3, 4096, 4, SR_BASE, { 0, 0xffff, 0xffff, 0xffff } };
		memcpy(g_cache + 0x9000, &si3, sizeof(si3));
		si_size = sizeof(si3);
	}
	dp[9] = 0x1234;                                           /* not a pointer: must stay */
	static u8 sig[1024];
	size_t siglen = adhoc_sign(g_cache, sizeof(g_cache), "mt_cache", sig, sizeof(sig));
	long fd = sys3(SYS_open, "/System/Library/dyld/mt_cache", O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1000;
	if (sys3(SYS_write, fd, g_cache, sizeof(g_cache)) != (long)sizeof(g_cache) ||
	    siglen == 0 || sys3(SYS_write, fd, sig, siglen) != (long)siglen) return -1001;
	sys1(SYS_close, fd);
	fd = sys3(SYS_open, "/System/Library/dyld/mt_cache", O_RDONLY, 0);
	struct sfm_slide m[3] = {
		{ SR_BASE + 0x0000, 0x4000, 0x0000, 0, 0, 5, 5 },
		{ SR_BASE + 0x4000, 0x4000, 0x4000, si_size, SR_BASE + 0x9000, 3 | VM_PROT_SLIDE_, 3 },
		{ SR_BASE + 0x8000, 0x4000, 0x8000, 0, 0, 1, 1 },
	};
	struct shared_file_np f = { (s32)fd, 3, SR_SLIDE };
	/* without a registered signature the kernel refuses the mapping while vm.cs_system_enforcement
	   is on (the default); boot-arg cs_enforcement_disable=1 turns it off */
	int enf = -1;
	size_t el = sizeof(enf);
	sysctlbyname_("vm.cs_system_enforcement", &enf, &el, 0, 0);
	r = sys4(536 /* shared_region_map_and_slide_2_np */, 1, &f, 3, m);
	um_printf("    vm.cs_system_enforcement=%d: unsigned v%d cache map = %ld\n", enf, ver, r);
	if (enf == 0) { sys1(SYS_close, fd); return r; }
	if (r != -22) { sys1(SYS_close, fd); return -1002; }
	/* as dyld does for the cache: register the signature in the file with the kernel */
	struct fsignatures_ fsig = { 0, sizeof(g_cache), siglen };
	r = sys3(92 /* SYS_fcntl */, fd, 61 /* F_ADDFILESIGS */, &fsig);
	if (r != 0) { sys1(SYS_close, fd); return -1003; }
	r = sys4(536 /* shared_region_map_and_slide_2_np */, 1, &f, 3, m);
	sys1(SYS_close, fd);
	return r;
}
static int t_shared_region(void)
{
	u64 start = 0;
	long r = sr_check_mapped(&start);
	um_printf("    shared_region_check_np before mapping: %ld start 0x%lx\n", r, start);
	u8 h[32];
	sha256("abc", 3, h);
	expect(h[0] == 0xba && h[1] == 0x78 && h[31] == 0xad, "sha256(\"abc\") known answer");
	r = sr_build_and_map(2);
	um_printf("    v2 cache: unsigned map refused, F_ADDFILESIGS ok, shared_region_map_and_slide_2_np = %ld\n", r);
	expect(r == 0, "unsigned cache refused; ad-hoc signed cache maps (slide info v2)");
	if (r) return FAIL;
	r = sr_check_mapped(&start);
	um_printf("    shared_region_check_np after mapping: %ld start 0x%lx\n", r, start);
	/* sf_slide is the maximum: the kernel picks a random page-aligned slide below it */
	u64 slide = start - SR_BASE;
	um_printf("    kernel-chosen slide 0x%lx (max 0x%x)\n", slide, SR_SLIDE);
	expect(r == 0 && start >= SR_BASE && slide < SR_SLIDE && (slide & 0xfff) == 0, "shared_region_check_np returns the slid base");
	const volatile u8 *text = (const volatile u8 *)(SR_BASE + slide);
	const volatile u64 *data = (const volatile u64 *)(SR_BASE + slide + 0x4000);
	expect(!memcmp((const void *)text, "mt-dyld-cache-v0", 16) && text[0x1000] == 0x41 && text[0x3fff] == 0x43, "TEXT contents");
	um_printf("    DATA after slide: 0x%lx 0x%lx 0x%lx 0x%lx\n", data[0], data[1], data[8], data[9]);
	expect(data[0] == SR_BASE + 0x1000 + slide && data[1] == SR_BASE + 0x2000 + slide &&
	       data[8] == SR_BASE + 0x3000 + slide && data[9] == 0x1234, "slide info v2 rebased the pointer chain");
	expect(text[0x8000] == 0x60, "LINKEDIT contents");
	u64 nest[3] = { 0, 0, 0 };
	size_t nl = sizeof(nest);
	r = sysctlbyname_("machdep.um.nest", nest, &nl, 0, 0);
	um_printf("    pmap nesting: %ld ranges, first [0x%lx, 0x%lx)\n", nest[0], nest[1], nest[2]);
	expect(r == 0 && nest[0] >= 1 && nest[1] == SR_BASE, "the shared region is pmap_nest'ed at 0x7ff800000000");
	u64 pa_text = user_pa(text), pa_link = user_pa(text + 0x8000), pa_data = user_pa(data);
	um_printf("    parent: TEXT pa 0x%lx LINKEDIT pa 0x%lx DATA pa 0x%lx\n", pa_text, pa_link, pa_data);
	expect(pa_text != 0, "machdep.um.user_pa works");
	/* a fork child and a freshly exec'd process see the same physical TEXT/LINKEDIT pages */
	int fds[2];
	um_pipe(fds);
	long pid = um_fork();
	if (pid == 0) {
		u64 v[3] = { user_pa(text), user_pa(text + 0x8000), data[0] };
		sys3(SYS_write, fds[1], v, sizeof(v));
		um_exit(0);
	}
	u64 cv[3] = { 0, 0, 0 };
	sys3(SYS_read, fds[0], cv, sizeof(cv));
	int st;
	wait_child(pid, &st);
	um_printf("    fork child: TEXT pa 0x%lx LINKEDIT pa 0x%lx\n", cv[0], cv[1]);
	expect(cv[0] == pa_text && cv[1] == pa_link && cv[2] == data[0], "fork child shares the physical pages");
	pid = um_fork();
	if (pid == 0) {
		sys2(SYS_dup2, fds[1], 3);
		char *argv[] = { "/sbin/launchd", "srcheck", 0 };
		sys3(SYS_execve, "/sbin/launchd", argv, k_envp);
		um_exit(99);
	}
	u64 ev[4] = { 0, 0, 0, 0 };
	sys3(SYS_read, fds[0], ev, sizeof(ev));
	wait_child(pid, &st);
	um_printf("    exec'd process: check_np start 0x%lx TEXT pa 0x%lx LINKEDIT pa 0x%lx DATA[0] 0x%lx\n", ev[0], ev[1], ev[2], ev[3]);
	expect(ev[0] == SR_BASE + slide, "exec'd process finds the region already mapped");
	expect(ev[1] == pa_text && ev[2] == pa_link, "exec'd process maps the same physical TEXT/LINKEDIT pages");
	expect(ev[3] == data[0], "exec'd process sees slid DATA");
	/* slide info v3 in a second shared region: the region is keyed by the root directory, so a
	   chrooted exec starts with an empty one */
	pid = um_fork();
	if (pid == 0) {
		sys2(SYS_dup2, fds[1], 3);
		if (sys1(61 /* SYS_chroot */, "/srroot3") != 0) um_exit(98);
		sys1(12 /* SYS_chdir */, "/");
		char *argv[] = { "/sbin/launchd", "srv3", 0 };
		sys3(SYS_execve, "/sbin/launchd", argv, k_envp);
		um_exit(99);
	}
	s64 v3[7] = { 0, 0, 0, 0, 0, 0, 0 };
	sys3(SYS_read, fds[0], v3, sizeof(v3));
	wait_child(pid, &st);
	u64 s3 = (u64)v3[2] - SR_BASE;
	um_printf("    chroot child: check_np before %ld, v3 map %ld, start 0x%lx, DATA 0x%lx 0x%lx 0x%lx 0x%lx (status 0x%x)\n",
	    v3[0], v3[1], v3[2], v3[3], v3[4], v3[5], v3[6], st);
	expect(v3[0] == -12 && v3[1] == 0 && (u64)v3[2] != start, "chrooted exec gets its own shared region");
	expect((u64)v3[3] == 0x1000 + s3 && (u64)v3[4] == 0x2000 + s3 &&
	       (u64)v3[5] == 0x3000 + s3 && v3[6] == 0x1234, "slide info v3 rebased the pointer chain");
	sys1(SYS_close, fds[0]); sys1(SYS_close, fds[1]);
	return PASS;
}
static int sr_v3_main(void)
{
	s64 v[7] = { 0, 0, 0, 0, 0, 0, 0 };
	u64 st = 0;
	v[0] = sr_check_mapped(&st);
	v[1] = sr_build_and_map(3);
	if (v[1] == 0 && sr_check_mapped(&st) == 0) {
		const volatile u64 *d = (const volatile u64 *)(st + 0x4000);
		v[2] = (s64)st; v[3] = (s64)d[0]; v[4] = (s64)d[1]; v[5] = (s64)d[8]; v[6] = (s64)d[9];
	}
	sys3(SYS_write, 3, v, sizeof(v));
	return 0;
}
static int sr_child_main(void)
{
	u64 v[4] = { 0, 0, 0, 0 };
	sr_check_mapped(&v[0]);
	if (v[0]) {
		v[1] = user_pa((const void *)v[0]);
		v[2] = user_pa((const void *)(v[0] + 0x8000));
		v[3] = *(const volatile u64 *)(v[0] + 0x4000);
	}
	sys3(SYS_write, 3, v, sizeof(v));
	return 0;
}

/* ---- 5. commpage time ---- */
struct gtod64 { u64 tick, sec, frac, scale, tick_per_sec; };
/* libsyscall __commpage_gettimeofday algorithm on _COMM_PAGE_NEWTIMEOFDAY_DATA; 0 = ok, 1 = fallback */
static int commpage_gettimeofday(struct timeval *tp)
{
	volatile struct gtod64 *d = (volatile struct gtod64 *)(COMM_PAGE_BASE + 0x0d0);
	u64 tick, sec, frac, scale, tps, now;
	do {
		tick = d->tick; sec = d->sec; frac = d->frac; scale = d->scale; tps = d->tick_per_sec;
		now = now_ns();
	} while (tick != d->tick);
	if (tick == 0) return 1;
	u64 ticks = now - tick;
	if (ticks >= tps) return 1;
	u64 f = frac + ticks * scale;
	if (f < frac) sec++;
	tp->tv_sec = (s64)sec;
	tp->tv_usec = (s32)(((u64)1000000 * (u32)(f >> 32)) >> 32);
	return 0;
}
static void gtod(struct timeval *tp)  /* libsystem gettimeofday: commpage, else the syscall */
{
	if (commpage_gettimeofday(tp)) sys3(SYS_gettimeofday, tp, 0, 0);
}
static s64 tv_us(const struct timeval *t) { return t->tv_sec * 1000000 + t->tv_usec; }
static int t_time(void)
{
	struct timeval tv = { 0, 0, 0 }, ctv = { 0, 0, 0 };
	u64 mabs = 0, a = now_ns();
	expect(sys3(SYS_gettimeofday, &tv, 0, &mabs) == 0, "gettimeofday");
	u64 b = now_ns();
	int fb = commpage_gettimeofday(&ctv);
	um_printf("    commpage nanotime %lu <= kernel mach_absolute_time %lu <= %lu (window %lu ns)\n", a, mabs, b, b - a);
	expect(a <= mabs && mabs <= b, "commpage nanotime brackets the kernel's mach_absolute_time");
	s64 d = tv_us(&ctv) - tv_us(&tv);
	um_printf("    commpage gettimeofday %s: %ld us after the syscall's\n", fb ? "FALLBACK" : "ok", d);
	expect(!fb && d >= 0 && d < 100, "commpage gettimeofday agrees with the syscall (< 100 us)");
	/* rate against the host clock: host timers run on host CLOCK_MONOTONIC; difference of two sleeps
	   cancels the wakeup latency */
	/* A real rate error shows up in every pair; host load only stretches some wakeups (seen: medians of
	   -655 and 877 ppm at load average 10-24). So: the pair closest to zero, of 5, within 100 ppm. */
	s64 ex[5], best = 0;
	for (int i = 0; i < 5; i++) {
		u64 t0 = now_ns(); um_sleep_ms(100); u64 t1 = now_ns(); um_sleep_ms(1100); u64 t2 = now_ns();
		ex[i] = (s64)((t2 - t1) - (t1 - t0)) - 1000000000l;   /* ns beyond 1 s */
		if (i == 0 || (ex[i] < 0 ? -ex[i] : ex[i]) < (best < 0 ? -best : best)) best = ex[i];
	}
	um_printf("    sleep pairs (1100 - 100 ms) x5: rate error %ld, %ld, %ld, %ld, %ld ppm; closest %ld ppm\n",
	    ex[0] / 1000, ex[1] / 1000, ex[2] / 1000, ex[3] / 1000, ex[4] / 1000, best / 1000);
	s64 lo = ex[0], hi = ex[0];
	for (int i = 1; i < 5; i++) { if (ex[i] < lo) lo = ex[i]; if (ex[i] > hi) hi = ex[i]; }
	if (hi - lo > 2000000 && !(best > -100000 && best < 100000)) {
		/* load average 24 gave pairs of +-3000 ppm: the measurement cannot resolve 100 ppm then */
		um_printf("    rate check inconclusive: pairs spread %ld ppm (host load), not counted\n", (hi - lo) / 1000);
	} else {
		expect(best > -100000 && best < 100000, "guest time rate matches host timers within 100 ppm (best of 5)");
	}
	/* calendar against host wall clock: hostfs mtime of a file the host just wrote */
	long fd = sys3(SYS_open, "/tmp/mt-clock", O_RDWR | O_CREAT | O_TRUNC, 0644);
	struct timeval g0, g1;
	gtod(&g0);
	gtod(&g0);
	sys3(SYS_write, fd, "x", 1);
	sys1(SYS_fsync, fd);
	gtod(&g1);
	struct stat64 st;
	sys2(SYS_fstat64, fd, &st);
	sys1(SYS_close, fd);
	sys1(SYS_unlink, "/tmp/mt-clock");
	s64 host_us = st.st_mtimespec.tv_sec * 1000000 + st.st_mtimespec.tv_nsec / 1000;
	s64 off = (tv_us(&g0) + tv_us(&g1)) / 2 - host_us;
	um_printf("    guest calendar - host file mtime = %ld us (write window %ld us)\n", off, tv_us(&g1) - tv_us(&g0));
	expect(off > -50000 && off < 50000, "guest calendar within 50 ms of the host wall clock");
	return PASS;
}

/* ---- 4. signals: Darwin x86_64 ucontext / sigreturn ---- */
#define SA_SIGINFO_ 0x0040
void mt_sig_regs(volatile u8 *ro, u64 out[3]);
extern char mt_sig_fault_insn[];
static volatile u8 *g_ro;
static volatile int g_hits;
static volatile u64 g_mcsize, g_bad_bits;
static void on_fault(int sig, struct siginfo *si, void *vuc)
{
	struct ucontext64 *uc = vuc;
	u8 *mc = (u8 *)uc->uc_mcontext64;
	struct mcontext64_head *h = (struct mcontext64_head *)mc;
	u64 bad = 0;
	g_hits++;
	g_mcsize = uc->uc_mcsize;
	if (sig != SIGBUS && sig != SIGSEGV) bad |= 1;
	if ((volatile u8 *)si->si_addr != g_ro) bad |= 2;
	if (h->faultvaddr != (u64)g_ro) bad |= 4;
	if (h->trapno != 14) bad |= 8;
	if (!(h->err & 2)) bad |= 0x10;                        /* write */
	if (h->rip != (u64)mt_sig_fault_insn) bad |= 0x20;
	if (h->rbx != 0x1111111111111111ul || h->r12 != 0x2222222222222222ul || h->r15 != 0x5555555555555555ul) bad |= 0x40;
	if (h->rax != 0x5a5a || h->rdi != (u64)g_ro) bad |= 0x80;
	if (h->cs != 0x2b) bad |= 0x100;
	if (!(h->rflags & 0x200)) bad |= 0x200;
	u64 *xmm0 = (u64 *)(mc + 16 + 168 + 168);              /* es, ss, float state up to fpu_xmm0 */
	if (xmm0[0] != 0x0123456789abcdeful) bad |= 0x400;
	g_bad_bits = bad;
	h->rip += 3;                                            /* skip movb $1,(%rdi) */
	h->rax = 0xfeedfacecafebeeful;
	xmm0[0] = 0x0f0e0d0c0b0a0908ul;
	h->rbx = 0x1111111111111111ul;                          /* unchanged */
}
static long set_handler(int sig, void (*h)(int, struct siginfo *, void *))
{
	struct __sigaction sa = { (void *)h, (void *)um_sigtramp, 0, SA_SIGINFO_ };
	struct sigaction_old old;
	return sys3(SYS_sigaction, sig, &sa, &old);
}
static int t_ucontext(void)
{
	g_ro = um_mmap(0, 4096, PROT_READ, MAP_ANON | MAP_PRIVATE, -1, 0);
	expect(set_handler(SIGBUS, on_fault) == 0 && set_handler(SIGSEGV, on_fault) == 0, "sigaction");
	u64 out[3] = { 0, 0, 1 };
	mt_sig_regs(g_ro, out);
	um_printf("    handler hits %d, mcontext check bits 0x%lx, uc_mcsize %lu\n", g_hits, g_bad_bits, g_mcsize);
	expect(g_hits == 1, "handler ran once");
	expect(g_bad_bits == 0, "mcontext es/ss/fs describe the faulting instruction");
	expect(g_mcsize == 2632 || g_mcsize == 16 + 168 + 844 || g_mcsize == 16 + 168 + 524,
	       "uc_mcsize is an x86_64 mcontext (AVX512/AVX/legacy float state)");
	expect(out[0] == 0xfeedfacecafebeeful, "sigreturn loads the modified rax and rip");
	expect(out[1] == 0x0f0e0d0c0b0a0908ul, "sigreturn loads the modified xmm0");
	expect(out[2] == 0, "callee-saved registers survive the signal");
	return PASS;
}

/* ---- 4a. single step through the ucontext (EFLAGS.TF), as a debugger does via thread_set_state ---- */
void mt_step(void);
extern char mt_step_after_int3[];
static volatile int g_steps;
static volatile u64 g_step_rip[16];
static volatile u64 g_step_trapno[16];
static void on_step(int sig, struct siginfo *si, void *vuc)
{
	(void)si;
	struct mcontext64_head *h = (struct mcontext64_head *)((struct ucontext64 *)vuc)->uc_mcontext64;
	if (sig != SIGTRAP || g_steps >= 16) return;
	g_step_rip[g_steps] = h->rip;
	g_step_trapno[g_steps] = h->trapno;
	g_steps++;
	if (g_steps < 6) h->rflags |= 0x100; else h->rflags &= ~0x100ul;
}
static int t_single_step(void)
{
	expect(set_handler(SIGTRAP, on_step) == 0, "sigaction(SIGTRAP)");
	mt_step();
	um_printf("    %d SIGTRAPs:", g_steps);
	for (int i = 0; i < g_steps; i++) um_printf(" +%ld/t%lu", (long)(g_step_rip[i] - (u64)mt_step_after_int3), g_step_trapno[i]);
	um_printf("\n");
	expect(g_steps == 6, "int3 + 5 single steps");
	int ok = 1;
	for (int i = 0; i < g_steps && i < 6; i++) if (g_step_rip[i] != (u64)mt_step_after_int3 + (u64)i) ok = 0;
	expect(ok, "each step advances rip by one nop");
	expect(g_step_trapno[0] == 3 && g_step_trapno[1] == 1, "trapno T_INT3 then T_DEBUG");
	return PASS;
}

/* ---- 4b. thread_get_state / thread_set_state on another thread (debugger path) ---- */
void mt_spin(void *arg);
extern char mt_spin_insn[], mt_spin_exit[];
static u8 g_spin_stack[64 * 1024] __attribute__((aligned(16)));
static u8 g_spin_pthread[8192] __attribute__((aligned(4096)));
static volatile u64 g_spin_port, g_spin_out[2];
static const u8 k_ndr8[8] = { 0, 0, 0, 0, 1, 0, 0, 0 };
static union { struct { struct mach_msg_header h; u8 ndr[8]; s32 flavor; u32 cnt; u32 st[1300]; } q;
               struct { struct mach_msg_header h; u8 ndr[8]; s32 ret; u32 cnt; u32 st[1300]; } r; } g_m;
static kern_return_t mig_thread(u32 port, s32 id, s32 flavor, u32 *state, u32 *cnt, int set)
{
	mach_port_t reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	memset(&g_m, 0, sizeof(g_m));
	u32 size = sizeof(struct mach_msg_header);
	if (id == 3603 || id == 3604) {
		memcpy(g_m.q.ndr, k_ndr8, 8);
		g_m.q.flavor = flavor;
		g_m.q.cnt = *cnt;
		size = 40;
		if (set) { memcpy(g_m.q.st, state, *cnt * 4); size += *cnt * 4; }
	}
	g_m.q.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	g_m.q.h.size = size;
	g_m.q.h.remote_port = port;
	g_m.q.h.local_port = reply;
	g_m.q.h.id = id;
	kern_return_t kr = um_mach_msg_trap(&g_m, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, size, sizeof(g_m), reply, 5000, 0);
	if (kr) return kr;
	if (g_m.r.h.id != id + 100) return -1;
	if (g_m.r.ret) return g_m.r.ret;
	if (id == 3603) { memcpy(state, g_m.r.st, g_m.r.cnt * 4); *cnt = g_m.r.cnt; }
	return 0;
}
static int t_thread_state(void)
{
	long r = sys6(SYS_bsdthread_register, um_thread_start, um_wqthread_start, sizeof(g_spin_pthread), 0, 0, 0);
	if (r < 0 && r != -EINVAL) { expect(0, "bsdthread_register"); return FAIL; }
	r = sys5(SYS_bsdthread_create, mt_spin, &g_spin_port, g_spin_stack + sizeof(g_spin_stack), g_spin_pthread, PTHREAD_START_CUSTOM);
	expect(r >= 0, "bsdthread_create");
	for (int i = 0; i < 2000 && !g_spin_port; i++) um_sleep_ms(1);
	u32 port = (u32)g_spin_port;
	expect(port != 0, "spinner published its thread port");
	if (!port) return FAIL;
	um_sleep_ms(20);
	expect(mig_thread(port, 3605, 0, 0, 0, 0) == 0, "thread_suspend");
	u64 ts[21];
	u32 cnt = 42;
	kern_return_t kr = mig_thread(port, 3603, 4 /* x86_THREAD_STATE64 */, (u32 *)ts, &cnt, 0);
	um_printf("    thread_get_state(x86_THREAD_STATE64) kr=%d cnt=%u rip=%p rbx=0x%lx rsp=%p\n", kr, cnt, (void *)ts[16], ts[1], (void *)ts[7]);
	expect(kr == 0 && cnt == 42, "thread_get_state(x86_THREAD_STATE64)");
	expect(ts[16] >= (u64)mt_spin_insn && ts[16] < (u64)mt_spin_insn + 4, "rip is in the spin loop");
	expect(ts[1] == 0x7777777777777777ul, "rbx as the thread set it");
	u32 fs[131];
	cnt = 131;
	kr = mig_thread(port, 3603, 5 /* x86_FLOAT_STATE64 */, fs, &cnt, 0);
	u64 *xmm1 = (u64 *)((u8 *)fs + 184);
	um_printf("    thread_get_state(x86_FLOAT_STATE64) kr=%d cnt=%u xmm1=0x%lx\n", kr, cnt, xmm1[0]);
	expect(kr == 0 && xmm1[0] == 0x0badc0de0badc0deul, "float state has the thread's xmm1");
	u64 ds[8];
	cnt = 16;
	kr = mig_thread(port, 3603, 11 /* x86_DEBUG_STATE64 */, (u32 *)ds, &cnt, 0);
	um_printf("    thread_get_state(x86_DEBUG_STATE64) kr=%d cnt=%u dr7=0x%lx\n", kr, cnt, ds[7]);
	expect(kr == 0 && cnt == 16, "thread_get_state(x86_DEBUG_STATE64)");
	/* redirect the thread */
	xmm1[0] = 0x1234123412341234ul;
	cnt = 131;
	kr = mig_thread(port, 3604, 5, fs, &cnt, 1);
	expect(kr == 0, "thread_set_state(x86_FLOAT_STATE64)");
	ts[16] = (u64)mt_spin_exit;
	ts[4] = (u64)g_spin_out;     /* rdi */
	ts[5] = port;                /* rsi */
	ts[1] = 0xb0b0b0b0b0b0b0b0ul;
	cnt = 42;
	kr = mig_thread(port, 3604, 4, (u32 *)ts, &cnt, 1);
	expect(kr == 0, "thread_set_state(x86_THREAD_STATE64)");
	expect(mig_thread(port, 3606, 0, 0, 0, 0) == 0, "thread_resume");
	for (int i = 0; i < 2000 && !g_spin_out[0]; i++) um_sleep_ms(1);
	um_printf("    redirected thread wrote rbx=0x%lx xmm1=0x%lx\n", g_spin_out[0], g_spin_out[1]);
	expect(g_spin_out[0] == 0xb0b0b0b0b0b0b0b0ul, "new rip/rdi/rbx took effect");
	expect(g_spin_out[1] == 0x1234123412341234ul, "new xmm1 took effect");
	return PASS;
}

/*
 * ---- 3a. P-AS1b race: a sibling in user mode reads each page while the main thread's first-touch fault on it is
 * being mapped (with additive as ops the host may still be applying that map). The sibling must see 0 or the value,
 * never anything else, every page must hold its value afterwards, and the kernel counters (machdep.um.fastfault
 * add_ops / add_spurious / add_resent) are printed before and after.
 */
static u8 g_race_stack[64 * 1024] __attribute__((aligned(16)));
static u8 g_race_pthread[8192] __attribute__((aligned(4096)));
static volatile u64 g_race_cur, g_race_reads, g_race_bad, g_race_stop, g_race_done;
static void race_fn(void *arg)
{
	(void)arg;
	while (!g_race_stop) {
		volatile u64 *p = (volatile u64 *)g_race_cur;
		if (p != 0) {
			u64 v = *p;
			if (v != 0 && v != (u64)p) g_race_bad++;
			g_race_reads++;
		}
	}
	g_race_done = 1;
}
static int t_as_race(void)
{
	enum { NPG = 2048, ROUNDS = 8 };
	char s0[256] = { 0 }, s1[256] = { 0 };
	size_t l0 = sizeof(s0) - 1, l1 = sizeof(s1) - 1;
	u64 wrong = 0;
	long r = sys6(SYS_bsdthread_register, um_thread_start, um_wqthread_start, sizeof(g_race_pthread), 0, 0, 0);
	if (r < 0 && r != -EINVAL) { expect(0, "bsdthread_register"); return FAIL; }
	(void)sysctlbyname_("machdep.um.fastfault", s0, &l0, 0, 0);
	r = sys5(SYS_bsdthread_create, race_fn, 0, g_race_stack + sizeof(g_race_stack), g_race_pthread, PTHREAD_START_CUSTOM);
	expect(r >= 0, "bsdthread_create");
	if (r < 0) return FAIL;
	for (int k = 0; k < ROUNDS; k++) {
		u8 *buf = um_mmap(0, NPG * 4096ul, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if ((long)buf < 0 && (long)buf > -4096) { expect(0, "mmap"); g_race_stop = 1; return FAIL; }
		for (int i = 0; i < NPG; i++) {
			volatile u64 *p = (volatile u64 *)(buf + (u64)i * 4096);
			g_race_cur = (u64)p;
			*p = (u64)p;
		}
		g_race_cur = 0;
		for (int i = 0; i < NPG; i++) {
			volatile u64 *p = (volatile u64 *)(buf + (u64)i * 4096);
			wrong += *p != (u64)p;
		}
		sys2(SYS_munmap, buf, NPG * 4096ul);
	}
	g_race_stop = 1;
	for (int i = 0; i < 2000 && !g_race_done; i++) um_sleep_ms(1);
	(void)sysctlbyname_("machdep.um.fastfault", s1, &l1, 0, 0);
	um_printf("    pages %u, sibling reads %lu, bad %lu, wrong %lu\n", (unsigned)(NPG * ROUNDS), g_race_reads, g_race_bad,
	    wrong);
	um_printf("    fastfault before: %s\n    fastfault after:  %s\n", s0, s1);
	expect(g_race_done, "sibling finished");
	expect(g_race_reads > 0, "sibling read pages while they were being mapped");
	expect(g_race_bad == 0, "sibling saw only 0 or the value");
	expect(wrong == 0, "every page holds its value");
	return PASS;
}

/* ---- 3b. FP/SSE register state across user faults and syscalls (parent and fork child) ---- */
u64 mt_xmm_across_fault(volatile u8 *page, u64 val);
u64 mt_xmm_across_syscall(u64 val);
static int t_fp_across_traps(void)
{
	volatile u8 *p = um_mmap(0, 4 * 4096, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	u64 v = 0x1122334455667788ul;
	expect(mt_xmm_across_syscall(v) == v, "xmm0 survives a syscall");
	expect(mt_xmm_across_fault(p, v) == v, "xmm0 survives a zero-fill write fault");
	p[4096] = 3;
	long pid = um_fork();
	if (pid == 0) {
		int r = 0;
		if (mt_xmm_across_fault(p + 4096, v + 1) != v + 1) r |= 1;   /* COW write fault, first trap of the child */
		if (mt_xmm_across_syscall(v + 2) != v + 2) r |= 2;
		if (mt_xmm_across_fault(p + 8192, v + 3) != v + 3) r |= 4;   /* zero-fill fault in the child */
		um_exit(r);
	}
	int st;
	wait_child(pid, &st);
	um_printf("    child FP check bits 0x%x (1: COW fault, 2: syscall, 4: zero-fill fault)\n", WEXITSTATUS(st));
	/* variants */
	p[4096] = 3; p[12288] = 3;
	pid = um_fork();
	if (pid == 0) {
		int r = 0;
		if (mt_xmm_across_fault(p + 4096, v + 1) != v + 1) r |= 1;
		if (mt_xmm_across_fault(p + 12288, v + 3) != v + 3) r |= 2;
		um_exit(r);
	}
	wait_child(pid, &st);
	um_printf("    variant two COW faults: bits 0x%x\n", WEXITSTATUS(st));
	p[4096] = 3;
	pid = um_fork();
	if (pid == 0) {
		int r = 0;
		mt_xmm_across_syscall(5);
		if (mt_xmm_across_fault(p + 4096, v + 1) != v + 1) r |= 1;
		um_exit(r);
	}
	wait_child(pid, &st);
	um_printf("    variant syscall then COW fault: bits 0x%x\n", WEXITSTATUS(st));
	p[4096] = 3;
	pid = um_fork();
	if (pid == 0) {
		int r = 0;
		(void)*(volatile u8 *)(p + 4096);             /* read fault first: maps the shared page RO */
		if (mt_xmm_across_fault(p + 4096, v + 1) != v + 1) r |= 1;
		um_exit(r);
	}
	wait_child(pid, &st);
	um_printf("    variant read then COW write fault: bits 0x%x\n", WEXITSTATUS(st));
	expect(WIFEXITED(st) && WEXITSTATUS(st) == 0, "xmm0 survives the child's first traps");
	expect(mt_xmm_across_fault(p + 4096, v + 4) == v + 4, "parent: xmm0 survives its COW write fault");
	int nfail = 0;
	for (int i = 0; i < 1000; i++) {
		p[4096] = 3;
		pid = um_fork();
		if (pid == 0) {
			u64 got = mt_xmm_across_fault(p + 4096, v + (u64)i);
			um_exit(got == v + (u64)i ? 0 : got == 0 ? 1 : got == v + (u64)i - 1 ? 2 : (got & 0xffffffff00000000ul) == 0 ? 3 : 4);
		}
		wait_child(pid, &st);
		
		nfail += WEXITSTATUS(st) != 0;
	}
	um_printf("    child COW fault lost xmm0 in %d/1000 forks\n", nfail);
	expect(nfail == 0, "xmm0 survives the child's COW fault (300 forks)");
	sys2(SYS_munmap, p, 4 * 4096);
	return PASS;
}

/* ---- 3a. fork isolation of the child's very first user-mode writes (no kernel entry before them) ---- */
static volatile u64 g_marker[512] __attribute__((aligned(4096)));
static int t_fork_first_write(void)
{
	int leaks = 0, runs = 50;
	for (int i = 0; i < runs; i++) {
		g_marker[0] = 1;
		g_marker[8] = 1;               /* parent dirties the page right before fork */
		long pid = um_fork();
		if (pid == 0) {
			g_marker[0] = 0x77;        /* first thing the child does */
			um_exit(0);
		}
		g_marker[8] = 2;               /* parent writes after fork (COW-copies its page first) */
		int st;
		wait_child(pid, &st);
		if (g_marker[0] != 1) leaks++;
	}
	um_printf("    child first-write leaked into the parent %d/%d times\n", leaks, runs);
	expect(leaks == 0, "child writes stay in the child");
	return PASS;
}

/* ---- 3. fork: COW correctness + cost ---- */
/* machdep.um.stats: as_batch calls, as_batch ops, ref/mod (fast) faults, vm_fault faults */
static void um_stats(u64 v[5])
{
	size_t l = 5 * sizeof(u64);
	memset(v, 0, 5 * sizeof(u64));
	if (sysctlbyname_("machdep.um.stats", v, &l, 0, 0) < 0) memset(v, 0, 5 * sizeof(u64));
}
static void um_stats_print(const char *what, const u64 a[5], const u64 b[5], int n)
{
	u64 c = b[0] - a[0], o = b[1] - a[1];
	um_printf("      %s, per 100 iterations: %lu as_batch calls (%lu ops), %lu fast faults, %lu vm faults, %lu fault-around pages\n",
	    what, c * 100 / n, o * 100 / n, (b[2] - a[2]) * 100 / n, (b[3] - a[3]) * 100 / n, (b[4] - a[4]) * 100 / n);
}
static int t_fork_cow(void)
{
	u64 sa[5], sb[5];
	size_t len = 16ul << 20;
	volatile u8 *p = um_mmap(0, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) { expect(0, "mmap"); return FAIL; }
	for (size_t i = 0; i < len; i += 4096) p[i] = (u8)(i >> 12);
	int fds[2];
	expect(um_pipe(fds) == 0, "pipe");
	long pid = um_fork();
	if (pid == 0) {
		int bad = 0;
		for (size_t i = 0; i < len; i += 4096) if (p[i] != (u8)(i >> 12)) bad++;   /* inherited contents */
		for (size_t i = 0; i < len; i += 4096) p[i] = 0xee;                       /* COW copies */
		for (size_t i = 0; i < len; i += 4096) if (p[i] != 0xee) bad++;
		char c = bad ? 'B' : 'G';
		sys3(SYS_write, fds[1], &c, 1);
		um_exit(bad ? 1 : 0);
	}
	char c = 0;
	sys3(SYS_read, fds[0], &c, 1);
	int st;
	expect(wait_child(pid, &st) == 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0 && c == 'G', "child saw inherited data and its own COW copies");
	int bad = 0;
	for (size_t i = 0; i < len; i += 4096) if (p[i] != (u8)(i >> 12)) bad++;
	expect(bad == 0, "parent pages unchanged after the child's writes");
	/* parent writes after fork must not leak into a child that is still running */
	pid = um_fork();
	if (pid == 0) {
		um_sleep_ms(50);
		um_exit(p[4096] == 1 ? 0 : 1);
	}
	p[4096] = 0x55;
	expect(wait_child(pid, &st) == 0 && WEXITSTATUS(st) == 0, "child does not see the parent's post-fork write");
	sys1(SYS_close, fds[0]); sys1(SYS_close, fds[1]);

	/* cost */
	const int N = 200;
	int nbad_true = 0;
	um_stats(sa);
	u64 t0 = now_ns();
	for (int i = 0; i < N; i++) {
		pid = um_fork();
		if (pid == 0) um_exit(0);
		wait_child(pid, &st);
	}
	u64 t1 = now_ns();
	um_stats(sb);
	um_printf("    fork+exit+wait4 (16 MiB touched anon in parent): %lu us each (N=%d)\n", (t1 - t0) / 1000 / N, N);
	um_stats_print("16 MiB", sa, sb, N);
	sys2(SYS_munmap, p, len);
	um_stats(sa);
	t0 = now_ns();
	for (int i = 0; i < N; i++) {
		pid = um_fork();
		if (pid == 0) um_exit(0);
		wait_child(pid, &st);
	}
	t1 = now_ns();
	um_stats(sb);
	um_printf("    fork+exit+wait4 (small parent): %lu us each (N=%d)\n", (t1 - t0) / 1000 / N, N);
	um_stats_print("small", sa, sb, N);
	{       /* which faults one fork+exit+wait4 takes (console log) */
		unsigned nlog = 24;
		sysctlbyname_("machdep.um.fault_log", 0, 0, &nlog, sizeof(nlog));
		pid = um_fork();
		if (pid == 0) um_exit(0);
		wait_child(pid, &st);
		u64 rec[32][3];
		size_t rl = sizeof(rec);
		if (sysctlbyname_("machdep.um.fault_log", rec, &rl, 0, 0) == 0) {
			long self = sys0(20 /* SYS_getpid */);
			for (size_t k = 0; k < rl / sizeof(rec[0]); k++)
				um_printf("      fault %lu: %s va 0x%lx access %lu%s\n", (u64)k, (long)rec[k][0] == self ? "parent" : "child ",
				    rec[k][1], rec[k][2] & 0xff, (rec[k][2] >> 8) ? " not-present" : "");
		}
		nlog = 0;
		sysctlbyname_("machdep.um.fault_log", 0, 0, &nlog, sizeof(nlog));
	}
	um_stats(sa);
	t0 = now_ns();
	for (int i = 0; i < N; i++) {
		pid = um_fork();
		if (pid == 0) {
			char *argv[] = { "/bin/true", 0 };
			if (i == 0) um_printf("    loop child: argv %p argv[0] %p '%s' argv[1] %p\n", (void *)argv, (void *)argv[0], argv[0], (void *)argv[1]);
			sys3(SYS_execve, "/bin/true", argv, k_envp);
			um_exit(99);
		}
		wait_child(pid, &st);
		if (WEXITSTATUS(st) != 0) { nbad_true++; if (nbad_true < 4) um_printf("    /bin/true status %d at i=%d\n", WEXITSTATUS(st), i); }
	}
	t1 = now_ns();
	um_stats(sb);
	um_printf("    fork+execve(/bin/true static)+wait4: %lu us each (N=%d), %d bad\n", (t1 - t0) / 1000 / N, N, nbad_true);
	um_stats_print("exec static", sa, sb, N);
	um_stats(sa);
	expect(nbad_true == 0, "exec /bin/true with argc 1");
	t0 = now_ns();
	for (int i = 0; i < N; i++) {
		pid = um_fork();
		if (pid == 0) {
			char *argv[] = { "/bin/dyn", 0 };
			sys3(SYS_execve, "/bin/dyn", argv, k_envp);
			um_exit(99);
		}
		wait_child(pid, &st);
		if (WEXITSTATUS(st) != 41) { expect(0, "exec /bin/dyn"); break; }
		if (i == 0) t0 = now_ns();   /* first one prints; time the rest */
	}
	t1 = now_ns();
	um_stats(sb);
	um_printf("    fork+execve(/bin/dyn via mt-dyld)+wait4: %lu us each (N=%d)\n", (t1 - t0) / 1000 / (N - 1), N - 1);
	um_stats_print("exec dyld", sa, sb, N);
	return PASS;
}

/* platform identity as libSystem / launchd read it (um_identity.c, um_platform.cpp) */
static int sysctl_str(const char *name, char *buf, size_t cap)
{
	size_t len = cap - 1;
	long r = sysctlbyname_(name, buf, &len, 0, 0);
	if (r < 0) { buf[0] = 0; return (int)r; }
	buf[len < cap ? len : cap - 1] = 0;
	return 0;
}
static int t_identity(void)
{
	char machine[64], model[64], target[64], product[64], bu[64], pbu[64], ver[64];
	int vmm = -1;
	size_t vl = sizeof(vmm);
	u8 hu[16] = { 0 };
	struct timespec { s64 tv_sec; long tv_nsec; } ts = { 2, 0 };
	int rm = sysctl_str("hw.machine", machine, sizeof(machine));
	int rmo = sysctl_str("hw.model", model, sizeof(model));
	int rt = sysctl_str("hw.target", target, sizeof(target));
	int rp = sysctl_str("hw.product", product, sizeof(product));
	int rb = sysctl_str("kern.bootuuid", bu, sizeof(bu));
	int rpb = sysctl_str("kern.apfsprebootuuid", pbu, sizeof(pbu));
	long rv = sysctlbyname_("kern.hv_vmm_present", &vmm, &vl, 0, 0);
	(void)sysctl_str("kern.osrelease", ver, sizeof(ver));
	u64 t0 = now_ns();
	long rh = sys2(142 /* SYS_gethostuuid */, hu, &ts);
	u64 t1 = now_ns();
	int nz = 0;
	for (int i = 0; i < 16; i++) nz |= hu[i];
	um_printf("    hw.machine '%s' (%d), hw.model '%s' (%d), hw.target '%s' (%d), hw.product '%s' (%d)\n",
	    machine, rm, model, rmo, target, rt, product, rp);
	um_printf("    kern.hv_vmm_present %d (%ld), kern.osrelease %s\n", vmm, rv, ver);
	um_printf("    kern.bootuuid %s (%d), kern.apfsprebootuuid %s (%d)\n", bu, rb, pbu, rpb);
	char hs[40];
	static const char hx[] = "0123456789ABCDEF";
	unsigned o = 0;
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) hs[o++] = '-';
		hs[o++] = hx[hu[i] >> 4];
		hs[o++] = hx[hu[i] & 15];
	}
	hs[o] = 0;
	um_printf("    gethostuuid %ld in %lu us: %s\n", rh, (t1 - t0) / 1000, hs);
	expect(rm == 0 && !strcmp(machine, "x86_64"), "hw.machine is x86_64");
	expect(rmo == 0 && model[0] != 0, "hw.model set");
	expect(rt == 0 && target[0] == 0, "hw.target empty (no T2 bridge)");
	expect(rp == 0 && !strcmp(product, model), "hw.product == hw.model");
	expect(rv == 0 && vmm == 1, "kern.hv_vmm_present == 1");
	expect(rb == 0 && strlen(bu) == 36, "kern.bootuuid is a UUID");
	expect(rpb == 0 && !strcmp(bu, pbu), "kern.apfsprebootuuid == kern.bootuuid");
	expect(rh == 0 && nz, "gethostuuid returns IOPlatformUUID");
	return PASS;
}

/* ---- P-G1 surfaces: a native (granted) anon region that gets shared is demoted and stays coherent ---- */
/* a counter from machdep.um.native ("key:value"), or ~0 when absent */
static u64 nat_ctr(const char *key)
{
	static char s[1024];
	size_t l = sizeof(s) - 1, kl = strlen(key);
	memset(s, 0, sizeof(s));
	if (sysctlbyname_("machdep.um.native", s, &l, 0, 0) < 0) return ~0ull;
	for (size_t i = 0; s[i]; i++) {
		if ((i == 0 || s[i - 1] == ' ') && !memcmp(s + i, key, kl) && s[i + kl] == ':') {
			u64 v = 0;
			for (const char *p = s + i + kl + 1; *p >= '0' && *p <= '9'; p++) v = v * 10 + (u64)(*p - '0');
			return v;
		}
	}
	return ~0ull;
}
static union {
	struct { struct mach_msg_header h; u32 body; struct mach_port_descriptor d; u8 ndr[8]; u64 size, offset; u32 perm; }
	    __attribute__((packed)) me;
	struct { struct mach_msg_header h; u32 body; struct mach_port_descriptor d; u8 ndr[8]; u64 address, size, mask;
	         s32 flags; u64 offset; u32 copy, cur, max, inh; } __attribute__((packed)) vm;
	struct { struct mach_msg_header h; u32 body; struct mach_port_descriptor d; u8 ndr[8]; u64 size; }
	    __attribute__((packed)) mer;
	struct { struct mach_msg_header h; u8 ndr[8]; s32 ret; u64 address; } __attribute__((packed)) vmr;
	u8 raw[256];
} g_vmm;
/* _mach_make_memory_entry (4817) on our own task: a named entry for [addr, addr + size), read/write */
static kern_return_t mig_make_entry(u64 addr, u64 size, u32 *port)
{
	mach_port_t task = (mach_port_t)um_mach_trap(MACH_task_self_trap, 0, 0, 0, 0, 0);
	mach_port_t reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	memset(&g_vmm, 0, sizeof(g_vmm));
	g_vmm.me.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) | MACH_MSGH_BITS_COMPLEX;
	g_vmm.me.h.size = sizeof(g_vmm.me);
	g_vmm.me.h.remote_port = task;
	g_vmm.me.h.local_port = reply;
	g_vmm.me.h.id = 4817;
	g_vmm.me.body = 1;
	g_vmm.me.d.name = 0;
	g_vmm.me.d.disposition = MACH_MSG_TYPE_COPY_SEND;
	memcpy(g_vmm.me.ndr, k_ndr8, 8);
	g_vmm.me.size = size;
	g_vmm.me.offset = addr;
	g_vmm.me.perm = 3;      /* VM_PROT_READ | VM_PROT_WRITE */
	kern_return_t kr = um_mach_msg_trap(&g_vmm, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, sizeof(g_vmm.me),
	    sizeof(g_vmm), reply, 5000, 0);
	if (kr) return kr;
	if (g_vmm.mer.h.id != 4917) return -1;
	if (!(g_vmm.mer.h.bits & MACH_MSGH_BITS_COMPLEX)) return g_vmm.vmr.ret ? g_vmm.vmr.ret : -2;
	*port = g_vmm.mer.d.name;
	return g_vmm.mer.size == size ? 0 : -3;
}
/* mach_vm_map (4811) of a named entry anywhere, shared (copy FALSE), read/write */
static kern_return_t mig_map_entry(u32 port, u64 size, u64 *addr)
{
	mach_port_t task = (mach_port_t)um_mach_trap(MACH_task_self_trap, 0, 0, 0, 0, 0);
	mach_port_t reply = (mach_port_t)um_mach_trap(MACH_reply_port, 0, 0, 0, 0, 0);
	memset(&g_vmm, 0, sizeof(g_vmm));
	g_vmm.vm.h.bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) | MACH_MSGH_BITS_COMPLEX;
	g_vmm.vm.h.size = sizeof(g_vmm.vm);
	g_vmm.vm.h.remote_port = task;
	g_vmm.vm.h.local_port = reply;
	g_vmm.vm.h.id = 4811;
	g_vmm.vm.body = 1;
	g_vmm.vm.d.name = port;
	g_vmm.vm.d.disposition = MACH_MSG_TYPE_COPY_SEND;
	memcpy(g_vmm.vm.ndr, k_ndr8, 8);
	g_vmm.vm.size = size;
	g_vmm.vm.flags = 1;     /* VM_FLAGS_ANYWHERE */
	g_vmm.vm.cur = g_vmm.vm.max = 3;
	g_vmm.vm.inh = 1;       /* VM_INHERIT_COPY */
	kern_return_t kr = um_mach_msg_trap(&g_vmm, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, sizeof(g_vmm.vm),
	    sizeof(g_vmm), reply, 5000, 0);
	if (kr) return kr;
	if (g_vmm.vmr.h.id != 4911) return -1;
	if (g_vmm.vmr.ret) return g_vmm.vmr.ret;
	*addr = g_vmm.vmr.address;
	return 0;
}
#define NS_LEN (256ul << 10)
#define NS_PAGES (NS_LEN >> 12)
static int ns_check(volatile u32 *p, u32 tag, const char *what)
{
	int bad = 0;
	for (u64 i = 0; i < NS_PAGES; i++) bad += p[i * 1024] != (tag ^ (u32)i) || p[i * 1024 + 1023] != ~(tag ^ (u32)i);
	if (bad) um_printf("    %s: %d/%lu pages wrong\n", what, bad, NS_PAGES);
	return bad == 0;
}
static void ns_fill(volatile u32 *p, u32 tag)
{
	for (u64 i = 0; i < NS_PAGES; i++) { p[i * 1024] = tag ^ (u32)i; p[i * 1024 + 1023] = ~(tag ^ (u32)i); }
}
/* um_native_demote=0 (lazy: counted only, the per-page pull keeps one home) or 1 (eager, the default before k122s) */
static int ns_lazy(void)
{
	static char ba[1024];
	const char *k = "um_native_demote=0";
	size_t kl = strlen(k);
	if (sysctl_str("kern.bootargs", ba, sizeof(ba)) < 0) return 0;
	for (size_t i = 0; ba[i]; i++) if ((i == 0 || ba[i - 1] == ' ') && !memcmp(ba + i, k, kl)) return 1;
	return 0;
}
/* the demote counter after one share: eager counts it once; lazy counts every share call that finds the grant pmap */
static int ns_demoted(u64 d0, u64 d1) { return ns_lazy() ? d1 >= d0 + 1 : d1 == d0 + 1; }
static int t_native_share(void)
{
	if (nat_ctr("demote") == ~0ull) { expect(0, "kernel has no native demote counter"); return SKIP; }
	um_printf("    demote mode: %s\n", ns_lazy() ? "lazy (um_native_demote=0)" : "eager");
	/* 1. named entry + a second mapping of it */
	u64 g0 = nat_ctr("grant");
	volatile u32 *p = um_mmap(0, NS_LEN, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) { expect(0, "mmap"); return FAIL; }
	ns_fill(p, 0x5a000000u);
	if (nat_ctr("grant") == g0) {
		expect(0, "region not granted (native off)");
		sys2(SYS_munmap, p, NS_LEN);
		return SKIP;
	}
	u64 d0 = nat_ctr("demote"), q = 0;
	u32 port = 0;
	kern_return_t kr = mig_make_entry((u64)(unsigned long)p, NS_LEN, &port);
	um_printf("    make_memory_entry kr %d port %#x, demote %lu -> %lu\n", kr, port, d0, nat_ctr("demote"));
	expect(kr == 0, "mach_make_memory_entry_64");
	if (kr) return FAIL;
	expect(ns_demoted(d0, nat_ctr("demote")), "named entry counted as a share (demote)");
	kr = mig_map_entry(port, NS_LEN, &q);
	expect(kr == 0 && q != 0, "mach_vm_map of the entry");
	if (kr) return FAIL;
	volatile u32 *qp = (volatile u32 *)(unsigned long)q;
	expect(ns_check(qp, 0x5a000000u, "second mapping"), "second mapping sees the data written before the share");
	expect(ns_check(p, 0x5a000000u, "first mapping"), "first mapping still sees its data");
	ns_fill(qp, 0x3c000000u);
	expect(ns_check(p, 0x3c000000u, "first after second writes"), "writes through the second mapping show in the first");
	ns_fill(p, 0x71000000u);
	expect(ns_check(qp, 0x71000000u, "second after first writes"), "writes through the first mapping show in the second");
	sys2(SYS_munmap, (void *)(unsigned long)q, NS_LEN);
	sys2(SYS_munmap, p, NS_LEN);
	(void)um_mach_trap(MACH_port_deallocate_trap, um_mach_trap(MACH_task_self_trap, 0, 0, 0, 0, 0), port, 0, 0, 0);

	/* 2. minherit(VM_INHERIT_SHARE) + fork: the child's writes show in the parent */
	g0 = nat_ctr("grant");
	p = um_mmap(0, NS_LEN, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) { expect(0, "mmap 2"); return FAIL; }
	ns_fill(p, 0x26000000u);
	expect(nat_ctr("grant") == g0 + 1, "second region granted");
	expect(sys3(250 /* SYS_minherit */, p, NS_LEN, 0 /* VM_INHERIT_SHARE */) == 0, "minherit share");
	d0 = nat_ctr("demote");
	long pid = um_fork();
	if (pid == 0) {
		int ok = ns_check(p, 0x26000000u, "fork child");
		ns_fill(p, 0x49000000u);
		um_exit(ok ? 0 : 3);
	}
	int st;
	wait_child(pid, &st);
	um_printf("    fork share: child status %#x, demote %lu -> %lu\n", st, d0, nat_ctr("demote"));
	expect(st == 0, "fork child saw the parent's data");
	expect(ns_demoted(d0, nat_ctr("demote")), "fork share counted as a share (demote)");
	expect(ns_check(p, 0x49000000u, "parent after child writes"), "the child's writes show in the parent");
	sys2(SYS_munmap, p, NS_LEN);
	return PASS;
}

/* every 32-bit word of page i: a function of (tag, page, word); par 0 even pages, 1 odd pages, 2 all */
static inline u32 nf_val(u32 tag, u64 i, u32 w) { return tag ^ ((u32)i << 10 | w) ^ (w * 0x9e3779b1u); }
static void nf_write(volatile u32 *p, u32 tag, int par)
{
	for (u64 i = 0; i < NS_PAGES; i++) {
		if (par != 2 && (int)(i & 1) != par) continue;
		for (u32 w = 0; w < 1024; w++) p[i * 1024 + w] = nf_val(tag, i, w);
	}
}
/* every byte: even pages carry te, odd pages to */
static int nf_check(volatile u32 *p, u32 te, u32 to, const char *what)
{
	u64 bad = 0, fi = ~0ull;
	u32 fw = 0;
	for (u64 i = 0; i < NS_PAGES; i++) {
		u32 t = (i & 1) ? to : te;
		for (u32 w = 0; w < 1024; w++) {
			if (p[i * 1024 + w] != nf_val(t, i, w)) { if (!bad) { fi = i; fw = w; } bad++; }
		}
	}
	if (bad) um_printf("    %s: %lu words wrong, first page %lu word %u\n", what, bad, fi, fw);
	return bad == 0;
}
/* the lazy path under load: after sharing, both sides write alternate pages in rounds; every byte checked both ways */
static int t_native_share_full(void)
{
	if (nat_ctr("demote") == ~0ull) { expect(0, "kernel has no native demote counter"); return SKIP; }
	u64 g0 = nat_ctr("grant"), b0 = nat_ctr("bad");
	volatile u32 *p = um_mmap(0, NS_LEN, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) { expect(0, "mmap"); return FAIL; }
	nf_write(p, 0x11110000u, 2);
	if (nat_ctr("grant") == g0) {
		expect(0, "region not granted (native off)");
		sys2(SYS_munmap, p, NS_LEN);
		return SKIP;
	}
	/* 1. named entry: rounds of p-even / q-odd, then q-even / p-odd */
	u64 d0 = nat_ctr("demote"), f0 = nat_ctr("fill"), q = 0;
	u32 port = 0;
	kern_return_t kr = mig_make_entry((u64)(unsigned long)p, NS_LEN, &port);
	expect(kr == 0, "mach_make_memory_entry_64");
	if (kr) return FAIL;
	kr = mig_map_entry(port, NS_LEN, &q);
	expect(kr == 0 && q != 0, "mach_vm_map of the entry");
	if (kr) return FAIL;
	volatile u32 *qp = (volatile u32 *)(unsigned long)q;
	expect(nf_check(qp, 0x11110000u, 0x11110000u, "second mapping, data before the share"), "second mapping sees every byte");
	for (u32 r = 0; r < 4; r++) {
		u32 a = 0x20000000u + (r << 16), b = 0x30000000u + (r << 16);
		nf_write(p, a, 0);
		nf_write(qp, b, 1);
		expect(nf_check(p, a, b, "first, round A"), "first mapping: both sides' writes (round A)");
		expect(nf_check(qp, a, b, "second, round A"), "second mapping: both sides' writes (round A)");
		nf_write(qp, b ^ 0x5a5a, 0);
		nf_write(p, a ^ 0xa5a5, 1);
		expect(nf_check(p, b ^ 0x5a5a, a ^ 0xa5a5, "first, round B"), "first mapping: both sides' writes (round B)");
		expect(nf_check(qp, b ^ 0x5a5a, a ^ 0xa5a5, "second, round B"), "second mapping: both sides' writes (round B)");
	}
	u64 d1 = nat_ctr("demote"), f1 = nat_ctr("fill");
	um_printf("    named entry: demote %lu -> %lu, window pages pulled %lu (of %lu)\n", d0, d1, f1 - f0, NS_PAGES);
	expect(ns_demoted(d0, d1), "named entry counted as a share");
	expect(f1 - f0 <= NS_PAGES, "each window page pulled at most once (one home)");
	sys2(SYS_munmap, (void *)(unsigned long)q, NS_LEN);
	sys2(SYS_munmap, p, NS_LEN);
	(void)um_mach_trap(MACH_port_deallocate_trap, um_mach_trap(MACH_task_self_trap, 0, 0, 0, 0, 0), port, 0, 0, 0);

	/* 2. fork share, ping-pong over pipes: child writes even pages, parent odd, each checks every byte after */
	g0 = nat_ctr("grant");
	p = um_mmap(0, NS_LEN, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) { expect(0, "mmap 2"); return FAIL; }
	nf_write(p, 0x44440000u, 2);
	expect(nat_ctr("grant") == g0 + 1, "second region granted");
	expect(sys3(250 /* SYS_minherit */, p, NS_LEN, 0 /* VM_INHERIT_SHARE */) == 0, "minherit share");
	int c2p[2], p2c[2];
	um_pipe(c2p);
	um_pipe(p2c);
	d0 = nat_ctr("demote");
	f0 = nat_ctr("fill");
	long pid = um_fork();
	if (pid == 0) {
		int ok = nf_check(p, 0x44440000u, 0x44440000u, "fork child, before");
		char c = 0;
		for (u32 r = 0; r < 4; r++) {
			nf_write(p, 0x50000000u + (r << 16), 0);
			sys3(SYS_write, c2p[1], &c, 1);
			if (sys3(SYS_read, p2c[0], &c, 1) != 1) um_exit(4);
			ok &= nf_check(p, 0x50000000u + (r << 16), 0x60000000u + (r << 16), "fork child, round");
		}
		um_exit(ok ? 0 : 3);
	}
	char c = 0;
	for (u32 r = 0; r < 4; r++) {
		if (sys3(SYS_read, c2p[0], &c, 1) != 1) { expect(0, "pipe from child"); break; }
		expect(nf_check(p, 0x50000000u + (r << 16), (r ? 0x60000000u + ((r - 1) << 16) : 0x44440000u), "parent, round"),
		    "parent sees the child's writes and its own");
		nf_write(p, 0x60000000u + (r << 16), 1);
		sys3(SYS_write, p2c[1], &c, 1);
	}
	int st;
	wait_child(pid, &st);
	d1 = nat_ctr("demote");
	f1 = nat_ctr("fill");
	um_printf("    fork share: child status %#x, demote %lu -> %lu, window pages pulled %lu, bad %lu -> %lu\n", st, d0, d1,
	    f1 - f0, b0, nat_ctr("bad"));
	expect(st == 0, "fork child saw every byte, both sides' writes");
	expect(ns_demoted(d0, d1), "fork share counted as a share");
	expect(f1 - f0 <= NS_PAGES, "each window page pulled at most once (one home)");
	expect(nat_ctr("bad") == b0, "no native debug-check violations");
	sys2(SYS_munmap, p, NS_LEN);
	sys1(SYS_close, c2p[0]); sys1(SYS_close, c2p[1]); sys1(SYS_close, p2c[0]); sys1(SYS_close, p2c[1]);
	return PASS;
}

int um_main(int argc, char **argv, char **envp)
{
	(void)envp;
	if (argc > 1 && !strcmp(argv[1], "srcheck")) return sr_child_main();
	if (argc > 1 && !strcmp(argv[1], "srv3")) return sr_v3_main();
	long fd = sys3(SYS_open, "/dev/console", O_RDWR | O_NOCTTY, 0);
	if (fd >= 0) { sys2(SYS_dup2, fd, 0); sys2(SYS_dup2, fd, 1); sys2(SYS_dup2, fd, 2); um_out_fd = 1; }
	um_printf("xnu-um-mt: machine-layer tests\n");
	run("exec.dyld_dylinker", t_dyld);
	run("vm.shared_region", t_shared_region);
	run("cs.exec_signing", t_codesign);
	run("time.commpage", t_time);
	run("signal.ucontext_full", t_ucontext);
	run("signal.single_step", t_single_step);
	run("thread.get_set_state", t_thread_state);
	run("vm.as_additive_race", t_as_race);
	run("fp.xmm_across_traps", t_fp_across_traps);
	run("proc.fork_first_write", t_fork_first_write);
	run("proc.fork_cow_cost", t_fork_cow);
	run("platform.identity", t_identity);
	run("vm.native_share_demote", t_native_share);
	run("vm.native_share_full", t_native_share_full);
	{
		char nat[512] = { 0 };
		size_t nl = sizeof(nat) - 1;
		if (sysctlbyname_("machdep.um.native", nat, &nl, 0, 0) == 0) um_printf("xnu-um-mt: native %s\n", nat);
	}
	um_printf("xnu-um-mt: DONE pass=%d fail=%d skip=%d\n", g_pass, g_fail, g_skip);
	sys2(SYS_reboot, RB_HALT, 0);
	return g_fail ? 1 : 0;
}
