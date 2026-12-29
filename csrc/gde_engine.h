/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The GDE engine: a queue's rings, run on the GPU.
 *
 * One workgroup per queue, and up to KNOD_PERSIST_GDE_WAVES_MAX of its waves
 * take packets, 64 completions each a round: wave w the ones at ci + 64w.
 * Wave 0 alone keeps the rings - the RQ and CQ producers and consumers, the
 * SQ, the TX completions, the control block - and the waves meet in a few
 * bytes of LDS past the program's stack, four barriers a round.
 *
 * RQ entry i always holds RX page i.  The NIC consumes the RQ in order and
 * completes the SQ in order, so no page ever needs to move between entries:
 * an entry whose packet went out on the SQ is held until the NIC says it was
 * sent, and the RQ producer stops at the oldest such entry.
 *
 * What a NIC's rings look like is its nic_*.h's: a gde_<format>.c includes
 * one, names the functions with GDE_FN() and includes this, and the result is
 * that format's engine; with GDE_IPSEC defined, its crypto pool instead.
 * src/gde_engine.S calls gde_init() once, then every round
 * gde_round_begin(), the program, a feature's claim and gde_claimed() when
 * there is one, gde_round_end(), gde_host_seal() and gde_host_tx().  What
 * lasts from one call to the next is in three VGPRs it keeps across the
 * program: the lanes of one hold the ring state, one value each (GL_*), and
 * the other two the packet count.  Each function takes them and hands them
 * back.  They are read a lane at a time where needed rather than unpacked,
 * which would want more scalars at once than a function gets without a
 * stack.
 *
 * The hooks a nic_*.h has:
 *   NIC_SQ_SPARE	SQ entries kept empty
 *   NIC_TX_AS_PASS	no SQ to send on: an XDP_TX goes to the host as a PASS
 *			marked KNOD_PERSIST_PASS_TX (none: 0)
 *   struct nic_rx	what nic_rx_poll() leaves nic_rx_read()
 *   nic_load()		its state lanes, from the queue's entry
 *   nic_rx_post()	post every RQ entry, fresh rings
 *   nic_rx_poll()	whether the lane's completion is done
 *   nic_rx_polled()	the wave's run of them the round takes
 *   nic_rx_read()	its length, flow and page, and lanes out of step
 *   nic_rx_csum()	what the NIC found of passed packets' checksums
 *   nic_rx_retire()	the round's CQ entries done with
 *   nic_rx_release()	wave 0: CQ and RQ entries back to the NIC
 *   nic_tx_reap()	what the NIC sent, off the TX CQ
 *   nic_tx_fits()	XDP_TX packets that fit in so many SQ entries
 *   nic_tx_used()	SQ entries a round's XDP_TX takes
 *   nic_tx_round()	one XDP_TX packet out
 *   nic_tx_close()	wave 0: the round's XDP_TX doorbell
 *   nic_tx_post()	one host frame's send descriptor
 *   nic_tx_ring()	wave 0: the SQ's doorbell
 */
#ifndef GDE_FN
# error "a gde_<format>.c names the functions"
#endif
#ifndef NIC_TX_AS_PASS
# define NIC_TX_AS_PASS	0
#endif
/* Frames bigger than a PASS staging slot: a vknod end's GSO packets, which
 * go up whole through a staging of their own (none: 0).
 */
#ifndef NIC_SUPER
# define NIC_SUPER	0
#endif
/* A verdict whose packet goes to the host. */
#define GDE_TO_HOST(v)	((v) == XDP_PASS || (NIC_TX_AS_PASS && (v) == XDP_TX))

/* What outlives the shader, and what the host reads, to the queue's entry. */
static INLINE void gde_save(struct gde *g)
{
	entry_t e = g->entry;

	if (lane_id())
		return;
	put32(&e->ci, GL(g, CI));
	put64(&e->packets, g->packets);
	put64(&e->rounds, GL64(g, ROUNDS));
	put128(&e->tx_packets,
	       (v4u){ GL(g, TX_PKTS), __builtin_amdgcn_readlane(g->s, GL_TX_PKTS + 1),
		      GL(g, TX_FULL), __builtin_amdgcn_readlane(g->s, GL_TX_FULL + 1) });
	put128(&e->sq_pc, (v4u){ GL(g, SQ_PC), GL(g, SQ_CC), GL(g, TX_CI),
				 GL(g, TX_GEN) });
	put32(&e->rq_bound, GL(g, LAST_BOUND));
	put32(&e->tx_dead, GL(g, TX_DEAD));
	put64(&e->pass_full, GL64(g, PASS_FULL));
}

/* Wave 0 leaving: the others are told at the barrier they wait at, then where
 * the rings got to goes to the entry for the next shader.
 */
static INLINE __attribute__((noreturn)) void gde_stop(struct gde *g)
{
	if (!lane_id())
		g->meet->cmd = 1;
	barrier();
	gde_save(g);
	stores_out();
	__builtin_amdgcn_endpgm();
}

static INLINE void gde_regress_dbg(struct gde *g, uint32_t bound, uint32_t prev,
			    uint32_t pass_cc, uint32_t cand)
{
	GLOBAL uint32_t *d = g->entry->regress_dbg;

	if (lane_id())
		return;
	put32(&d[KNOD_PERSIST_REGRESS_DELTA], bound - prev);
	add(&d[KNOD_PERSIST_REGRESS_HITS], 1);
	put32(&d[KNOD_PERSIST_REGRESS_S2], GL(g, CI));
	put32(&d[KNOD_PERSIST_REGRESS_BOUND], bound);
	put32(&d[KNOD_PERSIST_REGRESS_SQ_PC], GL(g, SQ_PC));
	put32(&d[KNOD_PERSIST_REGRESS_SQ_CC], GL(g, SQ_CC));
	put32(&d[KNOD_PERSIST_REGRESS_PASS_CC], pass_cc);
	put32(&d[KNOD_PERSIST_REGRESS_CAND], cand);
}

/*
 * Hand the CQ entries back up to CI, and the RQ entries up to the oldest one
 * whose packet is still waiting to be sent.  What passed to the host was
 * copied out in its round.
 */
static INLINE void gde_rq_release(struct gde *g)
{
	uint32_t ci = GL(g, CI), pc = GL(g, SQ_PC), cc = GL(g, SQ_CC);
	uint32_t bound = ci, prev;

	if (pc != cc)
		bound = get32(g->ring + KNOD_PERSIST_RING_RQPOS_OFF +
			      4 * (cc & GL(g, SQ_MASK)));

	/* Debug: the bound only ever moves on; count one that goes back. */
	prev = GL(g, LAST_BOUND);
	SET(g, LAST_BOUND, bound);
	if ((int32_t)(bound - prev) < 0)
		gde_regress_dbg(g, bound, prev, 0, 0);

	nic_rx_release(g, ci, bound);
}

/* Wave 0: park while the host changes maps, or leave if it wants the shader
 * gone.  The other waves wait at the next barrier either way.
 */
static INLINE void gde_park_or_stop(struct gde *g)
{
	GLOBAL struct knod_persistent_control *ctl = g->ctl;
	uint32_t pause;

	if (get32(&ctl->version) != KNOD_PERSIST_VERSION || get32(&ctl->stop))
		gde_stop(g);
	pause = get32(&ctl->pause);
	if (!pause)
		return;

	/* Where the rings got to, then that this queue is parked: the host may
	 * read anything once it sees the ack.
	 */
	gde_save(g);
	stores_out();
	if (!lane_id())
		put32(&g->entry->pause_ack, pause);
	stores_out();
	do {
		__builtin_amdgcn_s_sleep(8);
		if (get32(&ctl->version) != KNOD_PERSIST_VERSION ||
		    get32(&ctl->stop))
			gde_stop(g);
	} while (get32(&ctl->pause));
}

/* Post every RQ entry: a round only ever gives an entry back as it was.  Then
 * this build of the rings is posted.
 */
static INLINE void gde_post_rq(struct gde *g)
{
	entry_t e = g->entry;

	nic_rx_post(g);
	if (lane_id())
		return;
	put64(&e->ci, (uint64_t)get32(&e->gen) << 32);
	put32(&e->rq_bound, 0);
	stores_out();
}

typedef GLOBAL struct knod_persistent_gde_jobs *jobs_t;

/* KNOD_IPSEC_PROF: the ticks since *@t0 into a queue's round counter @i,
 * and *@t0 on to now.
 */
static INLINE void gde_jobs_prof(jobs_t jt, int i, uint32_t *t0)
{
#ifdef KNOD_IPSEC_PROF
	uint32_t now = gde_cyc();

	if (!lane_id())
		add((gptr)&jt->prof[i], now - *t0);
	*t0 = now;
#else
	(void)jt;
	(void)i;
	(void)t0;
#endif
}

#ifdef GDE_IPSEC
#define AES_TAB		LDS
#define AES_TAB_STRIDE	KNOD_PERSIST_GDE_IPSEC_TTAB_COPIES
#define AES_RK		CONSTANT
#define AES_INLINE	static INLINE
#include "aes_gcm.h"
#include "chacha_poly.h"

/* An ESP packet's offsets in its frame: Ethernet, an IPv4 header with no
 * options, the SPI and sequence, the IV; the ICV after the payload.
 */
#define ESP_SPI		34
#define ESP_IV		42
#define ESP_DATA	50
#define ESP_ICV		16

/* The AES T-tables' copies in LDS, past where the waves meet. */
static INLINE LDS uint32_t *gde_ipsec_ttab(struct gde *g)
{
	return (LDS uint32_t *)(uintptr_t)
		(uniform32(GL(g, LDS)) + KNOD_PERSIST_GDE_LDS_BYTES);
}

/* The lane's copy of them. */
static INLINE LDS const uint32_t *gde_aes_tab(struct gde *g)
{
	return gde_ipsec_ttab(g) +
	       (lane_id() & (KNOD_PERSIST_GDE_IPSEC_TTAB_COPIES - 1));
}

/* The SA table, and with @ttab every wave's share of the tables' copies into
 * LDS, once for the shader: the crypto pool's, which alone encrypts.
 */
static INLINE void gde_ipsec_load(struct gde *g, ctl_t ctl, int ttab)
{
	GLOBAL const uint32_t *src =
		(GLOBAL const uint32_t *)get64(&ctl->ipsec_ttab);
	LDS uint32_t *t = gde_ipsec_ttab(g);
	uint32_t i;

	SET64(g, IPSEC_SA, get64(&ctl->ipsec_sa));
	SET(g, IPSEC_SA_MASK, get32(&ctl->ipsec_sa_mask));
	if (!ttab)
		return;
	for (i = 64 * g->wave + lane_id();
	     i < KNOD_PERSIST_GDE_IPSEC_TTAB_LDS_BYTES / 4;
	     i += 64 * GL(g, WAVES))
		t[i] = src[i / KNOD_PERSIST_GDE_IPSEC_TTAB_COPIES];
}

/* Four bytes of a packet at any offset, as a little-endian word: gfx10 drops
 * an unaligned dword address's low bits, so two aligned ones and a shift.
 */
static INLINE uint32_t gde_ld32u(GLOBAL const uint8_t *p)
{
	uintptr_t a = (uintptr_t)p;
	GLOBAL const uint32_t *w = (GLOBAL const uint32_t *)(a & ~(uintptr_t)3);
	uint32_t lo = get32(w), hi = get32(w + 1);

	return a & 3 ? __builtin_amdgcn_alignbyte(hi, lo, a & 3) : lo;
}

static INLINE uint32_t gde_be16(GLOBAL const uint8_t *p)
{
	uint32_t w = gde_ld32u(p);

	return (w & 0xff) << 8 | (w >> 8 & 0xff);
}

/* @x * @h into @z unreduced, @h a power of H from the SA's table. */
static INLINE void gde_ghash_add(uint32_t z[8], const uint32_t x[4],
				 GLOBAL const uint8_t *hpow, uint32_t power)
{
	v4u v = *(GLOBAL const v4u *)(hpow + 16 * (power - 1));
	uint32_t h[4] = { aes_bswap32(v.x), aes_bswap32(v.y),
			  aes_bswap32(v.z), aes_bswap32(v.w) };

	gcm_mul_add(z, x, h);
}

#include "chacha_lds.h"

/* The wave's copy of the frame it is on. */
static INLINE LDS uint32_t *gde_ipsec_frame(struct gde *g)
{
	return (LDS uint32_t *)(uintptr_t)
		(uniform32(GL(g, LDS)) + KNOD_PERSIST_GDE_LDS_BYTES +
		 KNOD_PERSIST_GDE_IPSEC_TTAB_LDS_BYTES +
		 KNOD_PERSIST_GDE_IPSEC_FRAME_BYTES * g->wave);
}

static INLINE uint32_t gde_lds_be16(LDS const uint32_t *fr, uint32_t b)
{
	return bswap32(gde_lds32u(fr, b)) >> 16;
}

