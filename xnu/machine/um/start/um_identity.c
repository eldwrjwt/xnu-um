/*
 * xnu-um platform identity and the NVRAM backing store.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: osfmk
 *
 * What a Mac booter puts in the device tree, decided once at entry from the host boot-args and
 * read back by the device-tree builder (x86_64/um_firmware.c) and the platform expert
 * (um_platform.cpp):
 *
 *   um.model=<s>         root "model" / "product-name" / first "compatible" (default VMware7,1; on the x86_64 kernel
 *                        with um_a64hw, by default as um_os27: VirtualMac2,1, a macOS VM on Apple silicon)
 *   um.board-id=<s>      root "board-id" (default VMM-x86_64)
 *   um.manufacturer=<s>  root "manufacturer" (default xnu-um)
 *   um.serial=<s>        root "serial-number" -> IOPlatformSerialNumber (default derived from the
 *                        system-id: "XU" + 10 base-32 characters)
 *   um.uuid=<uuid>       /efi/platform "system-id" (16 bytes). IOPlatformUUID is the SHA-1 name
 *                        UUID of it (IOPlatformExpertDevice::generatePlatformUUID), as on a Mac.
 *                        Default: the one stored with the NVRAM file, else random per boot.
 *   um.bootuuid=<uuid>   kern.bootuuid (via fake_bootuuid, um_platform.cpp) and /chosen
 *                        "apfs-preboot-uuid" (kern.apfsprebootuuid); on Intel they are the same
 *                        volume-group UUID.
 *                        Default: derived from the system-id; um.bootuuid=none omits both.
 *   um.nvram=<id>[:<path>]  NVRAM backing file <path> (default "nvram.bin") in hostfs export <id>.
 *                        Without it NVRAM lives in RAM only for this boot.
 *
 * Board-id: macOS 26's PlatformSupport.plist lists "VMM-x86_64" in SupportedBoardIds, and the
 * macOS Tahoe InstallAssistant installCheck accepts any VM (kern.hv_vmm_present == 1) whose
 * "VMM-" + hw.machine is in its device list, which contains "vmm-x86_64". The model default is the
 * one VMware Fusion reports for macOS guests; nothing in macOS 26 checked so far keys on it.
 *
 * NVRAM file layout (xnu-um's own): [0, UM_NVRAM_BANK) is one CHRP NVRAM bank exactly as
 * IONVRAMCHRPHandler reads and writes it (Apple header "nvram", one "common" partition), followed
 * by a 32-byte trailer {"xnu-umNV", version 1, bank size, system-id}. A bank whose header checksum
 * or Adler-32 does not verify is replaced by an empty one (the stock handler panics on a bad Adler).
 */
#include <kern/assert.h>
#include <kern/misc_protos.h>
#include <stdarg.h>
#include <string.h>
#include "um_private.h"
#include "um_identity.h"

extern int vsnprintf(char *, size_t, const char *, va_list) __printflike(3, 0);   /* osfmk/kern/printf.c */

#define UM_NVRAM_TRAILER_MAGIC "xnu-umNV"
#define UM_DARWIN_ENOENT 2
#define UM_DARWIN_VREG   1      /* enum vtype VREG */

struct um_nvram_trailer {
	char     magic[8];
	uint32_t version;
	uint32_t bank_size;
	uint8_t  system_id[16];
};
_Static_assert(sizeof(struct um_nvram_trailer) == 32, "trailer");

/* bank layout (the IONVRAMCHRPHandler.cpp structures) */
struct um_chrp_hdr {
	uint8_t  sig;
	uint8_t  cksum;
	uint16_t len;           /* 16-byte blocks, header included */
	char     name[12];
};
struct um_apple_nvram_hdr {
	struct um_chrp_hdr chrp;
	uint32_t adler;
	uint32_t generation;
	uint8_t  padding[8];
};
_Static_assert(sizeof(struct um_apple_nvram_hdr) == 32, "apple nvram header");

