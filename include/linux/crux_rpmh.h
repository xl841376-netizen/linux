/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_CRUX_RPMH_H
#define _LINUX_CRUX_RPMH_H

#include <linux/types.h>

struct tcs_request;

struct crux_rpmh_obs_ops {
	void (*sent)(u32 addr, u8 tcs, u8 cmd, u8 state, u32 msgid);
	void (*done)(u8 tcs);
	void (*wait_start)(const struct tcs_request *msg);
	void (*wait_end)(const struct tcs_request *msg, bool timed_out);
};

int crux_rpmh_obs_register(const struct crux_rpmh_obs_ops *ops);
void crux_rpmh_obs_unregister(const struct crux_rpmh_obs_ops *ops);
void crux_rpmh_obs_sent(u32 addr, u8 tcs, u8 cmd, u8 state, u32 msgid);
void crux_rpmh_obs_done(u8 tcs);
void crux_rpmh_obs_wait_start(const struct tcs_request *msg);
void crux_rpmh_obs_wait_end(const struct tcs_request *msg, bool timed_out);

#endif