/*
 * Four bytes of what goes out at @raw's place, @q bytes into the payload the
 * wave's window holds, which has @lim of them: the plaintext where it covers
 * them, @raw, the frame's own bytes, where it does not.
 */

/* The SA of an ESP packet's SPI, or -1. */
static INLINE int gde_ipsec_sa(struct gde *g, uint32_t spi)
{
	GLOBAL const struct knod_persistent_ipsec_sa *t =
		(GLOBAL const struct knod_persistent_ipsec_sa *)GL64(g, IPSEC_SA);
	uint32_t mask = GL(g, IPSEC_SA_MASK), h, i, k;

	if (!t)
		return -1;
	h = KNOD_PERSIST_IPSEC_SA_HASH(spi);
	for (i = 0; i < KNOD_PERSIST_IPSEC_SA_PROBE; i++) {
		k = (h + i) & mask;
		if (get32(&t[k].spi) == spi && get32(&t[k].active))
			return k;
	}
	return -1;
}

/*
 * The page's bytes from @src - 4 + @sh into the wave's frame copy, its word
 * i the four from there plus 4i, through @end bytes of it: a lane sixteen
 * bytes and the word past them, two kilobytes' loads out before each wait:
 * four would want more registers than the call has.
 */
static INLINE void gde_ipsec_fetch(LDS uint32_t *fr, GLOBAL const uint8_t *src,
				   uint32_t sh, uint32_t end, uint32_t lane)
{
	GLOBAL const uint32_t *w = (GLOBAL const uint32_t *)(src - 4);
	uint32_t q, i, j, hi, nx[2];
	v4u v[2];

	for (q = lane; 16 * q < end; q += 128) {
#pragma unroll
		for (j = 0; j < 2; j++)
			if (16 * (q + 64 * j) < end) {
				v[j] = get128(w + 4 * (q + 64 * j));
				nx[j] = get32(w + 4 * (q + 64 * j) + 4);
			}
#pragma unroll
		for (j = 0; j < 2; j++)
			if (16 * (q + 64 * j) < end) {
				uint32_t o[4];

				for (i = 0; i < 4; i++) {
					hi = i < 3 ? v[j][i + 1] : nx[j];
					o[i] = sh ? __builtin_amdgcn_alignbyte(
							hi, v[j][i], sh) :
						    v[j][i];
				}
				*(LDS v4u *)(fr + 4 * (q + 64 * j)) =
					(v4u){ o[0], o[1], o[2], o[3] };
			}
	}
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");
}

/*
 * The SA the round's last ESP packet had, which the next most likely has
 * too: what decrypting with it takes, from the table and its keys' BO.  SAs
 * come and go between rounds, the queues parked, so a round may keep it.
 */
struct gde_sa_cache {
	uint32_t spi, slot, rounds, salt;	/* slot ~0 for none */
	uint64_t rk, hpow;
	uint32_t key[8];			/* ChaCha20's */
};

/* Every lane's sum of words added up and folded to sixteen bits. */
static INLINE uint32_t gde_wave_fold(uint64_t sum)
{
	uint64_t all = 0;
	uint32_t i;

	/* readlane gives an int: unsigned before it widens. */
	for (i = 0; i < 64; i++)
		all += (uint32_t)__builtin_amdgcn_readlane((uint32_t)sum, i) +
		       ((uint64_t)(uint32_t)__builtin_amdgcn_readlane(
				(uint32_t)(sum >> 32), i) << 32);
	while (all >> 16)
		all = (all & 0xffff) + (all >> 16);
	return all;
}

/* Whether every lane's sum of words, folded, is a good checksum. */
static INLINE uint32_t gde_wave_csum_ok(uint64_t sum)
{
	return gde_wave_fold(sum) == 0xffff;
}

/*
 * Whether the inner TCP or UDP checksum of a tunnel-mode ESP packet the
 * wave decrypted in its LDS copy is good: the plaintext from byte @pt, its
 * @clen bytes an inner IPv4 packet, padding and the trailer.  Every lane
 * sums its words of the segment, the pseudo-header the inner IP header's,
 * and the lanes' sums are added up.  Anything else - a fragment, options
 * past what is there, another protocol - is not found good, for the stack
 * to check.
 */
static INLINE uint32_t gde_ipsec_inner_csum(LDS const uint32_t *fr,
					    uint32_t pt, uint32_t clen)
{
	uint32_t lane = lane_id(), vihl, ihl, tot, proto, l4, n, i, b, w;
	uint64_t sum = 0;

	if (clen < 2 || (gde_lds32u(fr, pt + clen - 2) >> 8 & 0xff) != 4)
		return 0;		/* next header: not IPv4 in IPv4 */
	vihl = gde_lds32u(fr, pt) & 0xff;
	ihl = 4 * (vihl & 15);
	tot = gde_lds_be16(fr, pt + 2);
	proto = gde_lds32u(fr, pt + 8) >> 8 & 0xff;
	if ((vihl >> 4) != 4 || ihl < 20 || tot < ihl + 8 || tot > clen ||
	    (gde_lds_be16(fr, pt + 6) & 0x3fff) ||
	    (proto != 6 && proto != 17))
		return 0;
	l4 = tot - ihl;
	/* A UDP packet with no checksum has none to check. */
	if (proto == 17 && !(gde_lds32u(fr, pt + ihl + 4) >> 16))
		return 1;
	n = (l4 + 3) / 4;
	for (i = lane; i < n; i += 64) {
		b = 4 * i;
		w = gde_lds32u(fr, pt + ihl + b);
		if (b + 4 > l4)
			w &= (1u << (8 * (l4 - b))) - 1;
		sum += w;
	}
	/* The pseudo-header, in memory order as the rest: addresses, then a
	 * zero byte, the protocol and the segment's length.
	 */
	if (!lane)
		sum += (uint64_t)gde_lds32u(fr, pt + 12) +
		       gde_lds32u(fr, pt + 16) +
		       (proto << 8 | (l4 & 0xff) << 24 | (l4 >> 8) << 16);
	return gde_wave_csum_ok(sum);
}

/*
 * The counter blocks over the @clen bytes of payload in @fr at word @pw,
 * block j with counter j + 1: a lane two blocks at a time, 64 apart.
 */
static INLINE void gde_gcm_ctr(LDS uint32_t *fr, uint32_t pw,
			       LDS const uint32_t *t,
			       const CONSTANT uint32_t *rk, uint32_t rounds,
			       uint32_t salt, uint32_t iv_lo, uint32_t iv_hi,
			       uint32_t clen)
{
	uint32_t n = (clen + 15) / 16, x[8], k[8], j, h, b, i;

#pragma clang loop unroll(disable)
	for (j = 1 + lane_id(); j <= n; j += 128) {
		gcm_counter(x, salt, iv_lo, iv_hi, j + 1);
		gcm_counter(x + 4, salt, iv_lo, iv_hi, j + 65);
		aes_encrypt_block2(t, rk, rounds, k, x);
		for (h = 0; h < 2; h++)
			for (i = 0; i < 4; i++) {
				b = 16 * (j + 64 * h - 1) + 4 * i;
				if (b < clen)
					fr[pw + b / 4] ^= b + 4 <= clen ?
						k[4 * h + i] :
						k[4 * h + i] &
						((1u << (8 * (clen - b))) - 1);
			}
	}
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");
}

/*
 * AES-GCM opening the payload in @fr at word @pw, as gde_gcm_seal() seals
 * it: GHASH over the ciphertext, a lane every 64th block, the AAD - SPI and
 * sequence - and the lengths, the lanes' sums added up and the tag checked
 * against the one past the payload; then the counter blocks over it, a lane
 * a block.  Whether the tag failed.
 */
static INLINE uint32_t gde_gcm_open(struct gde *g, LDS uint32_t *fr,
				    uint32_t pw, uint32_t iv,
				    const CONSTANT uint32_t *rk, uint32_t rounds,
				    uint32_t salt, GLOBAL const uint8_t *hpow,
				    uint32_t spi, uint32_t seq, uint32_t clen,
				    GLOBAL uint32_t *dbg)
{
	LDS const uint32_t *t = gde_aes_tab(g);
	uint32_t t0 = gde_cyc();
	uint32_t n = (clen + 15) / 16, m = n + 2, lane = lane_id();
	uint32_t iv_lo = uniform32(gde_lds32u(fr, iv));
	uint32_t iv_hi = uniform32(gde_lds32u(fr, iv + 4));
	uint32_t z[8] = { 0 }, acc[4], x[4], k[4], j, b, i, w, fail = 0;

	GCM_HERE(lane);
#pragma clang loop unroll(disable)
	for (j = 1 + lane; j <= n; j += 64) {
		GCM_HERE(j);
		for (i = 0; i < 4; i++) {
			b = 16 * (j - 1) + 4 * i;
			w = fr[pw + b / 4];
			x[i] = aes_bswap32(b >= clen ? 0 : b + 4 <= clen ? w :
					   w & ((1u << (8 * (clen - b))) - 1));
		}
		gde_ghash_add(z, x, hpow, m - j);
	}
	/* The AAD, SPI and sequence, at the furthest power; the lengths in
	 * bits at the nearest.
	 */
	if (lane < 2) {
		x[0] = lane ? 0 : aes_bswap32(spi);
		x[1] = lane ? 64 : aes_bswap32(seq);
		x[2] = 0;
		x[3] = lane ? 8 * clen : 0;
		gde_ghash_add(z, x, hpow, lane ? 1 : m);
	}

	/* Every lane's sum: each half's in each of its lanes, then the two. */
	gcm_reduce(acc, z);
#pragma unroll
	for (w = 0; w < 4; w++) {
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(16));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(8));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(4));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(2));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(1));
		acc[w] = __builtin_amdgcn_readlane(acc[w], 0) ^
			 __builtin_amdgcn_readlane(acc[w], 32);
	}
	/* The tag: the sum, masked with the counter's first block. */
	gcm_counter(x, salt, iv_lo, iv_hi, 1);
	aes_encrypt_block(t, rk, rounds, k, x);
	gcm_to_ghash(x, k);
#pragma unroll
	for (i = 0; i < 4; i++)
		fail |= (acc[i] ^ x[i]) !=
			aes_bswap32(gde_lds32u(fr, 4 * pw + clen + 4 * i));
	gde_prof(dbg, GDE_PROF_POLY, t0);
	/* A packet the tag fails is dropped: nothing to decrypt. */
	if (uniform32(fail))
		return 1;
	t0 = gde_cyc();

	gde_gcm_ctr(fr, pw, t, rk, rounds, salt, iv_lo, iv_hi, clen);
	gde_prof(dbg, GDE_PROF_DECRYPT, t0);
	return 0;
}

/*
 * A passed packet the wave is on, decrypted in its LDS copy if it is ESP of
 * an SA in the table: @src at the sixteen bytes it starts in, the packet @off
 * past them and @len long.  The frame comes into LDS in one go, ChaCha20-
 * Poly1305 or AES-GCM opens its payload there, and the copy is what goes
 * out; everything but the payload stays as it came - the stack's crypto
 * offload takes the ESP header and trailer off.  Returns its PASS entry's
 * KNOD_PERSIST_PASS_IPSEC* bits, zero for one left alone; *@in_lds whether
 * the copy is there to go out.
 */
static INLINE uint32_t gde_ipsec_rx(struct gde *g, GLOBAL uint8_t *src,
				    uint32_t off, uint32_t len,
				    struct gde_sa_cache *sc, uint32_t *in_lds)
{
	GLOBAL const struct knod_persistent_ipsec_sa *sa;
	const CONSTANT uint32_t *rk;
	GLOBAL const uint8_t *hpow;
	uint32_t tot, clen, n, m, rounds, salt, spi, seq, i, fail;
	uint32_t lane = lane_id();
	LDS uint32_t *fr = gde_ipsec_frame(g);
	uint32_t sh = (off + ESP_DATA) & 3, fo = off + 4 - sh;
	GLOBAL uint32_t *dbg = g->entry->regress_dbg;
	uint32_t t0 = gde_cyc();
	int slot;

