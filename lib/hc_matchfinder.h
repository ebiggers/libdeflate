/*
 * hc_matchfinder.h - Lempel-Ziv matchfinding with a hash table of linked lists
 *
 * Copyright 2016 Eric Biggers
 *
 * Permission is hereby granted, free of charge, to any person
 * obtaining a copy of this software and associated documentation
 * files (the "Software"), to deal in the Software without
 * restriction, including without limitation the rights to use,
 * copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following
 * conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
 * OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
 * HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * ---------------------------------------------------------------------------
 *
 *				   Algorithm
 *
 * This is a Hash Chains (hc) based matchfinder.
 *
 * The main data structure is a hash table where each hash bucket contains a
 * linked list (or "chain") of sequences whose first 4 bytes share the same hash
 * code.  Each sequence is identified by its starting position in the input
 * buffer.
 *
 * The algorithm processes the input buffer sequentially.  At each byte
 * position, the hash code of the first 4 bytes of the sequence beginning at
 * that position (the sequence being matched against) is computed.  This
 * identifies the hash bucket to use for that position.  Then, this hash
 * bucket's linked list is searched for matches.  Then, a new linked list node
 * is created to represent the current sequence and is prepended to the list.
 *
 * This algorithm has several useful properties:
 *
 * - It only finds true Lempel-Ziv matches; i.e., those where the matching
 *   sequence occurs prior to the sequence being matched against.
 *
 * - The sequences in each linked list are always sorted by decreasing starting
 *   position.  Therefore, the closest (smallest offset) matches are found
 *   first, which in many compression formats tend to be the cheapest to encode.
 *
 * - Although fast running time is not guaranteed due to the possibility of the
 *   lists getting very long, the worst degenerate behavior can be easily
 *   prevented by capping the number of nodes searched at each position.
 *
 * - If the compressor decides not to search for matches at a certain position,
 *   then that position can be quickly inserted without searching the list.
 *
 * - The algorithm is adaptable to sliding windows: just store the positions
 *   relative to a "base" value that is updated from time to time, and stop
 *   searching each list when the sequences get too far away.
 *
 * ----------------------------------------------------------------------------
 *
 *				 Optimizations
 *
 * The main hash table and chains handle length 4+ matches.  Length 3 matches
 * are handled by a separate hash table with no chains.  This works well for
 * typical "greedy" or "lazy"-style compressors, where length 3 matches are
 * often only helpful if they have small offsets.  Instead of searching a full
 * chain for length 3+ matches, the algorithm just checks for one close length 3
 * match, then focuses on finding length 4+ matches.
 *
 * The longest_match() and skip_bytes() functions are inlined into the
 * compressors that use them.  This isn't just about saving the overhead of a
 * function call.  These functions are intended to be called from the inner
 * loops of compressors, where giving the compiler more control over register
 * allocation is very helpful.  There is also significant benefit to be gained
 * from allowing the CPU to predict branches independently at each call site.
 * For example, "lazy"-style compressors can be written with two calls to
 * longest_match(), each of which starts with a different 'best_len' and
 * therefore has significantly different performance characteristics.
 *
 * Although any hash function can be used, a multiplicative hash is fast and
 * works well.
 *
 * On some processors, it is significantly faster to extend matches by whole
 * words (32 or 64 bits) instead of by individual bytes.  For this to be the
 * case, the processor must implement unaligned memory accesses efficiently and
 * must have either a fast "find first set bit" instruction or a fast "find last
 * set bit" instruction, depending on the processor's endianness.
 *
 * The code uses one loop for finding the first match and one loop for finding a
 * longer match.  Each of these loops is tuned for its respective task and in
 * combination are faster than a single generalized loop that handles both
 * tasks.
 *
 * The code also uses a tight inner loop that only compares the last and first
 * bytes of a potential match.  It is only when these bytes match that a full
 * match extension is attempted.
 *
 * Optionally, each linked list node can store not just the next node but the
 * next several nodes ("hops"); see 'next_tab'.  This makes walking the lists
 * much faster on modern CPUs, at the cost of more memory and slightly slower
 * insertion.  It's worthwhile for compressors that search deeply.
 *
 * ----------------------------------------------------------------------------
 */

