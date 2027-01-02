/*
 * UMNetController: the xnu-um Ethernet NIC. An IOEthernetController (Apple's binary IONetworkingFamily 3.4 from the
 * boot KC) whose "hardware" is the host's net0 ring device (include/um/dev_net.h): an outbound-only user-mode NAT
 * (host/dev/net, libslirp). The guest sees 10.0.2.0/24 with DHCP, gateway 10.0.2.2 and DNS 10.0.2.3.
 *
 * Matching: IOResources once IOBSD is up (kext/Info.plist). start() opens net0 first; when the host runs without
 * --net (the default) dev_open fails with ENXIO and start() returns false: no interface.
 * Interface: one IOEthernetInterface, marked IOBuiltin. It names itself en0 from a kernel thread, with the request
 *   XNU uses for a network root (IOKitBSDInit.cpp IORegisterNetworkInterface: IONetworkStack::setProperties with
 *   IOInterfaceUnit 0 + IOPathMatch). configd's InterfaceNamer names a new interface only once IOKit is quiet (or
 *   after a 240 s timeout). On xnu-um IOKit is not quiet yet: the service root keeps the busy count IOStartIOKit adds
 *   until the IOKit daemon (kernelmanagerd) reports it finished launching, and kernelmanagerd does not get that far.
 *   configd then finds the interface already named. Fail-open; boot-arg umnet_selfname=0 leaves naming to configd.
 * Data path, all on this controller's work loop (ring protocol v2, include/um/dev_net.h):
 *  - TX: IOGatedOutputQueue -> outputPacket(). Zero-copy: the mbuf chain is described to the host as guest-physical
 *    segments (UMNET_DESC_SG, split at page boundaries) and kept until the host has consumed the slot (tx.cons; the
 *    host copies the frame out before its policy check); frames of at most kTxCopyBreak bytes, chains with more than
 *    UMNET_MAX_SEGS pieces and memory without a physical address are copied into the slot instead. A full ring stalls
 *    the queue; the TXDONE interrupt restarts it. Completed mbufs are freed on the next TX or interrupt.
 *  - RX: the device interrupt (um_irq_register handler, interrupt context) only triggers an IOInterruptEventSource;
 *    its action clears irq_status and drains the RX ring. Zero-copy: the pool buffer the host filled becomes an
 *    external mbuf cluster (mbuf_attachcluster) handed to the stack; when the stack frees it, rxExtFree lends the
 *    buffer back to the host (fill ring). Small frames (kRxCopyBreak) and frames arriving while more than half the
 *    pool is held by the stack are copied into a fresh mbuf and their buffer is lent back at once, so the host never
 *    runs dry. Each held buffer holds a reference on the controller, so the shared memory outlives every such mbuf.
 *  - boot-arg umnet_zc=0 turns both zero-copy paths off (copy in both directions, as in protocol v1).
 *  - v2.1 large-MTU link (UMNET_F_RX_MRG, acked in guest_features): the interface MTU is the host's (default 16384, up
 *    to 65520), so TCP segments are MTU - 40 both ways (what TSO/LRO would buy, without segmenting anywhere). An RX
 *    frame spans up to 32 pool buffers; zero-copy chains one external-cluster mbuf per buffer. boot-arg umnet_mtu=N
 *    caps it.
 *  - v2.1 checksum offload (UMNET_F_CSUM): output TCP/UDP (IPv4, IPv6) checksums are left to the host (it completes
 *    the pseudo-header sum the stack leaves, UMNET_DESC_CSUM); input frames marked UMNET_DESC_DATA_VALID come from the
 *    host's NAT stack with correct checksums and are handed up as verified. boot-arg umnet_csum=0 turns it off.
 *  - link state: the host sets link_status and raises UMNET_IRQ_LINK when its back end goes away (the NAT helper
 *    ended); the interrupt's action reports it to the stack (setLinkStatus), so en0 shows the link down.
 *
 * Copyright (c) 2026 xnu-um contributors. SPDX-License-Identifier: BSD-2-Clause-Patent
 * UM-COMPONENT: kext
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wsuggest-override"
#define __PRIVATE_SPI__   /* the shipped 3.4 family uses IONetworkController's reserved slots 2-5: vtable must match */
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IOGatedOutputQueue.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop
#include <sys/kpi_mbuf.h>
#include <sys/kpi_socket.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <net/if.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOBSD.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <um/dev_net.h>
#include "umnet_kdev.h"

#define UMNET_LOG(fmt, ...) IOLog("UMNet: " fmt "\n", ##__VA_ARGS__)

class UMNetController : public IOEthernetController {
	OSDeclareDefaultStructors(UMNetController)

