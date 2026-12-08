#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/mutex.h>

#include "aesdchar.h"
#include "aesd_ioctl.h"

int aesd_major = 0;
int aesd_minor = 0;

MODULE_AUTHOR("TimBLukas");
MODULE_LICENSE("Dual BSD/GPL");

struct aesd_dev aesd_device;

/* Prototypes are required before aesd_fops references these functions. */
static int aesd_open(struct inode *inode, struct file *filp);
static int aesd_release(struct inode *inode, struct file *filp);
static ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
                         loff_t *f_pos);
static ssize_t aesd_write(struct file *filp, const char __user *buf,
                          size_t count, loff_t *f_pos);
static loff_t aesd_llseek(struct file *fp, loff_t offset, int whence);
static long aesd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg);

static int aesd_open(struct inode *inode, struct file *filp)
{
    struct aesd_dev *dev;

    PDEBUG("open");

    dev = container_of(inode->i_cdev, struct aesd_dev, cdev);
    filp->private_data = dev;

    return 0;
}

static int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    return 0;
}

static ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
                         loff_t *f_pos)
{
    struct aesd_dev *dev = filp->private_data;
    struct aesd_buffer_entry *entry;
    size_t entry_off = 0;
    size_t bytes;
    ssize_t retval = 0;

    PDEBUG("read %zu bytes with offset %lld", count, *f_pos);

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    entry = aesd_circular_buffer_find_entry_offset_for_fpos(
        &dev->circular_buffer, *f_pos, &entry_off);

    if (!entry)
        goto out;

    bytes = entry->size - entry_off;
    if (bytes > count)
        bytes = count;

    if (copy_to_user(buf, entry->buffptr + entry_off, bytes)) {
        retval = -EFAULT;
        goto out;
    }

    *f_pos += bytes;
    retval = bytes;

out:
    mutex_unlock(&dev->lock);
    return retval;
}

static ssize_t aesd_write(struct file *filp, const char __user *buf,
                          size_t count, loff_t *f_pos)
{
    struct aesd_dev *dev = filp->private_data;
    ssize_t retval = -ENOMEM;
    size_t old_size;
    char *newbuf;

    PDEBUG("write %zu bytes with offset %lld", count, *f_pos);

    if (count == 0)
        return 0;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    old_size = dev->write_buffer.size;

    newbuf = krealloc(dev->write_buffer.buffptr,
                      old_size + count, GFP_KERNEL);
    if (!newbuf)
        goto out;

    dev->write_buffer.buffptr = newbuf;

    if (copy_from_user(newbuf + old_size, buf, count)) {
        retval = -EFAULT;
        goto out;
    }

    dev->write_buffer.size = old_size + count;

    /*
     * A completed command is added to the circular buffer when a newline
     * arrives. This retains an incomplete command across write() calls.
     *
     * This implementation assumes each write() contains at most one
     * newline-terminated command, matching the original implementation.
     */
    if (memchr(newbuf + old_size, '\n', count)) {
        if (dev->circular_buffer.full) {
            struct aesd_buffer_entry *oldest;

            oldest = &dev->circular_buffer.entry[
                dev->circular_buffer.in_offs
            ];
            kfree(oldest->buffptr);
        }

        aesd_circular_buffer_add_entry(&dev->circular_buffer,
                                       &dev->write_buffer);

        /* Ownership of the completed buffer moved to the circular buffer. */
        dev->write_buffer.buffptr = NULL;
        dev->write_buffer.size = 0;
    }

    retval = count;

out:
    mutex_unlock(&dev->lock);
    return retval;
}

static loff_t aesd_total_size(struct aesd_dev *dev)
{
    struct aesd_buffer_entry *entry;
    uint8_t index;
    loff_t total = 0;

    AESD_CIRCULAR_BUFFER_FOREACH(entry, &dev->circular_buffer, index) {
        total += entry->size;
    }

    return total;
}