#ifndef LIB_HC_MATCHFINDER_H
#define LIB_HC_MATCHFINDER_H

#include "matchfinder_common.h"

#define HC_MATCHFINDER_HASH3_ORDER	15
#define HC_MATCHFINDER_HASH4_ORDER	16

#define HC_MATCHFINDER_TOTAL_HASH_SIZE			\
	(((1UL << HC_MATCHFINDER_HASH3_ORDER) +		\
	  (1UL << HC_MATCHFINDER_HASH4_ORDER)) * sizeof(mf_pos_t))

/*
 * Type of a multi-hop link in 'next_tab'.  This is 'machine_word_t', annotated
 * with 'may_alias' because matchfinder_rebase() accesses it as 'mf_pos_t'.
 */
#if defined(__GNUC__) || __has_attribute(may_alias)
typedef machine_word_t __attribute__((may_alias)) hc_link_t;
#else
typedef machine_word_t hc_link_t;
#endif

/* The number of hops in a multi-hop link; see 'next_tab'.  */
#define HC_MATCHFINDER_HOPS_PER_WORD	\
	((int)(sizeof(hc_link_t) / sizeof(mf_pos_t)))

struct MATCHFINDER_ALIGNED hc_matchfinder  {

	/* The hash table for finding length 3 matches  */
	mf_pos_t hash3_tab[1UL << HC_MATCHFINDER_HASH3_ORDER];

	/* The hash table which contains the first nodes of the linked lists for
	 * finding length 4+ matches  */
	mf_pos_t hash4_tab[1UL << HC_MATCHFINDER_HASH4_ORDER];

	/*
	 * The "links" from each linked list node to the nodes that follow it.
	 * The link of the node for the sequence with position 'pos' is either
	 * 'single_hop[pos]' or 'multi_hop[pos]', depending on the 'multi_hop'
	 * parameter of the matchfinder functions.  'multi_hop' must be a
	 * compile-time constant, and it must be the same for all calls that use
	 * the same matchfinder.
	 *
	 * A single-hop link is just the next node.  A multi-hop link is the
	 * next HC_MATCHFINDER_HOPS_PER_WORD nodes, packed as 16-bit fields: the
	 * next node in bits 0-15, the node after that in bits 16-31, and so on.
	 *
	 * Multi-hop links make the linked lists faster to walk.  Walking a list
	 * is otherwise a chain of dependent memory loads, where each load's
	 * address comes from the previous load; and since the links don't fit
	 * in the L1 cache, each step can take the full latency of an L2 cache
	 * access.  With N hops per link, only one in every N steps needs to
	 * wait for a load.
	 *
	 * The extra hops are easy to maintain, as the lists are only ever
	 * modified by prepending a node: the new node's link is just the old
	 * first node, followed by the first N-1 hops of the old first node's
	 * link.  The visited nodes are exactly the same as with single-hop
	 * links, so the matches found are too.  However, inserting a node now
	 * requires loading the old first node's link, which makes insertion
	 * slower.  So multi-hop links are worthwhile only when searching
	 * deeply.
	 *
	 * Each hop is a 16-bit field, so either kind of link can be rebased
	 * together with the hash tables as an array of mf_pos_t.
	 *
	 * This must be the last member, so that the space for multi-hop links
	 * needn't be allocated when they aren't used; see
	 * hc_matchfinder_size().
	 */
	union {
		mf_pos_t single_hop[MATCHFINDER_WINDOW_SIZE];
		hc_link_t multi_hop[MATCHFINDER_WINDOW_SIZE];
	} next_tab;
};

/*
 * Return the number of bytes at the start of struct hc_matchfinder that are
 * used.  When multi-hop links aren't used, the rest needn't be allocated.
 */
static forceinline size_t
hc_matchfinder_size(bool multi_hop)
{
	return offsetof(struct hc_matchfinder, next_tab) +
	       MATCHFINDER_WINDOW_SIZE *
	       (multi_hop ? sizeof(hc_link_t) : sizeof(mf_pos_t));
}

