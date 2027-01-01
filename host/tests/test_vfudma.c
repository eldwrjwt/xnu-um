/*
 * guest RAM for a vfio-user device (dev/pci/umpci_vfu.c R8, the slot's guestram=1): the slot's real host half
 * (umpci_host.c, standalone transport) against a fake device, which is this program again ("dev MODE"):
 *   take:   the device takes the DMA_MAP; it must be the message right after VERSION, flags READ_OK | WRITE_OK and
 *           nothing else, the range and file offset asked, exactly one fd: the RAM file. The device maps the file at
 *           that offset, finds the host's bytes there and writes its own, which the host then reads: one memory.
 *   refuse: the device answers the DMA_MAP with an error: the start fails, no slot.
 *   none:   no guest RAM asked: no DMA_MAP is sent (the fake device fails the start if one comes).
 * And the refusals before any start: guest RAM without vfio-user, without gpu, not whole pages, past the file's end.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include "../dev/pci/umpci_host.c"

static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); } } while (0)

#define RAM_FILE  (32ull << 20)
#define RAM_OFF   (8ull << 20)
#define RAM_LEN   (16ull << 20)
#define RAM_PA    (1ull << 32)
#define AT_HOST   0x3000ull      /* in the range: the host's bytes */
#define AT_DEV    0x4000ull      /* in the range: what the device saw and wrote */
#define REC_MAGIC 0x414d5244u    /* "DRMA" */
#define DEV_SOCK  4

/* what the fake device saw, written into the RAM range at AT_DEV */
struct rec {
	uint32_t magic, argsz, flags, nfds;
	uint64_t offset, address, size;
	uint32_t msg_no;                /* 2: the DMA_MAP came right after VERSION */
	uint32_t host_ok;               /* the host's bytes were there */
	char dev[8];
};

/* ---- the fake device ---- */
static int dev_read(uint8_t *p, size_t n, int *fds, int *nfds)
{
	size_t got = 0;
	while (got < n) {
		char cbuf[CMSG_SPACE(sizeof(int) * VFU_MAX_FDS)];
		struct iovec iov = { p + got, n - got };
		struct msghdr mh = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = cbuf, .msg_controllen = sizeof(cbuf) };
		const ssize_t r = recvmsg(DEV_SOCK, &mh, MSG_CMSG_CLOEXEC);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return got == 0 && r == 0 ? 1 : -1;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
			if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
				continue;
			const int k = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			for (int i = 0; i < k; i++) {
				int fd;
				memcpy(&fd, CMSG_DATA(c) + sizeof(int) * (size_t)i, sizeof(int));
				if (*nfds < VFU_MAX_FDS)
					fds[(*nfds)++] = fd;
				else
					close(fd);
			}
		}
		got += (size_t)r;
	}
	return 0;
}

static int dev_reply(const struct vfu_hdr *q, uint32_t err, const void *a, size_t alen, const void *b, size_t blen)
{
	struct vfu_hdr h = { .id = q->id, .cmd = q->cmd, .size = (uint32_t)(sizeof(h) + (err ? 0 : alen + blen)),
		.flags = VFU_F_REPLY | (err ? VFU_F_ERROR : 0), .error = err };
	struct iovec iov[3] = { { &h, sizeof(h) }, { (void *)a, err ? 0 : alen }, { (void *)b, err ? 0 : blen } };
	struct msghdr mh = { .msg_iov = iov, .msg_iovlen = 3 };
	return sendmsg(DEV_SOCK, &mh, MSG_NOSIGNAL) == (ssize_t)h.size ? 0 : -1;
}

