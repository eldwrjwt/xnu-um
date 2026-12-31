#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 xnu-um contributors.
#
# mkroot.sh: build a hostfs root export of macOS 26 (Intel) from Apple's public full installer.
#
#   tools/macos-root/mkroot.sh [STEP...]       (default: all steps, each skipped once its stamp exists)
#
# Steps: image catalog download pkg dmg zip system cryptex apfs mtree verify import   (the default set)
#        linkcheck [root|run/NAME]: hard-link metadata vs the payload (also run by import and layout)
#        layout   writable run root $M/run/$RUN for tools/run-macos.sh (RUN=default, DYLD=symlink|copy, FRESH=1 moves the old one aside)
#        layer    P-MR4 overlay layer for tools/run-macos.sh OVL=<name>: no clone at all. Includes mount_hostfs, built
#                 from the live tree (GPU_BUNDLE=1 also puts UMMetal.bundle here: then the login window's SecurityAgent
#                 loads it and loginwindow restarts every ~10 s; the autologin step ships it instead). Versioned: each build goes
#                 into a new $M/layer/$LAYER-<stamp> (LAYER=xnu-um), then the symlink $M/layer/$LAYER is switched to
#                 it (`ln -sfn` on a temp name, then `mv -T`: one rename(2)); LAYER_SWITCH=0 builds only.
#                 run-macos.sh resolves the symlink once at boot start and pins it in $M/ovl/NAME/lowers, so running
#                 and pinned overlays keep their version. Old versions are never deleted (layerv.py list shows pins)
#        switch   LAYER=NAME [xnu-um] TO=NAME-<stamp>: point $M/layer/NAME at an existing version (switch or roll back)
#        layermigrate  one-time: a pre-versioning $M/layer/xnu-um directory -> xnu-um-<stamp> + symlink, and
#                 the uppers in $M/ovl/*/lowers re-pinned to it (tools/macos-root/layerv.py)
#        warm     P-MR5: boot one fresh overlay run (OVL=$WARM_FROM [warm-build]; the CMD waits up to $WARM_SECS [600]
#                 for root's saved LaunchServices database, then $WARM_SETTLE [90] s; KERNEL,
#                 HOSTBIN as for run-macos.sh) through tools/bootslot.sh on the xnu-um layer version current at
#                 start, freeze its upper as $M/layer/warm-<stamp> (+ warm-<stamp>.base: that xnu-um version, which
#                 run-macos.sh then pairs it with) and switch $M/layer/warm to it the same way: later fresh runs
#                 start with macOS's first-boot work done. WARM_USER [1]: also uid 501's LaunchServices database
#                 (if the layer has guiuser.py's user). Calls bootslot itself: do not run it under bootslot.
#        autologin  the AUTOLOGIN=1 layer (tools/macos-root/autologin.py) on the current warm stack: $M/layer/
#                 autologin-<stamp> = guiuser.py's user with an empty password (dslocal ShadowHash) + macOS's own
#                 auto-login state (autoLoginUser, /etc/kcpassword), written by stock `sysadminctl -autologin set` in
#                 one GUI=1 OSK=1 build boot (OVL=$AL_FROM [autologin-build]; needs the OSK key file; sysadminctl runs from a
#                 LoginWindow-session agent in that run only, as it needs the login window's SessionAgent) and checked with
#                 stock `dscl . -authonly`; the user's wallpaper store set to a still picture (AL_WALLPAPER [Solid Colors/Electric Blue.png],
#                 a file in /System/Library/Desktop Pictures; the 26 MB HEICs miss WallpaperAgent's ~30 s limit here;
#                 AL_GPU_BUNDLE [1]: UMMetal.bundle in this layer (desktops only; AL_GPU_BUNDLE_SRC=a built bundle),
#                 paired in autologin-<stamp>.gpu with AL_GPU_METALD="FILE:LABEL ..." + autologin-<stamp>-nogpu (whiteout);
#                 its wire version (`umtl`) from Info.plist UMTLWireVersion, else AL_GPU_UMTL=X.Y (older bundles);
#                 AL_WEBKIT_SEED [1]: WebKit CompiledSandbox caches from a Safari seed boot (perf P-PERF18);
#                 AL_REDUCE_TRANSPARENCY [1]: the user's Accessibility "Reduce transparency" on (+ autologin-<stamp>-glass,
#                 the whiteout run-macos.sh GLASS=1 mounts to boot with the default glass);
#                 AL_PERF [1]: perf's guest tools (tests/bench, as tools/bench/bench.sh installs) in /Library/xnu-um/perf;
#                 AL_ICON_SEED [1]: iconservices' icon store + the user's icon caches from the same seed boot
#                 (a Finder pass over the app folders; metal agent: 0.4-0.7 s isa CPU per new icon record);
#                 AL_USER_SEED [1]: the seed run's user state after the first-login wave (autologin.py userseed;
#                 secrets, security policy, identity / per-device and per-run state left out: autologin-<stamp>.excluded.txt);
#                 AL_AGENTS [1]: the GPU agent's umclipd + umresize LaunchAgents and the agentkick daemon (sha256-pinned list, AL_AGENTS_DIR); empty: macOS's default aerial); + autologin-<stamp>.base (the warm and xnu-um versions it is made on,
#                 which run-macos.sh requires), then $M/layer/autologin is switched to it (LAYER_SWITCH=0: not).
#                 Calls bootslot itself.
#        lean     the LEAN=1 layer (P-PERF12; tools/macos-root/mklean.py): overlayfs whiteouts that hide the paths of
#                 tools/macos-root/lean-hide.txt, plus the empty cookie files of lean-empty.txt (third-party kexts, dexts for hardware the VM lacks) on the current
#                 warm stack: $M/layer/lean-<stamp> + lean-<stamp>.base (its warm and xnu-um versions), then
#                 $M/layer/lean is switched to it. No boot. Rerun it after the warm step
#        clean    list the re-derivable intermediates and print the standalone rm commands that remove them
# Env:   M    work dir OUTSIDE any repo (default $WORK/macos26)
#        PROD product id (default 140-93587 = macOS 26.6.2 25G83), URL its swcdn directory
#        J    parallel jobs (default 16)
# Apple data only ever lands under $M; nothing here executes an Apple binary: every step parses files
# with the scripts next to this one (or 7z / cctools otool), inside docker as the calling user.
# Memory (AGENTS.md): every container is capped at XNU_UM_JOB_MB [2500] MiB; run heavy steps (system, apfs, verify,
# import) through tools/bootslot.sh with XNU_UM_JOB_MB set, e.g. XNU_UM_JOB_MB=4000 tools/bootslot.sh mkroot.sh import.
# Network: plain HTTPS GETs to $CATALOG and $URL only (catalog + download steps).
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
M=${M:-$WORK/macos26}
PROD=${PROD:-140-93587}
URL=${URL:-}
CATALOG=${CATALOG:-}
ZIP="Shared Support/com_apple_MobileAsset_MacSoftwareUpdate/60533a8ae8e47c23593a6965d64c1f00a6396cfe.zip"
J=${J:-16}
T=/k/xnu-um/tools/macos-root
# MKROOT_BOOTARGS [um_flush_defer=0]: boot-args for every boot of the warm and autologin steps, passed to run-macos.sh
# and logged in the layer's .base (line 2, "# boot-args: ..."; readers use line 1) and at the top of each .cmd file
# (a comment: mkcmd.py drops it). um_flush_defer=0 because kernels until 27 Dec could lose writes made through shared
# mappings with the deferred unmap send (run-macos.sh header). MKROOT_BOOTARGS= (empty): the launcher's defaults only
MKBA=${MKROOT_BOOTARGS-um_flush_defer=0}
bline() { printf '# boot-args: %s\n' "${MKBA:-(none: run-macos.sh defaults)}"; }
# LAYER_SWITCH=0 for warm and lean too: a run `warm lean autologin` builds the three without moving any pointer; lean
# and autologin are made on the warm this run built (BUILT_WARM; WARM_VERSION= names another), and the autologin build
# boots use the lean this run built (BUILT_LEAN; LEAN_VERSION= names another). Switch later with mkroot.sh switch
BUILT_WARM= BUILT_LEAN=
# The boots pass OVL= after tools/bootslot.sh (env OVL=...): bootslot.sh (27 Dec) has its own variable OVL (overflow
# slots), which replaced an OVL set before it and named the overlay "1 0"
mkdir -p "$M" "$M/.stamps"