/* Return the multi-hop link of the node with position @node.  */
static forceinline hc_link_t
hc_matchfinder_get_link(const struct hc_matchfinder *mf, mf_pos_t node)
{
	return mf->next_tab.multi_hop[node & (MATCHFINDER_WINDOW_SIZE - 1)];
}

/* Return the last node of the multi-hop link @link.  */
static forceinline mf_pos_t
hc_last_hop(hc_link_t link)
{
	return (mf_pos_t)(link >> (16 * (HC_MATCHFINDER_HOPS_PER_WORD - 1)));
}

/*
 * Prepend the node for the sequence with position @cur_pos to the linked list
 * whose first node is @old_first.  If @multi_hop, return the link of @old_first
 * (which is needed to build the new node's link anyway); otherwise return 0.
 */
static forceinline hc_link_t
hc_matchfinder_prepend(struct hc_matchfinder *mf, u32 cur_pos,
		       mf_pos_t old_first, bool multi_hop)
{
	hc_link_t old_first_link;

	if (!multi_hop) {
		mf->next_tab.single_hop[cur_pos] = old_first;
		return 0;
	}
	old_first_link = hc_matchfinder_get_link(mf, old_first);
	mf->next_tab.multi_hop[cur_pos] =
		(old_first_link << 16) | (u16)old_first;
	return old_first_link;
}

/* Prepare the matchfinder for a new input buffer.  */
static forceinline void
hc_matchfinder_init(struct hc_matchfinder *mf, bool multi_hop)
{
	STATIC_ASSERT(HC_MATCHFINDER_TOTAL_HASH_SIZE %
		      MATCHFINDER_SIZE_ALIGNMENT == 0);

	matchfinder_init((mf_pos_t *)mf, HC_MATCHFINDER_TOTAL_HASH_SIZE);

	/*
	 * With multi-hop links, the first node inserted will have the link of
	 * MATCHFINDER_INITVAL, i.e. of position 0, copied into its link.  The
	 * copied hops will never be visited, but make sure they're initialized
	 * anyway.  The rest of 'next_tab' needn't be initialized, since every
	 * other link that gets read is a link that was written.
	 */
	if (multi_hop)
		mf->next_tab.multi_hop[0] = (hc_link_t)0x0001000100010001 *
					    (u16)MATCHFINDER_INITVAL;
}

static forceinline void
hc_matchfinder_slide_window(struct hc_matchfinder *mf, bool multi_hop)
{
	STATIC_ASSERT(sizeof(mf->next_tab.single_hop) %
		      MATCHFINDER_SIZE_ALIGNMENT == 0);
	STATIC_ASSERT(sizeof(*mf) % MATCHFINDER_SIZE_ALIGNMENT == 0);

	/* Rebase the hash tables and the part of 'next_tab' that is used.  */
	matchfinder_rebase((mf_pos_t *)mf, hc_matchfinder_size(multi_hop));
}

/*
 * Find the longest match longer than 'best_len' bytes.
 *
 * @mf
 *	The matchfinder structure.
 * @in_base_p
 *	Location of a pointer which points to the place in the input data the
 *	matchfinder currently stores positions relative to.  This may be updated
 *	by this function.
 * @in_next
 *	Pointer to the next position in the input buffer, i.e. the sequence
 *	being matched against.
 * @best_len
 *	Require a match longer than this length.
 * @max_len
 *	The maximum permissible match length at this position.
 * @nice_len
 *	Stop searching if a match of at least this length is found.
 *	Must be <= @max_len.
 * @max_search_depth
 *	Limit on the number of potential matches to consider.  Must be >= 1.
 * @next_hashes
 *	The precomputed hash codes for the sequence beginning at @in_next.
 *	These will be used and then updated with the precomputed hashcodes for
 *	the sequence beginning at @in_next + 1.
 * @offset_ret
 *	If a match is found, its offset is returned in this location.
 * @multi_hop
 *	Whether to use multi-hop links; see 'next_tab'.
 *
 * Return the length of the match found, or 'best_len' if no match longer than
 * 'best_len' was found.
 */
