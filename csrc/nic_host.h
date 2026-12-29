/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The GDE engine's part for no NIC (KNOD_PERSIST_FMT_HOST): the frames the
 * host sends on a knod pair are what it receives.  The kernel copies each
 * into the RX buffer's page of its slot in the host TX ring, at the offset
 * the engine works out for it as for a NIC's, and moves the producer; the
 * engine takes them in order, as completions, and hands the slots back
 * through the ring's consumer.  No SQ: an XDP_TX goes up as a PASS, for the
 * other end.
 */
#ifndef KNOD_BLOB_NIC_HOST_H
#define KNOD_BLOB_NIC_HOST_H

#include "gde.h"

#define NIC_SQ_SPARE		0
#define NIC_TX_INLINE_MAX	0
/* No SQ: an XDP_TX goes up with the PASS packets, for the host to put through
 * the pair's other end, which receives it as veth's peer would.
 */
#define NIC_TX_AS_PASS		1
/* The other end's GSO packets, whole. */
#define NIC_SUPER		1

static inline void nic_tx_plan(struct gde *g, uint32_t big)
{
}

static inline uint32_t nic_rq_bufs_log(struct gde *g)
{
	return 0;
}

static INLINE void nic_load(struct gde *g, entry_t e)
{
}

/* The host posts: a slot is its frame's page. */
static INLINE void nic_rx_post(struct gde *g)
{
}

/* The ring's entries, past its slots' staging; its counts past them. */
static inline GLOBAL uint8_t *host_ring(struct gde *g)
{
	return (GLOBAL uint8_t *)GL64(g, HTX) +
	       ((uint64_t)GL(g, RQ_SIZE) << GL(g, PAGE_SHIFT));
}

static inline GLOBAL uint8_t *host_entry(struct gde *g, uint32_t pos)
{
	return host_ring(g) +
	       KNOD_PERSIST_HTX_ENTRY * (pos & (GL(g, RQ_SIZE) - 1));
}

struct nic_rx {
	uint32_t unused;
};

/* Frame @pos is there once the producer is past it. */
static INLINE int nic_rx_poll(struct gde *g, uint32_t pos, struct nic_rx *rx)
{
	return (int32_t)(pos - get32(&g->entry->htx_pc)) < 0;
}

static INLINE uint32_t nic_rx_polled(struct gde *g, uint32_t run,
				     struct nic_rx *rx)
{
	return run;
}

/* Its length out of its entry; its page is its slot. */
static INLINE uint64_t nic_rx_read(struct gde *g, struct nic_rx *rx,
				   uint32_t pos, uint32_t *len, uint32_t *page,
				   uint32_t *kind)
{
	GLOBAL uint8_t *e = host_entry(g, pos);

	*len = KNOD_PERSIST_HTX_LEN(get64(e));
	*page = pos & (GL(g, RQ_SIZE) - 1);
	*kind = 0;
	return 0;
}

/* The host's checksums, which the stack vouched for.  What passes goes up
 * the end whose engine this is.
 */
static INLINE uint32_t nic_rx_csum(struct gde *g, uint32_t pos)
{
	uint64_t e = get64(host_entry(g, pos));

	return e & KNOD_PERSIST_HTX_HOST_CSUM ? KNOD_PERSIST_PASS_CSUM_OK : 0;
}

/* What the other end's stack said of the frame's segments and checksum. */
static INLINE uint64_t nic_rx_gso(struct gde *g, uint32_t pos)
{
	return get64(host_entry(g, pos) + 16);
}

static INLINE void nic_rx_retire(struct gde *g, uint32_t pos)
{
}

/* Wave 0's: the slots up to @ci back to the host; nothing is held past
 * the round, PASS having copied out of them.
 */
static INLINE void nic_rx_release(struct gde *g, uint32_t ci, uint32_t bound)
{
	if (!lane_id())
		put32(host_ring(g) + KNOD_PERSIST_HTX_ENTRY * GL(g, RQ_SIZE) +
		      KNOD_PERSIST_HTX_CC, ci);
}

static INLINE void nic_tx_reap(struct gde *g, uint32_t pc)
{
}

static INLINE void nic_tx_post(struct gde *g, uint32_t counter, uint32_t page,
			       uint32_t off, uint32_t len, int signal)
{
}

static INLINE void nic_tx_ring(struct gde *g, uint32_t pc)
{
}

static INLINE uint32_t nic_tx_fits(struct gde *g, uint32_t left)
{
	return 0;
}

static INLINE uint32_t nic_tx_used(struct gde *g, uint32_t pc, uint32_t n)
{
	return 0;
}

static INLINE void nic_tx_round(struct gde *g, uint32_t pc, uint32_t n,
				uint32_t r, uint32_t page, uint32_t off,
				uint32_t len, uint32_t pos)
{
}

static INLINE uint32_t nic_tx_close(struct gde *g, uint32_t pc, uint32_t n)
{
	return pc;
}

#endif /* KNOD_BLOB_NIC_HOST_H */
