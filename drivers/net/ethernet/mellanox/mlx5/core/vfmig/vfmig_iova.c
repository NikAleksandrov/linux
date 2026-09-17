// SPDX-License-Identifier: GPL-2.0 OR Linux-OpenIB
/* Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved. */

/*
 * vfmig_iova: per-VF fixed-IOVA arena + deterministic slot allocator.
 * See vfmig_iova.h for the high-level rationale; this file is the
 * implementation. The VF stays on its normal managed DMA-IOMMU domain;
 * we reserve a fixed IOVA carveout in it (dma_iova_alloc_fixed) and
 * populate it with dma_iova_link(). All entry points serialize on
 * dom->lock; the DMA-IOVA API is reentrant under link/unlink, so no
 * extra serialization of the underlying layer is needed.
 */

#include <linux/align.h>
#include <linux/atomic.h>
#include <linux/dma-map-ops.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/gfp.h>
#include <linux/iommu.h>
#include <linux/iommu-dma.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/rbtree.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/types.h>

#include "vfmig_iova.h"

/*
 * Byte offset of a hardware IOVA within the per-VF arena reservation.
 * dma_iova_link()/_unlink()/_sync() all address the arena by offset
 * from its base (dom->arena.addr == dom->base).
 */
#define vfmig_arena_off(dom, iova)	((size_t)((iova) - (dom)->arena.addr))
#define vfmig_dom_dev(dom)		(&(dom)->vf_pdev->dev)

/*
 * One backing page (or higher-order compound page) registered in a
 * domain. @iova/@len identify the IOMMU mapping; @page/@vaddr are the
 * host-side handles. @len is always a multiple of PAGE_SIZE.
 *
 * @slot tags which IOVA sub-window the entry belongs to; @instance_key
 * is the per-slot identifier described in the vfmig_iova.h header doc.
 * Both are stamped by alloc_slot() at create time.
 */
struct vfmig_iova_page {
	struct list_head node;	/* dom->pages, sorted by iova ascending */
	u64		 iova;
	size_t		 len;
	struct page	*page;
	void		*vaddr;
	enum vfmig_iova_slot slot;
	u64		 instance_key;

	/*
	 * @external: the backing page is owned by the caller, not by the
	 * registry. Set on entries created by the
	 * vfmig_iova_user_page_map_phys() path (umem-pinned MR / CQ / QP /
	 * SRQ buffers + doorbell records flowing through the ib_core
	 * umem-placement hook). For these entries the registry tracks the
	 * (iova, len) bookkeeping and owns the arena link, but @page and
	 * @vaddr are NULL: it
	 * does not alloc_pages() at install nor __free_pages() at destroy,
	 * and vfmig_iova_for_each() skips them (its callback dereferences
	 * @vaddr, which is meaningless here).
	 */
	bool		 external;

	/*
	 * @awaiting_bind: LOAD/destination-side placeholder flag. Set on
	 * external entries pre-installed by vfmig_iova_replay_external()
	 * from a HOST_USER_PAGE wire record, before any destination-side
	 * umem has been pinned: the (iova, len) window is reserved and the
	 * (kind, fw_id) identity recorded in @instance_key, but there is no
	 * arena link yet (@page / @vaddr stay NULL, as for any external
	 * entry). A later slice's restore path consumes the placeholder,
	 * maps the freshly-pinned umem at @iova, and clears this flag. Only
	 * ever true when @external is; always false on a fresh / SAVE-side
	 * external entry.
	 */
	bool		 awaiting_bind;

	/*
	 * @linked: this entry currently owns an arena mapping -- either the
	 * shared zero page installed with an awaiting_bind placeholder, or the
	 * caller's real pages after a bind. Kept distinct from @awaiting_bind
	 * so teardown can ask "is there a PTE to unlink?" rather than trying to
	 * infer it from the bind state. Invariant: an external USER_PAGE entry
	 * is @linked from install to destroy, so its window is never an absent
	 * PTE that a restored FW object can fault on.
	 */
	bool		 linked;

	/*
	 * @user_index_node: link in dom->user_index, the (instance_key,
	 * iova) secondary index. Populated only for external entries whose
	 * @instance_key has a non-NONE kind byte (source-side retagged or
	 * LOAD-side placeholders); RB_CLEAR_NODE for every other entry so
	 * destroy_page_locked can tell membership via RB_EMPTY_NODE. The
	 * index lets the destination RESTORE_X bind path resolve a verb-
	 * supplied (kind, fw_id) to its placeholder sibling chain in
	 * O(log n) instead of walking the whole iova-sorted dom->pages.
	 */
	struct rb_node	 user_index_node;
};

/*
 * Maximum number of pages the per-VF transient arena can grow to.
 * Sized from VFMIG_IOVA_TRANSIENT_BYTES; fixed at compile time so the
 * arena's by-index slot table can be a flat array.
 */
#define VFMIG_IOVA_TRANSIENT_MAX_PAGES \
	(VFMIG_IOVA_TRANSIENT_BYTES / PAGE_SIZE)

/*
 * One backing page in the transient arena. Lives in one of two states:
 * on dom->transient.free (available for the next transient_get) or off
 * the list with arena->slots[idx] still pointing at it (handed out).
 *
 * The IOMMU mapping is set up exactly once when the page is first grown
 * into the arena; transient_get/put never call dma_iova_link /
 * dma_iova_unlink on the hot path. Pages are only unlinked at
 * domain_destroy time.
 */
struct vfmig_transient_page {
	struct list_head free_node;	/* on arena->free when free */
	u64		 iova;
	void		*vaddr;
	struct page	*page;
};

/*
 * Per-domain transient arena: the topmost VFMIG_IOVA_TRANSIENT_BYTES of
 * the per-VF IOVA window, [base, end) with end == dom->base + PER_VF.
 * Lazily populated: pages are mapped from the cursor on the first _get()
 * that finds the freelist empty, up to VFMIG_IOVA_TRANSIENT_MAX_PAGES.
 * Once mapped, pages stay mapped for the lifetime of the domain and are
 * recycled via the freelist. Protected by dom->lock.
 *
 * The arena backs short-lived, single-page, non-migrated allocations
 * (cmd mailbox blocks): IOVAs here are never recorded in the SAVE
 * manifest and need no source/destination determinism.
 */
struct vfmig_transient_arena {
	u64		 base;
	u64		 end;
	u64		 cursor;	/* next IOVA to map on grow */
	struct list_head free;		/* of vfmig_transient_page */
	struct vfmig_transient_page **slots;	/* by-index lookup */
	unsigned int	 n_mapped;	/* total pages currently mapped */
	unsigned int	 n_free;	/* len of @free, for diagnostics */
	unsigned int	 max_pages;	/* arena ceiling, in pages */
};

/*
 * A per-VF fixed-IOVA arena reserved inside the VF's managed DMA-IOMMU
 * domain. The VF keeps its default (dma-iommu-managed) domain, so its
 * ordinary DMA API traffic still works; we only reserve a fixed IOVA
 * carveout in it and populate that carveout with dma_iova_link(). @arena
 * is the reservation returned by dma_iova_alloc_fixed(); @arena.addr ==
 * @base. @vf_pdev is pinned for the domain's lifetime; @vf_id derives
 * the IOVA window and labels log lines. The deterministic range
 * [base, base + NR_SLOTS * SLOT_BYTES) is partitioned across the slot
 * windows; the topmost VFMIG_IOVA_TRANSIENT_BYTES of the per-VF window
 * is the transient arena (cmd mailboxes).
 */
struct vfmig_iova_domain {
	struct dma_iova_state arena;	/* reserved [base, base+PER_VF) */
	struct pci_dev	    *vf_pdev;	/* held via pci_dev_get() */
	/*
	 * The domain @arena was reserved in, plus a reference on the group
	 * that owns it. The reservation lives in the *group's* default DMA
	 * domain, which on a shared group (VFs grouped with their upstream
	 * bridge, i.e. no ACS isolation) outlives the VF itself. Holding the
	 * group reference keeps that domain -- and its iova_cookie/iovad --
	 * valid until we release the reservation, so teardown can free it
	 * even after the VF has been detached and iommu_get_domain_for_dev()
	 * on @vf_pdev would return NULL.
	 */
	struct iommu_group  *arena_group;
	struct iommu_domain *arena_domain;
	u32		     vf_id;

	u64		     base;

	struct mutex	     lock;
	/*
	 * Per-slot bump cursor. cursor[N] is the next fresh IOVA in
	 * slot N's window, valid in [slot_base(N), slot_base(N+1)).
	 * Initialized to slot_base(N) at domain create.
	 */
	u64		     cursor[VFMIG_IOVA_NR_SLOTS];
	/*
	 * Per-slot auto-key counter, incremented on each alloc_slot
	 * call that passes instance_key == 0. Skipped when the caller
	 * passes a non-zero (caller-pinned) key.
	 */
	u64		     next_auto_key[VFMIG_IOVA_NR_SLOTS];

	struct list_head     pages;	/* of vfmig_iova_page, sorted */
	unsigned int	     n_pages;

	/*
	 * @user_index: (instance_key, iova) secondary index over the
	 * subset of @pages carrying a non-NONE kind byte. Lets the
	 * destination-side RESTORE_X bind path map a verb-supplied
	 * (kind, fw_id) to its awaiting_bind placeholder sibling chain
	 * without walking the whole iova-sorted @pages list.
	 *
	 * @awaiting_bind_hits: incremented once per successful
	 * vfmig_iova_bind_user_object() (one bind == one uobject). A
	 * diagnostic residency counter surfaced later to the SAVE/LOAD
	 * tooling; only written here in this slice.
	 */
	struct rb_root	     user_index;
	atomic_long_t	     awaiting_bind_hits;

	/*
	 * Host-page replay accounting (LOAD/destination side).
	 *
	 * @expected_count[s] is the number of HOST_PAGE records replayed
	 * into slot s by vfmig_iova_replay_page(); it records the source
	 * VF's footprint in that slot at SAVE time.
	 *
	 * @drift_armed is flipped once by vfmig_iova_arm_drift_detection()
	 * after a LOAD has replayed every promised record. While armed,
	 * alloc_slot() diagnoses (logs) a mismatch between the caller's
	 * resolved instance_key and the replayed entry it re-claims, so a
	 * destination-side allocation-sequence drift from the source is
	 * visible in dmesg. Both are zero on a fresh / SET_TRACKED-but-not-
	 * LOADed domain, where alloc_slot behaves exactly as before slice 8.
	 */
	u32		     expected_count[VFMIG_IOVA_NR_SLOTS];
	bool		     drift_armed;

	struct vfmig_transient_arena transient;
};

static inline u64
vfmig_iova_slot_base(const struct vfmig_iova_domain *dom,
		     enum vfmig_iova_slot slot)
{
	return dom->base + (u64)slot * VFMIG_IOVA_SLOT_BYTES;
}

/*
 * USER_PAGE's effective starting IOVA after the kcoherent carve. The
 * bottom VFMIG_IOVA_KCOHERENT_BYTES of slot USER_PAGE's window are
 * reserved for the (future) non-migrated kcoherent sub-arena, so the
 * user-MR IOVA range proper begins here. Range checks and cursor
 * initialization for USER_PAGE MUST use this rather than
 * vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE) directly.
 */
