#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""tools.py SOURCES PREFIX WORK JOBS: Apple's linker and Mach-O tools, mig, iig and the wrappers of xnu's makefiles.

The recipes are UniXNU's own (scripts/linux/setup-toolchain.py, fetched, not copied here). Two things differ: a source is
taken from SOURCES (fetch.sh) instead of the network, and UniXNU's clang is left out, because it has no x86_64 and
xnu/build/llvm/build-llvm.sh makes ours. What UniXNU puts into /usr/bin goes to PREFIX/bin; the image has links there.
"""
import importlib.util
from pathlib import Path
import shutil
import sys

sources, prefix, work = (Path(a).resolve() for a in sys.argv[1:4])
jobs = int(sys.argv[4])
linux = sources / 'UniXNU/scripts/linux'
spec = importlib.util.spec_from_file_location('setup_toolchain', linux / 'setup-toolchain.py')
st = importlib.util.module_from_spec(spec)
spec.loader.exec_module(st)


def from_sources(directory, url, ref):
    name = url.rstrip('/').rsplit('/', 1)[1].removesuffix('.git')
    print(f'+ {name} ({ref}) from {sources}', flush=True)
    shutil.copytree(sources / name, directory, symlinks=True, dirs_exist_ok=True)


st.git_checkout = from_sources
host = st.host_tools()
clt, xctoolchain = prefix / 'CommandLineTools/usr', prefix / 'XcodeDefault.xctoolchain/usr'
include = clt.parent / 'SDKs/MacOSX.sdk/usr/include'
for names, directory in ((st.CLT_SHIMS, clt / 'bin'), (st.USR_BIN_SHIMS, prefix / 'bin')):
    directory.mkdir(parents=True, exist_ok=True)
    for name in names:
        shutil.copyfile(linux / name, directory / name)
        (directory / name).chmod(0o755)
st.cctools(clt, include, work, jobs, host)
st.mig(clt, include, work, host)
st.iig(xctoolchain, work, host)
st.host_cc(clt, include, host)
for tool in (clt / 'bin/ld', clt / 'bin/libtool', clt / 'bin/otool', clt / 'libexec/migcom', clt / 'bin/xnu-host-cc',
             xctoolchain / 'bin/iig'):
    if not tool.exists():
        sys.exit(f'tools.py: {tool} missing')
