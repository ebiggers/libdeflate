/*
 * decompress_template.h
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
 */

/*
 * This is the actual DEFLATE decompression routine, lifted out of
 * deflate_decompress.c so that it can be compiled multiple times with different
 * target instruction sets.  The decode table building functions are included
 * here too, since they also benefit slightly from some of these instructions
 * (e.g. shlx, shrx, and lzcnt on x86).
 */

#ifndef ATTRIBUTES
#  define ATTRIBUTES
#endif
/*
 * EXTRACT_VARBITS(word, count) extracts the low 'count' bits of 'word' as a
 * u32, where 0 <= count < 32.
 *
 * EXTRACT_VARBITS8(word, count) extracts the low '(u8)count' bits of 'word' as
 * a u32, where (u8)count < 32 (i.e. bits 7-5 of 'count' must be 0, while bits
 * 8+ are ignored).  Note: the x86 BMI2 override uses bzhi, which reads bits 7-0
 * of 'count', whereas the generic fallback masks 'count' by 0x1F so the shift
 * count is provably in 0..31 without an explicit mask instruction.
 */
#ifndef EXTRACT_VARBITS
#  define EXTRACT_VARBITS(word, count)	((u32)(word) & (((u32)1 << (count)) - 1))
#endif
#ifndef EXTRACT_VARBITS8
#  define EXTRACT_VARBITS8(word, count)	((u32)(word) & (((u32)1 << ((count) & 0x1F)) - 1))
#endif

/*
 * Add all compound entries that fit for the first time at this table
 * size.  Both codewords are shorter than total_cw_len, so we already
 * recorded them when building the offset table or a smaller litlen table.
 */
static NOINLINE ATTRIBUTES void
ADD_SUFFIX(fill_compound_litlen_entries)(
		u8 * restrict totals,
		struct litlen_step * restrict steps,
		const u32 * restrict short_lits,
		const struct litlen_compound_syms * restrict cs,
		const struct offset_short_syms * restrict offset_syms,
		unsigned total_cw_len)
{
	const unsigned min_lit_cw_len = cs->min_lit_cw_len;
	unsigned len1;

	STATIC_ASSERT(ARRAY_LEN(cs->lit_start) == SHORT_LIT_MAX_CW_LEN + 1);
	STATIC_ASSERT(ARRAY_LEN(cs->lit_end) == SHORT_LIT_MAX_CW_LEN + 1);
	ASSERT(min_lit_cw_len >= 1 && total_cw_len <= LITLEN_TABLEBITS);

	/*
	 * Generate 2-literal entries for all (len1, len2) summing to
	 * 'total_cw_len'.  Loop over the 2nd literal on the outside so that
	 * 'cw2 << len1' and the high byte of 'low' are hoisted out of the inner
	 * loop over the 1st literal.
	 */
	if (total_cw_len >= 2 * min_lit_cw_len) {
		ASSERT(short_lits != NULL);
		for (len1 = min_lit_cw_len;
		     len1 <= total_cw_len - min_lit_cw_len; len1++) {
			unsigned len2 = total_cw_len - len1;
			unsigned s1 = cs->lit_start[len1];
			unsigned e1 = cs->lit_end[len1];
			unsigned i2, e2 = cs->lit_end[len2];

			if (s1 >= e1)
				continue;
			for (i2 = cs->lit_start[len2]; i2 < e2; i2++) {
				u32 lit2 = short_lits[i2];
				unsigned base_idx =
					(lit2 & SHORT_LIT_CODEWORD_MASK) <<
					len1;
				u16 low_hi = (u16)((lit2 >> 16) << 8);
				unsigned i1;

				for (i1 = s1; i1 < e1; i1++) {
					u32 lit1 = short_lits[i1];
					unsigned at = base_idx |
						(lit1 &
						 SHORT_LIT_CODEWORD_MASK);

					totals[at] = (u8)total_cw_len;
					store_litlen_step(&steps[at],
						low_hi | (u16)(lit1 >> 16),
						LITERAL_DUMMY_OFFSET,
						LITERAL_SHIFT,
						2, 0, 2);
				}
			}
		}
	}

	/*
	 * Pair each short length with all eligible offset codewords that
	 * bring the prefix to exactly total_cw_len bits.
	 */
	if (offset_syms != NULL && total_cw_len >= cs->min_match_bits) {
		unsigned r;

		ASSERT(cs->min_match_bits >= 2);

		for (r = 0; r < cs->num_lengths; r++) {
			unsigned length_bits = cs->lengths[r].bits;
			unsigned rest, s, i;
			u16 length_word;
			u8 match_len;

			if (length_bits >= total_cw_len)
				continue;
			rest = total_cw_len - length_bits;
			ASSERT(rest < LITLEN_TABLEBITS);
			s = offset_syms->start[rest];
			i = offset_syms->end[rest];
			if (i <= s)
				continue;
			length_word = cs->lengths[r].word;
			match_len = cs->lengths[r].bytes;
			do {
				u32 off_res = offset_decode_results[
					offset_syms->sym[--i]];
				u32 off_base = off_res >> 16;
				u32 off_extra;
				unsigned at;

				STATIC_ASSERT(
					DEFLATE_MAX_EXTRA_OFFSET_BITS <= 16);
				ASSERT(off_base >= WHOLE_MATCH_MIN_DIST);
				off_extra = off_res & 0xFF;
				at = length_word |
				     ((unsigned)offset_syms->cw[i] <<
				      length_bits);
				ASSERT(at < (1U << total_cw_len));
				totals[at] = (u8)(total_cw_len + off_extra);
				store_litlen_step(&steps[at],
					(u16)EXTRACT_VARBITS8(0xFFFF, off_res),
					(u16)off_base,
					(u8)total_cw_len,
					0, 0, match_len);
			} while (i > s);
		}
	}
}

/*
 * Count and sort symbols by increasing codeword length, then symbol value
 * (equivalently, lexicographic codeword order for a canonical Huffman code).
 * Writes per-length counts to @len_counts, updates *@max_len to the actual
 * longest codeword length used, and returns the codespace used out of
 * 2^(*@max_len).  For an empty code, set the maximum length to 1 to simplify
 * handling incomplete codes.
 */
static forceinline ATTRIBUTES u32
ADD_SUFFIX(sort_symbols)(const u8 * restrict lens, unsigned num_syms,
			 unsigned *max_len, u16 * restrict len_counts,
			 u16 * restrict sorted_syms)
{
	union {
		u16 c[4];
		u64 w;
	} part_counts[DEFLATE_MAX_CODEWORD_LEN + 1];
	const unsigned part_len = num_syms / 4;
	unsigned max_codeword_len = *max_len;
	unsigned sym, len, count;
	u32 codespace_used;

	/*
	 * Count how many codewords have each length, including 0.
	 *
	 * Consecutive symbols often have the same length, which would make a
	 * simple counting loop a long chain of dependent increments of the same
	 * counter.  To avoid that, split the symbols into 4 contiguous parts
	 * (the last one also gets any remainder), and count the parts
	 * separately in an interleaved way.
	 */
	memset(part_counts, 0, sizeof(part_counts));
	for (sym = 0; sym < part_len; sym++) {
		part_counts[lens[0 * part_len + sym]].c[0]++;
		part_counts[lens[1 * part_len + sym]].c[1]++;
		part_counts[lens[2 * part_len + sym]].c[2]++;
		part_counts[lens[3 * part_len + sym]].c[3]++;
	}
	for (sym = 4 * part_len; sym < num_syms; sym++)
		part_counts[lens[sym]].c[3]++;

	/* Determine the actual maximum codeword length that was used. */
	while (max_codeword_len > 1 && part_counts[max_codeword_len].w == 0)
		max_codeword_len--;

	/*
	 * Make part_counts[] cumulative, in preparation for symbol sorting
	 * (again using 4-way interleaving for performance).
	 *
	 * While doing so, also compute len_counts[] and codespace_used.
	 *
	 * Statically assert that codespace_used cannot overflow.
	 */
	STATIC_ASSERT(sizeof(codespace_used) == 4);
	STATIC_ASSERT(UINT32_MAX / (1U << (DEFLATE_MAX_CODEWORD_LEN - 1)) >=
		      DEFLATE_MAX_NUM_SYMS);
	codespace_used = 0;
	{
		unsigned a = part_counts[0].c[0];
		unsigned b = part_counts[0].c[1];
		unsigned c = part_counts[0].c[2];
		unsigned d = part_counts[0].c[3];

		part_counts[0].c[0] = 0;
		part_counts[0].c[1] = a;
		part_counts[0].c[2] = a + b;
		part_counts[0].c[3] = a + b + c;
		len_counts[0] = a + b + c + d;
		count = len_counts[0];
	}
	for (len = 1; len <= max_codeword_len; len++) {
		unsigned a = part_counts[len].c[0];
		unsigned b = part_counts[len].c[1];
		unsigned c = part_counts[len].c[2];
		unsigned d = part_counts[len].c[3];

		part_counts[len].c[0] = count;
		part_counts[len].c[1] = count + a;
		part_counts[len].c[2] = count + a + b;
		part_counts[len].c[3] = count + a + b + c;
		len_counts[len] = a + b + c + d;
		count += len_counts[len];
		codespace_used = (codespace_used << 1) + len_counts[len];
	}

	/*
	 * Sort the symbols primarily by increasing codeword length and
	 * secondarily by increasing symbol value; or equivalently by their
	 * codewords in lexicographic order, since a canonical code is assumed.
	 */
	for (sym = 0; sym < part_len; sym++) {
		sorted_syms[part_counts[lens[0 * part_len + sym]].c[0]++] =
			0 * part_len + sym;
		sorted_syms[part_counts[lens[1 * part_len + sym]].c[1]++] =
			1 * part_len + sym;
		sorted_syms[part_counts[lens[2 * part_len + sym]].c[2]++] =
			2 * part_len + sym;
		sorted_syms[part_counts[lens[3 * part_len + sym]].c[3]++] =
			3 * part_len + sym;
	}
	for (sym = 4 * part_len; sym < num_syms; sym++)
		sorted_syms[part_counts[lens[sym]].c[3]++] = sym;

	*max_len = max_codeword_len;
	return codespace_used;
}

/*
 * Validate an incomplete Huffman code (codespace_used < 2^max_codeword_len)
 * and select the single symbol to replicate across the decode table.
 *
 * The DEFLATE RFC explicitly allows the offset code to be incomplete in two
 * cases: a code containing just 1 codeword, if that codeword has length 1; and
 * a code containing no codewords.  Note: the list of offset codeword lengths is
 * always nonempty, but lengths of 0 don't count as codewords.
 *
 * The RFC doesn't say whether the same cases are allowed for the litlen and pre
 * codes.  It's actually impossible for no symbols to be used from these codes;
 * however, it's technically possible for only one symbol to be used.  zlib
 * allows 1 codeword for the litlen code, but not the precode.  The RFC also
 * doesn't say whether, when there is 1 codeword, that codeword is '0' or '1'.
 * zlib uses '0'.
 *
 * We accept what zlib accepts, plus a bit more.  First, we don't treat the
 * precode more strictly than the litlen and offset codes.  There's no
 * convincing reason to add a special case for the precode here.
 *
 * Second, we just map each allowed incomplete code to a complete code with only
 * real symbols.  To do this, we choose a symbol, either the used symbol (for
 * codes with 1 codeword) or an arbitrary symbol (for empty codes), and give it
 * both codewords '0' and '1'.  zlib instead uses a special ERROR symbol in the
 * part of the codespace the code doesn't use.  However, having an ERROR symbol
 * reduces the performance of the Huffman decoder, for no real benefit.  Our
 * approach also avoids having to decide whether '0' or '1' is correct.
 *
 * Like zlib, we still reject all incomplete codes that contain more than 1
 * codeword or a codeword length greater than 1.
 */
