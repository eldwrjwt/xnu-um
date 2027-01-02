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

Off by default. `NET=1` gives the guest an Ethernet card `en0` behind a user-mode NAT (libslirp 4.5 or later, loaded
at run time).

| | |
|---|---|
| guest address | 10.0.2.15/24, gateway 10.0.2.2, DNS 10.0.2.3 |
| from outside | nothing can connect to the guest |
| blocked | loopback of the host, the link-local range 169.254.0.0/16, the cloud metadata address fd00:ec2::254, and what you add with `deny=` |
| MTU | 16384 by default, 1280 to 65520 |

With `NET=1` the container gets Docker's bridge network, and **the guest can reach every other address the host can
reach**, including your local network. `NET_OPTS` takes further options: `pcap=FILE`, `deny=CIDR[:CIDR]`, `mac=`,
`mtu=`, `ipv6=`, `slots=`, `csum=`.

The host copies each frame out of shared memory before it checks the address, so the guest cannot change it afterwards.
It also checks regularly that none of its sockets accepts connections, and logs `POLICY VIOLATION` if one does.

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
  (`xnu/machine/um/policy/um_crypto.c`, `um_aes.c`, `um_hash.c`): AES-ECB and AES-CBC, MD5, SHA-1, SHA-256, SHA-384,
  SHA-512, HMAC and random numbers. It is written to be correct, not fast and not safe against timing attacks. The
  kernel faults when it uses one of the missing ones:

| missing | used by |
|---|---|
| AES-XTS | swap: the first time the compressor writes to a swap file |
| AES-GCM, ChaCha20-Poly1305, DES, 3DES | IPsec; DES and 3DES also NFS with Kerberos |
| RSA, AES-CTR, PBKDF2, CoreCrypto's newer `crypto_digest` and `crypto_hmac` calls | nothing in this kernel; kernel extensions |

See [drivers/UMCoreCrypto/README.md](../drivers/UMCoreCrypto/README.md).
