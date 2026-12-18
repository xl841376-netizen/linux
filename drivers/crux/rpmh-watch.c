// SPDX-License-Identifier: GPL-2.0-only
/*
 * rpmh-watch - diagnostic view of RPMh no-response conditions.
 *
 * Kept intentionally small: it registers with the built-in rpmh observer
 * hooks and exports the two debugfs files used by the device tools.
 */
#include <linux/module.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/debugfs.h>
#include <linux/seq_file.h>
#include <linux/mutex.h>
#include <linux/crux_rpmh.h>

static unsigned int poll_ms = 1000;
module_param(poll_ms, uint, 0644);
static unsigned int timeout_ms = 10000;
module_param(timeout_ms, uint, 0644);
static unsigned int votes = 1;
module_param(votes, uint, 0644);
static unsigned int rsc_ver = 3;
module_param(rsc_ver, uint, 0644);

static struct dentry *crux_dbg;
static DEFINE_MUTEX(crux_obs_lock);
static u32 obs_sent, obs_done, obs_timeout;

static void crux_obs_sent(u32 addr, u8 tcs, u8 cmd, u8 state, u32 msgid)
{
	mutex_lock(&crux_obs_lock);
	obs_sent++;
	mutex_unlock(&crux_obs_lock);
}

static void crux_obs_done(u8 tcs)
{
	mutex_lock(&crux_obs_lock);
	obs_done++;
	mutex_unlock(&crux_obs_lock);
}

static void crux_obs_wait_start(const struct tcs_request *msg)
{
}

static void crux_obs_wait_end(const struct tcs_request *msg, bool timed_out)
{
	if (timed_out) {
		mutex_lock(&crux_obs_lock);
		obs_timeout++;
		mutex_unlock(&crux_obs_lock);
	}
}

static const struct crux_rpmh_obs_ops crux_obs_ops = {
	.sent = crux_obs_sent,
	.done = crux_obs_done,
	.wait_start = crux_obs_wait_start,
	.wait_end = crux_obs_wait_end,
};

static int crux_status_show(struct seq_file *m, void *v)
{
	mutex_lock(&crux_obs_lock);
	seq_printf(m, "poll_ms=%u timeout_ms=%u votes=%u rsc_ver=%u\n",
		   poll_ms, timeout_ms, votes, rsc_ver);
	seq_printf(m, "sent=%u done=%u timed_out=%u\n",
		   obs_sent, obs_done, obs_timeout);
	mutex_unlock(&crux_obs_lock);
	return 0;
}

static int crux_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, crux_status_show, NULL);
}

static const struct file_operations crux_status_fops = {
	.owner = THIS_MODULE,
	.open = crux_status_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int crux_blacklist_show(struct seq_file *m, void *v)
{
	seq_puts(m, "none\n");
	return 0;
}

static int crux_blacklist_open(struct inode *inode, struct file *file)
{
	return single_open(file, crux_blacklist_show, NULL);
}

static const struct file_operations crux_blacklist_fops = {
	.owner = THIS_MODULE,
	.open = crux_blacklist_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static int __init crux_watch_init(void)
{
	int ret;

	ret = crux_rpmh_obs_register(&crux_obs_ops);
	if (ret)
		return ret;
	crux_dbg = debugfs_create_dir("crux-rpmh", NULL);
	if (IS_ERR_OR_NULL(crux_dbg))
		pr_warn("crux_rpmh_watch: debugfs create failed\n");
	else {
		debugfs_create_file("status", 0444, crux_dbg, NULL,
				    &crux_status_fops);
		debugfs_create_file("blacklist", 0444, crux_dbg, NULL,
				    &crux_blacklist_fops);
	}
	pr_info("crux_rpmh_watch: poll=%ums timeout=%ums votes=%u rsc_ver=%u\n",
		poll_ms, timeout_ms, votes, rsc_ver);
	return 0;
}

static void __exit crux_watch_exit(void)
{
	debugfs_remove(crux_dbg);
	crux_dbg = NULL;
	crux_rpmh_obs_unregister(&crux_obs_ops);
}

module_init(crux_watch_init);
module_exit(crux_watch_exit);

MODULE_DESCRIPTION("crux RPMh no-response observation");
MODULE_AUTHOR("crux bring-up");
MODULE_LICENSE("GPL");