static forceinline ATTRIBUTES bool
ADD_SUFFIX(resolve_incomplete_code)(u32 codespace_used,
				    unsigned max_codeword_len,
				    const u16 *sorted_syms,
				    unsigned *sym_ret)
{
	if (codespace_used == 0) {
		*sym_ret = 0; /* arbitrary */
	} else {
		/*
		 * max_codeword_len is the longest length used, and an
		 * incomplete code whose codewords all have length 1 has
		 * exactly 1 codeword.
		 */
		if (max_codeword_len != 1)
			return false;
		*sym_ret = sorted_syms[0];
	}
	ASSERT(max_codeword_len == 1);
	return true;
}

/*
 * Advance to the lexicographically next codeword in a canonical Huffman code
 * (stored bit-reversed).  @mask must be '(1U << len) - 1', and @codeword must
 * not equal @mask.
 *
 * Normally the codeword must be incremented and then 0's appended to match the
 * next codeword's length.  Since the codeword is bit-reversed, appending 0's is
 * a no-op, while incrementing finds the highest-order 0 bit in the codeword,
 * sets it, and clears all higher-order 1 bits.  Flip the bits with @mask so
 * bsr32() finds that highest-order 0 bit.
 */
static forceinline ATTRIBUTES unsigned
ADD_SUFFIX(next_codeword)(unsigned codeword, unsigned mask)
{
	unsigned bit = 1U << bsr32(codeword ^ mask);

	return (codeword & (bit - 1)) | bit;
}

/*
 * Compute the log2 size of a subtable starting at a codeword of length @len
 * (> @table_bits) with @count remaining codewords of that length.  If fewer
 * than 2^(len - table_bits) codewords remain, pull in longer codewords until
 * the subtable is completely filled (always possible for a complete code).
 */
static forceinline ATTRIBUTES unsigned
ADD_SUFFIX(compute_subtable_bits)(unsigned table_bits, unsigned len,
				  unsigned count, const u16 len_counts[])
{
	unsigned subtable_bits = len - table_bits;
	u32 codespace_used = count;

	while (codespace_used < (1U << subtable_bits)) {
		subtable_bits++;
		codespace_used = (codespace_used << 1) +
				 len_counts[table_bits + subtable_bits];
	}
	return subtable_bits;
}

/* Record an offset only if any length could use it in a whole match. */
static forceinline ATTRIBUTES void
ADD_SUFFIX(record_offset)(struct offset_short_syms *offsets, unsigned *count,
			  unsigned sym, u32 off_base, unsigned len,
			  unsigned codeword)
{
	unsigned i;

	if (offsets == NULL || len >= LITLEN_TABLEBITS ||
	    off_base < WHOLE_MATCH_MIN_DIST)
		return;
	i = (*count)++;
	ASSERT(i < DEFLATE_NUM_OFFSET_SYMS);
	offsets->sym[i] = (u8)sym;
	offsets->cw[i] = (u16)codeword;
	offsets->len_mask |= 1U << len;
}

/*
 * Build a u32 decode table for the precode or offset Huffman code, indexed by
 * bit-reversed codewords (LSB first).
 *
 * @lens may alias @decode_table, since nothing is written to @decode_table
 * until all @lens have been consumed.  All lengths are assumed to be <=
 * @max_codeword_len but are otherwise untrusted; returns %false if they do not
 * form a valid Huffman code.
 *
 * If @offset_syms is provided, also collect the short offset codewords
 * that can be used in whole matches, including ones from subtables.
 */
static ATTRIBUTES bool
ADD_SUFFIX(build_decode_table)(u32 decode_table[],
			       const u8 lens[],
			       const unsigned num_syms,
			       const u32 decode_results[],
			       unsigned table_bits,
			       unsigned max_codeword_len,
			       u16 *sorted_syms,
			       struct offset_short_syms *offset_syms)
{
	/* Initialized only to avoid a gcc -Wmaybe-uninitialized warning */
	u16 len_counts[DEFLATE_MAX_CODEWORD_LEN + 1] = { 0 };
	unsigned sym;		/* current symbol */
	unsigned codeword;	/* current codeword, bit-reversed */
	unsigned len;		/* current codeword length in bits */
	unsigned count;		/* num codewords remaining with this length */
	u32 codespace_used;	/* codespace used out of '2^max_codeword_len' */
	unsigned cur_table_end; /* end index of current table */
	unsigned subtable_prefix; /* codeword prefix of current subtable */
	unsigned subtable_start;  /* start index of current subtable */
	unsigned subtable_bits;   /* log2 of current subtable length */
	unsigned num_short_offs = 0;

	if (offset_syms != NULL) {
		ASSERT(decode_results == offset_decode_results);
		/*
		 * Initialize empty so that an incomplete offset code (0 or 1
		 * symbol, which returns early below) simply produces no
		 * whole-match entries and decodes via offset_decode_table.
		 */
		memset(offset_syms->start, 0, sizeof(offset_syms->start));
		memset(offset_syms->end, 0, sizeof(offset_syms->end));
		offset_syms->len_mask = 0;
	}

	codespace_used = ADD_SUFFIX(sort_symbols)(lens, num_syms,
						 &max_codeword_len, len_counts,
						 sorted_syms);
	sorted_syms += len_counts[0]; /* Skip unused symbols */

	/* lens[] is done being used, so we can write to decode_table[] now. */

	/*
	 * Check whether the lengths form a complete code (exactly fills the
	 * codespace), an incomplete code (doesn't fill the codespace), or an
	 * overfull code (overflows the codespace).  A codeword of length 'n'
	 * uses proportion '1/(2^n)' of the codespace.  An overfull code is
	 * nonsensical, so is considered invalid.  An incomplete code is
	 * considered valid only in two specific cases; see below.
	 */

	/* overfull code? */
	if (unlikely(codespace_used > (1U << max_codeword_len)))
		return false;

	/* incomplete code? */
	if (unlikely(codespace_used < (1U << max_codeword_len))) {
		u32 entry;
		unsigned i;

		if (!ADD_SUFFIX(resolve_incomplete_code)(codespace_used,
							 max_codeword_len,
							 sorted_syms, &sym))
			return false;
		entry = make_decode_table_entry(decode_results, sym, 1);
		for (i = 0; i < (1U << table_bits); i++)
			decode_table[i] = entry;
		return true;
	}

	/*
	 * The lengths form a complete code.  Now, enumerate the codewords in
	 * lexicographic order and fill the decode table entries for each one.
	 *
	 * First, process all codewords with len <= table_bits.  Each one gets
	 * '2^(table_bits-len)' direct entries in the table.
	 *
	 * Since DEFLATE uses bit-reversed codewords, these entries aren't
	 * consecutive but rather are spaced '2^len' entries apart.  This makes
	 * filling them naively somewhat awkward and inefficient, since strided
	 * stores are less cache-friendly and preclude the use of word or
	 * vector-at-a-time stores to fill multiple entries per instruction.
	 *
	 * To optimize this, we incrementally double the table size.  When
	 * processing codewords with length 'len', the table is treated as
	 * having only '2^len' entries, so each codeword uses just one entry.
	 * Then, each time 'len' is incremented, the table size is doubled and
	 * the first half is copied to the second half.  This significantly
	 * improves performance over naively doing strided stores.
	 *
	 * Note that some entries copied for each table doubling may not have
	 * been initialized yet, but it doesn't matter since they're guaranteed
	 * to be initialized later (because the Huffman code is complete).
	 */
	codeword = 0;
	len = 1;
	while ((count = len_counts[len]) == 0)
		len++;
	cur_table_end = 1U << len;
	while (len <= table_bits) {
		if (offset_syms != NULL && len < LITLEN_TABLEBITS)
			offset_syms->start[len] = (u8)num_short_offs;

		/* Process all 'count' codewords with length 'len' bits. */
		do {
			u32 entry;

			sym = *sorted_syms++;
			entry = make_decode_table_entry(decode_results,
							sym, len);
			decode_table[codeword] = entry;
			ADD_SUFFIX(record_offset)(offset_syms, &num_short_offs,
						  sym, entry >> 16, len,
						  codeword);

			if (codeword == cur_table_end - 1) {
				if (offset_syms != NULL &&
				    len < LITLEN_TABLEBITS)
					offset_syms->end[len] =
						(u8)num_short_offs;
				for (; len < table_bits; len++) {
					memcpy(&decode_table[cur_table_end],
					       decode_table,
					       cur_table_end *
						sizeof(decode_table[0]));
					cur_table_end <<= 1;
				}
				return true;
			}
			codeword = ADD_SUFFIX(next_codeword)(codeword,
							     cur_table_end - 1);
		} while (--count);

		if (offset_syms != NULL && len < LITLEN_TABLEBITS)
			offset_syms->end[len] = (u8)num_short_offs;

		for (;;) {
			if (++len <= table_bits) {
				memcpy(&decode_table[cur_table_end],
				       decode_table,
				       cur_table_end * sizeof(decode_table[0]));
				cur_table_end <<= 1;
			}
			count = len_counts[len];
			if (count != 0)
				break;
		}
	}

	/*
	 * Process codewords with len > table_bits.  These require subtables.
	 *
	 * Continue capturing offset_syms while len < LITLEN_TABLEBITS: since
	 * OFFSET_TABLEBITS (8) < LITLEN_TABLEBITS (11 or 12), 9..11-bit offset
	 * codewords live in offset subtables yet can still pair with 1..3-bit
	 * lengths into single-lookup whole-match entries in the litlen
	 * main table.
	 */
	cur_table_end = 1U << table_bits;
	subtable_prefix = ~0U;
	subtable_start = 0;
	if (offset_syms != NULL && len < LITLEN_TABLEBITS)
		offset_syms->start[len] = (u8)num_short_offs;
	for (;;) {
		u32 entry;
		unsigned i;
		unsigned stride;

		/*
		 * Start a new subtable if the first 'table_bits' bits of the
		 * codeword don't match the prefix of the current subtable.
		 */
		if ((codeword & ((1U << table_bits) - 1)) != subtable_prefix) {
			subtable_prefix = (codeword & ((1U << table_bits) - 1));
			subtable_start = cur_table_end;
			subtable_bits = ADD_SUFFIX(compute_subtable_bits)(
						table_bits, len, count,
						len_counts);
			cur_table_end = subtable_start + (1U << subtable_bits);

			/*
			 * Create the entry that points from the main table to
			 * the subtable.
			 */
			decode_table[subtable_prefix] =
				((u32)subtable_start << 16) |
				HUFFDEC_EXCEPTIONAL |
				HUFFDEC_SUBTABLE_POINTER |
				(subtable_bits << 8) | table_bits;
		}

		/* Fill the subtable entries for the current codeword. */
		sym = *sorted_syms++;
		entry = make_decode_table_entry(decode_results, sym,
						len - table_bits);
		ADD_SUFFIX(record_offset)(offset_syms, &num_short_offs,
					  sym, entry >> 16, len, codeword);
		i = subtable_start + (codeword >> table_bits);
		stride = 1U << (len - table_bits);
		do {
			decode_table[i] = entry;
			i += stride;
		} while (i < cur_table_end);

		/* Advance to the next codeword. */
		if (codeword == (1U << len) - 1) {
			if (offset_syms != NULL && len < LITLEN_TABLEBITS)
				offset_syms->end[len] = (u8)num_short_offs;
			return true;
		}
		codeword = ADD_SUFFIX(next_codeword)(codeword,
						     (1U << len) - 1);
		count--;
		if (count == 0) {
			if (offset_syms != NULL && len < LITLEN_TABLEBITS)
				offset_syms->end[len] = (u8)num_short_offs;
			do {
				count = len_counts[++len];
			} while (count == 0);
			if (offset_syms != NULL && len < LITLEN_TABLEBITS)
				offset_syms->start[len] = (u8)num_short_offs;
		}
	}
}

