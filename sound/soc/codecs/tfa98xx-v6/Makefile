# SPDX-License-Identifier: GPL-2.0
ccflags-y += -DOPLUS_ARCH_EXTENDS -D__linux__ \
	-Wno-error -Wno-unused-variable -Wno-unused-function \
	-Wno-misleading-indentation -Wno-format -Wno-missing-prototypes \
	-Wno-unused-but-set-variable -Wno-sometimes-uninitialized \
	-Wno-enum-conversion -Wno-int-conversion -Wno-incompatible-pointer-types

snd-soc-tfa98xx-v6-objs := tfa_container_v6.o tfa98xx_v6.o tfa_dsp_v6.o tfa_init_v6.o
obj-$(CONFIG_SND_SOC_SM8250) += snd-soc-tfa98xx-v6.o
