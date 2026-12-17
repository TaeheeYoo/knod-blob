// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The gate an ordered program parks its lanes at, whatever the NIC: a routine
 * the program calls, not the engine.
 */
#include "gda.h"

/* A key's slot: keys come hashed or as a 16-bit flow, so mix them again and
 * take the top.
 */
static INLINE uint32_t slot(uint32_t key)
{
	return (key * 0x9e3779b1u) >> 24;
}

/*
 * Where an ordered program decides which lanes go on (KNOD_BLOB_GDA_GATE), in
 * every pass, for the lanes the pass ran.  A lane that took part - read what
 * the order is for, or is about to write it - goes on only once no earlier
 * packet still waiting may write a key it has, nor, on a key it may write
 * itself, has any earlier one still waiting.
 * Until here nothing a lane did is seen outside it, so a held one is run
 * again in the next pass, from where the program resumes it, and comes back
 * here with the keys it has then.  The earliest waiting packet always goes
 * on, so every pass lets one at least.
 *
 * A lane takes part that read what the order is for (KNOD_BLOB_RANK_REACHED)
 * or is at the gate or held across it (KNOD_BLOB_RANK_ACTIVE): one that went
 * round the first read may still touch it after.  Its keys are what the
 * program looked up on its way here, KNOD_BLOB_KEY_NONE where it did not,
 * and @writes the ones it may yet write, a bit each.  With none every packet
 * that takes part has the one key, written by a lane KNOD_BLOB_RANK_ACTIVE: a
 * queue's packets one at a time where one may write.
 */
uint32_t cfn_gda_gate(uint32_t lds, uint32_t wave, uint32_t flags,
		      uint32_t pass, uint32_t nkeys, uint32_t k0, uint32_t k1,
		      uint32_t k2, uint32_t k3, uint32_t k4, uint32_t k5,
		      uint32_t k6, uint32_t k7, uint32_t writes)
{
	LDS struct gda_meet *meet = meet_at(lds);
	uint32_t p = uniform32(pass) & 1, n = uniform32(nkeys), j, h;
	uint32_t me = (uniform32(meet->epoch) - uniform32(pass)) << 8 |
		      (64 * uniform32(wave) + lane_id());
	uint32_t keys[KNOD_BLOB_GATE_KEYS] = { k0, k1, k2, k3, k4, k5, k6, k7 };
	int part = (flags & KNOD_BLOB_RANK_MASK) == uniform32(pass) &&
		   (flags & (KNOD_BLOB_RANK_REACHED | KNOD_BLOB_RANK_ACTIVE));
	int act = part && (flags & KNOD_BLOB_RANK_ACTIVE);
	uint64_t acts, helds;
	int held = 0, w;

	if (n) {
		writes &= (1u << n) - 1;
		act = part && writes;
	} else {
		keys[0] = 0;
		writes = act;
		n = 1;
	}
	/* The next pass's counts, which nobody reads until it. */
	order_clear(meet, p ^ 1);

#pragma clang loop unroll(full)
	for (j = 0; j < KNOD_BLOB_GATE_KEYS; j++) {
		if (j >= n || !part || keys[j] == KNOD_BLOB_KEY_NONE)
			continue;
		h = slot(keys[j]);
		__scoped_atomic_fetch_min(&meet->any[h], me,
					  __ATOMIC_RELAXED,
					  __MEMORY_SCOPE_WRKGRP);
		if ((writes >> j) & 1)
			__scoped_atomic_fetch_min(&meet->wr[h], me,
						  __ATOMIC_RELAXED,
						  __MEMORY_SCOPE_WRKGRP);
	}
	acts = ballot(act);
	if (!lane_id() && acts)
		__scoped_atomic_fetch_add(&meet->nact[p],
					  __builtin_popcountll(acts),
					  __ATOMIC_RELAXED,
					  __MEMORY_SCOPE_WRKGRP);
	barrier();

	/* Nobody about to write, nobody waits; nor past the last pass a
	 * round can need.
	 */
	if (!uniform32(meet->nact[p]) ||
	    uniform32(pass) >= KNOD_PERSIST_GDA_WAVES_MAX * 64 - 1)
		return 0;

#pragma clang loop unroll(full)
	for (j = 0; j < KNOD_BLOB_GATE_KEYS; j++) {
		if (j >= n || !part || keys[j] == KNOD_BLOB_KEY_NONE)
			continue;
		h = slot(keys[j]);
		w = (writes >> j) & 1;
		held |= meet->wr[h] < me || (w && meet->any[h] < me);
	}
	held = held && part;
	helds = ballot(held);
	if (!lane_id() && helds)
		__scoped_atomic_fetch_add(&meet->nparked[p],
					  __builtin_popcountll(helds),
					  __ATOMIC_RELAXED,
					  __MEMORY_SCOPE_WRKGRP);
	return held;
}
