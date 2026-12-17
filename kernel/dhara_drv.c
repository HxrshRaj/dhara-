// SPDX-License-Identifier: GPL-2.0
/*
 * dhara_drv.c - the dhara packet ring buffer as a Linux character device.
 *
 * /dev/dhara is a fixed-size ring of struct dhara_packet slots (see
 * include/dhara_ioctl.h), the in-kernel counterpart of ringbuffer.c:
 *
 *   - a mutex guards head/tail/count and the counters (it is held across
 *     copy_to_user/copy_from_user, which may fault and sleep, so it must
 *     be a sleeping lock rather than a spinlock);
 *   - two wait queues replace the user-space condition variables:
 *     readers sleep on read_wq while the ring is empty, writers sleep on
 *     write_wq while it is full;
 *   - O_NONBLOCK callers get -EAGAIN instead of sleeping;
 *   - poll() reports EPOLLIN when a packet is queued and EPOLLOUT when a
 *     slot is free.
 *
 * read()/write() move whole packets only: the length must be a non-zero
 * multiple of DHARA_PACKET_SIZE. A call transfers as many packets as are
 * available (read) or fit (write), at least one, like a pipe.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#include "../include/dhara_ioctl.h"

#define DHARA_NAME         "dhara"
#define DHARA_MAX_CAPACITY 65536u

static unsigned int capacity = 64;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring size in packets (1..65536, default 64)");

struct dhara_dev {
	struct dhara_packet *slots;
	u32 cap;
	u32 head;   /* next slot to read */
	u32 tail;   /* next slot to write */
	u32 count;  /* occupied slots */

	struct mutex lock;          /* guards everything above and st */
	wait_queue_head_t read_wq;  /* readers wait here while empty */
	wait_queue_head_t write_wq; /* writers wait here while full */
	struct dhara_stats st;
	atomic_t open_count;

	dev_t devt;
	struct cdev cdev;
	struct class *cls;
	struct device *dev;
};

static struct dhara_dev dhara;

/* ------------------------------------------------------------------ */
/* file operations                                                    */
/* ------------------------------------------------------------------ */

static int dhara_open(struct inode *inode, struct file *file)
{
	struct dhara_dev *d = container_of(inode->i_cdev, struct dhara_dev, cdev);

	file->private_data = d;
	atomic_inc(&d->open_count);
	return nonseekable_open(inode, file);
}

static int dhara_release(struct inode *inode, struct file *file)
{
	struct dhara_dev *d = file->private_data;

	atomic_dec(&d->open_count);
	return 0;
}

static ssize_t dhara_read(struct file *file, char __user *buf, size_t len,
			  loff_t *ppos)
{
	struct dhara_dev *d = file->private_data;
	u32 want, n, first, second;
	ssize_t ret;

	if (len < DHARA_PACKET_SIZE || len % DHARA_PACKET_SIZE)
		return -EINVAL;
	want = (u32)min_t(size_t, len / DHARA_PACKET_SIZE, DHARA_MAX_CAPACITY);

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	while (d->count == 0) {
		if (file->f_flags & O_NONBLOCK) {
			d->st.read_eagain++;
			mutex_unlock(&d->lock);
			return -EAGAIN;
		}
		d->st.read_waits++;
		mutex_unlock(&d->lock);
		if (wait_event_interruptible(d->read_wq, READ_ONCE(d->count) > 0))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
	}

	n = min(want, d->count);
	first = min(n, d->cap - d->head);
	second = n - first;

	/* Nothing is consumed unless it reached user space. */
	if (copy_to_user(buf, &d->slots[d->head],
			 (size_t)first * DHARA_PACKET_SIZE)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	if (second && copy_to_user(buf + (size_t)first * DHARA_PACKET_SIZE,
				   &d->slots[0],
				   (size_t)second * DHARA_PACKET_SIZE))
		n = first; /* deliver the first chunk only */

	d->head = (d->head + n) % d->cap;
	d->count -= n;
	d->st.packets_read += n;
	ret = (ssize_t)n * DHARA_PACKET_SIZE;

out_unlock:
	mutex_unlock(&d->lock);
	if (ret > 0)
		wake_up_interruptible(&d->write_wq);
	return ret;
}

static ssize_t dhara_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *ppos)
{
	struct dhara_dev *d = file->private_data;
	u32 want, n, first, second;
	ssize_t ret;

	if (len < DHARA_PACKET_SIZE || len % DHARA_PACKET_SIZE)
		return -EINVAL;
	want = (u32)min_t(size_t, len / DHARA_PACKET_SIZE, DHARA_MAX_CAPACITY);

	if (mutex_lock_interruptible(&d->lock))
		return -ERESTARTSYS;

	while (d->count == d->cap) {
		if (file->f_flags & O_NONBLOCK) {
			d->st.write_eagain++;
			mutex_unlock(&d->lock);
			return -EAGAIN;
		}
		d->st.write_waits++;
		mutex_unlock(&d->lock);
		if (wait_event_interruptible(d->write_wq,
					     READ_ONCE(d->count) < d->cap))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&d->lock))
			return -ERESTARTSYS;
	}

	n = min(want, d->cap - d->count);
	first = min(n, d->cap - d->tail);
	second = n - first;

	/* The tail only advances over slots that were fully copied in. */
	if (copy_from_user(&d->slots[d->tail], buf,
			   (size_t)first * DHARA_PACKET_SIZE)) {
		ret = -EFAULT;
		goto out_unlock;
	}
	if (second && copy_from_user(&d->slots[0],
				     buf + (size_t)first * DHARA_PACKET_SIZE,
				     (size_t)second * DHARA_PACKET_SIZE))
		n = first;

	d->tail = (d->tail + n) % d->cap;
	d->count += n;
	if (d->count > d->st.high_watermark)
		d->st.high_watermark = d->count;
	d->st.packets_written += n;
	ret = (ssize_t)n * DHARA_PACKET_SIZE;

