# ReimsGraphics on xnu-um

[reims-vgpu](https://github.com/steelbrain/reims-vgpu) is an open-source virtual GPU for macOS guests: a device
library on the host that runs Metal's work on Vulkan (through metal2vulkan), a kext in the guest, and a Metal
bundle in the guest. This folder runs it in xnu-um's PCI slot ([docs/pci-slot.md](../../docs/pci-slot.md)), with
macOS 26 in the fast mode (and macOS 27 test guests, see Known limits):

| here | what |
|---|---|
| `device/` | `reims-shell`, the device program the slot starts: reims-vgpu's graphics device over vfio-user |
| `patches/lib/`, `patches/kext/` | our changes to reims-vgpu, one purpose each, over the commit in `pin.sh` |
| `build.sh`, `build-lib.sh`, `build-kext.sh`, `Dockerfile`, `pin.sh`, `headers.sha256` | the build |
| `tools/extract-bundle.py` | takes the Metal bundle out of upstream's prebuilt RgfxGate kext |

Nothing built is in this tree, and nothing of Apple's: the build fetches upstream and Apple's open-source headers
itself and checks each against a fixed commit or sha256.

## Licences

- `device/`, the build scripts and `tools/` are BSD-2-Clause-Patent, as the rest of this repository.
- The patches change reims-vgpu and carry its licence, GPL-2.0-or-later OR LGPL-3.0-or-later: its `LICENSE` and
  `LICENSES/` are beside them in `patches/`.
- `reims-shell` is linked with reims-vgpu's static library. The program you build is a separate process, not part
  of xnu-um, and as a whole it is under reims-vgpu's terms. If you pass it on, pass on what those terms ask for
  (with the LGPL: the means to relink it).
- The kext and the Metal bundle are reims-vgpu's, under its licence.

## Before the build

From [QUICKSTART.md](../../QUICKSTART.md), with `$WORK` and `$R` as there:

1. Section 2: the images `unixnu-linux`, `xnu-um-dev` (`docker/Dockerfile`) and `xnu-um-xnubuild`
   (`xnu/build/llvm/`).
2. Section 3: the kernel. Its build also exports XNU's headers to `xnu/out/x86_64/fakeroot`, which the kext build
   reads (or name another such folder with `FAKEROOT=`).
3. Sections 4 to 6: the host programs (`host/build/x86_64/fast/xnu-um` for the fast mode), the kexts UMPlatform,
   UMDisplay and UMHID, and the macOS 26 root with its `autologin` layer.
4. UMPCIBridge, the guest's side of the slot, built and published so that `GUI=1` loads it:

       tools/drun.sh -u $(id -u):$(id -g) -e HOME=/tmp -e OUT=/k/scratch/pcib -v "$WORK":/k -w "/k/${R##*/}" \
           xnu-um-xnubuild:latest drivers/UMPCIBridge/build.sh
       tools/kext-publish.sh "$WORK/scratch/pcib/UMPCIBridge.kext"

## The build

    contrib/reims/build.sh image
    XNU_UM_JOB_MB=6144 tools/bootslot.sh env BUILD="$WORK/scratch/reims-build" OUT="$WORK/scratch/reims-out" \
        contrib/reims/build.sh all

`build.sh` without arguments lists its steps and settings. `all` is `fetch lib device kext bundle`. Each step runs
in a container through `tools/drun.sh`; only `image` and `fetch` have network. The results:

| step | result |
|---|---|
| `fetch` | upstream at the pin, checked, exported and patched, the Apple headers, Rust and the crates, in `BUILD` |
| `lib` | reims-vgpu's static library and header (`cargo xtask dist`) in `BUILD/dist` |
| `device` | `OUT/device/reims-shell` |
| `kext` | `OUT/kext/ReimsGraphics.kext`, x86_64 |
| `bundle` | `OUT/guest/reims-graphics.bundle` |

- Upstream: `REIMS_SRC=DIR` takes a clean checkout of yours at the pin; without it `fetch` fetches the pin from
  GitHub over https. Either way the commit must be the pin and the tree clean.
- Apple's headers: `HEADERS=DIR` takes a folder with the files of `headers.sha256` at their places; without it
  `HEADERS_URL=ADDRESS` names the place `fetch` takes them from, as `ADDRESS/project/tag/path`. Each file's sha256 is checked.
- Link check of the kext: `KC=DIR KERNEL=FILE` (the macOS root's folder with `BootKernelExtensions.kc` and
  `SystemKernelExtensions.kc`, and `xnu/out/xnu-um.kernel`) links it as the guest will, with
  `host/build/x86_64/umld-kextlink`.

What the build takes, and at which version:

| part | version |
|---|---|
| reims-vgpu | commit `82ac423497362f693b935d07a740ce1fcd732121` (`pin.sh`) |
| metal2vulkan | commit `aed52cacd276d50425f59c27103260f88891e4c0`, as upstream's `Cargo.lock` names it |
| Rust | `nightly-2026-11-03`, as upstream's `rust-toolchain.toml` names it, installed by rustup-init (the current one, checked against its published sha256); the crates as `Cargo.lock` lists them, with their checksums |
| cargo-nextest | 0.9.151, release tarball with a fixed sha256, for the `test` step only |
| Debian packages | those of `xnu-um-dev` and of `Dockerfile` here: not fixed to a version |
| kext compiler and linker | `xnu-um-xnubuild`'s clang (`/opt/xnu-um-llvm/bin/clang-24`) and UniXNU's `ld`, `nm` and `otool` |
| Apple's headers | IOPCIFamily-726.100.6 and IOHIDFamily-2238.120.5 (`headers.sha256`) |

The kext is upstream's with `patches/kext`, built as its `guest/kext/Makefile` would with `LINK=plain AGDC=0 PAT=0
DOORBELL_PAGES=0`: an ordinary kext without upstream's Graft and RgfxGate, no rewrite of the guest's PAT, and no
doorbell pages. The build refuses a kext that imports AppleGraphicsDeviceControl, IOAcceleratorFamily2, RgfxGate or
Graft, or that holds a privileged instruction.

`AGDC=1` (off by default) builds the kext with upstream's device control, `RgfxDeviceControl`: an
AppleGraphicsDeviceControl, the class WindowServer's IOPresentment needs on the GPU before it builds a display pipe. It
is still a plain link: the loader binds the class's base in the System collection's
`com.apple.AppleGraphicsDeviceControl`, as it binds IOGraphicsFamily's, and the build then allows those imports and
checks that they are there. A display pipe
serves only WindowServer's Metal compositor, so `AGDC=1` brings nothing where WindowServer does not load the bundle;
there, with the accelerator registered, WindowServer may instead end itself over and over as it brings the display up.
It is the kext for a boot in which WindowServer loads the bundle ("The Metal bundle", below).

## The Metal bundle

Upstream commits its prebuilt x86_64 RgfxGate kext (`guest/prebuilt/RgfxGate.kext`); on a Mac, RgfxGate installs the
Metal bundle it carries. The `bundle` step checks that kext's executable against the sha256 upstream records in
`guest/prebuilt/set.toml`, then `tools/extract-bundle.py` writes the bundle out of it, byte for byte, as
`OUT/guest/reims-graphics.bundle`. Nothing of RgfxGate is loaded in the guest.

The bundle goes into the run's own writable layer, `$WORK/macos26/ovl/NAME/upper`, at `Library/GPUBundles`. Boot the
run once first (the launcher then records the layers the run is made on), stop it, copy the bundle in, and boot
again:

    mkdir -p "$WORK/macos26/ovl/reims1/upper/Library/GPUBundles"
    cp -a "$WORK/scratch/reims-out/guest/reims-graphics.bundle" "$WORK/macos26/ovl/reims1/upper/Library/GPUBundles/"

Its files belong to root in the guest ([docs/hostfs.md](../../docs/hostfs.md)). When `PCI_SLOT` is active,
`run-macos.sh` automatically extracts the bundle's CDHash and passes it to the kernel's static trust cache via
`um_trust_cdhash=` (override or add entries with `TRUST_BUNDLES=` or `TRUST_CDHASH=`; `TRUST_BUNDLES=none` disables it).
A boot where WindowServer loads the bundle takes the kext built with `AGDC=1`, whose device control gives WindowServer
its display pipe.

## The boot

macOS 26, fast mode, desktop, lavapipe (Mesa's software Vulkan driver of the guest's container):

    O="$WORK/scratch/reims-out"
    XNU_UM_JOB_MB=7168 tools/bootslot.sh env RUN=reims1 FAST=1 GUI=1 OSK=1 AUTOLOGIN=1 GLASS=1 VIEW=1 \
        KEXT_BUNDLES="$O/kext/ReimsGraphics.kext" KEXTS_ADD=com.apple.iokit.IOPCIFamily \
        PCI_SLOT="$O/device/reims-shell,proto=vfio-user,start_ms=30000,gpu=1,pic=1,arg=1280x800/30" \
        tools/run-macos.sh

- The device's cache is the run root's own folder `slot-cache`, beside its `upper/`, which the launcher makes with
  mode 0700 and gives the device as `cache=` (a `cache=` key of yours wins; `PCI_CACHE=0` gives none). The shell
  keeps Mesa's shader cache there, in `mesa/`, at most 1 GiB. With lavapipe that cache holds the machine code LLVM
  made for each shader, so every later boot of the same run root skips that compile for the shaders it kept, where
  the driver build and the CPU are the same. A new run root, or `OVL_FRESH=1`, starts with an empty one.

- `pic=1` shows the device's screen live in the viewer of `VIEW=1` or `VIEW=window`, with the mouse and keyboard
  ([docs/display.md](../../docs/display.md#a-gpu-devices-screen)). While the display shows the guest's scanout, the
  host reads it in place in the device's memory BAR; the device draws and copies nothing. A surface the guest
  presents is drawn straight into the slot's picture memory by the library (lib patch 0008; where it cannot use that
  memory, drawn into its own and copied, said once in the log), only when it changed, at most about 60 times a
  second and only while a viewer is connected. The device wakes the host at once for each. It asks what the display
  shows only when the library says it changed (lib patch 0009), with no timer. The cursor is its own plane. Without
  `pic=1` the viewers show nothing of the device.
- `FRAMES=1` (off by default; not yet tried in a desktop boot) sends each surface the guest presents to the viewer
  as soon as it is complete, and tells the library when the viewer showed it (lib patch 0007). A scanout the guest
  writes itself is still read at the host's vblank. With `VIEW=window` and `LAT=1` the launcher prints the
  `umview --window --lag X,Y` command that measures the picture's lag ([docs/display.md](../../docs/display.md)).
- `GLASS=1` keeps macOS's glass effects (blur, transparency), as a Mac with a GPU shows them. Without it the
  automatic login turns on "Reduce transparency", as for software drawing. It takes effect only on a fresh upper
  layer (a new `RUN`, or `OVL_FRESH=1`). WindowServer still composites in software here (above), so the effects are
  drawn by the CPU and are slow, whatever the device's Vulkan driver.
- `OUT` must lie below `$WORK`: the launcher takes kexts only from there, and `$WORK` is `/k` in the container,
  so a `cache=` of yours names its folder as `/k/...`.
- `arg=` is the device's one argument: the display mode, then `/S` for a picture of the screen every S seconds in
  `cache/display0.ppm`, then `+K=V` settings (`device/reims_shell.c` lists them). `+ram=1` (the device draws into
  an IOSurface's own guest pages) needs the slot's `guestram=1`, which lets the device read and write all of the
  guest's memory ([docs/pci-slot.md](../../docs/pci-slot.md)); `+nocache=1` is taken only with `+ram=1`. Use
  `+ram=1` with a software Vulkan driver (lavapipe) only: the library needs guest RAM never to be discarded while a
  GPU may hold imports of it, and xnu-um gives freed guest pages back to the host; that has not been tested with a
  real GPU's imports (udmabuf, pinned pages).
- `XNU_UM_JOB_MB=7168` is an estimate: the guest's container holds the guest, the device's 1 GiB region and the
  Vulkan driver.
- The device writes one line for the host devices it sees (render node, udmabuf, `/dev/dxg`). With no render node
  and no `/dev/dxg` it adds that only a software Vulkan driver can run, and starts: lavapipe needs none of them.

**Another Vulkan driver**, through the slot's `drv=` folder (read-only, nosuid, nodev; not a mount's root, not
writable by group or others): put the driver, its loader file (whose `library_path` points into the folder) and
any library it needs beyond the container's own (found through the driver's RUNPATH: the device's environment is
fixed) into a folder below `$WORK`, and name the loader file
with the device's `icd=` setting:

    PCI_SLOT="$O/device/reims-shell,proto=vfio-user,start_ms=30000,gpu=1,drv=/k/scratch/vkdrv/lvp,arg=1280x800/30+icd=/k/scratch/vkdrv/lvp/lvp_icd.json"

Except with `wsl=1` below, the guest's container has no GPU node (docs/pci-slot.md), so only a software driver runs
there; a driver for real hardware needs its render node in that container, which the launcher does not give.

**WSL2** (run by a user with a hardware GPU through dzn; not run by us): the slot's `wsl=1` key
([docs/pci-slot.md](../../docs/pci-slot.md#wsl2s-gpu)) gives the device `/dev/dxg`, `/usr/lib/wsl/lib` and
`/usr/lib/wsl/drivers`, for Mesa's dzn with `icd=` its loader file:

    PCI_SLOT="$O/device/reims-shell,proto=vfio-user,start_ms=30000,gpu=1,wsl=1,drv=/k/scratch/vkdrv/dzn,arg=1280x800/30+icd=/k/scratch/vkdrv/dzn/dzn_icd.json"

With `wsl=1` the launcher gives the container `/dev/dxg` and `/usr/lib/wsl`, and stops with one line when this host has
none. The driver runs with the container's C library, so build dzn in `xnu-um-dev` or against an equal or older one.
dzn must also meet the floor below.

## What the device needs of a Vulkan driver

The device refuses to start on a Vulkan device that lacks any item of metal2vulkan's floor (metal2vulkan-runtime's
`floor.rs` at the commit above); the library's log names the missing items. The whole list:

- **Version**: Vulkan 1.3.
- **Instance extension**: `VK_KHR_surface`.
- **Device extensions**: `VK_KHR_swapchain`, `VK_EXT_robustness2`, `VK_EXT_line_rasterization`.
- **Features** (66), by structure:
  - `VkPhysicalDeviceFeatures`: `shaderInt64`, `shaderSampledImageArrayDynamicIndexing`,
    `shaderStorageImageArrayDynamicIndexing`, `shaderStorageImageWriteWithoutFormat`,
    `shaderStorageImageExtendedFormats`, `samplerAnisotropy`, `shaderImageGatherExtended`, `shaderInt16`,
    `independentBlend`, `fragmentStoresAndAtomics`, `logicOp`, `fullDrawIndexUint32`, `imageCubeArray`,
    `depthBiasClamp`, `drawIndirectFirstInstance`, `depthClamp`, `shaderClipDistance`, `tessellationShader`,
    `shaderTessellationAndGeometryPointSize`, `multiViewport`, `largePoints`, `sampleRateShading`,
    `vertexPipelineStoresAndAtomics`, `occlusionQueryPrecise`
  - `VkPhysicalDeviceVulkan11Features`: `storageBuffer16BitAccess`, `multiview`, `shaderDrawParameters`
  - `VkPhysicalDeviceVulkan12Features`: `bufferDeviceAddress`, `runtimeDescriptorArray`,
    `descriptorBindingPartiallyBound`, `descriptorBindingUpdateUnusedWhilePending`,
    `descriptorBindingSampledImageUpdateAfterBind`, `descriptorBindingStorageImageUpdateAfterBind`,
    `shaderSampledImageArrayNonUniformIndexing`, `shaderStorageImageArrayNonUniformIndexing`,
    `descriptorBindingUniformTexelBufferUpdateAfterBind`, `descriptorBindingStorageTexelBufferUpdateAfterBind`,
    `shaderUniformTexelBufferArrayDynamicIndexing`, `shaderStorageTexelBufferArrayDynamicIndexing`,
    `shaderUniformTexelBufferArrayNonUniformIndexing`, `shaderStorageTexelBufferArrayNonUniformIndexing`,
    `samplerMirrorClampToEdge`, `shaderInt8`, `storageBuffer8BitAccess`, `scalarBlockLayout`,
    `uniformBufferStandardLayout`, `vulkanMemoryModel`, `vulkanMemoryModelDeviceScope`, `shaderOutputLayer`,
    `shaderOutputViewportIndex`, `shaderSubgroupExtendedTypes`, `timelineSemaphore`, `hostQueryReset`
  - `VkPhysicalDeviceVulkan13Features`: `subgroupSizeControl`, `computeFullSubgroups`, `robustImageAccess`,
    `shaderDemoteToHelperInvocation`, `shaderTerminateInvocation`, `shaderZeroInitializeWorkgroupMemory`,
    `synchronization2`, `maintenance4`, `dynamicRendering`, `pipelineCreationCacheControl`
  - `VkPhysicalDeviceRobustness2FeaturesEXT`: `nullDescriptor`, `robustImageAccess2`
  - `VkPhysicalDeviceLineRasterizationFeaturesEXT`: `bresenhamLines`
- **Portability features**, only on a device that lists `VK_KHR_portability_subset`: `imageViewFormatSwizzle`,
  `imageViewFormatReinterpretation`, `mutableComparisonSamplers`, `multisampleArrayImage`, `imageView2DOn3DImage`.
- **Limits** (at least):

  | limit | value |
  |---|---|
  | `maxPerStageDescriptorUpdateAfterBindSampledImages` | 196608 |
  | `maxDescriptorSetUpdateAfterBindSampledImages` | 196608 |
  | `maxPerStageDescriptorUpdateAfterBindStorageImages` | 196608 |
  | `maxDescriptorSetUpdateAfterBindStorageImages` | 196608 |
  | `maxPerStageDescriptorUpdateAfterBindSamplers` | 24000 |
  | `maxDescriptorSetUpdateAfterBindSamplers` | 24000 |
  | `maxSamplerAllocationCount` | 4000 |
  | `maxPerStageUpdateAfterBindResources` | 393216 + the device's `maxColorAttachments` |
  | `maxUpdateAfterBindDescriptorsInAllPools` | 417216 |
  | `maxComputeWorkGroupInvocations` | 1024 |
  | `maxComputeWorkGroupSize` | 1024, 1024, 64 |
  | `timestampComputeAndGraphics` | true |
  | `standardSampleLocations` | true |
  | `maxColorAttachments` | 8 |
  | `maxFragmentOutputAttachments` | 8 |

- **Queue**: a queue family with graphics and compute, with `timestampValidBits` of at least 36.
- **Memory types** that a buffer can use: `DEVICE_LOCAL`; `HOST_VISIBLE | HOST_CACHED` (host-coherent preferred);
  `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT`.
- **After the device is made**: `vkGetDescriptorSetLayoutSupport` must support the layouts of descriptor sets 0
  and 1.

Host-memory import (`VK_EXT_external_memory_host`) and dma-buf import are used where the driver has them and are
not required: without them the device copies.

## Upstream's tests, without a boot

    XNU_UM_JOB_MB=6144 tools/bootslot.sh env BUILD="$WORK/scratch/reims-build" contrib/reims/build.sh test

runs upstream's device tests (cargo-nextest, upstream's `ci` profile, the tests its default filter leaves out) on
lavapipe of the build image, which is `xnu-um-dev`'s. Another driver: `ICD=` its loader file, `DRV=` a host folder
with the driver (mounted read-only at the same path), and for a GPU `RENDER=/dev/dri/renderD<N>` (given to the test
container alone, with its group). On WSL2, `WSL=1` gives it `/dev/dxg` and `/usr/lib/wsl` instead, with
`LD_LIBRARY_PATH=/usr/lib/wsl/lib`. Run after `fetch`; the step has no network.

On lavapipe the step does what upstream's lavapipe job does: every device test but those in upstream's
`.github/lavapipe-expected-failures` must pass, and each of those, run alone, must fail. With `ICD=` it runs every
device test and reports what fails. Some tests need a recent host kernel: those of a thread's scheduling slice
(`sched_setattr`'s `sched_runtime` for an ordinary thread) need Linux 6.12 or later and read back 0 before it, and
the one of `PR_SET_MDWE` needs Linux 6.3 or later.

## Known limits

- x86_64 hosts only (the slot is x86_64 only): macOS 26 guests, and macOS 27 test guests, whose arm64 programs run
  through the translator ([docs/macos27.md](../../docs/macos27.md)). Run by us in the fast mode only; macOS 27 only
  with a software Vulkan driver.
- The launcher's container has no GPU node, except with `wsl=1`: in a boot elsewhere, only a software Vulkan driver
  runs.
- No Shared pool, no scanout BARs, no window of the library's own: the device is headless. Its screen reaches the
  viewers through the slot's `pic=1`: the scanout read in place in the memory BAR, a copy of each presented frame.
- The display's size is fixed by `arg=WxH` for the whole boot.
- Run by a user, not by us: a hardware GPU on WSL2 through Microsoft's Direct3D 12 driver (dzn).
- Not run by us: any hardware Vulkan driver in the slot outside WSL2, NVIDIA's driver, arm64 hosts.
