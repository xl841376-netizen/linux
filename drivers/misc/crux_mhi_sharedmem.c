// SPDX-License-Identifier: GPL-2.0-only
/*
 * crux_mhi_sharedmem - expose the X50 MHI shared memory region to userspace.
 *
 * The reserved-memory node mhi-region@a3c00000 is mapped read/write by the
 * EFS responder through /dev/crux_mhi_shm.  The ioctl returns the physical
 * base/size so userspace can also pass the address to the X50.
 */
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/uaccess.h>

struct crux_mhi_shm_info {
	u64 phys;
	u64 size;
};

#define CRUX_MHI_SHM_GET_INFO _IOR(0x51, 1, struct crux_mhi_shm_info)

static struct {
	phys_addr_t phys;
	size_t size;
} shm;

static int crux_mhi_shm_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long len = vma->vm_end - vma->vm_start;
	int ret;

	if (!shm.size)
		return -ENODEV;
	if (len > shm.size) {
		pr_err("crux_mhi_shm: mmap size %lu > region size %zu\n",
		       len, shm.size);
		return -EINVAL;
	}

	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	ret = remap_pfn_range(vma, vma->vm_start,
			      (shm.phys >> PAGE_SHIFT) + vma->vm_pgoff,
			      len, vma->vm_page_prot);
	if (ret) {
		pr_err("crux_mhi_shm: remap_pfn_range failed\n");
		return -EAGAIN;
	}
	pr_info("crux_mhi_shm: mmap ok phys=0x%llx size=%lu\n",
		(unsigned long long)shm.phys, len);
	return 0;
}

static long crux_mhi_shm_ioctl(struct file *file, unsigned int cmd,
			       unsigned long arg)
{
	struct crux_mhi_shm_info info = {
		.phys = shm.phys,
		.size = shm.size,
	};

	if (cmd != CRUX_MHI_SHM_GET_INFO)
		return -ENOTTY;
	if (copy_to_user((void __user *)arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static const struct file_operations crux_mhi_shm_fops = {
	.owner = THIS_MODULE,
	.mmap = crux_mhi_shm_mmap,
	.unlocked_ioctl = crux_mhi_shm_ioctl,
	.compat_ioctl = crux_mhi_shm_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice crux_mhi_shm_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "crux_mhi_shm",
	.fops = &crux_mhi_shm_fops,
};

static int __init crux_mhi_shm_init(void)
{
	struct device_node *np;
	struct resource res;
	int ret;

	np = of_find_node_by_path("/reserved-memory/mhi-region@a3c00000");
	if (!np) {
		pr_info("crux_mhi_shm: mhi-region@a3c00000 not found, driver idle\n");
		return 0;
	}
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret) {
		pr_err("crux_mhi_shm: read reg failed %d\n", ret);
		return 0;
	}
	shm.phys = res.start;
	shm.size = resource_size(&res);
	pr_info("crux_mhi_shm: mhi_region phys=0x%llx size=0x%zx\n",
		(unsigned long long)shm.phys, shm.size);

	ret = misc_register(&crux_mhi_shm_dev);
	if (ret) {
		pr_err("crux_mhi_shm: misc_register failed %d\n", ret);
		shm.size = 0;
		return ret;
	}
	pr_info("crux_mhi_shm: /dev/%s ready\n", crux_mhi_shm_dev.name);
	return 0;
}

static void __exit crux_mhi_shm_exit(void)
{
	if (shm.size)
		misc_deregister(&crux_mhi_shm_dev);
}

module_init(crux_mhi_shm_init);
module_exit(crux_mhi_shm_exit);

MODULE_DESCRIPTION("Expose X50 mhi_region shared memory to userspace");
MODULE_AUTHOR("crux bring-up");
MODULE_LICENSE("GPL");
