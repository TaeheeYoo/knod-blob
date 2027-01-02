/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The GDE engine's EF10 part (KNOD_PERSIST_FMT_SFC_EF10): an RX queue and
 * its event queue, a TX queue and its own, and a doorbell for each queue.
 * The hooks gde_engine.h calls.
 *
 * The event queues take one event a descriptor: the n-th RX event is the
 * n-th RX descriptor's, a packet, and the n-th TX event the n-th send's.
 * Nothing marks an event as new but the NIC writing it over the all-ones
 * the queue was emptied to, so the shader empties each one it takes.  The
 * kernel says how many events each queue held before the first of ours -
 * its start-up - and those the shader skips.  An event queue's MCDI event
 * where the next one should be is the queue stopped: an error, or a flush.
 *
 * EF10 reads a full RQ as an empty one, so the RQ has more entries than
 * are ever posted: every one is written once, entry i with page i modulo
 * the posted count, and after that only the producer moves - in eights.
 * Descriptors address pages by the addresses of the kernel's data table,
 * which the NIC checks are the queue's own.
 */
#ifndef KNOD_BLOB_NIC_EF10_H
#define KNOD_BLOB_NIC_EF10_H

#include "gde.h"
#include "ef10.h"

/* A full SQ is one EF10 reads as empty. */
#define NIC_SQ_SPARE	1

/* EF10's lanes, where bnxt's keys are: the RX doorbell, and the events
 * before the first on each event queue.
 */
enum {
	GL_EF10_RX_DB = GL_KEY,
	GL_EF10_RX_EVB = GL_KEY + 2,
	GL_EF10_TX_EVB = GL_KEY + 3,
};
_Static_assert(GL_EF10_TX_EVB < GL_KEY + KNOD_PERSIST_DB_KEYS,
	       "in the keys' lanes");

static inline GLOBAL uint64_t *ef10_ev_at(GLOBAL uint8_t *evq, uint32_t pos,
					  uint32_t log)
{
	return (GLOBAL uint64_t *)evq + (pos & ((1u << log) - 1));
}

static INLINE GLOBAL uint64_t *ef10_rx_ev(struct gde *g, uint32_t pos)
{
	return ef10_ev_at(g->ring + KNOD_PERSIST_RING_CQ_OFF,
			  pos + GL(g, EF10_RX_EVB), GL(g, CQ_LOG));
}

static INLINE GLOBAL uint64_t *ef10_tx_ev(struct gde *g, uint32_t pos)
{
	return ef10_ev_at(g->ring + KNOD_PERSIST_RING_TX_CQ_OFF,
			  pos + GL(g, EF10_TX_EVB), GL(g, TX_CQ_LOG));
}

/* An event past the caches: the NIC wrote it, in one qword. */
static inline uint64_t ef10_ev(GLOBAL uint64_t *ev)
{
	return *(volatile GLOBAL uint64_t *)ev;
}

/* Lane 0's: a write pointer to a doorbell. */
static INLINE void ef10_ring(uint64_t db, uint32_t wptr)
{
	put32((GLOBAL void *)db, wptr & KNOD_EF10_WPTR_MASK);
}

static inline uint32_t nic_rq_bufs_log(struct gde *g)
{
	return 0;
}

static INLINE void nic_load(struct gde *g, entry_t e)
{
	uint64_t base = get64(&e->db_key[KNOD_PERSIST_EF10_EV_BASE]);

	SET(g, RQ_RING_MASK, (1u << get32(&e->rq_ring_log)) - 1);
	SET64(g, EF10_RX_DB, get64(&e->db_key[KNOD_PERSIST_EF10_RX_DB]));
	SET(g, EF10_RX_EVB, (uint32_t)base);
	SET(g, EF10_TX_EVB, (uint32_t)(base >> 32));
}

/* Every RQ entry, each with the page it always holds, the frame where the
 * page's offset has it and the prefix ahead; the first RQ_SIZE of them
 * posted.
 */