	IOWorkLoop             *fWorkLoop = nullptr;
	IOInterruptEventSource *fIntSource = nullptr;
	IOOutputQueue          *fQueue = nullptr;
	IOEthernetInterface    *fNetif = nullptr;
	IONetworkMedium        *fMedium = nullptr;
	struct um_dev_info      fInfo = {};
	bool                    fDevOpen = false;
	bool                    fIrqRegistered = false;
	volatile struct umnet_shm *fShm = nullptr;
	uint8_t                *fBase = nullptr;
	struct umnet_desc      *fTxd = nullptr, *fRxd = nullptr;
	uint8_t                *fTxb = nullptr, *fRxb = nullptr;
	uint32_t                fTxN = 0, fRxN = 0;
	bool                    fEnabled = false;
	bool                    fTxStalled = false;
	IOEthernetAddress       fMac = {};
	uint64_t                fTxDrops = 0, fRxDrops = 0;
	/* v2: RX pool + fill ring, TX scatter-gather */
	volatile uint32_t      *fFill = nullptr;
	uint32_t                fNBufs = 0;
	IOSimpleLock           *fFillLock = nullptr;
	volatile SInt32         fHeld = 0;          /* RX buffers held by the stack (external clusters) */
	mbuf_t                 *fTxM = nullptr;     /* TX slot -> mbuf kept for the host (SG) */
	uint32_t                fTxReclaim = 0;     /* next TX slot whose mbuf may be freed */
	bool                    fZcRx = false, fZcTx = false;
	uint32_t                fSgChecks = 0;      /* SG frames whose physical translation was verified */
	uint64_t                fRxZc = 0, fRxCopy = 0, fTxSg = 0, fTxCopy = 0;
	/* v2.1 */
	uint32_t                fMtu = 1500, fMaxFrame = UMNET_MAX_FRAME, fMaxSegs = 64;
	bool                    fMrg = false, fCsum = false, fSelfName = true;
	uint64_t                fRxBig = 0, fTxBig = 0, fTxCsum = 0, fRxValid = 0;

	/* boot-arg umnet_prof=1 (with --net slirp,prof=1 for the host stamps): log2-us latency histograms, logged every 5 s */
	bool                    fProf = false;
	volatile uint64_t       fIrqNs = 0;         /* last deviceIrq (host CLOCK_MONOTONIC via um_ops->now_ns) */
	uint64_t                fFlushNs = 0;       /* last RX flushInputQueue end */
	uint64_t                fProfNextNs = 0;
	uint64_t                hHostIrq[24] = {}, hIrqWl[24] = {}, hFlush[24] = {}, hRxTx[24] = {}, hHostWl[24] = {};
	uint64_t                pBatches = 0, pFrames = 0, pIrqs = 0;
	static unsigned lgUs(uint64_t ns) { uint64_t us = ns / 1000; unsigned b = 0; while (us && b < 23) { us >>= 1; b++; } return b; }
	void profLog(uint64_t now);

	static constexpr uint32_t kRxCopyBreak = 256;
	static constexpr uint32_t kTxCopyBreak = 256;
	static constexpr uintptr_t kPg = 4096;      /* split segments at 4 KiB: physical contiguity is only known per page */

	static void deviceIrq(void *refcon, uint32_t line);
	static void rxExtFree(caddr_t buf, u_int size, caddr_t arg);
	void lend(uint32_t id);
	void reclaimTx();
	bool txGather(mbuf_t m, uint32_t s, size_t len);
	static void selfNameThread(void *arg, wait_result_t wr);
	void selfName(IONetworkInterface *netif);
	void setLinkMtu(IONetworkInterface *netif);
	static void interruptAction(OSObject *owner, IOInterruptEventSource *src, int count);
	void serviceRings();
	void notify(uint32_t q) { if (fDevOpen) um_ops->dev_notify(fInfo.dev_id, q); }
	mbuf_t rxFrame(uint32_t cons, uint32_t k, uint32_t total);
	/* link changes interrupt whenever anything does (m != 0: the interface is enabled) */
	void setMask(uint32_t m)
	{
		__atomic_store_n(&fShm->irq_mask, m ? m | UMNET_IRQ_LINK : 0u, __ATOMIC_SEQ_CST);
		notify(UMNET_QUEUE_CTRL);
	}
	bool openDevice();
	void closeDevice();

public:
	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;
	bool createWorkLoop() override;
	IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
	IOOutputQueue *createOutputQueue() override;
	IOReturn enable(IONetworkInterface *netif) override;
	IOReturn disable(IONetworkInterface *netif) override;
	UInt32 outputPacket(mbuf_t m, void *param) override;
	IOReturn getHardwareAddress(IOEthernetAddress *addr) override { *addr = fMac; return kIOReturnSuccess; }
	/* MultiPages: TX scatter-gather splits at page boundaries, so virtually contiguous clusters are fine */
	UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait | kIONetworkFeatureMultiPages; }
	IOReturn getMaxPacketSize(UInt32 *maxSize) const override { *maxSize = fMaxFrame + 4; return kIOReturnSuccess; }
	IOReturn setMaxPacketSize(UInt32 maxSize) override { return maxSize <= fMaxFrame + 4 ? kIOReturnSuccess : kIOReturnError; }
	IOReturn getChecksumSupport(UInt32 *mask, UInt32 family, bool isOutput) override;
	IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
	IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
	IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
	const OSString *newVendorString() const override { return OSString::withCString("xnu-um"); }
	const OSString *newModelString() const override { return OSString::withCString("UMNet user-mode NAT"); }
};

OSDefineMetaClassAndStructors(UMNetController, IOEthernetController)

/* ---------------- device ---------------- */

