/*
 * xnu-um: host-loaded kexts enter XNU's stock "prelinked kext" path (P-M7).
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: libkern
 *
 * The host links each kext against the kernel image (kxld's job; CONFIG_KXLD is off on x86_64) and lists it in
 * um_boot_info. libsa/bootstrap.cpp's readStartupExtensions() asks for the kernel's __PRELINK_INFO,__info section;
 * um_w_bootstrap.cpp routes that lookup here, and we answer with a synthesized section holding the same XML a
 * kernel collection carries:
 *   { _PrelinkInfoDictionary = [ <Info.plist + _PrelinkExecutableLoadAddr/_PrelinkExecutableSize/_PrelinkKmodInfo/
 *                                 _PrelinkBundlePath>, ... ] }
 * From there everything is stock: OSKext::addKextsFromKextCollection -> initWithPrelinkedInfoDict, then
 * loadSecurityExtensions (AppleSecurityExtension), loadKernelExternalComponents (com.apple.kec.*),
 * sendAllKextPersonalitiesToCatalog, and OSKext::load/start (C++ constructors, kmod start) on IOKit match.
 *
 * Interim sources until the P-M7 boot_info descriptors exist: the kext's own __TEXT,__info_plist section and its
 * LC_SYMTAB `_kmod_info`. A kext whose header still carries link-time vmaddrs is refused (OSKext needs live headers).
 * The IDs this image provides itself (System.kext/PlugIns KPIs, com.apple.kernel, the kec.* and families linked
 * in) come first, from drivers/UMBuiltinKexts (P-B2); a host copy of one of them is not loaded.
 */
#include <libkern/c++/OSContainers.h>
#include <libkern/c++/OSUnserialize.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSKext.h>
#include <libkern/OSKextLibPrivate.h>
#include <libkern/kernel_mach_header.h>
#include <libkern/prelink.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <mach/vm_param.h>
#include <um/hostops.h>
#include <kern/kext_alloc.h>
#include <mach/mach_vm.h>
#include <vm/vm_kern_xnu.h>
#include "../../../drivers/UMBuiltinKexts/um_builtin_kexts.h"
#include "um_private.h"                 /* um_ops, um_hostop_v6() */

extern "C" {
extern vm_map_t g_kext_map;             /* osfmk/kern/kext_alloc.c: the kext basement submap */
kernel_section_t *um_kext_prelink_section(kernel_mach_header_t *mh, const char *segname, const char *sectname);
uint32_t um_kext_count(void);
bool um_kext_present(const char *bundle_id);
void um_kext_protect_host_segments(void);
}

static kernel_section_t um_prelink_sect;
static bool             um_prelink_built;
static uint32_t         um_nkexts_accepted;

/*
 * P-K1 / P-G5 handoff (include/um/PROPOSALS.md). The runtime agent's host loader (host/loader/kext.h) passes
 * boot-arg um_kext_info=<kernel VA> of this table. Its prelink XML is the source of truth here: Apple's
 * kernel-collection __PRELINK_INFO form, cut down to the kexts the host linked or mapped (KC fileset entries
 * re-bound by name, or our own kexts linked kxld-style), with run addresses in the kext basement. An optional
 * _UMPrelinkRegions array in the same top dict lists raw regions (KC __BRANCH_STUBS/__BRANCH_GOTS, the host's call
 * islands for Boot KC code), mapped before the kexts:
 *   <dict> _PrelinkInfoDictionary = [ <Info.plist + _PrelinkExecutableLoadAddr/_PrelinkExecutableSourceAddr/
 *                                       _PrelinkExecutableSize/_PrelinkKmodInfo/_PrelinkBundlePath>, ... ],
 *          _UMPrelinkRegions = [ { _UMRegionLoadAddr, _UMRegionSourceAddr, _UMRegionSize, _UMRegionProt }, ... ] </dict>
 * When the table is present, kext_mh[] (which lists the same kexts) is not read.
 */
#define UM_KEXT_INFO_MAGIC      0x314b4d55u     /* "UMK1" */
#define UM_KEXT_INFO_MAX_XML    (64ull << 20)
struct um_kext_info_hdr {                       /* mirrors host/loader/kext.h */
	uint32_t magic, version;                /* UM_KEXT_INFO_MAGIC, 1 */
	uint32_t count, entry_size;
	uint64_t prelink_xml, prelink_len;
};