static int fake_device(const char *mode)
{
	static uint8_t body[4096];
	static const char caps[] = "{\"capabilities\":{\"max_msg_fds\":8}}";
	uint32_t n = 0;

	for (;;) {
		struct vfu_hdr h;
		int fds[VFU_MAX_FDS], nfds = 0;
		const int r = dev_read((uint8_t *)&h, sizeof(h), fds, &nfds);
		if (r == 1)
			return 0;               /* the host closed its end */
		if (r != 0 || h.size < sizeof(h) || h.size - sizeof(h) > sizeof(body))
			return 2;
		const uint32_t blen = h.size - (uint32_t)sizeof(h);
		if (blen && dev_read(body, blen, fds, &nfds) != 0)
			return 2;
		n++;
		int rc = 0;
		switch (h.cmd) {
		case VFU_CMD_VERSION: {
			const struct vfu_version v = { VFU_VERSION_MAJOR, VFU_VERSION_MINOR };
			rc = dev_reply(&h, 0, &v, sizeof(v), caps, sizeof(caps));
			break;
		}
		case VFU_CMD_DMA_MAP: {
			struct vfu_dma_map m;
			if (strcmp(mode, "none") == 0 || blen < sizeof(m))
				return 3;       /* no DMA_MAP was asked for: the start must fail */
			if (strcmp(mode, "refuse") == 0) {
				rc = dev_reply(&h, ENOTSUP, NULL, 0, NULL, 0);
				break;
			}
			memcpy(&m, body, sizeof(m));
			if (nfds < 1)
				return 4;
			uint8_t *p = mmap(NULL, m.size, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], (off_t)m.offset);
			if (p == MAP_FAILED)
				return 5;
			struct rec w = { REC_MAGIC, m.argsz, m.flags, (uint32_t)nfds, m.offset, m.address, m.size, n, 0, "device" };
			w.host_ok = memcmp(p + AT_HOST, "host", 5) == 0;
			memcpy(p + AT_DEV, &w, sizeof(w));
			munmap(p, m.size);
			rc = dev_reply(&h, 0, NULL, 0, NULL, 0);
			break;
		}
		case VFU_CMD_DEVICE_GET_INFO: {
			const struct vfu_dev_info i = { sizeof(i), VFU_DEV_FLAG_PCI, VFU_REGIONS, VFU_IRQS };
			rc = dev_reply(&h, 0, &i, sizeof(i), NULL, 0);
			break;
		}
		case VFU_CMD_REGION_READ: {
			struct vfu_region_access a;
			uint8_t cfg[256] = { 0 };
			memcpy(&a, body, sizeof(a));
			if (a.region != VFU_REGION_CONFIG || a.offset != 0 || a.count != sizeof(cfg)) {
				rc = dev_reply(&h, EINVAL, NULL, 0, NULL, 0);
				break;
			}
			const uint16_t ven = 0x1234, dev = 0x0fff;      /* not the dummy device's ids (gpu=1 refuses those) */
			memcpy(cfg, &ven, 2);
			memcpy(cfg + 2, &dev, 2);
			cfg[0x0b] = 0x03;                                /* display controller */
			rc = dev_reply(&h, 0, &a, sizeof(a), cfg, sizeof(cfg));
			break;
		}
		case VFU_CMD_DEVICE_GET_REGION_INFO: {
			struct vfu_region_info ri;
			memcpy(&ri, body, sizeof(ri));
			ri.argsz = sizeof(ri);
			ri.flags = 0;
			ri.cap_offset = 0;
			ri.size = 0;                                     /* no BARs */
			ri.offset = 0;
			rc = dev_reply(&h, 0, &ri, sizeof(ri), NULL, 0);
			break;
		}
		case VFU_CMD_DEVICE_GET_IRQ_INFO: {
			struct vfu_irq_info ii;
			memcpy(&ii, body, sizeof(ii));
			ii.argsz = sizeof(ii);
			ii.flags = 0;
			ii.count = 0;                                    /* no interrupts */
			rc = dev_reply(&h, 0, &ii, sizeof(ii), NULL, 0);
			break;
		}
		default:
			rc = dev_reply(&h, ENOSYS, NULL, 0, NULL, 0);
			break;
		}
		for (int i = 0; i < nfds; i++)
			close(fds[i]);
		if (rc != 0)
			return 6;
	}
}

/* ---- the host side ---- */
static char g_self[PATH_MAX];

static int open_with(struct umpci_slot *s, const char *mode, int proto, int gpu, int fd, uint64_t pa, uint64_t off,
    uint64_t len)
{
	char m[16];
	snprintf(m, sizeof(m), "%s", mode);
	char *av[] = { g_self, "dev", m, NULL };
	struct umpci_open_opts o = { .gpu = gpu, .proto = proto, .ram_fd = fd, .ram_pa = pa, .ram_off = off, .ram_len = len };
	return umpci_slot_open_opts(s, av, &o);
}