out_unlock:
	mutex_unlock(&d->lock);
	if (ret > 0)
		wake_up_interruptible(&d->read_wq);
	return ret;
}

static __poll_t dhara_poll(struct file *file, poll_table *wait)
{
	struct dhara_dev *d = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &d->read_wq, wait);
	poll_wait(file, &d->write_wq, wait);

	mutex_lock(&d->lock);
	if (d->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (d->count < d->cap)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&d->lock);

	return mask;
}

static long dhara_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct dhara_dev *d = file->private_data;
	void __user *uarg = (void __user *)arg;
	struct dhara_stats snap;

	switch (cmd) {
	case DHARA_IOC_GET_STATS:
		mutex_lock(&d->lock);
		snap = d->st;
		snap.capacity = d->cap;
		snap.count = d->count;
		mutex_unlock(&d->lock);
		snap.open_count = (u32)atomic_read(&d->open_count);
		if (copy_to_user(uarg, &snap, sizeof(snap)))
			return -EFAULT;
		return 0;

	case DHARA_IOC_RESET:
		mutex_lock(&d->lock);
		d->head = 0;
		d->tail = 0;
		d->count = 0;
		memset(&d->st, 0, sizeof(d->st));
		mutex_unlock(&d->lock);
		/* Every slot is free now: let blocked writers proceed. */
		wake_up_interruptible(&d->write_wq);
		pr_info("ring reset\n");
		return 0;

	case DHARA_IOC_GET_CAPACITY:
		return put_user(d->cap, (__u32 __user *)uarg);

	default:
		return -ENOTTY;
	}
}

static const struct file_operations dhara_fops = {
	.owner          = THIS_MODULE,
	.open           = dhara_open,
	.release        = dhara_release,
	.read           = dhara_read,
	.write          = dhara_write,
	.poll           = dhara_poll,
	.unlocked_ioctl = dhara_ioctl,
	.compat_ioctl   = compat_ptr_ioctl, /* struct layout is 32/64-bit clean */
};

/* ------------------------------------------------------------------ */
/* sysfs: /sys/class/dhara/dhara/{capacity,count,...}                 */
/* ------------------------------------------------------------------ */

#define DHARA_ATTR_RO(_name, _expr)                                       \
static ssize_t _name##_show(struct device *dev,                           \
			    struct device_attribute *attr, char *buf)     \
{                                                                         \
	struct dhara_dev *d = dev_get_drvdata(dev);                       \
	unsigned long long v;                                             \
									  \
	mutex_lock(&d->lock);                                             \
	v = (unsigned long long)(_expr);                                  \
	mutex_unlock(&d->lock);                                           \
	return sysfs_emit(buf, "%llu\n", v);                              \
}                                                                         \
static DEVICE_ATTR_RO(_name)