static OSDictionary *
um_dict_with_plist(const char *xml, size_t len, const char *what)
{
	OSString *err = NULL;
	char *copy = (char *)IOMallocData(len + 1);
	if (copy == NULL) {
		return NULL;
	}
	memcpy(copy, xml, len);
	copy[len] = 0;
	OSObject *obj = OSUnserializeXML(copy, len + 1, &err);
	IOFreeData(copy, len + 1);
	OSDictionary *d = OSDynamicCast(OSDictionary, obj);
	if (d == NULL) {
		printf("xnu-um kext: %s: Info.plist does not parse as a dictionary (%s)\n", what,
		    err ? err->getCStringNoCopy() : "not a dictionary");
		OSSafeReleaseNULL(obj);
		OSSafeReleaseNULL(err);
		return NULL;
	}
	OSSafeReleaseNULL(err);
	return d;
}

static bool
um_set_num(OSDictionary *d, const char *key, uint64_t v)
{
	OSNumber *n = OSNumber::withNumber((unsigned long long)v, 64);
	bool ok = n && d->setObject(key, n);
	OSSafeReleaseNULL(n);
	return ok;
}

static bool
um_set_str(OSDictionary *d, const char *key, const char *v)
{
	OSString *s = OSString::withCString(v);
	bool ok = s && d->setObject(key, s);
	OSSafeReleaseNULL(s);
	return ok;
}

/* `_kmod_info` from the kext's symbol table, as a run address. The header describes the run (link) address `run`;
 * the bytes are still at `src`. n_value is link-time: ld -kext links at 0, so a value below the image size is an
 * offset; a host that slid the symtab gives a value inside [run, run + size). */
static uint64_t
um_kext_find_kmod_info(const kernel_mach_header_t *mh, uint64_t src, uint64_t run, uint64_t size)
{
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	const struct symtab_command *st = NULL;
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const struct load_command *)((uintptr_t)lc + lc->cmdsize)) {
		if (lc->cmd == LC_SYMTAB) {
			st = (const struct symtab_command *)lc;
		}
	}
	kernel_segment_command_t *le = getsegbynamefromheader((kernel_mach_header_t *)mh, SEG_LINKEDIT);
	if (st == NULL || le == NULL || st->symoff < le->fileoff || st->stroff < le->fileoff) {
		return 0;
	}
	uint64_t le_src = le->vmaddr - run + src;
	const struct nlist_64 *sym = (const struct nlist_64 *)(le_src + (st->symoff - le->fileoff));
	const char *str = (const char *)(le_src + (st->stroff - le->fileoff));
	for (uint32_t i = 0; i < st->nsyms; i++) {
		if ((sym[i].n_type & N_TYPE) != N_SECT || sym[i].n_un.n_strx >= st->strsize) {
			continue;
		}
		if (strcmp(str + sym[i].n_un.n_strx, "_kmod_info") == 0) {
			uint64_t v = sym[i].n_value;
			if (v >= run && v < run + size) {
				return v;
			}
			return v < size ? run + v : 0;
		}
	}
	return 0;
}

/*
 * Header checks shared by both sources. `mh` is the source copy, whose header describes the run address `run`.
 * Makes it look like kxld output: no relocation entries left (OSKext::slidePrelinkedExecutable() refuses external
 * ones and would re-apply local ones), and no MH_DYLIB_IN_CACHE. A KC fileset entry the host re-bound is no longer
 * part of a mapped collection; with the flag set, OSKext would take the fileset paths (ml_static_protect, no
 * wiring, KC-wide sliding) that assume iBoot mapped the whole KC.
 */