/*
 * Build a single-symbol SoA main-table entry (literal, EOB, or split length).
 * Compound entries (2-literal pairs and whole matches) are overlaid later by
 * fill_compound_litlen_entries() during incremental table doubling.
 */
static forceinline ATTRIBUTES void
ADD_SUFFIX(make_litlen_main_entry)(unsigned sym, unsigned len,
				   u8 *total_ret, struct litlen_step *step_ret)
{
	if (sym < DEFLATE_NUM_LITERALS) {
		*total_ret = (u8)len;
		store_litlen_step(step_ret, (u16)sym, LITERAL_DUMMY_OFFSET,
				  LITERAL_SHIFT, 1, 0, 1);
	} else if (sym == DEFLATE_END_OF_BLOCK) {
		*total_ret = LITLEN_TOTAL_EXCEPTIONAL;
		store_litlen_step(step_ret, 0, 0, (u8)len, 0, 0, 0);
	} else {
		u32 res = litlen_decode_results[sym];
		u32 base = res >> 16;
		u32 extra = res & 0xFF;

		STATIC_ASSERT(DEFLATE_MAX_EXTRA_LENGTH_BITS <= 16);
		*total_ret = (u8)(LITLEN_TOTAL_EXCEPTIONAL + len + extra);
		store_litlen_step(step_ret,
				  (u16)EXTRACT_VARBITS8(0xFFFF, res),
				  (u16)base, (u8)len, 0, 0, 0);
	}
}

/* Build the decode table for the precode.  */
static NOINLINE ATTRIBUTES bool
ADD_SUFFIX(build_precode_decode_table)(struct libdeflate_decompressor *d)
{
	/* When you change TABLEBITS, you must change ENOUGH, and vice versa! */
	STATIC_ASSERT(PRECODE_TABLEBITS == 7 && PRECODE_ENOUGH == 128);

	STATIC_ASSERT(ARRAY_LEN(precode_decode_results) ==
		      DEFLATE_NUM_PRECODE_SYMS);
	STATIC_ASSERT(DEFLATE_MAX_PRE_CODEWORD_LEN < BITBUF_NBITS);

	return ADD_SUFFIX(build_decode_table)(d->u.l.precode_decode_table,
					      d->u.precode_lens,
					      DEFLATE_NUM_PRECODE_SYMS,
					      precode_decode_results,
					      PRECODE_TABLEBITS,
					      DEFLATE_MAX_PRE_CODEWORD_LEN,
					      d->sorted_syms,
					      NULL);
}

/*
 * Bit n of each mask represents a codeword of n bits, including any
 * extra length bits.  Find the longest pair that fits the main table.
 */
static forceinline ATTRIBUTES unsigned
ADD_SUFFIX(longest_pair)(u32 first, u32 second, unsigned table_bits)
{
	unsigned longest = 0;

	while (first) {
		unsigned len = bsf32(first);
		u32 partners = second & BITMASK(table_bits - len + 1);

		if (!partners)
			break;
		longest = MAX(longest, len + bsr32(partners));
		first &= first - 1;
	}
	return longest;
}

/* Expand extra length bits now so the fastloop only needs offset bits. */
static forceinline ATTRIBUTES void
ADD_SUFFIX(record_short_lengths)(struct litlen_compound_syms *cs,
				 unsigned sym, unsigned len, unsigned codeword,
				 unsigned max_length_bits)
{
	u32 result = litlen_decode_results[sym];
	unsigned base = result >> 16;
	unsigned extra_bits = result & 0xFF;
	unsigned extra;

	if (base > WHOLE_MATCH_MAX_LEN || len + extra_bits > max_length_bits)
		return;
	for (extra = 0; extra < (1U << extra_bits); extra++) {
		struct short_match_length *ml;

		if (base + extra > WHOLE_MATCH_MAX_LEN)
			break;
		ASSERT(cs->num_lengths < MAX_SHORT_LENGTHS);
		ml = &cs->lengths[cs->num_lengths++];
		ml->word = (u16)(codeword | (extra << len));
		ml->bits = (u8)(len + extra_bits);
		ml->bytes = (u8)(base + extra);
	}
}

/*
 * Build the SoA decode table (d->u.fast.{totals, steps, subtables}) for the
 * literal/length code.
 *
 * The overall flow mirrors build_decode_table() -- sorting symbols, validating
 * codespace, filling the main table by incremental doubling, and building
 * subtables -- and reuses the same forceinline helpers (sort_symbols(),
 * resolve_incomplete_code(), next_codeword(), compute_subtable_bits()).  It is
 * kept separate because the litlen table uses the SoA totals[]/steps[] layout,
 * dynamic table_bits, and compound 2-literal and whole-match entries.
 *
 * As in build_decode_table(), double the main table one bit at a time.
 * When the table has 2^L entries, add all compound entries that need L
 * bits.  Each replaces a copy of its first symbol.  Since the codes are
 * prefix-free, it can't replace another compound entry or a subtable
 * pointer.  Subsequent doublings replicate these entries automatically.
 *
 * All lengths in d->u.l.lens[] are consumed before writing to d->u.fast (which
 * aliases d->u.l.lens[]).  Returns %false if the lengths do not form a valid
 * Huffman code.
 */