	/* The frame into LDS in one go, its payload on a word: copy byte fo
	 * is the frame's first.  From then on the copy is what goes out.
	 */
	*in_lds = 0;
	if (len < ESP_DATA + ESP_ICV ||
	    fo + len + 4 + 16 > KNOD_PERSIST_GDE_IPSEC_FRAME_BYTES)
		return 0;
	gde_ipsec_fetch(fr, src, sh, fo + len + 4, lane);
	gde_prof(dbg, GDE_PROF_FETCH, t0);
	*in_lds = 1;
	if (gde_lds_be16(fr, fo + 12) != 0x0800 ||
	    (gde_lds32u(fr, fo + 14) & 0xff) != 0x45 ||
	    (gde_lds_be16(fr, fo + 20) & 0x3fff) ||
	    (gde_lds32u(fr, fo + 20) >> 24) != 50)
		return 0;
	tot = uniform32(gde_lds_be16(fr, fo + 16));
	if (tot < ESP_DATA - 14 + ESP_ICV || 14 + tot > len)
		return 0;
	clen = 14 + tot - ESP_DATA - ESP_ICV;
	n = (clen + 15) / 16;
	m = n + 2;
	spi = uniform32(gde_lds32u(fr, fo + ESP_SPI));
	if (sc->slot == ~0u || sc->spi != spi) {
		slot = (int)uniform32(gde_ipsec_sa(g, spi));
		if (slot < 0)
			return 0;
		sa = (GLOBAL const struct knod_persistent_ipsec_sa *)
		     GL64(g, IPSEC_SA) + slot;
		sc->spi = spi;
		sc->slot = slot;
		sc->rounds = uniform32(get32(&sa->rounds));
		sc->salt = uniform32(get32(&sa->salt));
		sc->rk = uniform64(get64(&sa->rk));
		sc->hpow = uniform64(get64(&sa->hpow));
		if (!sc->rounds)
			for (i = 0; i < 8; i++)
				sc->key[i] = uniform32(
					((const CONSTANT uint32_t *)sc->rk)[i]);
	}
	slot = sc->slot;
	rounds = sc->rounds;
	salt = sc->salt;
	rk = (const CONSTANT uint32_t *)sc->rk;

	if (!rounds) {
		seq = uniform32(gde_lds32u(fr, fo + ESP_SPI + 4));
		fail = gde_chacha_rx(fr, (fo + ESP_DATA) / 4,
				     fo + ESP_IV, sc->key, salt, spi, seq, clen,
				     lane, dbg, 0);
#ifdef KNOD_IPSEC_PROF
		if (!lane)
			add((gptr)&dbg[GDE_PROF_PKTS], 1);
#endif
		/* The stack need not sum the plaintext again: it is here. */
		return KNOD_PERSIST_PASS_IPSEC |
		       slot << KNOD_PERSIST_PASS_IPSEC_SA_SHIFT |
		       (fail ? KNOD_PERSIST_PASS_IPSEC_FAIL :
			uniform32(gde_ipsec_inner_csum(fr, fo + ESP_DATA,
						       clen)) ?
			KNOD_PERSIST_PASS_IPSEC_CSUM : 0);
	}
	/* GHASH's powers of H: the SA's table has so many. */
	if (m > KNOD_PERSIST_IPSEC_HPOW)
		return 0;
	hpow = (GLOBAL const uint8_t *)sc->hpow;
	seq = uniform32(gde_lds32u(fr, fo + ESP_SPI + 4));
	fail = gde_gcm_open(g, fr, (fo + ESP_DATA) / 4, fo + ESP_IV, rk, rounds,
			    salt, hpow, spi, seq, clen, dbg);
#ifdef KNOD_IPSEC_PROF
	if (!lane)
		add((gptr)&dbg[GDE_PROF_PKTS], 1);
#endif
	return KNOD_PERSIST_PASS_IPSEC | slot << KNOD_PERSIST_PASS_IPSEC_SA_SHIFT |
	       (fail ? KNOD_PERSIST_PASS_IPSEC_FAIL :
		uniform32(gde_ipsec_inner_csum(fr, fo + ESP_DATA, clen)) ?
		KNOD_PERSIST_PASS_IPSEC_CSUM : 0);
}

static INLINE void gde_ipsec_out(GLOBAL uint8_t *dst, LDS const uint32_t *fr,
				 uint32_t off, uint32_t n);

/*
 * A round's PASS packet, decrypted in LDS if it is ESP of an SA, out to
 * @dst: @src the 16 bytes it starts in, the packet @off past them and @len
 * long, @copy bytes from there to go; one gde_ipsec_rx() does not open goes
 * as it is.  Its PASS entry's KNOD_PERSIST_PASS_IPSEC* bits.
 */
static INLINE uint32_t gde_ipsec_job(struct gde *g, struct gde_sa_cache *sc,
				     GLOBAL uint8_t *src, GLOBAL uint8_t *dst,
				     uint32_t off, uint32_t len, uint32_t copy)
{
	uint32_t in_lds = 0, b = gde_ipsec_rx(g, src, off, len, sc, &in_lds), i;

	if (in_lds)
		gde_ipsec_out(dst, gde_ipsec_frame(g), off, copy);
	else
		/* Rare here: a kilobyte at a time keeps the registers for
		 * the decrypting.
		 */
		for (i = 16 * lane_id(); i < copy; i += 1024)
			put128(dst + i, get128(src + i));
	return b;
}

/*
 * One of a round's jobs from table @jt, its number in *@k: whether there
 * was one left.  What the queue wrote of it is there to read after.  One
 * add, no retrying: a wave that comes too late moves taken on past jobs,
 * of this round or the last, and gets nothing - a round sees at most its
 * jobs and a try a wave, nowhere near taken's 16 bits.
 */
static INLINE uint32_t gde_job_take(jobs_t jt, uint32_t *k)
{
	GLOBAL uint64_t *p = (GLOBAL uint64_t *)&jt->state;
	uint32_t got = 0, n = 0;
	uint64_t st;

	if (!lane_id()) {
		st = __scoped_atomic_fetch_add(p, 1, __ATOMIC_ACQUIRE,
					       __MEMORY_SCOPE_DEVICE);
		got = (st >> 16 & 0xffff) > (st & 0xffff);
		n = st & 0xffff;
	}
	*k = __builtin_amdgcn_readfirstlane(n);
	return __builtin_amdgcn_readfirstlane(got);
}

#endif

/*
 * @n bytes from @src to @dst, sixteen a lane: every lane's loads out first,
 * up to four kilobytes of them, and one wait before the stores, not a wait
 * a kilobyte.
 */
static INLINE void gde_copy(GLOBAL uint8_t *dst, GLOBAL const uint8_t *src,
			    uint32_t n)
{
	uint32_t b, i;
	v4u r[4];

	for (b = 16 * lane_id(); b < n; b += 4096) {
#pragma unroll
		for (i = 0; i < 4; i++)
			if (b + 1024 * i < n)
				r[i] = get128(src + b + 1024 * i);
#pragma unroll
		for (i = 0; i < 4; i++)
			if (b + 1024 * i < n)
				put128(dst + b + 1024 * i, r[i]);
	}
}

/* @n bytes to @dst, on a 16-byte line, from @src, on none: two words of it
 * for each and a shift, as gde_ld32u() reads one.
 */
static INLINE void gde_copy_any(GLOBAL uint8_t *dst, GLOBAL const uint8_t *src,
				uint32_t n)
{
	uintptr_t a = (uintptr_t)src;
	GLOBAL const uint32_t *w = (GLOBAL const uint32_t *)(a & ~(uintptr_t)3);
	uint32_t sh = a & 3, b, i, o[4];
	v4u v;

	for (b = 16 * lane_id(); b < n; b += 1024) {
		uint32_t nx;

		v = get128(w + b / 4);
		nx = get32(w + b / 4 + 4);
		for (i = 0; i < 4; i++) {
			uint32_t hi = i < 3 ? v[i + 1] : nx;

			o[i] = sh ? __builtin_amdgcn_alignbyte(hi, v[i], sh) :
				    v[i];
		}
		put128(dst + b, (v4u){ o[0], o[1], o[2], o[3] });
	}
}

/*
 * GSO segment @seg of a packet the host left whole at @from, its headers
 * @hdr bytes and each segment @mss of what follows them, made in @to - a
 * pool page - for the pool to seal there as if the host had copied it: the
 * headers, then the segment's share, @len bytes of frame in all.  The line
 * the two meet in has the share's bytes before it in it at first, which are
 * the headers' instead.
 */
static INLINE void gde_htx_unpack(GLOBAL uint8_t *to,
				  GLOBAL const uint8_t *from, uint32_t hdr,
				  uint32_t skip, uint32_t len)
{
	uint32_t a = hdr & ~15u, lane = lane_id();

	gde_copy_any(to + a, from + skip + a, len - a);
	gde_copy(to, from, a);
	stores_out();
	if (lane < hdr - a)
		to[a + lane] = from[a + lane];
	stores_out();
}

/* Whether the host has frames waiting to go. */
static INLINE uint32_t gde_htx_pending(struct gde *g)
{
	if (!GL64(g, HTX) || GL(g, TX_DEAD))
		return 0;
	return get32(&g->entry->htx_pc) != get32(&g->entry->htx_cc);
}

#ifdef GDE_IPSEC
static INLINE void gde_ipsec_out(GLOBAL uint8_t *dst, LDS const uint32_t *fr,
				 uint32_t off, uint32_t n);

/*
 * AES-GCM over the payload in @fr at word @pw: the counter blocks over it, a
 * lane a block, then GHASH over what that made and the tag past it.
 */
static INLINE void gde_gcm_seal(struct gde *g, LDS uint32_t *fr, uint32_t pw,
				uint32_t iv, const CONSTANT uint32_t *rk,
				uint32_t rounds, uint32_t salt,
				GLOBAL const uint8_t *hpow, uint32_t spi,
				uint32_t seq, uint32_t clen)
{
	LDS const uint32_t *t = gde_aes_tab(g);
	uint32_t n = (clen + 15) / 16, m = n + 2, lane = lane_id();
	uint32_t iv_lo = uniform32(gde_lds32u(fr, iv));
	uint32_t iv_hi = uniform32(gde_lds32u(fr, iv + 4));
	uint32_t z[8] = { 0 }, acc[4], x[4], k[4], j, b, i, w;

	GCM_HERE(lane);
	gde_gcm_ctr(fr, pw, t, rk, rounds, salt, iv_lo, iv_hi, clen);

#pragma clang loop unroll(disable)
	for (j = 1 + lane; j <= n; j += 64) {
		GCM_HERE(j);
		for (i = 0; i < 4; i++) {
			b = 16 * (j - 1) + 4 * i;
			w = fr[pw + b / 4];
			x[i] = aes_bswap32(b >= clen ? 0 : b + 4 <= clen ? w :
					   w & ((1u << (8 * (clen - b))) - 1));
		}
		gde_ghash_add(z, x, hpow, m - j);
	}
	/* The AAD, SPI and sequence, at the furthest power; the lengths in
	 * bits at the nearest.
	 */
	if (lane < 2) {
		x[0] = lane ? 0 : aes_bswap32(spi);
		x[1] = lane ? 64 : aes_bswap32(seq);
		x[2] = 0;
		x[3] = lane ? 8 * clen : 0;
		gde_ghash_add(z, x, hpow, lane ? 1 : m);
	}

	gcm_reduce(acc, z);
#pragma unroll
	for (w = 0; w < 4; w++) {
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(16));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(8));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(4));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(2));
		acc[w] ^= __builtin_amdgcn_ds_swizzle(acc[w], GDE_SWIZZLE_XOR(1));
		acc[w] = __builtin_amdgcn_readlane(acc[w], 0) ^
			 __builtin_amdgcn_readlane(acc[w], 32);
	}
	gcm_counter(x, salt, iv_lo, iv_hi, 1);
	aes_encrypt_block(t, rk, rounds, k, x);
	gcm_to_ghash(x, k);
	/* A byte a lane, back in wire order: the tag need not start on a
	 * word.
	 */
	w = lane < 4 ? acc[0] ^ x[0] : lane < 8 ? acc[1] ^ x[1] :
	    lane < 12 ? acc[2] ^ x[2] : acc[3] ^ x[3];
	if (lane < 16)
		((LDS uint8_t *)fr)[4 * pw + clen + lane] =
			aes_bswap32(w) >> (8 * (lane & 3));
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");
}

static INLINE uint32_t gde_lds8(LDS const uint32_t *fr, uint32_t b)
{
	return gde_lds32u(fr, b) & 0xff;
}

static INLINE void gde_lds_put8(LDS uint32_t *fr, uint32_t b, uint32_t v)
{
	((LDS uint8_t *)fr)[b] = v;
}

static INLINE void gde_lds_put_be16(LDS uint32_t *fr, uint32_t b, uint32_t v)
{
	gde_lds_put8(fr, b, v >> 8);
	gde_lds_put8(fr, b + 1, v);
}

static INLINE uint32_t gde_lds_be32(LDS const uint32_t *fr, uint32_t b)
{
	return bswap32(gde_lds32u(fr, b));
}

static INLINE void gde_lds_put_be32(LDS uint32_t *fr, uint32_t b, uint32_t v)
{
	gde_lds_put_be16(fr, b, v >> 16);
	gde_lds_put_be16(fr, b + 2, v);
}