static bool
um_kext_fix_header(const char *what, kernel_mach_header_t *mh, uint64_t run)
{
	if (mh->magic != MH_MAGIC_64 || mh->filetype != MH_KEXT_BUNDLE) {
		printf("xnu-um kext: %s: not an MH_KEXT_BUNDLE (magic 0x%x filetype %u)\n", what, mh->magic, mh->filetype);
		return false;
	}
	kernel_segment_command_t *text = getsegbynamefromheader(mh, SEG_TEXT);
	uint64_t tva = text ? text->vmaddr : 0;
	if (tva < VM_MIN_KERNEL_AND_KEXT_ADDRESS || tva >= VM_MIN_KERNEL_ADDRESS || (run != 0 && tva != run)) {
		printf("xnu-um kext: %s: __TEXT vmaddr 0x%llx is not a run address in the kext basement [0x%llx, 0x%llx)"
		    "%s; the host must link kexts there and slide their load commands (P-M7)\n", what, (unsigned long long)tva,
		    (unsigned long long)VM_MIN_KERNEL_AND_KEXT_ADDRESS, (unsigned long long)VM_MIN_KERNEL_ADDRESS,
		    (run != 0 && tva != run) ? " or differs from _PrelinkExecutableLoadAddr" : "");
		return false;
	}
	if (mh->flags & MH_DYLIB_IN_CACHE) {
		mh->flags &= ~MH_DYLIB_IN_CACHE;
	}
	const struct load_command *lc = (const struct load_command *)(mh + 1);
	for (uint32_t i = 0; i < mh->ncmds; i++, lc = (const struct load_command *)((uintptr_t)lc + lc->cmdsize)) {
		if (lc->cmd == LC_DYSYMTAB) {
			struct dysymtab_command *ds = (struct dysymtab_command *)(uintptr_t)lc;
			if (ds->nextrel != 0 || ds->nlocrel != 0) {
				ds->nextrel = ds->extreloff = 0;
				ds->nlocrel = ds->locreloff = 0;
			}
		}
	}
	return true;
}

/*
 * One host-linked kext -> its prelink info dictionary (NULL = refused, logged).
 * Stock x86_64 (CONFIG_KEXT_BASEMENT, non-fileset prelinked kernel): a kext runs inside the kernel's kext submap
 * [text_end - 2 GiB, text_end) and initWithPrelinkedInfoDict() kext_alloc()s its run range there and copies it from
 * its source bytes. So the host links each kext for a run address in the submap (the header's live __TEXT vmaddr)
 * and leaves the bytes wherever it loaded them (kext_mh[]).
 */
static bool um_kext_precopy(const char *what, uint64_t run, uint64_t src, uint64_t size);

static OSDictionary *
um_kext_dict(uint32_t idx, uint64_t src)
{
	const kernel_mach_header_t *mh = (const kernel_mach_header_t *)src;
	char what[48];
	snprintf(what, sizeof(what), "kext %u at 0x%llx", idx, (unsigned long long)src);

	if (!um_kext_fix_header(what, (kernel_mach_header_t *)(uintptr_t)mh, 0)) {
		return NULL;
	}
	uint64_t run = getsegbynamefromheader((kernel_mach_header_t *)mh, SEG_TEXT)->vmaddr;
	uint64_t end = run;
	for (kernel_segment_command_t *s = firstsegfromheader((kernel_mach_header_t *)mh); s != NULL;
	    s = nextsegfromheader((kernel_mach_header_t *)mh, s)) {
		if (s->vmaddr + s->vmsize > end) {
			end = s->vmaddr + s->vmsize;
		}
	}
	uint64_t size = round_page(end - run);

	kernel_section_t *ip = getsectbynamefromheader((kernel_mach_header_t *)mh, SEG_TEXT, "__info_plist");
	if (ip == NULL || ip->size == 0) {
		printf("xnu-um kext: %s: no Info.plist (no P-M7 descriptor and no __TEXT,__info_plist section)\n", what);
		return NULL;
	}
	OSDictionary *d = um_dict_with_plist((const char *)(ip->addr - run + src), ip->size, what);
	if (d == NULL) {
		return NULL;
	}
	OSString *bid = OSDynamicCast(OSString, d->getObject(kCFBundleIdentifierKey));
	if (bid == NULL) {
		printf("xnu-um kext: %s: Info.plist has no CFBundleIdentifier\n", what);
		d->release();
		return NULL;
	}
	uint64_t kmod = um_kext_find_kmod_info(mh, src, run, size);
	if (kmod == 0) {
		printf("xnu-um kext: %s (%s): no _kmod_info symbol\n", what, bid->getCStringNoCopy());
		d->release();
		return NULL;
	}
	char path[160];
	snprintf(path, sizeof(path), "/Library/Extensions/%s.kext", bid->getCStringNoCopy());
	bool copied = src != run && um_kext_precopy(what, run, src, size);
	if (!um_set_num(d, kPrelinkExecutableLoadKey, run) || !um_set_num(d, kPrelinkExecutableSizeKey, size) ||
	    (src != run && !copied && !um_set_num(d, kPrelinkExecutableSourceKey, src)) ||
	    !um_set_num(d, kPrelinkKmodInfoKey, kmod) || !um_set_str(d, kPrelinkBundlePathKey, path)) {
		if (copied) {
			kext_free((vm_offset_t)run, (vm_size_t)round_page(size));
		}
		d->release();
		return NULL;
	}
	printf("xnu-um kext: %s: %s, run at 0x%llx, %llu bytes, kmod_info 0x%llx\n", what, bid->getCStringNoCopy(),
	    (unsigned long long)run, (unsigned long long)size, (unsigned long long)kmod);
	return d;
}