bool UMNetController::openDevice()
{
	if (um_ops == nullptr || um_ops->dev_open == nullptr)
		return false;
	int64_t r = um_ops->dev_open("net0", &fInfo);
	if (r < 0) {
		if (r == -6)
			UMNET_LOG("no net0 device: networking is off on this host (run with --net / NET=1)");
		else
			UMNET_LOG("dev_open(net0) failed: %lld", (long long)r);
		return false;
	}
	fDevOpen = true;
	if (fInfo.type != UMNET_DEV_TYPE || fInfo.shm_size < sizeof(struct umnet_shm)) {
		UMNET_LOG("net0: unexpected type %#x / shm size %llu", fInfo.type, (unsigned long long)fInfo.shm_size);
		return false;
	}
	fBase = (uint8_t *)um_phystokv(fInfo.shm_pa);
	fShm = (volatile struct umnet_shm *)(void *)fBase;
	if (!fBase || fShm->magic != UMNET_MAGIC || (fShm->version >> 16) != (UMNET_VERSION >> 16)) {
		UMNET_LOG("net0: bad shm header (magic %#x version %#x)", fBase ? fShm->magic : 0, fBase ? fShm->version : 0);
		return false;
	}
	fTxN = fShm->tx.nslots;
	fRxN = fShm->rx.nslots;
	fNBufs = fShm->fill.nslots;
	uint64_t sz = fInfo.shm_size;
	if (!fTxN || (fTxN & (fTxN - 1)) || !fRxN || (fRxN & (fRxN - 1)) || !fNBufs || (fNBufs & (fNBufs - 1)) ||
	    fShm->tx.slot_size != UMNET_SLOT_SIZE || fShm->rx.slot_size != UMNET_SLOT_SIZE ||
	    fShm->tx.desc_offset + (uint64_t)fTxN * sizeof(struct umnet_desc) > sz ||
	    fShm->rx.desc_offset + (uint64_t)fRxN * sizeof(struct umnet_desc) > sz ||
	    fShm->fill.desc_offset + (uint64_t)fNBufs * sizeof(uint32_t) > sz ||
	    fShm->tx.buf_offset + (uint64_t)fTxN * UMNET_SLOT_SIZE > sz ||
	    fShm->rx.buf_offset + (uint64_t)fNBufs * UMNET_SLOT_SIZE > sz) {
		UMNET_LOG("net0: ring geometry out of range");
		return false;
	}
	fTxd = (struct umnet_desc *)(void *)(fBase + fShm->tx.desc_offset);
	fRxd = (struct umnet_desc *)(void *)(fBase + fShm->rx.desc_offset);
	fTxb = fBase + fShm->tx.buf_offset;
	fRxb = fBase + fShm->rx.buf_offset;
	fFill = (volatile uint32_t *)(void *)(fBase + fShm->fill.desc_offset);
	for (int i = 0; i < 6; i++)
		fMac.bytes[i] = fShm->mac[i];
	fFillLock = IOSimpleLockAlloc();
	fTxM = (mbuf_t *)IOMallocZero(sizeof(mbuf_t) * fTxN);
	if (!fFillLock || !fTxM)
		return false;
	uint32_t zc = 1;
	(void)PE_parse_boot_argn("umnet_zc", &zc, sizeof(zc));
	fZcRx = zc != 0;
	uint32_t prof = 0;
	(void)PE_parse_boot_argn("umnet_prof", &prof, sizeof(prof));
	fProf = prof != 0 && um_ops->now_ns != nullptr;
	fZcTx = zc != 0 && (fShm->features & UMNET_F_TX_SG);
	/* v2.1: large-MTU link and checksum offload, if the host offers them; ack what we use before enabling */
	bool v21 = (fShm->version & 0xffff) >= 1;
	uint32_t cap = UMNET_MTU_MAX, csum = 1;
	(void)PE_parse_boot_argn("umnet_mtu", &cap, sizeof(cap));
	(void)PE_parse_boot_argn("umnet_csum", &csum, sizeof(csum));
	uint32_t hmtu = fShm->mtu;
	if (v21 && (fShm->features & UMNET_F_RX_MRG) && hmtu > 1500 && hmtu <= UMNET_MTU_MAX &&
	    fShm->max_frame == hmtu + 14 && cap > 1500) {
		fMtu = hmtu < cap ? hmtu : cap;
		fMaxFrame = fMtu + 14;
		fMrg = true;
	}
	fCsum = v21 && (fShm->features & UMNET_F_CSUM) && csum != 0;
	fMaxSegs = v21 ? UMNET_MAX_SEGS : 64;
	__atomic_store_n(&fShm->guest_features, (fMrg ? UMNET_F_RX_MRG : 0u) | (fCsum ? UMNET_F_CSUM : 0u), __ATOMIC_SEQ_CST);
	for (uint32_t i = 0; i < fNBufs; i++)   /* lend the whole RX pool */
		lend(i);
	return true;
}

void UMNetController::closeDevice()
{
	if (fIrqRegistered) {
		um_irq_unregister(fInfo.irq_line);
		fIrqRegistered = false;
	}
	if (fTxM) {
		for (uint32_t i = 0; i < fTxN; i++)
			if (fTxM[i])
				freePacket(fTxM[i]);
		IOFree(fTxM, sizeof(mbuf_t) * fTxN);
		fTxM = nullptr;
	}
	if (fDevOpen) {
		__atomic_store_n(&fShm->enable, 0u, __ATOMIC_SEQ_CST);
		__atomic_store_n(&fShm->irq_mask, 0u, __ATOMIC_SEQ_CST);
		um_ops->dev_close(fInfo.dev_id);
		fDevOpen = false;
	}
	fShm = nullptr;
}

/* interrupt context: only kick the work loop */
void UMNetController::deviceIrq(void *refcon, uint32_t line)
{
	(void)line;
	UMNetController *me = (UMNetController *)refcon;
	if (me->fProf) {
		me->fIrqNs = um_ops->now_ns();
		me->pIrqs++;
	}
	if (me->fIntSource)
		me->fIntSource->interruptOccurred(nullptr, nullptr, 0);
}

void UMNetController::interruptAction(OSObject *owner, IOInterruptEventSource *src, int count)
{
	(void)src;
	(void)count;
	((UMNetController *)owner)->serviceRings();
}

