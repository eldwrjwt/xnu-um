/*
 * xnu-um tests/userland: a tiny dylinker (our own code, not Apple's dyld), installed as /usr/lib/dyld.
 * Exercises the kernel's dynamic exec path (LC_LOAD_DYLINKER + LC_MAIN): the kernel maps the PIE main
 * executable and this MH_DYLINKER (both slid), and enters __dyld_start. We then
 *   1. find the main executable's single LC_LOAD_DYLIB and map that dylib with mmap(2),
 *   2. apply LC_DYLD_CHAINED_FIXUPS (DYLD_CHAINED_PTR_64 / _64_OFFSET rebases and binds) to both images,
 *      binding imports by name against the dylib's LC_SYMTAB exports,
 *   3. call main(argc, argv, envp, apple) at LC_MAIN entryoff and exit with its result.
 * Position independent (the kernel slides the dylinker): no pointer-initialized data.
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../lib/sys.h"

#define LC_SEGMENT_64 0x19
#define LC_SYMTAB 0x2
#define LC_LOAD_DYLIB 0xc
#define LC_MAIN 0x80000028u
#define LC_DYLD_CHAINED_FIXUPS 0x80000034u
#define MH_MAGIC_64 0xfeedfacfu
#define MH_DYLIB 6

struct mh64 { u32 magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved; };
struct lc { u32 cmd, cmdsize; };
struct seg64 { u32 cmd, cmdsize; char segname[16]; u64 vmaddr, vmsize, fileoff, filesize; s32 maxprot, initprot; u32 nsects, flags; };
struct symtab_cmd { u32 cmd, cmdsize, symoff, nsyms, stroff, strsize; };
struct dylib_cmd { u32 cmd, cmdsize, name_off, timestamp, cur, compat; };
struct entry_cmd { u32 cmd, cmdsize; u64 entryoff, stacksize; };
struct linkedit_cmd { u32 cmd, cmdsize, dataoff, datasize; };
struct nlist64 { u32 strx; u8 type, sect; u16 desc; u64 value; };
struct cf_header { u32 version, starts_offset, imports_offset, symbols_offset, imports_count, imports_format, symbols_format; };
struct __attribute__((packed)) cf_seg { u32 size; u16 page_size, pointer_format; u64 segment_offset; u32 max_valid_pointer; u16 page_count, page_start[1]; };

struct image {
	const struct mh64 *mh;   /* mapped header */
	u64 slide;               /* runtime - link-time address */
	u64 text_vmaddr;
	const struct seg64 *linkedit;
	const struct symtab_cmd *symtab;
	const struct linkedit_cmd *fixups;
	const struct entry_cmd *entry;
	const struct dylib_cmd *dylib;
	int ndylibs;
};

#define DIE(...) do { um_printf("dyld(xnu-um): " __VA_ARGS__); um_printf("\n"); um_exit(127); } while (0)

static void scan(struct image *im)
{
	const struct lc *c = (const struct lc *)(im->mh + 1);
	for (u32 i = 0; i < im->mh->ncmds; i++, c = (const struct lc *)((const u8 *)c + c->cmdsize)) {
		if (c->cmd == LC_SEGMENT_64) {
			const struct seg64 *s = (const void *)c;
			if (!strcmp(s->segname, "__TEXT")) im->text_vmaddr = s->vmaddr;
			if (!strcmp(s->segname, "__LINKEDIT")) im->linkedit = s;
		} else if (c->cmd == LC_SYMTAB) im->symtab = (const void *)c;
		else if (c->cmd == LC_DYLD_CHAINED_FIXUPS) im->fixups = (const void *)c;
		else if (c->cmd == LC_MAIN) im->entry = (const void *)c;
		else if (c->cmd == LC_LOAD_DYLIB) { im->dylib = (const void *)c; im->ndylibs++; }
	}
}

static const u8 *le_ptr(const struct image *im, u32 fileoff)
{
	return (const u8 *)(im->linkedit->vmaddr + im->slide + (fileoff - im->linkedit->fileoff));
}

static u64 lookup(const struct image *lib, const char *name)
{
	if (!lib->symtab) return 0;
	const struct nlist64 *nl = (const void *)le_ptr(lib, lib->symtab->symoff);
	const char *str = (const char *)le_ptr(lib, lib->symtab->stroff);
	for (u32 i = 0; i < lib->symtab->nsyms; i++)
		if ((nl[i].type & 0x0f) == 0x0f /* N_SECT | N_EXT */ && !strcmp(str + nl[i].strx, name))
			return nl[i].value + lib->slide;
	return 0;
}

/* returns number of binds */
static int apply_fixups(const struct image *im, const struct image *lib)
{
	if (!im->fixups) return 0;
	const u8 *hdr_b = le_ptr(im, im->fixups->dataoff);
	const struct cf_header *h = (const void *)hdr_b;
	if (h->version != 0 || h->imports_format != 1) DIE("unsupported chained fixups (version %u imports_format %u)", h->version, h->imports_format);
	static u64 imports[256];
	if (h->imports_count > 256) DIE("too many imports");
	const u32 *imp = (const u32 *)(hdr_b + h->imports_offset);
	for (u32 i = 0; i < h->imports_count; i++) {
		const char *nm = (const char *)hdr_b + h->symbols_offset + (imp[i] >> 9);
		imports[i] = lib ? lookup(lib, nm) : 0;
		if (!imports[i] && !((imp[i] >> 8) & 1)) DIE("symbol not found: %s", nm);
	}
	const u8 *si = hdr_b + h->starts_offset;
	u32 nseg = *(const u32 *)si;
	int binds = 0;
	for (u32 s = 0; s < nseg; s++) {
		u32 off = ((const u32 *)(si + 4))[s];
		if (!off) continue;
		const struct cf_seg *cs = (const void *)(si + off);
		if (cs->pointer_format != 2 && cs->pointer_format != 6) DIE("pointer_format %u unsupported", cs->pointer_format);
		for (u32 p = 0; p < cs->page_count; p++) {
			u16 ps = cs->page_start[p];
			if (ps == 0xffff) continue;
			u8 *loc = (u8 *)im->mh + cs->segment_offset + (u64)p * cs->page_size + ps;
			for (;;) {
				u64 v = *(u64 *)loc, next = (v >> 51) & 0xfff, nv;
				if (v >> 63) {   /* bind: ordinal 24, addend 8 */
					nv = imports[v & 0xffffff] + ((v >> 24) & 0xff);
					binds++;
				} else {         /* rebase: target 36, high8 8 */
					u64 t = v & 0xfffffffffull;
					nv = (((v >> 36) & 0xff) << 56) | (cs->pointer_format == 6 ? (u64)im->mh + t : t + im->slide);
				}
				*(u64 *)loc = nv;
				if (!next) break;
				loc += next * 4;
			}
		}
	}
	return binds;
}

