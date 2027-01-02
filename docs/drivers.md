# Drivers

Our own drivers live in `drivers/`. Hardware drivers of a real Mac are not used. Apple's kexts that work without
hardware, such as AMFI, Sandbox, IOGraphicsFamily and IOHIDFamily, are read from the kernel collections of the guest's
own root at each boot.

| driver | what it does | form |
|---|---|---|
| UMHostFS | file system on a host folder, also the root | in the image, see [hostfs.md](hostfs.md) |
| UMDisplay, UMHID | screen, keyboard and mouse | kexts, see [display.md](display.md) |
| UMNet | network card | kext |
| UMSMC | hands the user's SMC key to Apple's kext | kext |
| UMPCIBridge | host bridge for the PCI slot of a device program, see [pci-slot.md](pci-slot.md) | kext |
| UMIOMFB | IOMobileFramebuffer display for arm64 WindowServers (macOS 27), see [iomfb.md](iomfb.md) | kext, in `drivers/UMDisplay/iomfb` |
| UMPlatform | answers `kernelmanagerd`, which waits 100 s for a kext that only real Macs have | kext |
| UMPthread | Apple's libpthread kernel part, built from source | in the image |
| UMStorageFamily | Apple's IOStorageFamily, built from source | in the image |
| UMCoreCrypto | starts Apple's corecrypto when its source is present | in the image, optional |
| UMBuiltinKexts | tells IOKit which bundle names the image itself provides | in the image |

UMPthread and UMStorageFamily are third-party code. Their `SOURCES.md` files say where each file comes from.

## Two forms

**In the image.** `link.sh` compiles every driver named in `UM_DRIVERS`. Files called `*_kext.c` are left out.

**As a kext.** `drivers/NAME/build*.sh` makes a bundle; `tools/kext-publish.sh` puts it in `build/kexts`, where the
launcher looks. The host links the bundle at boot against our kernel and Apple's families. A kext needs:

- `kext/Info.plist` with the bundle name, the executable, the `IOKitPersonalities`, and in `OSBundleLibraries` each
  family it builds on;
- a file `NAME_kext.c` with `KMOD_EXPLICIT_DECL`;
- the line `UM-COMPONENT: kext` in each source.

Check a bundle without a boot:

```
host/build/x86_64/umld-kextlink --kernel xnu/out/xnu-um.kernel --kext-dir DIR BUNDLE-ID
```

Never load the same driver in both forms: they register the same classes. Never change a published bundle in place:
running guests map it.

## What a driver may use

Besides Apple's kernel interfaces, a driver uses these symbols of the machine layer and no others. They are declared in
`xnu/machine/um/start/um_private.h`.

| symbol | meaning |
|---|---|
| `um_ops` | the table of host functions. Drivers use `dev_open(name, &info)`, `dev_notify(id, queue)` and `dev_close(id)`. |
| `um_irq_register(line, handler, refcon)` | sets the handler for the interrupt line that `dev_open` returned. It runs in interrupt context. |
| `um_irq_unregister(line)` | removes it. A handler that is running on another CPU may still finish, so keep its data. |
| `um_phystokv(pa)` | kernel address of a guest-physical address, for example of the device's shared memory |
| `um_bootfb_device(&info)` | the screen that the boot console already opened |
| `um_framedone_attach(id, shm)`, `um_framedone_viewer(on)`, `um_framedone_detach()` | the display driver alone: it tells the kernel whether somebody looks at the display, so that the kernel can say when a frame is drawn (`um_framedone`) |

A device is a name, one block of shared memory, one interrupt line and a few doorbells. Its layout is in
`include/um/dev_NAME.h`, which the kernel and the host side both include. The host side is in `host/dev/NAME` and
registers itself with `um_dev_register`. The host treats everything the guest writes there as untrusted: copy first,
then check, then use.

## Network

Off by default. `NET=1` gives the guest an Ethernet card `en0` behind a user-mode NAT, in both host modes. The NAT
(libslirp 4.5 or later, loaded at run time) runs in its own process, `xnu-um-net`, next to the host program; the host
program and the NAT exchange one Ethernet frame per packet over a socket pair.

