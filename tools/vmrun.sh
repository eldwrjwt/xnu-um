#!/bin/sh
# Run aarch64 test binaries inside a real arm64 Linux kernel (qemu-system-aarch64 TCG, -cpu max:
# PAC, 48-bit VA, ptrace/seccomp work). Use inside the xnu-um-dev image:
#   docker run --rm -v $PWD:/w -w /w xnu-um-dev tools/vmrun.sh <dir-with-static-binaries> '<shell command>' [timeout_s]
# The dir is copied to /t in the guest; the command runs as root (uid 0) in /t, and also
# 'run_as_user' (busybox su to uid 1000) is available for non-root checks. Exit status of the
# command is printed as "VMRUN-EXIT <n>" and returned.
set -eu
DIR=$1; CMD=$2; TMO=${3:-300}
VM=${XNU_UM_VM:-/opt/arm64-vm}
W=$(mktemp -d)
mkdir -p $W/root/bin $W/root/t $W/root/proc $W/root/sys $W/root/dev $W/root/tmp $W/root/etc
BB=$(find $VM/bb -name busybox -type f | head -1)
cp $BB $W/root/bin/busybox
for a in sh mount echo cat ls poweroff sleep su adduser id dmesg; do ln -sf busybox $W/root/bin/$a; done
cp -a "$DIR"/. $W/root/t/
echo 'root:x:0:0::/root:/bin/sh' > $W/root/etc/passwd
echo 'user:x:1000:1000::/tmp:/bin/sh' >> $W/root/etc/passwd
echo 'root:x:0:' > $W/root/etc/group; echo 'user:x:1000:' >> $W/root/etc/group
cat > $W/root/init <<EOI
#!/bin/sh
mount -t proc proc /proc; mount -t sysfs sys /sys; mount -t devtmpfs dev /dev 2>/dev/null; mount -t tmpfs tmp /tmp
run_as_user() { su user -c "\$*"; }
cd /t
echo VMRUN-BEGIN
( $CMD ) 2>&1
echo "VMRUN-EXIT \$?"
poweroff -f
EOI
chmod +x $W/root/init
(cd $W/root && find . | cpio -o -H newc 2>/dev/null | gzip -1 > $W/initrd.gz)
timeout $TMO qemu-system-aarch64 -M virt -cpu max -smp ${VMRUN_CPUS:-4} -m ${VMRUN_MEM:-2048} -nographic -no-reboot -nic none \
  -kernel $VM/vmlinuz -initrd $W/initrd.gz -append "console=ttyAMA0 quiet panic=-1 rdinit=/init" > $W/out.log 2>&1 || true
sed -n '/VMRUN-BEGIN/,/VMRUN-EXIT/p' $W/out.log | sed '1d'
RC=$(sed -n 's/.*VMRUN-EXIT \([0-9]*\).*/\1/p' $W/out.log | tail -1)
if [ -z "$RC" ]; then echo "vmrun: no exit marker (timeout or crash); last log lines:"; tail -30 $W/out.log; rm -rf $W; exit 124; fi
rm -rf $W; exit $RC