static inline u64
vfmig_iova_user_page_start(const struct vfmig_iova_domain *dom)
{
	return vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE) +
	       VFMIG_IOVA_KCOHERENT_BYTES;
}

/*
 * End (exclusive) of @slot's window. Kernel slots are uniform 510-MiB
 * windows; VFMIG_SLOT_USER_PAGE is expand-to-fill and ends at the
 * transient arena's base (set by vfmig_iova_domain_create()).
 */
static inline u64
vfmig_iova_slot_end(const struct vfmig_iova_domain *dom,
		    enum vfmig_iova_slot slot)
{
	if (slot == VFMIG_SLOT_USER_PAGE)
		return dom->transient.base;
	return dom->base + (u64)(slot + 1) * VFMIG_IOVA_SLOT_BYTES;
}

/*
 * Inverse of vfmig_iova_slot_base(): which slot does @iova fall into, or
 * VFMIG_SLOT_INVALID if it is outside the deterministic slot range (below
 * dom->base, or at/above the transient arena). Used by replay to
 * cross-check that a wire record's claimed slot agrees with the
 * destination's own IOVA partitioning.
 */
static enum vfmig_iova_slot
vfmig_iova_slot_from_iova(const struct vfmig_iova_domain *dom, u64 iova)
{
	u64 idx;

	if (iova < dom->base || iova >= dom->transient.base)
		return VFMIG_SLOT_INVALID;
	idx = (iova - dom->base) / VFMIG_IOVA_SLOT_BYTES;
	if (idx <= VFMIG_SLOT_INVALID)
		return VFMIG_SLOT_INVALID;
	/*
	 * Asymmetric layout: everything at or above slot_base(USER_PAGE)
	 * is either the reserved kcoherent carve (not a deterministic slot
	 * -> INVALID, so replay can never install there) or the USER_PAGE
	 * expand-to-fill window.
	 */
	if (idx >= VFMIG_SLOT_USER_PAGE) {
		if (iova < vfmig_iova_user_page_start(dom))
			return VFMIG_SLOT_INVALID;	/* kcoherent range */
		return VFMIG_SLOT_USER_PAGE;
	}
	return (enum vfmig_iova_slot)idx;
}

/* dom->lock held. Returns the entry mapped at exactly @iova, or NULL. */
static struct vfmig_iova_page *
vfmig_iova_find_locked(struct vfmig_iova_domain *dom, u64 iova)
{
	struct vfmig_iova_page *p;

	list_for_each_entry(p, &dom->pages, node) {
		if (p->iova == iova)
			return p;
		if (p->iova > iova)
			return NULL;	/* sorted: gone past it */
	}
	return NULL;
}

/* dom->lock held. Inserts @new keyed by iova; sorted ascending. */
static void
vfmig_iova_insert_locked(struct vfmig_iova_domain *dom,
			 struct vfmig_iova_page *new)
{
	struct vfmig_iova_page *p;

	list_for_each_entry(p, &dom->pages, node) {
		if (p->iova > new->iova) {
			list_add_tail(&new->node, &p->node);
			dom->n_pages++;
			return;
		}
	}
	list_add_tail(&new->node, &dom->pages);
	dom->n_pages++;
}

/*
 * dom->lock held. Allocate a backing page or higher-order compound,
 * link it at @iova for @len bytes into the arena, and append the
 * registry entry. Does NOT advance the cursor; callers do that
 * themselves.
 *
 * @slot is used to validate that @iova falls inside that slot's window;
 * a callsite passing the wrong slot for an IOVA returns -ERANGE.
 *
 * Returns 0 with *out_p set on success, negative errno otherwise.
 */
static int
vfmig_iova_install_page_locked(struct vfmig_iova_domain *dom,
			       enum vfmig_iova_slot slot, u64 instance_key,
			       u64 iova, size_t len, gfp_t gfp,
			       struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	unsigned int order;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR)
		return -EINVAL;
	if (iova < vfmig_iova_slot_base(dom, slot) ||
	    iova + len > vfmig_iova_slot_end(dom, slot))
		return -ERANGE;
	if (vfmig_iova_find_locked(dom, iova))
		return -EEXIST;

	/*
	 * The backing page must be lowmem so page_address() works and the
	 * DMA-IOVA layer can link its physical address; reject the
	 * offending flags here with a clear errno rather than deep in the
	 * link path.
	 */
	if (gfp & (__GFP_COMP | __GFP_DMA | __GFP_DMA32 | __GFP_HIGHMEM)) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: install_page: rejected gfp 0x%x (must not include __GFP_HIGHMEM/COMP/DMA/DMA32)\n",
				     gfp);
		return -EINVAL;
	}

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;
	RB_CLEAR_NODE(&p->user_index_node);

	order = get_order(len);
	p->page = alloc_pages(gfp | __GFP_ZERO, order);
	if (!p->page) {
		err = -ENOMEM;
		goto err_free_p;
	}
	p->vaddr	= page_address(p->page);
	p->iova		= iova;
	p->len		= len;
	p->slot		= slot;
	p->instance_key	= instance_key;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena,
			    page_to_phys(p->page), vfmig_arena_off(dom, iova),
			    len, DMA_BIDIRECTIONAL, 0);
	if (err)
		goto err_free_page;
	p->linked = true;
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova), len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova), len,
				DMA_BIDIRECTIONAL, 0);
		goto err_free_page;
	}

	vfmig_iova_insert_locked(dom, p);
	*out_p = p;
	return 0;

err_free_page:
	__free_pages(p->page, order);
err_free_p:
	kfree(p);
	return err;
}

/*
 * dom->lock held. Install one external (caller-owned-page) registry
 * entry at @iova, linking @phys for @len bytes into the arena. Used by
 * the ib_core umem-placement hook to plumb umem-pinned pages into the
 * per-VF carveout.
 *
 * Differs from vfmig_iova_install_page_locked in that it does not
 * alloc_pages(): the caller supplies @phys directly (from sg_phys()).
 * The entry is flagged @external = true so destroy_page_locked skips
 * __free_pages, and @page / @vaddr are left NULL (the registry has no
 * kernel-virtual handle to caller-owned memory). Same window/alignment
 * validation, same -EEXIST on duplicate IOVA, same -ERANGE on
 * slot/IOVA mismatch.
 */
static int
vfmig_iova_install_external_phys_locked(struct vfmig_iova_domain *dom,
					enum vfmig_iova_slot slot,
					u64 instance_key, u64 iova,
					phys_addr_t phys, size_t len,
					gfp_t gfp,
					struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(phys, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR)
		return -EINVAL;
	{
		u64 lo = (slot == VFMIG_SLOT_USER_PAGE)
			? vfmig_iova_user_page_start(dom)
			: vfmig_iova_slot_base(dom, slot);
		if (iova < lo || iova + len > vfmig_iova_slot_end(dom, slot))
			return -ERANGE;
	}
	if (vfmig_iova_find_locked(dom, iova))
		return -EEXIST;

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;
	RB_CLEAR_NODE(&p->user_index_node);

	p->page		= NULL;
	p->vaddr	= NULL;
	p->iova		= iova;
	p->len		= len;
	p->slot		= slot;
	p->instance_key	= instance_key;
	p->external	= true;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
			    vfmig_arena_off(dom, iova), len,
			    DMA_BIDIRECTIONAL, 0);
	if (err) {
		kfree(p);
		return err;
	}
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova), len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova), len,
				DMA_BIDIRECTIONAL, 0);
		kfree(p);
		return err;
	}

	p->linked = true;
	vfmig_iova_insert_locked(dom, p);
	*out_p = p;
	return 0;
}

/*
 * dom->lock held. Tear down a single registry entry: dma_iova_unlink,
 * release backing pages, free the bookkeeping struct. List unlink is
 * the caller's responsibility (so we can be called from list iteration).
 *
 * @unmap governs the arena side only: pass false when the VF's managed
 * DMA domain has already been torn down (device removal reclaimed the
 * iovad, its mappings and the reservation), so dma_iova_unlink() would
 * dereference a NULL iommu_group. The backing pages and bookkeeping are
 * ours and are always freed.
 */
static void
vfmig_iova_destroy_page_locked(struct vfmig_iova_domain *dom,
			       struct vfmig_iova_page *p, bool unmap)
{
	if (!RB_EMPTY_NODE(&p->user_index_node))
		rb_erase(&p->user_index_node, &dom->user_index);
	/*
	 * @awaiting_bind entries hold an IOVA window and an identity but no
	 * arena link: either a LOAD-side placeholder that was never bound, or
	 * a source-side entry demoted when its dma-buf was invalidated.
	 * Unlinking one would be a second dma_iova_unlink() of a range that is
	 * already unlinked, which corrupts the arena's mapping state -- the
	 * next allocation in the fresh domain then fails with -EADDRINUSE and
	 * the VF cannot even bring its command ring up.
	 */
	if (unmap && p->linked)
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, p->iova), p->len,
				DMA_BIDIRECTIONAL, 0);
	if (p->page)
		__free_pages(p->page, get_order(p->len));
	kfree(p);
}

/*
 * Shared zero page used to keep an awaiting_bind USER_PAGE window *mapped*.
 *
 * A placeholder installed by vfmig_iova_replay_external() reserves an IOVA
 * range and records the (kind, fw_id) identity, but used to install no IOMMU
 * mapping at all. That left a hole: LOAD_VHCA_STATE restores FW objects (QPs,
 * CQs) that already reference those user IOVAs, and the VF's datapath is
 * resumed at bind -- long before userspace runs RESTORE_CQ/QP to bind the real
 * pages. Any FW access in that window hit an absent PTE:
 *
 *   vfmig_iova: vf 0 arena ... USER_PAGE [0x21f200000, ...)
 *   DMAR: [DMA Read NO_PASID] Request device [0000:4f:00.1]
 *         fault addr 0x21f604000 [fault reason 0x71]
 *         SM: Present bit in first-level paging entry is clear
 *
 * (0x21f604000 is USER_PAGE + 0x404000, i.e. just past a 4 MB MR -- the next
 * user object's buffer.) With kernel TX also enabled on the restored VF this
 * escalated into a DMA-write storm, a TX timeout, poll_health "Fatal error 3"
 * and a CPU soft lockup that wedged the host.
 *
 * Keep the window mapped to a shared read-only-ish zero page instead, so a
 * premature FW read returns zeros and a premature write lands somewhere
 * harmless, and swap in the real physical pages when the bind arrives. The
 * invariant is: from install to destroy, an external USER_PAGE entry always
 * has an arena link -- @linked says so -- and is never an absent PTE.
 */
static struct page *vfmig_fill_page;

static int vfmig_fill_page_get(void)
{
	struct page *pg;

	if (READ_ONCE(vfmig_fill_page))
		return 0;
	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg)
		return -ENOMEM;
	if (cmpxchg(&vfmig_fill_page, NULL, pg) != NULL)
		__free_page(pg);	/* lost the race, someone else installed */
	return 0;
}

/*
 * dom->lock held. Map [iova, iova+len) onto the shared zero page, one granule
 * at a time (dma_iova_link() maps a contiguous physical range, and we want the
 * same page repeated). Unwinds itself on partial failure.
 */