static uint64_t
um_dict_u64(OSDictionary *d, const char *key, uint64_t dflt)
{
	OSNumber *n = OSDynamicCast(OSNumber, d->getObject(key));
	return n ? n->unsigned64BitValue() : dflt;
}

/*
 * P-M10: copy a kext image to its run address here, as OSKext::initWithPrelinkedInfoDict() would (kext_alloc at the
 * load address + memcpy; OSKext's executable is kext_free()d the same way either way), then wire and unwire it once
 * while one map entry still covers its whole VM object. That makes the object COPY_DELAY in place. Without it, the
 * per-segment wires of OSKext::load (setVMAttributes, after the segments were protected and so clipped) force a
 * shadow on the still COPY_SYMMETRIC object (vm_map_wire_stabilize_entry_object) and copy every page again: a dead
 * second copy of the kext stays in the shadowed object, and the copies lose their identity-chunk pages
 * (vm-fault-kernel-chunks.patch), so the host maps them one VMA per page. True: copied, the caller drops the
 * Source key (OSKext then copies nothing). False: logged, left to OSKext.
 */
static bool
um_kext_precopy(const char *what, uint64_t run, uint64_t src, uint64_t size)
{
	vm_offset_t a = (vm_offset_t)run;
	vm_size_t len = (vm_size_t)round_page(size);
	kern_return_t kr = kext_alloc(&a, len, TRUE);

	if (kr != KERN_SUCCESS || a != run) {
		printf("xnu-um kext: %s: kext_alloc(0x%llx+0x%llx) failed (%d); OSKext copies it\n", what,
		    (unsigned long long)run, (unsigned long long)len, kr);
		if (kr == KERN_SUCCESS) {
			kext_free(a, len);
		}
		return false;
	}
	memcpy((void *)a, (const void *)src, (size_t)size);
	kr = vm_map_wire_kernel(g_kext_map, a, a + len, VM_PROT_READ, VM_KERN_MEMORY_KEXT, FALSE);
	if (kr == KERN_SUCCESS) {
		kr = vm_map_unwire(g_kext_map, a, a + len, FALSE);
	}
	if (kr != KERN_SUCCESS) {
		printf("xnu-um kext: %s: wiring 0x%llx+0x%llx once failed (%d); its pages get copied at load\n", what,
		    (unsigned long long)run, (unsigned long long)len, kr);
	}
	return true;
}

/*
 * A raw region from the prelink XML: allocated at its run address in the basement, filled from its source and
 * protected. Done before any kext is registered, so a kext's run range may lie inside one (it then gives
 * Source = Load and OSKext copies nothing). Regions without a kext are wired afterwards (um_kext_wire_regions);
 * a region holding a kext is left to OSKext, which wires the kext at load and kext_free()s its __LINKEDIT
 * (jettisonLinkeditSegment), which would wait forever on a wiring of ours.
 */
#define UM_KEXT_MAX_REGIONS 64
static struct { uint64_t run, len; vm_prot_t prot; bool has_kext; } um_regions[UM_KEXT_MAX_REGIONS];
static uint32_t um_nregions;