static INLINE void nic_rx_post(struct gde *g)
{
	uint32_t size = GL(g, RQ_SIZE), frag = get32(&g->entry->frag);
	uint32_t i, p;

	for (i = lane_id(); i <= GL(g, RQ_RING_MASK); i += 64) {
		uint64_t a;

		p = i & (size - 1);
		a = gde_page_dma(g, p) + gde_page_off(g, p) - KNOD_EF10_RX_PREFIX;
		put64(g->ring + KNOD_PERSIST_RING_RQ_OFF +
		      (i << KNOD_EF10_QWORD_SHIFT),
		      (uint64_t)(frag + KNOD_EF10_RX_PREFIX) <<
		      KNOD_EF10_DESC_BYTES_SHIFT | a);
	}
	stores_out();
	SET(g, RQ_TOLD, size);
	if (!lane_id())
		ef10_ring(GL64(g, EF10_RX_DB), size);
}

struct nic_rx {
	uint64_t ev;
};

static INLINE int nic_rx_poll(struct gde *g, uint32_t pos, struct nic_rx *rx)
{
	rx->ev = ef10_ev(ef10_rx_ev(g, pos));
	return rx->ev != KNOD_EF10_EV_NONE &&
	       KNOD_EF10_EV_CODE(rx->ev) == KNOD_EF10_EV_CODE_RX;
}

/* Where the wave's run stops on an MCDI event, the RQ has stopped: an
 * error on a descriptor, and the flush after it.  Nothing comes past it
 * again; the host sees it in tx_dead.
 */
static INLINE uint32_t nic_rx_polled(struct gde *g, uint32_t run,
				     struct nic_rx *rx)
{
	if (run < 64 &&
	    ballot(lane_id() == run && rx->ev != KNOD_EF10_EV_NONE &&
		   KNOD_EF10_EV_CODE(rx->ev) == KNOD_EF10_EV_CODE_MCDI))
		SET(g, TX_DEAD, GL(g, TX_DEAD) | KNOD_PERSIST_DEAD_RX);
	return run;
}

/* The n-th event's packet is in the n-th descriptor's page.  One that says
 * another descriptor, or a packet on more than one, is the rings out of
 * step.
 */
static INLINE uint64_t nic_rx_read(struct gde *g, struct nic_rx *rx,
				   uint32_t pos, uint32_t *len, uint32_t *page,
				   uint32_t *kind)
{
	uint64_t ev = rx->ev;
	uint32_t bytes = KNOD_EF10_RX_BYTES(ev);

	*kind = KNOD_EF10_EV_CODE(ev);
	*len = bytes > KNOD_EF10_RX_PREFIX ? bytes - KNOD_EF10_RX_PREFIX : 0;
	*page = pos;
	return ballot(KNOD_EF10_RX_DSC_PTR_LBITS(ev) != ((pos + 1) & 0xf) ||
		      (ev & KNOD_EF10_RX_CONT));
}

/* A NIC's frames are each one packet. */
static INLINE uint64_t nic_rx_gso(struct gde *g, uint32_t pos)
{
	return 0;
}

/* Event @pos's checksums: an IP packet of TCP or UDP the NIC checked, and
 * found nothing wrong with.
 */
static INLINE uint32_t nic_rx_csum(struct gde *g, uint32_t pos)
{
	uint64_t ev = ef10_ev(ef10_rx_ev(g, pos));
	uint32_t l3 = KNOD_EF10_RX_L3_CLASS(ev), l4 = KNOD_EF10_RX_L4_CLASS(ev);

	if ((l3 != KNOD_EF10_L3_CLASS_IP4 && l3 != KNOD_EF10_L3_CLASS_IP6) ||
	    (l4 != KNOD_EF10_L4_CLASS_TCP && l4 != KNOD_EF10_L4_CLASS_UDP) ||
	    (ev & (KNOD_EF10_RX_IPCKSUM_ERR | KNOD_EF10_RX_TCPUDP_CKSUM_ERR)))
		return 0;
	return KNOD_PERSIST_PASS_CSUM_OK;
}