static forceinline u32
hc_matchfinder_longest_match(struct hc_matchfinder * const mf,
			     const u8 ** const in_base_p,
			     const u8 * const in_next,
			     u32 best_len,
			     const u32 max_len,
			     const u32 nice_len,
			     const u32 max_search_depth,
			     u32 * const next_hashes,
			     u32 * const offset_ret,
			     const bool multi_hop)
{
	u32 depth_remaining = max_search_depth;
	const u8 *best_matchptr = in_next;
	mf_pos_t cur_node3, cur_node4;
	hc_link_t cur_link = 0; /* nodes after cur_node4 (if multi_hop) */
	hc_link_t next_link = 0; /* link of the last node in 'cur_link' */
	unsigned link_remaining = 0; /* number of nodes left in 'cur_link' */
	u32 hash3, hash4;
	u32 next_hashseq;
	u32 seq4;
	const u8 *matchptr;
	u32 len;
	u32 cur_pos = in_next - *in_base_p;
	const u8 *in_base;
	mf_pos_t cutoff;

	if (unlikely(cur_pos == MATCHFINDER_WINDOW_SIZE)) {
		hc_matchfinder_slide_window(mf, multi_hop);
		*in_base_p += MATCHFINDER_WINDOW_SIZE;
		cur_pos = 0;
	}

	in_base = *in_base_p;
	cutoff = cur_pos - MATCHFINDER_WINDOW_SIZE;

	if (unlikely(max_len < 5)) /* can we read 4 bytes from 'in_next + 1'? */
		goto out;

	/* Get the precomputed hash codes.  */
	hash3 = next_hashes[0];
	hash4 = next_hashes[1];

	/* From the hash buckets, get the first node of each linked list.  */
	cur_node3 = mf->hash3_tab[hash3];
	cur_node4 = mf->hash4_tab[hash4];

	/* Update for length 3 matches.  This replaces the singleton node in the
	 * 'hash3' bucket with the node for the current sequence.  */
	mf->hash3_tab[hash3] = cur_pos;

	/* Update for length 4 matches.  This prepends the node for the current
	 * sequence to the linked list in the 'hash4' bucket.  */
	mf->hash4_tab[hash4] = cur_pos;
	cur_link = hc_matchfinder_prepend(mf, cur_pos, cur_node4, multi_hop);

	/* Compute the next hash codes.  */
	next_hashseq = get_unaligned_le32(in_next + 1);
	next_hashes[0] = lz_hash(next_hashseq & 0xFFFFFF, HC_MATCHFINDER_HASH3_ORDER);
	next_hashes[1] = lz_hash(next_hashseq, HC_MATCHFINDER_HASH4_ORDER);
	prefetchw(&mf->hash3_tab[next_hashes[0]]);
	prefetchw(&mf->hash4_tab[next_hashes[1]]);

/*
 * Prepare to walk the linked list.  'cur_link' contains the nodes that follow
 * the first node.  Already start loading the link of the last of them, so that
 * it will hopefully be available by the time it's needed.
 */
#define HC_BEGIN_WALK()							\
	do {								\
		if (multi_hop) {					\
			link_remaining = HC_MATCHFINDER_HOPS_PER_WORD;	\
			next_link = hc_matchfinder_get_link(mf,		\
						hc_last_hop(cur_link));	\
		}							\
	} while (0)

/* Advance to the next node in the linked list.  */
#define HC_ADVANCE()							\
	do {								\
		if (!multi_hop) {					\
			cur_node4 = mf->next_tab.single_hop[cur_node4 &	\
					(MATCHFINDER_WINDOW_SIZE - 1)];	\
		} else {						\
			cur_node4 = (mf_pos_t)cur_link;			\
			if (--link_remaining != 0) {			\
				cur_link >>= 16;			\
			} else {					\
				/* cur_node4 is the last node of the	\
				 * old 'cur_link', so 'next_link' is	\
				 * its link.  Use it, and start loading	\
				 * the link of its last node.  */	\
				cur_link = next_link;			\
				link_remaining =			\
					HC_MATCHFINDER_HOPS_PER_WORD;	\
				next_link = hc_matchfinder_get_link(mf,	\
						hc_last_hop(cur_link));	\
			}						\
		}							\
	} while (0)

	if (best_len < 4) {  /* No match of length >= 4 found yet?  */

		/* Check for a length 3 match if needed.  */

		if (cur_node3 <= cutoff)
			goto out;

		seq4 = load_u32_unaligned(in_next);

		if (best_len < 3) {
			matchptr = &in_base[cur_node3];
			if (load_u24_unaligned(matchptr) == loaded_u32_to_u24(seq4)) {
				best_len = 3;
				best_matchptr = matchptr;
			}
		}

		/* Check for a length 4 match.  */

		if (cur_node4 <= cutoff)
			goto out;

		HC_BEGIN_WALK();
		for (;;) {
			/* No length 4 match found yet.  Check the first 4 bytes.  */
			matchptr = &in_base[cur_node4];

			if (load_u32_unaligned(matchptr) == seq4)
				break;

			/* The first 4 bytes did not match.  Keep trying.  */
			HC_ADVANCE();
			if (cur_node4 <= cutoff || !--depth_remaining)
				goto out;
		}

		/* Found a match of length >= 4.  Extend it to its full length.  */
		best_matchptr = matchptr;
		best_len = lz_extend(in_next, best_matchptr, 4, max_len);
		if (best_len >= nice_len)
			goto out;
		if (multi_hop)
			goto walk_rest;
		HC_ADVANCE();
		if (cur_node4 <= cutoff || !--depth_remaining)
			goto out;
	} else {
		if (cur_node4 <= cutoff || best_len >= nice_len)
			goto out;
		if (multi_hop) {
			/* 'cur_link' is a whole link; let the loop below
			 * start loading the link that follows it.  */
			next_link = cur_link;
			link_remaining = 0;
		}
	}

	/* Check for matches of length >= 5.  */

	if (multi_hop) {
		/*
		 * With multi-hop links, each link holds exactly
		 * HC_MATCHFINDER_HOPS_PER_WORD nodes, so the walk can be
		 * unrolled by link: no counting of the nodes left in the
		 * current link, and no conditional switching to the next one.
		 * The nodes visited and the checks made on them are exactly
		 * the same as in the generic loop below.
		 */
	#if UNALIGNED_ACCESS_IS_FAST
	#  define HC_IS_CANDIDATE()						\
		(load_u32_unaligned(matchptr + best_len - 3) ==		\
		 load_u32_unaligned(in_next + best_len - 3) &&		\
		 load_u32_unaligned(matchptr) == load_u32_unaligned(in_next))
	#  define HC_START_LEN	4
	#else
	#  define HC_IS_CANDIDATE()	(matchptr[best_len] == in_next[best_len])
	#  define HC_START_LEN	0
	#endif
	/* Try the node @node, which is known to be within the window.  */
	#define HC_TRY(node)							\
		do {								\
			matchptr = &in_base[(mf_pos_t)(node)];			\
			if (unlikely(HC_IS_CANDIDATE())) {			\
				len = lz_extend(in_next, matchptr,		\
						HC_START_LEN, max_len);		\
				if (len > best_len) {				\
					best_len = len;				\
					best_matchptr = matchptr;		\
					if (best_len >= nice_len)		\
						goto out;			\
				}						\
			}							\
		} while (0)
	/* Advance to the node @node, then try it.  */
	#define HC_STEP(node)							\
		do {								\
			if ((mf_pos_t)(node) <= cutoff || !--depth_remaining)	\
				goto out;					\
			HC_TRY(node);						\
		} while (0)

		HC_TRY(cur_node4);
	walk_rest:
		/* Visit the nodes left in 'cur_link', if any.  */
		while (link_remaining != 0) {
			mf_pos_t node = (mf_pos_t)cur_link;

			cur_link >>= 16;
			link_remaining--;
			HC_STEP(node);
		}
		/* Visit whole links.  'next_link' is the next one.  */
		for (;;) {
			hc_link_t link = next_link;

			next_link = hc_matchfinder_get_link(mf,
							    hc_last_hop(link));
			HC_STEP(link);
			link >>= 16;
			HC_STEP(link);
			if (HC_MATCHFINDER_HOPS_PER_WORD > 2) {
				link >>= 16;
				HC_STEP(link);
				link >>= 16;
				HC_STEP(link);
			}
		}
	#undef HC_STEP
	#undef HC_TRY
	#undef HC_START_LEN
	#undef HC_IS_CANDIDATE
	}

	for (;;) {
		for (;;) {
			matchptr = &in_base[cur_node4];

			/* Already found a length 4 match.  Try for a longer
			 * match; start by checking either the last 4 bytes and
			 * the first 4 bytes, or the last byte.  (The last byte,
			 * the one which would extend the match length by 1, is
			 * the most important.)  */
		#if UNALIGNED_ACCESS_IS_FAST
			if ((load_u32_unaligned(matchptr + best_len - 3) ==
			     load_u32_unaligned(in_next + best_len - 3)) &&
			    (load_u32_unaligned(matchptr) ==
			     load_u32_unaligned(in_next)))
		#else
			if (matchptr[best_len] == in_next[best_len])
		#endif
				break;

			/* Continue to the next node in the list.  */
			HC_ADVANCE();
			if (cur_node4 <= cutoff || !--depth_remaining)
				goto out;
		}

	#if UNALIGNED_ACCESS_IS_FAST
		len = 4;
	#else
		len = 0;
	#endif
		len = lz_extend(in_next, matchptr, len, max_len);
		if (len > best_len) {
			/* This is the new longest match.  */
			best_len = len;
			best_matchptr = matchptr;
			if (best_len >= nice_len)
				goto out;
		}

		/* Continue to the next node in the list.  */
		HC_ADVANCE();
		if (cur_node4 <= cutoff || !--depth_remaining)
			goto out;
	}
#undef HC_BEGIN_WALK
#undef HC_ADVANCE
out:
	*offset_ret = in_next - best_matchptr;
	return best_len;
}