static int vfmig_iova_link_fill_locked(struct vfmig_iova_domain *dom,
				       u64 iova, size_t len)
{
	phys_addr_t fill_phys;
	size_t done = 0;
	int err;

	err = vfmig_fill_page_get();
	if (err)
		return err;
	fill_phys = page_to_phys(vfmig_fill_page);

	while (done < len) {
		err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, fill_phys,
				    vfmig_arena_off(dom, iova + done),
				    VFMIG_IOVA_GRANULE, DMA_BIDIRECTIONAL, 0);
		if (err)
			goto err_unwind;
		done += VFMIG_IOVA_GRANULE;
	}
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova), len);
	if (err)
		goto err_unwind;
	return 0;

err_unwind:
	if (done)
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova), done,
				DMA_BIDIRECTIONAL, 0);
	return err;
}

/* -------- transient arena ----------------------------------------------- */

/*
 * dom->lock held. Grow the arena by one page: alloc_pages, link at
 * the next cursor IOVA, install in slots[], return the new descriptor
 * (NOT on the freelist; caller hands it to its requester directly).
 */
static struct vfmig_transient_page *
vfmig_transient_grow_locked(struct vfmig_iova_domain *dom, gfp_t gfp)
{
	struct vfmig_transient_arena *a = &dom->transient;
	struct vfmig_transient_page *tp;
	unsigned int idx;
	int err;

	if (a->n_mapped >= a->max_pages)
		return ERR_PTR(-ENOMEM);

	tp = kzalloc(sizeof(*tp), gfp);
	if (!tp)
		return ERR_PTR(-ENOMEM);
	INIT_LIST_HEAD(&tp->free_node);	/* enables list_empty() double-free
					 * detection in transient_put() */

	tp->page = alloc_pages(gfp | __GFP_ZERO, 0);
	if (!tp->page) {
		kfree(tp);
		return ERR_PTR(-ENOMEM);
	}
	tp->vaddr = page_address(tp->page);
	tp->iova  = a->cursor;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena,
			    page_to_phys(tp->page),
			    vfmig_arena_off(dom, tp->iova), PAGE_SIZE,
			    DMA_BIDIRECTIONAL, 0);
	if (err) {
		__free_pages(tp->page, 0);
		kfree(tp);
		return ERR_PTR(err);
	}
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, tp->iova), PAGE_SIZE);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, tp->iova), PAGE_SIZE,
				DMA_BIDIRECTIONAL, 0);
		__free_pages(tp->page, 0);
		kfree(tp);
		return ERR_PTR(err);
	}

	idx = (tp->iova - a->base) >> PAGE_SHIFT;
	a->slots[idx] = tp;
	a->cursor    += PAGE_SIZE;
	a->n_mapped++;

	return tp;
}

/*
 * dom->lock held. Tear down every page in the transient arena: walk
 * arena->slots[], dma_iova_unlink each mapped page, free the backing
 * page and the bookkeeping. Drains via slots[] rather than the freelist so a
 * leaked (never _put()) page is still torn down. Does not free the
 * slots[] array itself (the caller does).
 */
static void vfmig_transient_drain_locked(struct vfmig_iova_domain *dom,
					 bool unmap)
{
	struct vfmig_transient_arena *a = &dom->transient;
	unsigned int i;

	if (!a->slots)
		return;
	for (i = 0; i < a->max_pages; i++) {
		struct vfmig_transient_page *tp = a->slots[i];

		if (!tp)
			continue;
		if (unmap)
			dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
					vfmig_arena_off(dom, tp->iova),
					PAGE_SIZE, DMA_BIDIRECTIONAL, 0);
		__free_pages(tp->page, 0);
		kfree(tp);
		a->slots[i] = NULL;
	}
	INIT_LIST_HEAD(&a->free);
	a->n_mapped = 0;
	a->n_free   = 0;
}

/* -------- exported API -------------------------------------------------- */

int vfmig_iova_domain_create(struct pci_dev *vf_pdev, u32 vf_id,
			     struct vfmig_iova_domain **out)
{
	struct vfmig_iova_domain *dom;
	u64 base;
	unsigned int s;
	int err;

	if (!vf_pdev || !out)
		return -EINVAL;
	if ((u64)vf_id >= U32_MAX / 2)	/* defensive: catch overflow */
		return -EINVAL;

	base = VFMIG_IOVA_BASE + (u64)vf_id * VFMIG_IOVA_PER_VF;
	if (base < VFMIG_IOVA_BASE)	/* wrapped */
		return -ERANGE;

	/*
	 * The arena lives inside the VF's managed dma-iommu domain: its IOVA
	 * allocator is what dma_iova_alloc_fixed() reserves from and its page
	 * tables are what dma_iova_link() programs. A VF in IOMMU passthrough
	 * (an identity default domain, e.g. from iommu=pt) has neither -- the
	 * device emits physical addresses, which are neither reservable nor
	 * reproducible across a migration. Refuse tracking with an actionable
	 * message instead of the opaque -EOPNOTSUPP the reservation call
	 * would otherwise return.
	 */
	if (!use_dma_iommu(&vf_pdev->dev)) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u is in IOMMU passthrough (identity domain); migratable VFs require a managed DMA-IOMMU domain -- disable iommu=pt or set this VF's iommu_group type to DMA\n",
			 vf_id);
		return -EOPNOTSUPP;
	}

	/*
	 * The arena keeps the VF on its managed DMA-IOMMU domain and backs
	 * every migratable buffer with dma_iova_link(IOMMU_CACHE). That is
	 * a valid substitute for dma_alloc_coherent() only on a coherent
	 * device -- exactly the envelope user RDMA already requires (MR
	 * pages are mapped once and accessed by HCA + CPU with no
	 * dma_sync). Refuse tracking on a non-coherent device rather than
	 * silently handing the firmware uncached memory.
	 */
	if (!dev_is_dma_coherent(&vf_pdev->dev)) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u device is not DMA-coherent; migration unsupported\n",
			 vf_id);
		return -EOPNOTSUPP;
	}

	dom = kzalloc(sizeof(*dom), GFP_KERNEL);
	if (!dom)
		return -ENOMEM;

	mutex_init(&dom->lock);
	INIT_LIST_HEAD(&dom->pages);
	dom->user_index = RB_ROOT;
	atomic_long_set(&dom->awaiting_bind_hits, 0);
	dom->vf_id = vf_id;
	dom->base  = base;

	/*
	 * Per-slot bump cursors: each starts at its slot's window base.
	 * Slot 0 (VFMIG_SLOT_INVALID) gets a cursor too, to keep the
	 * indexing trivial -- alloc_slot rejects SLOT_INVALID before it
	 * ever touches cursor[0]. next_auto_key[] is zero-initialized by
	 * kzalloc above; first auto-assignment yields key 1.
	 */
	for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++)
		dom->cursor[s] = vfmig_iova_slot_base(dom,
						      (enum vfmig_iova_slot)s);
	/*
	 * USER_PAGE is expand-to-fill with a kcoherent carve at its base,
	 * so its cursor starts past the carve, not at slot_base.
	 */
	dom->cursor[VFMIG_SLOT_USER_PAGE] = vfmig_iova_user_page_start(dom);

	/*
	 * Transient arena owns the topmost VFMIG_IOVA_TRANSIENT_BYTES of the
	 * per-VF window, [base + PER_VF - TRANSIENT_BYTES, base + PER_VF).
	 * The static_assert in vfmig_iova.h guarantees it does not overlap
	 * the deterministic slot range. Pages are mapped lazily on demand.
	 */
	INIT_LIST_HEAD(&dom->transient.free);
	dom->transient.base      = base + VFMIG_IOVA_PER_VF -
				   VFMIG_IOVA_TRANSIENT_BYTES;
	dom->transient.end       = base + VFMIG_IOVA_PER_VF;
	dom->transient.cursor    = dom->transient.base;
	dom->transient.max_pages = VFMIG_IOVA_TRANSIENT_MAX_PAGES;
	dom->transient.slots = kcalloc(dom->transient.max_pages,
				       sizeof(*dom->transient.slots),
				       GFP_KERNEL);
	if (!dom->transient.slots) {
		err = -ENOMEM;
		goto err_free_dom;
	}

	dom->vf_pdev = pci_dev_get(vf_pdev);

	/*
	 * Reserve the fixed per-VF carveout in the VF's managed DMA-IOMMU
	 * domain. dma_iova_alloc_fixed() grabs exactly [base, base+PER_VF)
	 * or fails: an overlap with the SW-MSI cookie, an
	 * iommu_dma_get_resv_regions() window, an already-allocated IOVA,
	 * or a range past the IOMMU aperture all return an error, in which
	 * case SET_TRACKED fails here with a printed reason rather than
	 * deep inside a later cmd-ring DMA. Reserving before any other DMA
	 * traffic on this VF is a correctness requirement.
	 */
	err = dma_iova_alloc_fixed(&vf_pdev->dev, &dom->arena, base,
				   VFMIG_IOVA_PER_VF);
	if (err) {
		dev_warn(&vf_pdev->dev,
			 "vfmig_iova: vf %u could not reserve IOVA window [0x%llx, 0x%llx): %d\n",
			 vf_id, dom->base, base + VFMIG_IOVA_PER_VF, err);
		goto err_pci_put;
	}

	/*
	 * Pin the domain the reservation now lives in. Must be taken here,
	 * while the VF is still attached: at destroy time the VF may already
	 * have been removed from its group by pci_disable_sriov(), and the
	 * only way back to the iovad holding our range is this saved
	 * pointer. Released in vfmig_iova_domain_destroy().
	 */
	dom->arena_group = iommu_group_get(&vf_pdev->dev);
	dom->arena_domain = iommu_get_domain_for_dev(&vf_pdev->dev);

	dev_info(&vf_pdev->dev,
		 "vfmig_iova: vf %u arena reserved on managed domain: kernel slots [0x%llx, 0x%llx) (%u x 0x%llx) + kcoherent carve 0x%llx + USER_PAGE [0x%llx, 0x%llx) + transient [0x%llx, 0x%llx)\n",
		 vf_id, dom->base,
		 vfmig_iova_slot_base(dom, VFMIG_SLOT_USER_PAGE),
		 VFMIG_IOVA_KERNEL_NR_SLOTS, (u64)VFMIG_IOVA_SLOT_BYTES,
		 (u64)VFMIG_IOVA_KCOHERENT_BYTES,
		 vfmig_iova_user_page_start(dom), dom->transient.base,
		 dom->transient.base, dom->transient.end);

	*out = dom;
	return 0;

err_pci_put:
	pci_dev_put(dom->vf_pdev);
	dom->vf_pdev = NULL;
err_free_dom:
	kfree(dom->transient.slots);
	mutex_destroy(&dom->lock);
	kfree(dom);
	return err;
}