/* The checksum of the IPv4 header at byte @b, by one lane. */
static INLINE void gde_lds_ip_csum(LDS uint32_t *fr, uint32_t b)
{
	uint32_t ihl = 4 * (gde_lds8(fr, b) & 15), i, v;
	uint64_t sum = 0;

	gde_lds_put_be16(fr, b + 10, 0);
	for (i = 0; i < ihl; i += 4)
		sum += gde_lds32u(fr, b + i);
	while (sum >> 16)
		sum = (sum & 0xffff) + (sum >> 16);
	v = ~sum & 0xffff;
	gde_lds_put8(fr, b + 10, v);
	gde_lds_put8(fr, b + 11, v >> 8);
}

/*
 * What a NIC does to a host frame before it seals it, by entry @e and its
 * second word @x, in the wave's copy @fr of it, @fo bytes in, @len bytes
 * long with the trailer and the ICV: a GSO segment's headers made its own
 * and its trailer written; the inner TCP or UDP checksum filled in.
 * Whether the frame is one it can do that to.
 */
static INLINE uint32_t gde_htx_prep(LDS uint32_t *fr, uint32_t fo,
				    uint32_t len, uint64_t e, uint64_t x)
{
	uint32_t next = KNOD_PERSIST_HTX_NEXT(x), l4 = KNOD_PERSIST_HTX_L4(x);
	uint32_t seg = KNOD_PERSIST_HTX_SEG(x), pad = KNOD_PERSIST_HTX_PAD(x);
	uint32_t lane = lane_id(), ip, proto, clen, end, n, i, b, w, c, v;
	uint32_t gso = (e & KNOD_PERSIST_HTX_GSO) != 0;
	uint64_t sum = 0;

	if (len < ESP_DATA + 2 + ESP_ICV)
		return 0;
	clen = len - ESP_DATA - ESP_ICV;
	if (!gso)
		pad = gde_lds8(fr, fo + ESP_DATA + clen - 2);
	if (pad + 2 > clen)
		return 0;
	/* The plaintext's end: the trailer's start. */
	end = ESP_DATA + clen - 2 - pad;
	ip = next == 4 ? ESP_DATA : 14;
	if (l4 < ip + 20 || l4 + 8 > end)
		return 0;
	proto = next == 4 ? gde_lds8(fr, fo + ip + 9) : next;

	if (gso && !lane) {
		uint32_t lo, hi, f;

		for (i = 0; i < pad; i++)
			gde_lds_put8(fr, fo + end + i, i + 1);
		gde_lds_put8(fr, fo + end + pad, pad);
		gde_lds_put8(fr, fo + end + pad + 1, next);
		gde_lds_put_be16(fr, fo + 16, len - 14);
		gde_lds_put_be16(fr, fo + 18, gde_lds_be16(fr, fo + 18) + seg);
		gde_lds_ip_csum(fr, fo + 14);
		gde_lds_put_be32(fr, fo + ESP_SPI + 4,
				 gde_lds_be32(fr, fo + ESP_SPI + 4) + seg);
		/* The IV is the 64-bit sequence. */
		hi = gde_lds_be32(fr, fo + ESP_IV);
		lo = gde_lds_be32(fr, fo + ESP_IV + 4);
		hi += lo + seg < lo;
		gde_lds_put_be32(fr, fo + ESP_IV, hi);
		gde_lds_put_be32(fr, fo + ESP_IV + 4, lo + seg);
		if (next == 4) {
			gde_lds_put_be16(fr, fo + ip + 2, end - ip);
			gde_lds_put_be16(fr, fo + ip + 4,
					 gde_lds_be16(fr, fo + ip + 4) + seg);
			gde_lds_ip_csum(fr, fo + ip);
		}
		if (proto == 6) {
			gde_lds_put_be32(fr, fo + l4 + 4,
					 gde_lds_be32(fr, fo + l4 + 4) +
					 seg * KNOD_PERSIST_HTX_MSS(x));
			/* FIN and PSH on the last segment only, CWR on the
			 * first.
			 */
			f = gde_lds8(fr, fo + l4 + 13);
			if (!(e & KNOD_PERSIST_HTX_LAST))
				f &= ~0x09u;
			if (seg)
				f &= ~0x80u;
			gde_lds_put8(fr, fo + l4 + 13, f);
		}
	}
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");

	if (!(e & KNOD_PERSIST_HTX_CSUM) || (proto != 6 && proto != 17))
		return 1;
	c = l4 + (proto == 6 ? 16 : 6);
	if (!lane)
		gde_lds_put_be16(fr, fo + c, 0);
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");
	/* As gde_ipsec_inner_csum() checks it: words in memory order, the
	 * pseudo-header's too.
	 */
	n = end - l4;
	for (i = lane; 4 * i < n; i += 64) {
		b = 4 * i;
		w = gde_lds32u(fr, fo + l4 + b);
		if (b + 4 > n)
			w &= (1u << (8 * (n - b))) - 1;
		sum += w;
	}
	if (!lane)
		sum += (uint64_t)gde_lds32u(fr, fo + ip + 12) +
		       gde_lds32u(fr, fo + ip + 16) +
		       (proto << 8 | (n & 0xff) << 24 | (n >> 8) << 16);
	v = ~gde_wave_fold(sum) & 0xffff;
	if (proto == 17 && !v)
		v = 0xffff;
	if (!lane) {
		gde_lds_put8(fr, fo + c, v);
		gde_lds_put8(fr, fo + c + 1, v >> 8);
	}
	__builtin_amdgcn_fence(__ATOMIC_SEQ_CST, "wavefront");
	return 1;
}

/*
 * A host frame of @len bytes at @src, ESP for SA @slot, sealed on its way to
 * @dst with AES-GCM if @gcm, else ChaCha20-Poly1305: whether it was.  Entry
 * @e and its second word @x say what is to be done to it first.  One the
 * engine cannot seal is not sent at all.
 */
static INLINE int gde_htx_seal(struct gde *g, GLOBAL uint8_t *dst,
			       GLOBAL const uint8_t *src, uint32_t len,
			       uint32_t slot, int gcm, uint64_t e, uint64_t x)
{
	GLOBAL const struct knod_persistent_ipsec_sa *sa;
	LDS uint32_t *fr = gde_ipsec_frame(g);
	uint32_t fo = 4 - (ESP_DATA & 3), key[8], tot, clen, spi, seq, i;
	uint32_t rounds, salt;
	const CONSTANT uint32_t *rk;

	if (len < ESP_DATA + ESP_ICV ||
	    fo + len + 4 + 16 > KNOD_PERSIST_GDE_IPSEC_FRAME_BYTES)
		return 0;
	sa = (GLOBAL const struct knod_persistent_ipsec_sa *)
	     GL64(g, IPSEC_SA) + slot;
	if (!uniform32(get32(&sa->active)))
		return 0;
	gde_ipsec_fetch(fr, src, ESP_DATA & 3, fo + len + 4, lane_id());
	if ((e & (KNOD_PERSIST_HTX_CSUM | KNOD_PERSIST_HTX_GSO)) &&
	    !gde_htx_prep(fr, fo, len, e, x))
		return 0;
	spi = uniform32(gde_lds32u(fr, fo + ESP_SPI));
	tot = uniform32(gde_lds_be16(fr, fo + 16));
	if (spi != uniform32(get32(&sa->spi)) ||
	    tot < ESP_DATA - 14 + ESP_ICV || 14 + tot > len)
		return 0;
	clen = 14 + tot - ESP_DATA - ESP_ICV;
	rk = (const CONSTANT uint32_t *)uniform64(get64(&sa->rk));
	rounds = uniform32(get32(&sa->rounds));
	salt = uniform32(get32(&sa->salt));
	seq = uniform32(gde_lds32u(fr, fo + ESP_SPI + 4));
	if (!!rounds != !!gcm)
		return 0;
	/* GHASH's powers of H: the SA's table has so many. */
	if (gcm && (clen + 15) / 16 + 2 > KNOD_PERSIST_IPSEC_HPOW)
		return 0;
	if (gcm) {
		gde_gcm_seal(g, fr, (fo + ESP_DATA) / 4, fo + ESP_IV, rk,
			     rounds, salt,
			     (GLOBAL const uint8_t *)uniform64(get64(&sa->hpow)),
			     spi, seq, clen);
	} else {
		for (i = 0; i < 8; i++)
			key[i] = uniform32(rk[i]);
		gde_chacha_rx(fr, (fo + ESP_DATA) / 4, fo + ESP_IV, key, salt,
			      spi, seq, clen, lane_id(),
			      g->entry->regress_dbg, 1);
	}
	gde_ipsec_out(dst, fr, 0, (len + 15) & ~15u);
	return 1;
}
#endif

/* The host's TX buffer, and the frames in it that go this round. */
struct gde_htx {
	GLOBAL uint8_t *htx, *ring, *ctl;
	uint32_t mask, pool, pmask, cc, n;
};

/* Up to @room of the frames waiting, sixty-four at most. */
static INLINE void gde_htx_take(struct gde *g, struct gde_htx *h,
				uint32_t room)
{
	h->mask = get32(&g->entry->htx_mask);
	h->pool = get32(&g->entry->htx_pool);
	h->pmask = get32(&g->entry->htx_pool_mask);
	h->htx = (GLOBAL uint8_t *)GL64(g, HTX);
	h->ring = h->htx + ((uint64_t)(h->mask + 1) << GL(g, PAGE_SHIFT));
	h->ctl = h->ring + KNOD_PERSIST_HTX_ENTRY * (h->mask + 1);
	h->cc = get32(&g->entry->htx_cc);
	h->n = get32(&g->entry->htx_pc) - h->cc;
	h->n = h->n < room ? h->n : room;
	h->n = h->n < 64 ? h->n : 64;
}

/* Frame @l's ring entry, and its second word. */
static INLINE uint64_t gde_htx_entry(struct gde_htx *h, uint32_t l)
{
	return get64(h->ring + KNOD_PERSIST_HTX_ENTRY * ((h->cc + l) & h->mask));
}

static INLINE uint64_t gde_htx_entry2(struct gde_htx *h, uint32_t l)
{
	return get64(h->ring + KNOD_PERSIST_HTX_ENTRY * ((h->cc + l) & h->mask) +
		     8);
}

/* ...and its fourth: a GSO segment's packet whole. */
static INLINE uint64_t gde_htx_entry4(struct gde_htx *h, uint32_t l)
{
	return get64(h->ring + KNOD_PERSIST_HTX_ENTRY * ((h->cc + l) & h->mask) +
		     24);
}

/* Frame @l's entry, where it is and where it goes. */
static INLINE uint64_t gde_htx_frame(struct gde *g, struct gde_htx *h,
				     uint32_t l, GLOBAL const uint8_t **src,
				     GLOBAL uint8_t **dst)
{
	uint32_t shift = GL(g, PAGE_SHIFT);

	*src = h->htx + ((uint64_t)((h->cc + l) & h->mask) << shift) +
	       KNOD_PERSIST_HTX_HEAD;
	*dst = (GLOBAL uint8_t *)GL64(g, RX_BASE) +
	       ((uint64_t)(h->pool + ((h->cc + l) & h->pmask)) << shift);
	return uniform64(gde_htx_entry(h, l));
}

/* The SQ's room for the host's frames once the round's own are on it. */
static INLINE uint32_t gde_htx_room(struct gde *g)
{
	if (!GL64(g, HTX) || !GL(g, SQ_MASK) || GL(g, TX_DEAD))
		return 0;
	return GL(g, SQ_MASK) + 1 - NIC_SQ_SPARE -
	       (GL(g, SQ_PC) - GL(g, SQ_CC));
}

#ifdef GDE_IPSEC
/* Whether frame entry @e is ESP of an AES-GCM SA. */
static INLINE int gde_htx_is_gcm(struct gde *g, uint64_t e)
{
	GLOBAL const struct knod_persistent_ipsec_sa *sa;

	if (!(e & KNOD_PERSIST_HTX_ESP))
		return 0;
	sa = (GLOBAL const struct knod_persistent_ipsec_sa *)
	     GL64(g, IPSEC_SA) + KNOD_PERSIST_HTX_SA(e);
	return uniform32(get32(&sa->rounds)) != 0;
}

/* Job @k of table @jt done by this wave, its result @b: out, then counted. */
static INLINE void gde_job_done(jobs_t jt, uint32_t k, uint32_t b)
{
	if (!lane_id())
		store((gptr)&jt->job[k].meta, b);
	stores_out();
	if (!lane_id())
		add((gptr)&jt->done, 1);
}

/* PASS packet job @k: opened if it is ESP of an SA, else copied as it is. */
static INLINE void gde_job_open(struct gde *g, struct gde_sa_cache *sc,
				jobs_t jt, uint32_t k)
{
	GLOBAL struct knod_persistent_gde_job *jb = &jt->job[k];
	uint32_t ol = uniform32(get32(&jb->offlen));

	gde_job_done(jt, k, gde_ipsec_job(g, sc,
		(GLOBAL uint8_t *)uniform64(get64(&jb->src)),
		(GLOBAL uint8_t *)uniform64(get64(&jb->dst)),
		ol & 0xffff, ol >> 16, uniform32(get32(&jb->copy))));
}