static struct um_identity um_id;
static bool um_id_ready;
static uint8_t um_nvram_bank[UM_NVRAM_BANK] __attribute__((aligned(16)));
static um_hfd_t um_nvram_hfd = -1;

/* problems found before the console is up; um_platform.cpp prints them (um_identity_notes) */
static char um_id_notes[512];

static void __printflike(1, 2)
um_id_note(const char *fmt, ...)
{
	size_t used = strlen(um_id_notes);
	va_list ap;

	strlcpy(um_id_notes + used, "xnu-um: ", sizeof(um_id_notes) - used);
	used = strlen(um_id_notes);
	va_start(ap, fmt);
	vsnprintf(um_id_notes + used, sizeof(um_id_notes) - used, fmt, ap);
	va_end(ap);
}

const char *
um_identity_notes(void)
{
	return um_id_notes;
}

/* ---------- boot-args (PE_parse_boot_argn is not usable this early) ---------- */

/* value of word=<value> in the host command line, up to the next space */
static bool
um_bootarg_str(const char *word, char *buf, size_t len)
{
	const char *p = um_bi.boot_args;
	size_t n = strlen(word);

	while (p != NULL && *p != 0) {
		while (*p == ' ') {
			p++;
		}
		if (strncmp(p, word, n) == 0 && p[n] == '=') {
			const char *v = p + n + 1;
			size_t i = 0;

			while (v[i] != 0 && v[i] != ' ' && i + 1 < len) {
				buf[i] = v[i];
				i++;
			}
			buf[i] = 0;
			return true;
		}
		while (*p != 0 && *p != ' ') {
			p++;
		}
	}
	return false;
}

static int
um_hexval(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

/* 32 hex digits, dashes ignored */
static bool
um_uuid_parse(const char *s, uint8_t out[16])
{
	unsigned nib = 0;

	for (; *s != 0; s++) {
		int v;

		if (*s == '-') {
			continue;
		}
		if ((v = um_hexval(*s)) < 0 || nib >= 32) {
			return false;
		}
		if ((nib & 1) == 0) {
			out[nib / 2] = (uint8_t)(v << 4);
		} else {
			out[nib / 2] |= (uint8_t)v;
		}
		nib++;
	}
	return nib == 32;
}

static void
um_uuid_unparse(const uint8_t u[16], char out[37])
{
	static const char hx[] = "0123456789ABCDEF";
	unsigned o = 0;

	for (unsigned i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) {
			out[o++] = '-';
		}
		out[o++] = hx[u[i] >> 4];
		out[o++] = hx[u[i] & 15];
	}
	out[o] = 0;
}

/* ---------- CHRP bank ---------- */

static uint8_t
um_chrp_cksum(const struct um_chrp_hdr *h)
{
	const uint8_t *b = (const uint8_t *)h;
	uint16_t sum = h->sig;

	for (unsigned i = 2; i < sizeof(*h); i++) {      /* len and name; not sig, not cksum */
		sum = (uint16_t)(sum + b[i]);
	}
	while (sum > 0xff) {
		sum = (uint16_t)((sum & 0xff) + (sum >> 8));
	}
	return (uint8_t)sum;
}

/* IONVRAMCHRPHandler.cpp adler32() */
static uint32_t
um_adler32(const uint8_t *buf, size_t len)
{
	uint32_t lo = 1, hi = 0;

	for (size_t i = 0; i < len; i++) {
		if ((i % 5000) == 0) {
			lo %= 65521u;
			hi %= 65521u;
		}
		lo += buf[i];
		hi += lo;
	}
	lo %= 65521u;
	hi %= 65521u;
	return (hi << 16) | lo;
}

static uint32_t
um_bank_adler(const uint8_t *bank)
{
	size_t off = __builtin_offsetof(struct um_apple_nvram_hdr, generation);

	return um_adler32(bank + off, UM_NVRAM_BANK - off);
}

