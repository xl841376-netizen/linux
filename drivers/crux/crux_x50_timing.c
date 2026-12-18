// SPDX-License-Identifier: GPL-2.0-only
/*
 * crux_x50_timing - X50 boot/event timing observations.
 *
 * The esoc driver emits CRUX_ESOC_EVT_* notifications; this module records
 * per-phase counts/timestamps and exports:
 *   /proc/crux_x50_timing        - one-line pending event bitmap
 *   /proc/crux_x50_timing_marks  - per-mark counts and ms since base
 *
 * It never touches GPIO ownership.
 */
#include <linux/module.h>
#include <linux/bitops.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/ktime.h>
#include <linux/crux_esoc.h>

struct x50_timing {
	struct platform_device *pdev;
	struct mutex lock;
	spinlock_t ev_lock;
	unsigned long ev_bits;
	u32 ev_seq;
	ktime_t ts[6];
	u32 count[6];
	u32 pon_count;
	int gpio_status;
	int gpio_pblrdy;
	struct proc_dir_entry *marks_de;
};

static struct x50_timing *g_t;

static const char * const evt_names[8] = {
	"PON_SUCCESS", "POWER_ON", "POWER_OFF", "IMG_XFER_DONE",
	"BOOT_FAIL", "MDM_CRASH", "UNEXPECTED_RESET", "COOLDOWN",
};

static const char * const mark_names[6] = {
	"pblrdy", "status", "mission", "fail", "cooldown", "",
};

static int x50_esoc_evt(struct notifier_block *nb, unsigned long evt,
			void *data)
{
	struct x50_timing *t = g_t;
	unsigned long flags;
	ktime_t now;
	u32 bit = 0;
	int mark = -1;

	if (!t)
		return NOTIFY_DONE;

	now = ktime_get();
	switch (evt) {
	case CRUX_ESOC_EVT_RUN_STATE:
		bit = BIT(0);
		mark = 1;
		t->pon_count++;
		break;
	case CRUX_ESOC_EVT_UNEXPECTED_RESET:
		bit = BIT(6);
		mark = 1;
		break;
	case CRUX_ESOC_EVT_ERR_FATAL:
		mark = 3;
		break;
	case CRUX_ESOC_EVT_POWER_ON:
		bit = BIT(1);
		mark = 1;
		break;
	case CRUX_ESOC_EVT_POWER_OFF:
		bit = BIT(2);
		mark = 1;
		break;
	case CRUX_ESOC_EVT_BOOT_DONE:
		mark = 2;
		break;
	case CRUX_ESOC_EVT_BOOT_FAIL:
		bit = BIT(4);
		mark = 3;
		break;
	case CRUX_ESOC_EVT_IMG_XFER_DONE:
		bit = BIT(3);
		mark = 0;
		break;
	case CRUX_ESOC_EVT_MDM_CRASH:
		bit = BIT(5);
		mark = 3;
		break;
	case CRUX_ESOC_EVT_COOLDOWN_QUEUED:
		bit = BIT(7);
		mark = 4;
		break;
	default:
		break;
	}

	if (mark >= 0) {
		t->count[mark]++;
		t->ts[mark] = now;
	}
	spin_lock_irqsave(&t->ev_lock, flags);
	t->ev_bits |= bit;
	t->ev_seq++;
	spin_unlock_irqrestore(&t->ev_lock, flags);
	return NOTIFY_DONE;
}

static struct notifier_block x50_evt_nb = {
	.notifier_call = x50_esoc_evt,
};

static ssize_t x50_evt_read(struct file *file, char __user *ubuf, size_t cnt,
			    loff_t *ppos)
{
	struct x50_timing *t = pde_data(file_inode(file));
	unsigned long flags;
	unsigned long bits;
	char buf[160];
	int len, i, n;
	size_t off = *ppos;

	if (!t)
		return -ENODEV;

	spin_lock_irqsave(&t->ev_lock, flags);
	bits = t->ev_bits;
	t->ev_bits = 0;
	spin_unlock_irqrestore(&t->ev_lock, flags);

	n = scnprintf(buf, sizeof(buf), "evt");
	if (!bits) {
		n += scnprintf(buf + n, sizeof(buf) - n, " none");
	} else {
		for (i = 0; i < 8; i++) {
			if (!(bits & BIT(i)))
				continue;
			n += scnprintf(buf + n, sizeof(buf) - n, " %s",
				       evt_names[i]);
		}
	}
	len = scnprintf(buf + n, sizeof(buf) - n, "\n") + n;

	if (off >= len)
		return 0;
	if (cnt > len - off)
		cnt = len - off;
	if (copy_to_user(ubuf, buf + off, cnt))
		return -EFAULT;
	*ppos += cnt;
	return cnt;
}