/*
 * Advance the matchfinder, but don't search for matches.
 *
 * @mf
 *	The matchfinder structure.
 * @in_base_p
 *	Location of a pointer which points to the place in the input data the
 *	matchfinder currently stores positions relative to.  This may be updated
 *	by this function.
 * @in_next
 *	Pointer to the next position in the input buffer.
 * @in_end
 *	Pointer to the end of the input buffer.
 * @count
 *	The number of bytes to advance.  Must be > 0.
 * @next_hashes
 *	The precomputed hash codes for the sequence beginning at @in_next.
 *	These will be used and then updated with the precomputed hashcodes for
 *	the sequence beginning at @in_next + @count.
 * @multi_hop
 *	Whether to use multi-hop links; see 'next_tab'.
 */
static forceinline void
hc_matchfinder_skip_bytes(struct hc_matchfinder * const mf,
			  const u8 ** const in_base_p,
			  const u8 *in_next,
			  const u8 * const in_end,
			  const u32 count,
			  u32 * const next_hashes,
			  const bool multi_hop)
{
	u32 cur_pos;
	u32 hash3, hash4;
	u32 next_hashseq;
	u32 remaining = count;

	if (unlikely(count + 5 > in_end - in_next))
		return;

	cur_pos = in_next - *in_base_p;
	hash3 = next_hashes[0];
	hash4 = next_hashes[1];
	do {
		if (unlikely(cur_pos == MATCHFINDER_WINDOW_SIZE)) {
			hc_matchfinder_slide_window(mf, multi_hop);
			*in_base_p += MATCHFINDER_WINDOW_SIZE;
			cur_pos = 0;
		}
		mf->hash3_tab[hash3] = cur_pos;
		hc_matchfinder_prepend(mf, cur_pos, mf->hash4_tab[hash4],
				       multi_hop);
		mf->hash4_tab[hash4] = cur_pos;

		next_hashseq = get_unaligned_le32(++in_next);
		hash3 = lz_hash(next_hashseq & 0xFFFFFF, HC_MATCHFINDER_HASH3_ORDER);
		hash4 = lz_hash(next_hashseq, HC_MATCHFINDER_HASH4_ORDER);
		cur_pos++;
	} while (--remaining);

	prefetchw(&mf->hash3_tab[hash3]);
	prefetchw(&mf->hash4_tab[hash4]);
	next_hashes[0] = hash3;
	next_hashes[1] = hash4;
}

#endif /* LIB_HC_MATCHFINDER_H */