| | |
|---|---|
| guest address | 10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3 |
| from outside | nothing can connect to the guest |
| blocked | the host's loopback and own addresses, 169.254.0.0/16, fd00:ec2::254 (metadata), multicast, `deny=` |
| with `lan=0` | also 10.0.0.0/8, 172.16.0.0/12, 192.168.0.0/16, 100.64.0.0/10, fc00::/7 |
| MTU | 16384 by default, 1280 to 65520 |

With `NET=1` the container gets Docker's bridge network, and **the guest can reach every other address the host can
reach**, including your local network and the container's gateway. `NET_OPTS=lan=0` refuses the private address
ranges of the table, also in their IPv4-mapped and NAT64 forms. It goes by address range, not by what is really on your
network: machines there with public addresses stay reachable, above all over IPv6, where a home or company network
usually gives every machine a global address. `deny=` takes IPv4 networks only; `ipv6=off` as well gives the guest no
IPv6 at all. DNS to 10.0.2.3 still works with `lan=0`, even with the nameserver in such a range. `NET_OPTS` takes
further options: `pcap=FILE`, `deny=CIDR[:CIDR]`, `mac=`, `mtu=`, `ipv6=`, `slots=`, `csum=`. The host reads its own
addresses once, at start: an address it gets later (a new DHCP lease, an IPv6 privacy address) stays reachable from the
guest.

The host copies each frame out of shared memory before it checks the address, so the guest cannot change it afterwards.
`xnu-um-net` checks again every address its sockets connect or send to, so a mistake inside the NAT cannot get around
the list; it never binds or listens. That second check is code inside `xnu-um-net`: code that took over the NAT
could make the system call itself, so it guards against mistakes in the NAT, not against an attacker inside it.
`xnu-um-net` runs with only the socket pair and its control socket as open files, in its own user, IPC and mount
namespaces (it keeps the host's network), and after start under Landlock and a seccomp filter: no files, no new
programs, IPv4 and IPv6 sockets only. It checks regularly that none of its sockets accepts connections, and logs
`POLICY VIOLATION` if one does. DNS to 10.0.2.3 is answered by `xnu-um-net` itself from the nameservers in
the host's `/etc/resolv.conf` (read at start), which may be on addresses the guest may not reach, such as 127.0.0.53.
If `xnu-um-net` ends, `en0` goes down, the host logs one line, and the guest goes on without network.

## SMC

macOS decrypts a few of its own programs (among them the Dock and the Finder) with a key that Apple's `DontStealMacOSX`
kext asks the SMC for. xnu-um does not contain that key. With `OSK=1` the host reads it from the user's own file
(`XNU_UM_OSK_FILE`), keeps it on a locked page and answers only the kernel's request. No guest program can ask the
driver for it. The host stops with exit code 2 if the file cannot be used.

Rules for everyone who works here: never print the file, never copy it, never put it in a log or a commit.

## corecrypto

XNU needs Apple's corecrypto for hashes, ciphers and signatures. Apple publishes the source under an internal-use
licence: 90 days, and you may not pass it on. Therefore:

- The source is not in this repo. `CORECRYPTO_SRC` names your own copy.
- `UM_CORECRYPTO=auto` (default) links it when it is there. **Do not pass on such a kernel image.**
- `UM_CORECRYPTO=0 xnu/build/build.sh link` builds without it. Then our own small set is used
  (`xnu/machine/um/policy/um_crypto.c`, `um_aes.c`, `um_hash.c`): AES in ECB, CBC and XTS mode, MD5, SHA-1, SHA-256,
  SHA-384, SHA-512, HMAC and random numbers. It is written to be correct, not fast and not safe against timing attacks. The
  kernel faults when it uses one of the missing ones:

| missing | used by |
|---|---|
| AES-GCM, ChaCha20-Poly1305, DES, 3DES | IPsec; DES and 3DES also NFS with Kerberos |
| RSA, AES-CTR, PBKDF2, CoreCrypto's newer `crypto_digest` and `crypto_hmac` calls | nothing in this kernel; kernel extensions |

See [drivers/UMCoreCrypto/README.md](../drivers/UMCoreCrypto/README.md).