static void
um_chrp_init(struct um_chrp_hdr *h, uint8_t sig, uint32_t bytes, const char *name)
{
	bzero(h, sizeof(*h));
	h->sig = sig;
	h->len = (uint16_t)(bytes / 16);
	strlcpy(h->name, name, sizeof(h->name));
	h->cksum = um_chrp_cksum(h);
}

/* an empty bank: Apple header (V1 "nvram", generation 1) + one "common" partition */
static void
um_bank_format(uint8_t *bank)
{
	struct um_apple_nvram_hdr *ah = (struct um_apple_nvram_hdr *)bank;

	bzero(bank, UM_NVRAM_BANK);
	um_chrp_init(&ah->chrp, 0x5a, sizeof(*ah), "nvram");
	um_chrp_init((struct um_chrp_hdr *)(bank + sizeof(*ah)), 0x70, UM_NVRAM_BANK - (uint32_t)sizeof(*ah), "common");
	ah->generation = 1;
	ah->adler = um_bank_adler(bank);
}

static bool
um_bank_valid(const uint8_t *bank)
{
	const struct um_apple_nvram_hdr *ah = (const struct um_apple_nvram_hdr *)bank;

	if (strncmp(ah->chrp.name, "nvram", sizeof(ah->chrp.name)) != 0 &&
	    strncmp(ah->chrp.name, "2nvram", sizeof(ah->chrp.name)) != 0) {
		return false;
	}
	return ah->chrp.cksum == um_chrp_cksum(&ah->chrp) && ah->adler == um_bank_adler(bank);
}

/* ---------- backing file ---------- */

static int64_t
um_nvram_open(uint32_t export_id, const char *path, bool *created)
{
	char comp[256];
	um_hfd_t dir, f = -1;
	struct um_hfs_attr attr;
	int64_t r;

	*created = false;
	if ((r = um_ops->hfs_root(export_id, &dir)) < 0) {
		return r;
	}
	while (*path != 0) {
		size_t n = 0;

		while (*path == '/') {
			path++;
		}
		while (path[n] != 0 && path[n] != '/') {
			n++;
		}
		if (n == 0 || n >= sizeof(comp)) {
			break;
		}
		memcpy(comp, path, n);
		comp[n] = 0;
		path += n;
		while (*path == '/') {
			path++;
		}
		r = um_ops->hfs_lookup(dir, comp, 0, &f, &attr);
		if (r == -UM_DARWIN_ENOENT && *path == 0) {
			r = um_ops->hfs_create(dir, comp, 0600, UM_DARWIN_VREG, NULL, &f, &attr);
			*created = (r >= 0);
		}
		(void)um_ops->hfs_close(dir);
		if (r < 0) {
			return r;
		}
		dir = f;
	}
	if (f < 0) {
		(void)um_ops->hfs_close(dir);
		return -UM_DARWIN_ENOENT;
	}
	return f;
}

