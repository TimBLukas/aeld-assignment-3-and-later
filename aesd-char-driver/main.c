#include <linux/module.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/slab.h>      /* kmalloc, krealloc, kfree */
#include <linux/string.h>    /* memset, memchr */
#include <linux/uaccess.h>   /* copy_to_user, copy_from_user */
#include <linux/errno.h>
#include "aesdchar.h"        /* Helper file for circular buffer */
#include "aesd_ioctl.h"      /* Helper file for IOCTL functionality */

int aesd_major = 0; // use dynamic major
int aesd_minor = 0;

MODULE_AUTHOR("TimBLukas");
MODULE_LICENSE("Dual BSD/GPL");

struct aesd_dev aesd_device;

int aesd_open(struct inode *inode, struct file *filp)
{
    struct aesd_dev *dev;

    PDEBUG("open");
    /* inode->i_cdev points at the cdev member inside aesd_dev */
    dev = container_of(inode->i_cdev, struct aesd_dev, cdev);
    filp->private_data = dev;
    return 0;
}

int aesd_release(struct inode *inode, struct file *filp)
{
    PDEBUG("release");
    /* nothing was allocated in open, so nothing to free */
    return 0;
}

ssize_t aesd_read(struct file *filp, char __user *buf, size_t count,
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
    if (!entry) {
        /* offset is past the end: EOF, retval stays 0 */
        goto out;
    }

    /* return at most the rest of this one entry; the caller loops */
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

ssize_t aesd_write(struct file *filp, const char __user *buf, size_t count,
                   loff_t *f_pos)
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

    /* grow the partial buffer (krealloc on NULL behaves like kmalloc) */
    newbuf = krealloc(dev->write_buffer.buffptr, old_size + count, GFP_KERNEL);
    if (!newbuf)
        goto out;               /* old buffer is still valid and still owned */
    dev->write_buffer.buffptr = newbuf;

    if (copy_from_user(newbuf + old_size, buf, count)) {
        retval = -EFAULT;       /* size not updated, so the extra bytes are ignored */
        goto out;
    }
    dev->write_buffer.size = old_size + count;

    /* only the new chunk can contain the newline: the old data had none */
    if (memchr(newbuf + old_size, '\n', count)) {
        /* buffer full: the add below overwrites the oldest entry, so free it first */
        if (dev->circular_buffer.full) {
            struct aesd_buffer_entry *oldest =
                &dev->circular_buffer.entry[dev->circular_buffer.in_offs];
            kfree(oldest->buffptr);
        }
        aesd_circular_buffer_add_entry(&dev->circular_buffer, &dev->write_buffer);

        /* ownership moved to the circular buffer: start fresh */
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

struct file_operations aesd_fops = {
    .owner   = THIS_MODULE,
    .read    = aesd_read,
    .write   = aesd_write,
    .open    = aesd_open,
    .release = aesd_release,
    .llseek  = aesd_llseek,
    .ioctl   = aesd_ioctl,
};

loff_t aesd_llseek(struct file* fp, loff_t offset, int whence)
{
	struct aesd_dev *dev = fp->private_data;
	loff_t newpos;
	
	if(mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;
		
	/* handles SEEK_SET, SEEK_CUR, SEEK_END, rejects position outside range
	* With -EINVAL, and updates f_pos on success */
	newpos = fixed_size_llseek(fp, offset, whence, aesd_total_size(dev));
	
	mutex_unlock(&dev->lock));
	return newpos;
}

long aesd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct aesd_dev *dev = filp->private_data;
	struct aesd_circular_buffer *cb = &dev->circular_buffer;
	struct aesd_seekto seekto;
	unsigned int stored, i;
	loff_t newpos = 0;
	long retval = 0;
	
	if (_IOC_TYPE(cmd) != AESD_IOC_MAGIC || _IOC_NR(cmd) > AESDCHAR_IOC_MAXNR)
		return -ENOTTY;
		
	switch (cmd)
	{
	case AESDCHAR_IOCSEEKTO:
		if(copy_from_user(&seekto, (const void __user*)arg, sizeof(seekto)))
			return -EFAULT;
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
			
		/* Num of currently stored commands */
		stored = cb->full ? AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED : 
							(cb->in_offs + AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED - cb->out_offs) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
		
		if (seekto.write_cmd >= stored >= stored || seekto.write_cmd_offset >= cb->entry[(cb->out_offs + seekto.write_cmd) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED].size)
		{
			retval = -EINVAL;
		}
		else
		{
			/* bytes of all commands before the target, then the offset inside it */
			for (i = 0; i < seekto.write_cmd; i++)
			{
				newpos += cb->entry[
					(cb->out_offs + i) % AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED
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


static int aesd_setup_cdev(struct aesd_dev *dev)
{
    int err, devno = MKDEV(aesd_major, aesd_minor);

    cdev_init(&dev->cdev, &aesd_fops);
    dev->cdev.owner = THIS_MODULE;
    dev->cdev.ops = &aesd_fops;
    err = cdev_add(&dev->cdev, devno, 1);
    if (err) {
        printk(KERN_ERR "Error %d adding aesd cdev", err);
    }
    return err;
}

int aesd_init_module(void)
{
    dev_t dev = 0;
    int result;

    result = alloc_chrdev_region(&dev, aesd_minor, 1, "aesdchar");
    aesd_major = MAJOR(dev);
    if (result < 0) {
        printk(KERN_WARNING "Can't get major %d\n", aesd_major);
        return result;
    }
    memset(&aesd_device, 0, sizeof(struct aesd_dev));

    /* must happen before cdev_add: once it succeeds, open() can be called at once */
    mutex_init(&aesd_device.lock);
    aesd_circular_buffer_init(&aesd_device.circular_buffer);

    result = aesd_setup_cdev(&aesd_device);
    if (result) {
        unregister_chrdev_region(dev, 1);
    }
    return result;
}

void aesd_cleanup_module(void)
{
    dev_t devno = MKDEV(aesd_major, aesd_minor);
    struct aesd_buffer_entry *entry;
    uint8_t index;

    cdev_del(&aesd_device.cdev);

    AESD_CIRCULAR_BUFFER_FOREACH(entry, &aesd_device.circular_buffer, index) {
        kfree(entry->buffptr);   /* kfree(NULL) is a safe no-op */
    }
    kfree(aesd_device.write_buffer.buffptr);

    mutex_destroy(&aesd_device.lock);
    unregister_chrdev_region(devno, 1);
}

module_init(aesd_init_module);
module_exit(aesd_cleanup_module);