static bool
um_kext_map_region(const char *what, uint64_t run, uint64_t src, uint64_t size, uint32_t prot)
{
	if (um_nregions >= UM_KEXT_MAX_REGIONS) {
		printf("xnu-um kext: %s: more than %u regions\n", what, UM_KEXT_MAX_REGIONS);
		return false;
	}
	uint64_t len = round_page(size);
	if (size == 0 || (run & PAGE_MASK) != 0 || run < VM_MIN_KERNEL_AND_KEXT_ADDRESS || len > VM_MIN_KERNEL_ADDRESS - run ||
	    run + len > VM_MIN_KERNEL_ADDRESS || src == 0) {
		printf("xnu-um kext: %s: region 0x%llx+0x%llx is not a page-aligned range in the kext basement\n", what,
		    (unsigned long long)run, (unsigned long long)size);
		return false;
	}
	vm_offset_t a = (vm_offset_t)run;
	kern_return_t kr = kext_alloc(&a, (vm_size_t)len, TRUE);
	if (kr != KERN_SUCCESS || a != run) {
		printf("xnu-um kext: %s: region 0x%llx+0x%llx: kext_alloc failed (%d)\n", what, (unsigned long long)run,
		    (unsigned long long)len, kr);
		return false;
	}
	memcpy((void *)a, (const void *)src, (size_t)size);
	vm_prot_t p = (vm_prot_t)(prot & VM_PROT_ALL) | VM_PROT_READ;
	if (p & VM_PROT_EXECUTE) {
		p &= ~VM_PROT_WRITE;            /* W^X, as OSKext does for kext segments */
	}
	kr = mach_vm_protect(g_kext_map, a, len, FALSE, p);
	if (kr != KERN_SUCCESS) {
		printf("xnu-um kext: %s: region 0x%llx+0x%llx: protect failed (%d)\n", what, (unsigned long long)run,
		    (unsigned long long)len, kr);
		return false;
	}
	um_regions[um_nregions].run = run;
	um_regions[um_nregions].len = len;
	um_regions[um_nregions].prot = p;
	um_regions[um_nregions].has_kext = false;
	um_nregions++;
	printf("xnu-um kext: %s: region 0x%llx+0x%llx prot %c%c%c\n", what, (unsigned long long)run,
	    (unsigned long long)len, (p & VM_PROT_READ) ? 'r' : '-', (p & VM_PROT_WRITE) ? 'w' : '-',
	    (p & VM_PROT_EXECUTE) ? 'x' : '-');
	return true;
}

/*
 * P-K3: per-segment protections for host-linked kexts. OSKext::load calls setVMAttributes(protect = !isPrelinked()),
 * so a prelinked kext keeps the protection of its whole range (kext_alloc's, or its region's). The host cannot set
 * them itself: OSKext::slidePrelinkedExecutable() writes the header (seg->vmaddr) during initWithPrelinkedInfoDict.
 * So the run range of every host entry is recorded here and, once readStartupExtensions() has initialized (and slid)
 * all of them, each LC_SEGMENT_64 except __LINKEDIT is protected from its live header to initprot | READ, W^X, as
 * OSKext_protect() does for loaded kexts. um_w_bootstrap.cpp calls um_kext_protect_host_segments() there.
 */
#define UM_KEXT_MAX_HOST 512
static struct { uint64_t run, size; } um_hkexts[UM_KEXT_MAX_HOST];
static uint32_t um_nhkexts;

static vm_prot_t
um_seg_prot(vm_prot_t initprot)
{
	vm_prot_t p = (initprot & VM_PROT_ALL) | VM_PROT_READ;
	if (p & VM_PROT_EXECUTE) {
		p &= ~VM_PROT_WRITE;
	}
	return p;
}