/* work loop context */
void UMNetController::serviceRings()
{
	if (!fShm)
		return;
	uint64_t wl = fProf ? um_ops->now_ns() : 0;
	bool first = true;
	for (int round = 0; round < 64; round++) {
		uint32_t st = __atomic_fetch_and(&fShm->irq_status, ~(UMNET_IRQ_RX | UMNET_IRQ_TXDONE | UMNET_IRQ_LINK),
		                                 __ATOMIC_SEQ_CST);
		if (st & UMNET_IRQ_LINK) {
			const bool up = __atomic_load_n(&fShm->link_status, __ATOMIC_ACQUIRE) & UMNET_LINK_UP;
			setLinkStatus(kIONetworkLinkValid | (up ? kIONetworkLinkActive : 0), fMedium, 1000ULL * 1000000ULL);
			UMNET_LOG("link %s (host)", up ? "up" : "down");
		}
		uint32_t got = 0;
		volatile struct umnet_ring *r = &fShm->rx;
		uint32_t cons = r->cons;
		uint32_t prod = __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE);
		while (cons != prod && got < 256) {
			/* one frame: k descs (UMNET_DESC_MORE on all but the last); the host publishes whole frames */
			uint32_t k = 0, total = 0;
			bool bad = false;
			for (;;) {
				uint32_t s = (cons + k) & (fRxN - 1);
				uint32_t l = fRxd[s].len;
				bad |= fRxd[s].buf >= fNBufs || l > UMNET_SLOT_SIZE;
				total += l;
				k++;
				if (!(fRxd[s].flags & UMNET_DESC_MORE))
					break;
				if (cons + k == prod || k == fRxN) {   /* a partial frame: a host bug; drop what is there */
					bad = true;
					break;
				}
			}
			uint32_t s0 = cons & (fRxN - 1);
			uint16_t fl0 = fRxd[s0].flags;
			if (bad || !fEnabled || !fNetif || total < UMNET_MIN_FRAME || total > fMaxFrame || (k > 1 && !fMrg)) {
				fRxDrops++;
				for (uint32_t i = 0; i < k; i++) {
					uint32_t id = fRxd[(cons + i) & (fRxN - 1)].buf;
					if (id < fNBufs)   /* not a buffer we lent: nothing to give back */
						lend(id);
				}
			} else {
				if (fProf) {
					uint8_t *buf = fRxb + (uint64_t)fRxd[s0].buf * UMNET_SLOT_SIZE;
					uint64_t hs = 0;
					if (k == 1 && total <= UMNET_SLOT_SIZE - 8)
						memcpy(&hs, buf + UMNET_SLOT_SIZE - 8, 8);
					if (hs && hs <= wl) {
						hHostWl[lgUs(wl - hs)]++;
						if (first && fIrqNs >= hs) {
							hHostIrq[lgUs(fIrqNs - hs)]++;
							hIrqWl[lgUs(wl - fIrqNs)]++;
						}
					}
					first = false;
					pFrames++;
				}
				mbuf_t m = rxFrame(cons, k, total);
				if (m) {
					if (k > 1)
						fRxBig++;
					if (fCsum && (fl0 & UMNET_DESC_DATA_VALID)) {
						mbuf_set_csum_performed(m, MBUF_CSUM_DID_IP | MBUF_CSUM_IP_GOOD | MBUF_CSUM_DID_DATA |
						                        MBUF_CSUM_PSEUDO_HDR, 0xffff);
						fRxValid++;
					}
					fNetif->inputPacket(m, total, IONetworkInterface::kInputOptionQueuePacket);
				} else {
					fRxDrops++;
				}
			}
			cons += k;
			got += k;
			__atomic_store_n(&r->cons, cons, __ATOMIC_RELEASE);
			if (cons == prod)
				prod = __atomic_load_n(&r->prod, __ATOMIC_ACQUIRE);
		}
		if (got) {
			uint64_t f0 = fProf ? um_ops->now_ns() : 0;
			if (fNetif)
				fNetif->flushInputQueue();
			notify(UMNET_QUEUE_RX);
			if (fProf) {
				fFlushNs = um_ops->now_ns();
				hFlush[lgUs(fFlushNs - f0)]++;
				pBatches++;
			}
		}
		reclaimTx();
		bool tx = false;
		if (fTxStalled) {
			volatile struct umnet_ring *t = &fShm->tx;
			if (t->prod - __atomic_load_n(&t->cons, __ATOMIC_ACQUIRE) < fTxN) {
				fTxStalled = false;
				setMask(UMNET_IRQ_RX);
				tx = true;
			}
		}
		if (tx && fQueue)
			fQueue->service(IOBasicOutputQueue::kServiceAsync);
		if (!got && !tx && !(st & (UMNET_IRQ_RX | UMNET_IRQ_TXDONE)))
			break;
	}
	if (fProf)
		profLog(um_ops->now_ns());
}

static void histStr(char *b, size_t n, const uint64_t *h)
{
	uint64_t t = 0;
	for (int i = 0; i < 24; i++)
		t += h[i];
	if (!t) {
		snprintf(b, n, "-");
		return;
	}
	unsigned r[3] = { 0, 0, 0 };
	const uint64_t q[3] = { 50, 90, 99 };
	for (int k = 0; k < 3; k++) {
		uint64_t c = 0;
		for (int i = 0; i < 24; i++) {
			c += h[i];
			if (c * 100 >= q[k] * t) {
				r[k] = i ? 1u << i : 1;
				break;
			}
		}
	}
	snprintf(b, n, "<%u/<%u/<%u", r[0], r[1], r[2]);
}