DHARA_ATTR_RO(capacity, d->cap);
DHARA_ATTR_RO(count, d->count);
DHARA_ATTR_RO(high_watermark, d->st.high_watermark);
DHARA_ATTR_RO(packets_written, d->st.packets_written);
DHARA_ATTR_RO(packets_read, d->st.packets_read);
DHARA_ATTR_RO(write_waits, d->st.write_waits);
DHARA_ATTR_RO(read_waits, d->st.read_waits);
DHARA_ATTR_RO(write_eagain, d->st.write_eagain);
DHARA_ATTR_RO(read_eagain, d->st.read_eagain);

static struct attribute *dhara_attrs[] = {
	&dev_attr_capacity.attr,
	&dev_attr_count.attr,
	&dev_attr_high_watermark.attr,
	&dev_attr_packets_written.attr,
	&dev_attr_packets_read.attr,
	&dev_attr_write_waits.attr,
	&dev_attr_read_waits.attr,
	&dev_attr_write_eagain.attr,
	&dev_attr_read_eagain.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dhara);

/* ------------------------------------------------------------------ */
/* module init / exit                                                 */
/* ------------------------------------------------------------------ */

static int __init dhara_init(void)
{
	struct dhara_dev *d = &dhara;
	int ret;

	if (capacity == 0 || capacity > DHARA_MAX_CAPACITY) {
		pr_err("capacity=%u out of range (1..%u)\n", capacity,
		       DHARA_MAX_CAPACITY);
		return -EINVAL;
	}

	d->slots = kvcalloc(capacity, sizeof(*d->slots), GFP_KERNEL);
	if (!d->slots)
		return -ENOMEM;
	d->cap = capacity;
	mutex_init(&d->lock);
	init_waitqueue_head(&d->read_wq);
	init_waitqueue_head(&d->write_wq);
	atomic_set(&d->open_count, 0);

	ret = alloc_chrdev_region(&d->devt, 0, 1, DHARA_NAME);
	if (ret) {
		pr_err("alloc_chrdev_region failed: %d\n", ret);
		goto err_free;
	}

	cdev_init(&d->cdev, &dhara_fops);
	d->cdev.owner = THIS_MODULE;
	ret = cdev_add(&d->cdev, d->devt, 1);
	if (ret) {
		pr_err("cdev_add failed: %d\n", ret);
		goto err_region;
	}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	d->cls = class_create(DHARA_NAME);
#else
	d->cls = class_create(THIS_MODULE, DHARA_NAME);
#endif
	if (IS_ERR(d->cls)) {
		ret = PTR_ERR(d->cls);
		pr_err("class_create failed: %d\n", ret);
		goto err_cdev;
	}

	d->dev = device_create_with_groups(d->cls, NULL, d->devt, d,
					   dhara_groups, DHARA_NAME);
	if (IS_ERR(d->dev)) {
		ret = PTR_ERR(d->dev);
		pr_err("device_create failed: %d\n", ret);
		goto err_class;
	}

	pr_info("loaded: /dev/%s major=%d minor=%d capacity=%u packets (%u bytes each)\n",
		DHARA_NAME, MAJOR(d->devt), MINOR(d->devt), d->cap,
		DHARA_PACKET_SIZE);
	return 0;

err_class:
	class_destroy(d->cls);
err_cdev:
	cdev_del(&d->cdev);
err_region:
	unregister_chrdev_region(d->devt, 1);
err_free:
	kvfree(d->slots);
	return ret;
}

static void __exit dhara_exit(void)
{
	struct dhara_dev *d = &dhara;

	device_destroy(d->cls, d->devt);
	class_destroy(d->cls);
	cdev_del(&d->cdev);
	unregister_chrdev_region(d->devt, 1);
	pr_info("unloaded: written=%llu read=%llu high_watermark=%u\n",
		d->st.packets_written, d->st.packets_read,
		d->st.high_watermark);
	kvfree(d->slots);
}

module_init(dhara_init);
module_exit(dhara_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Harsh Raj");
MODULE_DESCRIPTION("dhara: packet ring buffer exposed as /dev/dhara");
