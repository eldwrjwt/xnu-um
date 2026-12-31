# SPDX-License-Identifier: BSD-2-Clause-Patent
# The generic PCI slot (off unless --pci-slot is given; refused on arm64): ops on top of the slot's host half, which
# pcislot_host.c builds with the runtime's sandboxed helper spawn (umpci_host.c is included there, not built alone).
MODULE_SRCS += dev/pci/pcislot_module.c dev/pci/pcislot_host.c
MODULE_LDLIBS += -pthread
