#include <linux/module.h>
#include <linux/tty.h>
#include <linux/miscdevice.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/kobject.h>
#include <linux/rcupdate.h>
#include <linux/rculist.h>
#include <linux/string.h>
#include <linux/errno.h>
#include "comm.h"
#include "memory.h"
#include "process.h"
#include "hwbp.h"

#define CHU_RANDOM_SUFFIX_LEN 8
static char chu_device_name[32] = {0};

static struct miscdevice misc;
static struct work_struct hide_work;
static atomic_t device_hidden = ATOMIC_INIT(0);

static char *auth_key;
module_param(auth_key, charp, 0400);

static bool hide_on_auth = true;
module_param(hide_on_auth, bool, 0400);

struct dispatch_file {
	bool verified;
};

static void generate_chu_device_name(void)
{
	int i;
	unsigned char random_bytes[CHU_RANDOM_SUFFIX_LEN];

	get_random_bytes(random_bytes, CHU_RANDOM_SUFFIX_LEN);

	chu_device_name[0] = 'c';
	chu_device_name[1] = 'h';
	chu_device_name[2] = 'u';

	for (i = 0; i < CHU_RANDOM_SUFFIX_LEN; i++)
		chu_device_name[3 + i] = 'a' + (random_bytes[i] % 26);

	chu_device_name[3 + CHU_RANDOM_SUFFIX_LEN] = '\0';
}

#define DEVICE_NAME chu_device_name

static void hide_device_work(struct work_struct *work)
{
	if (atomic_cmpxchg(&device_hidden, 0, 1) == 0)
		misc_deregister(&misc);
}

static int dispatch_open(struct inode *node, struct file *file)
{
	struct dispatch_file *priv;

	if (!capable(CAP_SYS_ADMIN) &&
	    !uid_eq(current_euid(), GLOBAL_ROOT_UID))
		return -EACCES;

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->verified = false;
	file->private_data = priv;
	return 0;
}

static int dispatch_close(struct inode *node, struct file *file)
{
	struct dispatch_file *priv = file->private_data;

	/* 进程退出/被强杀时，别把硬件断点留在内存里影响下一次启动。 */
	if (priv && priv->verified)
		hwbp_cleanup();

	kfree(file->private_data);
	file->private_data = NULL;
	return 0;
}

static long dispatch_ioctl(struct file *const file, unsigned int const cmd,
			   unsigned long const arg)
{
	struct dispatch_file *priv = file->private_data;

	if (!priv)
		return -EACCES;

	if (cmd == OP_INIT_KEY) {
		char key[0x100];
		const char *expected = auth_key;
		long copied;

		if (!expected || !expected[0])
			expected = DEV_AUTH_KEY;

		memset(key, 0, sizeof(key));
		copied = strncpy_from_user(key, (const char __user *)arg,
					   sizeof(key) - 1);
		if (copied < 0) {
			memzero_explicit(key, sizeof(key));
			return -EFAULT;
		}
		key[copied] = '\0';

		if (strcmp(key, expected)) {
			memzero_explicit(key, sizeof(key));
			return -EACCES;
		}
		memzero_explicit(key, sizeof(key));

		priv->verified = true;
		if (hide_on_auth)
			schedule_work(&hide_work);
		return 0;
	}

	if (!priv->verified)
		return -EACCES;

	switch (cmd) {
	case OP_READ_MEM: {
		COPY_MEMORY cm;

		if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
			return -EFAULT;
		if (!read_process_memory(cm.pid, cm.addr, cm.buffer, cm.size))
			return -EIO;
		return 0;
	}
	case OP_WRITE_MEM: {
		COPY_MEMORY cm;

		if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
			return -EFAULT;
		if (!write_process_memory(cm.pid, cm.addr, cm.buffer, cm.size))
			return -EIO;
		return 0;
	}
	case OP_MODULE_BASE: {
		MODULE_BASE mb;
		char name[0x100] = {0};
		long copied;

		if (copy_from_user(&mb, (void __user *)arg, sizeof(mb)))
			return -EFAULT;
		copied = strncpy_from_user(name, (const char __user *)mb.name,
					   sizeof(name) - 1);
		if (copied < 0)
			return -EFAULT;

		mb.base = getModuleBase(mb.pid, name);
		if (copy_to_user((void __user *)arg, &mb, sizeof(mb)))
			return -EFAULT;
		return 0;
	}
	case OP_GET_VERSION:
		/* 0x0901 = 直接写硬件 S3/S4/S5 的修复版；旧版 task_work 版会卡开火。 */
		return 0x0901;
	case OP_HWBP_ADD: {
		HW_BP_INFO hb;

		if (copy_from_user(&hb, (void __user *)arg, sizeof(hb)))
			return -EFAULT;
		return hwbp_add(&hb) ? 0 : -EINVAL;
	}
	case OP_HWBP_ENABLE: {
		HW_BP_INFO hb;

		if (copy_from_user(&hb, (void __user *)arg, sizeof(hb)))
			return -EFAULT;
		return hwbp_enable(&hb) ? 0 : -EINVAL;
	}
	case OP_HWBP_CLEAR:
		return hwbp_clear() ? 0 : -EIO;
	case OP_HWBP_DISABLE: {
		HW_BP_INFO hb;

		memset(&hb, 0, sizeof(hb));
		if (arg && copy_from_user(&hb, (void __user *)arg, sizeof(hb)))
			return -EFAULT;
		return hwbp_disable(&hb) ? 0 : -EIO;
	}
	case OP_HIDE_PROCESS:
	case OP_RECOVER_PROCESS:
		return -EOPNOTSUPP;
	case OP_HIDE_DEVICE:
		schedule_work(&hide_work);
		return 0;
	default:
		return -ENOTTY;
	}
}

struct file_operations dispatch_functions = {
	.owner = THIS_MODULE,
	.open = dispatch_open,
	.release = dispatch_close,
	.unlocked_ioctl = dispatch_ioctl,
};

static int __init driver_entry(void)
{
	int ret;

	INIT_WORK(&hide_work, hide_device_work);

	generate_chu_device_name();

	misc.minor = MISC_DYNAMIC_MINOR;
	misc.name = DEVICE_NAME;
	misc.fops = &dispatch_functions;
	misc.mode = 0600;

	ret = misc_register(&misc);
	if (ret)
		return ret;

	/* /proc/modules、/proc/kallsyms 和 module sysfs 都不再列出本模块。
	 * module_get_kallsym() 和 /proc/modules 都遍历 modules 链表；
	 * list_del_rcu() 对 kallsyms 的 RCU 遍历安全，模块不会被释放。
	 */
	list_del_rcu(&THIS_MODULE->list);

	kobject_del(&THIS_MODULE->mkobj.kobj);
	synchronize_rcu();

	return 0;
}

static void __exit driver_unload(void)
{
	cancel_work_sync(&hide_work);
	if (atomic_cmpxchg(&device_hidden, 0, 1) == 0)
		misc_deregister(&misc);

	hwbp_cleanup();
}

module_init(driver_entry);
module_exit(driver_unload);

/* 外部模块通常会置 TAINT_OOT_MODULE；这里只消除 OOT 位，
 * 未签名模块的 TAINT_UNSIGNED_MODULE 需要签名或内核关闭校验。
 */
MODULE_INFO(intree, "Y");
MODULE_LICENSE("GPL");