CAP="--memory=${XNU_UM_JOB_MB:-2500}m --memory-swap=${XNU_UM_JOB_MB:-2500}m"   # AGENTS.md "Memory"
NDK=0
dk() {  # run a shell command in the rootfs image; /k = parent of $R and $M (both live under it)
	# tools/drun.sh (28 Dec): masks /k/osk.txt, adds --network none and a cpuset (bootslot's, or the general cpus)
	NDK=$((NDK + 1))
	"$R/tools/drun.sh" $CAP --name "xnu-um-rootfs-$$-$NDK" -u "$(id -u):$(id -g)" -e PYTHONDONTWRITEBYTECODE=1 \
	    -v "$(dirname "$R")":/k -v "$M":/m xnu-um-rootfs sh -c "$1"
}
dknet() {  # dknet DIR CMD: the catalog / download steps, the only ones with network (HTTPS GETs, header). Mounts
	# only $M/DIR (at /m/DIR) and this folder read-only (at $T), nothing above the download folder
	NDK=$((NDK + 1))
	"$R/tools/drun.sh" $CAP --network=bridge --name "xnu-um-rootfs-$$-$NDK" -u "$(id -u):$(id -g)" \
	    -e PYTHONDONTWRITEBYTECODE=1 -v "$M/$1":"/m/$1" -v "$R/tools/macos-root":"$T":ro xnu-um-rootfs sh -c "$2"
}
fresh() {  # each download / extraction goes to a new, empty directory
	if [ -e "$M/$1" ] && [ -n "$(ls -A "$M/$1")" ]; then
		echo "mkroot: $M/$1 exists and is not empty (remove it or its stamp handling)"; exit 1
	fi
	mkdir -p "$M/$1"
}
step() { [ -e "$M/.stamps/$1" ] && { echo "mkroot: $1 done (stamp)"; return 1; }; echo "mkroot: == $1"; return 0; }
done_() { touch "$M/.stamps/$1"; }