void
um_kext_protect_host_segments(void)
{
	static bool done;
	uint32_t nseg = 0, nkext = 0, nbad = 0;

	if (done) {
		return;
	}
	done = true;
	for (uint32_t i = 0; i < um_nhkexts; i++) {
		uint64_t run = um_hkexts[i].run, end = run + round_page(um_hkexts[i].size);
		const kernel_mach_header_t *mh = (const kernel_mach_header_t *)run;
		if (mh->magic != MH_MAGIC_64) {
			printf("xnu-um kext: P-K3: no Mach-O header at 0x%llx; left as is\n", (unsigned long long)run);
			nbad++;
			continue;
		}
		const uint8_t *lc = (const uint8_t *)(mh + 1);
		uint64_t prev_end = 0;          /* end page of the previous segment, for a shared boundary page */
		vm_prot_t prev_prot = VM_PROT_NONE;
		for (uint32_t c = 0; c < mh->ncmds; c++) {
			const struct load_command *l = (const struct load_command *)lc;
			lc += l->cmdsize;
			if (l->cmd != LC_SEGMENT_64) {
				continue;
			}
			const kernel_segment_command_t *sg = (const kernel_segment_command_t *)l;
			if (sg->vmsize == 0 || strncmp(sg->segname, SEG_LINKEDIT, sizeof(sg->segname)) == 0) {
				continue;
			}
			uint64_t a = trunc_page(sg->vmaddr), e = round_page(sg->vmaddr + sg->vmsize);
			if (a < run || e > end) {
				printf("xnu-um kext: P-K3: 0x%llx %.16s 0x%llx+0x%llx is outside the kext's range; skipped\n",
				    (unsigned long long)run, sg->segname, (unsigned long long)sg->vmaddr,
				    (unsigned long long)sg->vmsize);
				nbad++;
				continue;
			}
			vm_prot_t p = um_seg_prot(sg->initprot);
			if (a < prev_end) {
				/* the first page is shared with the previous segment: give it both protections */
				kern_return_t kr = mach_vm_protect(g_kext_map, a, PAGE_SIZE, FALSE, p | prev_prot);
				if (kr != KERN_SUCCESS) {
					nbad++;
				}
				a += PAGE_SIZE;
			}
			if (a < e) {
				kern_return_t kr = mach_vm_protect(g_kext_map, a, e - a, FALSE, p);
				if (kr != KERN_SUCCESS) {
					printf("xnu-um kext: P-K3: protect 0x%llx+0x%llx (%.16s) failed (%d)\n",
					    (unsigned long long)a, (unsigned long long)(e - a), sg->segname, kr);
					nbad++;
					continue;
				}
			}
			prev_end = e;
			prev_prot = p;
			nseg++;
		}
		nkext++;
	}
	printf("xnu-um kext: P-K3: %u segment(s) of %u host kext(s) protected per segment, %u problem(s)\n",
	    nseg, nkext, nbad);
	/*
	 * P-K4 part 2: every boot kext source byte has been copied by now. um_kext_build() (first prelink-section
	 * lookup, inside readPrelinkedExtensions) parsed the um_kext_info table and its XML into OSObjects and fixed
	 * the source headers; um_kext_precopy() (or, if that failed, OSKext::initWithPrelinkedInfoDict()) copied each
	 * kext image to its load address; um_kext_map_region() copied each _UMRegionSourceAddr region. Nothing reads them later,
	 * so the host may drop them. A v5 host has no entry and keeps its first-as_create fallback.
	 */
	void (*bp)(uint32_t) = um_hostop_v6(boot_phase);
	if (bp != NULL) {
		bp(UM_BOOT_KEXTS_COPIED);
		printf("xnu-um kext: P-K4: boot kexts copied; host told (boot_phase %u)\n", UM_BOOT_KEXTS_COPIED);
	}
}

/* One entry of a prelink document (a KC fileset entry the host mapped and re-bound): 1 = added to `arr`,
 * 0 = refused (logged), -1 = this kernel image provides that ID itself. */
static int
um_kext_doc_entry(const char *what, OSDictionary *d, OSArray *arr)
{
	OSString *bid = OSDynamicCast(OSString, d->getObject(kCFBundleIdentifierKey));
	if (bid == NULL) {
		printf("xnu-um kext: %s: entry without CFBundleIdentifier\n", what);
		return 0;
	}
	const char *id = bid->getCStringNoCopy();
	if (um_builtin_kext_owns(id)) {
		return -1;              /* com.apple.kernel, com.apple.kpi.*, families linked into this image */
	}
	d->removeObject("ModuleIndex");         /* only for kexts linked into the kernel image itself */
	uint64_t run = um_dict_u64(d, kPrelinkExecutableLoadKey, kOSKextCodelessKextLoadAddr);
	if (run == kOSKextCodelessKextLoadAddr) {
		arr->setObject(d);              /* codeless: Info.plist (personalities, OSBundleLibraries) only */
		return 1;
	}
	uint64_t src = um_dict_u64(d, kPrelinkExecutableSourceKey, run);
	uint64_t size = um_dict_u64(d, kPrelinkExecutableSizeKey, 0);
	uint64_t kmod = um_dict_u64(d, kPrelinkKmodInfoKey, 0);
	char ew[96];
	snprintf(ew, sizeof(ew), "%s %s", what, id);
	if (size == 0 || size > 0xffffffffull || kmod < run || kmod + sizeof(kmod_info_t) > run + size) {
		printf("xnu-um kext: %s: needs _PrelinkExecutableSize and a _PrelinkKmodInfo inside the image "
		    "(run 0x%llx size 0x%llx kmod_info 0x%llx)\n", ew, (unsigned long long)run, (unsigned long long)size,
		    (unsigned long long)kmod);
		return 0;
	}
	if (!um_kext_fix_header(ew, (kernel_mach_header_t *)src, run)) {
		return 0;
	}
	/* kcgen stores the entry's link-time header address; initWithPrelinkedInfoDict() takes a nonzero one as is */
	kmod_info_t *ki = (kmod_info_t *)(kmod - run + src);
	ki->address = (vm_address_t)run;
	ki->size = (vm_size_t)size;
	if (src != run && um_kext_precopy(ew, run, src, size)) {
		d->removeObject(kPrelinkExecutableSourceKey);
	}
	if (src == run) {
		d->removeObject(kPrelinkExecutableSourceKey);
		for (uint32_t i = 0; i < um_nregions; i++) {
			if (run >= um_regions[i].run && run < um_regions[i].run + um_regions[i].len) {
				um_regions[i].has_kext = true;
			}
		}
	}
	if (um_nhkexts < UM_KEXT_MAX_HOST) {
		um_hkexts[um_nhkexts].run = run;
		um_hkexts[um_nhkexts].size = size;
		um_nhkexts++;
	}
	arr->setObject(d);
	printf("xnu-um kext: %s, run at 0x%llx, %llu bytes, kmod_info 0x%llx%s\n", ew, (unsigned long long)run,
	    (unsigned long long)size, (unsigned long long)kmod, src == run ? " (in a region)" : "");
	return 1;
}