/* Host frame job @k: sealed where it is, if it is a frame the engine can. */
static INLINE void gde_job_seal(struct gde *g, jobs_t jt, uint32_t k)
{
	GLOBAL struct knod_persistent_gde_job *jb = &jt->job[k];
	uint64_t e = uniform64((uint64_t)get32(&jb->copy) << 32 |
			       get32(&jb->offlen));
	GLOBAL uint8_t *fr = (GLOBAL uint8_t *)uniform64(get64(&jb->src));

	gde_job_done(jt, k, (e & KNOD_PERSIST_HTX_INPLACE) &&
		     KNOD_PERSIST_HTX_ESP_OFF(e) == ESP_SPI &&
		     gde_htx_seal(g, fr, fr, KNOD_PERSIST_HTX_LEN(e),
				  KNOD_PERSIST_HTX_SA(e), gde_htx_is_gcm(g, e),
				  e, uniform64(get64(&jb->dst))));
}

/* Job @k, whichever kind. */
static INLINE void gde_job_run(struct gde *g, struct gde_sa_cache *sc,
			       jobs_t jt, uint32_t k)
{
	if (uniform32(get32(&jt->job[k].kind)) == KNOD_PERSIST_GDE_JOB_SEAL)
		gde_job_seal(g, jt, k);
	else
		gde_job_open(g, sc, jt, k);
}

/* How long after it last saw jobs a pool wave keeps looking without
 * sleeping, in the 100 MHz steady counter's ticks: a few rounds' time.
 */
#define GDE_POOL_BUSY_TICKS	10000

/*
 * A pool wave's part in a park, pause value @pause: counted in, and wave 0
 * acks once every wave is - none holds a job then - and out once the host
 * lets them go.  The shader stopping ends it there.
 */
static INLINE void gde_pool_park(struct gde *g, entry_t e, uint32_t pause,
				 uint32_t waves)
{
	ctl_t ctl = g->ctl;
	uint32_t cmd;

	if (!lane_id())
		__atomic_fetch_add(&g->meet->parked, 1, __ATOMIC_RELAXED);
	if (!g->wave) {
		while (uniform32(__atomic_load_n(&g->meet->parked,
						 __ATOMIC_RELAXED)) < waves)
			__builtin_amdgcn_s_sleep(1);
		stores_out();
		if (!lane_id())
			put32(&e->pause_ack, pause);
	}
	/* Wave 0 watches the host's words, the others its word in LDS. */
	for (;;) {
		__builtin_amdgcn_s_sleep(8);
		if (!g->wave && !lane_id())
			__atomic_store_n(&g->meet->cmd,
					 get32(&ctl->pool_stop) ? ~0u :
					 get32(&ctl->pool_pause), __ATOMIC_RELAXED);
		cmd = uniform32(__atomic_load_n(&g->meet->cmd,
						 __ATOMIC_RELAXED));
		if (cmd == ~0u)
			__builtin_amdgcn_endpgm();
		if (cmd != pause)
			break;
	}
	if (!lane_id())
		__atomic_fetch_sub(&g->meet->parked, 1, __ATOMIC_RELAXED);
}

/*
 * The crypto pool's workgroup @j, of a dispatch of its own: a wave at a
 * time, jobs from whichever queue has some, each wave on its own, until the
 * host's pool_stop; between jobs a wave parks for pool_pause.  The GDE
 * dispatch stops and starts with it running on - its words are the pool's.
 */
static INLINE __attribute__((noreturn)) void gde_pool_run(ctl_t ctl,
							   uint32_t j,
							   uint32_t wave)
{
	entry_t e = &ctl->gde[KNOD_PERSIST_MAX_QUEUES + j];
	uint32_t nq = get32(&ctl->gde_queues), waves = get32(&ctl->gde_waves);
	struct gde_sa_cache sc = { .slot = ~0u };
	struct gde g = { .s = 0 };
	uint32_t lane = lane_id(), q, r, k, any, pause, cmd, t0, seen = 0;
	uint32_t busy = 0;
	uint64_t mine = 0, st, avail;
	jobs_t jt;

	if (!get32(&e->live) || wave >= waves)
		__builtin_amdgcn_endpgm();
	g.ctl = ctl;
	g.entry = e;
	g.queue = KNOD_PERSIST_MAX_QUEUES + j;
	g.wave = wave;
	/* No program, no stack: the waves meet at the bottom of LDS. */
	SET(&g, LDS, 0);
	SET(&g, WAVES, waves);
	g.meet = (LDS struct gde_meet *)(uintptr_t)GL(&g, LDS);
	gde_ipsec_load(&g, ctl, 1);
	if (!wave && !lane) {
		g.meet->parked = 0;
		g.meet->cmd = 0;
		/* Resident: the host waits on this one's parks from now. */
		put32(&e->started, 1);
	}
	/* Lane q keeps queue q's job table: read once, not a queue at a
	 * time for every job.
	 */
	if (lane < nq)
		mine = get64(&ctl->gde[lane].jobs);
	/* Where in the queues this wave looks first, so the pool's waves
	 * spread over them rather than all try the same.
	 */
	r = (4 * j + wave) & 63;
	barrier();

	for (;;) {
		/* The host's words first, stop or park: wave 0 reads them,
		 * ten microseconds apart at most, for the others in LDS.  The
		 * control block is uncached, and a pool's every wave reading
		 * it in a loop held up everything else in that memory.
		 */
		t0 = gde_cyc();
		if (!wave && t0 - seen >= 1000) {
			seen = t0;
			cmd = uniform32(get32(&ctl->pool_stop)) ? ~0u :
			      uniform32(get32(&ctl->pool_pause));
			if (!lane)
				__atomic_store_n(&g.meet->cmd, cmd,
						 __ATOMIC_RELAXED);
		}
		cmd = uniform32(__atomic_load_n(&g.meet->cmd,
						 __ATOMIC_RELAXED));
		if (cmd == ~0u) {
			stores_out();
			__builtin_amdgcn_endpgm();
		}
		pause = cmd;
		if (pause) {
			gde_pool_park(&g, e, pause, waves);
			/* SAs may have come and gone, keys and all. */
			sc.slot = ~0u;
			continue;
		}
		gde_prof(e->regress_dbg, KNOD_PERSIST_POOL_PROF_MEET, t0);
#ifdef KNOD_IPSEC_PROF
		if (!lane)
			add((gptr)&e->regress_dbg[KNOD_PERSIST_POOL_PROF_LOOPS], 1);
#endif

		/* Every queue's round at once, a lane each: one load, not
		 * one a queue.
		 */
		t0 = gde_cyc();
		st = 0;
		if (mine)
			st = __scoped_atomic_load_n(
				(GLOBAL uint64_t *)&((jobs_t)mine)->state,
				__ATOMIC_RELAXED, __MEMORY_SCOPE_DEVICE);
		avail = ballot(mine && (st >> 16 & 0xffff) > (st & 0xffff));
		any = 0;
		if (avail) {
			busy = t0;
			avail = r ? avail >> r | avail << (64 - r) : avail;
			q = (__builtin_ctzll(avail) + r) & 63;
			jt = (jobs_t)((uint64_t)__builtin_amdgcn_readlane(
					      (uint32_t)(mine >> 32), q) << 32 |
				      (uint32_t)__builtin_amdgcn_readlane(
					      (uint32_t)mine, q));
			if (gde_job_take(jt, &k)) {
				gde_prof(e->regress_dbg,
					 KNOD_PERSIST_POOL_PROF_LOOK, t0);
				t0 = gde_cyc();
				/* Round keys come through the scalar cache,
				 * and an SA comes in with no park: its keys
				 * where an old SA's were would read as the
				 * old ones.  As a queue's round, a job starts
				 * with the cache cleared.
				 */
				__builtin_amdgcn_s_dcache_inv();
				gde_job_run(&g, &sc, jt, k);
				gde_prof(e->regress_dbg,
					 KNOD_PERSIST_POOL_PROF_RUN, t0);
				any = 1;
			}
		}
		/* Nothing for this wave.  With jobs about lately - a queue's
		 * next round is a round's time away - it looks again at once;
		 * long without, it sleeps a few microseconds between looks.
		 */
		if (!any) {
			if (t0 - busy < GDE_POOL_BUSY_TICKS)
				__builtin_amdgcn_s_sleep(2);
			else
				__builtin_amdgcn_s_sleep(127);
			gde_prof(e->regress_dbg, KNOD_PERSIST_POOL_PROF_LOOK,
				 t0);
		}
	}
}
#endif

#ifdef GDE_IPSEC
/* The crypto pool's kernel, from its own entry (src/gde_engine_pool.S). */
v4u GDE_FN(gde_pool)(ctl_t ctl, uint32_t pool, uint32_t wave)
{
	gde_pool_run((ctl_t)uniform64((uint64_t)ctl), uniform32(pool),
		     uniform32(wave));
}

/*
 * The frame copy in @fr to the host: @n bytes from its page's sixteen
 * aligned ones the frame starts in, @off bytes in, a lane sixteen bytes.
 */
static INLINE void gde_ipsec_out(GLOBAL uint8_t *dst, LDS const uint32_t *fr,
				 uint32_t off, uint32_t n)
{
	uint32_t b, at, sh = (off + ESP_DATA) & 3;

	for (b = 16 * lane_id(); b < n; b += 1024) {
		at = b + 4 - sh;
		put128(dst + b, (v4u){ gde_lds32u(fr, at), gde_lds32u(fr, at + 4),
				       gde_lds32u(fr, at + 8),
				       gde_lds32u(fr, at + 12) });
	}
}
#else

/*
 * Pick up the rings where the last shader left them, or post them afresh for
 * a new build.  A wave the queue does not need, or a queue whose rings the NIC
 * did not give us, ends here.
 */
static INLINE v4u gde_init(ctl_t ctl, uint32_t queue, uint32_t wave,
			   int ordered)
{
	struct gde g = { .s = 0 };
	entry_t e;
	uint64_t sq, db;
	uint32_t mask, waves;
	int fresh;

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	queue = uniform32(queue);
	wave = uniform32(wave);
	e = &ctl->gde[queue];
	waves = get32(&ctl->gde_waves);
	if (!get32(&e->live) || wave >= waves)
		__builtin_amdgcn_endpgm();

	nic_load(&g, e);
	SET(&g, RQ_LOG, get32(&e->rq_log));
	SET(&g, RQ_SIZE, 1u << get32(&e->rq_log));
	SET(&g, CQ_LOG, get32(&e->cq_log));
	SET(&g, HEADROOM, get32(&e->headroom));
	SET64(&g, RX_DMA, get64(&e->rx_dma));
	SET64(&g, TX_PKTS, get64(&e->tx_packets));
	SET64(&g, TX_FULL, get64(&e->tx_full));
	g.packets = get64(&e->packets);

	/* The SQ, if the NIC gave us that too and its doorbell is mapped. */
	sq = get64(&e->sq);
	db = get64(&ctl->tx_db[queue]);
	mask = sq && db ? get32(&e->sq_mask) : 0;
	SET(&g, SQ_MASK, mask);
	SET64(&g, SQ, sq);
	SET64(&g, DB, db);
	SET(&g, TX_CQ_LOG, get32(&e->tx_cq_log));
	SET(&g, TX_GEN, get32(&e->tx_gen));
	/* Where the last shader left this build of the SQ, or its start. */
	if (mask && get32(&e->tx_gen) == get32(&e->tx_posted_gen)) {
		SET(&g, SQ_PC, get32(&e->sq_pc));
		SET(&g, SQ_CC, get32(&e->sq_cc));
		SET(&g, TX_CI, get32(&e->tx_ci));
	}

	SET64(&g, PASS_RING, get64(&e->pass_ring));
	SET64(&g, PASS_STAGE, get64(&e->pass_stage));
	SET64(&g, PASS_FULL, get64(&e->pass_full));
	SET(&g, PASS_MASK, get32(&e->pass_mask));
	SET(&g, PASS_PC, get32(&e->pass_pc));
	SET(&g, PASS_CC, get32(&e->pass_pc) - get32(&e->pass_mask) - 1);
	SET(&g, STAGGER, get32(&e->stagger));
	SET(&g, STAGGER_MASK, get32(&e->stagger_mask));
	SET64(&g, ROUNDS, get64(&e->rounds));
	SET(&g, WAVES, waves);
	SET64(&g, PARAM, get64(&ctl->gde_param));
	SET(&g, LDS, get32(&ctl->gde_lds));
	SET64(&g, RX_BASE, get64(&e->rx_base));
	SET(&g, PAGE_SHIFT,
	    load((gptr)(GL64(&g, PARAM) + KNOD_BLOB_PARAM_PAGE_SHIFT)));
	SET(&g, CI, get32(&e->ci));
	SET64(&g, RING, get64(&e->ring));
	SET64(&g, HTX, get64(&e->htx));
	fresh = get32(&e->posted_gen) != get32(&e->gen);
	/* Where the last shader left the RQ, so the bound is seen to move on
	 * from there.
	 */
	SET(&g, LAST_BOUND, fresh ? 0 : get32(&e->rq_bound));
	gde_load(&g, ctl, queue, wave);

	/* LDS starts undefined: no stop until wave 0 says so, and the gate's
	 * tables empty.  Every wave has read the entry before wave 0 writes it.
	 */
	if (!wave) {
		if (!lane_id()) {
			g.meet->cmd = 0;
			g.meet->planned = 0;
		}
		if (ordered)
			order_reset(g.meet);
	}
	barrier();

	/* Posted for this build of the rings already: pick up where the last
	 * shader left the CQ.  Otherwise wave 0 posts every RQ entry.
	 */
	if (fresh) {
		SET(&g, CI, 0);
		if (!wave)
			gde_post_rq(&g);
	}

	return (v4u){ g.s, g.packets, g.packets >> 32, 0 };
}

