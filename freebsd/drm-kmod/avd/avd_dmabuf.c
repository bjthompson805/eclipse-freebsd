/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * avddmabuf: the video decoder's buffers as dma-bufs, so that the GPU takes
 * its pictures where they are (agxdrm's import). apple_avd(4), in the
 * kernel's tree, knows nothing of LinuxKPI and calls this through
 * apple_avd_set_dmabuf(); without this module its buffers' descriptors can
 * only be mapped.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/kernel.h>
#include <sys/module.h>
#include <sys/rwlock.h>

#include <vm/vm.h>
#include <vm/vm_object.h>
#include <vm/vm_page.h>

#include <linux/dma-buf.h>
#include <linux/err.h>
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>

#include <arm64/apple/avd/avd_core.h>

static atomic_t exported;	/* dma-bufs there are: our code is in use */

/*
 * Only for the GPU, which maps the pages itself. The display's driver would
 * take the physical addresses below for its own DART's.
 */
static int
avd_attach_dma_buf(struct dma_buf *db __unused,
    struct dma_buf_attachment *attach)
{
	const char *name;

	if (attach->dev->bsddev == NULL)
		return (-EINVAL);
	name = device_get_name(attach->dev->bsddev);
	if (name == NULL || strcmp(name, "apple_agx") != 0)
		return (-EINVAL);
	return (0);
}

/* The pages, in runs. Their DMA address is the physical one. */
static struct sg_table *
avd_map_dma_buf(struct dma_buf_attachment *attach,
    enum dma_data_direction dir __unused)
{
	struct avd_mem *m = attach->dmabuf->priv;
	struct scatterlist *sg;
	struct sg_table *sgt;
	struct page **pages;
	unsigned int i, n;
	int error;

	n = m->size / PAGE_SIZE;
	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	pages = kvcalloc(n, sizeof(*pages), GFP_KERNEL);
	if (sgt == NULL || pages == NULL) {
		error = -ENOMEM;
		goto fail;
	}
	/* (the object keeps them where they are as long as m is there) */
	VM_OBJECT_RLOCK(m->obj);
	for (i = 0; i < n; i++)
		pages[i] = vm_page_lookup(m->obj, i);
	VM_OBJECT_RUNLOCK(m->obj);
	for (i = 0; i < n; i++)
		if (pages[i] == NULL) {
			error = -EFAULT;
			goto fail;
		}
	error = sg_alloc_table_from_pages(sgt, pages, n, 0, m->size,
	    GFP_KERNEL);
	if (error != 0)
		goto fail;
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		sg_dma_address(sg) = page_to_phys(sg_page(sg)) + sg->offset;
		sg_dma_len(sg) = sg->length;
	}
	sgt->nents = sgt->orig_nents;
	kvfree(pages);
	return (sgt);
fail:
	kvfree(pages);
	kfree(sgt);
	return (ERR_PTR(error));
}

static void
avd_unmap_dma_buf(struct dma_buf_attachment *attach __unused,
    struct sg_table *sgt, enum dma_data_direction dir __unused)
{

	sg_free_table(sgt);
	kfree(sgt);
}

static void
avd_release_dma_buf(struct dma_buf *db)
{

	avd_mem_rele(db->priv);
	atomic_dec(&exported);
}

static struct vm_object *
avd_mmap_object(struct dma_buf *db)
{
	struct avd_mem *m = db->priv;

	vm_object_reference(m->obj);
	return (m->obj);
}

static const struct dma_buf_ops avd_dma_buf_ops = {
	.attach = avd_attach_dma_buf,
	.map_dma_buf = avd_map_dma_buf,
	.unmap_dma_buf = avd_unmap_dma_buf,
	.release = avd_release_dma_buf,
	.mmap_object = avd_mmap_object,
};

static int
avd_export(struct avd_mem *m, int flags, int *fdp)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct dma_buf *db;
	int fd;

	info.ops = &avd_dma_buf_ops;
	info.size = m->size;
	info.flags = O_RDWR;
	info.priv = m;
	avd_mem_hold(m);
	atomic_inc(&exported);
	db = dma_buf_export(&info);
	if (IS_ERR(db)) {
		avd_mem_rele(m);
		atomic_dec(&exported);
		return (ENOMEM);
	}
	fd = dma_buf_fd(db, flags);
	if (fd < 0) {
		dma_buf_put(db);
		return (-fd);
	}
	*fdp = fd;
	return (0);
}

/* EINVAL: not one of ours. */
static int
avd_import(int fd, struct avd_mem **mp)
{
	struct dma_buf *db;
	int error;

	db = dma_buf_get(fd);
	if (IS_ERR(db))
		return (-PTR_ERR(db));
	error = EINVAL;
	if (db->ops == &avd_dma_buf_ops) {
		*mp = db->priv;
		avd_mem_hold(*mp);
		error = 0;
	}
	dma_buf_put(db);
	return (error);
}

static const struct avd_dmabuf_ops avd_ops = {
	.export = avd_export,
	.import = avd_import,
};

static int
avddmabuf_modevent(module_t module __unused, int event, void *arg __unused)
{

	switch (event) {
	case MOD_LOAD:
		return (apple_avd_set_dmabuf(&avd_ops));
	case MOD_QUIESCE:
		return (atomic_read(&exported) != 0 ? EBUSY : 0);
	case MOD_UNLOAD:
		apple_avd_set_dmabuf(NULL);
		if (atomic_read(&exported) != 0) {
			apple_avd_set_dmabuf(&avd_ops);
			return (EBUSY);
		}
		return (0);
	default:
		return (0);
	}
}

static moduledata_t avddmabuf_module = {
	.name = "avddmabuf",
	.evhand = avddmabuf_modevent,
};
DECLARE_MODULE(avddmabuf, avddmabuf_module, SI_SUB_DRIVERS, SI_ORDER_ANY);
MODULE_VERSION(avddmabuf, 1);
MODULE_DEPEND(avddmabuf, apple_avd, 1, 1, 1);
MODULE_DEPEND(avddmabuf, dmabuf, 1, 1, 1);
MODULE_DEPEND(avddmabuf, linuxkpi, 1, 1, 1);