/* The round's events emptied, for the NIC to write over next time round. */
static INLINE void nic_rx_retire(struct gde *g, uint32_t pos)
{
	if (64 * g->wave + lane_id() < GL(g, N))
		put64(ef10_rx_ev(g, pos), KNOD_EF10_EV_NONE);
}

/*
 * Wave 0's: the RQ entries up to @bound back, once the NIC's idea of them is
 * a quarter of what is posted behind, which leaves it three quarters ahead.
 * The event queue has no consumer to tell: an event is taken as it is
 * emptied.
 */
static INLINE void nic_rx_release(struct gde *g, uint32_t ci, uint32_t bound)
{
	uint32_t size = GL(g, RQ_SIZE);
	uint32_t prod = (bound + size) & ~(KNOD_EF10_RX_WPTR_ALIGN - 1);

	if (prod - GL(g, RQ_TOLD) < size / 4)
		return;
	SET(g, RQ_TOLD, prod);
	if (!lane_id())
		ef10_ring(GL64(g, EF10_RX_DB), prod & GL(g, RQ_RING_MASK));
}

/* What the NIC has sent, off the TX event queue: SQ_CC and TX_CI move.  An
 * event a descriptor, each saying the last one done; an MCDI one is the SQ
 * stopped for good, what it has not sent never to be.
 */
static INLINE void nic_tx_reap(struct gde *g, uint32_t pc)
{
	uint32_t ci = GL(g, TX_CI), pos = ci + lane_id(), n, last, cc;
	GLOBAL uint64_t *at = ef10_tx_ev(g, pos);
	uint64_t ev = ef10_ev(at);

	n = run_of(ballot(ev != KNOD_EF10_EV_NONE));
	if (!n)
		return;
	ORDER();
	if (lane_id() < n)
		put64(at, KNOD_EF10_EV_NONE);
	if (ballot(KNOD_EF10_EV_CODE(ev) != KNOD_EF10_EV_CODE_TX) &
	    lanes_below(n)) {
		cc = pc;
		SET(g, TX_DEAD, GL(g, TX_DEAD) | KNOD_PERSIST_DEAD_TX);
	} else {
		last = __builtin_amdgcn_readlane(KNOD_EF10_TX_DESCR_INDX(ev),
						 n - 1);
		cc = pc - ((pc - (last + 1)) & GL(g, SQ_MASK));
	}
	SET(g, SQ_CC, cc);
	SET(g, TX_CI, ci + n);
}

/* One descriptor a packet, its page by the data table's address. */
static INLINE void nic_tx_post(struct gde *g, uint32_t counter, uint32_t page,
			       uint32_t off, uint32_t len, int signal)
{
	GLOBAL uint8_t *d = (GLOBAL uint8_t *)GL64(g, SQ) +
		((counter & GL(g, SQ_MASK)) << KNOD_EF10_QWORD_SHIFT);

	put64(d, (uint64_t)len << KNOD_EF10_DESC_BYTES_SHIFT |
		 (gde_page_dma(g, page) + off));
}

/* Wave 0's: the SQ up to @pc, every descriptor already out. */
static INLINE void nic_tx_ring(struct gde *g, uint32_t pc)
{
	if (!lane_id())
		ef10_ring(GL64(g, DB), pc & GL(g, SQ_MASK));
}

static INLINE uint32_t nic_tx_fits(struct gde *g, uint32_t left)
{
	return left;
}

static INLINE uint32_t nic_tx_used(struct gde *g, uint32_t pc, uint32_t n)
{
	return n;
}

static INLINE void nic_tx_round(struct gde *g, uint32_t pc, uint32_t n,
				uint32_t r, uint32_t page, uint32_t off,
				uint32_t len, uint32_t pos)
{
	nic_tx_post(g, pc + r, page, off, len, r == n - 1);
	put32(g->ring + KNOD_PERSIST_RING_RQPOS_OFF +
	      4 * ((pc + r) & GL(g, SQ_MASK)), pos);
}

static INLINE uint32_t nic_tx_close(struct gde *g, uint32_t pc, uint32_t n)
{
	pc += n;
	nic_tx_ring(g, pc);
	return pc;
}

#endif /* KNOD_BLOB_NIC_EF10_H */