static NOINLINE ATTRIBUTES bool
ADD_SUFFIX(build_litlen_decode_table)(
		struct libdeflate_decompressor *d,
		unsigned num_litlen_syms,
		bool is_dynamic,
		const struct offset_short_syms *offset_syms)
{
	bool allow_compound = offset_syms != NULL;
	const u8 * const lens = d->u.l.lens;
	u8 * const totals = d->u.fast.totals;
	struct litlen_step * const steps = d->u.fast.steps;
	u32 * const subtables = d->u.fast.subtables;
	u16 *sorted_syms = d->sorted_syms;
	/* Initialized only to avoid a gcc -Wmaybe-uninitialized warning */
	u16 len_counts[DEFLATE_MAX_CODEWORD_LEN + 1] = { 0 };
	const unsigned eob_len = lens[DEFLATE_END_OF_BLOCK];
	unsigned max_table_bits;
	unsigned table_bits;
	unsigned max_codeword_len = DEFLATE_MAX_LITLEN_CODEWORD_LEN;
	unsigned sym;
	unsigned codeword;
	unsigned len;
	unsigned count;
	u32 codespace_used;
	unsigned cur_table_end;
	unsigned subtable_cur;
	unsigned subtable_prefix;
	unsigned subtable_start;
	unsigned subtable_bits;
	struct litlen_compound_syms cs;
	u32 *short_lits = NULL;
	unsigned num_short_lits = 0;
	unsigned min_compound_cw_len = LITLEN_TABLEBITS + 1;
	unsigned max_short_lit_cw_len = 0;
	unsigned max_length_bits = 0;

	/* When you change TABLEBITS, you must change ENOUGH, and vice versa! */
	STATIC_ASSERT((BITBUF_NBITS >= 64 && LITLEN_TABLEBITS == 12) ||
		      (BITBUF_NBITS < 64 && LITLEN_TABLEBITS == 11));
	STATIC_ASSERT(LITLEN_SMALL_TABLEBITS <= LITLEN_TABLEBITS);
	STATIC_ASSERT(sizeof(struct litlen_step) == 8);
	STATIC_ASSERT(LITLEN_SUBTABLE_ENOUGH >= DEFLATE_NUM_LITERALS);
	STATIC_ASSERT(LITLEN_SMALL_TABLEBITS == 11 &&
		      LITLEN_SUBTABLE_ENOUGH == 294);
	STATIC_ASSERT(ARRAY_LEN(litlen_decode_results) ==
		      DEFLATE_NUM_LITLEN_SYMS);
	STATIC_ASSERT(LENGTH_MAXBITS < BITBUF_NBITS);
	STATIC_ASSERT(WHOLE_MATCH_MAX_BITS < LITLEN_TOTAL_EXCEPTIONAL);

	codespace_used = ADD_SUFFIX(sort_symbols)(lens, num_litlen_syms,
						 &max_codeword_len, len_counts,
						 sorted_syms);
	sorted_syms += len_counts[0]; /* Skip unused symbols */

	/* lens[] is done being used, so we can write to d->u.fast now. */

	/*
	 * For small dynamic blocks inside a larger output buffer, avoid
	 * building a full 12-bit compound table.  Require eob_len + 1 >=
	 * max_codeword_len so an artificially short EOB codeword never triggers
	 * this heuristic and no cap here can push codewords into subtables.
	 *
	 * With at least COMPOUND_LITLEN_EOB_MIN_SYMS used symbols, disable
	 * compound entries below COMPOUND_LITLEN_MIN_EOB_LEN (leaving
	 * table_bits at max_codeword_len) and otherwise cap max_table_bits at
	 * eob_len + 1 (limiting eob_len == 10 to 11 bits on 64-bit).
	 *
	 * With fewer used symbols (e.g. DNA or numeric CSV), even huge blocks
	 * have a short EOB codeword, so keep compound entries enabled.  Still
	 * cap max_table_bits at eob_len + 4 so repeated tiny blocks do not
	 * build a 12-bit table for rare pairs, while preserving 2-literal pairs
	 * such as 4+5 bits for uniform 16-symbol alphabets (eob_len == 5).
	 */
	max_table_bits = allow_compound ? (unsigned)LITLEN_TABLEBITS :
					  (unsigned)LITLEN_SMALL_TABLEBITS;
	if (is_dynamic && eob_len + 1U >= max_codeword_len) {
		if (num_litlen_syms - len_counts[0] >=
		    COMPOUND_LITLEN_EOB_MIN_SYMS) {
			if (eob_len < COMPOUND_LITLEN_MIN_EOB_LEN) {
				allow_compound = false;
				max_table_bits = LITLEN_SMALL_TABLEBITS;
			} else if (eob_len + 1U < max_table_bits) {
				max_table_bits = eob_len + 1U;
			}
		} else if (eob_len + 4U < max_table_bits) {
			max_table_bits = eob_len + 4U;
		}
	}

	if (unlikely(codespace_used > (1U << max_codeword_len)))
		return false;

	if (unlikely(codespace_used < (1U << max_codeword_len))) {
		/* See build_decode_table() for incomplete-code handling. */
		u8 total;
		struct litlen_step step;

		if (!ADD_SUFFIX(resolve_incomplete_code)(codespace_used,
							 max_codeword_len,
							 sorted_syms, &sym))
			return false;
		d->litlen_tablebits = 1;
		d->litlen_has_whole_match = false;
		ADD_SUFFIX(make_litlen_main_entry)(sym, 1, &total, &step);
		totals[0] = total;
		totals[1] = total;
		steps[0] = step;
		steps[1] = step;
		return true;
	}

	codeword = 0;
	len = 1;
	while ((count = len_counts[len]) == 0)
		len++;

	table_bits = max_table_bits;
	if (allow_compound) {
		/*
		 * Pre-scan codeword lengths to check whether any 2-literal
		 * pair or whole match fits within 'table_bits', shrink
		 * 'table_bits' to max(max_codeword_len, longest_compound) to
		 * avoid unnecessary table doublings, and compute the maximum
		 * lengths that need to be recorded during main-table filling.
		 */
		unsigned sym_idx = 0;
		unsigned max_l = MIN(max_codeword_len, table_bits - 1);
		u32 lit_cw_len_mask = 0;
		u32 length_bits_mask = 0;
		u32 off_cw_len_mask = offset_syms->len_mask;
		unsigned min_lit_cw_len = LITLEN_TABLEBITS + 1;
		unsigned min_length_bits = LITLEN_TABLEBITS + 1;
		unsigned min_off_cw_len = off_cw_len_mask ?
			bsf32(off_cw_len_mask) : LITLEN_TABLEBITS;
		unsigned l;
		bool have_lits, have_lengths;

		for (l = len; l <= max_l; l++) {
			unsigned c = len_counts[l];

			if (c != 0) {
				unsigned e = sym_idx + c;

				if (sorted_syms[sym_idx] < DEFLATE_NUM_LITERALS)
					lit_cw_len_mask |= 1U << l;
				if (off_cw_len_mask != 0 &&
				    l + min_off_cw_len <= table_bits) {
					unsigned j;

					/*
					 * sorted_syms[] is sorted ascending
					 * within each length bucket, so walk
					 * backwards to visit only length
					 * symbols without scanning literals.
					 */
					for (j = e; j > sym_idx; j--) {
						unsigned s = sorted_syms[j - 1];
						u32 res;
						unsigned bits;

						if (s < DEFLATE_FIRST_LEN_SYM)
							break;
						res = litlen_decode_results[s];
						if ((res >> 16) >
						    WHOLE_MATCH_MAX_LEN)
							continue;
						bits = l + (res & 0xFF);
						if (bits + min_off_cw_len <=
						    table_bits)
							length_bits_mask |=
								1U << bits;
					}
				}
				sym_idx = e;
			}
		}
		if (lit_cw_len_mask != 0)
			min_lit_cw_len = bsf32(lit_cw_len_mask);
		if (length_bits_mask != 0)
			min_length_bits = bsf32(length_bits_mask);

		have_lits = (lit_cw_len_mask != 0 &&
			     2 * min_lit_cw_len <= table_bits);
		/*
		 * Skip whole-match entries when 2-literal pairs are available
		 * and matches look infrequent based on the shortest length
		 * codeword+extra width (min_length_bits >= 6, or >= 5 when the
		 * shortest literal codeword is <= 2 bits, e.g. low-entropy DNA
		 * or numeric CSV).  These thresholds were tuned empirically on
		 * the acgt/csv/js/text/bin corpus.  Skipping whole matches
		 * avoids expanding the table to 12 bits for rare matches and
		 * lets the block use FASTLOOP_SIMPLE (which unrolls up to 4
		 * literal entries with no dummy 16-byte copies).
		 */
		have_lengths = (length_bits_mask != 0 &&
				!(have_lits &&
				  (min_length_bits >= 6 ||
				   (min_length_bits >= 5 &&
				    min_lit_cw_len <= 2))));

		if (have_lits || have_lengths) {
			if (max_codeword_len < table_bits) {
				/* No subtables; avoid extra doublings. */
				unsigned pair_bits = have_lits ?
					ADD_SUFFIX(longest_pair)(
						lit_cw_len_mask,
						lit_cw_len_mask,
						table_bits) : 0;
				unsigned match_bits = have_lengths ?
					ADD_SUFFIX(longest_pair)(
						length_bits_mask,
						off_cw_len_mask,
						table_bits) : 0;

				table_bits = MAX(max_codeword_len,
						 MAX(pair_bits, match_bits));
			}
			min_compound_cw_len = have_lits ?
				2 * min_lit_cw_len : LITLEN_TABLEBITS + 1;
			if (have_lits) {
				max_short_lit_cw_len =
					table_bits - min_lit_cw_len;
				/*
				 * Alias short_lits[] to d->u.fast.subtables[],
				 * which is unused until main-table building
				 * finishes and holds >= 256 u32 entries.
				 */
				short_lits = subtables;
				memset(cs.lit_start, 0, sizeof(cs.lit_start));
				memset(cs.lit_end, 0, sizeof(cs.lit_end));
			}
			cs.num_lengths = 0;
			cs.min_lit_cw_len = min_lit_cw_len;
			if (have_lengths) {
				cs.min_match_bits =
					min_length_bits + min_off_cw_len;
				min_compound_cw_len =
					MIN(min_compound_cw_len,
					    cs.min_match_bits);
				max_length_bits = table_bits - min_off_cw_len;
			} else {
				cs.min_match_bits = 0;
				offset_syms = NULL;
			}
		} else {
			table_bits = MIN(MIN(table_bits,
					     (unsigned)LITLEN_SMALL_TABLEBITS),
					 max_codeword_len);
			offset_syms = NULL;
		}
	} else {
		table_bits = MIN(table_bits, max_codeword_len);
	}
	d->litlen_tablebits = table_bits;
	d->litlen_has_whole_match = (max_length_bits != 0);

	cur_table_end = 1U << len;
	while (len <= table_bits) {
		if (len <= max_short_lit_cw_len)
			cs.lit_start[len] = (u16)num_short_lits;

		do {
			sym = *sorted_syms++;
			ADD_SUFFIX(make_litlen_main_entry)(sym, len,
					       &totals[codeword],
					       &steps[codeword]);

			if (len <= max_short_lit_cw_len &&
			    sym < DEFLATE_NUM_LITERALS) {
				ASSERT(codeword <= SHORT_LIT_CODEWORD_MASK);
				ASSERT(num_short_lits < DEFLATE_NUM_LITERALS);
				short_lits[num_short_lits++] =
					MAKE_SHORT_LIT(sym, codeword);
			} else if (len <= max_length_bits &&
				   sym >= DEFLATE_FIRST_LEN_SYM) {
				ADD_SUFFIX(record_short_lengths)(&cs, sym, len,
						codeword, max_length_bits);
			}

			if (codeword == cur_table_end - 1) {
				if (len <= max_short_lit_cw_len)
					cs.lit_end[len] = (u16)num_short_lits;
				if (len >= min_compound_cw_len)
					ADD_SUFFIX(fill_compound_litlen_entries)(
						totals, steps, short_lits,
						&cs, offset_syms, len);
				for (; len < table_bits; len++) {
					memcpy(&totals[cur_table_end], totals,
					       cur_table_end *
					       sizeof(totals[0]));
					memcpy(&steps[cur_table_end], steps,
					       cur_table_end *
					       sizeof(steps[0]));
					cur_table_end <<= 1;
					if (len + 1 >= min_compound_cw_len)
						ADD_SUFFIX(fill_compound_litlen_entries)(
							totals, steps,
							short_lits, &cs,
							offset_syms, len + 1);
				}
				return true;
			}
			codeword = ADD_SUFFIX(next_codeword)(codeword,
							     cur_table_end - 1);
		} while (--count);

		if (len <= max_short_lit_cw_len)
			cs.lit_end[len] = (u16)num_short_lits;
		if (len >= min_compound_cw_len)
			ADD_SUFFIX(fill_compound_litlen_entries)(
				totals, steps, short_lits,
				&cs, offset_syms, len);

		/*
		 * Advance to the next non-empty codeword length, doubling the
		 * table at each step up to 'table_bits'.  Even if a length has
		 * no single-symbol codewords (len_counts[len] == 0), shorter
		 * codewords can still sum to 'len', so compound entries must
		 * still be filled at each skipped length.
		 */
		for (;;) {
			if (++len <= table_bits) {
				memcpy(&totals[cur_table_end], totals,
				       cur_table_end * sizeof(totals[0]));
				memcpy(&steps[cur_table_end], steps,
				       cur_table_end * sizeof(steps[0]));
				cur_table_end <<= 1;
			}
			count = len_counts[len];
			if (count != 0)
				break;
			if (len <= table_bits && len >= min_compound_cw_len)
				ADD_SUFFIX(fill_compound_litlen_entries)(
					totals, steps, short_lits,
					&cs, offset_syms, len);
		}
	}

	/*
	 * Process codewords with len > table_bits.  These go into
	 * d->u.fast.subtables[] (short_lits is no longer needed).
	 */
	subtable_cur = 0;
	subtable_prefix = ~0U;
	subtable_start = 0;
	for (;;) {
		u32 entry;
		unsigned i;
		unsigned stride;

		if ((codeword & ((1U << table_bits) - 1)) != subtable_prefix) {
			subtable_prefix = codeword & ((1U << table_bits) - 1);
			subtable_start = subtable_cur;
			subtable_bits = ADD_SUFFIX(compute_subtable_bits)(
						table_bits, len, count,
						len_counts);
			subtable_cur = subtable_start + (1U << subtable_bits);
			ASSERT(subtable_cur <= LITLEN_SUBTABLE_ENOUGH);

			totals[subtable_prefix] = LITLEN_TOTAL_EXCEPTIONAL;
			store_litlen_step(&steps[subtable_prefix],
					  0, (u16)subtable_start,
					  (u8)table_bits, 0,
					  (u8)subtable_bits, 0);
		}

		entry = make_decode_table_entry(litlen_decode_results,
						*sorted_syms++,
						len - table_bits);
		i = subtable_start + (codeword >> table_bits);
		stride = 1U << (len - table_bits);
		do {
			subtables[i] = entry;
			i += stride;
		} while (i < subtable_cur);

		if (codeword == (1U << len) - 1)
			return true;
		codeword = ADD_SUFFIX(next_codeword)(codeword,
						     (1U << len) - 1);
		count--;
		while (count == 0)
			count = len_counts[++len];
	}
}

/* Build the decode table for the offset code.  */
static NOINLINE ATTRIBUTES bool
ADD_SUFFIX(build_offset_decode_table)(struct libdeflate_decompressor *d,
				      unsigned num_litlen_syms,
				      unsigned num_offset_syms,
				      struct offset_short_syms *offset_syms)
{
	/* When you change TABLEBITS, you must change ENOUGH, and vice versa! */
	STATIC_ASSERT(OFFSET_TABLEBITS == 8 && OFFSET_ENOUGH == 402);

	STATIC_ASSERT(ARRAY_LEN(offset_decode_results) ==
		      DEFLATE_NUM_OFFSET_SYMS);
	STATIC_ASSERT(OFFSET_MAXBITS < BITBUF_NBITS);