void UMNetController::profLog(uint64_t now)
{
	if (now < fProfNextNs)
		return;
	fProfNextNs = now + 5000000000ull;
	if (!pFrames)
		return;
	char a[40], b[40], c[40], d[40], e[40];
	histStr(a, sizeof(a), hHostIrq);
	histStr(b, sizeof(b), hIrqWl);
	histStr(c, sizeof(c), hHostWl);
	histStr(d, sizeof(d), hFlush);
	histStr(e, sizeof(e), hRxTx);
	UMNET_LOG("prof: %llu irqs, %llu batches, %llu frames | p50/p90/p99 us: host->irq %s, irq->workloop %s, "
	          "host->workloop %s, flushInputQueue %s, rx flush->next tx %s", (unsigned long long)pIrqs,
	          (unsigned long long)pBatches, (unsigned long long)pFrames, a, b, c, d, e);
	memset(hHostIrq, 0, sizeof(hHostIrq));
	memset(hIrqWl, 0, sizeof(hIrqWl));
	memset(hHostWl, 0, sizeof(hHostWl));
	memset(hFlush, 0, sizeof(hFlush));
	memset(hRxTx, 0, sizeof(hRxTx));
	pIrqs = pBatches = pFrames = 0;
}

/* the frame in rx descs cons .. cons + k - 1 (ids checked) as an mbuf: zero-copy (one external cluster per pool buffer)
   or copied (every buffer lent back at once); nullptr if out of mbufs (every buffer is lent back) */
mbuf_t UMNetController::rxFrame(uint32_t cons, uint32_t k, uint32_t total)
{
	if (fZcRx && total > kRxCopyBreak && (uint32_t)fHeld + k <= fNBufs / 2) {
		mbuf_t head = nullptr, tail = nullptr;
		uint32_t i = 0;
		for (; i < k; i++) {
			const struct umnet_desc *d = &fRxd[(cons + i) & (fRxN - 1)];
			mbuf_t mm = nullptr;
			if (i && mbuf_get(MBUF_DONTWAIT, MBUF_TYPE_DATA, &mm) != 0)
				break;
			OSIncrementAtomic(&fHeld);
			retain();   /* dropped in rxExtFree */
			if (mbuf_attachcluster(MBUF_DONTWAIT, MBUF_TYPE_DATA, &mm, (caddr_t)(fRxb + (uint64_t)d->buf * UMNET_SLOT_SIZE),
			                       rxExtFree, UMNET_SLOT_SIZE, (caddr_t)this) != 0) {
				OSDecrementAtomic(&fHeld);
				release();
				if (mm)
					mbuf_free(mm);
				break;
			}
			mbuf_setlen(mm, d->len);
			if (!head)
				head = mm;
			else
				mbuf_setnext(tail, mm);
			tail = mm;
		}
		if (i == k) {
			mbuf_pkthdr_setlen(head, total);
			fRxZc++;
			return head;
		}
		/* out of mbufs part way: the attached buffers come back through rxExtFree, lend the rest */
		if (head)
			mbuf_freem(head);
		for (; i < k; i++)
			lend(fRxd[(cons + i) & (fRxN - 1)].buf);
		return nullptr;
	}
	mbuf_t m = allocatePacket(total);
	uint32_t off = 0;
	for (uint32_t i = 0; i < k; i++) {
		const struct umnet_desc *d = &fRxd[(cons + i) & (fRxN - 1)];
		if (m)
			mbuf_copyback(m, off, d->len, fRxb + (uint64_t)d->buf * UMNET_SLOT_SIZE, MBUF_DONTWAIT);
		off += d->len;
		lend(d->buf);
	}
	if (m)
		fRxCopy++;
	return m;
}

IOReturn UMNetController::getChecksumSupport(UInt32 *mask, UInt32 family, bool isOutput)
{
	if (!fCsum || family != kChecksumFamilyTCPIP)
		return kIOReturnUnsupported;
	/* output: TCP/UDP only (the IPv4 header checksum stays the stack's); input: everything the host vouches for */
	*mask = kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6 | (isOutput ? 0 : kChecksumIP);
	return kIOReturnSuccess;
}

/* give RX pool buffer id back to the host; any thread (work loop, or whoever frees a zero-copy mbuf) */
void UMNetController::lend(uint32_t id)
{
	IOSimpleLockLock(fFillLock);
	uint32_t p = fShm->fill.prod;
	fFill[p & (fNBufs - 1)] = id;
	__atomic_store_n(&fShm->fill.prod, p + 1, __ATOMIC_RELEASE);
	IOSimpleLockUnlock(fFillLock);
}

/* m_free of a zero-copy RX mbuf (any thread) */
void UMNetController::rxExtFree(caddr_t buf, u_int size, caddr_t arg)
{
	(void)size;
	UMNetController *me = (UMNetController *)(void *)arg;
	if (me->fShm) {
		me->lend((uint32_t)(((uint8_t *)buf - me->fRxb) / UMNET_SLOT_SIZE));
		if (__atomic_load_n(&me->fShm->rx_need_fill, __ATOMIC_ACQUIRE))
			me->notify(UMNET_QUEUE_RX);
	}
	OSDecrementAtomic(&me->fHeld);
	me->release();
}

/* work loop: free the mbufs of SG slots the host has consumed */
void UMNetController::reclaimTx()
{
	if (!fShm || !fTxM)
		return;
	uint32_t c = __atomic_load_n(&fShm->tx.cons, __ATOMIC_ACQUIRE);
	while (fTxReclaim != c) {
		uint32_t s = fTxReclaim & (fTxN - 1);
		if (fTxM[s]) {
			freePacket(fTxM[s]);
			fTxM[s] = nullptr;
		}
		fTxReclaim++;
	}
}

