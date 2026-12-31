#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# um-fs-callers.sh XNU_SRC REPO: every way a signature can get onto a file is known to um_fs.c. A new caller, a new fcntl command or a new file read
# in the image loader gives exit 1. Reads source text only. XNU_SRC: the prepared kernel sources (xnu/src), REPO: this tree.
C=$1; T=$2; bad=0
want() { # name expected actual
	if [ "$2" = "$3" ]; then echo "ok   $1: $3"; else echo "STOP $1: expected $2, found $3"; bad=1; fi
}
calls() { # function: calls in all kernel sources, without its definition, prototypes and comments
	grep -rnE "\b$1\(" --include='*.c' --include='*.cpp' "$C/bsd" "$C/osfmk" "$C/security" "$C/iokit" "$C/libkern" "$T/drivers" "$T/xnu/machine" |
	    grep -vE ":[0-9]+:($1\(|[a-z].*\b$1\(vnode_t|[[:space:]]*(\*|/\*|//))" | sed "s|$C/||; s|$T/||" | cut -d: -f1 | sort | uniq -c | awk '{printf "%s%s:%s", s, $2, $1; s=" "}'
}
want ubc_cs_blob_add "bsd/kern/kern_descrip.c:1 bsd/kern/mach_loader.c:1" "$(calls ubc_cs_blob_add)"
want ubc_cs_blob_add_supplement "bsd/kern/kern_descrip.c:1" "$(calls ubc_cs_blob_add_supplement)"
want ubc_cs_blob_revalidate "bsd/kern/kern_descrip.c:1 bsd/kern/kern_exec.c:1 bsd/kern/mach_loader.c:1" "$(calls ubc_cs_blob_revalidate)"
want "fcntl commands F_ADD*" "F_ADDFILESIGS F_ADDFILESIGS_FOR_DYLD_SIM F_ADDFILESIGS_INFO F_ADDFILESIGS_RETURN F_ADDFILESUPPL F_ADDSIGS F_ADDSIGS_MAIN_BINARY" \
    "$(grep -ohE 'case F_ADD[A-Z_]*:' "$C/bsd/kern/kern_descrip.c" | sed 's/case //; s/://' | sort -u | tr '\n' ' ' | sed 's/ $//')"
want "the same in the wrapper" "$(grep -ohE 'case F_ADD[A-Z_]*:' "$C/bsd/kern/kern_descrip.c" | sort -u | md5sum | cut -c1-8)" \
    "$(grep -ohE 'case F_ADD[A-Z_]*:' "$T/xnu/machine/um/x86_64/wrap/um_w_kern_descrip.c" | sort -u | md5sum | cut -c1-8)"
want "vn_rdwr in mach_loader.c" 6 "$(grep -cE '\bvn_rdwr\(' "$C/bsd/kern/mach_loader.c")"
want "vm_object_copy_strategically outside vm_map.c" "" \
    "$(grep -rlE '\bvm_object_copy_strategically\(' --include='*.c' "$C/osfmk" "$C/bsd" "$C/iokit" | grep -vE '/vm_map.c$|/vm_object.c$|/vm_map_lock.c$' | tr '\n' ' ')"
exit $bad