	return ADD_SUFFIX(build_decode_table)(d->offset_decode_table,
					      d->u.l.lens + num_litlen_syms,
					      num_offset_syms,
					      offset_decode_results,
					      OFFSET_TABLEBITS,
					      DEFLATE_MAX_OFFSET_CODEWORD_LEN,
					      d->sorted_syms,
					      offset_syms);
}

/*
 * Decode one or two literals or a whole match.  Start the next lookup
 * before using the payload of the current entry.
 *
 * With fast unaligned access, avoid branching on the entry type by always
 * storing two bytes and then copying 16 bytes.  For a match, num_lits is
 * zero, so the copy overwrites the store.  For literals, the copy starts just
 * past the literals and uses a dummy offset into initialized history.
 * Only the first 'output_len' bytes become part of the output.
 */
#define WHOLE_STEP(chk_offset, do_preload)				\
do {									\
	struct litlen_step step;					\
	u32 next_idx = 0;						\
	u32 next_total = 0;						\
									\
	saved_bitbuf = bitbuf;						\
	bitbuf >>= total;						\
	bitsleft -= total;						\
	if (do_preload) {						\
		next_idx = (u32)bitbuf & litlen_tablemask;		\
		next_total = totals[next_idx];				\
	}								\
									\
	step = steps[idx];						\
	if (UNALIGNED_ACCESS_IS_FAST) {					\
		offset = step.base +					\
			 ((u32)(saved_bitbuf >> step.shift) &		\
			  step.low);					\
		if (chk_offset)						\
			FASTLOOP_SAFETY_CHECK(offset <=			\
				(size_t)(out_next - ctx->out));		\
		put_unaligned_le16(step.low, out_next);			\
		memcpy(out_next + step.num_lits,			\
		       out_next + step.num_lits - offset,		\
		       WHOLE_MATCH_MAX_LEN);				\
		out_next += step.output_len;				\
	} else {							\
		if (step.num_lits != 0) {				\
			out_next[0] = (u8)step.low;			\
			if (step.num_lits == 2)				\
				out_next[1] = (u8)(step.low >> 8);	\
			out_next += step.num_lits;			\
		} else {						\
			offset = step.base +				\
				 ((u32)(saved_bitbuf >> step.shift) &	\
				  step.low);				\
			if (chk_offset)					\
				FASTLOOP_SAFETY_CHECK(offset <=		\
					(size_t)(out_next - ctx->out));	\
			src = out_next - offset;			\
			dst = out_next;					\
			out_next += step.output_len;			\
			*dst++ = *src++;				\
			*dst++ = *src++;				\
			do {						\
				*dst++ = *src++;			\
			} while (dst < out_next);			\
		}							\
	}								\
									\
	if (do_preload) {						\
		idx = next_idx;						\
		total = next_total;					\
	}								\
} while (0)

/*
 * Decode 1 or 2 literals when the litlen table has no whole-match entries.
 * Preload the next totals[] entry before reading steps[idx] so the serial
 * bitbuf/table-lookup dependency chain starts immediately.
 */
#define LITERAL_STEP()							\
do {									\
	struct litlen_step _s;						\
	u32 _next_idx = 0, _next_total = 0;				\
									\
	bitbuf >>= total;						\
	bitsleft -= total;						\
	if (PRELOAD_LITLEN) {						\
		_next_idx = (u32)bitbuf & litlen_tablemask;		\
		_next_total = totals[_next_idx];			\
	}								\
	_s = steps[idx];						\
	ASSERT(_s.num_lits == 1 || _s.num_lits == 2);			\
	if (UNALIGNED_ACCESS_IS_FAST) {					\
		put_unaligned_le16(_s.low, out_next);			\
	} else {							\
		out_next[0] = (u8)_s.low;				\
		if (_s.num_lits == 2)					\
			out_next[1] = (u8)(_s.low >> 8);		\
	}								\
	out_next += _s.num_lits;					\
	if (PRELOAD_LITLEN) {						\
		idx = _next_idx;					\
		total = _next_total;					\
	}								\
} while (0)

/*
 * Shared body of the fastloop for decoding literals and matches.  It does
 * bounds checks on in_next and out_next in the loop condition only, so that
 * additional bounds checks aren't needed inside the loop body (except for the
 * per-match length check in FASTLOOP_SIMPLE).
 *
 * Instantiated into three dedicated non-inline functions to keep register
 * allocation clean:
 *
 * - decompress_fastloop_simple():    FASTLOOP_SIMPLE, used whenever the litlen
 *   table contains no whole-match entries (1- or 2-literal entries only).  It
 *   writes literals without dummy 16-byte copies, needs no initial 129-byte
 *   history, checks every match offset and length, and reserves only
 *   FASTLOOP_MAX_MATCH_OVERRUN bytes of output space.
 * - decompress_fastloop_checked():   FASTLOOP_CHECKED, used for tables with
 *   whole-match entries while fewer than DEFLATE_MAX_MATCH_OFFSET (32768) bytes
 *   have been decompressed; checks 'offset <= out_next - ctx->out'.
 * - decompress_fastloop_unchecked(): FASTLOOP_UNCHECKED, used for tables with
 *   whole-match entries once at least 32768 bytes have been decompressed; omits
 *   the offset check.
 *
 * The caller passes decompress_fastloop_checked() an 'out_fastloop_end' that
 * is capped at 'out + DEFLATE_MAX_MATCH_OFFSET', so that it returns as soon as
 * possible after the offset check becomes unnecessary.  The caller then
 * continues with decompress_fastloop_unchecked().
 *
 * Both 'in_fastloop_end' and 'out_fastloop_end' are checked only at the end of
 * each iteration, so the caller must ensure 'in_next < in_fastloop_end' and
 * 'out_next < out_fastloop_end' before calling.
 */