v4u GDE_FN(gde_init)(ctl_t ctl, uint32_t queue, uint32_t wave)
{
	return gde_init(ctl, queue, wave, 0);
}

v4u GDE_FN(gde_init_ordered)(ctl_t ctl, uint32_t queue, uint32_t wave)
{
	return gde_init(ctl, queue, wave, 1);
}

/*
 * For the ordered engine: a packet's rank is the pass that runs it, the
 * first.  Wave 0 moves the epoch on past the last round's passes, and empties
 * the gate's tables when it runs out, before any wave's gate.
 */
static INLINE void gde_rank(struct gde *g, uint32_t wave, uint32_t mine,
			    uint32_t *rank)
{
	uint64_t have = lanes_below(mine);
	uint32_t epoch;

	if (!uniform32(wave)) {
		epoch = uniform32(g->meet->epoch) - 256;
		if (epoch < 255)
			order_reset(g->meet);
		else if (!lane_id())
			g->meet->epoch = epoch;
		order_clear(g->meet, 0);
	}
	barrier();

	*rank = (have >> lane_id()) & 1 ? 0 : KNOD_BLOB_RANK_NONE;
}

static INLINE void gde_sync_dbg(struct gde *g, uint64_t off, uint32_t pos,
				uint32_t entry, uint32_t kind)
{
	uint32_t l = __builtin_ctzll(off);
	GLOBAL uint32_t *d = g->entry->sync_dbg;

	if (lane_id())
		return;
	add(&d[KNOD_PERSIST_SYNC_HITS], 1);
	put32(&d[KNOD_PERSIST_SYNC_ENTRIES],
	      (__builtin_amdgcn_readlane(pos, l) & 0xffff) |
	      __builtin_amdgcn_readlane(entry, l) << 16);
	put32(&d[KNOD_PERSIST_SYNC_KIND], __builtin_amdgcn_readlane(kind, l));
}

/*
 * Wait for a round's packets and hand this wave's to the program.  Wave 0
 * reads the control block and parks or stops for all of them; then every wave
 * reads its 64 CQEs and the round is the runs of every wave up to the first
 * that was short.  While there is none, what was sent still frees RQ entries,
 * and nothing else would.
 *
 * Returns, per lane, what the program's registers want: the page, where the
 * packet is in it and how long, the lane's index in the queue and in all
 * queues, the page's address, the lane's xdp_md, then which lanes have one,
 * the parameter block, and the state back.
 */
static INLINE v16u gde_round_begin(ctl_t ctl, uint32_t queue, uint32_t wave,
				   uint32_t s, uint32_t pk_lo, uint32_t pk_hi,
				   int ordered)
{
	struct gde g = { .s = s, .packets = (uint64_t)pk_hi << 32 | pk_lo };
	uint32_t pos, run, n, full, i, waves, idle, len, page, off, idx;
	uint32_t rank = 0, kind, htx;
	uint64_t mine, page_base, param, ctx, bad;
	struct nic_rx rx;
	v16u r;

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_load(&g, ctl, uniform32(queue), uniform32(wave));
	waves = GL(&g, WAVES);

	for (;;) {
		if (!g.wave) {
			gde_park_or_stop(&g);
			SET(&g, WAKE, get32(&ctl->pass_wake));
		}
		barrier();
		if (g.meet->cmd)
			__builtin_amdgcn_endpgm();

		/* Lane i polls completion ci + 64w + i. */
		pos = GL(&g, CI) + 64 * g.wave + lane_id();
		run = run_of(ballot(nic_rx_poll(&g, pos, &rx)));
		run = nic_rx_polled(&g, run, &rx);
		if (!lane_id())
			g.meet->n[g.wave] = run;
		htx = 0;
		if (!g.wave) {
			htx = gde_htx_pending(&g);
			if (!lane_id())
				g.meet->htx = htx;
		}
		/* Maps the host changed while we were parked, and anything
		 * else a program reads that someone else writes; once, for the
		 * workgroup, before any wave's program runs.
		 */
		if (!g.wave && (run || htx)) {
			__builtin_amdgcn_fence(__ATOMIC_ACQUIRE, "agent");
			__builtin_amdgcn_s_dcache_inv();
		}
		barrier();

		n = 0;
		mine = 0;
		full = 1;
		for (i = 0; i < KNOD_PERSIST_GDE_WAVES_MAX; i++) {
			uint32_t r = i < waves ? g.meet->n[i] * full : 0;

			n += r;
			if (i == g.wave)
				mine = r;
			if (r != 64)
				full = 0;
		}
		SET(&g, N, n);
		SET(&g, RUN, mine);
		if (n || g.meet->htx)
			break;

		if (!g.wave && GL(&g, SQ_PC) != GL(&g, SQ_CC)) {
			nic_tx_reap(&g, GL(&g, SQ_PC));
			gde_rq_release(&g);
		}
		/* A queue the host sends on looks for its frames often. */
		idle = GL(&g, IDLE_ROUNDS);
		if (idle < 64 || GL64(&g, HTX)) {
			SET(&g, IDLE_ROUNDS, idle + 1);
			__builtin_amdgcn_s_sleep(1);
		} else {
#pragma clang loop unroll(disable)
			for (i = 0; i < 1024; i++)
				__builtin_amdgcn_s_sleep(15);
		}
	}
	SET(&g, IDLE_ROUNDS, 0);

	/* The CQE is ours through its owner word before its payload is read:
	 * both together can take a new owner with the previous byte count.
	 */
	ORDER();
	bad = nic_rx_read(&g, &rx, pos, &len, &page, &kind) &
	      lanes_below(mine);
	if (ordered)
		gde_rank(&g, wave, mine, &rank);
	if (bad)
		gde_sync_dbg(&g, bad, pos, page, kind);
	page &= GL(&g, RQ_SIZE) - 1;

	/* page base = rx_base + (page << page_shift); data past the headroom
	 * and the page's stagger.
	 */
	page_base = GL64(&g, RX_BASE) + ((uint64_t)page << GL(&g, PAGE_SHIFT));
	off = gde_page_off(&g, page >> nic_rq_bufs_log(&g));
	idx = g.queue * waves * 64 + 64 * g.wave + lane_id();
	param = GL64(&g, PARAM);
	ctx = param + KNOD_BLOB_PARAM_SUB + (uint64_t)idx * KNOD_BLOB_SUB_SIZE;

	/* The ordered engine's: the packet's rank among its flow's in the
	 * page's top half.
	 */
	r.s0 = page | rank << 16;
	r.s1 = off;
	r.s2 = len;
	r.s3 = 64 * g.wave + lane_id();
	r.s4 = idx;
	r.s5 = page_base;
	r.s6 = page_base >> 32;
	r.s7 = ctx;
	r.s8 = ctx >> 32;
	r.s9 = lanes_below(mine);
	r.sa = lanes_below(mine) >> 32;
	r.sb = param;
	r.sc = param >> 32;
	r.sd = g.s;
	r.se = g.packets;
	r.sf = g.packets >> 32;
	return r;
}

v16u GDE_FN(gde_round_begin)(ctl_t ctl, uint32_t queue, uint32_t wave,
			      uint32_t s, uint32_t pk_lo, uint32_t pk_hi)
{
	uint32_t t0 = gde_prof_t0();
	v16u r = gde_round_begin(ctl, queue, wave, s, pk_lo, pk_hi, 0);

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_prof(ctl->gde[uniform32(queue)].regress_dbg, GDE_PROF_BEGIN, t0);
	return r;
}

v16u GDE_FN(gde_round_begin_ordered)(ctl_t ctl, uint32_t queue,
				      uint32_t wave, uint32_t s,
				      uint32_t pk_lo, uint32_t pk_hi)
{
	return gde_round_begin(ctl, queue, wave, s, pk_lo, pk_hi, 1);
}

/*
 * The ordered engine's, after each pass: how many packets the gate held back,
 * which want another.  It holds none back in a pass where none was about to
 * write, which every wave knows once past the gate's barrier; else every wave
 * has counted its own once all are here.
 */
v2u GDE_FN(gde_parked)(ctl_t ctl, uint32_t queue, uint32_t wave, uint32_t s,
		       uint32_t flags, uint32_t pass)
{
	LDS struct gde_meet *meet = meet_at(__builtin_amdgcn_readlane(s, GL_LDS));
	uint32_t p = uniform32(pass) & 1;
	v2u r;

	r.x = flags;
	r.y = 0;
	if (!uniform32(meet->nact[p]))
		return r;
	barrier();
	r.y = uniform32(meet->nparked[p]);
	return r;
}

/* Fold each wave's XDP_TX into the SQ's room, in wave order, so the WQEs
 * follow the packets' order on the RQ.
 */
struct gde_share {
	uint32_t asked;		/* XDP_TX all waves asked for */
	uint32_t given;		/* WQEs all waves got */
	uint32_t base;		/* this wave's first, from the round's */
	uint32_t mine;		/* this wave's */
	uint32_t last;		/* the last wave with one */
};

static INLINE struct gde_share gde_share(struct gde *g, uint32_t left)
{
	struct gde_share x = { 0 };
	uint32_t i, k;

	for (i = 0; i < KNOD_PERSIST_GDE_WAVES_MAX; i++) {
		k = i < GL(g, WAVES) ? g->meet->k[i] : 0;
		x.asked += k;
		k = k < left ? k : left;
		left -= k;
		if (i == g->wave) {
			x.base = x.given;
			x.mine = k;
		}
		if (k)
			x.last = i;
		x.given += k;
	}
	return x;
}

/*
 * After the program and a feature's claim (src/gde_engine.inc): the round's
 * PASS slots, worked out here for gde_round_end() as well, and each packet
 * the feature claimed - @kind, a KNOD_PERSIST_GDE_JOB_* - out as a job in
 * the queue's table for the pool to put in its slot; then the round waits
 * for the last.  A slot is a PASS packet's place among all the round's, so
 * the host gets them in the order they came, claimed or not.  Each lane's
 * meta: the job's KNOD_PERSIST_PASS_IPSEC* bits and GDE_PASS_STAGED, for
 * gde_round_end() to write the entry of and copy nothing.  A packet
 * unclaimed - or too near its page's end for the pool's copy, which reads
 * a little past it - gde_round_end() copies as it is.
 */
