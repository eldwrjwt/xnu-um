# SPDX-License-Identifier: BSD-2-Clause-Patent
# Virtual Apple SMC (P-SMC1..3): the hostops smc_read_key slot, for drivers/UMSMC and Apple's DSMOS kext.
# Inert unless XNU_UM_OSK_FILE or --smc is given. Unit test: make -C dev/smc test
MODULE_SRCS += dev/smc/smc.c dev/smc/smc_module.c