void vfmig_iova_domain_destroy(struct vfmig_iova_domain *dom)
{
	struct vfmig_iova_page *p, *tmp;
	struct pci_dev *vf_pdev;
	bool arena_live;

	if (!dom)
		return;
	vf_pdev = dom->vf_pdev;

	/*
	 * @arena_live tracks whether the VF is still *attached* to its
	 * domain. On the SET_TRACKED{disable} path it is, so the per-page
	 * dma_iova_unlink() calls below are both valid and required. On the
	 * teardown path this runs from mlx5_sriov_disable() *after*
	 * pci_disable_sriov() has removed the VF from its group: the page
	 * tables are already torn down, so unlinking is unnecessary and
	 * would dereference a NULL iommu_group.
	 *
	 * The *reservation* is a separate matter and is released
	 * unconditionally below. It lives in the group's DMA domain, which
	 * on a shared group (no ACS isolation between the VFs and their
	 * upstream bridge) outlives the VF -- so the range does NOT go away
	 * with the device. Skipping the free there leaked the fixed window
	 * permanently: the next SET_TRACKED for the same VF failed with
	 * "could not reserve IOVA window ...: -16", and because the leak is
	 * in the group's iovad rather than in any mlx5 state, it survived a
	 * full mlx5_core unload/reload -- making tracking work exactly once
	 * per boot. We keep @arena_domain pinned precisely so this free can
	 * still happen here.
	 */
	arena_live = vf_pdev && iommu_get_domain_for_dev(&vf_pdev->dev);

	mutex_lock(&dom->lock);
	vfmig_transient_drain_locked(dom, arena_live);
	list_for_each_entry_safe(p, tmp, &dom->pages, node) {
		list_del(&p->node);
		vfmig_iova_destroy_page_locked(dom, p, arena_live);
	}
	dom->n_pages = 0;
	dma_iova_free_fixed_domain(dom->arena_domain, &dom->arena);
	mutex_unlock(&dom->lock);

	if (dom->arena_group)
		iommu_group_put(dom->arena_group);

	if (vf_pdev) {
		dev_info(&vf_pdev->dev,
			 "vfmig_iova: vf %u arena released (%s)\n", dom->vf_id,
			 arena_live ? "VF attached" : "VF already detached");
		pci_dev_put(vf_pdev);
	}

	kfree(dom->transient.slots);
	mutex_destroy(&dom->lock);
	kfree(dom);
}

int vfmig_iova_alloc_slot(struct vfmig_iova_domain *dom,
			  enum vfmig_iova_slot slot, u64 instance_key,
			  size_t size, gfp_t gfp,
			  dma_addr_t *iova_out, void **vaddr_out)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	u64 iova, slot_end;
	u64 caller_key;
	int err;

	if (!dom || !iova_out || !vaddr_out || size == 0)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR)
		return -EINVAL;

	aligned = ALIGN(size, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	/*
	 * Auto-assign instance_key if the caller passed 0. Per-slot
	 * counter, so adding allocations in another slot doesn't perturb
	 * this slot's keys. Caller-pinned (non-zero) keys are recorded
	 * as-is and don't bump the counter. @caller_key remembers the
	 * pre-resolution value so the drift diagnostic can tell a 0/auto
	 * caller from a pinned one.
	 */
	caller_key = instance_key;
	if (instance_key == 0)
		instance_key = ++dom->next_auto_key[slot];

	iova = dom->cursor[slot];
	slot_end = vfmig_iova_slot_end(dom, slot);
	if (iova + aligned > slot_end) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u slot %u exhausted at cursor 0x%llx (slot_end 0x%llx, asked %zu)\n",
				     dom->vf_id, slot, iova, slot_end,
				     aligned);
		err = -ENOSPC;
		goto out_unlock;
	}

	/*
	 * Lookup-or-alloc at the per-slot cursor. An entry already mapped
	 * at @iova came from a prior vfmig_iova_replay_page(): the
	 * destination's probe is re-claiming a page the source snapshotted,
	 * so hand back the replayed page (which carries the source's
	 * contents) instead of installing a fresh zeroed one -- this is
	 * what makes a *migrated* VF's cmd ring / FW pages / EQ buffers
	 * functional after LOAD. The size must match the source's
	 * allocation at this slot position; a mismatch is a determinism
	 * break, not a page we can safely hand back.
	 */
	p = vfmig_iova_find_locked(dom, iova);
	if (p) {
		if (p->len != aligned) {
			dev_warn(&dom->vf_pdev->dev,
				 "vfmig_iova: vf %u slot %u replay/alloc size mismatch at IOVA 0x%llx: replayed %zu, requested %zu\n",
				 dom->vf_id, slot, iova, p->len, aligned);
			err = -EINVAL;
			goto out_unlock;
		}
		/*
		 * Diagnostic only: once drift detection is armed (LOAD
		 * finished replaying), a resolved-key mismatch means the
		 * destination's pinned/auto allocation sequence in this
		 * slot diverged from the source's. Log it but still
		 * re-claim the page -- strict -EPROTO enforcement (and the
		 * kcoherent fallback for legitimate post-restore growth)
		 * arrives with the USER_PAGE work.
		 */
		if (dom->drift_armed && p->instance_key != instance_key)
			dev_warn_ratelimited(&dom->vf_pdev->dev,
				"vfmig_iova: vf %u slot %u DRIFT: caller key %s (resolved 0x%llx) but replayed entry at IOVA 0x%llx carries key 0x%llx\n",
				dom->vf_id, slot,
				caller_key == 0 ? "0/auto" : "pinned",
				(unsigned long long)instance_key,
				(unsigned long long)iova,
				(unsigned long long)p->instance_key);
		p->slot		= slot;
		p->instance_key	= instance_key;
		dom->cursor[slot] = iova + aligned;
		*iova_out  = p->iova;
		*vaddr_out = p->vaddr;
		err = 0;
		goto out_unlock;
	}

	err = vfmig_iova_install_page_locked(dom, slot, instance_key,
					     iova, aligned, gfp, &p);
	if (err)
		goto out_unlock;

	dom->cursor[slot] = iova + aligned;
	*iova_out  = p->iova;
	*vaddr_out = p->vaddr;
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

void vfmig_iova_free_slot(struct vfmig_iova_domain *dom,
			  enum vfmig_iova_slot slot,
			  dma_addr_t iova, size_t size)
{
	struct vfmig_iova_page *p;
	size_t aligned;

	if (!dom)
		return;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: free_slot: bad slot %u for IOVA 0x%llx\n",
			 slot, (u64)iova);
		return;
	}
	aligned = ALIGN(size, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);
	p = vfmig_iova_find_locked(dom, iova);
	if (!p) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u free of unknown IOVA 0x%llx (slot %u)\n",
			 dom->vf_id, (u64)iova, slot);
		goto out_unlock;
	}
	WARN_ON_ONCE(p->slot != slot);
	if (p->len != aligned) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u free size mismatch at IOVA 0x%llx (slot %u): have %zu, asked %zu\n",
			 dom->vf_id, (u64)iova, slot, p->len, aligned);
		/* still proceed: the entry is what it is */
	}
	list_del(&p->node);
	dom->n_pages--;
	vfmig_iova_destroy_page_locked(dom, p, true);

out_unlock:
	mutex_unlock(&dom->lock);
}

int vfmig_iova_user_page_map_phys(struct vfmig_iova_domain *dom,
				  phys_addr_t phys, size_t len, gfp_t gfp,
				  dma_addr_t *iova_out)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	u64 iova, slot_end;
	int err;

	if (!dom || !iova_out || len == 0)
		return -EINVAL;
	if (!IS_ALIGNED(phys, VFMIG_IOVA_GRANULE))
		return -EINVAL;

	aligned = ALIGN(len, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	iova = dom->cursor[VFMIG_SLOT_USER_PAGE];
	slot_end = vfmig_iova_slot_end(dom, VFMIG_SLOT_USER_PAGE);
	if (iova + aligned > slot_end) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE slot exhausted at cursor 0x%llx (slot_end 0x%llx, asked %zu)\n",
				     dom->vf_id, iova, slot_end, aligned);
		err = -ENOSPC;
		goto out_unlock;
	}

	/*
	 * The cursor tracks the next fresh USER_PAGE IOVA, so a registry
	 * hit here means another allocator (kernel slot, transient, or a
	 * leaked prior map) already sits on it -- a kernel bug. Fail
	 * cleanly rather than silently overwrite. (Stage 2's LOAD-side
	 * placeholder replay will introduce a legitimate hit path here.)
	 */
	p = vfmig_iova_find_locked(dom, iova);
	if (p) {
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u USER_PAGE cursor 0x%llx already mapped (slot %u key 0x%llx len %zu); refusing to overwrite\n",
				    dom->vf_id, iova, p->slot,
				    (unsigned long long)p->instance_key,
				    p->len);
		err = -EEXIST;
		goto out_unlock;
	}

	err = vfmig_iova_install_external_phys_locked(dom,
						      VFMIG_SLOT_USER_PAGE,
						      ++dom->next_auto_key[VFMIG_SLOT_USER_PAGE],
						      iova, phys, aligned, gfp, &p);
	if (err)
		goto out_unlock;

	dom->cursor[VFMIG_SLOT_USER_PAGE] = iova + aligned;
	*iova_out = iova;
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_user_page_unmap_phys(struct vfmig_iova_domain *dom,
				    dma_addr_t iova, size_t len)
{
	struct vfmig_iova_page *p;
	size_t aligned;
	int err;

	if (!dom)
		return -EINVAL;

	aligned = ALIGN(len, VFMIG_IOVA_GRANULE);

	mutex_lock(&dom->lock);

	p = vfmig_iova_find_locked(dom, (u64)iova);
	if (!p) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap: no registry entry at IOVA 0x%llx (asked %zu)\n",
				     dom->vf_id, (u64)iova, aligned);
		err = -ENOENT;
		goto out_unlock;
	}
	if (p->slot != VFMIG_SLOT_USER_PAGE || !p->external) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap: IOVA 0x%llx is slot %u external=%d (expected USER_PAGE external)\n",
				     dom->vf_id, (u64)iova, p->slot,
				     p->external);
		err = -EINVAL;
		goto out_unlock;
	}
	if (p->len != aligned)
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u USER_PAGE unmap size mismatch at IOVA 0x%llx: have %zu, asked %zu\n",
				     dom->vf_id, (u64)iova, p->len, aligned);

	list_del(&p->node);
	dom->n_pages--;
	vfmig_iova_destroy_page_locked(dom, p, true);
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_replay_page(struct vfmig_iova_domain *dom,
			   enum vfmig_iova_slot slot, u64 instance_key,
			   dma_addr_t iova, const void *contents, size_t len)
{
	struct vfmig_iova_page *p;
	enum vfmig_iova_slot iova_slot;
	int err;

	if (!dom || !contents)
		return -EINVAL;
	if (slot <= VFMIG_SLOT_INVALID || slot >= VFMIG_SLOT_NR) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay: slot %u out of range\n",
			 dom->vf_id, slot);
		return -EINVAL;
	}
	if (slot == VFMIG_SLOT_USER_PAGE) {
		/*
		 * USER_PAGE uses a separate replay path: its wire records
		 * (added in a later patch) carry identity only, not
		 * contents, and install as awaiting-bind placeholders. A
		 * HOST_PAGE record, which does carry contents, must never
		 * target the USER_PAGE slot.
		 */
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay_page: USER_PAGE slot is not content-replayable\n",
			 dom->vf_id);
		return -EOPNOTSUPP;
	}

	/*
	 * Cross-check that the wire-claimed slot agrees with the slot the
	 * destination's own IOVA partitioning assigns to @iova. A mismatch
	 * means source and destination disagree about the slot layout
	 * (wire-incompatible CONFIG_MLX5_VFMIG_IOVA_PER_VF_GIB / slot set):
	 * the determinism guarantee is broken, so refuse rather than
	 * install at an unexpected slot.
	 */
	iova_slot = vfmig_iova_slot_from_iova(dom, (u64)iova);
	if (iova_slot != slot) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u replay: wire claims slot %u for IOVA 0x%llx but destination maps it to slot %u\n",
			 dom->vf_id, slot, (u64)iova, iova_slot);
		return -ERANGE;
	}

	mutex_lock(&dom->lock);

	/*
	 * Replay after arming is anomalous: the LOAD path arms exactly
	 * once, after every promised HOST_PAGE record has been replayed. A
	 * late replay would grow expected_count[] after the footprint was
	 * declared frozen. Refuse it.
	 */
	if (WARN_ON_ONCE(dom->drift_armed)) {
		err = -EBUSY;
		goto out_unlock;
	}

	err = vfmig_iova_install_page_locked(dom, slot, instance_key,
					     (u64)iova, len, GFP_KERNEL, &p);
	if (err)
		goto out_unlock;

	memcpy(p->vaddr, contents, len);
	dom->expected_count[slot]++;

	/*
	 * Push the slot cursor past the highest replayed IOVA so a later
	 * vfmig_iova_reset_cursor() rewinds to the slot base, and so that
	 * absent a reset fresh allocs still don't collide with replays.
	 */
	if ((u64)iova + len > dom->cursor[slot])
		dom->cursor[slot] = (u64)iova + len;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