/* describe m as guest-physical segments in TX slot s; false: use the copy path */
bool UMNetController::txGather(mbuf_t m, uint32_t s, size_t len)
{
	struct umnet_seg *sg = (struct umnet_seg *)(void *)(fTxb + (uint64_t)s * UMNET_SLOT_SIZE);
	uint32_t n = 0;
	size_t total = 0;
	for (mbuf_t c = m; c; c = mbuf_next(c)) {
		uint8_t *p = (uint8_t *)mbuf_data(c);
		size_t l = mbuf_len(c);
		while (l) {
			size_t chunk = kPg - ((uintptr_t)p & (kPg - 1));
			if (chunk > l)
				chunk = l;
			addr64_t pa = mbuf_data_to_physical(p);
			if (!pa)
				return false;
			if (fSgChecks < 64) {   /* trust, but verify the translation on the first frames */
				const uint8_t *hv = (const uint8_t *)um_phystokv(pa);
				if (!hv || memcmp(hv, p, chunk) != 0) {
					UMNET_LOG("TX: mbuf_data_to_physical does not match the data; zero-copy TX off");
					fZcTx = false;
					return false;
				}
			}
			if (n && sg[n - 1].pa + sg[n - 1].len == pa) {
				sg[n - 1].len += (uint32_t)chunk;
			} else {
				if (n == fMaxSegs)
					return false;
				sg[n].pa = pa;
				sg[n].len = (uint32_t)chunk;
				sg[n]._reserved = 0;
				n++;
			}
			p += chunk;
			l -= chunk;
			total += chunk;
		}
	}
	if (total != len || n == 0)
		return false;
	if (fSgChecks < 64)
		fSgChecks++;
	fTxd[s].len = (uint32_t)len;
	fTxd[s].flags = UMNET_DESC_SG;
	fTxd[s].nseg = (uint16_t)n;
	return true;
}

/* Name the interface en0 in the kernel (see the header comment). Runs on its own kernel thread: start() runs inside
   IOResources' matching, and IONetworkStack may only come up behind it. */
/* kernel thread: name the interface (unless umnet_selfname=0), then set the large MTU (v2.1) once it has a BSD name.
   The MTU goes through SIOCSIFMTU on a kernel socket, the path `ifconfig en0 mtu N` takes (ifioctl: the family's
   IOEthernetInterface checks it against getMaxPacketSize and calls setMaxPacketSize; routes and ND follow). */
void UMNetController::selfNameThread(void *arg, wait_result_t wr)
{
	(void)wr;
	UMNetController *me = (UMNetController *)arg;
	IONetworkInterface *netif = me->fNetif;   /* retained for this thread by start() */
	if (me->fSelfName)
		me->selfName(netif);
	if (me->fMtu != 1500)
		me->setLinkMtu(netif);
	netif->release();
	me->release();
	thread_terminate(current_thread());
}

void UMNetController::setLinkMtu(IONetworkInterface *netif)
{
	char name[IFNAMSIZ] = {};
	for (int i = 0; i < 3000 && !name[0]; i++) {   /* configd may name it later: up to 300 s */
		OSObject *bsd = netif->copyProperty(kIOBSDNameKey);
		OSString *bs = OSDynamicCast(OSString, bsd);
		if (bs)
			strlcpy(name, bs->getCStringNoCopy(), sizeof(name));
		OSSafeReleaseNULL(bsd);
		if (!name[0])
			IOSleep(100);
	}
	if (!name[0]) {
		UMNET_LOG("mtu %u: the interface got no BSD name, MTU stays 1500", fMtu);
		return;
	}
	socket_t so = nullptr;
	errno_t e = sock_socket(PF_INET, SOCK_DGRAM, 0, nullptr, nullptr, &so);
	if (e == 0) {
		struct ifreq ifr;
		memset(&ifr, 0, sizeof(ifr));
		strlcpy(ifr.ifr_name, name, sizeof(ifr.ifr_name));
		ifr.ifr_mtu = (int)fMtu;
		e = sock_ioctl(so, SIOCSIFMTU, &ifr);
		sock_close(so);
	}
	if (e)
		UMNET_LOG("%s: SIOCSIFMTU %u failed (%d), MTU stays 1500", name, fMtu, e);
	else
		UMNET_LOG("%s: mtu %u (large-MTU link: TCP segments up to %u bytes)", name, fMtu, fMtu - 40);
}

void UMNetController::selfName(IONetworkInterface *netif)
{
	const char *how = "no IONetworkStack within 30 s, left to configd";
	OSDictionary *match = IOService::serviceMatching("IONetworkStack");
	mach_timespec_t tmo = { 30, 0 };
	IOService *stack = match ? IOService::waitForService(match, &tmo) : nullptr;   /* consumes match */
	if (stack) {
		if (netif->getProperty(kIOBSDNameKey)) {
			how = "already named by configd";
		} else {
			enum { kPathMax = 512 };
			char *path = (char *)IOMalloc(kPathMax);
			int len = kPathMax;
			OSDictionary *req = OSDictionary::withCapacity(2);
			OSNumber *unit = OSNumber::withNumber(0ULL, 32);
			OSString *p = (path && netif->getPath(path, &len, gIOServicePlane)) ? OSString::withCString(path) : nullptr;
			IOReturn r = kIOReturnNoMemory;
			if (req && unit && p) {
				req->setObject("IOInterfaceUnit", unit);
				req->setObject(kIOPathMatchKey, p);
				r = stack->setProperties(req);
			}
			OSSafeReleaseNULL(p);
			OSSafeReleaseNULL(unit);
			OSSafeReleaseNULL(req);
			if (path)
				IOFree(path, kPathMax);
			how = r == kIOReturnSuccess ? "named in the kernel" : "IONetworkStack refused the request, left to configd";
		}
	}
	OSObject *bsd = netif->copyProperty(kIOBSDNameKey);
	OSString *bs = OSDynamicCast(OSString, bsd);
	UMNET_LOG("interface %s: %s", bs ? bs->getCStringNoCopy() : "(no BSD name)", how);
	OSSafeReleaseNULL(bsd);
}