/* reads the bank and the trailer; formats what is missing or invalid */
static void
um_nvram_load(const char *spec)
{
	char path[256] = "nvram.bin";
	struct um_nvram_trailer tr;
	uint32_t export_id = 0;
	const char *p = spec;
	bool created, have_tr = false;
	int64_t f, r;

	while (*p >= '0' && *p <= '9') {
		export_id = export_id * 10 + (uint32_t)(*p++ - '0');
	}
	if (p == spec || (*p != 0 && *p != ':')) {
		um_id_note("um.nvram=%s: expected <export>[:<path>]; NVRAM is in RAM only\n", spec);
		return;
	}
	if (*p == ':' && p[1] != 0) {
		strlcpy(path, p + 1, sizeof(path));
	}
	f = um_nvram_open(export_id, path, &created);
	if (f < 0) {
		um_id_note("NVRAM file %u:%s: error %lld; NVRAM is in RAM only\n",
		    export_id, path, (long long)-f);
		return;
	}
	um_nvram_hfd = f;
	r = um_ops->hfs_read(f, 0, um_nvram_bank, UM_NVRAM_BANK);
	if (r != UM_NVRAM_BANK || !um_bank_valid(um_nvram_bank)) {
		if (!created) {
			um_id_note("NVRAM file %u:%s: no valid bank (read %lld); formatted\n",
			    export_id, path, (long long)r);
		}
		um_bank_format(um_nvram_bank);
		(void)um_ops->hfs_write(f, 0, um_nvram_bank, UM_NVRAM_BANK);
	}
	r = um_ops->hfs_read(f, UM_NVRAM_BANK, &tr, sizeof(tr));
	if (r == sizeof(tr) && memcmp(tr.magic, UM_NVRAM_TRAILER_MAGIC, 8) == 0 && tr.version == 1) {
		memcpy(um_id.system_id, tr.system_id, 16);
		have_tr = true;
	}
	um_id.nvram_persistent = true;
	um_id.system_id_stored = have_tr;
	snprintf(um_id.nvram_desc, sizeof(um_id.nvram_desc), "hostfs export %u: %s", export_id, path);
}

static void
um_nvram_store_system_id(void)
{
	struct um_nvram_trailer tr;

	if (um_nvram_hfd < 0) {
		return;
	}
	bzero(&tr, sizeof(tr));
	memcpy(tr.magic, UM_NVRAM_TRAILER_MAGIC, 8);
	tr.version = 1;
	tr.bank_size = UM_NVRAM_BANK;
	memcpy(tr.system_id, um_id.system_id, 16);
	(void)um_ops->hfs_write(um_nvram_hfd, UM_NVRAM_BANK, &tr, sizeof(tr));
	(void)um_ops->hfs_fsync(um_nvram_hfd);
}

/* ---------- identity ---------- */

static void
um_serial_from_id(const uint8_t id[16], char *out)
{
	static const char b32[] = "0123456789ABCDEFGHJKLMNPQRSTVWXY";   /* no I, O, U, Z */
	uint64_t v = 0;

	memcpy(&v, id + 8, 8);
	out[0] = 'X';
	out[1] = 'U';
	for (unsigned i = 0; i < 10; i++) {
		out[2 + i] = b32[v & 31];
		v >>= 5;
	}
	out[12] = 0;
}