static int children_left(void)
{
	return waitpid(-1, NULL, WNOHANG) >= 0 || errno != ECHILD;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "dev") == 0)
		return fake_device(argv[2]);
	const ssize_t sl = readlink("/proc/self/exe", g_self, sizeof(g_self) - 1);
	if (sl <= 0) {
		printf("FAIL no /proc/self/exe\n");
		return 1;
	}
	g_self[sl] = 0;

	const long pg = sysconf(_SC_PAGESIZE);
	const int ram = memfd_create("test-vfudma-ram", MFD_CLOEXEC);
	CHECK(ram >= 0 && ftruncate(ram, (off_t)RAM_FILE) == 0, "a RAM file");
	uint8_t *map = mmap(NULL, RAM_FILE, PROT_READ | PROT_WRITE, MAP_SHARED, ram, 0);
	CHECK(map != MAP_FAILED, "the host maps it");
	if (ram < 0 || map == MAP_FAILED)
		return 1;
	memcpy(map + RAM_OFF + AT_HOST, "host", 5);
	static struct umpci_slot s;

	/* refused before any start */
	CHECK(open_with(&s, "take", UMPCI_PROTO_OURS, 1, ram, RAM_PA, RAM_OFF, RAM_LEN) == -EINVAL, "not without vfio-user");
	CHECK(open_with(&s, "take", UMPCI_PROTO_VFU, 0, ram, RAM_PA, RAM_OFF, RAM_LEN) == -EINVAL, "not without gpu");
	CHECK(open_with(&s, "take", UMPCI_PROTO_VFU, 1, -1, RAM_PA, RAM_OFF, RAM_LEN) == -EINVAL, "not without a file");
	CHECK(open_with(&s, "take", UMPCI_PROTO_VFU, 1, ram, RAM_PA + 1, RAM_OFF, RAM_LEN) == -EINVAL, "whole pages: pa");
	CHECK(open_with(&s, "take", UMPCI_PROTO_VFU, 1, ram, RAM_PA, RAM_OFF, RAM_LEN - (uint64_t)pg / 2) == -EINVAL,
	    "whole pages: length");
	CHECK(open_with(&s, "take", UMPCI_PROTO_VFU, 1, ram, RAM_PA, RAM_FILE - RAM_LEN + (uint64_t)pg, RAM_LEN) == -EINVAL,
	    "not past the file's end");
	CHECK(!children_left(), "no device started for a refusal");

	/* the device takes guest RAM */
	int rc = open_with(&s, "take", UMPCI_PROTO_VFU, 1, ram, RAM_PA, RAM_OFF, RAM_LEN);
	CHECK(rc == 0, "the start with guest RAM (%d)", rc);
	if (rc == 0) {
		struct rec w;
		memcpy(&w, map + RAM_OFF + AT_DEV, sizeof(w));
		CHECK(w.magic == REC_MAGIC, "the device wrote into the RAM range, and the host sees it");
		CHECK(w.msg_no == 2, "DMA_MAP right after VERSION (message %u)", w.msg_no);
		CHECK(w.argsz == sizeof(struct vfu_dma_map), "argsz %u", w.argsz);
		CHECK(w.flags == (VFU_DMA_READ_OK | VFU_DMA_WRITE_OK), "flags read and write, nothing else (%#x)", w.flags);
		CHECK(w.address == RAM_PA && w.size == RAM_LEN && w.offset == RAM_OFF, "the range and file offset asked");
		CHECK(w.nfds == 1, "one fd with it (%u)", w.nfds);
		CHECK(w.host_ok == 1, "the device found the host's bytes at the same place");
		CHECK(memcmp(w.dev, "device", 7) == 0, "the device's bytes");
		CHECK(s.ram_given == RAM_LEN, "ram_given");
		umpci_slot_close(&s);
	}
	CHECK(!children_left(), "the device is gone after close");

	/* a device that refuses it: no start */
	rc = open_with(&s, "refuse", UMPCI_PROTO_VFU, 1, ram, RAM_PA, RAM_OFF, RAM_LEN);
	CHECK(rc != 0, "a refused DMA_MAP ends the start (%d)", rc);
	if (rc == 0)
		umpci_slot_close(&s);
	CHECK(!children_left(), "no device left after a refused start");

	/* no guest RAM asked: no DMA_MAP sent */
	rc = open_with(&s, "none", UMPCI_PROTO_VFU, 1, -1, 0, 0, 0);
	CHECK(rc == 0 && s.ram_given == 0, "the start without guest RAM sends no DMA_MAP (%d)", rc);
	if (rc == 0)
		umpci_slot_close(&s);
	CHECK(!children_left(), "the device is gone after close");

	printf("test-vfudma: %d checks, %d failures\n", g_checks, g_fail);
	return g_fail != 0;
}