/* -------- (instance_key, iova) secondary index ------------------------- */

/*
 * dom->lock held. Insert @new into dom->user_index, keyed by the
 * composite (instance_key, iova). A multi-page user object installs one
 * sibling entry per source-side sg -- all sharing @instance_key but at
 * distinct iovas -- so the iova tie-breaker keeps them from colliding.
 * Returns -EEXIST on a truly-duplicate (instance_key, iova) pair (a
 * kernel-state bug), else 0.
 *
 * Pre-condition: VFMIG_HUOBJ_KIND(@new->instance_key) != KIND_NONE
 * (auto-numbered entries don't go in the tree). The caller is
 * responsible for also linking @new in dom->pages.
 */
static int
vfmig_iova_user_index_insert_locked(struct vfmig_iova_domain *dom,
				    struct vfmig_iova_page *new)
{
	struct rb_node **link = &dom->user_index.rb_node;
	struct rb_node *parent = NULL;
	struct vfmig_iova_page *p;

	while (*link) {
		parent = *link;
		p = rb_entry(parent, struct vfmig_iova_page,
			     user_index_node);
		if (new->instance_key < p->instance_key)
			link = &parent->rb_left;
		else if (new->instance_key > p->instance_key)
			link = &parent->rb_right;
		else if (new->iova < p->iova)
			link = &parent->rb_left;
		else if (new->iova > p->iova)
			link = &parent->rb_right;
		else
			return -EEXIST;
	}
	rb_link_node(&new->user_index_node, parent, link);
	rb_insert_color(&new->user_index_node, &dom->user_index);
	return 0;
}

/*
 * dom->lock held. Look up the LEFTMOST (lowest-iova) external registry
 * entry whose @instance_key equals @key, or NULL if none. For a single-
 * page uobject the leftmost match is the only match; for a multi-page
 * uobject it is the head of the iova-ascending sibling chain, walked by
 * vfmig_iova_user_index_next_sibling_locked().
 */
static struct vfmig_iova_page *
vfmig_iova_user_index_lookup_locked(struct vfmig_iova_domain *dom, u64 key)
{
	struct rb_node *n = dom->user_index.rb_node;
	struct vfmig_iova_page *found = NULL;
	struct vfmig_iova_page *p;

	while (n) {
		p = rb_entry(n, struct vfmig_iova_page, user_index_node);
		if (key < p->instance_key) {
			n = n->rb_left;
		} else if (key > p->instance_key) {
			n = n->rb_right;
		} else {
			found = p;
			n = n->rb_left;
		}
	}
	return found;
}

/*
 * dom->lock held. Return the next sibling of @p sharing @p's
 * instance_key, or NULL if @p is the trailing sibling. Sibling order is
 * iova-ascending, mirroring the dom->pages primary index.
 */
static struct vfmig_iova_page *
vfmig_iova_user_index_next_sibling_locked(struct vfmig_iova_page *p)
{
	struct rb_node *next = rb_next(&p->user_index_node);
	struct vfmig_iova_page *q;

	if (!next)
		return NULL;
	q = rb_entry(next, struct vfmig_iova_page, user_index_node);
	if (q->instance_key != p->instance_key)
		return NULL;
	return q;
}

/*
 * Install a LOAD-side awaiting-bind placeholder: an external USER_PAGE
 * registry entry that reserves the wire-provided [iova, iova+len) window
 * and records the (kind, fw_id) identity in @instance_key, but installs
 * no arena link (there is no umem to point at yet -- @page / @vaddr stay
 * NULL). @instance_key must already be retagged (kind byte != NONE); the
 * placeholder is what a later slice's restore path looks up and binds.
 * Same window/alignment/duplicate validation as the phys installer.
 * Caller holds @dom->lock.
 */
static int
vfmig_iova_install_external_placeholder_locked(struct vfmig_iova_domain *dom,
					       enum vfmig_iova_slot slot,
					       u64 instance_key, u64 iova,
					       size_t len, gfp_t gfp,
					       struct vfmig_iova_page **out_p)
{
	struct vfmig_iova_page *p;
	int err;

	if (!IS_ALIGNED(iova, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(len, VFMIG_IOVA_GRANULE) ||
	    len == 0)
		return -EINVAL;
	if (slot != VFMIG_SLOT_USER_PAGE)
		return -EINVAL;
	if (VFMIG_HUOBJ_KIND(instance_key) == VFMIG_HUOBJ_KIND_NONE)
		return -EINVAL;
	if (iova < vfmig_iova_user_page_start(dom) ||
	    iova + len > vfmig_iova_slot_end(dom, slot))
		return -ERANGE;
	if (vfmig_iova_find_locked(dom, iova))
		return -EEXIST;

	p = kzalloc(sizeof(*p), gfp);
	if (!p)
		return -ENOMEM;

	p->page		 = NULL;
	p->vaddr	 = NULL;
	p->iova		 = iova;
	p->len		 = len;
	p->slot		 = slot;
	p->instance_key	 = instance_key;
	p->external	 = true;
	p->awaiting_bind = true;
	RB_CLEAR_NODE(&p->user_index_node);

	err = vfmig_iova_user_index_insert_locked(dom, p);
	if (err) {
		kfree(p);
		return err;
	}

	/*
	 * Back the reserved window with the shared zero page so it is present
	 * in the IOMMU from the moment it exists. See vfmig_fill_page.
	 */
	err = vfmig_iova_link_fill_locked(dom, iova, len);
	if (err) {
		if (!RB_EMPTY_NODE(&p->user_index_node))
			rb_erase(&p->user_index_node, &dom->user_index);
		kfree(p);
		return err;
	}
	p->linked = true;

	vfmig_iova_insert_locked(dom, p);
	*out_p = p;
	return 0;
}

/*
 * Replay one HOST_USER_PAGE record into @dom on the LOAD/destination
 * side: install an awaiting-bind placeholder at the wire-provided @iova
 * for the (kind, fw_id) packed into @instance_key. Unlike
 * vfmig_iova_replay_page() this carries no contents -- the umem pages are
 * the migration tool's to restore -- so it only reserves the IOVA window
 * and records the identity. Bumps the USER_PAGE expected-count and pushes
 * the slot cursor past the placeholder, mirroring replay_page. Must run
 * before the domain is drift-armed. Returns 0 or a negative errno.
 */
int vfmig_iova_replay_external(struct vfmig_iova_domain *dom,
			       enum vfmig_iova_slot slot, u64 instance_key,
			       dma_addr_t iova, size_t len)
{
	struct vfmig_iova_page *p;
	int err;

	if (!dom)
		return -EINVAL;

	mutex_lock(&dom->lock);

	if (WARN_ON_ONCE(dom->drift_armed)) {
		err = -EBUSY;
		goto out_unlock;
	}

	err = vfmig_iova_install_external_placeholder_locked(dom, slot,
							     instance_key,
							     (u64)iova, len,
							     GFP_KERNEL, &p);
	if (err)
		goto out_unlock;

	dom->expected_count[slot]++;
	if ((u64)iova + len > dom->cursor[slot])
		dom->cursor[slot] = (u64)iova + len;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

/*
 * Place an already-DMA-mapped dma-buf scatterlist into @dom's USER_PAGE
 * window, the dma-buf analogue of mlx5_vfmig_map_umem().
 *
 * A VA umem is placed before it is ever DMA-mapped, so that path can map
 * sg_phys() straight into the arena. A dma-buf cannot: the exporter owns the
 * mapping and has already produced addresses in the VF's *default* domain by
 * the time we see the sgt (dma_buf_map_attachment()), and its pages are
 * frequently not struct-page-backed (GPU BAR memory), so sg_phys() is
 * meaningless here. Recover the physical address the exporter mapped by
 * walking the default domain -- the same iommu_iova_to_phys() trick the
 * destination side already uses in vfmig_iova_relocate_dmabuf_mr() -- and
 * add a second, deterministic arena mapping of that same physical page.
 *
 * The exporter's original mapping is left intact; only sg_dma_address() is
 * rewritten to the arena IOVA so the mkey is built against a snapshot-able
 * address. ib_core saves and restores the original addresses around this
 * (see ib_umem_dmabuf_place()), so the exporter still unmaps what it mapped.
 *
 * Without this the dma-buf MR never appears in the arena registry at all,
 * mlx5_vfmig_retag_user_mr() finds nothing to promote and folds its -ENOENT
 * to success, SAVE emits no HOST_USER_PAGE record, and the destination fails
 * with "relocate_dmabuf_mr: no placeholder at key=... (KIND_MR)".
 */
/*
 * dom->lock held. Drop the arena link for @p but keep the registry entry,
 * its identity and its place in the user_index -- i.e. demote a live
 * external mapping back to the awaiting_bind placeholder state that
 * vfmig_iova_replay_external() creates on the destination side.
 *
 * This is what a movable dma-buf needs at checkpoint time. cuda-checkpoint
 * evicts the GPU allocation, the exporter fires move_notify, and ib_core
 * unmaps the dma-buf -- all *before* SAVE_VHCA_STATE walks the arena. If we
 * destroyed the entry there, SAVE would find external=0 and emit no
 * HOST_USER_PAGE record, so the destination would have no placeholder and
 * mlx5_ib_restore_mr_dmabuf -> vfmig_iova_relocate_dmabuf_mr would fail with
 * "no placeholder at key=... (KIND_MR)". The physical page is legitimately
 * gone at that point, but the *identity* (kind, fw_id, iova, len) is exactly
 * what the migration record is made of, so it must outlive the mapping.
 */
static void vfmig_iova_user_page_demote_locked(struct vfmig_iova_domain *dom,
					       struct vfmig_iova_page *p)
{
	if (p->awaiting_bind)
		return;			/* already demoted */
	dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
			vfmig_arena_off(dom, p->iova), p->len,
			DMA_BIDIRECTIONAL, 0);
	p->linked = false;
	/*
	 * Put the shared zero page back so the window stays present while the
	 * entry waits to be re-bound; a dma-buf can be invalidated while the
	 * NIC still has the old address in a descriptor.
	 */
	if (!vfmig_iova_link_fill_locked(dom, p->iova, p->len))
		p->linked = true;
	p->awaiting_bind = true;
}

/*
 * dom->lock held. Re-establish the arena link for a previously demoted
 * entry, at its original IOVA. Used when a movable dma-buf is mapped again
 * after an invalidation: reusing the same window keeps the (kind, fw_id)
 * identity and the IOVA the mkey was built against stable across the
 * eviction, instead of stranding the old placeholder and allocating a
 * second window for the same MR.
 */
static int vfmig_iova_user_page_rebind_locked(struct vfmig_iova_domain *dom,
					      struct vfmig_iova_page *p,
					      phys_addr_t phys)
{
	int err;

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
			    vfmig_arena_off(dom, p->iova), p->len,
			    DMA_BIDIRECTIONAL, 0);
	if (err)
		return err;
	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, p->iova), p->len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, p->iova), p->len,
				DMA_BIDIRECTIONAL, 0);
		return err;
	}
	p->awaiting_bind = false;
	return 0;
}

