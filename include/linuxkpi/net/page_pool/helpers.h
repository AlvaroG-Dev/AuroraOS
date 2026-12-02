#pragma once
/* page_pool minimo para LinuxKPI: una pagina por fragmento, con mapeo DMA propio.
 * Guarda el pool en page->mapping y la direccion DMA en page->index. */
#include <linux/types.h>
#include <linux/mm.h>
#include <linux/gfp.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>

#define PP_FLAG_DMA_MAP		BIT(0)
#define PP_FLAG_DMA_SYNC_DEV	BIT(1)
#define PP_FLAG_PAGE_FRAG	BIT(2)

struct napi_struct;
struct page_pool_params {
	unsigned int flags;
	unsigned int order;
	unsigned int pool_size;
	int nid;
	struct device *dev;
	struct napi_struct *napi;
	enum dma_data_direction dma_dir;
	unsigned int max_len;
	unsigned int offset;
};
struct page_pool {
	struct page_pool_params p;
};
struct netmem_desc {
	struct page_pool *pp;
};
struct page_pool_stats { unsigned long dummy; };

#define pp_page_to_nmdesc(page) ((struct netmem_desc *)&(page)->mapping)

static inline struct page_pool *page_pool_create(const struct page_pool_params *p)
{
	struct page_pool *pp = kzalloc(sizeof(*pp), GFP_KERNEL);
	if (!pp)
		return ERR_PTR(-ENOMEM);
	pp->p = *p;
	if (!pp->p.dma_dir)
		pp->p.dma_dir = DMA_FROM_DEVICE;
	return pp;
}
static inline void page_pool_destroy(struct page_pool *pp) { kfree(pp); }

static inline enum dma_data_direction page_pool_get_dma_dir(const struct page_pool *pp)
{
	return pp->p.dma_dir;
}
static inline dma_addr_t page_pool_get_dma_addr(const struct page *page)
{
	return (dma_addr_t)page->index;
}

static inline struct page *page_pool_dev_alloc_frag(struct page_pool *pp,
						    unsigned int *offset, unsigned int size)
{
	struct page *page = alloc_pages(GFP_ATOMIC | __GFP_NOWARN, 0);
	if (!page)
		return NULL;
	if (pp->p.flags & PP_FLAG_DMA_MAP) {
		dma_addr_t a = dma_map_page(pp->p.dev, page, 0, PAGE_SIZE, pp->p.dma_dir);
		if (dma_mapping_error(pp->p.dev, a)) {
			__free_pages(page, 0);
			return NULL;
		}
		page->index = (pgoff_t)a;
	}
	pp_page_to_nmdesc(page)->pp = pp;
	*offset = 0;
	return page;
}

static inline void page_pool_put_full_page(struct page_pool *pp, struct page *page,
					   bool allow_direct)
{
	if (pp->p.flags & PP_FLAG_DMA_MAP)
		dma_unmap_page(pp->p.dev, (dma_addr_t)page->index, PAGE_SIZE, pp->p.dma_dir);
	page->mapping = NULL;
	page->index = 0;
	__free_pages(page, 0);
}

static inline bool page_pool_get_stats(const struct page_pool *pp, struct page_pool_stats *s) { return true; }
static inline u64 *page_pool_ethtool_stats_get(u64 *data, const void *stats) { return data; }
static inline int page_pool_ethtool_stats_get_count(void) { return 0; }
static inline u8 *page_pool_ethtool_stats_get_strings(u8 *data) { return data; }
static inline struct page *page_pool_alloc_pages(struct page_pool *pp, gfp_t gfp)
{
	unsigned int off;
	return page_pool_dev_alloc_frag(pp, &off, PAGE_SIZE);
}
static inline void page_pool_recycle_direct(struct page_pool *pp, struct page *page)
{ page_pool_put_full_page(pp, page, true); }
