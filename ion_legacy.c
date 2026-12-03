// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal legacy /dev/ion compatibility shim backed by Linux dma-buf heaps
 * ("system" for cached allocations and "system-uncached" for uncached ones).
 *
 * Implements the 64-bit Qualcomm/Android ION ABI expected by msm8998
 * gralloc.msm8998.so and Adreno libgsl.so.
 */

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/fcntl.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#define ION_FLAG_CACHED		1
#define ION_QSECOM_HEAP_MASK	BIT(27)

struct ion_allocation_data {
	__u64 len;
	__u64 align;
	__u32 heap_id_mask;
	__u32 flags;
	__s32 handle;
	__u32 pad;
};

struct ion_fd_data {
	__s32 handle;
	__s32 fd;
};

struct ion_handle_data {
	__s32 handle;
};

struct ion_custom_data {
	__u32 cmd;
	__u32 pad;
	__u64 arg;
};

struct ion_flush_data {
	__s32 handle;
	__s32 fd;
	__u64 vaddr;
	__u32 offset;
	__u32 length;
};

#define ION_IOC_MAGIC		'I'
#define ION_IOC_ALLOC		_IOWR(ION_IOC_MAGIC, 0, struct ion_allocation_data)
#define ION_IOC_FREE		_IOWR(ION_IOC_MAGIC, 1, struct ion_handle_data)
#define ION_IOC_MAP		_IOWR(ION_IOC_MAGIC, 2, struct ion_fd_data)
#define ION_IOC_SHARE		_IOWR(ION_IOC_MAGIC, 4, struct ion_fd_data)
#define ION_IOC_IMPORT		_IOWR(ION_IOC_MAGIC, 5, struct ion_fd_data)
#define ION_IOC_CUSTOM		_IOWR(ION_IOC_MAGIC, 6, struct ion_custom_data)
#define ION_IOC_SYNC		_IOWR(ION_IOC_MAGIC, 7, struct ion_fd_data)

#define ION_IOC_MSM_MAGIC	'M'
#define ION_IOC_CLEAN_CACHES		_IOWR(ION_IOC_MSM_MAGIC, 0, struct ion_flush_data)
#define ION_IOC_INV_CACHES		_IOWR(ION_IOC_MSM_MAGIC, 1, struct ion_flush_data)
#define ION_IOC_CLEAN_INV_CACHES	_IOWR(ION_IOC_MSM_MAGIC, 2, struct ion_flush_data)

struct ion_legacy_client {
	struct mutex lock;
	struct idr handles;
};

static struct dma_heap *ion_heap_cached;
static struct dma_heap *ion_heap_uncached;
static struct dma_heap *ion_heap_cma;
static DEFINE_MUTEX(ion_cma_lock);

static struct dma_heap *ion_get_cma_heap(void)
{
	struct dma_heap *heap;

	heap = READ_ONCE(ion_heap_cma);
	if (heap)
		return heap;

	mutex_lock(&ion_cma_lock);
	if (!ion_heap_cma) {
		heap = dma_heap_find("reserved");
		if (!heap)
			heap = dma_heap_find("default_cma_region");
		if (heap) {
			pr_info("ion_legacy: bound QSEECOM contiguous CMA heap\n");
			WRITE_ONCE(ion_heap_cma, heap);
		}
	}
	heap = ion_heap_cma;
	mutex_unlock(&ion_cma_lock);
	return heap;
}

static int ion_legacy_open(struct inode *inode, struct file *file)
{
	struct ion_legacy_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	mutex_init(&client->lock);
	idr_init(&client->handles);
	file->private_data = client;
	return 0;
}

static int ion_legacy_release_handle(int id, void *ptr, void *data)
{
	struct dma_buf *dmabuf = ptr;

	if (dmabuf)
		dma_buf_put(dmabuf);
	return 0;
}

static int ion_legacy_release(struct inode *inode, struct file *file)
{
	struct ion_legacy_client *client = file->private_data;

	if (!client)
		return 0;

	mutex_lock(&client->lock);
	idr_for_each(&client->handles, ion_legacy_release_handle, NULL);
	idr_destroy(&client->handles);
	mutex_unlock(&client->lock);
	kfree(client);
	return 0;
}