int vfmig_iova_map_dmabuf_sgt(struct vfmig_iova_domain *dom,
			      struct sg_table *sgt, dma_addr_t *place_iova)
{
	struct iommu_domain *default_dom;
	struct scatterlist *s;
	unsigned int i, mapped = 0;
	int err;

	if (!dom || !sgt)
		return -EINVAL;

	default_dom = iommu_get_domain_for_dev(vfmig_dom_dev(dom));
	if (!default_dom)
		return -ENODEV;

	for_each_sgtable_dma_sg(sgt, s, i) {
		dma_addr_t cur = sg_dma_address(s);
		unsigned int off = cur & ~PAGE_MASK;
		unsigned int len = sg_dma_len(s);
		phys_addr_t phys;
		dma_addr_t iova;

		phys = iommu_iova_to_phys(default_dom, cur & PAGE_MASK);
		if (!phys) {
			dev_warn_ratelimited(vfmig_dom_dev(dom),
					     "vfmig_iova: vf %u dmabuf place: iommu_iova_to_phys(0x%llx) returned 0\n",
					     dom->vf_id,
					     (unsigned long long)(cur & PAGE_MASK));
			err = -ENXIO;
			goto err_undo;
		}

		/*
		 * Re-map after an invalidation: rebind the demoted placeholder
		 * at the window this segment used before, so the MR keeps the
		 * identity and IOVA it was registered with.
		 */
		if (place_iova && place_iova[i]) {
			struct vfmig_iova_page *p;

			mutex_lock(&dom->lock);
			p = vfmig_iova_find_locked(dom, place_iova[i] & PAGE_MASK);
			if (p && p->external)
				err = vfmig_iova_user_page_rebind_locked(dom, p,
									phys);
			else
				err = -ENOENT;
			mutex_unlock(&dom->lock);
			if (!err) {
				sg_dma_address(s) = place_iova[i];
				mapped++;
				continue;
			}
			/* placeholder gone -- fall through to a fresh window */
		}

		err = vfmig_iova_user_page_map_phys(dom, phys,
						    PAGE_ALIGN(len + off),
						    GFP_KERNEL, &iova);
		if (err)
			goto err_undo;

		sg_dma_address(s) = iova + off;
		mapped++;
	}

	return 0;

err_undo:
	for_each_sgtable_dma_sg(sgt, s, i) {
		dma_addr_t iova;
		unsigned int off, len;

		if (i >= mapped)
			break;
		iova = sg_dma_address(s);
		off  = iova & ~PAGE_MASK;
		len  = sg_dma_len(s);
		(void)vfmig_iova_user_page_unmap_phys(dom, iova - off,
						      PAGE_ALIGN(len + off));
	}
	return err;
}

/*
 * Reverse of vfmig_iova_map_dmabuf_sgt(): drop the arena mappings. The
 * caller (ib_core) restores the exporter's original sg_dma_address values
 * afterwards, so this only has to release what we added.
 */
void vfmig_iova_unmap_dmabuf_sgt(struct vfmig_iova_domain *dom,
				 struct sg_table *sgt, bool final)
{
	struct scatterlist *s;
	unsigned int i;

	if (!dom || !sgt)
		return;

	for_each_sgtable_dma_sg(sgt, s, i) {
		dma_addr_t iova = sg_dma_address(s);
		unsigned int off = iova & ~PAGE_MASK;
		unsigned int len = sg_dma_len(s);
		struct vfmig_iova_page *p;

		/*
		 * Keep any entry an MR has claimed, whether this is a transient
		 * invalidation or a final revoke of the dma-buf.
		 *
		 * The identity record describes the *MR*, not the umem backing
		 * it, and during a checkpoint the two do not die together:
		 * cuda-checkpoint tears down the CUDA context, which revokes
		 * the dma-buf and destroys the umem (final=1 here), while the
		 * mlx5 MR uobject lives on and is exactly what CRIU restores.
		 * Measured ordering on a dump:
		 *
		 *   t=400.1  SAVE_VHCA_STATE walks the arena
		 *   t=410.9  PLACE + RETAG of the *next* registration
		 *
		 * i.e. the MR's umem was already gone before SAVE ran. Freeing
		 * the entry on revoke is what left SAVE with external=0, no
		 * HOST_USER_PAGE record, and hence no destination placeholder
		 * for vfmig_iova_relocate_dmabuf_mr() to bind onto.
		 *
		 * Demoting instead keeps (kind, fw_id, iova, len) alive with no
		 * arena link -- the same awaiting_bind shape the LOAD side
		 * installs -- so SAVE still sees the MR. The entry is reclaimed
		 * with the domain at SET_TRACKED{disable} / VF teardown.
		 */
		{
			mutex_lock(&dom->lock);
			p = vfmig_iova_find_locked(dom, (u64)(iova - off));
			if (p && p->external &&
			    VFMIG_HUOBJ_KIND(p->instance_key) !=
				    VFMIG_HUOBJ_KIND_NONE) {
				vfmig_iova_user_page_demote_locked(dom, p);
				mutex_unlock(&dom->lock);
				continue;
			}
			mutex_unlock(&dom->lock);
		}

		(void)vfmig_iova_user_page_unmap_phys(dom, iova - off,
						      PAGE_ALIGN(len + off));
	}
}

int vfmig_iova_retag_external_range(struct vfmig_iova_domain *dom,
				    dma_addr_t iova_base, size_t length,
				    u64 new_instance_key)
{
	u8 new_kind = VFMIG_HUOBJ_KIND(new_instance_key);
	struct vfmig_iova_page *p;
	u64 base = (u64)iova_base;
	unsigned int retagged = 0;
	int err = 0;
	u64 limit;

	if (!dom || length == 0)
		return -EINVAL;
	limit = base + length;
	if (!IS_ALIGNED(base, VFMIG_IOVA_GRANULE) ||
	    !IS_ALIGNED(length, VFMIG_IOVA_GRANULE))
		return -EINVAL;
	if (new_kind == VFMIG_HUOBJ_KIND_NONE)
		return -EINVAL;

	mutex_lock(&dom->lock);

	/*
	 * dom->pages is sorted by IOVA, so a single forward walk covers
	 * every entry overlapping [base, limit). A multi-page user object
	 * (umem spanning >1 page) yields multiple entries in the range,
	 * one per source-side sg, all retagged with the same key.
	 */
	list_for_each_entry(p, &dom->pages, node) {
		u64 p_end = p->iova + p->len;

		if (p->iova >= limit)
			break;		/* sorted: past the range */
		if (p_end <= base)
			continue;	/* before the range */
		if (!p->external)
			continue;	/* kernel slot; skip silently */

		if (p->instance_key == new_instance_key) {
			retagged++;	/* idempotent re-retag: no-op */
			continue;
		}
		if (VFMIG_HUOBJ_KIND(p->instance_key) !=
		    VFMIG_HUOBJ_KIND_NONE) {
			/*
			 * Already claimed by a different (kind, fw_id):
			 * overlapping umem ranges from two uobject
			 * creations. Source-side bug; roll back below.
			 */
			err = -EEXIST;
			break;
		}
		/*
		 * Auto-numbered (kind == NONE) entry: claim the key and
		 * add it to the (instance_key, iova) secondary index. With
		 * the composite ordering this only fails on a duplicate
		 * (key, iova) pair (a kernel-state bug); either way the
		 * key write is reverted and the whole call rolls back.
		 */
		p->instance_key = new_instance_key;
		err = vfmig_iova_user_index_insert_locked(dom, p);
		if (err) {
			p->instance_key = 0;
			break;
		}
		retagged++;
	}

	if (err) {
		/*
		 * Revert every entry we retagged in this call -- the only
		 * entries in [base, limit) whose key now equals
		 * @new_instance_key -- back to the auto-numbered sentinel,
		 * removing each from the secondary index as we go.
		 */
		list_for_each_entry(p, &dom->pages, node) {
			u64 p_end = p->iova + p->len;

			if (p->iova >= limit)
				break;
			if (p_end <= base)
				continue;
			if (!p->external)
				continue;
			if (p->instance_key != new_instance_key)
				continue;
			if (!RB_EMPTY_NODE(&p->user_index_node)) {
				rb_erase(&p->user_index_node,
					 &dom->user_index);
				RB_CLEAR_NODE(&p->user_index_node);
			}
			p->instance_key = 0;
		}
		goto out_unlock;
	}

	if (retagged == 0) {
		/*
		 * No external entries on the range: the umem was mapped
		 * through a non-vfmig DMA path, or the callsite ran before
		 * the dma_map that plants the entries.
		 */
		err = -ENOENT;
	}

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}

int vfmig_iova_bind_user_object(struct vfmig_iova_domain *dom,
				u8 kind, u64 fw_id,
				struct sg_table *sgt)
{
	struct vfmig_iova_page *head, *sib;
	u64 instance_key;
	u64 iova_cur, iova_start, sib_walk;
	size_t reg_total = 0;
	size_t sgt_total = 0;
	unsigned int n_siblings = 0;
	struct scatterlist *sg;
	unsigned int i;
	int err;

	if (!dom || !sgt || sgt->orig_nents == 0)
		return -EINVAL;
	if (kind == VFMIG_HUOBJ_KIND_NONE || kind >= VFMIG_HUOBJ_KIND_NR)
		return -EINVAL;

	instance_key = VFMIG_HUOBJ_KEY(kind, fw_id);

	mutex_lock(&dom->lock);

	head = vfmig_iova_user_index_lookup_locked(dom, instance_key);
	if (!head) {
		err = -ENOENT;
		goto out_unlock;
	}

