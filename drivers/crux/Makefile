# SPDX-License-Identifier: GPL-2.0
#
# crux / SM8150 专用驱动
#
obj-$(CONFIG_CRUX_ESOC)		+= crux_esoc.o
obj-$(CONFIG_MSM_NPU)		+= npu/
obj-$(CONFIG_NPUCC_SM8150)	+= npucc-sm8150.o
obj-$(CONFIG_CRUX_X50_TIMING)	+= crux_x50_timing.o
obj-$(CONFIG_CRUX_RPMH_WATCH)	+= rpmh-watch.o
ccflags-y += -I$(srctree)/drivers/clk/qcom