/* ---------------- IONetworkController ---------------- */

bool UMNetController::createWorkLoop()
{
	fWorkLoop = IOWorkLoop::workLoop();
	return fWorkLoop != nullptr;
}

IOOutputQueue *UMNetController::createOutputQueue()
{
	return IOGatedOutputQueue::withTarget(this, getWorkLoop());
}

bool UMNetController::start(IOService *provider)
{
	if (!openDevice()) {
		closeDevice();
		return false;
	}
	if (!IOEthernetController::start(provider)) {
		closeDevice();
		return false;
	}
	fQueue = getOutputQueue();
	if (!fQueue || !fWorkLoop) {
		UMNET_LOG("no output queue / work loop");
		closeDevice();
		return false;
	}
	fQueue->retain();
	fQueue->setCapacity(512);
	fIntSource = IOInterruptEventSource::interruptEventSource(this, interruptAction);
	if (!fIntSource || fWorkLoop->addEventSource(fIntSource) != kIOReturnSuccess) {
		UMNET_LOG("no interrupt event source");
		closeDevice();
		return false;
	}
	if (um_irq_register(fInfo.irq_line, deviceIrq, this) != 0) {
		UMNET_LOG("um_irq_register(%u) failed", fInfo.irq_line);
		closeDevice();
		return false;
	}
	fIrqRegistered = true;

	OSDictionary *media = OSDictionary::withCapacity(1);
	fMedium = IONetworkMedium::medium(kIOMediumEthernetAuto | kIOMediumOptionFullDuplex, 1000ULL * 1000000ULL);
	if (!media || !fMedium || !IONetworkMedium::addMedium(media, fMedium) || !publishMediumDictionary(media)) {
		OSSafeReleaseNULL(media);
		UMNET_LOG("cannot publish the medium");
		closeDevice();
		return false;
	}
	media->release();
	setSelectedMedium(fMedium);
	setLinkStatus(kIONetworkLinkValid | ((fShm->link_status & UMNET_LINK_UP) ? kIONetworkLinkActive : 0), fMedium,
	              1000ULL * 1000000ULL);

	if (!attachInterface((IONetworkInterface **)&fNetif, false)) {
		UMNET_LOG("cannot attach the interface");
		closeDevice();
		return false;
	}
	/* the family copies IOBuiltin from the controller's provider (IOResources: not built-in); configd names and
	   orders built-in interfaces first (en0), and several macOS services look only at built-in ones */
	fNetif->setProperty(kIOBuiltin, true);
	fNetif->registerService();
	uint32_t selfname = 1;
	(void)PE_parse_boot_argn("umnet_selfname", &selfname, sizeof(selfname));
	fSelfName = selfname != 0;
	if (fSelfName || fMtu != 1500) {
		thread_t th = THREAD_NULL;
		retain();   /* released by the thread */
		fNetif->retain();
		if (kernel_thread_start(selfNameThread, this, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		} else {
			fNetif->release();
			release();
		}
	}
	char be[sizeof(fShm->name) + 1];
	for (size_t i = 0; i < sizeof(fShm->name); i++)
		be[i] = fShm->name[i];
	be[sizeof(fShm->name)] = 0;
	setProperty("UMNetBackend", be);
	const volatile uint8_t *m = fShm->mac;
	UMNET_LOG("net0 (%s): mac %02x:%02x:%02x:%02x:%02x:%02x, %u tx / %u rx slots, %u rx buffers, irq %u, "
	          "zero-copy rx %s tx %s, mtu %u (%s), checksum offload %s", be, m[0], m[1], m[2], m[3], m[4], m[5], fTxN,
	          fRxN, fNBufs, fInfo.irq_line, fZcRx ? "on" : "off", fZcTx ? "on" : "off", fMtu,
	          fMrg ? "multi-buffer rx" : "single-buffer rx", fCsum ? "on" : "off");
	return true;
}

void UMNetController::stop(IOService *provider)
{
	if (fNetif) {
		detachInterface(fNetif);
		OSSafeReleaseNULL(fNetif);
	}
	/* the shared memory stays mapped until free(): zero-copy RX mbufs still in the stack hold references on us */
	if (fShm) {
		__atomic_store_n(&fShm->enable, 0u, __ATOMIC_SEQ_CST);
		__atomic_store_n(&fShm->irq_mask, 0u, __ATOMIC_SEQ_CST);
	}
	if (fIrqRegistered) {
		um_irq_unregister(fInfo.irq_line);
		fIrqRegistered = false;
	}
	if (fIntSource && fWorkLoop)
		fWorkLoop->removeEventSource(fIntSource);
	IOEthernetController::stop(provider);
}

void UMNetController::free()
{
	closeDevice();
	if (fFillLock) {
		IOSimpleLockFree(fFillLock);
		fFillLock = nullptr;
	}
	OSSafeReleaseNULL(fIntSource);
	OSSafeReleaseNULL(fQueue);
	OSSafeReleaseNULL(fMedium);
	OSSafeReleaseNULL(fWorkLoop);
	IOEthernetController::free();
}

IOReturn UMNetController::enable(IONetworkInterface *netif)
{
	(void)netif;
	if (!fShm)
		return kIOReturnNotReady;
	if (fEnabled)
		return kIOReturnSuccess;
	fEnabled = true;
	__atomic_store_n(&fShm->enable, 1u, __ATOMIC_SEQ_CST);
	setMask(UMNET_IRQ_RX | (fTxStalled ? UMNET_IRQ_TXDONE : 0));
	if (fQueue) {
		fQueue->start();
		fQueue->service(IOBasicOutputQueue::kServiceAsync);
	}
	setLinkStatus(kIONetworkLinkValid | ((fShm->link_status & UMNET_LINK_UP) ? kIONetworkLinkActive : 0), fMedium,
	              1000ULL * 1000000ULL);
	fIntSource->interruptOccurred(nullptr, nullptr, 0);   /* pick up anything already queued */
	UMNET_LOG("enabled");
	return kIOReturnSuccess;
}

IOReturn UMNetController::disable(IONetworkInterface *netif)
{
	(void)netif;
	if (!fEnabled)
		return kIOReturnSuccess;
	fEnabled = false;
	if (fQueue) {
		fQueue->stop();
		fQueue->flush();
	}
	if (fShm) {
		__atomic_store_n(&fShm->enable, 0u, __ATOMIC_SEQ_CST);
		setMask(0);
	}
	UMNET_LOG("disabled (tx drops %llu, rx drops %llu; rx zero-copy %llu / copied %llu, tx sg %llu / copied %llu, "
	          "rx buffers held %d; large frames rx %llu tx %llu, checksums rx verified %llu tx offloaded %llu)",
	          (unsigned long long)fTxDrops, (unsigned long long)fRxDrops, (unsigned long long)fRxZc,
	          (unsigned long long)fRxCopy, (unsigned long long)fTxSg, (unsigned long long)fTxCopy, (int)fHeld,
	          (unsigned long long)fRxBig, (unsigned long long)fTxBig, (unsigned long long)fRxValid,
	          (unsigned long long)fTxCsum);
	return kIOReturnSuccess;
}

/* work loop (gated output queue) */
UInt32 UMNetController::outputPacket(mbuf_t m, void *param)
{
	(void)param;
	if (!fEnabled || !fShm) {
		fTxDrops++;
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	size_t len = mbuf_pkthdr_len(m);
	if (len < UMNET_MIN_FRAME || len > fMaxFrame) {
		fTxDrops++;
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	volatile struct umnet_ring *t = &fShm->tx;
	uint32_t prod = t->prod;
	reclaimTx();
	if (fProf && fFlushNs) {
		hRxTx[lgUs(um_ops->now_ns() - fFlushNs)]++;
		fFlushNs = 0;
	}
	if (prod - __atomic_load_n(&t->cons, __ATOMIC_ACQUIRE) >= fTxN) {
		/* full: stall, ask for TXDONE, recheck once (the host may have consumed in between) */
		fTxStalled = true;
		setMask(UMNET_IRQ_RX | UMNET_IRQ_TXDONE);
		if (prod - __atomic_load_n(&t->cons, __ATOMIC_ACQUIRE) >= fTxN) {
			notify(UMNET_QUEUE_TX);
			return kIOReturnOutputStall;
		}
		fTxStalled = false;
		setMask(UMNET_IRQ_RX);
	}
	uint32_t s = prod & (fTxN - 1);
	if (fTxM[s]) {   /* not reclaimed yet (cannot happen: cons passed it); never leak */
		freePacket(fTxM[s]);
		fTxM[s] = nullptr;
	}
	/* checksum offload: the stack left the TCP/UDP checksum for us (pseudo-header sum in the field) */
	uint16_t cf = 0;
	if (fCsum) {
		mbuf_csum_request_flags_t req = 0;
		uint32_t val = 0;
		mbuf_get_csum_requested(m, &req, &val);
		if (req & (MBUF_CSUM_REQ_TCP | MBUF_CSUM_REQ_UDP | MBUF_CSUM_REQ_TCPIPV6 | MBUF_CSUM_REQ_UDPIPV6)) {
			cf = UMNET_DESC_CSUM;
			fTxCsum++;
		}
	}
	if (len > UMNET_SLOT_SIZE)
		fTxBig++;
	if (fZcTx && len > kTxCopyBreak && txGather(m, s, len)) {
		fTxd[s].flags |= cf;
		fTxM[s] = m;   /* freed by reclaimTx once the host has copied it */
		fTxSg++;
		__atomic_store_n(&t->prod, prod + 1, __ATOMIC_RELEASE);
		notify(UMNET_QUEUE_TX);
		return kIOReturnOutputSuccess;
	}
	if (len > UMNET_SLOT_SIZE || mbuf_copydata(m, 0, len, fTxb + (uint64_t)s * UMNET_SLOT_SIZE) != 0) {
		fTxDrops++;
		freePacket(m);
		return kIOReturnOutputDropped;
	}
	fTxd[s].len = (uint32_t)len;
	fTxd[s].flags = cf;
	fTxd[s].nseg = 0;
	fTxCopy++;
	__atomic_store_n(&t->prod, prod + 1, __ATOMIC_RELEASE);
	freePacket(m);
	notify(UMNET_QUEUE_TX);
	return kIOReturnOutputSuccess;
}