	/*
	 * Walk every sibling under @instance_key (a multi-page user
	 * object produces one registry entry per source-side sg, all
	 * sharing the key at distinct iovas) and validate in one pass:
	 * each is an external USER_PAGE entry, still awaiting bind
	 * (all-or-nothing: a partial-bound chain is a kernel-state
	 * bug), and its iova is tightly contiguous with the previous
	 * sibling's end (replay_external re-installs the exact source
	 * layout, so contiguity always holds). Accumulate reg_total so
	 * the destination umem's byte coverage can be cross-checked.
	 */
	sib_walk = head->iova;
	for (sib = head; sib;
	     sib = vfmig_iova_user_index_next_sibling_locked(sib)) {
		if (!sib->external || sib->slot != VFMIG_SLOT_USER_PAGE) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sibling %u not a USER_PAGE entry (slot=%u external=%d)\n",
					    dom->vf_id, kind,
					    (unsigned long long)fw_id,
					    n_siblings, sib->slot,
					    sib->external);
			err = -EINVAL;
			goto out_unlock;
		}
		if (!sib->awaiting_bind) {
			err = -EBUSY;
			goto out_unlock;
		}
		if (sib->iova != sib_walk) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sibling %u iova 0x%llx not contiguous with 0x%llx\n",
					    dom->vf_id, kind,
					    (unsigned long long)fw_id,
					    n_siblings,
					    (unsigned long long)sib->iova,
					    (unsigned long long)sib_walk);
			err = -EINVAL;
			goto out_unlock;
		}
		sib_walk = sib->iova + sib->len;
		reg_total += sib->len;
		n_siblings++;
	}

	/*
	 * The destination's ib_umem_pin sg_table must cover the same
	 * byte length the source SAVE'd (summed across siblings); a
	 * mismatch means the verb is binding the wrong umem. The dst sg
	 * split need not match the source sibling split -- we map the
	 * dst sgs sequentially at consecutive iovas from head->iova.
	 */
	for_each_sgtable_sg(sgt, sg, i)
		sgt_total += sg->length;
	if (sgt_total != reg_total) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u bind: kind=%u fw_id=0x%llx sgt total %zu != registry total %zu (%u sibling(s))\n",
				     dom->vf_id, kind,
				     (unsigned long long)fw_id, sgt_total,
				     reg_total, n_siblings);
		err = -EINVAL;
		goto out_unlock;
	}

	/*
	 * One dma_iova_link per dst sg. sg->offset is 0 and sg->length is
	 * PAGE_SIZE-aligned for umem-pinned sg_tables; validate per sg
	 * so a future non-umem caller fails loudly rather than tripping
	 * the link path's internal alignment WARN.
	 */
	iova_start = head->iova;
	iova_cur   = iova_start;

	/*
	 * Each sibling placeholder is currently mapped to the shared zero page
	 * (see vfmig_fill_page) so its window is never an absent PTE. Drop
	 * those mappings before linking the caller's real pages over the same
	 * IOVAs -- dma_iova_link() onto an already-mapped range returns
	 * -EADDRINUSE, which surfaces as
	 *   RDMA: RESTORE_CQ(target_handle=..., ...) failed: -98
	 */
	for (sib = head; sib;
	     sib = vfmig_iova_user_index_next_sibling_locked(sib)) {
		if (!sib->linked)
			continue;
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, sib->iova), sib->len,
				DMA_BIDIRECTIONAL, 0);
		sib->linked = false;
	}

	for_each_sgtable_sg(sgt, sg, i) {
		phys_addr_t phys = page_to_phys(sg_page(sg)) + sg->offset;

		if (!IS_ALIGNED(phys, VFMIG_IOVA_GRANULE) ||
		    !IS_ALIGNED((size_t)sg->length, VFMIG_IOVA_GRANULE) ||
		    sg->length == 0) {
			dev_err_ratelimited(&dom->vf_pdev->dev,
					    "vfmig_iova: vf %u bind: sg[%u] not page-aligned (phys 0x%llx len %u offset %u)\n",
					    dom->vf_id, i,
					    (unsigned long long)phys,
					    sg->length, sg->offset);
			err = -EINVAL;
			goto out_rollback;
		}
		err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
				    vfmig_arena_off(dom, iova_cur),
				    sg->length, DMA_BIDIRECTIONAL, 0);
		if (err)
			goto out_rollback;

		sg_dma_address(sg) = iova_cur;
		sg_dma_len(sg)	   = sg->length;
		iova_cur += sg->length;
	}

	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, iova_start),
			    iova_cur - iova_start);
	if (err)
		goto out_rollback;

	/*
	 * All-or-nothing: every sibling flips together so a partial
	 * bind is never observable. @awaiting_bind_hits counts binds
	 * (one per uobject), not pages.
	 */
	for (sib = head; sib;
	     sib = vfmig_iova_user_index_next_sibling_locked(sib)) {
		sib->awaiting_bind = false;
		sib->linked = true;
	}
	atomic_long_inc(&dom->awaiting_bind_hits);
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;

out_rollback:
	/*
	 * Undo the dma_iova_links issued in this call. The caller treats
	 * the umem as opaque on error and drops pins via
	 * ib_umem_release(); every sibling stays awaiting_bind=true for
	 * retry.
	 */
	if (iova_cur > iova_start)
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, iova_start),
				iova_cur - iova_start, DMA_BIDIRECTIONAL, 0);
	goto out_unlock;
}
EXPORT_SYMBOL(vfmig_iova_bind_user_object);

/*
 * Single-segment phys-address analog of vfmig_iova_bind_user_object(),
 * for callers whose pages are not struct-page-backed (GPU/peer BAR
 * memory reached via a dma-buf import) and so cannot walk sg_page().
 * Binds exactly one physical range at the existing (kind, fw_id)
 * placeholder's IOVA -- the placeholder must already exist (installed
 * by vfmig_iova_replay_external() from a HOST_USER_PAGE wire record)
 * and be a single-entry (non-sibling-chained) USER_PAGE placeholder.
 * The bind length is always the placeholder's own recorded @len (the
 * SAVE-side authoritative length); @len is only used as a consistency
 * check against that recorded value, not as the actual dma_iova_link
 * length.
 *
 * @phys must be VFMIG_IOVA_GRANULE-aligned.
 *
 * Returns 0 on success (*@iova_out set to the placeholder's IOVA), or:
 *   -ENOENT no placeholder at (kind, fw_id)
 *   -EINVAL non-USER_PAGE / non-external placeholder, sibling-chained
 *           placeholder (multi-segment GPU/peer dma-buf MRs are not
 *           supported by this entry point), or length mismatch
 *   -EBUSY  placeholder already bound (double-bind)
 *   <0      dma_iova_link/_sync failure (rolled back; placeholder
 *           retained for retry)
 */
int vfmig_iova_bind_user_mmio_phys(struct vfmig_iova_domain *dom, u8 kind,
				   u64 fw_id, phys_addr_t phys, size_t len,
				   dma_addr_t *iova_out)
{
	struct vfmig_iova_page *placeholder;
	u64 instance_key;
	size_t aligned_len;
	int err;

	if (!dom || !iova_out || len == 0)
		return -EINVAL;
	if (!IS_ALIGNED(phys, VFMIG_IOVA_GRANULE))
		return -EINVAL;
	if (kind == VFMIG_HUOBJ_KIND_NONE || kind >= VFMIG_HUOBJ_KIND_NR)
		return -EINVAL;

	aligned_len = PAGE_ALIGN(len);
	instance_key = VFMIG_HUOBJ_KEY(kind, fw_id);

	mutex_lock(&dom->lock);

	placeholder = vfmig_iova_user_index_lookup_locked(dom, instance_key);
	if (!placeholder) {
		err = -ENOENT;
		goto out_unlock;
	}
	if (!placeholder->external || placeholder->slot != VFMIG_SLOT_USER_PAGE) {
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u bind_mmio_phys: kind=%u fw_id=0x%llx placeholder is not an external USER_PAGE entry (slot=%u external=%d)\n",
				    dom->vf_id, kind,
				    (unsigned long long)fw_id,
				    placeholder->slot, placeholder->external);
		err = -EINVAL;
		goto out_unlock;
	}
	if (!placeholder->awaiting_bind) {
		err = -EBUSY;
		goto out_unlock;
	}
	if (vfmig_iova_user_index_next_sibling_locked(placeholder)) {
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u bind_mmio_phys: kind=%u fw_id=0x%llx placeholder has multiple siblings -- multi-segment GPU/peer dma-buf MRs are not supported by this entry point\n",
				    dom->vf_id, kind, (unsigned long long)fw_id);
		err = -EINVAL;
		goto out_unlock;
	}
	if (aligned_len != placeholder->len) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: vf %u bind_mmio_phys: kind=%u fw_id=0x%llx phys len %zu != placeholder len %zu\n",
				     dom->vf_id, kind, (unsigned long long)fw_id,
				     aligned_len, placeholder->len);
		err = -EINVAL;
		goto out_unlock;
	}

	/*
	 * The placeholder is mapped to the shared zero page; drop that before
	 * linking the caller's real pages at the same IOVA.
	 */
	if (placeholder->linked) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, placeholder->iova),
				placeholder->len, DMA_BIDIRECTIONAL, 0);
		placeholder->linked = false;
	}

	err = dma_iova_link(vfmig_dom_dev(dom), &dom->arena, phys,
			    vfmig_arena_off(dom, placeholder->iova),
			    placeholder->len, DMA_BIDIRECTIONAL, 0);
	if (err)
		goto out_unlock;

	err = dma_iova_sync(vfmig_dom_dev(dom), &dom->arena,
			    vfmig_arena_off(dom, placeholder->iova),
			    placeholder->len);
	if (err) {
		dma_iova_unlink(vfmig_dom_dev(dom), &dom->arena,
				vfmig_arena_off(dom, placeholder->iova),
				placeholder->len, DMA_BIDIRECTIONAL, 0);
		goto out_unlock;
	}

	placeholder->linked = true;
	placeholder->awaiting_bind = false;
	atomic_long_inc(&dom->awaiting_bind_hits);
	*iova_out = placeholder->iova;
	err = 0;

out_unlock:
	mutex_unlock(&dom->lock);
	return err;
}
EXPORT_SYMBOL(vfmig_iova_bind_user_mmio_phys);

/*
 * GPU/peer dma-buf restore-side relocate: moves the physical page(s)
 * that a freshly-imported dma-buf's dma_buf_map_attachment() already
 * eagerly mapped at @fresh_iova (in the VF's ordinary default
 * dma-iommu domain) to the (KIND_MR, @mkey_index) placeholder's
 * deterministic IOVA in the vfmig arena. Unlike
 * vfmig_iova_bind_user_object() / vfmig_iova_bind_user_mmio_phys(),
 * which bind not-yet-DMA-mapped pages directly at the placeholder's
 * IOVA, a dma-buf import has no such two-phase split -- the eager map
 * already happened by the time this is called, so the physical page
 * has to be read back (iommu_iova_to_phys against the VF's own
 * default domain, which is where dma_buf_map_attachment landed it)
 * and then bound at the placeholder's IOVA via
 * vfmig_iova_bind_user_mmio_phys(). The eager mapping at @fresh_iova
 * is left in place for the caller's normal dma-buf teardown path to
 * unwind; only a second, additional mapping is established here.
 *
 * @final_iova_out: on success, the placeholder's IOVA. The caller
 * must fix up the umem's sgt (sg_dma_address) to this value before
 * the mkey/ibmr is committed.
 */