static forceinline ATTRIBUTES enum fastloop_result
ADD_SUFFIX(decompress_fastloop_body)(struct libdeflate_decompressor * restrict d,
				     struct fastloop_ctx * restrict ctx,
				     const u8 * const in_fastloop_end,
				     u8 * const out_fastloop_end,
				     const u32 litlen_tablemask,
				     const enum fastloop_type type)
{
	const bool check_offset = type != FASTLOOP_UNCHECKED;
	const bool simple = type == FASTLOOP_SIMPLE;
	const u8 * const totals = d->u.fast.totals;
	const struct litlen_step * const steps = d->u.fast.steps;
	const u8 * restrict in_next = ctx->in_next;
	u8 * restrict out_next = ctx->out_next;
	bitbuf_t bitbuf = ctx->bitbuf;
	bitbuf_t saved_bitbuf;
	u32 bitsleft = ctx->bitsleft;
	u32 entry;
	u32 idx = 0;
	u32 total = 0;
	enum fastloop_result res = FASTLOOP_BLOCK_NOT_DONE;

	STATIC_ASSERT(CAN_CONSUME(WHOLE_MATCH_MAX_BITS));
	STATIC_ASSERT(2 * WHOLE_MATCH_MAX_LEN + 2 <=
		      FASTLOOP_MAX_BYTES_WRITTEN);
	STATIC_ASSERT(LITERAL_DUMMY_OFFSET >= WHOLE_MATCH_MAX_LEN + 2);
	ASSERT(bitsleft <= MAX_BITSLEFT);
	ASSERT(in_next < in_fastloop_end && out_next < out_fastloop_end);
	ASSERT(simple || out_next - ctx->out >= LITERAL_DUMMY_OFFSET + 1);
	ASSERT(litlen_tablemask < (1U << LITLEN_TABLEBITS));

	/*
	 * On 64-bit, preload idx/total before the loop and refill at the end
	 * of each path right after preloading the next iteration's idx/total.
	 * Placing the refill after the preload hides the refill's shift/or
	 * latency behind the L1d load of totals[idx].  On 32-bit, refill and
	 * load idx/total at the top of the loop.
	 */
#define PRELOAD_LITLEN							\
	CAN_CONSUME_AND_THEN_PRELOAD(WHOLE_MATCH_MAX_BITS, LITLEN_TABLEBITS)

	if (PRELOAD_LITLEN) {
		REFILL_BITS_IN_FASTLOOP();
		idx = (u32)bitbuf & litlen_tablemask;
		total = totals[idx];
	}
	do {
		u32 length, offset;
		const u8 *src;
		u8 *dst;

		if (!PRELOAD_LITLEN) {
			REFILL_BITS_IN_FASTLOOP();
			idx = (u32)bitbuf & litlen_tablemask;
			total = totals[idx];
		}

		if (likely(total < LITLEN_TOTAL_EXCEPTIONAL)) {
			if (simple) {
				const bool can3 = CAN_CONSUME_AND_THEN_PRELOAD(
					3 * LITLEN_TABLEBITS, LITLEN_TABLEBITS);
				const bool can4 = CAN_CONSUME_AND_THEN_PRELOAD(
					4 * LITLEN_TABLEBITS, LITLEN_TABLEBITS);

				/*
				 * Unroll up to 4 literal entries on 64-bit
				 * fast-unaligned CPUs (4 * 12 = 48 <= 56
				 * consumable, + 12 = 60 <= 64 preloadable), or
				 * 3 on 64-bit strict-alignment CPUs.
				 */
				LITERAL_STEP();
				if (can3 &&
				    likely(total < LITLEN_TOTAL_EXCEPTIONAL)) {
					LITERAL_STEP();
					if (unlikely(total >=
						     LITLEN_TOTAL_EXCEPTIONAL))
						goto simple_refill;
					LITERAL_STEP();
					if (can4 &&
					    likely(total <
						   LITLEN_TOTAL_EXCEPTIONAL))
						LITERAL_STEP();
				}
simple_refill:
				if (PRELOAD_LITLEN)
					REFILL_BITS_IN_FASTLOOP();
				continue;
			}
			/*
			 * 1st whole step (1-2 literals or short match).
			 *
			 * On 64-bit fast-unaligned platforms, CONSUMABLE_NBITS
			 * is 56 and FASTLOOP_PRELOADABLE_NBITS is 64, while
			 * each whole step consumes at most WHOLE_MATCH_MAX_BITS
			 * (25) bits.  Two whole steps therefore consume at most
			 * 50 <= 56 bits and leave >= 14 >= LITLEN_TABLEBITS
			 * preloadable bits, so we unroll a 2nd whole step with
			 * no refill or bitsleft check in between.  On 32-bit
			 * and strict-alignment platforms, the 2nd step is
			 * eliminated at compile time.
			 */
			WHOLE_STEP(check_offset, PRELOAD_LITLEN);
			if (CAN_CONSUME_AND_THEN_PRELOAD(
					2 * WHOLE_MATCH_MAX_BITS,
					LITLEN_TABLEBITS) &&
			    likely(total < LITLEN_TOTAL_EXCEPTIONAL))
				WHOLE_STEP(check_offset, true);
			if (PRELOAD_LITLEN)
				REFILL_BITS_IN_FASTLOOP();
			continue;
		}
		if (unlikely(total == LITLEN_TOTAL_EXCEPTIONAL)) {
			struct litlen_step s = steps[idx];
			bitbuf_t sub_bitbuf;

			if (s.subtable_bits == 0) {
				/* End of block */
				bitbuf >>= s.shift;
				bitsleft -= s.shift;
				res = FASTLOOP_BLOCK_DONE;
				break;
			}
			/*
			 * Litlen subtable pointer: decode in this cold block
			 * rather than exiting to the generic loop, so streams
			 * with many long codewords avoid function call/return
			 * overhead.  Subtable entries always hold 1 symbol.
			 */
			STATIC_ASSERT(CAN_CONSUME(LENGTH_MAXBITS));
			sub_bitbuf = bitbuf >> s.shift;
			entry = d->u.fast.subtables[
				s.base + EXTRACT_VARBITS(sub_bitbuf,
							 s.subtable_bits)];
			if (entry & HUFFDEC_LITERAL) {
				bitbuf = sub_bitbuf >>
					 (entry & (BITBUF_NBITS - 1));
				bitsleft -= s.shift + (u8)entry;
				*out_next++ = entry >> HUFFDEC_LITERAL1_SHIFT;
				if (PRELOAD_LITLEN) {
					idx = (u32)bitbuf & litlen_tablemask;
					total = totals[idx];
					REFILL_BITS_IN_FASTLOOP();
				}
				continue;
			}
			if (unlikely(entry & HUFFDEC_EXCEPTIONAL)) {
				ASSERT(entry & HUFFDEC_END_OF_BLOCK);
				bitbuf = sub_bitbuf >>
					 (entry & (BITBUF_NBITS - 1));
				bitsleft -= s.shift + (u8)entry;
				res = FASTLOOP_BLOCK_DONE;
				break;
			}
			STATIC_ASSERT(LENGTH_MAXBITS < 32);
			length = (entry >> 16) +
				 (EXTRACT_VARBITS8(sub_bitbuf, entry) >>
				  ((entry >> 8) & 0x1F));
			if (simple && unlikely(length >
					(size_t)(out_fastloop_end - out_next)))
				break;
			bitbuf = sub_bitbuf >> (entry & (BITBUF_NBITS - 1));
			bitsleft -= s.shift + (u8)entry;
		} else {
			/* Split match: decode length, then offset. */
			u32 len_total = total - LITLEN_TOTAL_EXCEPTIONAL;
			struct litlen_step s = steps[idx];

			length = s.base + ((u32)(bitbuf >> s.shift) & s.low);
			/*
			 * If the fast copy might overrun the buffer, leave
			 * the match unconsumed for the generic loop.
			 */
			if (simple && unlikely(length >
					(size_t)(out_fastloop_end - out_next)))
				break;
			bitbuf >>= len_total;
			bitsleft -= len_total;
		}

		/*
		 * On 64-bit fast-unaligned platforms the previous refill covers
		 * the length (including subtable), offset, and next litlen
		 * preload (20 + 28 = 48 <= 56, + 12 = 60 <= 64).  On 32-bit
		 * and strict-alignment platforms, refill before the offset and
		 * again after an offset subtable lookup if needed.
		 */
		if (!CAN_CONSUME_AND_THEN_PRELOAD(LENGTH_MAXBITS +
						  OFFSET_MAXBITS,
						  LITLEN_TABLEBITS))
			REFILL_BITS_IN_FASTLOOP();
		entry = d->offset_decode_table[
				bitbuf & BITMASK(OFFSET_TABLEBITS)];
		if (unlikely(entry & HUFFDEC_EXCEPTIONAL)) {
			/* Offset codeword requires a subtable */
			bitbuf >>= OFFSET_TABLEBITS;
			bitsleft -= OFFSET_TABLEBITS;
			entry = d->offset_decode_table[(entry >> 16) +
				EXTRACT_VARBITS(bitbuf, (entry >> 8) & 0x1F)];
			if (!CAN_CONSUME(OFFSET_MAXBITS))
				REFILL_BITS_IN_FASTLOOP();
		}
		saved_bitbuf = bitbuf;
		bitbuf >>= entry & (BITBUF_NBITS - 1);
		bitsleft -= (u8)entry; /* Keep bitsleft exact. */
		offset = (entry >> 16) +
			 (EXTRACT_VARBITS8(saved_bitbuf, entry) >>
			  ((entry >> 8) & 0x1F));

		/*
		 * Validate the match offset.  Because every entry in
		 * offset_decode_results[] (including the unused symbols 30 and
		 * 31) produces an offset in [1, DEFLATE_MAX_MATCH_OFFSET], this
		 * check is guaranteed to pass once at least
		 * DEFLATE_MAX_MATCH_OFFSET bytes have been written to 'out'.
		 */
		STATIC_ASSERT(24577 + BITMASK(DEFLATE_MAX_EXTRA_OFFSET_BITS) ==
			      DEFLATE_MAX_MATCH_OFFSET);
		if (check_offset) {
			FASTLOOP_SAFETY_CHECK(
				offset <= (size_t)(out_next - ctx->out));
		} else {
			ASSERT(offset >= 1 &&
			       offset <= DEFLATE_MAX_MATCH_OFFSET);
			ASSERT(out_next - ctx->out >= DEFLATE_MAX_MATCH_OFFSET);
		}

		/* Overlap next litlen lookup and refill with the match copy. */
		if (PRELOAD_LITLEN) {
			idx = (u32)bitbuf & litlen_tablemask;
			total = totals[idx];
			REFILL_BITS_IN_FASTLOOP();
		}
		src = out_next - offset;
		dst = out_next;
		out_next += length;

		/*
		 * Copy the match using SIMD instructions if available,
		 * otherwise using word loads/stores if
		 * UNALIGNED_ACCESS_IS_FAST, otherwise using byte loads/stores.
		 *
		 * Typically most matches are short, but the lengths can still
		 * vary quite a bit.  That makes branches on the length fairly
		 * unpredictable and costly.  So in general, it's worth
		 * unconditionally writing about 20-48 bytes to cover the vast
		 * majority of matches, then write 16-40 additional bytes per
		 * loop iteration (depending on the platform).
		 *
		 * To support this, it's guaranteed that there are at least
		 * FASTLOOP_MAX_MATCH_OVERRUN bytes available to be freely
		 * written to after &dst[length].  The conditions for entering
		 * and exiting the fastloop ensure that this always holds.
		 */
#ifdef COPY_MATCH
		COPY_MATCH(dst, src, offset, out_next);
#else
		STATIC_ASSERT(FASTLOOP_MAX_MATCH_OVERRUN >= 5 * WORDBYTES - 1);
		if (UNALIGNED_ACCESS_IS_FAST && offset >= WORDBYTES) {
			store_word_unaligned(load_word_unaligned(src), dst);
			src += WORDBYTES;
			dst += WORDBYTES;
			store_word_unaligned(load_word_unaligned(src), dst);
			src += WORDBYTES;
			dst += WORDBYTES;
			store_word_unaligned(load_word_unaligned(src), dst);
			src += WORDBYTES;
			dst += WORDBYTES;
			store_word_unaligned(load_word_unaligned(src), dst);
			src += WORDBYTES;
			dst += WORDBYTES;
			store_word_unaligned(load_word_unaligned(src), dst);
			src += WORDBYTES;
			dst += WORDBYTES;
			while (dst < out_next) {
				store_word_unaligned(load_word_unaligned(src), dst);
				src += WORDBYTES;
				dst += WORDBYTES;
				store_word_unaligned(load_word_unaligned(src), dst);
				src += WORDBYTES;
				dst += WORDBYTES;
				store_word_unaligned(load_word_unaligned(src), dst);
				src += WORDBYTES;
				dst += WORDBYTES;
				store_word_unaligned(load_word_unaligned(src), dst);
				src += WORDBYTES;
				dst += WORDBYTES;
				store_word_unaligned(load_word_unaligned(src), dst);
				src += WORDBYTES;
				dst += WORDBYTES;
			}
		} else if (UNALIGNED_ACCESS_IS_FAST && offset == 1) {
			machine_word_t v;
			/*
			 * offset == 1 is run-length encoding, which is common
			 * and is worth handling specially rather than relying
			 * on the 'dst += offset' approach for it.
			 *
			 * Efficiently broadcast the single byte across a word
			 * by using a multiplication.
			 *
			 * This code tends to get auto-vectorized, so keep it
			 * copying a multiple of 16 bytes at a time.
			 */
			v = (machine_word_t)0x0101010101010101 * src[0];
			store_word_unaligned(v, dst);
			dst += WORDBYTES;
			store_word_unaligned(v, dst);
			dst += WORDBYTES;
			store_word_unaligned(v, dst);
			dst += WORDBYTES;
			store_word_unaligned(v, dst);
			dst += WORDBYTES;
			while (dst < out_next) {
				store_word_unaligned(v, dst);
				dst += WORDBYTES;
				store_word_unaligned(v, dst);
				dst += WORDBYTES;
				store_word_unaligned(v, dst);
				dst += WORDBYTES;
				store_word_unaligned(v, dst);
				dst += WORDBYTES;
			}
		} else if (UNALIGNED_ACCESS_IS_FAST) {
			/*
			 * 2 <= offset < WORDBYTES: load one word 'v' whose
			 * first 'offset' bytes hold the repeating pattern, then
			 * store 'v' at stride 'offset'.  (Each store overwrites
			 * the previous store's trailing bytes.)  Reusing 'v'
			 * avoids per-step reloads and store-to-load forwarding.
			 */
			machine_word_t v = load_word_unaligned(src);

			store_word_unaligned(v, dst);
			dst += offset;
			store_word_unaligned(v, dst);
			dst += offset;
			do {
				store_word_unaligned(v, dst);
				dst += offset;
				store_word_unaligned(v, dst);
				dst += offset;
			} while (dst < out_next);
		} else {
			*dst++ = *src++;
			*dst++ = *src++;
			do {
				*dst++ = *src++;
			} while (dst < out_next);
		}
#endif /* !COPY_MATCH */
	} while (in_next < in_fastloop_end && out_next < out_fastloop_end);

#undef PRELOAD_LITLEN
	ctx->in_next = in_next;
	ctx->out_next = out_next;
	ctx->bitbuf = bitbuf;
	ctx->bitsleft = bitsleft;
	return res;
}
#undef WHOLE_STEP
#undef LITERAL_STEP

static NOINLINE ATTRIBUTES enum fastloop_result
ADD_SUFFIX(decompress_fastloop_simple)(
		struct libdeflate_decompressor * restrict d,
		struct fastloop_ctx * restrict ctx,
		const u8 * const in_fastloop_end,
		u8 * const out_fastloop_end,
		const u32 litlen_tablemask)
{
	return ADD_SUFFIX(decompress_fastloop_body)(d, ctx, in_fastloop_end,
						    out_fastloop_end,
						    litlen_tablemask,
						    FASTLOOP_SIMPLE);
}

static NOINLINE ATTRIBUTES enum fastloop_result
ADD_SUFFIX(decompress_fastloop_checked)(struct libdeflate_decompressor * restrict d,
					struct fastloop_ctx * restrict ctx,
					const u8 * const in_fastloop_end,
					u8 * const out_fastloop_end,
					const u32 litlen_tablemask)
{
	return ADD_SUFFIX(decompress_fastloop_body)(d, ctx, in_fastloop_end,
						    out_fastloop_end,
						    litlen_tablemask,
						    FASTLOOP_CHECKED);
}