v4u GDE_FN(gde_claimed)(ctl_t ctl, uint32_t queue, uint32_t wave, uint32_t s,
			uint32_t pk_lo, uint32_t pk_hi, uint32_t verdict,
			uint32_t page, uint32_t off, uint32_t len, uint32_t lo,
			uint32_t hi, uint32_t kind)
{
	struct gde g = { .s = s, .packets = (uint64_t)pk_hi << 32 | pk_lo };
	uint64_t live = (uint64_t)uniform32(hi) << 32 | uniform32(lo);
	uint32_t t0 = gde_prof_t0(), ppc, pcc, room, pbase = 0, jbase = 0;
	uint32_t jtotal = 0, from, slot, j, i, p, meta = 0, tj, ps, head;
	GLOBAL struct knod_persistent_gde_job *jb;
	GLOBAL uint64_t *st;
	uint64_t pass, mine;
	uint64_t gen;
	jobs_t jt;

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_load(&g, ctl, uniform32(queue), uniform32(wave));
	jt = (jobs_t)uniform64(get64(&g.entry->jobs));
	ps = uniform32(get32(&g.entry->pass_shift));
	head = KNOD_PERSIST_PASS_HEAD;
	pass = ballot(((live >> lane_id()) & 1) && GDE_TO_HOST(verdict));

	/* The PASS slots, as gde_round_end() would have them. */
	if (!lane_id())
		g.meet->p[g.wave] = __builtin_popcountll(pass);
	if (!g.wave) {
		ppc = GL(&g, PASS_PC);
		pcc = GL(&g, PASS_CC);
		if (GL(&g, PASS_MASK) + 1 - (ppc - pcc) < 64 * GL(&g, WAVES))
			pcc = get32((GLOBAL uint8_t *)GL64(&g, PASS_RING) +
				    KNOD_PERSIST_PASS_ENTRY *
				    (GL(&g, PASS_MASK) + 1) +
				    KNOD_PERSIST_PASS_CC);
		if (!lane_id()) {
			g.meet->pass_pc = ppc;
			g.meet->pass_room = GL(&g, PASS_MASK) + 1 - (ppc - pcc);
			g.meet->planned = 1;
		}
	}
	barrier();
	ppc = g.meet->pass_pc;
	room = g.meet->pass_room;
	for (i = 0; i < g.wave; i++)
		pbase += g.meet->p[i];
	slot = pbase + rank(pass);

	/* The claimed ones with a slot, and each one's job. */
	mine = ballot(jt && kind && ((pass >> lane_id()) & 1) && slot < room &&
		      off + len + 32 <= 1u << GL(&g, PAGE_SHIFT) &&
		      head + 15 + len + 32 <= 1u << ps);
	if (!lane_id())
		g.meet->c[g.wave] = __builtin_popcountll(mine);
	barrier();
	for (i = 0; i < KNOD_PERSIST_GDE_WAVES_MAX; i++) {
		p = i < GL(&g, WAVES) ? g.meet->c[i] : 0;
		jtotal += p;
		if (i < g.wave)
			jbase += p;
	}
	if (!jtotal)
		goto out;
	tj = gde_prof_t0();
	j = jbase + rank(mine);
	if ((mine >> lane_id()) & 1) {
		jb = &jt->job[j];
		from = off & ~15u;
		put64(&jb->src, (uint64_t)GL64(&g, RX_BASE) +
			((uint64_t)page << GL(&g, PAGE_SHIFT)) + from);
		put64(&jb->dst, (uint64_t)GL64(&g, PASS_STAGE) +
			((uint64_t)((ppc + slot) & GL(&g, PASS_MASK)) << ps) +
			head);
		put32(&jb->offlen, (off & 15) | len << 16);
		put32(&jb->copy, ((off + len + 15) & ~15u) - from);
		put32(&jb->kind, kind);
	}
	stores_out();
	barrier();
	/* The jobs, then done, out before the word that hands them out. */
	st = (GLOBAL uint64_t *)&jt->state;
	if (!g.wave && !lane_id()) {
		store((gptr)&jt->done, 0);
		stores_out();
		gen = (__scoped_atomic_load_n(st, __ATOMIC_RELAXED,
					      __MEMORY_SCOPE_DEVICE) >> 32) + 1;
		__scoped_atomic_store_n(st, gen << 32 | (uint64_t)jtotal << 16,
					__ATOMIC_RELEASE,
					__MEMORY_SCOPE_DEVICE);
	}
	if (!g.wave)
		gde_jobs_prof(jt, KNOD_PERSIST_JOBS_PROF_PUT, &tj);
	/* The pool's last ones. */
	if (!lane_id())
		while (load((gptr)&jt->done) < jtotal)
			__builtin_amdgcn_s_sleep(4);
	__builtin_amdgcn_fence(__ATOMIC_ACQUIRE, "agent");
	if (!g.wave) {
		gde_jobs_prof(jt, KNOD_PERSIST_JOBS_PROF_WAIT, &tj);
#ifdef KNOD_IPSEC_PROF
		if (!lane_id())
			add((gptr)&jt->prof[KNOD_PERSIST_JOBS_PROF_ROUNDS], 1);
#endif
	}
	if ((mine >> lane_id()) & 1)
		meta = get32(&jt->job[j].meta) | GDE_PASS_STAGED;
out:
	gde_prof(g.entry->regress_dbg, GDE_PROF_IPSEC, t0);
	return (v4u){ meta, 0, 0, 0 };
}

/*
 * Carry out the program's verdicts: what it sent goes on the SQ, what it
 * passed to the host's PASS ring, and wave 0 tells the NIC and the host and
 * gives the CQ and RQ entries back - every verdict but a send as a drop does.
 *
 * @verdict, @page, @off and @len per lane, of the lanes in @lo:@hi.
 */
v4u GDE_FN(gde_round_end)(ctl_t ctl, uint32_t queue, uint32_t wave,
			  uint32_t s, uint32_t pk_lo, uint32_t pk_hi, uint32_t verdict,
		      uint32_t page, uint32_t off, uint32_t len, uint32_t lo,
		      uint32_t hi, uint32_t meta)
{
	struct gde g = { .s = s, .packets = (uint64_t)pk_hi << 32 | pk_lo };
	uint64_t live = (uint64_t)uniform32(hi) << 32 | uniform32(lo);
	uint32_t pc, cc, left, ppc, pbase = 0, ptotal = 0, i, p, n, pos;
	uint32_t room, pcc, slot, planned, csum, t0 = gde_prof_t0(), ps, head;
	uint32_t sbase = 0, stotal = 0, spc = 0, sroom = 0, sidx;
	uint64_t super = 0;
	int in = (live >> lane_id()) & 1;
	uint64_t tx, pass, copy;
	struct gde_share x;

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_load(&g, ctl, uniform32(queue), uniform32(wave));
	n = GL(&g, N);
	/* A stage before this one may have worked out the PASS slots, and put
	 * its packets in theirs: the same slots, so not again.
	 */
	planned = uniform32(g.meet->planned);

	/* What this wave sends and hands to the host, for the others to see.
	 * With no SQ an XDP_TX drops.  Wave 0 takes what the NIC has sent since
	 * the last look, and says where the SQ and the PASS ring stand.
	 */
	tx = GL(&g, SQ_MASK) ? ballot(in && verdict == XDP_TX) : 0;
	pass = ballot(in && GDE_TO_HOST(verdict));
	ps = uniform32(get32(&g.entry->pass_shift));
	head = KNOD_PERSIST_PASS_HEAD;
	/* A frame a staging slot would not hold, the count above each wave's
	 * PASS count.  No feature plans a round that has any.
	 */
	if (NIC_SUPER && !planned)
		super = ballot(((pass >> lane_id()) & 1) &&
			       head + 15 + len > 1u << ps);
	if (!lane_id()) {
		g.meet->k[g.wave] = __builtin_popcountll(tx);
		if (!planned)
			g.meet->p[g.wave] = __builtin_popcountll(pass) |
					    __builtin_popcountll(super) << 16;
	}
	if (!g.wave) {
		pc = GL(&g, SQ_PC);
		if (GL(&g, SQ_MASK) && pc != GL(&g, SQ_CC))
			nic_tx_reap(&g, pc);
		cc = GL(&g, SQ_CC);
		/* A dead SQ has room for none: the waves see it full. */
		if (GL(&g, TX_DEAD))
			cc = pc - GL(&g, SQ_MASK) - 1;
		/* The PASS slots free: what the host had finished with when
		 * last looked, and a look past the ring for more only when
		 * that might not do for a whole round.
		 */
		ppc = GL(&g, PASS_PC);
		pcc = GL(&g, PASS_CC);
		if (!planned &&
		    GL(&g, PASS_MASK) + 1 - (ppc - pcc) < 64 * GL(&g, WAVES)) {
			pcc = get32((GLOBAL uint8_t *)GL64(&g, PASS_RING) +
				    KNOD_PERSIST_PASS_ENTRY *
				    (GL(&g, PASS_MASK) + 1) +
				    KNOD_PERSIST_PASS_CC);
			SET(&g, PASS_CC, pcc);
		}
		if (!lane_id()) {
			g.meet->sq_pc = pc;
			g.meet->sq_cc = cc;
			if (!planned) {
				g.meet->pass_pc = ppc;
				g.meet->pass_room = GL(&g, PASS_MASK) + 1 -
						    (ppc - pcc);
			}
		}
	}
	barrier();

	pc = g.meet->sq_pc;
	cc = g.meet->sq_cc;
	ppc = g.meet->pass_pc;
	room = g.meet->pass_room;
	ptotal = 0;
	for (i = 0; i < KNOD_PERSIST_GDE_WAVES_MAX; i++) {
		p = i < GL(&g, WAVES) ? g.meet->p[i] : 0;
		ptotal += p & 0xffff;
		stotal += p >> 16;
		if (i < g.wave) {
			pbase += p & 0xffff;
			sbase += p >> 16;
		}
	}
	/* The big frames' staging, as far as the host is done with it; the
	 * shader's count wave 0 moves on only once every wave is past here.
	 */
	if (NIC_SUPER && stotal) {
		spc = uniform32(get32(&g.entry->super_pc));
		sroom = KNOD_PERSIST_SUPER_SLOTS -
			(spc - uniform32(get32((GLOBAL uint8_t *)
				GL64(&g, PASS_RING) + KNOD_PERSIST_PASS_ENTRY *
				(GL(&g, PASS_MASK) + 1) +
				KNOD_PERSIST_PASS_SUPER_CC)));
	}
	left = GL(&g, SQ_MASK) + 1 - NIC_SQ_SPARE - (pc - cc);
	x = gde_share(&g, nic_tx_fits(&g, left));

	/* Each WQE says which RQ position its packet came in on, so that
	 * whatever WQE the NIC's completions stop at, the RQ is held from the
	 * right place.  Only the round's last WQE asks for a completion.
	 */
	pos = GL(&g, CI) + 64 * g.wave + lane_id();
	if (x.mine && ((tx >> lane_id()) & 1) && rank(tx) < x.mine)
		nic_tx_round(&g, pc, x.given, x.base + rank(tx), page, off,
			     len, pos);

	/* The packets that pass and find a slot go to it,
	 * KNOD_PERSIST_PASS_HEAD into it and as far past a 16-byte line as in
	 * the RX page, so that a run of entries is one run of bytes for the
	 * host to copy out at once; one at a time with the whole wave on each:
	 * a lane per sixteen bytes, so each access is the packet's next
	 * kilobyte in one piece rather than sixty-four pieces of sixty-four
	 * packets.  Then each lane's entry.  The RX pages are free once this
	 * round ends.  A packet a stage put in its slot already is not copied.
	 * A big frame goes to a big frame's slot instead.
	 */
	slot = (ppc + pbase + rank(pass)) & GL(&g, PASS_MASK);
	sidx = sbase + rank(super);
	/* A big frame with an entry and a staging slot of its own takes the
	 * slot; one with only an entry gets an empty one.  Those that do are
	 * the first of the round's, in order, as the host takes them.
	 */
	super = ballot(((super >> lane_id()) & 1) &&
		       pbase + rank(pass) < room && sidx < sroom);
	if (NIC_SUPER && !lane_id())
		g.meet->c[g.wave] = __builtin_popcountll(super);
	while (NIC_SUPER && super) {
		uint32_t l = __builtin_ctzll(super), from, to;
		GLOBAL uint8_t *src, *dst;

		super &= super - 1;
		from = __builtin_amdgcn_readlane(off, l) & ~15u;
		to = (__builtin_amdgcn_readlane(off, l) +
		      __builtin_amdgcn_readlane(len, l) + 15) & ~15u;
		src = (GLOBAL uint8_t *)GL64(&g, RX_BASE) +
		      ((uint64_t)__builtin_amdgcn_readlane(page, l) <<
		       GL(&g, PAGE_SHIFT)) + from;
		/* Past the staging's slots. */
		dst = (GLOBAL uint8_t *)GL64(&g, PASS_STAGE) +
		      ((uint64_t)(GL(&g, PASS_MASK) + 1) << ps) +
		      ((uint64_t)((spc + __builtin_amdgcn_readlane(sidx, l)) &
				  (KNOD_PERSIST_SUPER_SLOTS - 1)) <<
		       KNOD_PERSIST_SUPER_SHIFT) + head;
		gde_copy(dst, src, to - from);
	}
	copy = ballot(((pass >> lane_id()) & 1) && pbase + rank(pass) < room &&
		      !(meta & GDE_PASS_STAGED) &&
		      !(NIC_SUPER && head + 15 + len > 1u << ps));
	while (copy) {
		uint32_t l = __builtin_ctzll(copy), from, to;
		GLOBAL uint8_t *src, *dst;

		copy &= copy - 1;
		from = __builtin_amdgcn_readlane(off, l) & ~15u;
		to = (__builtin_amdgcn_readlane(off, l) +
		      __builtin_amdgcn_readlane(len, l) + 15) & ~15u;
		src = (GLOBAL uint8_t *)GL64(&g, RX_BASE) +
		      ((uint64_t)__builtin_amdgcn_readlane(page, l) <<
		       GL(&g, PAGE_SHIFT)) + from;
		dst = (GLOBAL uint8_t *)GL64(&g, PASS_STAGE) +
		      ((uint64_t)__builtin_amdgcn_readlane(slot, l) << ps) +
		      head;
		gde_copy(dst, src, to - from);
	}
	csum = pass ? nic_rx_csum(&g, pos) : 0;
	if (NIC_TX_AS_PASS && verdict == XDP_TX)
		csum |= KNOD_PERSIST_PASS_TX;
	if (NIC_SUPER && head + 15 + len > 1u << ps)
		csum |= sidx < sroom ? KNOD_PERSIST_PASS_SUPER : 0;
	if (((pass >> lane_id()) & 1) && pbase + rank(pass) < room) {
		uint64_t gso = nic_rx_gso(&g, pos);
		uint32_t l = len;

		/* A big frame with no staging goes up empty. */
		if (NIC_SUPER && head + 15 + len > 1u << ps && sidx >= sroom)
			l = 0;
		put128((GLOBAL uint8_t *)GL64(&g, PASS_RING) +
		       KNOD_PERSIST_PASS_ENTRY * slot,
		       (v4u){ csum | (meta & ~GDE_PASS_STAGED),
			      (head + (off & 15)) | l << 16, gso, gso >> 32 });
	}
	nic_rx_retire(&g, pos);

	/* The host's frames for after the round, as many as the SQ has room
	 * for past the round's own.
	 */
	if (!g.wave) {
		struct gde_htx h = { 0 };

		if (gde_htx_room(&g))
			gde_htx_take(&g, &h, gde_htx_room(&g) -
				     nic_tx_used(&g, pc, x.given));
		if (!lane_id()) {
			g.meet->htx_n = h.n;
			g.meet->htx_next = 0;
			g.meet->htx_ok[0] = 0;
			g.meet->htx_ok[1] = 0;
		}
	}

	/* Every wave's entries are in memory before wave 0 says they are. */
	stores_out();
	barrier();

	if (!g.wave) {
		if (NIC_SUPER && stotal && !lane_id()) {
			for (i = 0, p = 0; i < GL(&g, WAVES); i++)
				p += g.meet->c[i];
			put32(&g.entry->super_pc, spc + p);
		}
		if (ptotal > room) {
			SET64(&g, PASS_FULL, GL64(&g, PASS_FULL) + ptotal - room);
			ptotal = room;
		}
		if (ptotal) {
			ppc += ptotal;
			SET(&g, PASS_PC, ppc);
			if (!lane_id()) {
				put32(&g.entry->pass_pc, ppc);
				put32((GLOBAL uint32_t *)
				      ((GLOBAL uint8_t *)GL64(&g, PASS_RING) +
				       KNOD_PERSIST_PASS_ENTRY *
				       (GL(&g, PASS_MASK) + 1)), ppc);
			}
			/* The host sleeps until PASS entries come: take the
			 * request, so the other rounds leave it be, and
			 * interrupt once they are in memory.
			 */
			if (GL(&g, WAKE)) {
				SET(&g, WAKE, 0);
				if (!lane_id())
					put32(&ctl->pass_wake, 0);
				stores_out();
				__builtin_amdgcn_s_sendmsg(1, KNOD_PERSIST_PASS_IRQ);
			}
		}
		SET64(&g, TX_FULL, GL64(&g, TX_FULL) + x.asked - x.given);
		SET64(&g, TX_PKTS, GL64(&g, TX_PKTS) + x.given);
		if (x.given) {
			pc = nic_tx_close(&g, pc, x.given);
			SET(&g, SQ_PC, pc);
		}
	}

	/* Every wave moves its consumer index; wave 0 gives the CQ and RQ
	 * entries back.
	 */
	SET(&g, CI, GL(&g, CI) + n);
	if (!g.wave) {
		gde_rq_release(&g);
		g.packets += n;
		SET64(&g, ROUNDS, GL64(&g, ROUNDS) + 1);
		gde_save(&g);
		/* Every wave read it at the top, before two barriers. */
		if (planned && !lane_id())
			g.meet->planned = 0;
	}
	gde_prof(g.entry->regress_dbg, GDE_PROF_END, t0);
#ifdef KNOD_IPSEC_PROF
	if (!lane_id())
		add((gptr)&g.entry->regress_dbg[GDE_PROF_END_CALLS], 1);
#endif
	return (v4u){ g.s, g.packets, g.packets >> 32, 0 };
}

