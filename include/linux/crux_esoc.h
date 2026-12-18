/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CRUX_ESOC_H
#define _LINUX_CRUX_ESOC_H

#include <linux/notifier.h>
#include <linux/types.h>

struct pci_dev;

enum crux_esoc_evt {
	CRUX_ESOC_EVT_RUN_STATE = 0,
	CRUX_ESOC_EVT_UNEXPECTED_RESET,
	CRUX_ESOC_EVT_ERR_FATAL,
	CRUX_ESOC_EVT_POWER_ON,
	CRUX_ESOC_EVT_POWER_OFF,
	CRUX_ESOC_EVT_BOOT_DONE,
	CRUX_ESOC_EVT_BOOT_FAIL,
	CRUX_ESOC_EVT_IMG_XFER_DONE,
	CRUX_ESOC_EVT_MDM_CRASH,
	CRUX_ESOC_EVT_COOLDOWN_QUEUED,
	CRUX_ESOC_EVT_MAX,
};

int crux_esoc_register_notifier(struct notifier_block *nb);
int crux_esoc_unregister_notifier(struct notifier_block *nb);

/*
 * Snapshot of the current X50 power/boot state.
 * Returns false if the esoc device has not probed yet.
 */
bool crux_esoc_get_state(bool *powered, bool *mission, bool *mdm_ready);
bool qcom_pcie_x50_link_up(void);
int qcom_pcie_x50_bw_scale_dev(struct pci_dev *pdev, u16 speed, u16 width);

#endif
