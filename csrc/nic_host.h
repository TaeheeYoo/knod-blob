/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The GDA engine's part for no NIC (KNOD_PERSIST_FMT_HOST): the frames the
 * host sends on a knod pair are what it receives.  The kernel copies each
 * into the RX buffer's page of its slot in the host TX ring, at the offset
 * the engine works out for it as for a NIC's, and moves the producer; the
 * engine takes them in order, as completions, and hands the slots back
 * through the ring's consumer.  No SQ: XDP_TX drops.
 */
#ifndef KNOD_BLOB_NIC_HOST_H
#define KNOD_BLOB_NIC_HOST_H

#include "gda.h"

#define NIC_SQ_SPARE		0
#define NIC_TX_INLINE_MAX	0

static inline void nic_tx_plan(struct gda *g, uint32_t big)
{
}

static inline uint32_t nic_rq_bufs_log(struct gda *g)
{
	return 0;
}

static INLINE void nic_load(struct gda *g, entry_t e)
{
}

/* The host posts: a slot is its frame's page. */
static INLINE void nic_rx_post(struct gda *g)
{
}

/* The ring's entries, past its slots' staging; its counts past them. */
static inline GLOBAL uint8_t *host_ring(struct gda *g)
{
	return (GLOBAL uint8_t *)GL64(g, HTX) +
	       ((uint64_t)GL(g, RQ_SIZE) << GL(g, PAGE_SHIFT));
}

static inline GLOBAL uint8_t *host_entry(struct gda *g, uint32_t pos)
{
	return host_ring(g) +
	       KNOD_PERSIST_HTX_ENTRY * (pos & (GL(g, RQ_SIZE) - 1));
}

struct nic_rx {
	uint32_t unused;
};

/* Frame @pos is there once the producer is past it. */
static INLINE int nic_rx_poll(struct gda *g, uint32_t pos, struct nic_rx *rx)
{
	return (int32_t)(pos - get32(&g->entry->htx_pc)) < 0;
}

static INLINE uint32_t nic_rx_polled(struct gda *g, uint32_t run,
				     struct nic_rx *rx)
{
	return run;
}

/* Its length and flow out of its entry; its page is its slot. */
static INLINE uint64_t nic_rx_read(struct gda *g, struct nic_rx *rx,
				   uint32_t pos, int ordered, uint32_t *len,
				   uint32_t *rss, uint32_t *page, uint32_t *kind)
{
	GLOBAL uint8_t *e = host_entry(g, pos);

	*len = KNOD_PERSIST_HTX_LEN(get64(e));
	if (ordered)
		*rss = get32(e + 8);
	*page = pos & (GL(g, RQ_SIZE) - 1);
	*kind = 0;
	return 0;
}

/* The host's checksums, which the stack vouched for, and which end of the
 * pair sent it: PASS delivers it up the other.
 */
static INLINE uint32_t nic_rx_csum(struct gda *g, uint32_t pos)
{
	uint64_t e = get64(host_entry(g, pos));

	return (e & KNOD_PERSIST_HTX_HOST_CSUM ? KNOD_PERSIST_PASS_CSUM_OK : 0) |
	       (e & KNOD_PERSIST_HTX_HOST_PEER ? KNOD_PERSIST_PASS_HOST_PEER : 0);
}

static INLINE void nic_rx_retire(struct gda *g, uint32_t pos)
{
}

/* Wave 0's: the slots up to @ci back to the host; nothing is held past
 * the round, PASS having copied out of them.
 */
static INLINE void nic_rx_release(struct gda *g, uint32_t ci, uint32_t bound)
{
	if (!lane_id())
		put32(host_ring(g) + KNOD_PERSIST_HTX_ENTRY * GL(g, RQ_SIZE) +
		      KNOD_PERSIST_HTX_CC, ci);
}

static INLINE void nic_tx_reap(struct gda *g, uint32_t pc)
{
}

static INLINE void nic_tx_post(struct gda *g, uint32_t counter, uint32_t page,
			       uint32_t off, uint32_t len, int signal)
{
}

static INLINE void nic_tx_ring(struct gda *g, uint32_t pc)
{
}

static INLINE uint32_t nic_tx_fits(struct gda *g, uint32_t left)
{
	return 0;
}

static INLINE uint32_t nic_tx_used(struct gda *g, uint32_t pc, uint32_t n)
{
	return 0;
}

static INLINE void nic_tx_round(struct gda *g, uint32_t pc, uint32_t n,
				uint32_t r, uint32_t page, uint32_t off,
				uint32_t len, uint32_t pos)
{
}

static INLINE uint32_t nic_tx_close(struct gda *g, uint32_t pc, uint32_t n)
{
	return pc;
}

#endif /* KNOD_BLOB_NIC_HOST_H */