static struct dma_buf *ion_legacy_lookup_get(struct ion_legacy_client *client,
					     s32 handle)
{
	struct dma_buf *dmabuf;

	if (handle <= 0)
		return ERR_PTR(-EINVAL);

	mutex_lock(&client->lock);
	dmabuf = idr_find(&client->handles, handle);
	if (dmabuf)
		get_dma_buf(dmabuf);
	mutex_unlock(&client->lock);

	return dmabuf ? dmabuf : ERR_PTR(-EINVAL);
}

static int ion_legacy_alloc(struct ion_legacy_client *client,
			    struct ion_allocation_data *data)
{
	struct dma_heap *heap;
	struct dma_buf *dmabuf;
	size_t len;
	int id;

	if (!data->len || data->len > (1ULL << 31))
		return -EINVAL;

	len = PAGE_ALIGN((size_t)data->len);
	if (!len)
		return -EINVAL;

	/* A mask of all heaps (Codec2) must not consume the QSEECOM CMA pool. */
	if (data->heap_id_mask == ION_QSECOM_HEAP_MASK) {
		heap = ion_get_cma_heap();
		if (!heap) {
			pr_err_ratelimited("ion_legacy: CMA heap unavailable for QSEECOM alloc\n");
			return -ENODEV;
		}
	} else {
		heap = (data->flags & ION_FLAG_CACHED) ? ion_heap_cached :
		       (ion_heap_uncached ? ion_heap_uncached : ion_heap_cached);
	}
	if (!heap)
		return -ENODEV;

	dmabuf = dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	mutex_lock(&client->lock);
	id = idr_alloc(&client->handles, dmabuf, 1, INT_MAX, GFP_KERNEL);
	mutex_unlock(&client->lock);

	if (id < 0) {
		dma_heap_buffer_free(dmabuf);
		return id;
	}

	data->handle = id;
	return 0;
}

static int ion_legacy_free(struct ion_legacy_client *client,
			   const struct ion_handle_data *data)
{
	struct dma_buf *dmabuf;

	if (data->handle <= 0)
		return -EINVAL;

	mutex_lock(&client->lock);
	dmabuf = idr_remove(&client->handles, data->handle);
	mutex_unlock(&client->lock);

	if (!dmabuf)
		return -EINVAL;

	dma_buf_put(dmabuf);
	return 0;
}

static int ion_legacy_share(struct ion_legacy_client *client,
			    struct ion_fd_data *data)
{
	struct dma_buf *dmabuf;
	int fd;

	dmabuf = ion_legacy_lookup_get(client, data->handle);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}

	data->fd = fd;
	return 0;
}

static int ion_legacy_import(struct ion_legacy_client *client,
			     struct ion_fd_data *data)
{
	struct dma_buf *dmabuf;
	int id;

	if (data->fd < 0)
		return -EINVAL;

	dmabuf = dma_buf_get(data->fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	mutex_lock(&client->lock);
	id = idr_alloc(&client->handles, dmabuf, 1, INT_MAX, GFP_KERNEL);
	mutex_unlock(&client->lock);

	if (id < 0) {
		dma_buf_put(dmabuf);
		return id;
	}

	data->handle = id;
	return 0;
}

static int ion_legacy_sync_fd(const struct ion_fd_data *data)
{
	struct dma_buf *dmabuf;
	int ret;

	if (data->fd < 0)
		return -EINVAL;

	dmabuf = dma_buf_get(data->fd);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	ret = dma_buf_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (!ret)
		ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);

	dma_buf_put(dmabuf);
	return ret;
}