int vfmig_iova_relocate_dmabuf_mr(struct vfmig_iova_domain *dom,
				  u32 mkey_index, dma_addr_t fresh_iova,
				  dma_addr_t *final_iova_out)
{
	struct vfmig_iova_page *placeholder;
	struct iommu_domain *default_dom;
	u64 instance_key;
	size_t placeholder_len;
	phys_addr_t phys;

	if (!dom || !final_iova_out)
		return -EINVAL;
	if (mkey_index == 0 || (mkey_index & ~0xffffffU))
		return -EINVAL;

	instance_key = VFMIG_HUOBJ_KEY(VFMIG_HUOBJ_KIND_MR, mkey_index);

	mutex_lock(&dom->lock);
	placeholder = vfmig_iova_user_index_lookup_locked(dom, instance_key);
	if (!placeholder) {
		mutex_unlock(&dom->lock);
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u relocate_dmabuf_mr: mkey_index=0x%x no placeholder at key=0x%llx (KIND_MR)\n",
				    dom->vf_id, mkey_index,
				    (unsigned long long)instance_key);
		return -ENOENT;
	}
	placeholder_len = placeholder->len;
	mutex_unlock(&dom->lock);

	default_dom = iommu_get_domain_for_dev(vfmig_dom_dev(dom));
	if (!default_dom)
		return -ENODEV;

	phys = iommu_iova_to_phys(default_dom, fresh_iova);
	if (!phys) {
		dev_err_ratelimited(&dom->vf_pdev->dev,
				    "vfmig_iova: vf %u relocate_dmabuf_mr: mkey_index=0x%x iommu_iova_to_phys(fresh_iova=0x%llx) returned 0\n",
				    dom->vf_id, mkey_index,
				    (unsigned long long)fresh_iova);
		return -ENOENT;
	}

	return vfmig_iova_bind_user_mmio_phys(dom, VFMIG_HUOBJ_KIND_MR,
					      (u64)mkey_index, phys,
					      placeholder_len, final_iova_out);
}
EXPORT_SYMBOL(vfmig_iova_relocate_dmabuf_mr);

/*
 * Dump-side VA disambiguation: does @target_mkey_index's already-live
 * MR resolve to the same physical memory as a throwaway probe dma-buf
 * import that just landed at @probe_iova? Both IOVAs are translated
 * via the VF's own default dma-iommu domain -- the target's USER_PAGE
 * arena link and the probe's ordinary eager dma-buf map both live in
 * that same underlying domain (the arena is a reserved carveout
 * within it, not a separate domain object), so a single
 * iommu_iova_to_phys() path serves both. Read-only: never mutates the
 * registry or any IOMMU mapping.
 */
int vfmig_iova_probe_dmabuf_mr(struct vfmig_iova_domain *dom,
			       u32 target_mkey_index, dma_addr_t probe_iova,
			       bool *match_out)
{
	struct vfmig_iova_page *target;
	struct iommu_domain *default_dom;
	u64 instance_key;
	u64 target_iova;
	phys_addr_t target_phys, probe_phys;

	if (!dom || !match_out)
		return -EINVAL;
	if (target_mkey_index == 0 || (target_mkey_index & ~0xffffffU))
		return -EINVAL;

	*match_out = false;
	instance_key = VFMIG_HUOBJ_KEY(VFMIG_HUOBJ_KIND_MR, target_mkey_index);

	mutex_lock(&dom->lock);
	target = vfmig_iova_user_index_lookup_locked(dom, instance_key);
	if (!target) {
		mutex_unlock(&dom->lock);
		return -ENOENT;
	}
	if (!target->external || target->slot != VFMIG_SLOT_USER_PAGE) {
		mutex_unlock(&dom->lock);
		return -EINVAL;
	}
	target_iova = target->iova;
	mutex_unlock(&dom->lock);

	default_dom = iommu_get_domain_for_dev(vfmig_dom_dev(dom));
	if (!default_dom)
		return -ENODEV;

	target_phys = iommu_iova_to_phys(default_dom, target_iova);
	probe_phys = iommu_iova_to_phys(default_dom, probe_iova);

	if (target_phys && probe_phys && target_phys == probe_phys)
		*match_out = true;

	return 0;
}
EXPORT_SYMBOL(vfmig_iova_probe_dmabuf_mr);


void vfmig_iova_reset_cursor(struct vfmig_iova_domain *dom)
{
	unsigned int s;
	u64 user_page_hwm;

	if (!dom)
		return;
	mutex_lock(&dom->lock);
	/*
	 * Snapshot the USER_PAGE cursor BEFORE the per-slot reset.
	 * Stage-2 replay (vfmig_iova_replay_external) bumps this cursor
	 * monotonically to (highest_replayed_iova + length) so fresh
	 * post-restore user_page_map_phys() calls land above source-side
	 * replayed placeholders. The loop below would otherwise clobber
	 * that high-water mark with slot_base, and the post-loop adjust
	 * only lifts to user_page_start -- the bottom of the replay
	 * region, where the lowest-IOVA placeholder lives. The first
	 * fresh post-restore user_page allocation would then collide at
	 * user_page_start with the replayed placeholder there and return
	 * -EEXIST. max_t() with user_page_start preserves the replayed
	 * high-water mark on LOAD probe arcs and still ratchets up to
	 * user_page_start on first-time / non-replay arcs (where the
	 * pre-loop value is slot_base, below user_page_start).
	 */
	user_page_hwm = dom->cursor[VFMIG_SLOT_USER_PAGE];

	for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++) {
		dom->cursor[s] = vfmig_iova_slot_base(dom,
						      (enum vfmig_iova_slot)s);
		dom->next_auto_key[s] = 0;
	}
	/* USER_PAGE floors at user_page_start but preserves the HWM. */
	dom->cursor[VFMIG_SLOT_USER_PAGE] =
		max_t(u64, user_page_hwm, vfmig_iova_user_page_start(dom));
	mutex_unlock(&dom->lock);
}

void vfmig_iova_arm_drift_detection(struct vfmig_iova_domain *dom)
{
	unsigned int s;
	u32 total = 0;

	if (!dom)
		return;
	mutex_lock(&dom->lock);
	if (!dom->drift_armed) {
		dom->drift_armed = true;
		for (s = 0; s < VFMIG_IOVA_NR_SLOTS; s++)
			total += dom->expected_count[s];
		dev_info(&dom->vf_pdev->dev,
			 "vfmig_iova: vf %u drift detection armed (replays: cmd_ring=%u fw_page=%u eq_buf=%u frag_buf=%u db_page=%u dma_coherent=%u, total=%u)\n",
			 dom->vf_id,
			 dom->expected_count[VFMIG_SLOT_CMD_RING],
			 dom->expected_count[VFMIG_SLOT_FW_PAGE],
			 dom->expected_count[VFMIG_SLOT_EQ_BUF],
			 dom->expected_count[VFMIG_SLOT_FRAG_BUF],
			 dom->expected_count[VFMIG_SLOT_DB_PAGE],
			 dom->expected_count[VFMIG_SLOT_DMA_COHERENT],
			 total);
	}
	mutex_unlock(&dom->lock);
}

int vfmig_iova_for_each(struct vfmig_iova_domain *dom,
			vfmig_iova_for_each_fn cb, void *ctx)
{
	struct vfmig_iova_page *p;
	int ret = 0;

	if (!dom || !cb)
		return -EINVAL;

	mutex_lock(&dom->lock);
	list_for_each_entry(p, &dom->pages, node) {
		/*
		 * External (USER_PAGE, caller-owned) entries have no
		 * kernel-virtual @vaddr for the callback to read; SAVE's
		 * HOST_PAGE memcpy would dereference NULL. They are emitted
		 * separately via the external-iteration path, so skip them
		 * here.
		 */
		if (p->external)
			continue;
		ret = cb(p->slot, p->instance_key, p->iova, p->vaddr,
			 p->len, ctx);
		if (ret)
			break;
	}
	mutex_unlock(&dom->lock);
	return ret;
}

int vfmig_iova_for_each_external(struct vfmig_iova_domain *dom,
				 vfmig_iova_for_each_external_fn cb,
				 void *ctx)
{
	struct vfmig_iova_page *p;
	int ret = 0;

	if (!dom || !cb)
		return -EINVAL;

	mutex_lock(&dom->lock);
	list_for_each_entry(p, &dom->pages, node) {
		if (!p->external)
			continue;
		ret = cb(VFMIG_HUOBJ_KIND(p->instance_key),
			 VFMIG_HUOBJ_FWID(p->instance_key),
			 p->iova, p->len, ctx);
		if (ret)
			break;
	}
	mutex_unlock(&dom->lock);
	return ret;
}

int vfmig_iova_transient_get(struct vfmig_iova_domain *dom,
			     size_t size, gfp_t gfp,
			     void **vaddr_out, dma_addr_t *iova_out)
{
	struct vfmig_transient_arena *a;
	struct vfmig_transient_page *tp;
	int err;

	if (!dom || !vaddr_out || !iova_out || size == 0)
		return -EINVAL;

	if (size > PAGE_SIZE) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: transient_get(size=%zu) > PAGE_SIZE not supported\n",
				     size);
		return -EINVAL;
	}

	if (gfp & (__GFP_COMP | __GFP_DMA | __GFP_DMA32 | __GFP_HIGHMEM)) {
		dev_warn_ratelimited(&dom->vf_pdev->dev,
				     "vfmig_iova: transient_get: rejected gfp 0x%x (must not include __GFP_HIGHMEM/COMP/DMA/DMA32)\n",
				     gfp);
		return -EINVAL;
	}

	a = &dom->transient;
	mutex_lock(&dom->lock);

	tp = list_first_entry_or_null(&a->free,
				      struct vfmig_transient_page, free_node);
	if (tp) {
		/*
		 * list_del_init() so list_empty(&tp->free_node) is true
		 * while @tp is out with the caller; _put() uses that for
		 * double-free detection.
		 */
		list_del_init(&tp->free_node);
		a->n_free--;
	} else {
		tp = vfmig_transient_grow_locked(dom, gfp);
		if (IS_ERR(tp)) {
			err = PTR_ERR(tp);
			mutex_unlock(&dom->lock);
			return err;
		}
	}

	*iova_out  = tp->iova;
	*vaddr_out = tp->vaddr;
	mutex_unlock(&dom->lock);
	return 0;
}

void vfmig_iova_transient_put(struct vfmig_iova_domain *dom,
			      dma_addr_t iova, size_t size)
{
	struct vfmig_transient_arena *a;
	struct vfmig_transient_page *tp;
	unsigned int idx;

	if (!dom)
		return;

	a = &dom->transient;
	if ((u64)iova < a->base || (u64)iova >= a->end ||
	    !IS_ALIGNED((u64)iova, PAGE_SIZE)) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: transient_put: IOVA 0x%llx outside arena [0x%llx, 0x%llx) or unaligned\n",
			 (u64)iova, a->base, a->end);
		return;
	}
	if (size > PAGE_SIZE) {
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: transient_put: size=%zu > PAGE_SIZE\n",
			 size);
		return;
	}

	idx = ((u64)iova - a->base) >> PAGE_SHIFT;

	mutex_lock(&dom->lock);
	tp = a->slots[idx];
	if (!tp) {
		mutex_unlock(&dom->lock);
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: transient_put: IOVA 0x%llx never allocated\n",
			 (u64)iova);
		return;
	}
	if (WARN_ON_ONCE(tp->iova != (u64)iova)) {
		mutex_unlock(&dom->lock);
		return;
	}
	if (!list_empty(&tp->free_node)) {
		mutex_unlock(&dom->lock);
		dev_warn(&dom->vf_pdev->dev,
			 "vfmig_iova: transient_put: double-free of IOVA 0x%llx\n",
			 (u64)iova);
		return;
	}
	list_add(&tp->free_node, &a->free);
	a->n_free++;
	mutex_unlock(&dom->lock);
}