const struct um_identity *
um_identity_get(uint64_t (*random64)(void))
{
	char buf[256];
	bool have_uuid = false;

	if (um_id_ready) {
		return &um_id;
	}
	strlcpy(um_id.model, "VMware7,1", sizeof(um_id.model));
#ifdef __x86_64__
	/* the same rule as um_a64hw.c, which reads the switches later: um_a64hw if given, else um_os27 */
	if ((um_bootarg_str("um_a64hw", buf, sizeof(buf)) || um_bootarg_str("um_os27", buf, sizeof(buf))) && strcmp(buf, "1") == 0) {
		strlcpy(um_id.model, "VirtualMac2,1", sizeof(um_id.model));
	}
#endif
	strlcpy(um_id.board_id, "VMM-x86_64", sizeof(um_id.board_id));
	strlcpy(um_id.manufacturer, "xnu-um", sizeof(um_id.manufacturer));
	(void)um_bootarg_str("um.model", um_id.model, sizeof(um_id.model));
	(void)um_bootarg_str("um.board-id", um_id.board_id, sizeof(um_id.board_id));
	(void)um_bootarg_str("um.manufacturer", um_id.manufacturer, sizeof(um_id.manufacturer));
	strlcpy(um_id.nvram_desc, "RAM only", sizeof(um_id.nvram_desc));

	if (um_bootarg_str("um.nvram", buf, sizeof(buf))) {
		um_nvram_load(buf);
	}
	if (!um_id.nvram_persistent) {
		um_bank_format(um_nvram_bank);
	}
	if (um_bootarg_str("um.uuid", buf, sizeof(buf))) {
		have_uuid = um_uuid_parse(buf, um_id.system_id);
		if (!have_uuid) {
			um_id_note("um.uuid=%s is not a UUID; ignored\n", buf);
		}
	}
	if (have_uuid) {
		um_id.system_id_source = "um.uuid";
	} else if (um_id.system_id_stored) {
		um_id.system_id_source = "NVRAM file";
	} else {
		uint64_t a, b;

		if (random64 != NULL) {
			a = random64();
			b = random64();
		} else {
			a = um_ops->now_ns() * 0x9e3779b97f4a7c15ull;
			b = um_ops->wall_ns() * 0xc2b2ae3d27d4eb4full;
		}

		memcpy(um_id.system_id, &a, 8);
		memcpy(um_id.system_id + 8, &b, 8);
		um_id.system_id[6] = (uint8_t)((um_id.system_id[6] & 0x0f) | 0x40);   /* RFC 4122 v4 */
		um_id.system_id[8] = (uint8_t)((um_id.system_id[8] & 0x3f) | 0x80);
		um_id.system_id_source = um_id.nvram_persistent ? "random, stored in the NVRAM file" : "random, this boot only";
		um_nvram_store_system_id();
	}
	if (!um_bootarg_str("um.serial", um_id.serial, sizeof(um_id.serial))) {
		um_serial_from_id(um_id.system_id, um_id.serial);
	}

	/* default boot-uuid: a fixed function of the system-id (SHA-1 is not usable this early) */
	uint8_t bu[16];
	for (unsigned i = 0; i < 16; i++) {
		bu[i] = (uint8_t)(um_id.system_id[i] ^ (0xb7 + 0x3d * i));
	}
	bu[6] = (uint8_t)((bu[6] & 0x0f) | 0x40);
	bu[8] = (uint8_t)((bu[8] & 0x3f) | 0x80);
	um_id.have_boot_uuid = true;
	if (um_bootarg_str("um.bootuuid", buf, sizeof(buf))) {
		if (strcmp(buf, "none") == 0) {
			um_id.have_boot_uuid = false;
		} else if (!um_uuid_parse(buf, bu)) {
			um_id_note("um.bootuuid=%s is not a UUID; using the derived one\n", buf);
		}
	}
	um_uuid_unparse(bu, um_id.boot_uuid);
	um_uuid_unparse(um_id.system_id, um_id.system_id_str);
	um_id.nvram_image = um_nvram_bank;
	um_id.nvram_size = UM_NVRAM_BANK;
	um_id_ready = true;
	return &um_id;
}

/* ---------- NVRAM store for UMNVRAMController (um_platform.cpp) ---------- */

int
um_nvram_store_read(uint64_t off, void *buf, uint64_t len)
{
	if (off > UM_NVRAM_BANK || len > UM_NVRAM_BANK - off) {
		return -1;
	}
	memcpy(buf, um_nvram_bank + off, (size_t)len);
	return 0;
}

int
um_nvram_store_write(uint64_t off, const void *buf, uint64_t len)
{
	int64_t r;

	if (off > UM_NVRAM_BANK || len > UM_NVRAM_BANK - off) {
		return -1;
	}
	memcpy(um_nvram_bank + off, buf, (size_t)len);
	if (um_nvram_hfd < 0) {
		return 0;
	}
	r = um_ops->hfs_write(um_nvram_hfd, off, buf, len);
	if (r != (int64_t)len) {
		printf("xnu-um: NVRAM file write at %llu (%llu bytes): %lld\n",
		    (unsigned long long)off, (unsigned long long)len, (long long)r);
		return -1;
	}
	return 0;
}

void
um_nvram_store_sync(void)
{
	if (um_nvram_hfd >= 0) {
		(void)um_ops->hfs_fsync(um_nvram_hfd);
	}
}