static void map_dylib(const char *path, struct image *lib)
{
	static u8 hdr[8192];
	long fd = sys3(SYS_open, path, O_RDONLY, 0);
	if (fd < 0) DIE("open %s failed (%ld)", path, fd);
	if (sys3(SYS_read, fd, hdr, sizeof(hdr)) < (long)sizeof(struct mh64)) DIE("short read on %s", path);
	const struct mh64 *mh = (const void *)hdr;
	if (mh->magic != MH_MAGIC_64 || mh->filetype != MH_DYLIB) DIE("%s is not a 64-bit MH_DYLIB", path);
	u64 lo = ~0ul, hi = 0;
	const struct lc *c = (const struct lc *)(mh + 1);
	for (u32 i = 0; i < mh->ncmds; i++, c = (const void *)((const u8 *)c + c->cmdsize))
		if (c->cmd == LC_SEGMENT_64) {
			const struct seg64 *s = (const void *)c;
			if (s->vmsize == 0) continue;
			if (s->vmaddr < lo) lo = s->vmaddr;
			if (s->vmaddr + s->vmsize > hi) hi = s->vmaddr + s->vmsize;
		}
	u8 *base = um_mmap(0, hi - lo, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (base == MAP_FAILED) DIE("reserve %lu bytes failed", hi - lo);
	u64 slide = (u64)base - lo;
	c = (const struct lc *)(mh + 1);
	for (u32 i = 0; i < mh->ncmds; i++, c = (const void *)((const u8 *)c + c->cmdsize)) {
		if (c->cmd != LC_SEGMENT_64) continue;
		const struct seg64 *s = (const void *)c;
		if (s->vmsize == 0) continue;
		u8 *at = (u8 *)(s->vmaddr + slide);
		u64 fsz = (s->filesize + 4095) & ~4095ul;
		/* file-backed, private, writable until the fixups are applied */
		if (fsz && um_mmap(at, fsz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, (int)fd, (s64)s->fileoff) != at)
			DIE("mmap of %s %s failed", path, s->segname);
		if (s->vmsize > fsz && um_mmap(at + fsz, s->vmsize - fsz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) != at + fsz)
			DIE("zero-fill of %s %s failed", path, s->segname);
	}
	sys1(SYS_close, fd);
	memset(lib, 0, sizeof(*lib));
	lib->mh = (const struct mh64 *)(lo + slide);
	lib->slide = slide;
	scan(lib);
	if (!lib->linkedit) DIE("%s has no __LINKEDIT", path);
}

static void protect_image(const struct image *im)
{
	const struct lc *c = (const struct lc *)(im->mh + 1);
	for (u32 i = 0; i < im->mh->ncmds; i++, c = (const void *)((const u8 *)c + c->cmdsize))
		if (c->cmd == LC_SEGMENT_64) {
			const struct seg64 *s = (const void *)c;
			if (s->vmsize && s->initprot)
				sys3(SYS_mprotect, s->vmaddr + im->slide, s->vmsize, s->initprot);
		}
}

int um_main(int argc, char **argv, char **envp) { (void)argc; (void)argv; (void)envp; return 126; }

__attribute__((noreturn, used)) void umdyld_main(u64 *sp)
{
	struct image app, lib;
	memset(&app, 0, sizeof(app));
	app.mh = (const struct mh64 *)sp[0];
	int argc = (int)sp[1];
	char **argv = (char **)&sp[2];
	char **envp = argv + argc + 1;
	char **apple = envp;
	while (*apple) apple++;
	apple++;
	if (app.mh->magic != MH_MAGIC_64) DIE("no main executable mach_header at [rsp] (got %p)", (void *)app.mh);
	scan(&app);
	app.slide = (u64)app.mh - app.text_vmaddr;
	if (!app.entry) DIE("main executable has no LC_MAIN");
	if (app.ndylibs != 1) DIE("expected exactly one LC_LOAD_DYLIB, found %d", app.ndylibs);
	const char *libpath = (const char *)app.dylib + app.dylib->name_off;
	map_dylib(libpath, &lib);
	int lb = apply_fixups(&lib, NULL);
	int ab = apply_fixups(&app, &lib);
	protect_image(&lib);
	um_printf("dyld(xnu-um): app %p (slide 0x%lx), %s at %p (slide 0x%lx), binds app=%d lib=%d, entry +0x%lx\n",
	          (void *)app.mh, app.slide, libpath, (void *)lib.mh, lib.slide, ab, lb, app.entry->entryoff);
	int (*main_fn)(int, char **, char **, char **) = (void *)((u64)app.mh + app.entry->entryoff);
	um_exit(main_fn(argc, argv, envp, apple));
}
