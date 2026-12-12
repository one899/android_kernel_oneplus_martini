#ifndef _VIDC_FORCE_COMPAT_618_H_
#define _VIDC_FORCE_COMPAT_618_H_

#include <linux/version.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/iosys-map.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/pm_runtime.h>
#define ION_FLAG_CP_BITSTREAM (1U << 18)
#define ION_CP_MM_HEAP_ID 9

#define V4L2_CTRL_CLASS_MPEG V4L2_CTRL_CLASS_CODEC
#define V4L2_CID_MPEG_CLASS V4L2_CID_CODEC_CLASS

#include <linux/firmware/qcom/qcom_scm.h>
#include <linux/timekeeping.h>
struct timeval { long tv_sec; long tv_usec; };
#define qcom_scm_mem_protect_video qcom_scm_mem_protect_video_var


#ifndef CVP_MDT_ENABLED
#define CVP_MDT_ENABLED 1
#endif

#ifndef DMA_ATTR_DELAYED_UNMAP
#define DMA_ATTR_DELAYED_UNMAP 0
#endif

#ifndef DMA_ATTR_IOMMU_USE_UPSTREAM_HINT
#define DMA_ATTR_IOMMU_USE_UPSTREAM_HINT 0
#endif

#ifndef DMA_ATTR_QTI_SMMU_PROXY_MAP
#define DMA_ATTR_QTI_SMMU_PROXY_MAP 0
#endif

/* ION -> dma-buf heap compat (put in force-include so kernel linux/ion.h doesn't shadow it) */
#ifndef ION_SYSTEM_HEAP_ID
#define ION_SYSTEM_HEAP_ID	0
#endif
#ifndef ION_ADSP_HEAP_ID
#define ION_ADSP_HEAP_ID	1
#endif
#ifndef ION_SECURE_HEAP_ID
#define ION_SECURE_HEAP_ID	2
#endif
#ifndef ION_HEAP
#define ION_HEAP(bit)		(1U << (bit))
#endif
#ifndef ION_FLAG_CACHED
#define ION_FLAG_CACHED		1
#endif
#ifndef ION_FLAG_SECURE
#define ION_FLAG_SECURE		(1U << 31)
#endif
#ifndef ION_FLAG_CP_NON_PIXEL
#define ION_FLAG_CP_NON_PIXEL	(1U << 26)
#endif
#ifndef ION_FLAG_CP_CAMERA
#define ION_FLAG_CP_CAMERA	(1U << 25)
#endif
#ifndef ION_FLAG_CP_PIXEL
#define ION_FLAG_CP_PIXEL	(1U << 24)
#endif

static inline struct dma_buf *vidc_heap_alloc(size_t len,
		unsigned int heap_id_mask, unsigned int flags)
{
	struct dma_heap *heap = NULL;
	struct dma_buf *dbuf;

	if (flags & ION_FLAG_SECURE)
		heap = dma_heap_find("default_cma_region");
	else if (!(flags & ION_FLAG_CACHED))
		heap = dma_heap_find("system-uncached");
	if (IS_ERR_OR_NULL(heap) && !(flags & ION_FLAG_SECURE))
		heap = dma_heap_find("system");
	if (IS_ERR_OR_NULL(heap))
		return ERR_PTR(-ENODEV);

	dbuf = dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
	dma_heap_put(heap);
	return dbuf;
}

/* OnePlus 9RT uses LPDDR5 (DDR_TYPE_LPDDR5 = 0x8) */
static inline int of_fdt_get_ddrtype(void)
{
	return 0x08;
}

#ifndef strlcpy
#define strlcpy strscpy
#endif

#ifndef devm_ioremap_nocache
#define devm_ioremap_nocache devm_ioremap
#endif

#include <linux/pm_qos.h>
#ifndef PM_QOS_CPU_DMA_LATENCY
#define PM_QOS_CPU_DMA_LATENCY 0
#endif
#define pm_qos_add_request(req, cls, val) cpu_latency_qos_add_request((req), (val))
#define pm_qos_remove_request(req) cpu_latency_qos_remove_request((req))
#define pm_qos_request_active(req) cpu_latency_qos_request_active((req))

#include <linux/interconnect.h>

/* 6.18 class_create() takes 1 argument (name only) */
#define cvp_class_create_compat(owner, name) class_create(name)

/* 6.18 unlocked dma-buf attachment mapping */
#define dma_buf_map_attachment(attach, dir) \
	dma_buf_map_attachment_unlocked((attach), (dir))
#define dma_buf_unmap_attachment(attach, sgt, dir) \
	dma_buf_unmap_attachment_unlocked((attach), (sgt), (dir))

static inline int vidc_dma_buf_get_flags(struct dma_buf *dmabuf,
		unsigned long *flags)
{
	int rc = dma_buf_get_flags(dmabuf, flags);

	if (rc == -EOPNOTSUPP || rc == -ENOSYS) {
		*flags = ION_FLAG_CACHED;
		return 0;
	}
	return rc;
}

#endif

static inline void *vidc_vmap(struct dma_buf *buffer)
{
	struct iosys_map map;
	int ret = dma_buf_vmap_unlocked(buffer, &map);

	return ret ? NULL : map.vaddr;
}
static inline void vidc_vunmap(struct dma_buf *buffer, void *address)
{
	struct iosys_map map = IOSYS_MAP_INIT_VADDR(address);

	dma_buf_vunmap_unlocked(buffer, &map);
}
