/*
 * umld-kextlink: link kext bundles against a kernel image exactly as `xnu-um --kext` does, but without
 * booting: the kernel and the kexts are mapped into anonymous memory (no code runs), then the per-kext
 * report (dependencies, vtable patching, unresolved imports grouped by owning subsystem) is printed.
 *
 *   umld-kextlink --kernel K [--kext-dir DIR]... [--kext-builtin ID]... [-v] [--xml FILE] [--check-start]
 *                 (X.kext | binary | bundle-id)...
 *   --xml FILE   write the combined _PrelinkInfoDictionary plist the kernel side receives (P-K1)
 *   exit status: 0 all linked, 1 a kext failed to link, 2 usage / kernel load error
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "kc.h"
#include "kext.h"
#include "loader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
	const char *kernel = NULL, *xml = NULL, *dirs[16], *want[256], *kcp[2] = { NULL, NULL }, *bjson = NULL, *vtdiff = NULL;
	unsigned nd = 0, nw = 0;
	int verbose = 0;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--kernel") && v) { kernel = v; i++; }
		else if (!strcmp(a, "--kext-dir") && v && nd < 16) { dirs[nd++] = v; i++; }
		else if (!strcmp(a, "--kext-builtin") && v) { um_kext_builtin(v); i++; }
		else if (!strcmp(a, "--kext-builtins") && v) { bjson = v; i++; }
		else if (!strcmp(a, "--kc-boot") && v) { kcp[0] = v; i++; }
		else if (!strcmp(a, "--kc") && v) { kcp[1] = v; i++; }
		else if (!strcmp(a, "--vtdiff") && v) { vtdiff = v; i++; }
		else if (!strcmp(a, "--xml") && v) { xml = v; i++; }
		else if ((!strcmp(a, "--kext") || !strcmp(a, "--kext-bundle")) && v && nw < 256) { want[nw++] = v; i++; }
		else if (!strcmp(a, "-v")) verbose = 1;
		else if (a[0] != '-' && nw < 256) want[nw++] = a;
		else { fprintf(stderr, "usage: umld-kextlink --kernel K [--kext-dir DIR]... [--kext-builtin ID]... [--kext-builtins JSON] [--kc-boot KC] [--kc KC] [-v] [--xml FILE] kext...\n"); return 2; }
	}
	if (!kernel || (!nw && !vtdiff)) { fprintf(stderr, "umld-kextlink: need --kernel and at least one kext\n"); return 2; }
	char err[512];
	struct um_image *k = um_image_open(kernel, UM_ARCH_ANY, err, sizeof(err));
	if (!k) { fprintf(stderr, "umld-kextlink: %s\n", err); return 2; }
	struct um_load_opts lo = { .allow_undefined = 1, .no_protect = 1, .pac = UM_PAC_RAW, .hint = (void *)(uintptr_t)k->vmlo };
	if (um_image_load(k, &lo, err, sizeof(err))) { fprintf(stderr, "umld-kextlink: kernel: %s\n", err); return 2; }
	int nbk = um_kext_builtins_from_kernel(k);   /* the image's own builtin table wins (P-B2) */
	if (verbose)
		fprintf(stderr, "umld-kextlink: %d builtin ids from the kernel image\n", nbk);
	if (bjson && um_kext_builtin_file(bjson) < 0)
		fprintf(stderr, "umld-kextlink: cannot read %s\n", bjson);
	for (unsigned l = 0; l < 2; l++)
		if (kcp[l] && um_kc_open((int)l, kcp[l], err, sizeof(err))) { fprintf(stderr, "umld-kextlink: %s\n", err); return 2; }
	if (vtdiff)   /* --vtdiff all|SUBSTRING: Apple's boot-KC kernel vtables against ours */
		return um_kc_vtable_diff(stdout, k, strcmp(vtdiff, "all") ? vtdiff : NULL, verbose) > 0 ? 1 : 0;
	for (unsigned i = 0; i < nd; i++)
		if (um_kext_add_dir(dirs[i], err, sizeof(err)))
			fprintf(stderr, "umld-kextlink: %s\n", err);
	for (unsigned i = 0; i < nw; i++)
		if (um_kc_has(want[i])) {
			um_kc_request(want[i]);
		} else if (!um_kext_request(want[i], err, sizeof(err))) {
			fprintf(stderr, "umld-kextlink: %s\n", err);
			if (!strstr(err, "provided by the kernel"))
				return 1;
		}
	int fails = 0;
	if (kcp[0] || kcp[1]) {   /* KC entries (plus the KC dependencies of bundles) first, as xnu-um does */
		um_kext_request_kc_deps();
		struct um_kc_cfg cc = { .kernel = k, .alloc = NULL, .verbose = verbose };
		int r = um_kc_load(&cc, err, sizeof(err));
		if (r < 0) { fprintf(stderr, "umld-kextlink: %s\n", err); return 1; }
		fails += r;
	}
	struct um_kext_cfg kc = { .kernel = k, .base = lo, .hint = k->base + k->map_size + 0x100000, .verbose = verbose,
	                          .run_base = um_kext_run_base_for(k) };
	kc.base.no_protect = 1;
	fails += um_kext_link_all(&kc, err, sizeof(err));
	um_kext_report(stdout, verbose);
	if (xml) {
		const struct um_kext_info_hdr *h = (const void *)(uintptr_t)um_kext_build_info(NULL, NULL, NULL);
		FILE *f = h ? fopen(xml, "w") : NULL;
		if (!f || fwrite((const void *)(uintptr_t)h->prelink_xml, 1, h->prelink_len, f) != h->prelink_len) {
			fprintf(stderr, "umld-kextlink: cannot write %s\n", xml);
			return 2;
		}
		fclose(f);
		printf("prelink info: %u entries, %llu bytes of XML -> %s\n", h->count, (unsigned long long)h->prelink_len, xml);
	}
	return fails ? 1 : 0;
}