static NOINLINE ATTRIBUTES enum fastloop_result
ADD_SUFFIX(decompress_fastloop_unchecked)(struct libdeflate_decompressor * restrict d,
					  struct fastloop_ctx * restrict ctx,
					  const u8 * const in_fastloop_end,
					  u8 * const out_fastloop_end,
					  const u32 litlen_tablemask)
{
	return ADD_SUFFIX(decompress_fastloop_body)(d, ctx, in_fastloop_end,
						    out_fastloop_end,
						    litlen_tablemask,
						    FASTLOOP_UNCHECKED);
}

static ATTRIBUTES enum libdeflate_result
ADD_SUFFIX(deflate_decompress)(struct libdeflate_decompressor * restrict d,
			       const void * restrict in, size_t in_nbytes,
			       void * restrict out, size_t out_nbytes_avail,
			       size_t *actual_in_nbytes_ret,
			       size_t *actual_out_nbytes_ret)
{
	u8 *out_next = out;
	u8 * const out_end = out_next + out_nbytes_avail;
	u8 *out_fastloop_end;

	/* Input bitstream state; see deflate_decompress.c for documentation */
	const u8 *in_next = in;
	const u8 * const in_end = in_next + in_nbytes;
	const u8 * const in_fastloop_end =
		in_end - MIN(in_nbytes, FASTLOOP_MAX_BYTES_READ);
	bitbuf_t bitbuf = 0;
	bitbuf_t saved_bitbuf;
	u32 bitsleft = 0;
	size_t overread_count = 0;

	bool is_final_block;
	bool allow_compound;
	bool simple;
	unsigned block_type;
	unsigned num_litlen_syms;
	unsigned num_offset_syms;
	u32 litlen_tablemask;
	u32 entry;

next_block:
	/* Starting to read the next block */
	;

	STATIC_ASSERT(CAN_CONSUME(1 + 2 + 5 + 5 + 4 + 3));
	REFILL_BITS();

	/* BFINAL: 1 bit */
	is_final_block = bitbuf & BITMASK(1);

	/* BTYPE: 2 bits */
	block_type = (bitbuf >> 1) & BITMASK(2);

	if (block_type == DEFLATE_BLOCKTYPE_DYNAMIC_HUFFMAN) {

		/* Dynamic Huffman block */

		/* The order in which precode lengths are stored */
		static const u8 deflate_precode_lens_permutation[DEFLATE_NUM_PRECODE_SYMS] = {
			16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
		};

		unsigned num_explicit_precode_lens;
		unsigned i;

		/* Read the codeword length counts. */

		STATIC_ASSERT(DEFLATE_NUM_LITLEN_SYMS == 257 + BITMASK(5));
		num_litlen_syms = 257 + ((bitbuf >> 3) & BITMASK(5));

		STATIC_ASSERT(DEFLATE_NUM_OFFSET_SYMS == 1 + BITMASK(5));
		num_offset_syms = 1 + ((bitbuf >> 8) & BITMASK(5));

		STATIC_ASSERT(DEFLATE_NUM_PRECODE_SYMS == 4 + BITMASK(4));
		num_explicit_precode_lens = 4 + ((bitbuf >> 13) & BITMASK(4));

		d->static_codes_state = STATIC_CODES_NONE;

		/*
		 * Read the precode codeword lengths (up to 19 * 3 == 57 bits).
		 *
		 * On 64-bit platforms with branchless refill, CONSUMABLE_NBITS
		 * is 56, which is just 1 bit short of all 19 3-bit lengths.
		 * Reading the 1st length together with the 17-bit block header
		 * (20 <= 56 bits) leaves at most 18 lengths (54 <= 56 bits),
		 * which can then all be read after a single refill without
		 * per-iteration refill checks.
		 */
		STATIC_ASSERT(DEFLATE_MAX_PRE_CODEWORD_LEN == (1 << 3) - 1);
		if (CAN_CONSUME(3 * (DEFLATE_NUM_PRECODE_SYMS - 1))) {
			d->u.precode_lens[deflate_precode_lens_permutation[0]] =
				(bitbuf >> 17) & BITMASK(3);
			bitbuf >>= 20;
			bitsleft -= 20;
			REFILL_BITS();
			i = 1;
			do {
				d->u.precode_lens[deflate_precode_lens_permutation[i]] =
					bitbuf & BITMASK(3);
				bitbuf >>= 3;
				bitsleft -= 3;
			} while (++i < num_explicit_precode_lens);
		} else {
			bitbuf >>= 17;
			bitsleft -= 17;
			i = 0;
			do {
				if ((u8)bitsleft < 3)
					REFILL_BITS();
				d->u.precode_lens[deflate_precode_lens_permutation[i]] =
					bitbuf & BITMASK(3);
				bitbuf >>= 3;
				bitsleft -= 3;
			} while (++i < num_explicit_precode_lens);
		}
		for (; i < DEFLATE_NUM_PRECODE_SYMS; i++)
			d->u.precode_lens[deflate_precode_lens_permutation[i]] = 0;

		/* Build the decode table for the precode. */
		SAFETY_CHECK(ADD_SUFFIX(build_precode_decode_table)(d));

		/* Decode the litlen and offset codeword lengths. */
		i = 0;
		do {
			unsigned presym;
			u8 rep_val;
			unsigned rep_count;

			if ((u8)bitsleft < DEFLATE_MAX_PRE_CODEWORD_LEN + 7)
				REFILL_BITS();

			/*
			 * The code below assumes that the precode decode table
			 * doesn't have any subtables.
			 */
			STATIC_ASSERT(PRECODE_TABLEBITS == DEFLATE_MAX_PRE_CODEWORD_LEN);

			/* Decode the next precode symbol. */
			entry = d->u.l.precode_decode_table[
				bitbuf & BITMASK(DEFLATE_MAX_PRE_CODEWORD_LEN)];
			bitbuf >>= entry & (BITBUF_NBITS - 1);
			bitsleft -= entry; /* optimization: subtract full entry */
			presym = entry >> 16;

			if (presym < 16) {
				/* Explicit codeword length */
				d->u.l.lens[i++] = presym;
				continue;
			}

			/* Run-length encoded codeword lengths */

			/*
			 * Note: we don't need to immediately verify that the
			 * repeat count doesn't overflow the number of elements,
			 * since we've sized the lens array to have enough extra
			 * space to allow for the worst-case overrun (138 zeroes
			 * when only 1 length was remaining).
			 *
			 * It's best to always write the maximum number of
			 * entries, regardless of the actual repeat count.  With
			 * a constant size, the compiler emits inline
			 * branchless stores (such as SIMD stores or 'rep stos'
			 * for presym 18) instead of size-checking branches, a
			 * variable-length loop, or a call to an external
			 * memset() function that clobbers caller-saved
			 * registers and causes extra spills in the loop.
			 *
			 * It is not just because of the numerical order that
			 * our checks go in the order 'presym < 16', 'presym ==
			 * 16', and 'presym == 17'.  For typical data this is
			 * ordered from most frequent to least frequent case.
			 */
			STATIC_ASSERT(DEFLATE_MAX_LENS_OVERRUN == 138 - 1);

			if (presym == 16) {
				/* Repeat the previous length 3 - 6 times. */
				SAFETY_CHECK(i != 0);
				rep_val = d->u.l.lens[i - 1];
				STATIC_ASSERT(3 + BITMASK(2) == 6);
				rep_count = 3 + (bitbuf & BITMASK(2));
				bitbuf >>= 2;
				bitsleft -= 2;
				d->u.l.lens[i + 0] = rep_val;
				d->u.l.lens[i + 1] = rep_val;
				d->u.l.lens[i + 2] = rep_val;
				d->u.l.lens[i + 3] = rep_val;
				d->u.l.lens[i + 4] = rep_val;
				d->u.l.lens[i + 5] = rep_val;
				i += rep_count;
			} else if (presym == 17) {
				/* Repeat zero 3 - 10 times. */
				STATIC_ASSERT(3 + BITMASK(3) == 10);
				rep_count = 3 + (bitbuf & BITMASK(3));
				bitbuf >>= 3;
				bitsleft -= 3;
				d->u.l.lens[i + 0] = 0;
				d->u.l.lens[i + 1] = 0;
				d->u.l.lens[i + 2] = 0;
				d->u.l.lens[i + 3] = 0;
				d->u.l.lens[i + 4] = 0;
				d->u.l.lens[i + 5] = 0;
				d->u.l.lens[i + 6] = 0;
				d->u.l.lens[i + 7] = 0;
				d->u.l.lens[i + 8] = 0;
				d->u.l.lens[i + 9] = 0;
				i += rep_count;
			} else {
				/* Repeat zero 11 - 138 times. */
				STATIC_ASSERT(11 + BITMASK(7) == 138);
				rep_count = 11 + (bitbuf & BITMASK(7));
				bitbuf >>= 7;
				bitsleft -= 7;
				STATIC_ASSERT(sizeof(d->u.l.lens[0]) == 1);
				memset(&d->u.l.lens[i], 0, 138);
				i += rep_count;
			}
		} while (i < num_litlen_syms + num_offset_syms);

		/* Unnecessary, but check this for consistency with zlib. */
		SAFETY_CHECK(i == num_litlen_syms + num_offset_syms);
		allow_compound = in_next < in_fastloop_end &&
			out_end - out_next >= COMPOUND_LITLEN_MIN_OUT_BYTES;

	} else if (block_type == DEFLATE_BLOCKTYPE_UNCOMPRESSED) {
		u16 len, nlen;

		/*
		 * Uncompressed block: copy 'len' bytes literally from the input
		 * buffer to the output buffer.
		 */

		bitsleft -= 3; /* for BTYPE and BFINAL */

		/*
		 * Align the bitstream to the next byte boundary.  This means
		 * the next byte boundary as if we were reading a byte at a
		 * time.  Therefore, we have to rewind 'in_next' by any bytes
		 * that have been refilled but not actually consumed yet (not
		 * counting overread bytes, which don't increment 'in_next').
		 */
		bitsleft = (u8)bitsleft;
		SAFETY_CHECK(overread_count <= (bitsleft >> 3));
		in_next -= (bitsleft >> 3) - overread_count;
		overread_count = 0;
		bitbuf = 0;
		bitsleft = 0;

		SAFETY_CHECK(in_end - in_next >= 4);
		len = get_unaligned_le16(in_next);
		nlen = get_unaligned_le16(in_next + 2);
		in_next += 4;

		SAFETY_CHECK(len == (u16)~nlen);
		if (unlikely(len > out_end - out_next))
			return LIBDEFLATE_INSUFFICIENT_SPACE;
		SAFETY_CHECK(len <= in_end - in_next);

		memcpy(out_next, in_next, len);
		in_next += len;
		out_next += len;

		goto block_done;

	} else {
		unsigned i;
		u8 want_state;

		SAFETY_CHECK(block_type == DEFLATE_BLOCKTYPE_STATIC_HUFFMAN);

		/*
		 * Static Huffman block: build the decode tables for the static
		 * codes.  Skip doing so if the tables are already set up from
		 * an earlier static block; this speeds up decompression of
		 * degenerate input of many empty or very short static blocks.
		 *
		 * Afterwards, the remainder is the same as decompressing a
		 * dynamic Huffman block.
		 */

		bitbuf >>= 3; /* for BTYPE and BFINAL */
		bitsleft -= 3;

		/* A static length and offset need at least 7 + 5 bits. */
		allow_compound = LITLEN_TABLEBITS >= 12 &&
			in_next < in_fastloop_end &&
			out_end - out_next >= COMPOUND_LITLEN_MIN_OUT_BYTES;
		want_state = allow_compound ? STATIC_CODES_COMPOUND :
					      STATIC_CODES_SMALL;
		if (d->static_codes_state == want_state) {
			if (unlikely(d->static_codes_small_count != 0))
				d->static_codes_small_count = 0;
			goto have_decode_tables;
		}
		if (d->static_codes_state == STATIC_CODES_COMPOUND &&
		    ++d->static_codes_small_count <
		    STATIC_CODES_DOWNGRADE_COUNT)
			goto have_decode_tables;
		/* Building tables from the fixed lengths cannot fail. */
		d->static_codes_state = want_state;
		d->static_codes_small_count = 0;

		STATIC_ASSERT(DEFLATE_NUM_LITLEN_SYMS == 288);
		STATIC_ASSERT(DEFLATE_NUM_OFFSET_SYMS == 32);

		for (i = 0; i < 144; i++)
			d->u.l.lens[i] = 8;
		for (; i < 256; i++)
			d->u.l.lens[i] = 9;
		for (; i < 280; i++)
			d->u.l.lens[i] = 7;
		for (; i < 288; i++)
			d->u.l.lens[i] = 8;

		for (; i < 288 + 32; i++)
			d->u.l.lens[i] = 5;

		num_litlen_syms = 288;
		num_offset_syms = 32;
	}

	/* Build the offset table first so we can reuse its short codes. */
	{
		struct offset_short_syms offsets;
		struct offset_short_syms *short_offsets =
			allow_compound ? &offsets : NULL;

		STATIC_ASSERT(COMPOUND_LITLEN_MIN_OUT_BYTES >
			      FASTLOOP_MAX_BYTES_WRITTEN);
		SAFETY_CHECK(ADD_SUFFIX(build_offset_decode_table)(
				d, num_litlen_syms, num_offset_syms,
				short_offsets));
		SAFETY_CHECK(ADD_SUFFIX(build_litlen_decode_table)(
				d, num_litlen_syms,
				block_type == DEFLATE_BLOCKTYPE_DYNAMIC_HUFFMAN,
				short_offsets));
	}
have_decode_tables:
	simple = !d->litlen_has_whole_match;

	/*
	 * Reserving space for a maximum-length match would leave nearly a
	 * third of a 1 KiB buffer to the generic loop.  In FASTLOOP_SIMPLE,
	 * check each match length instead and reserve only the possible
	 * overrun.  This also covers an iteration that writes up to four
	 * 2-literal entries (8 bytes) instead of a match.
	 */
	STATIC_ASSERT(FASTLOOP_MAX_MATCH_OVERRUN >= 8);
	out_fastloop_end = out_end - MIN(out_nbytes_avail,
					 simple ? FASTLOOP_MAX_MATCH_OVERRUN :
					 FASTLOOP_MAX_BYTES_WRITTEN);
	litlen_tablemask = ((u32)1 << d->litlen_tablebits) - 1;

	/*
	 * Generic loop, with fastloop dispatch whenever enough input and output
	 * space remain.  The whole-match fastloops also require at least
	 * LITERAL_DUMMY_OFFSET + 1 bytes of output history so that literal
	 * dummy offsets of 128 or 129 pass decompress_fastloop_checked()'s
	 * offset check and read initialized bytes in bounds; FASTLOOP_SIMPLE
	 * does not perform dummy copies and can enter immediately.  If
	 * FASTLOOP_SIMPLE stops early on a match too close to the end of the
	 * buffer, decode that match here before retrying if bounds still
	 * permit.
	 */
	for (;;) {
		u32 idx, length, offset;
		u8 total;
		struct litlen_step step;
		const u8 *src;
		u8 *dst;

		if (in_next < in_fastloop_end &&
		    out_next < out_fastloop_end &&
		    (simple || out_next - (const u8 *)out >=
			       LITERAL_DUMMY_OFFSET + 1)) {
			struct fastloop_ctx ctx = {
				.out = out,
				.in_next = in_next,
				.out_next = out_next,
				.bitbuf = bitbuf,
				.bitsleft = (u8)bitsleft,
			};
			enum fastloop_result res;

			ASSERT(overread_count == 0);
			if (simple) {
				res = ADD_SUFFIX(decompress_fastloop_simple)(
					d, &ctx, in_fastloop_end,
					out_fastloop_end, litlen_tablemask);
				SAFETY_CHECK(res != FASTLOOP_BAD_DATA);
				goto fastloop_done;
			}
			if (out_next - (const u8 *)out <
			    DEFLATE_MAX_MATCH_OFFSET) {
				u8 * const checked_end =
					(out_fastloop_end - (u8 *)out >
					 DEFLATE_MAX_MATCH_OFFSET) ?
					(u8 *)out + DEFLATE_MAX_MATCH_OFFSET :
					out_fastloop_end;

				res = ADD_SUFFIX(decompress_fastloop_checked)(
						d, &ctx, in_fastloop_end,
						checked_end, litlen_tablemask);
				SAFETY_CHECK(res != FASTLOOP_BAD_DATA);
				if (res != FASTLOOP_BLOCK_NOT_DONE ||
				    ctx.in_next >= in_fastloop_end ||
				    ctx.out_next >= out_fastloop_end ||
				    ctx.out_next - (const u8 *)out <
				    DEFLATE_MAX_MATCH_OFFSET)
					goto fastloop_done;
			}
			res = ADD_SUFFIX(decompress_fastloop_unchecked)(
					d, &ctx, in_fastloop_end,
					out_fastloop_end, litlen_tablemask);
			ASSERT(res != FASTLOOP_BAD_DATA);
fastloop_done:
			in_next = ctx.in_next;
			out_next = ctx.out_next;
			bitbuf = ctx.bitbuf;
			bitsleft = ctx.bitsleft;
			if (res == FASTLOOP_BLOCK_DONE)
				goto block_done;
		}

		REFILL_BITS();
		idx = (u32)bitbuf & litlen_tablemask;
		total = d->u.fast.totals[idx];
		step = d->u.fast.steps[idx];

		if (total < LITLEN_TOTAL_EXCEPTIONAL) {
			/* Whole entry: 1-2 literals or complete short match */
			saved_bitbuf = bitbuf;
			bitbuf >>= total;
			bitsleft -= total;
			if (step.num_lits != 0) {
				if (unlikely((size_t)(out_end - out_next) <
					     step.num_lits))
					return LIBDEFLATE_INSUFFICIENT_SPACE;
				*out_next++ = (u8)step.low;
				if (step.num_lits == 2)
					*out_next++ = (u8)(step.low >> 8);
				continue;
			}
			length = step.output_len;
			offset = step.base +
				 ((u32)(saved_bitbuf >> step.shift) & step.low);
			if (unlikely(length > (size_t)(out_end - out_next)))
				return LIBDEFLATE_INSUFFICIENT_SPACE;
			SAFETY_CHECK(offset <=
				     (size_t)(out_next - (const u8 *)out));
			src = out_next - offset;
			dst = out_next;
			out_next += length;
			goto copy_match_generic;
		}

		if (unlikely(total == LITLEN_TOTAL_EXCEPTIONAL)) {
			if (step.subtable_bits == 0) {
				/* End of block */
				bitbuf >>= step.shift;
				bitsleft -= step.shift;
				goto block_done;
			}
			/* Subtable pointer */
			bitbuf >>= step.shift;
			bitsleft -= step.shift;
			entry = d->u.fast.subtables[step.base +
				EXTRACT_VARBITS(bitbuf, step.subtable_bits)];
			saved_bitbuf = bitbuf;
			bitbuf >>= entry & (BITBUF_NBITS - 1);
			bitsleft -= entry;
			if (entry & HUFFDEC_LITERAL) {
				if (unlikely(out_next == out_end))
					return LIBDEFLATE_INSUFFICIENT_SPACE;
				*out_next++ = entry >> HUFFDEC_LITERAL1_SHIFT;
				continue;
			}
			if (unlikely(entry & HUFFDEC_EXCEPTIONAL)) {
				ASSERT(entry & HUFFDEC_END_OF_BLOCK);
				goto block_done;
			}
			STATIC_ASSERT(LENGTH_MAXBITS < 32);
			length = (entry >> 16) +
				 (EXTRACT_VARBITS8(saved_bitbuf, entry) >>
				  ((entry >> 8) & 0x1F));
		} else {
			/* Split length entry in main table */
			u32 len_total = total - LITLEN_TOTAL_EXCEPTIONAL;

			length = step.base +
				 ((u32)(bitbuf >> step.shift) & step.low);
			bitbuf >>= len_total;
			bitsleft -= len_total;
		}
		if (unlikely(length > (size_t)(out_end - out_next)))
			return LIBDEFLATE_INSUFFICIENT_SPACE;

		if (!CAN_CONSUME(LENGTH_MAXBITS + OFFSET_MAXBITS))
			REFILL_BITS();
		entry = d->offset_decode_table[bitbuf & BITMASK(OFFSET_TABLEBITS)];
		if (unlikely(entry & HUFFDEC_EXCEPTIONAL)) {
			bitbuf >>= OFFSET_TABLEBITS;
			bitsleft -= OFFSET_TABLEBITS;
			entry = d->offset_decode_table[(entry >> 16) +
					EXTRACT_VARBITS(bitbuf, (entry >> 8) & 0x1F)];
			if (!CAN_CONSUME(OFFSET_MAXBITS))
				REFILL_BITS();
		}
		offset = entry >> 16;
		STATIC_ASSERT(OFFSET_MAXBITS < 32);
		offset += EXTRACT_VARBITS8(bitbuf, entry) >>
			  ((entry >> 8) & 0x1F);
		bitbuf >>= entry & (BITBUF_NBITS - 1);
		bitsleft -= entry;

		SAFETY_CHECK(offset <= (size_t)(out_next - (const u8 *)out));
		src = out_next - offset;
		dst = out_next;
		out_next += length;

copy_match_generic:
		STATIC_ASSERT(DEFLATE_MIN_MATCH_LEN == 3);
		*dst++ = *src++;
		*dst++ = *src++;
		do {
			*dst++ = *src++;
		} while (dst < out_next);
	}

block_done:
	/* Finished decoding a block */

	if (!is_final_block)
		goto next_block;

	/* That was the last block. */

	bitsleft = (u8)bitsleft;

	/*
	 * If any of the implicit appended zero bytes were consumed (not just
	 * refilled) before hitting end of stream, then the data is bad.
	 */
	SAFETY_CHECK(overread_count <= (bitsleft >> 3));

	/* Optionally return the actual number of bytes consumed. */
	if (actual_in_nbytes_ret) {
		/* Don't count bytes that were refilled but not consumed. */
		in_next -= (bitsleft >> 3) - overread_count;

		*actual_in_nbytes_ret = in_next - (u8 *)in;
	}

	/* Optionally return the actual number of bytes written. */
	if (actual_out_nbytes_ret) {
		*actual_out_nbytes_ret = out_next - (u8 *)out;
	} else {
		if (out_next != out_end)
			return LIBDEFLATE_SHORT_OUTPUT;
	}
	return LIBDEFLATE_SUCCESS;
}

#undef SUFFIX
#undef ATTRIBUTES
#undef EXTRACT_VARBITS
#undef EXTRACT_VARBITS8
#undef COPY_MATCH
