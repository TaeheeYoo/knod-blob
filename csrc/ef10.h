/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * What of the EF10 (SFC9x) hardware formats the GDE shader reads and writes:
 * the events it polls, the RX and TX descriptors it posts and its doorbells.
 * The parts of drivers/net/ethernet/sfc/ef10_regs.h the shader touches; the
 * hardware fixes them, not the kernel.
 *
 * A descriptor and an event are a little endian qword each.
 */

#ifndef KNOD_BLOB_EF10_H
#define KNOD_BLOB_EF10_H

#define KNOD_EF10_QWORD_SHIFT		3

/* An event queue entry nothing wrote since it was emptied. */
#define KNOD_EF10_EV_NONE		(~0ull)
#define KNOD_EF10_EV_CODE(e)		((uint32_t)((e) >> 60))
#define KNOD_EF10_EV_CODE_RX		0
#define KNOD_EF10_EV_CODE_TX		2
#define KNOD_EF10_EV_CODE_MCDI		12

/* An RX event: the bytes the NIC wrote, prefix and all, the ring index
 * after the descriptor's low bits, what the packet is and what its
 * checksums are.
 */
#define KNOD_EF10_RX_BYTES(e)		((uint32_t)(e) & 0x3fff)
#define KNOD_EF10_RX_CONT		(1ull << 14)
#define KNOD_EF10_RX_IPCKSUM_ERR	(1ull << 25)
#define KNOD_EF10_RX_TCPUDP_CKSUM_ERR	(1ull << 26)
#define KNOD_EF10_RX_L3_CLASS(e)	((uint32_t)((e) >> 42) & 7)
#define KNOD_EF10_L3_CLASS_IP4		1
#define KNOD_EF10_L3_CLASS_IP6		2
#define KNOD_EF10_RX_L4_CLASS(e)	((uint32_t)((e) >> 45) & 3)
#define KNOD_EF10_L4_CLASS_TCP		1
#define KNOD_EF10_L4_CLASS_UDP		2
#define KNOD_EF10_RX_DSC_PTR_LBITS(e)	((uint32_t)((e) >> 48) & 0xf)

/* A TX event: the ring index of the last descriptor done. */
#define KNOD_EF10_TX_DESCR_INDX(e)	((uint32_t)(e) & 0xffff)

/* An MCDI event's code: a queue stopped for good. */
#define KNOD_EF10_MCDI_CODE(e)		((uint32_t)((e) >> 44) & 0xff)
#define KNOD_EF10_MCDI_TX_ERR		0x0b
#define KNOD_EF10_MCDI_TX_FLUSH		0x0c
#define KNOD_EF10_MCDI_RX_FLUSH		0x10
#define KNOD_EF10_MCDI_RX_ERR		0x11

/* What the NIC writes ahead of an RX packet. */
#define KNOD_EF10_RX_PREFIX		14

/* A descriptor, RX or TX: its byte count and buffer table address.  TX's
 * top two bits, a DMA descriptor and no continuation, are zero.
 */
#define KNOD_EF10_DESC_BYTES_SHIFT	48

/* The doorbells' write pointers: 12 bits of ring index.  RX's is a
 * multiple of 8.
 */
#define KNOD_EF10_WPTR_MASK		0xfff
#define KNOD_EF10_RX_WPTR_ALIGN		8

#endif /* KNOD_BLOB_EF10_H */