/* The P-K1 table's prelink XML -> its regions mapped and its entries appended; returns the entries added. */
static uint32_t
um_kext_doc(const char *what, const char *xml, uint64_t xml_len, OSArray *arr)
{
	if (xml == NULL || xml_len == 0 || xml_len > UM_KEXT_INFO_MAX_XML) {
		printf("xnu-um kext: %s: %llu bytes of prelink XML: not supported\n", what, (unsigned long long)xml_len);
		return 0;
	}
	OSDictionary *top = um_dict_with_plist(xml, (size_t)xml_len, what);
	if (top == NULL) {
		return 0;
	}
	uint32_t nreg = 0, nadded = 0, nskipped = 0, nbad = 0;
	OSArray *regions = OSDynamicCast(OSArray, top->getObject("_UMPrelinkRegions"));
	for (unsigned i = 0; regions != NULL && i < regions->getCount(); i++) {
		OSDictionary *r = OSDynamicCast(OSDictionary, regions->getObject(i));
		if (r == NULL || !um_kext_map_region(what, um_dict_u64(r, "_UMRegionLoadAddr", 0),
		    um_dict_u64(r, "_UMRegionSourceAddr", 0), um_dict_u64(r, "_UMRegionSize", 0),
		    (uint32_t)um_dict_u64(r, "_UMRegionProt", VM_PROT_READ))) {
			printf("xnu-um kext: %s: region %u refused; its entries are not loaded\n", what, i);
			top->release();
			return 0;
		}
		nreg++;
	}
	OSArray *items = OSDynamicCast(OSArray, top->getObject(kPrelinkInfoDictionaryKey));
	for (unsigned i = 0; items != NULL && i < items->getCount(); i++) {
		OSDictionary *d = OSDynamicCast(OSDictionary, items->getObject(i));
		int r = d != NULL ? um_kext_doc_entry(what, d, arr) : 0;
		if (r > 0) {
			nadded++;
		} else if (r < 0) {
			nskipped++;
		} else {
			nbad++;
		}
	}
	uint32_t nwired = 0;
	for (uint32_t i = 0; i < um_nregions; i++) {
		if (um_regions[i].has_kext) {
			continue;
		}
		kern_return_t kr = vm_map_wire_kernel(g_kext_map, um_regions[i].run, um_regions[i].run + um_regions[i].len,
		    um_regions[i].prot, VM_KERN_MEMORY_KEXT, FALSE);
		if (kr == KERN_SUCCESS) {
			nwired++;
		} else {
			printf("xnu-um kext: %s: wiring region 0x%llx+0x%llx failed (%d)\n", what,
			    (unsigned long long)um_regions[i].run, (unsigned long long)um_regions[i].len, kr);
		}
	}
	printf("xnu-um kext: %s: %u region(s) (%u wired here), %u entries added, %u built into this kernel, %u refused\n",
	    what, nreg, nwired, nadded, nskipped, nbad);
	top->release();
	return nadded;
}