s_image() {
	step image || return 0
	docker build -q -t xnu-um-rootfs -f "$R/tools/macos-root/Dockerfile" "$R/tools/macos-root"; done_ image
}
s_catalog() {
	step catalog || return 0; fresh catalog
	dknet catalog "cd /m/catalog && curl -sS -f -o sucatalog.gz '$CATALOG' && mkdir dist &&
	    python3 -I $T/sucatalog.py sucatalog.gz --fetch-dist dist --json installers.json"
	done_ catalog
}
s_download() {
	step download || return 0; fresh dl
	dknet dl "cd /m/dl && for f in InstallAssistant.pkg.integrityDataV1 InstallAssistant.pkm InstallInfo.plist \
	      com_apple_MobileAsset_MacSoftwareUpdate.plist; do curl -sS -f -O '$URL'/\$f || exit 1; done &&
	    for i in 1 2 3 4 5 6; do curl -sS -f -C - --retry 5 -O '$URL'/InstallAssistant.pkg && break; sleep 10; done &&
	    python3 -I $T/verify_chunklist.py InstallAssistant.pkg InstallAssistant.pkg.integrityDataV1 &&
	    sha256sum InstallAssistant.pkg"
	done_ download
}
s_pkg() {
	step pkg || return 0; fresh pkg
	dk "for m in SharedSupport.dmg PackageInfo Scripts; do
	      python3 -I $T/xarx.py /m/dl/InstallAssistant.pkg extract \$m /m/pkg/\$m || exit 1; done"
	done_ pkg
}
s_dmg() {
	step dmg || return 0; fresh dmg
	dk "cd /m/dmg && 7z x -y /m/pkg/SharedSupport.dmg '$ZIP' \
	      'Shared Support/com_apple_MobileAsset_MacSoftwareUpdate/com_apple_MobileAsset_MacSoftwareUpdate.xml' \
	      'Shared Support/InstallInfo.plist' > 7z.log && sha256sum '$ZIP'"
	done_ dmg
}
s_zip() {  # arm64e-only members are skipped
	step zip || return 0; fresh zip
	dk "cd /m/zip && 7z x -y '/m/dmg/$ZIP' '-x!AssetData/payloadv2/image_patches/cryptex-system-arm64e' \
	      '-x!AssetData/payloadv2/basesystem_patches/arm64eBaseSystem.dmg*' \
	      '-x!AssetData/usr/standalone/update/ramdisk/arm64eSURamDisk.dmg' > 7z.log || grep -q 'Sub items Errors: 1' 7z.log"
	done_ zip
}
s_system() {
	step system || return 0; fresh stage
	dk "python3 -I $T/payload2stage.py /m/zip/AssetData/payloadv2 /m/stage/root /m/stage/system.mtree -j $J"
	done_ system
}
s_cryptex() {
	step cryptex || return 0; fresh cryptex
	dk "cd /m/cryptex && python3 -I $T/ridiff.py /m/zip/AssetData/payloadv2/image_patches/cryptex-app app &&
	    python3 -I $T/ridiff.py /m/zip/AssetData/payloadv2/image_patches/cryptex-system-x86_64 os-x86_64"
	done_ cryptex
}
s_apfs() {
	step apfs || return 0
	dk "cd /m && python3 -I $T/apfsx.py cryptex/os-x86_64/image.apfs stage/root stage/cryptex-os.mtree \
	      --forks cryptex/os-x86_64 --prefix System/Volumes/Preboot/Cryptexes/OS &&
	    python3 -I $T/apfsx.py cryptex/app/image.apfs stage/root stage/cryptex-app.mtree \
	      --forks cryptex/app --prefix System/Volumes/Preboot/Cryptexes/App"
	done_ apfs
}
s_mtree() {  # system + cryptexes, plus the Data-volume template re-rooted at ./ (merged by --data)
	step mtree || return 0
	dk "cd /m/stage && python3 -I -c '
out = open(\"all.mtree\", \"w\"); out.write(\"#mtree\\n\")
for f in (\"system.mtree\", \"cryptex-os.mtree\", \"cryptex-app.mtree\"):
    for l in open(f, encoding=\"utf-8\", errors=\"surrogateescape\"):
        if not l.startswith(\"#\"): out.write(l)
P = \"./System/Library/Templates/Data/\"
for l in open(\"system.mtree\", encoding=\"utf-8\", errors=\"surrogateescape\"):
    if l.startswith(P): out.write(\"./\" + l[len(P):])
'"
	done_ mtree
}
s_verify() {  # CodeDirectory page hashes of every signed Mach-O and dyld cache: proves bit-exact data
	step verify || return 0
	dk "cd /m/stage/root && python3 -I $T/verify_codesign.py -j $J . > /m/stage/verify.log; r=\$?; tail -1 /m/stage/verify.log; exit \$r"
	done_ verify
}
s_import() {
	step import || return 0
	[ -e "$M/root" ] && { echo "mkroot: $M/root exists"; exit 1; }
	dk "cd /m && python3 -I /k/xnu-um/tools/hostfs-import --mtree stage/all.mtree \
	      --data stage/root/System/Library/Templates/Data --case-check warn -k stage/root root.new > stage/import.log 2>&1;
	    r=\$?; tail -1 stage/import.log; exit \$r"
	mv "$M/root.new" "$M/root"; done_ import
	s_linkcheck root
}
s_linkcheck() {  # Darwin metadata of every hard-linked inode == the payload's (fixup.manifest) / all.mtree's
	# hostfs keeps one user.xnu-um.meta per inode; a wrong record makes every name of it wrong (e.g. 0644 /usr/bin/id)
	local t=${1:-root}
	[ -e "$M/zip/AssetData/payloadv2/fixup.manifest" ] ||
	    { echo "mkroot: linkcheck skipped: no $M/zip/AssetData/payloadv2/fixup.manifest (zip step)"; return 0; }
	dk "python3 -I -B $T/linkmeta.py /m/zip/AssetData/payloadv2 --root /m/$t --ref-mtree /m/stage/all.mtree \
	      > /tmp/linkmeta.log 2>&1; r=\$?; tail -1 /tmp/linkmeta.log; exit \$r"
}
s_layout() {  # writable run root for tools/run-macos.sh: reflink clone of root/ + System/Library/dyld + hostfs.fs
	# not stamped: cheap to re-apply; FRESH=1 re-clones from root/ (the old run root is moved aside, not deleted)
	[ -e "$M/root/sbin/launchd" ] || { echo "mkroot: no $M/root; run the import step first"; exit 1; }
	mkdir -p "$M/run" "$M/build"
	"$R/tools/drun.sh" $CAP --name "xnu-um-rootfs-$$-mh" -u "$(id -u):$(id -g)" -v "$(dirname "$R")":/k -v "$M":/m xnu-um-dev:latest \
	    /k/xnu-um/drivers/UMHostFS/tools/mount_hostfs/build.sh /m/build/mount_hostfs
	dk "python3 -I -B $T/mklayout.py /m/root /m/run/${RUN:-default} --dyld ${DYLD:-symlink} ${FRESH:+--fresh} \
	      --mount-hostfs /m/build/mount_hostfs/mount_hostfs \
	      --info-plist /k/xnu-um/drivers/UMHostFS/tools/mount_hostfs/Info.plist"
	s_linkcheck "run/${RUN:-default}"
}
vswap() {  # versioned layers: point $M/layer/$1 at $2 (a name in $M/layer) with one rename(2); running overlays keep
	# the directory they mounted (run-macos.sh pins each upper's resolved lower paths in $M/ovl/NAME/lowers)
	[ -d "$M/layer/$2" ] || { echo "mkroot: vswap: no $M/layer/$2"; exit 1; }
	ln -sfn "$2" "$M/layer/.$1.xnu-um-new.$$" && mv -T "$M/layer/.$1.xnu-um-new.$$" "$M/layer/$1" &&
		echo "mkroot: $M/layer/$1 -> $(readlink "$M/layer/$1")"
}
vcheck() {  # $M/layer/$1 must be a symlink (or absent): a pre-versioning directory is converted by layerv.py migrate
	if [ -e "$M/layer/$1" ] && [ ! -L "$M/layer/$1" ]; then
		echo "mkroot: $M/layer/$1 is a directory (made before versioned layers); convert it first:"
		echo "  tools/macos-root/mkroot.sh layermigrate"; exit 1
	fi
}
s_layer() {  # P-MR4: the xnu-um additions as a thin overlayfs layer over root/, for run-macos.sh OVL=. Versioned: built
	# into a new $M/layer/$LAYER-<stamp> (LAYER=xnu-um), then $M/layer/$LAYER is switched to it (vswap)
	local name=${LAYER:-xnu-um} v
	case "$name" in */*|.*|"") echo "mkroot: LAYER must be a plain name"; exit 1 ;; esac
	[ -e "$M/root/sbin/launchd" ] || { echo "mkroot: no $M/root; run the import step first"; exit 1; }
	vcheck "$name"
	v=$name-$(date +%Y%m%d-%H%M%S)
	[ -e "$M/layer/$v" ] && { echo "mkroot: $M/layer/$v exists"; exit 1; }
	mkdir -p "$M/build"
	"$R/tools/drun.sh" $CAP --name "xnu-um-rootfs-$$-mh" -u "$(id -u):$(id -g)" -v "$(dirname "$R")":/k -v "$M":/m xnu-um-dev:latest \
	    /k/xnu-um/drivers/UMHostFS/tools/mount_hostfs/build.sh /m/build/mount_hostfs
	# UMMetal.bundle (metal agent's drivers/UMMetal/build.sh): only with GPU_BUNDLE=1. In this layer every GUI boot has
	# it, and SecurityAgent's login UI loads it, after which loginwindow restarts every ~10 s and never shows the login
	# window (24 Dec, host-verified). Desktops get it from the autologin layer (AL_GPU_BUNDLE)
	local gb=
	if [ "${GPU_BUNDLE:-0}" = 1 ]; then
		"$R/tools/drun.sh" $CAP --network=none --name "xnu-um-rootfs-$$-mtl" -u "$(id -u):$(id -g)" -v "$(dirname "$R")":/k \
		    -v "$M":/m -w /k/xnu-um -e OUT=/m/build/ummetal xnu-um-dev:latest drivers/UMMetal/build.sh
		gb="--gpu-bundle /m/build/ummetal/UMMetal.bundle"
	fi
	dk "python3 -I -B $T/mklayer.py /m/root /m/layer/$v --mount-hostfs /m/build/mount_hostfs/mount_hostfs \
	      --info-plist /k/xnu-um/drivers/UMHostFS/tools/mount_hostfs/Info.plist $gb"
	# host pin (run-macos.sh HOST_PIN): the shared metald the bundle is built for, by sha256, in $v.host
	if [ -n "$gb" ] && [ -f "$R/host/build/x86_64/xnu-um-metald" ]; then
		printf '%s\n' "# host files this layer was built against (run-macos.sh HOST_PIN); mkroot.sh layer $(date +%F' '%H:%M)" \
		    "xnu-um-metald $(sha256sum "$R/host/build/x86_64/xnu-um-metald" | cut -d' ' -f1) shared host" > "$M/layer/$v.host.new" &&
			mv "$M/layer/$v.host.new" "$M/layer/$v.host"
	fi
	if [ "${LAYER_SWITCH:-1}" = 1 ]; then vswap "$name" "$v"; else echo "mkroot: built $M/layer/$v"; echo "mkroot: pointer unchanged (LAYER_SWITCH=0): $M/layer/$name -> $(readlink "$M/layer/$name")"; fi
}
s_switch() {  # point $M/layer/$LAYER [xnu-um] at the existing version $TO (e.g. a LAYER_SWITCH=0 build, or an older
	# one to roll back to); the same one-rename swap as the layer step. Running and pinned overlays keep theirs
	local name=${LAYER:-xnu-um}
	case "$name" in */*|.*|"") echo "mkroot: LAYER must be a plain name"; exit 1 ;; esac
	case "${TO:-}" in "$name"-*) ;; *) echo "mkroot: switch: set TO=$name-<stamp> (a directory in $M/layer)"; exit 1 ;; esac
	case "$TO" in */*) echo "mkroot: TO must be a plain name"; exit 1 ;; esac
	vcheck "$name"
	vswap "$name" "$TO"
}
s_layermigrate() {  # one-time: rename a pre-versioning $M/layer/xnu-um directory to xnu-um-<stamp> + symlink, re-pin uppers
	[ -L "$M/layer/xnu-um" ] && { echo "mkroot: $M/layer/xnu-um is already versioned"; return 0; }
	dk "python3 -I -B $T/layerv.py migrate /k${M#"$(dirname "$R")"} xnu-um"
}
s_warm() {  # P-MR5: freeze one booted fresh run's upper as the shared warm layer (tools/macos-root/mkwarm.py)
	local n=${WARM_FROM:-warm-build} st base wu wc
	st=$(date +%Y%m%d-%H%M%S)
	[ -e "$M/layer/xnu-um/Library/Filesystems/hostfs.fs" ] || { echo "mkroot: no $M/layer/xnu-um; run the layer step first"; exit 1; }
	vcheck xnu-um; vcheck warm
	[ -e "$M/layer/warm-$st" ] && { echo "mkroot: $M/layer/warm-$st exists"; exit 1; }
	# the xnu-um version this warm layer is made on, resolved once: a `mkroot.sh layer` during the boot changes nothing
	base=$(readlink "$M/layer/xnu-um"); case "$base" in */*|"") echo "mkroot: $M/layer/xnu-um -> '$base': not a name in $M/layer"; exit 1 ;; esac
	# WARM_USER [1 if the layer has guiuser.py's `user`]: also seed uid 501's own LaunchServices database (a user-domain
	# lsd, started through launchctl asuser like a login's), the largest first-login cost of a future GUI session
	wu=0; [ -e "$M/layer/$base/private/var/db/dslocal/nodes/Default/users/user.plist" ] && wu=${WARM_USER:-1}
	echo "mkroot: warm-up boot on layer $base (uid 501 LaunchServices: $([ "$wu" = 1 ] && echo yes || echo no))"
	mkdir -p "$M/build"
	# the warm-up boot runs on layer:root only (OVL_WARM=0) and must end with a clean shutdown (END marker)
	# lsd/coreservicesd seed the LaunchServices database for ~3.5 min after boot (about 90 CPU-s) and only then save
	# it ($(getconf DARWIN_USER_DIR)com.apple.LaunchServices.dv/com.apple.LaunchServices-<build>-v2.csstore): the
	# boot waits for the saved store (at most WARM_SECS), then WARM_SETTLE s for its follow-up saves. One { } block:
	# mkcmd.py runs each top-level command in its own sh, so variables do not carry over between commands.
	# uid 501's store is seeded in parallel by its own lsd (lsregister -dump connects to it), with the same wait
	wc=$M/build/warm-$st.cmd
	bline > "$wc"
	sed -e "s/@SECS@/${WARM_SECS:-600}/g" -e "s/@SETTLE@/${WARM_SETTLE:-90}/g" -e "s/@WU@/$wu/g" >> "$wc" <<'EOF'
{ UP=
if [ @WU@ = 1 ]; then
	/bin/launchctl asuser 501 /usr/bin/sudo -u user -H /bin/sh -c 'D=$(/usr/bin/getconf DARWIN_USER_DIR)com.apple.LaunchServices.dv; /System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/Versions/A/Support/lsregister -dump >/dev/null 2>&1 & i=0; while [ $i -lt @SECS@ ] && ! ls $D/com.apple.LaunchServices-*-v2.csstore >/dev/null 2>&1; do sleep 10; i=$((i+10)); done; echo "warm: uid 501 LaunchServices store after ~$i s of waiting"; ls -la $D' >/tmp/warm-user.out 2>&1 &
	UP=$!
fi
D=$(getconf DARWIN_USER_DIR)com.apple.LaunchServices.dv; i=0
while [ $i -lt @SECS@ ] && ! ls $D/com.apple.LaunchServices-*-v2.csstore >/dev/null 2>&1; do sleep 10; i=$((i+10)); done
echo "warm: LaunchServices store after ~$i s of waiting"
[ -n "$UP" ] && { wait $UP; cat /tmp/warm-user.out; }
sleep @SETTLE@; ls -la $D; }
EOF
	(cd "$R" && OVL_LAYER=$M/layer/$base OVL_WARM=0 OVL=$n OVL_FRESH=1 TMO=${WARM_TMO:-900} CMD_TIMEOUT=0 CMD="$(cat "$wc")" \
	    tools/bootslot.sh env OVL="$n" tools/run-macos.sh --log "$M/build/warm-$st.log" $MKBA) ||
		{ echo "mkroot: warm-up boot failed (log $M/build/warm-$st.log); nothing frozen"; exit 1; }
	ls "$M/ovl/$n/upper/private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/0/com.apple.LaunchServices.dv/"com.apple.LaunchServices-*-v2.csstore >/dev/null 2>&1 ||
		{ echo "mkroot: the warm-up boot saved no LaunchServices database (log $M/build/warm-$st.log); raise WARM_SECS"; exit 1; }
	if [ "$wu" = 1 ] && ! ls "$M/ovl/$n/upper/private/var/folders/"*/*/0/com.apple.LaunchServices.dv/com.apple.LaunchServices-*-v2.csstore 2>/dev/null |
	    grep -v -q /zz/zyxvpxvq6csfxvn_n0000000000000/; then
		echo "mkroot: the warm-up boot saved no LaunchServices database for uid 501 (log $M/build/warm-$st.log);" \
		    "raise WARM_SECS or use WARM_USER=0"; exit 1
	fi
	dk "python3 -I -B $T/mkwarm.py /m/ovl/$n/upper /m/layer/warm-$st"
	{ printf '%s\n' "$base"; bline; } > "$M/layer/warm-$st.base.xnu-um-new" && mv "$M/layer/warm-$st.base.xnu-um-new" "$M/layer/warm-$st.base"
	BUILT_WARM=warm-$st   # lean and autologin later in this run are made on it
	if [ "${LAYER_SWITCH:-1}" = 1 ]; then vswap warm "warm-$st"; else echo "mkroot: built $M/layer/warm-$st"; echo "mkroot: pointer unchanged (LAYER_SWITCH=0): $M/layer/warm -> $(readlink "$M/layer/warm")"; fi
}
s_autologin() {  # the AUTOLOGIN=1 layer: an empty password for `user` + macOS's own auto-login (autologin.py)
	local n=${AL_FROM:-autologin-build} st v warm base wc
	vcheck xnu-um; vcheck warm; vcheck autologin
	# the warm version (and the xnu-um version under it) this layer is made on, resolved once
	# WARM_VERSION=warm-<stamp>, else the one an earlier step of this run built (LAYER_SWITCH=0), else $M/layer/warm
	warm=${WARM_VERSION:-${BUILT_WARM:-$(readlink "$M/layer/warm")}}; case "$warm" in warm-*) ;; *) echo "mkroot: $M/layer/warm -> '$warm': run the warm step first"; exit 1 ;; esac
	[ -f "$M/layer/$warm.base" ] || { echo "mkroot: $M/layer/$warm.base missing: rebuild the warm layer"; exit 1; }
	base=$(sed -n 1p "$M/layer/$warm.base"); case "$base" in xnu-um-*) ;; *) echo "mkroot: $M/layer/$warm.base: '$base'"; exit 1 ;; esac
	[ -e "$M/layer/$base/private/var/db/dslocal/nodes/Default/users/user.plist" ] ||
		{ echo "mkroot: layer $base has no guiuser.py user; rebuild it with GUI_USER=1"; exit 1; }
	st=$(date +%Y%m%d-%H%M%S); v=autologin-$st
	[ -e "$M/layer/$v" ] && { echo "mkroot: $M/layer/$v exists"; exit 1; }
	mkdir -p "$M/layer/$v" "$M/build"
	{ printf '%s\n' "$warm $base"; bline; } > "$M/layer/$v.base.xnu-um-new" && mv "$M/layer/$v.base.xnu-um-new" "$M/layer/$v.base"
	dk "python3 -I -B $T/autologin.py record /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
	# AL_WALLPAPER [Solid Colors/Electric Blue.png]: the user's desktop picture, a stock still image instead of the aerial
	# video. A 128x128 PNG: the image extension decodes the 26 MB HEICs through VideoToolbox (UMMetal refuses its
	# VTMTSComputeFunction1x1, -45 TgLength) for longer than WallpaperAgent's ~30 s makeWallpaper limit
	# (WallpaperAgent's own store format, autologin.py wallpaper); AL_WALLPAPER= (empty) keeps macOS's default
	if [ -n "${AL_WALLPAPER-Solid Colors/Electric Blue.png}" ]; then
		dk "python3 -I -B $T/autologin.py wallpaper /m/layer/$v '/System/Library/Desktop Pictures/${AL_WALLPAPER-Solid Colors/Electric Blue.png}' /m/layer/$warm /m/layer/$base /m/root"
	fi
	# AL_REDUCE_TRANSPARENCY [1] (coordinator, 24 Dec): the user's Accessibility "Reduce transparency" on (autologin.py
	# uaprefs; the GPU agent's boot 254: WindowServer 575 -> 120 ms/s while typing in Terminal, faults 690 -> 42/s, as
	# glass and blur materials drive our software compositor's per-render mmap/munmap). $v-glass (a whiteout of that
	# file, glass-hide.txt) is what run-macos.sh GLASS=1 mounts over this layer to boot with macOS's default glass
	if [ "${AL_REDUCE_TRANSPARENCY:-1}" = 1 ]; then
		dk "python3 -I -B $T/autologin.py uaprefs /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
		dk "python3 -I -B $T/mklean.py $T/glass-hide.txt /m/layer/$v-glass /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
		printf '%s\n' "$v" > "$M/layer/$v-glass.base"
	fi
	# build boot on $v:warm:xnu-um:root. loginwindow's SessionAgent, which writes /etc/kcpassword, runs only once
	# DSMOS has arrived and the login window is up, hence GUI=1 OSK=1 and the wait. sysadminctl finds that
	# SessionAgent only from the login window's own session (from the CMD job it gets "Unable to get the SessionAgent
	# endpoint" and SACSetAutoLoginPassword error:22), so the CMD installs a stock LimitLoadToSessionType=LoginWindow
	# agent that runs it there, and restarts loginwindow so that launchd loads it. Both exist only in the build run's
	# upper: collect takes kcpassword and the loginwindow preferences, not them. One { } block (mkcmd.py runs each
	# top-level line in its own sh)
	wc=$M/build/$v.cmd
	bline > "$wc"
	sed -e "s/@SECS@/${AL_SECS:-300}/g" >> "$wc" <<'EOF'
{ i=0
while [ $i -lt @SECS@ ] && ! /usr/bin/log show --last 10m --predicate 'process == "loginwindow"' --style compact 2>/dev/null | /usr/bin/grep -q 'login state: LoginwindowUIShown'; do sleep 10; i=$((i+10)); done
echo "autologin: login window after ~$i s"
/usr/bin/dscl . -authonly user '' && echo "autologin: the empty password authenticates"
echo "autologin: opendirectoryd $(/bin/launchctl print system/com.apple.opendirectoryd | /usr/bin/grep -E 'runs =|last terminating' | /usr/bin/tr -s '\t\n' '  ')"
S=/private/var/root/xnu-um-autologin-set.sh
printf '%s\n' '#!/bin/sh' 'n=0' 'while [ $n -lt 30 ]; do' '	/usr/sbin/sysadminctl -autologin set -userName user -password "" 2>&1 | /usr/bin/grep -v 69786' '	[ -f /private/etc/kcpassword ] && exit 0' '	n=$((n+1)); sleep 5' 'done' > $S && chmod 755 $S
A=/private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchAgents; P=$A/org.xnu-um.autologin-set.plist
mkdir -p $A && /usr/bin/plutil -create xml1 $P && /usr/bin/plutil -insert Label -string org.xnu-um.autologin-set $P && /usr/bin/plutil -insert ProgramArguments -json "[\"/bin/sh\",\"$S\"]" $P && /usr/bin/plutil -insert LimitLoadToSessionType -string LoginWindow $P && /usr/bin/plutil -insert RunAtLoad -bool true $P && /usr/bin/plutil -insert StandardOutPath -string /dev/console $P && /usr/bin/plutil -insert StandardErrorPath -string /dev/console $P && chown root:wheel $P && chmod 644 $P
/usr/bin/killall loginwindow
j=0; while [ $j -lt 150 ] && [ ! -f /private/etc/kcpassword ]; do sleep 5; j=$((j+5)); done
/usr/sbin/sysadminctl -autologin status 2>&1 | /usr/bin/grep -v 69786
[ -f /private/etc/kcpassword ] && echo "autologin: /etc/kcpassword written"
echo "autologin: autoLoginUser = $(/usr/bin/defaults read /Library/Preferences/com.apple.loginwindow autoLoginUser 2>&1)"
sync; sleep 5; }
EOF
	(cd "$R" && OVL_LAYER=$M/layer/$base OVL_WARM_LAYER=$M/layer/$warm OVL_LEAN_LAYER=$M/layer/${LEAN_VERSION:-${BUILT_LEAN:-lean}} OVL_AUTOLOGIN_LAYER=$M/layer/$v AUTOLOGIN=1 \
	    GUI=1 OSK=1 MEM=${AL_MEM:-1G} OVL=$n OVL_FRESH=1 TMO=${AL_TMO:-600} CMD_TIMEOUT=0 CMD="$(cat "$wc")" \
	    tools/bootslot.sh env OVL="$n" tools/run-macos.sh --log "$M/build/$v.log" $MKBA) ||   # AL_MEM [1G]: bootslot reserves run-macos's cap (MEM + 1536)
		{ echo "mkroot: autologin build boot failed (log $M/build/$v.log); $M/layer/$v is incomplete, not switched"; exit 1; }
	grep -a -q '^autologin: the empty password authenticates' "$M/build/$v.log" ||
		{ echo "mkroot: opendirectoryd did not accept the empty password (log $M/build/$v.log); not switched"; exit 1; }
	grep -a -q '^autologin: /etc/kcpassword written' "$M/build/$v.log" ||
		{ echo "mkroot: sysadminctl wrote no /etc/kcpassword (log $M/build/$v.log); not switched"; exit 1; }
	dk "python3 -I -B $T/autologin.py collect /m/layer/$v /m/ovl/$n/upper /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
	# AL_GPU_BUNDLE [1]: drivers/UMMetal's UMMetal.bundle at /Library/GPUBundles, for the desktop only (Dock icons
	# through Metal; WindowServer and Finder refuse it, dlopen 57). Not in the xnu-um layer: the login window's
	# SecurityAgent would load it there (see the layer step). Added after
	# the build boot, which needs the login window. Pinned to the shared metald it is built for ($v.host)
	# The bundle is AL_GPU_BUNDLE_SRC (a built UMMetal.bundle under $K, e.g. the metal agent's build-devNN), else built
	# from the live drivers/UMMetal. $v.gpu pairs it with the metalds it is verified with, AL_GPU_METALD="FILE:LABEL ..."
	# [the shared metald at build time]: run-macos.sh (GPU_PAIR) uses the bundle only with one of those and otherwise
	# mounts $v-nogpu (a whiteout of the bundle, mklean.py nogpu-hide.txt) over this layer
	if [ "${AL_GPU_BUNDLE:-1}" = 1 ]; then
		local gb gm gf gl
		if [ -n "${AL_GPU_BUNDLE_SRC:-}" ]; then
			gb=$(realpath -e "$AL_GPU_BUNDLE_SRC") || exit 1
			case "$gb" in "$(dirname "$R")"/*) ;; *) echo "mkroot: AL_GPU_BUNDLE_SRC must be under $(dirname "$R")"; exit 1 ;; esac
			gb=/k${gb#"$(dirname "$R")"}
		else
			"$R/tools/drun.sh" $CAP --network=none --name "xnu-um-rootfs-$$-mtl" -u "$(id -u):$(id -g)" -v "$(dirname "$R")":/k \
			    -v "$M":/m -w /k/xnu-um -e OUT=/m/build/ummetal xnu-um-dev:latest drivers/UMMetal/build.sh
			gb=/m/build/ummetal/UMMetal.bundle
		fi
		dk "python3 -I -B $T/autologin.py gpubundle /m/layer/$v $gb /m/root"
		{
			echo "# UMMetal.bundle / metald pair of $v (mkroot.sh autologin $(date +%F' '%H:%M); run-macos.sh GPU_PAIR)"
			echo "bundle $(sha256sum "$M/layer/$v/Library/GPUBundles/UMMetal.bundle/Contents/MacOS/UMMetal" | cut -d' ' -f1) $([ -n "${AL_GPU_BUNDLE_SRC:-}" ] && basename "$(dirname "$AL_GPU_BUNDLE_SRC")" || echo live-tree)"
			for gm in ${AL_GPU_METALD:-$R/host/build/x86_64/xnu-um-metald:shared-host}; do
				gf=${gm%%:*}; gl=${gm#*:}
				echo "metald $(sha256sum "$gf" | cut -d' ' -f1) $gl"
			done
			# the bundle's UMTL wire version, for run-macos.sh's metald --compat pairing (metal h23+)
			gl=$(awk -F'[<>]' 'k { if ($2 == "string") print $3; exit } $2 == "key" && $3 == "UMTLWireVersion" { k = 1 }' \
			    "$M/layer/$v/Library/GPUBundles/UMMetal.bundle/Contents/Info.plist")
			if [ -n "$gl" ]; then echo "umtl $gl Info.plist"; elif [ -n "${AL_GPU_UMTL:-}" ]; then echo "umtl $AL_GPU_UMTL AL_GPU_UMTL"; fi
		} > "$M/layer/$v.gpu.new" && mv "$M/layer/$v.gpu.new" "$M/layer/$v.gpu"
		dk "python3 -I -B $T/mklean.py $T/nogpu-hide.txt /m/layer/$v-nogpu /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
		printf '%s\n' "$v" > "$M/layer/$v-nogpu.base"
	fi
	# AL_AGENTS [1]: the GPU agent's guest agents (drivers/UMDisplay/clip, our code; build.sh OUTDIR gives the same
	# shas): umclipd (clipboard) and umresize (viewer-resize follower) LaunchAgents for Aqua sessions, and agentkick, a
	# run-once root daemon that kickstarts both as soon as a console user exists (launchd's speculative RunAtLoad
	# launch of Aqua agents comes 35-90 s after Finder here). Its plist goes in the BTS LaunchDaemons directory launchd
	# bootstraps with the system domain, like mkcmd.py's jobs (/Library/LaunchDaemons waits for Background Task
	# Management, which does not run here). Each file is pinned by sha256; AL_AGENTS_DIR holds them under these names.
	# With no UMClipboard / resize off (today's published kext) both agents exit 0
	if [ "${AL_AGENTS:-1}" = 1 ]; then
		local ab=${AL_AGENTS_DIR:-$(dirname "$R")/scratch/rootfs/agents} an am ar ah al=
		case "$ab" in "$(dirname "$R")"/*) ;; *) echo "mkroot: AL_AGENTS_DIR must be under $(dirname "$R")"; exit 1 ;; esac
		ab=/k${ab#"$(dirname "$R")"}
		while read -r an am ar ah; do
			al="$al python3 -I -B $T/autologin.py ourfile /m/layer/$v $ab/$an $ar $am $ah /m/layer/$warm /m/layer/$base /m/root &&"
		done <<'EOF2'
umclipd 755 Library/xnu-um/umclipd bf3f50a782e95bac19b0b658db3cd7262efdfbf77ad8428cd9c8b39a0c637f2d
org.xnu-um.umclipd.plist 644 Library/LaunchAgents/org.xnu-um.umclipd.plist 9d6647dd4ede0c672e0a835ff15dad6d02533ddc0f7bde03baf642bed4d5fcae
umresize 755 Library/xnu-um/umresize 362dff5caee3caeac8fc8571b41bd76128b180d8b52baa973e0e976f6b090c78
org.xnu-um.umresize.plist 644 Library/LaunchAgents/org.xnu-um.umresize.plist 6043e9ea46e2e50bb946395b2ecac3b70eff9bc249819a849cc8b7558cb73d88
agentkick.sh 755 Library/xnu-um/agentkick.sh c1fc6569a3e497d5a7c54f2a6d20edb9717e1734b4493957b0c7519879ba1b93
org.xnu-um.agentkick.plist 644 private/var/db/ManagedConfigurationFiles/BackgroundTaskServices/LaunchDaemons/org.xnu-um.agentkick.plist 3074a87475b0c500c74cdd61a0436057cfa12cf30504295cc9e70af755e3e7bc
EOF2
		dk "${al% &&}" || { echo "mkroot: AL_AGENTS: agents not added; not switched"; exit 1; }
	fi
	# AL_WEBKIT_SEED [1] (perf P-PERF18): WebKit's compiled sandbox profiles, so a first Safari does not compile them
	# (1.3-2.7 s on a busy guest, and Safari kills a GPU process that is not up after 3 s). AL_ICON_SEED [1] (metal agent,
	# coordinator): iconservicesagent spends 0.4-0.7 s of CPU per new icon record (CoreUI + LZFSE), 40-68 s per first
	# login, rebuilding a store the image ships empty. One seed boot of this layer (AUTOLOGIN, run $n-seed) does both:
	# - icons: opens /Applications, /System/Applications and its Utilities in Finder and waits until isa's CPU time
	#   stops growing (3 equal samples 20 s apart, at most AL_ICON_WAIT [300] s: with Finder windows open it never
	#   settles, 5-8 min of CPU in 10 min on h10 and h14); then the Dock and Finder have drawn. Before that it opens
#   Terminal, TextEdit, System Settings and the home folder (their first windows block on isa: Terminal 240 s);
#   M2V_DIR passes through to this boot (perf P-PERF21: with translator fallbacks isa clears its own store);
	# - WebKit: opens Safari until the GPU, WebContent and Networking caches exist (at most AL_WEBKIT_TRIES [4]).
	# Then autologin.py iconseed copies the store records (named by a UUID of the icon descriptor; NOT stable across
	# boots for every request, see the correction in autologin.py iconseed, 28 Dec) and the user's index (keyed to ProductBuildVersion + language) and Dock icon
	# cache (after AL_SEED_BOOTS, below, plus the LaunchServices csstores); webkitseed copies the caches, the ones the boot lacks from AL_WEBKIT_FROM ("/m/ovl/RUN/upper,...": the GPU
	# process is often killed before it writes its cache; the files hold no per-boot state). Disk only (~7 MB icons)
	# Both seed boots run with GPU_PAIR=strict (AL_SEED_GPU_PAIR): without a paired metald next to HOSTBIN, run-macos.sh
	# silently boots the -nogpu whiteout, and isa then renders on the CPU (27 Dec relayer build, pinned HOSTBIN without
	# xnu-um-metald: seed1 0 records at the count, seed2 isa 42:35 CPU for 253 records; with the GPU 0:39 for 1265)
	if [ "${AL_WEBKIT_SEED:-1}" = 1 ] || [ "${AL_ICON_SEED:-1}" = 1 ]; then
		local ws=$M/build/$v.seed.cmd
		{
		bline
		cat <<'EOF2'
{ b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/'); while [ $(( $(date +%s) - b )) -lt 120 ]; do sleep 5; done
U="/bin/launchctl asuser 501 /usr/bin/sudo -u user"; C=$($U /usr/bin/getconf DARWIN_USER_CACHE_DIR); echo "seed: cache dir $C"
EOF2
		[ "${AL_ICON_SEED:-1}" = 1 ] && sed -e "s/@WAIT@/${AL_ICON_WAIT:-300}/g" <<'EOF2'
isa() { /bin/ps -axo time=,comm= | /usr/bin/awk '/iconservicesagent$/ { print $1; exit }'; }
for a in Terminal TextEdit "System Settings"; do
  k=0; until $U /usr/bin/open -a "$a" 2>/dev/null; do k=$((k+1)); [ $k -ge 30 ] && break; sleep 5; done; echo "iconseed: opened $a (retries $k), isa $(isa)"; sleep 20
done
$U /usr/bin/open /Users/user; echo "iconseed: opened the home folder, isa $(isa)"; sleep 20
for d in /Applications /System/Applications /System/Applications/Utilities; do
  k=0; until $U /usr/bin/open "$d" 2>/dev/null; do k=$((k+1)); [ $k -ge 30 ] && break; sleep 5; done; echo "iconseed: opened $d (retries $k), isa $(isa)"; sleep 20
done
t0=$(date +%s); last=; same=0; while [ $same -lt 3 ] && [ $(( $(date +%s) - t0 )) -lt @WAIT@ ]; do sleep 20; c=$(isa); [ "$c" = "$last" ] && same=$((same+1)) || same=0; last=$c; done
echo "iconseed: isa CPU $(isa) settled after $(( $(date +%s) - t0 )) s; $(ls /Library/Caches/com.apple.iconservices.store | /usr/bin/grep -c 'isdata$') records"
$U /usr/bin/osascript -e 'tell application "Finder" to close every window' 2>&1; sleep 5
for a in Terminal TextEdit "System Settings"; do $U /usr/bin/osascript -e "tell application \"$a\" to quit" 2>&1; done; sleep 10
EOF2
		[ "${AL_WEBKIT_SEED:-1}" = 1 ] && sed -e "s/@TRIES@/${AL_WEBKIT_TRIES:-4}/g" <<'EOF2'
i=0; while [ $i -lt @TRIES@ ]; do
  n=0; for p in GPU WebContent Networking; do $U /bin/test -s "${C}com.apple.WebKit.$p.Sandbox/CompiledSandbox" && n=$((n+1)); done; [ $n = 3 ] && break
  i=$((i+1)); k=0; until $U /usr/bin/open -a Safari 2>/dev/null; do k=$((k+1)); [ $k -ge 60 ] && break; sleep 5; done
  sleep 90; echo "webkitseed: launch $i (open retries $k): $n of 3 before, GPU process $(/usr/bin/pgrep -f com.apple.WebKit.GPU | /usr/bin/tr '\n' ' ')"
  $U /usr/bin/osascript -e 'tell application "Safari" to quit' 2>&1; k=0; while /usr/bin/pgrep -x Safari >/dev/null && [ $k -lt 30 ]; do sleep 1; k=$((k+1)); done; sleep 10
done
ls -la "$C" | /usr/bin/grep -i webkit; for p in GPU WebContent Networking; do echo "webkitseed: $p $($U /usr/bin/stat -f %z "${C}com.apple.WebKit.$p.Sandbox/CompiledSandbox" 2>&1)"; done
EOF2
		echo 'sync; sleep 5; }'
		} > "$ws"
		(cd "$R" && OVL_LAYER=$M/layer/$base OVL_WARM_LAYER=$M/layer/$warm OVL_LEAN_LAYER=$M/layer/${LEAN_VERSION:-${BUILT_LEAN:-lean}} OVL_AUTOLOGIN_LAYER=$M/layer/$v AUTOLOGIN=1 \
		    GPU_PAIR=${AL_SEED_GPU_PAIR:-strict} \
		    GUI=1 OSK=1 MEM=${AL_MEM:-1G} OVL=$n-seed OVL_FRESH=1 TMO=${AL_SEED_TMO:-2700} CMD_TIMEOUT=0 CMD="$(cat "$ws")" \
		    tools/bootslot.sh env OVL="$n-seed" tools/run-macos.sh --log "$M/build/$v.seed.log" $MKBA) ||
			{ echo "mkroot: seed boot failed (log $M/build/$v.seed.log); not switched"; exit 1; }
		grep -a -E '^(seed|iconseed|webkitseed):' "$M/build/$v.seed.log"
		# AL_SEED1_MIN [100] (coordinator, 28 Dec): a seed boot that ends with fewer icon records had its store wiped
		# (P-PERF19; relayer run A, autologin-20261228-102504: 11 records, then seed2 rendered 1069 in 14:20 of isa CPU,
		# a different mix from the builds whose seed boot kept 758-773). Repeat it once on a fresh seed root (the first
		# log stays as .seed.try1.log); if the repeat also ends below the floor, stop with an error.
		if [ "${AL_ICON_SEED:-1}" = 1 ]; then
			local r1 tries=1
			r1=$(sed -n 's/^iconseed: isa CPU .* settled after [0-9]* s; \([0-9]*\) records$/\1/p' "$M/build/$v.seed.log" | tail -n 1)
			while [ "${r1:-0}" -lt "${AL_SEED1_MIN:-100}" ]; do
				[ $tries -ge 2 ] && { echo "mkroot: repeated seed boot also ended with ${r1:-no} icon records (< ${AL_SEED1_MIN:-100}; logs $M/build/$v.seed.try1.log, $M/build/$v.seed.log); not switched"; exit 1; }
				echo "mkroot: seed boot ended with ${r1:-no} icon records (< ${AL_SEED1_MIN:-100}: store wiped, P-PERF19); repeating it once on a fresh seed root"
				mv "$M/build/$v.seed.log" "$M/build/$v.seed.try1.log"
				tries=2
				(cd "$R" && OVL_LAYER=$M/layer/$base OVL_WARM_LAYER=$M/layer/$warm OVL_LEAN_LAYER=$M/layer/${LEAN_VERSION:-${BUILT_LEAN:-lean}} OVL_AUTOLOGIN_LAYER=$M/layer/$v AUTOLOGIN=1 \
				    GPU_PAIR=${AL_SEED_GPU_PAIR:-strict} \
				    GUI=1 OSK=1 MEM=${AL_MEM:-1G} OVL=$n-seed OVL_FRESH=1 TMO=${AL_SEED_TMO:-2700} CMD_TIMEOUT=0 CMD="$(cat "$ws")" \
				    tools/bootslot.sh env OVL="$n-seed" tools/run-macos.sh --log "$M/build/$v.seed.log" $MKBA) ||
					{ echo "mkroot: repeated seed boot failed (log $M/build/$v.seed.log); not switched"; exit 1; }
				grep -a -E '^(seed|iconseed|webkitseed):' "$M/build/$v.seed.log"
				r1=$(sed -n 's/^iconseed: isa CPU .* settled after [0-9]* s; \([0-9]*\) records$/\1/p' "$M/build/$v.seed.log" | tail -n 1)
			done
		fi
		# AL_SEED_BOOTS [2] (coordinator, 25 Dec): one boot does not converge (rt1: isa still rendering, 100 records
		# rewritten, Terminal 156 s), so the capture upper boots once more: no app opened, it waits until isa's CPU time
		# stays flat for 60 s (AL_SEED2_CAP [900] s) and shuts down cleanly; iconseed then captures the store, the
		# user's index and the LaunchServices csstores from the end of this boot, all from one upper.
		# Past the first-login wave (rootfs cv1, 25 Dec): the UserAccountUpdater plugins (FontBookUAU, SettingsUAUPlugin's
		# IndexSettings) start at uptime ~300 s and isa fills the store until ~1000 s (+701 records, 488 CPU-s), so a
		# 60 s flat window can close before or inside the wave. seed2 now waits until uptime AL_SEED2_MIN [1200] s and
		# then until isa's CPU time and the record count stay flat for AL_SEED2_FLAT [300] s (cap AL_SEED2_CAP [2400] s)
		if [ "${AL_ICON_SEED:-1}" = 1 ] && [ "${AL_SEED_BOOTS:-2}" -ge 2 ]; then
			local ws2=$M/build/$v.seed2.cmd
			bline > "$ws2"
			sed -e "s/@CAP@/${AL_SEED2_CAP:-2400}/g; s/@MIN@/${AL_SEED2_MIN:-1200}/g; s/@FLAT@/${AL_SEED2_FLAT:-300}/g" >> "$ws2" <<'EOF2'
{ b=$(/usr/sbin/sysctl -n kern.boottime | sed 's/.*sec = \([0-9]*\),.*/\1/'); while [ $(( $(date +%s) - b )) -lt 120 ]; do sleep 5; done
isa() { /bin/ps -axo time=,comm= | /usr/bin/awk '/iconservicesagent$/ { print $1; exit }'; }
rec() { ls /Library/Caches/com.apple.iconservices.store | /usr/bin/grep -c 'isdata$'; }
t0=$(date +%s); last=; same=0; n=$(( @FLAT@ / 10 ))
while { [ $same -lt $n ] || [ $(( $(date +%s) - b )) -lt @MIN@ ]; } && [ $(( $(date +%s) - t0 )) -lt @CAP@ ]; do sleep 10; c="$(isa) $(rec)"; [ "$c" = "$last" ] && same=$((same+1)) || same=0; last=$c; done
if [ $same -ge $n ]; then echo "seed2: isa CPU $(isa) and records flat for @FLAT@ s at uptime $(( $(date +%s) - b )) s"; else echo "seed2: isa CPU $(isa) NOT flat after @CAP@ s"; fi
echo "seed2: $(rec) records"
sync; sleep 5; }
EOF2
			(cd "$R" && OVL_LAYER=$M/layer/$base OVL_WARM_LAYER=$M/layer/$warm OVL_LEAN_LAYER=$M/layer/${LEAN_VERSION:-${BUILT_LEAN:-lean}} OVL_AUTOLOGIN_LAYER=$M/layer/$v AUTOLOGIN=1 \
			    GPU_PAIR=${AL_SEED_GPU_PAIR:-strict} \
			    GUI=1 OSK=1 MEM=${AL_MEM:-1G} OVL=$n-seed OVL_FRESH=0 TMO=${AL_SEED2_TMO:-3000} CMD_TIMEOUT=0 CMD="$(cat "$ws2")" \
			    tools/bootslot.sh env OVL="$n-seed" tools/run-macos.sh --log "$M/build/$v.seed2.log" $MKBA) ||
				{ echo "mkroot: 2nd seed boot failed (log $M/build/$v.seed2.log); not switched"; exit 1; }
			grep -a -q '^EXIT=0' "$M/build/$v.seed2.log" ||
				{ echo "mkroot: 2nd seed boot did not shut down cleanly (log $M/build/$v.seed2.log); not switched"; exit 1; }
			grep -a -E '^seed2:' "$M/build/$v.seed2.log"
		fi
		if [ "${AL_ICON_SEED:-1}" = 1 ]; then
			dk "python3 -I -B $T/autologin.py iconseed /m/layer/$v /m/ovl/$n-seed/upper /m/layer/$v /m/layer/$warm /m/layer/$base /m/root" ||
				echo "mkroot: AL_ICON_SEED: no icon records copied (the seed boot's store was empty: iconservicesd wipes it at times, P-PERF19); the layer ships without them"
		fi
		if [ "${AL_WEBKIT_SEED:-1}" = 1 ]; then
			dk "python3 -I -B $T/autologin.py webkitseed /m/layer/$v /m/ovl/$n-seed/upper${AL_WEBKIT_FROM:+,$AL_WEBKIT_FROM} /m/layer/$v /m/layer/$warm /m/layer/$base /m/root" ||
				{ echo "mkroot: AL_WEBKIT_SEED: no caches copied; not switched"; exit 1; }
		fi
		# AL_USER_SEED [1] (coordinator, 25 Dec; rootfs us0/us1 on timing lane 1: Dock +0..15 min host 2.64 -> 0.57 CPUs,
		# iconservicesagent 395 -> 1 CPU-s, memory.peak 4096 (cap, 110k swapouts) -> 2824 MiB): the rest of the seed
		# run's user state, after the first-login wave (2nd seed boot past uptime AL_SEED2_MIN), so a fresh overlay is a
		# returning login. autologin.py userseed: hard links, the layer's own files win; secrets, security policy,
		# identity / per-device state (ByHost, keychains, TCC, ...) and per-run files stay out, listed in $v.excluded.txt
		if [ "${AL_ICON_SEED:-1}" = 1 ] && [ "${AL_SEED_BOOTS:-2}" -ge 2 ] && [ "${AL_USER_SEED:-1}" = 1 ]; then
			dk "python3 -I -B $T/autologin.py userseed /m/layer/$v /m/ovl/$n-seed/upper /m/layer/$v.excluded.txt" ||
				{ echo "mkroot: AL_USER_SEED: userseed failed; not switched"; exit 1; }
		fi
	fi
	# AL_PERF [1] (coordinator, 24 Dec): perf's guest tools in /Library/xnu-um/perf, the set tools/bench/bench.sh installs
	# (tests/bench: perfbench faultsamp appwin xpcdelay sbtime + tests/bench/guest/*.sh), built from the tree into
	# $M/build/$v.perf, so a fresh AUTOLOGIN overlay has them (runtime's gate13 runs desktop.sh) without a bench.sh install
	if [ "${AL_PERF:-1}" = 1 ]; then
		local pa=() pf
		"$R/tools/drun.sh" --network=none --memory=1024m --memory-swap=1024m --name "xnu-um-rootfs-$$-perf" -u "$(id -u):$(id -g)" \
		    -v "$(dirname "$R")":/k -v "$M":/m -w /k/xnu-um xnu-um-dev:latest bash tests/bench/build.sh "/m/build/$v.perf" ||
			{ echo "mkroot: AL_PERF: tests/bench/build.sh failed; not switched"; exit 1; }
		for pf in perfbench faultsamp appwin xpcdelay sbtime; do pa+=("/m/build/$v.perf/darwin/$pf" "Library/xnu-um/perf/$pf" 755); done
		for pf in "$R"/tests/bench/guest/*.sh; do pa+=("/k${pf#"$(dirname "$R")"}" "Library/xnu-um/perf/$(basename "$pf")" 755); done
		dk "python3 -I -B /k/xnu-um/tools/bench/install.py /m/layer/$v ${pa[*]}" ||
			{ echo "mkroot: AL_PERF: install.py failed; not switched"; exit 1; }
		echo "mkroot: AL_PERF: $(ls "$M/layer/$v/Library/xnu-um/perf" | wc -l) files in /Library/xnu-um/perf"
	fi
	# LAYER_SWITCH=0: build only, as in the layer step (switch later with LAYER=autologin TO=$v mkroot.sh switch)
	if [ "${LAYER_SWITCH:-1}" = 1 ]; then vswap autologin "$v"; else echo "mkroot: built $M/layer/$v"; echo "mkroot: pointer unchanged (LAYER_SWITCH=0): $M/layer/autologin -> $(readlink "$M/layer/autologin")"; fi
	echo "mkroot: the build runs $M/ovl/$n and $M/ovl/$n-seed are not needed any more: tools/trash.sh $M/ovl/$n $M/ovl/$n-seed (root-owned work/: coordinator)"
}
s_lean() {  # the LEAN=1 layer (P-PERF12): overlayfs whiteouts for tools/macos-root/lean-hide.txt (mklean.py) on the
	# current warm stack: $M/layer/lean-<stamp> + lean-<stamp>.base (the warm and xnu-um versions, which run-macos.sh
	# requires), then $M/layer/lean is switched to it. No boot; changes no file in any other layer
	local st v warm base
	vcheck xnu-um; vcheck warm; vcheck lean
	# WARM_VERSION=warm-<stamp>, else the one an earlier step of this run built (LAYER_SWITCH=0), else $M/layer/warm
	warm=${WARM_VERSION:-${BUILT_WARM:-$(readlink "$M/layer/warm")}}; case "$warm" in warm-*) ;; *) echo "mkroot: $M/layer/warm -> '$warm': run the warm step first"; exit 1 ;; esac
	[ -f "$M/layer/$warm.base" ] || { echo "mkroot: $M/layer/$warm.base missing: rebuild the warm layer"; exit 1; }
	base=$(sed -n 1p "$M/layer/$warm.base"); case "$base" in xnu-um-*) ;; *) echo "mkroot: $M/layer/$warm.base: '$base'"; exit 1 ;; esac
	st=$(date +%Y%m%d-%H%M%S); v=lean-$st
	[ -e "$M/layer/$v" ] && { echo "mkroot: $M/layer/$v exists"; exit 1; }
	dk "python3 -I -B $T/mklean.py --empty $T/lean-empty.txt $T/lean-hide.txt /m/layer/$v /m/layer/$warm /m/layer/$base /m/root"
	printf '%s\n' "$warm $base" > "$M/layer/$v.base.xnu-um-new" && mv "$M/layer/$v.base.xnu-um-new" "$M/layer/$v.base"
	BUILT_LEAN=$v   # the autologin step later in this run boots with it
	if [ "${LAYER_SWITCH:-1}" = 1 ]; then vswap lean "$v"; else echo "mkroot: built $M/layer/$v"; echo "mkroot: pointer unchanged (LAYER_SWITCH=0): $M/layer/lean -> $(readlink "$M/layer/lean")"; fi
}
s_clean() {  # intermediates; the download (dl/), the staging tree (stage/, for a quick re-import) and root/ stay
	# deletes nothing itself (AGENTS.md: nothing is deleted; paths go to the trash with tools/trash.sh, by hand after
	# looking at the target): lists what exists and the commands to run (a later full run re-creates it from dl/)
	local d
	for d in pkg dmg zip cryptex; do
		[ -e "$M/$d" ] && echo "mkroot: $(du -sh "$M/$d" | cut -f1) in $M/$d   ->  tools/trash.sh $M/$d"
		[ -e "$M/.stamps/$d" ] && echo "mkroot: stamp                      ->  tools/trash.sh $M/.stamps/$d"
	done
	return 0
}

steps=${*:-image catalog download pkg dmg zip system cryptex apfs mtree verify import layout}
for s in $steps; do "s_$s"; done
