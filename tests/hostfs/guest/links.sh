#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# links.sh, run as root inside a macOS guest: a user who is not root changes mode, group, flags and times of his own symbolic link and is
# refused on root's. Prints 15 lines "@@LN NAME ok" or BAD. Give it to the guest as one file: the launcher's CMD runs each line in a shell
# of its own. Each refused command also has a case here that must succeed.
D=/private/tmp/lt; mkdir $D; chmod 1777 $D; cd $D; ln -s t rootlink
U='/usr/bin/sudo -n -u _www'
S() { /usr/bin/stat -f '%Su %Sg %Sp %Sf %m' $1; }
ok() { n=$1; w=$2; shift 2; g=$("$@" 2>&1); [ "$g" = "$w" ] && echo "@@LN $n ok" || echo "@@LN $n BAD: got <$g> want <$w>"; }
no() { n=$1; shift; "$@" > /dev/null 2>&1 && echo "@@LN $n BAD: allowed" || echo "@@LN $n ok"; }
echo '@@LN begin'
$U /bin/ln -s t mine; ok new '_www wheel' /usr/bin/stat -f '%Su %Sg' mine
$U /bin/chmod -h 0700 mine; ok mode 'lrwx------' /usr/bin/stat -f '%Sp' mine
$U /usr/sbin/chown -h _www:_www mine; ok group '_www _www' /usr/bin/stat -f '%Su %Sg' mine
$U /usr/bin/chflags -h hidden mine; ok flags 'hidden' /usr/bin/stat -f '%Sf' mine
$U /usr/bin/touch -h -t 202001020304.05 mine; ok times '2020-01-02 03:04:05' /usr/bin/stat -f '%Sm' -t '%Y-%m-%d %H:%M:%S' mine
no give-away $U /usr/sbin/chown -h root mine
no others-mode $U /bin/chmod -h 0700 rootlink
no others-owner $U /usr/sbin/chown -h _www rootlink
no others-flags $U /usr/bin/chflags -h hidden rootlink
ok others-same 'root wheel lrwxr-xr-x -' /usr/bin/stat -f '%Su %Sg %Sp %Sf' rootlink
no others-remove $U /bin/rm rootlink
$U /bin/mv mine moved; ok moved '_www _www lrwx------ hidden' /usr/bin/stat -f '%Su %Sg %Sp %Sf' moved
ok list 'lrwx------ _www _www' /bin/sh -c "/bin/ls -l moved | /usr/bin/awk '{print \$1, \$3, \$4}'"
$U /bin/rm moved; no removed /bin/test -L moved
/bin/ln -s t other; ok after 'root wheel lrwxr-xr-x -' /usr/bin/stat -f '%Su %Sg %Sp %Sf' other
echo '@@LN end'