/*
 * After gde_round_end(): the round's host frames the host left for the
 * pool - ESP, to seal where they are - out as jobs in the queue's table,
 * wave 0's to put out and wait on, and those that may go marked in LDS for
 * gde_host_tx(), which sees to the rest.  None while there is no pool: the
 * host sends no ESP then.
 */
v4u GDE_FN(gde_host_seal)(ctl_t ctl, uint32_t queue, uint32_t wave,
			  uint32_t s, uint32_t pk_lo, uint32_t pk_hi)
{
	struct gde g = { .s = s, .packets = (uint64_t)pk_hi << 32 | pk_lo };
	uint32_t n, lane = lane_id(), j, total;
	GLOBAL struct knod_persistent_gde_job *jb;
	uint64_t e = 0, x = 0, w = 0, esp, go, un;
	GLOBAL uint64_t *st;
	struct gde_htx h;
	GLOBAL uint8_t *fr;
	jobs_t jt;

	if (uniform32(wave))
		goto out;
	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_load(&g, ctl, uniform32(queue), 0);
	n = uniform32(g.meet->htx_n);
	if (!n)
		goto out;
	jt = (jobs_t)uniform64(get64(&g.entry->jobs));
	if (!jt)
		goto out;
	gde_htx_take(&g, &h, n);
	if (lane < n) {
		e = gde_htx_entry(&h, lane);
		x = gde_htx_entry2(&h, lane);
		w = gde_htx_entry4(&h, lane);
	}
	esp = ballot(lane < n && (e & KNOD_PERSIST_HTX_ESP));
	total = __builtin_popcountll(esp);
	if (!total)
		goto out;
	/* GSO segments the host left whole: each made in its pool page out
	 * of its packet, one at a time with the whole wave.
	 */
	un = ballot(((esp >> lane) & 1) && (e & KNOD_PERSIST_HTX_GSO) && w);
	while (un) {
		uint32_t l = __builtin_ctzll(un);
		uint64_t wl = uniform64(((uint64_t)__builtin_amdgcn_readlane(
						w >> 32, l) << 32) |
					__builtin_amdgcn_readlane(w, l));
		uint32_t xl = __builtin_amdgcn_readlane(x, l);
		uint32_t xh = __builtin_amdgcn_readlane(x >> 32, l);
		uint64_t xx = (uint64_t)xh << 32 | xl;

		un &= un - 1;
		gde_htx_unpack((GLOBAL uint8_t *)GL64(&g, RX_BASE) +
			       ((uint64_t)(h.pool + ((h.cc + l) & h.pmask)) <<
				GL(&g, PAGE_SHIFT)),
			       (GLOBAL const uint8_t *)
			       KNOD_PERSIST_HTX_FROM_ADDR(wl),
			       KNOD_PERSIST_HTX_FROM_HDR(wl),
			       KNOD_PERSIST_HTX_SEG(xx) *
			       KNOD_PERSIST_HTX_MSS(xx),
			       KNOD_PERSIST_HTX_LEN(
				       __builtin_amdgcn_readlane(e, l)));
	}
	j = rank(esp);
	if ((esp >> lane) & 1) {
		jb = &jt->job[j];
		fr = (GLOBAL uint8_t *)GL64(&g, RX_BASE) +
		     ((uint64_t)(h.pool + ((h.cc + lane) & h.pmask)) <<
		      GL(&g, PAGE_SHIFT));
		put64(&jb->src, (uint64_t)fr);
		put64(&jb->dst, x);
		put32(&jb->offlen, (uint32_t)e);
		put32(&jb->copy, e >> 32);
		put32(&jb->kind, KNOD_PERSIST_GDE_JOB_SEAL);
	}
	stores_out();
	/* The jobs, then done, out before the word that hands them out. */
	st = (GLOBAL uint64_t *)&jt->state;
	if (!lane) {
		store((gptr)&jt->done, 0);
		stores_out();
		__scoped_atomic_store_n(st,
			((__scoped_atomic_load_n(st, __ATOMIC_RELAXED,
						 __MEMORY_SCOPE_DEVICE) >> 32) +
			 1) << 32 | (uint64_t)total << 16,
			__ATOMIC_RELEASE, __MEMORY_SCOPE_DEVICE);
	}
	/* The pool's last ones. */
	if (!lane)
		while (load((gptr)&jt->done) < total)
			__builtin_amdgcn_s_sleep(4);
	__builtin_amdgcn_fence(__ATOMIC_ACQUIRE, "agent");
	go = ballot(((esp >> lane) & 1) && get32(&jt->job[j].meta));
	if (!lane) {
		__atomic_fetch_or(&g.meet->htx_ok[0], (uint32_t)go,
				  __ATOMIC_RELAXED);
		__atomic_fetch_or(&g.meet->htx_ok[1], (uint32_t)(go >> 32),
				  __ATOMIC_RELAXED);
	}
out:
	return (v4u){ g.s, g.packets, g.packets >> 32, 0 };
}

/*
 * The round's host frames, one at a time, whichever wave is free: copied to
 * their pool pages unless the kernel's SDMA put them there.  Whether each
 * may go, in LDS.  How many frames there are.
 */
static INLINE uint32_t gde_htx_work(struct gde *g)
{
	uint32_t n = uniform32(g->meet->htx_n), k;
	GLOBAL const uint8_t *src;
	struct gde_htx h;
	GLOBAL uint8_t *dst;
	uint64_t e;

	if (!n)
		return 0;
	gde_htx_take(g, &h, n);
	for (;;) {
		k = 0;
		if (!lane_id())
			k = __atomic_fetch_add(&g->meet->htx_next, 1,
					       __ATOMIC_RELAXED);
		k = __builtin_amdgcn_readfirstlane(k);
		if (k >= n)
			break;
		e = gde_htx_frame(g, &h, k, &src, &dst);
		/* gde_host_seal()'s, or none to send with no pool. */
		if (e & KNOD_PERSIST_HTX_ESP)
			continue;
		if (!(e & KNOD_PERSIST_HTX_INPLACE))
			gde_copy(dst, src, (KNOD_PERSIST_HTX_LEN(e) + 15) & ~15u);
		if (!lane_id())
			__atomic_fetch_or(&g->meet->htx_ok[k / 32], 1u << (k & 31),
					  __ATOMIC_RELAXED);
	}
	stores_out();
	return n;
}

/*
 * After gde_host_seal(), the rest of the host's frames, then wave 0 posts
 * every one that may go.  They hold no RQ entry, so their
 * WQEs say where the CQ stands.  A frame that could not be sealed is
 * skipped, its slot freed all the same.
 */
v4u GDE_FN(gde_host_tx)(ctl_t ctl, uint32_t queue, uint32_t wave,
			uint32_t s, uint32_t pk_lo, uint32_t pk_hi)
{
	struct gde g = { .s = s, .packets = (uint64_t)pk_hi << 32 | pk_lo };
	uint32_t n, len = 0, page, pc, sent;
	struct gde_htx h;
	uint64_t go;

	ctl = (ctl_t)uniform64((uint64_t)ctl);
	gde_load(&g, ctl, uniform32(queue), uniform32(wave));
	n = gde_htx_work(&g);
	if (!n)
		goto out;
	barrier();
	if (g.wave)
		goto out;

	gde_htx_take(&g, &h, n);
	go = (uint64_t)uniform32(g.meet->htx_ok[1]) << 32 |
	     uniform32(g.meet->htx_ok[0]);
	pc = GL(&g, SQ_PC);
	sent = __builtin_popcountll(go);
	if (lane_id() < n)
		len = KNOD_PERSIST_HTX_LEN(gde_htx_entry(&h, lane_id()));
	page = h.pool + ((h.cc + lane_id()) & h.pmask);
	if ((go >> lane_id()) & 1) {
		nic_tx_post(&g, pc + rank(go), page, 0, len,
			    rank(go) == sent - 1);
		put32(g.ring + KNOD_PERSIST_RING_RQPOS_OFF +
		      4 * ((pc + rank(go)) & GL(&g, SQ_MASK)), GL(&g, CI));
	}
	/* The slots are copied out before the host is told it has them. */
	stores_out();
	if (!lane_id()) {
		put32(h.ctl + KNOD_PERSIST_HTX_CC, h.cc + n);
		/* Read back with get32() next round: the same kind of
		 * access, so that round sees it.
		 */
		store((gptr)&g.entry->htx_cc, h.cc + n);
	}
	if (sent) {
		SET64(&g, TX_PKTS, GL64(&g, TX_PKTS) + sent);
		pc += sent;
		SET(&g, SQ_PC, pc);
		nic_tx_ring(&g, pc);
	}
	gde_save(&g);
out:
	return (v4u){ g.s, g.packets, g.packets >> 32, 0 };
}
#endif