static int ion_legacy_custom(struct ion_legacy_client *client,
			     const struct ion_custom_data *custom)
{
	struct ion_flush_data flush;
	struct dma_buf *dmabuf;
	int ret = 0;

	switch (custom->cmd) {
	case ION_IOC_CLEAN_CACHES:
	case ION_IOC_INV_CACHES:
	case ION_IOC_CLEAN_INV_CACHES:
		if (copy_from_user(&flush, (void __user *)(uintptr_t)custom->arg,
				   sizeof(flush)))
			return -EFAULT;

		if (flush.handle > 0)
			dmabuf = ion_legacy_lookup_get(client, flush.handle);
		else if (flush.fd >= 0)
			dmabuf = dma_buf_get(flush.fd);
		else
			return -EINVAL;

		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);

		switch (custom->cmd) {
		case ION_IOC_CLEAN_CACHES:
			ret = dma_buf_end_cpu_access(dmabuf, DMA_TO_DEVICE);
			break;
		case ION_IOC_INV_CACHES:
			ret = dma_buf_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
			break;
		case ION_IOC_CLEAN_INV_CACHES:
			ret = dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
			if (!ret)
				ret = dma_buf_begin_cpu_access(dmabuf,
							       DMA_BIDIRECTIONAL);
			break;
		}
		dma_buf_put(dmabuf);
		return ret;
	default:
		pr_warn_ratelimited("ion_legacy: unsupported custom cmd 0x%x\n",
				    custom->cmd);
		return -ENOTTY;
	}
}

static long ion_legacy_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct ion_legacy_client *client = file->private_data;
	void __user *uarg = (void __user *)arg;
	int ret;

	switch (cmd) {
	case ION_IOC_ALLOC: {
		struct ion_allocation_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_alloc(client, &data);
		if (ret)
			return ret;
		if (copy_to_user(uarg, &data, sizeof(data))) {
			struct ion_handle_data free_data = { .handle = data.handle };

			ion_legacy_free(client, &free_data);
			return -EFAULT;
		}
		return 0;
	}
	case ION_IOC_FREE: {
		struct ion_handle_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_free(client, &data);
	}
	case ION_IOC_MAP:
	case ION_IOC_SHARE: {
		struct ion_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_share(client, &data);
		if (ret)
			return ret;
		if (copy_to_user(uarg, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	}
	case ION_IOC_IMPORT: {
		struct ion_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		ret = ion_legacy_import(client, &data);
		if (ret)
			return ret;
		if (copy_to_user(uarg, &data, sizeof(data))) {
			struct ion_handle_data free_data = { .handle = data.handle };

			ion_legacy_free(client, &free_data);
			return -EFAULT;
		}
		return 0;
	}
	case ION_IOC_CUSTOM: {
		struct ion_custom_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_custom(client, &data);
	}
	case ION_IOC_SYNC: {
		struct ion_fd_data data;

		if (copy_from_user(&data, uarg, sizeof(data)))
			return -EFAULT;
		return ion_legacy_sync_fd(&data);
	}
	default:
		pr_warn_ratelimited("ion_legacy: unsupported ioctl 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static const struct file_operations ion_legacy_fops = {
	.owner		= THIS_MODULE,
	.open		= ion_legacy_open,
	.release	= ion_legacy_release,
	.unlocked_ioctl	= ion_legacy_ioctl,
	.compat_ioctl	= ion_legacy_ioctl,
};

static struct miscdevice ion_legacy_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "ion",
	.fops	= &ion_legacy_fops,
	.mode	= 0666,
};

static int __init ion_legacy_init(void)
{
	int ret;

	ion_heap_cached = dma_heap_find("system");
	if (!ion_heap_cached) {
		pr_err("ion_legacy: dma-buf heap 'system' not found\n");
		return -ENODEV;
	}

	ion_heap_uncached = dma_heap_find("system-uncached");
	if (!ion_heap_uncached)
		pr_warn("ion_legacy: 'system-uncached' not found, using 'system'\n");

	ret = misc_register(&ion_legacy_misc);
	if (ret) {
		if (ion_heap_uncached)
			dma_heap_put(ion_heap_uncached);
		dma_heap_put(ion_heap_cached);
		return ret;
	}

	pr_info("ion_legacy: /dev/ion ready (cached=system, uncached=%s)\n",
		ion_heap_uncached ? "system-uncached" : "system");
	return 0;
}

static void __exit ion_legacy_exit(void)
{
	misc_deregister(&ion_legacy_misc);
	if (ion_heap_cma)
		dma_heap_put(ion_heap_cma);
	if (ion_heap_uncached)
		dma_heap_put(ion_heap_uncached);
	if (ion_heap_cached)
		dma_heap_put(ion_heap_cached);
}

module_init(ion_legacy_init);
module_exit(ion_legacy_exit);

MODULE_DESCRIPTION("Legacy /dev/ion compatibility shim over dma-buf heaps");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");