static void
um_kext_build(void)
{
	um_prelink_built = true;
	OSArray *arr = OSArray::withCapacity(um_bi.nkexts + 32);      /* kept for the boot's lifetime */
	OSDictionary *top = OSDictionary::withCapacity(2);
	if (arr == NULL || top == NULL) {
		return;
	}
	/*
	 * The IDs this image provides itself (drivers/UMBuiltinKexts, P-B2: com.apple.kpi.*, com.apple.kernel,
	 * the kec.* and families linked in) go first: OSKext::registerIdentifier() then refuses any later copy.
	 */
	um_builtin_kexts_append(arr);
	uint32_t n = um_bi.nkexts < 16 ? um_bi.nkexts : 16;
	uint64_t kinfo = 0;
	if (UM_BEXT_HAS(kext_info) && um_bext->kext_info != 0) {
		kinfo = um_bext->kext_info;     /* P-BI1 */
	} else {
		(void)PE_parse_boot_argn("um_kext_info", &kinfo, sizeof(kinfo));
	}
	if (kinfo != 0) {
		const struct um_kext_info_hdr *h = (const struct um_kext_info_hdr *)kinfo;
		char what[48];
		snprintf(what, sizeof(what), "um_kext_info 0x%llx", (unsigned long long)kinfo);
		if (h->magic != UM_KEXT_INFO_MAGIC || h->version != 1) {
			printf("xnu-um kext: %s: magic 0x%x version %u: not a P-K1 table\n", what, h->magic, h->version);
		} else {
			um_nkexts_accepted += um_kext_doc(what, (const char *)h->prelink_xml, h->prelink_len, arr);
		}
		n = 0;
	}
	for (uint32_t i = 0; i < n; i++) {
		OSDictionary *d = um_kext_dict(i, um_bi.kext_mh[i]);
		OSString *hid = d ? OSDynamicCast(OSString, d->getObject(kCFBundleIdentifierKey)) : NULL;
		if (hid && um_builtin_kext_owns(hid->getCStringNoCopy())) {
			printf("xnu-um kext: %s is built into this kernel; host copy not loaded\n", hid->getCStringNoCopy());
			d->release();
			continue;
		}
		if (d != NULL) {
			arr->setObject(d);
			d->release();
			um_nkexts_accepted++;
		}
	}
	top->setObject(kPrelinkInfoDictionaryKey, arr);
	OSSerialize *s = OSSerialize::withCapacity(16384);     /* kept: OSKext parses it later */
	if (s == NULL || !top->serialize(s)) {
		printf("xnu-um kext: cannot serialize the prelink info\n");
		return;
	}
	um_prelink_sect = *getsectbynamefromheader(&_mh_execute_header, kPrelinkInfoSegment, kPrelinkInfoSection);
	um_prelink_sect.addr = (uintptr_t)s->text();
	um_prelink_sect.size = s->getLength();
	printf("xnu-um kext: prelink info for %u host kext(s) + %u entries total, %llu bytes of XML\n",
	    um_nkexts_accepted, arr->getCount(), (unsigned long long)um_prelink_sect.size);
}

/* getsectbynamefromheader() as seen by libsa/bootstrap.cpp (um_w_bootstrap.cpp) */
kernel_section_t *
um_kext_prelink_section(kernel_mach_header_t *mh, const char *segname, const char *sectname)
{
	if (mh == &_mh_execute_header && strcmp(segname, kPrelinkInfoSegment) == 0 &&
	    strcmp(sectname, kPrelinkInfoSection) == 0) {
		if (!um_prelink_built) {
			um_kext_build();
		}
		if (um_prelink_sect.size != 0) {
			return &um_prelink_sect;
		}
	}
	return getsectbynamefromheader(mh, segname, sectname);
}

uint32_t
um_kext_count(void)
{
	return um_nkexts_accepted;
}

/* a kext with this bundle ID was registered from the boot kexts (for stand-ins that must step aside) */
bool
um_kext_present(const char *bundle_id)
{
	OSKext *k = OSKext::lookupKextWithIdentifier(bundle_id);   /* retained */
	bool present = k != NULL;
	OSSafeReleaseNULL(k);
	return present;
}