static ssize_t x50_proc_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct x50_timing *t = pde_data(file_inode(file));
	char buf[96], name[24];
	int a, b, i;

	if (!t)
		return -ENODEV;
	if (count == 0 || count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, count))
		return -EFAULT;
	buf[count] = '\0';

	if (!strncmp(buf, "reset", 5)) {
		mutex_lock(&t->lock);
		memset(t->count, 0, sizeof(t->count));
		memset(t->ts, 0, sizeof(t->ts));
		t->pon_count = 0;
		t->gpio_status = -1;
		t->gpio_pblrdy = -1;
		mutex_unlock(&t->lock);
		return count;
	}
	if (sscanf(buf, "gpio %d %d", &a, &b) == 2) {
		mutex_lock(&t->lock);
		t->gpio_status = a;
		t->gpio_pblrdy = b;
		mutex_unlock(&t->lock);
		return count;
	}
	if (sscanf(buf, "mark %23s", name) == 1) {
		for (i = 0; i < 5; i++) {
			if (!strcmp(name, mark_names[i])) {
				mutex_lock(&t->lock);
				t->count[i]++;
				t->ts[i] = ktime_get();
				mutex_unlock(&t->lock);
				return count;
			}
		}
	}
	return -EINVAL;
}

static int x50_marks_show(struct seq_file *m, void *v)
{
	struct x50_timing *t = m->private;
	ktime_t base = t->ts[0];
	int i;

	mutex_lock(&t->lock);
	for (i = 0; i < 5; i++) {
		s64 delta = -1;

		if (t->ts[i] && base)
			delta = ktime_ms_delta(t->ts[i], base);
		seq_printf(m, "%s: count=%u pon_delta_ms=%lld\n",
			   mark_names[i], t->count[i], delta);
	}
	seq_printf(m, "pon: count=%u\n", t->pon_count);
	seq_printf(m, "gpio_status: %d\n", t->gpio_status);
	seq_printf(m, "gpio_pblrdy: %d\n", t->gpio_pblrdy);
	seq_puts(m, "note: this module never touches GPIO ownership\n");
	mutex_unlock(&t->lock);
	return 0;
}

static int x50_marks_open(struct inode *inode, struct file *file)
{
	return single_open(file, x50_marks_show, pde_data(inode));
}

static const struct proc_ops x50_proc_ops = {
	.proc_read = x50_evt_read,
	.proc_write = x50_proc_write,
	.proc_lseek = default_llseek,
};

static const struct proc_ops x50_marks_ops = {
	.proc_open = x50_marks_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int x50_timing_probe(struct platform_device *pdev)
{
	struct x50_timing *t;

	t = devm_kzalloc(&pdev->dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;

	mutex_init(&t->lock);
	spin_lock_init(&t->ev_lock);
	t->gpio_status = -1;
	t->gpio_pblrdy = -1;
	t->pdev = pdev;

	if (!proc_create_data("crux_x50_timing", 0644, NULL, &x50_proc_ops, t)) {
		dev_err(&pdev->dev, "proc_create failed\n");
		return -ENOMEM;
	}
	t->marks_de = proc_create_data("crux_x50_timing_marks", 0444, NULL,
				       &x50_marks_ops, t);
	if (!t->marks_de)
		dev_warn(&pdev->dev, "marks proc_create failed\n");

	platform_set_drvdata(pdev, t);
	g_t = t;
	if (crux_esoc_register_notifier(&x50_evt_nb))
		dev_info(&pdev->dev, "esoc not ready, marks via proc only\n");
	dev_info(&pdev->dev, "crux_x50_timing: ready (zero-wait, zero-gpio)\n");
	return 0;
}

static void x50_timing_remove(struct platform_device *pdev)
{
	struct x50_timing *t = platform_get_drvdata(pdev);

	crux_esoc_unregister_notifier(&x50_evt_nb);
	remove_proc_entry("crux_x50_timing", NULL);
	if (t->marks_de)
		remove_proc_entry("crux_x50_timing_marks", NULL);
	g_t = NULL;
}

static const struct of_device_id x50_timing_of_match[] = {
	{ .compatible = "crux,x50-timing" },
	{ }
};
MODULE_DEVICE_TABLE(of, x50_timing_of_match);

static struct platform_driver x50_timing_driver = {
	.probe = x50_timing_probe,
	.remove = x50_timing_remove,
	.driver = {
		.name = "crux-x50-timing",
		.of_match_table = x50_timing_of_match,
	},
};
module_platform_driver(x50_timing_driver);

MODULE_DESCRIPTION("crux X50 timing/event observation");
MODULE_AUTHOR("crux bring-up");
MODULE_LICENSE("GPL");