static loff_t aesd_llseek(struct file *fp, loff_t offset, int whence)
{
    struct aesd_dev *dev = fp->private_data;
    loff_t newpos;

    if (mutex_lock_interruptible(&dev->lock))
        return -ERESTARTSYS;

    newpos = fixed_size_llseek(fp, offset, whence,
                               aesd_total_size(dev));

    mutex_unlock(&dev->lock);
    return newpos;
}

static long aesd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
    struct aesd_dev *dev = filp->private_data;
    struct aesd_circular_buffer *cb = &dev->circular_buffer;
    struct aesd_seekto seekto;
    unsigned int stored;
    unsigned int i;
    loff_t newpos = 0;
    long retval = 0;

    if (_IOC_TYPE(cmd) != AESDCHAR_IOC_MAGIC ||
        _IOC_NR(cmd) > AESDCHAR_IOC_MAXNR)
        return -ENOTTY;

    switch (cmd) {
    case AESDCHAR_IOCSEEKTO:
        if (copy_from_user(&seekto, (const void __user *)arg,
                           sizeof(seekto)))
            return -EFAULT;

        if (mutex_lock_interruptible(&dev->lock))
            return -ERESTARTSYS;

        /* Number of completed commands currently stored in the buffer. */
        if (cb->full) {
            stored = AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
        } else {
            stored = (cb->in_offs +
                      AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED -
                      cb->out_offs) %
                     AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
        }

        /*
         * Validate the command index before using it to index the circular
         * buffer. The offset must be within the selected entry.
         */
        if (seekto.write_cmd >= stored ||
            seekto.write_cmd_offset >= cb->entry[
                (cb->out_offs + seekto.write_cmd) %
                AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED
            ].size) {
            retval = -EINVAL;
        } else {
            /* Sum the sizes of all commands preceding the requested one. */
            for (i = 0; i < seekto.write_cmd; i++) {
                newpos += cb->entry[
                    (cb->out_offs + i) %
                    AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED
                ].size;
            }

            newpos += seekto.write_cmd_offset;
            filp->f_pos = newpos;
        }

        mutex_unlock(&dev->lock);
        break;

    default:
        return -ENOTTY;
    }

    return retval;
}

static const struct file_operations aesd_fops = {
    .owner          = THIS_MODULE,
    .read            = aesd_read,
    .write           = aesd_write,
    .open             = aesd_open,
    .release          = aesd_release,
    .llseek           = aesd_llseek,
    .unlocked_ioctl   = aesd_ioctl,
};

static int aesd_setup_cdev(struct aesd_dev *dev)
{
    int err;
    dev_t devno = MKDEV(aesd_major, aesd_minor);

    cdev_init(&dev->cdev, &aesd_fops);
    dev->cdev.owner = THIS_MODULE;

    err = cdev_add(&dev->cdev, devno, 1);
    if (err)
        printk(KERN_ERR "Error %d adding aesd cdev\n", err);

    return err;
}

static int __init aesd_init_module(void)
{
    dev_t dev = 0;
    int result;

    result = alloc_chrdev_region(&dev, aesd_minor, 1, "aesdchar");
    if (result < 0) {
        printk(KERN_WARNING "Can't get major number\n");
        return result;
    }

    aesd_major = MAJOR(dev);

    memset(&aesd_device, 0, sizeof(struct aesd_dev));

    mutex_init(&aesd_device.lock);
    aesd_circular_buffer_init(&aesd_device.circular_buffer);

    result = aesd_setup_cdev(&aesd_device);
    if (result) {
        unregister_chrdev_region(dev, 1);
        mutex_destroy(&aesd_device.lock);
    }

    return result;
}

static void __exit aesd_cleanup_module(void)
{
    dev_t devno = MKDEV(aesd_major, aesd_minor);
    struct aesd_buffer_entry *entry;
    uint8_t index;

    cdev_del(&aesd_device.cdev);

    AESD_CIRCULAR_BUFFER_FOREACH(entry, &aesd_device.circular_buffer, index) {
        kfree(entry->buffptr);
    }

    kfree(aesd_device.write_buffer.buffptr);

    mutex_destroy(&aesd_device.lock);
    unregister_chrdev_region(devno, 1);
}

module_init(aesd_init_module);
module_exit(aesd_cleanup_module);
