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

#ifndef COPY_SHORT
/*
 * Generic word-at-a-time implementation of COPY_SHORT() for platforms with
 * UNALIGNED_ACCESS_IS_FAST that do not define a SIMD override.  Copies
 * WHOLE_MATCH_MAX_LEN bytes for non-overlapping short matches and literal
 * dummy copies in WHOLE_STEP().
 */
static forceinline ATTRIBUTES void
ADD_SUFFIX(copy_short_generic)(u8 *dst, const u8 *src)
{
	unsigned i;

	STATIC_ASSERT(WHOLE_MATCH_MAX_LEN % WORDBYTES == 0);
	for (i = 0; i < WHOLE_MATCH_MAX_LEN; i += WORDBYTES)
		store_word_unaligned(load_word_unaligned(src + i), dst + i);
}
#  define COPY_SHORT	ADD_SUFFIX(copy_short_generic)
#endif

/*
 * Fill all compound litlen main-table entries (2-literal pairs and whole
 * matches) whose combined prefix length is 'total_cw_len', writing into
 * 'totals[0 .. (1 << total_cw_len) - 1]' and 'steps[0 .. (1 << total_cw_len) - 1]'.
 *
 * When this is called, the active table already contains all single-symbol
 * entries for codewords of length <= total_cw_len, and 'short_lits', 'cs', and
 * 'offset_syms' already record every eligible literal, short match run, and
 * short offset symbol of length < total_cw_len.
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
	ASSERT(total_cw_len <= LITLEN_TABLEBITS);

	/*
	 * Generate 2-literal entries for all (len1, len2) summing to
	 * 'total_cw_len'.  Loop over the 2nd literal on the outside so that
	 * 'cw2 << len1' and the high byte of 'low' are hoisted out of the inner
	 * loop over the 1st literal.
	 */
	if (total_cw_len >= 2 * min_lit_cw_len) {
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
					(lit2 & SHORT_LIT_CODEWORD_MASK) << len1;
				u16 low_hi = (u16)((lit2 >> 16) << 8);
				unsigned i1;

				for (i1 = s1; i1 < e1; i1++) {
					u32 lit1 = short_lits[i1];
					unsigned at = base_idx |
						(lit1 & SHORT_LIT_CODEWORD_MASK);

					totals[at] = (u8)total_cw_len;
					steps[at] = (struct litlen_step){
						.low    = low_hi | (u16)(lit1 >> 16),
						.base   = LITERAL_DUMMY_OFFSET,
						.before = LITERAL_BEFORE,
						.count  = 2,
						.run    = 0,
						.aux    = 2,
					};
				}
			}
		}
	}

	/*
	 * Generate single-lookup whole-match entries by combining each recorded
	 * short run (length + extra_val, length in 3..WHOLE_MATCH_MAX_LEN) with
	 * every offset symbol whose codeword length 'rest = total_cw_len -
	 * run.bits' and whose offset_base >= WHOLE_MATCH_MIN_DIST.
	 *
	 * Offset symbols within each length bucket are sorted by ascending sym
	 * (and hence non-decreasing offset_base), so walk backwards and stop as
	 * soon as offset_base < WHOLE_MATCH_MIN_DIST.
	 */
	if (offset_syms != NULL &&
	    total_cw_len >= cs->min_run_bits + offset_syms->min_cw_len) {
		unsigned r;

		for (r = 0; r < cs->num_runs; r++) {
			unsigned run_bits = cs->runs[r].bits;
			unsigned rest, s, i;
			u16 run_word;
			u8 run_bytes;

			if (run_bits >= total_cw_len)
				continue;
			rest = total_cw_len - run_bits;
			ASSERT(rest < LITLEN_TABLEBITS);
			s = offset_syms->start[rest];
			i = offset_syms->end[rest];
			if (i <= s)
				continue;
			run_word = cs->runs[r].word;
			run_bytes = cs->runs[r].bytes;
			do {
				u32 off_res = offset_decode_results[
					offset_syms->sym[--i]];
				u32 off_base = off_res >> 16;
				u32 off_extra;
				unsigned at;

				if (off_base < WHOLE_MATCH_MIN_DIST)
					break;
				off_extra = off_res & 0xFF;
				at = run_word |
				     ((unsigned)offset_syms->cw[i] << run_bits);
				totals[at] = (u8)(total_cw_len + off_extra);
				steps[at] = (struct litlen_step){
					.low    = (u16)BITMASK(off_extra),
					.base   = (u16)off_base,
					.before = (u8)total_cw_len,
					.count  = 0,
					.run    = run_bytes,
					.aux    = run_bytes,
				};
			} while (i > s);
		}
	}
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
 * If @offset_syms != NULL (when building the offset decode table for a block
 * that may use whole-match entries), also record all offset symbols whose
 * codeword length is < LITLEN_TABLEBITS in @offset_syms, grouped by length
 * and ordered by ascending symbol value.
 */
static ATTRIBUTES bool
ADD_SUFFIX(build_decode_table)(u32 decode_table[],
			       const u8 lens[],
			       const unsigned num_syms,
			       const u32 decode_results[],
			       const unsigned table_bits,
			       unsigned max_codeword_len,
			       u16 *sorted_syms,
			       struct offset_short_syms *offset_syms)
{
	union {
		u16 c[4];
		u64 w;
	} part_counts[DEFLATE_MAX_CODEWORD_LEN + 1];
	/* Initialized only to avoid a gcc -Wmaybe-uninitialized warning */
	u16 len_counts[DEFLATE_MAX_CODEWORD_LEN + 1] = { 0 };
	const unsigned part_len = num_syms / 4;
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
		/*
		 * Initialize empty so that an incomplete offset code (0 or 1
		 * symbol, which returns early below) simply produces no
		 * whole-match entries and decodes via offset_decode_table.
		 */
		memset(offset_syms->start, 0, sizeof(offset_syms->start));
		memset(offset_syms->end, 0, sizeof(offset_syms->end));
		offset_syms->min_cw_len = LITLEN_TABLEBITS;
	}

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

		/*
		 * The DEFLATE RFC explicitly allows the offset code to be
		 * incomplete in two cases: a code containing just 1 codeword,
		 * if that codeword has length 1; and a code containing no
		 * codewords.  Note: the list of offset codeword lengths is
		 * always nonempty, but lengths of 0 don't count as codewords.
		 *
		 * The RFC doesn't say whether the same cases are allowed for
		 * the litlen and pre codes.  It's actually impossible for no
		 * symbols to be used from these codes; however, it's
		 * technically possible for only one symbol to be used.  zlib
		 * allows 1 codeword for the litlen code, but not the precode.
		 * The RFC also doesn't say whether, when there is 1 codeword,
		 * that codeword is '0' or '1'.  zlib uses '0'.
		 *
		 * We accept what zlib accepts, plus a bit more.  First, we
		 * don't treat the precode more strictly than the litlen and
		 * offset codes.  There's no convincing reason to add a special
		 * case for the precode here.
		 *
		 * Second, we just map each allowed incomplete code to a complete
		 * code with only real symbols.  To do this, we choose a symbol,
		 * either the used symbol (for codes with 1 codeword) or an
		 * arbitrary symbol (for empty codes), and give it both
		 * codewords '0' and '1'.  zlib instead uses a special ERROR
		 * symbol in the part of the codespace the code doesn't use.
		 * However, having an ERROR symbol reduces the performance of
		 * the Huffman decoder, for no real benefit.  Our approach also
		 * avoids having to decide whether '0' or '1' is correct.
		 *
		 * Like zlib, we still reject all incomplete codes that contain
		 * more than 1 codeword or a codeword length greater than 1.
		 */
		if (codespace_used == 0) {
			sym = 0; /* arbitrary */
		} else {
			/*
			 * max_codeword_len is the longest length used, and an
			 * incomplete code whose codewords all have length 1 has
			 * exactly 1 codeword.
			 */
			if (max_codeword_len != 1)
				return false;
			sym = sorted_syms[0];
		}
		ASSERT(max_codeword_len == 1);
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
	 * consecutive but rather are spaced '2^len' entries apart.  To avoid
	 * strided stores, we incrementally double the table size: when
	 * processing codewords with length 'len', the table is treated as
	 * having only '2^len' entries, so each codeword uses just one entry.
	 * Then, each time 'len' is incremented, the first half is copied to
	 * the second half.  (Some copied entries may not have been initialized
	 * yet, which is harmless because a complete code guarantees they will
	 * be overwritten later.)
	 */
	codeword = 0;
	len = 1;
	while ((count = len_counts[len]) == 0)
		len++;
	cur_table_end = 1U << len;
	while (len <= table_bits) {
		if (offset_syms != NULL && len < LITLEN_TABLEBITS)
			offset_syms->start[len] = (u8)num_short_offs;

		do {
			unsigned bit;
			u32 entry;

			sym = *sorted_syms++;
			entry = make_decode_table_entry(decode_results, sym, len);
			decode_table[codeword] = entry;
			if (offset_syms != NULL && len < LITLEN_TABLEBITS) {
				ASSERT(num_short_offs < DEFLATE_NUM_OFFSET_SYMS);
				offset_syms->sym[num_short_offs] = (u8)sym;
				offset_syms->cw[num_short_offs] = (u16)codeword;
				num_short_offs++;
				if ((decode_results[sym] >> 16) >=
				    WHOLE_MATCH_MIN_DIST &&
				    len < offset_syms->min_cw_len)
					offset_syms->min_cw_len = (u8)len;
			}

			if (codeword == cur_table_end - 1) {
				if (offset_syms != NULL && len < LITLEN_TABLEBITS)
					offset_syms->end[len] = (u8)num_short_offs;
				for (; len < table_bits; len++) {
					memcpy(&decode_table[cur_table_end],
					       decode_table,
					       cur_table_end *
						sizeof(decode_table[0]));
					cur_table_end <<= 1;
				}
				return true;
			}
			/*
			 * Advance to the lexicographically next canonical
			 * codeword (bit-reversed): find the highest-order 0
			 * bit in 'codeword', set it, and clear any higher
			 * bits.  Flip the bits with 'cur_table_end - 1' so
			 * bsr32() finds the highest-order 0 bit.
			 */
			bit = 1U << bsr32(codeword ^ (cur_table_end - 1));
			codeword &= bit - 1;
			codeword |= bit;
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
	 * length runs into single-lookup whole-match entries in the litlen
	 * main table.
	 */
	cur_table_end = 1U << table_bits;
	subtable_prefix = -1;
	subtable_start = 0;
	if (offset_syms != NULL && len < LITLEN_TABLEBITS)
		offset_syms->start[len] = (u8)num_short_offs;
	for (;;) {
		u32 entry;
		unsigned i;
		unsigned stride;
		unsigned bit;

		/*
		 * Start a new subtable if the first 'table_bits' bits of the
		 * codeword don't match the prefix of the current subtable.
		 */
		if ((codeword & ((1U << table_bits) - 1)) != subtable_prefix) {
			subtable_prefix = (codeword & ((1U << table_bits) - 1));
			subtable_start = cur_table_end;
			/*
			 * Calculate the subtable length.  If the codeword has
			 * length 'table_bits + n', the subtable needs at least
			 * '2^n' entries, and more if fewer than '2^n' codewords
			 * of that length remain.  Because the Huffman code is
			 * complete, it will always be possible to fill the
			 * subtable eventually.
			 */
			subtable_bits = len - table_bits;
			codespace_used = count;
			while (codespace_used < (1U << subtable_bits)) {
				subtable_bits++;
				codespace_used = (codespace_used << 1) +
					len_counts[table_bits + subtable_bits];
			}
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

		sym = *sorted_syms++;
		if (offset_syms != NULL && len < LITLEN_TABLEBITS) {
			ASSERT(num_short_offs < DEFLATE_NUM_OFFSET_SYMS);
			offset_syms->sym[num_short_offs] = (u8)sym;
			offset_syms->cw[num_short_offs] = (u16)codeword;
			num_short_offs++;
			if ((decode_results[sym] >> 16) >=
			    WHOLE_MATCH_MIN_DIST &&
			    len < offset_syms->min_cw_len)
				offset_syms->min_cw_len = (u8)len;
		}
		entry = make_decode_table_entry(decode_results, sym,
						len - table_bits);
		i = subtable_start + (codeword >> table_bits);
		stride = 1U << (len - table_bits);
		do {
			decode_table[i] = entry;
			i += stride;
		} while (i < cur_table_end);

		if (codeword == (1U << len) - 1) {
			if (offset_syms != NULL && len < LITLEN_TABLEBITS)
				offset_syms->end[len] = (u8)num_short_offs;
			return true;
		}
		bit = 1U << bsr32(codeword ^ ((1U << len) - 1));
		codeword &= bit - 1;
		codeword |= bit;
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
static forceinline void
ADD_SUFFIX(make_litlen_main_entry)(unsigned sym, unsigned len,
				   u8 *total_ret, struct litlen_step *step_ret)
{
	if (sym < DEFLATE_NUM_LITERALS) {
		*total_ret = (u8)len;
		*step_ret = (struct litlen_step){
			.low    = (u16)sym,
			.base   = LITERAL_DUMMY_OFFSET,
			.before = LITERAL_BEFORE,
			.count  = 1,
			.run    = 0,
			.aux    = 1,
		};
	} else if (sym == DEFLATE_END_OF_BLOCK) {
		*total_ret = LITLEN_TOTAL_EXCEPTIONAL;
		*step_ret = (struct litlen_step){
			.low    = 0,
			.base   = 0,
			.before = (u8)len,
			.count  = 0,
			.run    = 0,
			.aux    = 0,
		};
	} else {
		u32 res = litlen_decode_results[sym];
		u32 base = res >> 16;
		u32 extra = res & 0xFF;

		*total_ret = (u8)(LITLEN_TOTAL_EXCEPTIONAL + len + extra);
		*step_ret = (struct litlen_step){
			.low    = (u16)BITMASK(extra),
			.base   = (u16)base,
			.before = (u8)len,
			.count  = 0,
			.run    = 0,
			.aux    = 0,
		};
	}
}

/* Build the decode table for the precode. */
static ATTRIBUTES bool
ADD_SUFFIX(build_precode_decode_table)(struct libdeflate_decompressor *d)
{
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
 * Build the SoA decode table (d->u.fast.{totals, steps, subtables}) for the
 * literal/length code.
 *
 * Main-table entries are filled using incremental table doubling (as in
 * build_decode_table()).  When @allow_compound is true, 2-literal and
 * whole-match compound entries are piggybacked onto the same doubling pass:
 * once the active table has size 2^L and all single-symbol codewords of
 * length <= L have been written, fill_compound_litlen_entries() overwrites the
 * replicated single-symbol entries at '(cw2 << len1) | cw1' (for 2-literal
 * pairs) and 'run_word | (off_cw << run_bits)' (for whole matches) whose
 * combined prefix length is L.  Later doublings up to 2^table_bits then
 * replicate the compound entries for free, and prefix-freeness of both Huffman
 * codes guarantees no collisions.
 *
 * All lengths in d->u.l.lens[] are consumed before writing to d->u.fast (which
 * aliases d->u.l.lens[]).  Returns %false if the lengths do not form a valid
 * Huffman code.
 */
static ATTRIBUTES bool
ADD_SUFFIX(build_litlen_decode_table)(
		struct libdeflate_decompressor *d,
		unsigned num_litlen_syms,
		bool is_dynamic,
		bool allow_compound,
		const struct offset_short_syms *offset_syms)
{
	const u8 * const lens = d->u.l.lens;
	u8 * const totals = d->u.fast.totals;
	struct litlen_step * const steps = d->u.fast.steps;
	u32 * const subtables = d->u.fast.subtables;
	u16 *sorted_syms = d->sorted_syms;
	union {
		u16 c[4];
		u64 w;
	} part_counts[DEFLATE_MAX_CODEWORD_LEN + 1];
	u16 len_counts[DEFLATE_MAX_CODEWORD_LEN + 1] = { 0 };
	const unsigned part_len = num_litlen_syms / 4;
	unsigned eob_len = lens[DEFLATE_END_OF_BLOCK];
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
	unsigned max_run_bits = 0;

	STATIC_ASSERT((BITBUF_NBITS >= 64 && LITLEN_TABLEBITS == 12) ||
		      (BITBUF_NBITS < 64 && LITLEN_TABLEBITS == 11));
	STATIC_ASSERT(sizeof(struct litlen_step) == 8);
	STATIC_ASSERT(LITLEN_SUBTABLE_ENOUGH >= DEFLATE_NUM_LITERALS);
	STATIC_ASSERT(LITLEN_SUBTABLE_ENOUGH == 342);
	STATIC_ASSERT(ARRAY_LEN(litlen_decode_results) ==
		      DEFLATE_NUM_LITLEN_SYMS);
	STATIC_ASSERT(LENGTH_MAXBITS < BITBUF_NBITS);
	STATIC_ASSERT(WHOLE_MATCH_MAX_BITS < LITLEN_TOTAL_EXCEPTIONAL);

	/*
	 * For dynamic blocks, use the EOB codeword length (lens[256]) to
	 * estimate block size so small blocks inside larger streams don't pay
	 * to build a full 12-bit compound table.  Never cap below
	 * LITLEN_MIN_TABLEBITS (9), in case an encoder assigns an artificially
	 * short EOB codeword (and because LITLEN_SUBTABLE_ENOUGH assumes
	 * table_bits >= 9 whenever subtables are needed).
	 */
	if (is_dynamic) {
		if (eob_len < COMPOUND_LITLEN_MIN_EOB_LEN)
			allow_compound = false;
		max_table_bits = MAX((unsigned)LITLEN_MIN_TABLEBITS,
				     eob_len + 1U);
		max_table_bits = MIN(max_table_bits,
				     allow_compound ?
				     (unsigned)LITLEN_TABLEBITS :
				     (unsigned)LITLEN_SMALL_TABLEBITS);
	} else {
		max_table_bits = allow_compound ?
				 (unsigned)LITLEN_TABLEBITS :
				 (unsigned)LITLEN_SMALL_TABLEBITS;
	}
	if (!allow_compound)
		offset_syms = NULL;

	/* Count how many codewords have each length, including 0. */
	memset(part_counts, 0, sizeof(part_counts));
	for (sym = 0; sym < part_len; sym++) {
		part_counts[lens[0 * part_len + sym]].c[0]++;
		part_counts[lens[1 * part_len + sym]].c[1]++;
		part_counts[lens[2 * part_len + sym]].c[2]++;
		part_counts[lens[3 * part_len + sym]].c[3]++;
	}
	for (sym = 4 * part_len; sym < num_litlen_syms; sym++)
		part_counts[lens[sym]].c[3]++;

	while (max_codeword_len > 1 && part_counts[max_codeword_len].w == 0)
		max_codeword_len--;

	codespace_used = 0;
	{
		unsigned a = part_counts[0].c[0];
		unsigned b = part_counts[0].c[1];
		unsigned c = part_counts[0].c[2];
		unsigned d_cnt = part_counts[0].c[3];

		part_counts[0].c[0] = 0;
		part_counts[0].c[1] = a;
		part_counts[0].c[2] = a + b;
		part_counts[0].c[3] = a + b + c;
		len_counts[0] = a + b + c + d_cnt;
		count = len_counts[0];
	}
	for (len = 1; len <= max_codeword_len; len++) {
		unsigned a = part_counts[len].c[0];
		unsigned b = part_counts[len].c[1];
		unsigned c = part_counts[len].c[2];
		unsigned d_cnt = part_counts[len].c[3];

		part_counts[len].c[0] = count;
		part_counts[len].c[1] = count + a;
		part_counts[len].c[2] = count + a + b;
		part_counts[len].c[3] = count + a + b + c;
		len_counts[len] = a + b + c + d_cnt;
		count += len_counts[len];
		codespace_used = (codespace_used << 1) + len_counts[len];
	}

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
	for (sym = 4 * part_len; sym < num_litlen_syms; sym++)
		sorted_syms[part_counts[lens[sym]].c[3]++] = sym;
	sorted_syms += len_counts[0]; /* Skip unused symbols */

	/* lens[] is done being used, so we can write to d->u.fast now. */

	if (unlikely(codespace_used > (1U << max_codeword_len)))
		return false;

	if (unlikely(codespace_used < (1U << max_codeword_len))) {
		/* See build_decode_table() for incomplete-code handling. */
		u8 total;
		struct litlen_step step;

		if (codespace_used == 0) {
			sym = 0;
		} else {
			if (max_codeword_len != 1)
				return false;
			sym = sorted_syms[0];
		}
		d->litlen_tablebits = 1;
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
		u32 run_bits_mask = 0;
		u32 off_cw_len_mask = 0;
		unsigned min_lit_cw_len = LITLEN_TABLEBITS + 1;
		unsigned min_run_bits = LITLEN_TABLEBITS + 1;
		unsigned min_off_cw_len = offset_syms != NULL ?
					  offset_syms->min_cw_len :
					  LITLEN_TABLEBITS;
		unsigned l;
		bool have_lits, have_runs;

		if (offset_syms != NULL && min_off_cw_len < table_bits) {
			/*
			 * Each bucket is sorted by ascending symbol value, so
			 * checking only the last entry (e - 1) tests whether
			 * any offset in bucket 'l' has offset_base >=
			 * WHOLE_MATCH_MIN_DIST.
			 */
			for (l = min_off_cw_len; l < table_bits; l++) {
				unsigned e = offset_syms->end[l];

				if (e > offset_syms->start[l] &&
				    (offset_decode_results[
					offset_syms->sym[e - 1]] >> 16) >=
				    WHOLE_MATCH_MIN_DIST)
					off_cw_len_mask |= 1U << l;
			}
		}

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
						unsigned rb;

						if (s < DEFLATE_FIRST_LEN_SYM)
							break;
						res = litlen_decode_results[s];
						if ((res >> 16) >
						    WHOLE_MATCH_MAX_LEN)
							continue;
						rb = l + (res & 0xFF);
						if (rb + min_off_cw_len <=
						    table_bits)
							run_bits_mask |= 1U << rb;
					}
				}
				sym_idx = e;
			}
		}
		if (lit_cw_len_mask != 0)
			min_lit_cw_len = bsf32(lit_cw_len_mask);
		if (run_bits_mask != 0)
			min_run_bits = bsf32(run_bits_mask);

		have_lits = (lit_cw_len_mask != 0 &&
			     2 * min_lit_cw_len <= table_bits);
		have_runs = (run_bits_mask != 0);

		if (have_lits || have_runs) {
			if (max_codeword_len < table_bits) {
				/*
				 * Shrink 'table_bits' to
				 * max(max_codeword_len, longest_compound) to
				 * avoid unnecessary table doublings.  Because
				 * max_codeword_len < table_bits, no subtables
				 * will be needed even if 'table_bits' shrinks
				 * below LITLEN_MIN_TABLEBITS.
				 */
				unsigned min_table_bits = max_codeword_len;

				if (have_lits) {
					u32 m = lit_cw_len_mask;

					do {
						unsigned l1 = bsf32(m);
						u32 pm;

						if (l1 + min_lit_cw_len >
						    table_bits)
							break;
						pm = lit_cw_len_mask &
						     ((2U << (table_bits - l1)) - 1);
						ASSERT(pm != 0);
						min_table_bits = MAX(
							min_table_bits,
							l1 + bsr32(pm));
						m &= m - 1;
					} while (m != 0);
				}
				if (have_runs) {
					u32 m = run_bits_mask;

					do {
						unsigned rb = bsf32(m);
						u32 pm = off_cw_len_mask &
							 ((2U << (table_bits - rb)) - 1);

						ASSERT(pm != 0);
						min_table_bits = MAX(
							min_table_bits,
							rb + bsr32(pm));
						m &= m - 1;
					} while (m != 0);
				}
				table_bits = min_table_bits;
			}
			min_compound_cw_len = MIN(
				have_lits ? 2 * min_lit_cw_len :
					    (unsigned)LITLEN_TABLEBITS + 1,
				have_runs ? min_run_bits + min_off_cw_len :
					    (unsigned)LITLEN_TABLEBITS + 1);
			if (have_lits) {
				max_short_lit_cw_len = table_bits - min_lit_cw_len;
				/*
				 * Alias short_lits[] to d->u.fast.subtables[],
				 * which is unused until main-table building
				 * finishes and holds >= 256 u32 entries.
				 */
				short_lits = subtables;
			}
			if (have_runs)
				max_run_bits = table_bits - min_off_cw_len;
			else
				offset_syms = NULL;
			cs.num_runs = 0;
			cs.min_lit_cw_len = have_lits ? min_lit_cw_len :
					    LITLEN_TABLEBITS + 1;
			cs.min_run_bits = have_runs ? min_run_bits :
					  LITLEN_TABLEBITS + 1;
			memset(cs.lit_start, 0, sizeof(cs.lit_start));
			memset(cs.lit_end, 0, sizeof(cs.lit_end));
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

	cur_table_end = 1U << len;
	while (len <= table_bits) {
		if (len <= max_short_lit_cw_len)
			cs.lit_start[len] = (u16)num_short_lits;

		do {
			unsigned bit;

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
			} else if (len <= max_run_bits &&
				   sym >= DEFLATE_FIRST_LEN_SYM) {
				/*
				 * Record each concrete short run (length
				 * 3..WHOLE_MATCH_MAX_LEN) whose combined
				 * length + extra bits can pair with an offset
				 * codeword in 'table_bits'.  Because every
				 * offset codeword has length >= 1, 'len <= rb
				 * < total_cw_len', so all runs needed at level
				 * 'total_cw_len' are recorded before
				 * fill_compound_litlen_entries() runs.
				 */
				u32 res = litlen_decode_results[sym];
				u32 base = res >> 16;

				if (base <= WHOLE_MATCH_MAX_LEN) {
					u32 extra_bits = res & 0xFF;
					u32 rb = len + extra_bits;

					if (rb <= max_run_bits) {
						u32 ev;

						for (ev = 0;
						     ev < (1U << extra_bits);
						     ev++) {
							u32 rbytes = base + ev;

							if (rbytes > WHOLE_MATCH_MAX_LEN)
								break;
							ASSERT(cs.num_runs < MAX_WHOLE_RUNS);
							cs.runs[cs.num_runs++] =
								(struct whole_run){
									.word  = (u16)(codeword | (ev << len)),
									.bits  = (u8)rb,
									.bytes = (u8)rbytes,
								};
						}
					}
				}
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
					       cur_table_end * sizeof(totals[0]));
					memcpy(&steps[cur_table_end], steps,
					       cur_table_end * sizeof(steps[0]));
					cur_table_end <<= 1;
					if (len + 1 >= min_compound_cw_len)
						ADD_SUFFIX(fill_compound_litlen_entries)(
							totals, steps, short_lits,
							&cs, offset_syms, len + 1);
				}
				return true;
			}
			bit = 1U << bsr32(codeword ^ (cur_table_end - 1));
			codeword &= bit - 1;
			codeword |= bit;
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
	subtable_prefix = -1;
	subtable_start = 0;
	for (;;) {
		u32 entry;
		unsigned i;
		unsigned stride;
		unsigned bit;

		if ((codeword & ((1U << table_bits) - 1)) != subtable_prefix) {
			subtable_prefix = codeword & ((1U << table_bits) - 1);
			subtable_start = subtable_cur;
			subtable_bits = len - table_bits;
			codespace_used = count;
			while (codespace_used < (1U << subtable_bits)) {
				subtable_bits++;
				codespace_used = (codespace_used << 1) +
					len_counts[table_bits + subtable_bits];
			}
			subtable_cur = subtable_start + (1U << subtable_bits);
			ASSERT(subtable_cur <= LITLEN_SUBTABLE_ENOUGH);

			totals[subtable_prefix] = LITLEN_TOTAL_EXCEPTIONAL;
			steps[subtable_prefix] = (struct litlen_step){
				.low    = 0,
				.base   = (u16)subtable_start,
				.before = (u8)table_bits,
				.count  = 0,
				.run    = 0,
				.aux    = (u8)subtable_bits,
			};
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
		bit = 1U << bsr32(codeword ^ ((1U << len) - 1));
		codeword &= bit - 1;
		codeword |= bit;
		count--;
		while (count == 0)
			count = len_counts[++len];
	}
}

/* Build the decode table for the offset code. */
static ATTRIBUTES bool
ADD_SUFFIX(build_offset_decode_table)(struct libdeflate_decompressor *d,
				      unsigned num_litlen_syms,
				      unsigned num_offset_syms,
				      struct offset_short_syms *offset_syms)
{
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
 * Execute one branchless "whole" step: 1-2 literals or a complete
 * non-overlapping short match (length 3..WHOLE_MATCH_MAX_LEN, offset >=
 * WHOLE_MATCH_MIN_DIST).
 *
 * When UNALIGNED_ACCESS_IS_FAST:
 *   1. Advance bitbuf and preload next_idx / totals[next_idx] first so the
 *      serial bit-decoding recurrence hides behind the payload load and copy.
 *   2. Compute 'offset' uniformly.  For literals, step.before == BITBUF_NBITS
 *      - 1 yields 0 or 1, giving a dummy offset of 128 or 129.  When
 *      'chk_offset' is true, 'offset <= out_next - ctx->out' always passes for
 *      literals (since history >= 129) and validates whole-match offsets.
 *   3. Store step.low at out_next, then run COPY_SHORT() at out_next +
 *      step.count.  For matches (count == 0), this overwrites the 2 dummy
 *      bytes with the match; for literals (count == 1 or 2), it performs a
 *      harmless 16-byte copy past the literals from 128..129 bytes back.
 *   4. Advance out_next by step.aux (count + run).
 *
 * On strict-alignment platforms, literals skip the dummy copy.
 */
#define WHOLE_STEP(chk_offset, do_preload)				\
do {									\
	struct litlen_step step;					\
	u32 offset;							\
	u32 next_idx = 0;						\
	u8 next_total = 0;						\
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
			 ((u32)(saved_bitbuf >> step.before) &		\
			  step.low);					\
		if (chk_offset)						\
			FASTLOOP_SAFETY_CHECK(offset <=			\
					      out_next - ctx->out);	\
		put_unaligned_le16(step.low, out_next);			\
		COPY_SHORT(out_next + step.count,			\
			   out_next + step.count - offset);		\
		out_next += step.aux;					\
	} else {							\
		if (step.run == 0) {					\
			out_next[0] = (u8)step.low;			\
			if (step.count == 2)				\
				out_next[1] = (u8)(step.low >> 8);	\
			out_next += step.count;				\
		} else {						\
			offset = step.base +				\
				 ((u32)(saved_bitbuf >> step.before) &	\
				  step.low);				\
			if (chk_offset)					\
				FASTLOOP_SAFETY_CHECK(offset <=		\
						      out_next - ctx->out); \
			memcpy(out_next, out_next - offset, step.run);	\
			out_next += step.run;				\
		}							\
	}								\
									\
	if (do_preload) {						\
		idx = next_idx;						\
		total = next_total;					\
	}								\
} while (0)

/*
 * Shared body of the fastloop for decoding literals and matches.  It does
 * bounds checks on in_next and out_next in the loop conditions so that
 * additional bounds checks aren't needed inside the loop body.
 *
 * Instantiated into two dedicated non-inline functions to keep register
 * allocation clean and avoid checking 'offset <= out_next - ctx->out' once at
 * least DEFLATE_MAX_MATCH_OFFSET (32768) bytes have already been decompressed:
 *
 * - decompress_fastloop_checked(): check_offset == true (first 32 KiB)
 * - decompress_fastloop_unchecked(): check_offset == false (past 32 KiB)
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
				     const bool check_offset)
{
	const u8 * const totals = d->u.fast.totals;
	const struct litlen_step * const steps = d->u.fast.steps;
	const u8 * restrict in_next = ctx->in_next;
	u8 * restrict out_next = ctx->out_next;
	bitbuf_t bitbuf = ctx->bitbuf;
	bitbuf_t saved_bitbuf;
	u32 bitsleft = ctx->bitsleft;
	u32 idx = 0;
	u8 total = 0;
	enum fastloop_result res = FASTLOOP_BLOCK_NOT_DONE;

	STATIC_ASSERT(CAN_CONSUME(WHOLE_MATCH_MAX_BITS));
	STATIC_ASSERT(2 * WHOLE_MATCH_MAX_LEN + 2 <= FASTLOOP_MAX_BYTES_WRITTEN);
	STATIC_ASSERT(24577 + BITMASK(DEFLATE_MAX_EXTRA_OFFSET_BITS) ==
		      DEFLATE_MAX_MATCH_OFFSET);
	ASSERT(bitsleft <= MAX_BITSLEFT);
	ASSERT(out_next - ctx->out >= LITERAL_DUMMY_OFFSET + 1);

	/*
	 * On 64-bit, preload idx/total before the loop so each iteration's
	 * next lookup overlaps with the refill and copy.  On iteration 1, the
	 * top-of-loop refill is a harmless no-op because bitsleft is already
	 * >= CONSUMABLE_NBITS; placing it at the top avoids duplicating
	 * refills at the end of each path.  On 32-bit, load idx/total after
	 * the top-of-loop refill.
	 */
#define PRELOAD_LITLEN \
	CAN_CONSUME_AND_THEN_PRELOAD(WHOLE_MATCH_MAX_BITS, LITLEN_TABLEBITS)

	if (PRELOAD_LITLEN) {
		REFILL_BITS_IN_FASTLOOP();
		idx = (u32)bitbuf & litlen_tablemask;
		total = totals[idx];
	}
	do {
		REFILL_BITS_IN_FASTLOOP();
		if (!PRELOAD_LITLEN) {
			idx = (u32)bitbuf & litlen_tablemask;
			total = totals[idx];
		}

		if (likely(total < LITLEN_TOTAL_EXCEPTIONAL)) {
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
			continue;
		}
		if (unlikely(total == LITLEN_TOTAL_EXCEPTIONAL)) {
			if (steps[idx].aux == 0) {
				/* End of block */
				bitbuf >>= steps[idx].before;
				bitsleft -= steps[idx].before;
				res = FASTLOOP_BLOCK_DONE;
			} else {
				/*
				 * Litlen subtable pointer: handle outside the
				 * fastloop to keep fastloop code size and
				 * register pressure down on this rare path.
				 * Leave bitbuf and bitsleft untouched so the
				 * outer generic loop falls through and decodes
				 * the subtable entry.
				 */
				res = FASTLOOP_SUBTABLE;
			}
			break;
		}

		/* Split match: length in steps[idx], offset in offset_decode_table */
		{
			u32 len_total = total - LITLEN_TOTAL_EXCEPTIONAL;
			struct litlen_step s = steps[idx];
			u32 length = s.base +
				     ((u32)(bitbuf >> s.before) & s.low);
			u32 off_entry, offset;
			const u8 *src;
			u8 *dst;

			bitbuf >>= len_total;
			bitsleft -= len_total;

			/*
			 * On 64-bit, the top-of-loop refill covers split
			 * length (<= 17), full offset (<= 28), and next litlen
			 * preload (<= 12), so neither refill below runs.  On
			 * 32-bit, refill before the offset lookup and again
			 * after an offset subtable lookup.
			 */
			if (!CAN_CONSUME_AND_THEN_PRELOAD(
					LENGTH_MAXFASTBITS + OFFSET_MAXBITS,
					LITLEN_TABLEBITS))
				REFILL_BITS_IN_FASTLOOP();
			off_entry = d->offset_decode_table[
				(u32)bitbuf & BITMASK(OFFSET_TABLEBITS)];
			if (unlikely(off_entry & HUFFDEC_EXCEPTIONAL)) {
				bitbuf >>= OFFSET_TABLEBITS;
				bitsleft -= OFFSET_TABLEBITS;
				off_entry = d->offset_decode_table[
					(off_entry >> 16) +
					EXTRACT_VARBITS(bitbuf,
							(off_entry >> 8) & 0x1F)];
				if (!CAN_CONSUME(OFFSET_MAXBITS))
					REFILL_BITS_IN_FASTLOOP();
			}
			saved_bitbuf = bitbuf;
			bitbuf >>= off_entry & (BITBUF_NBITS - 1);
			bitsleft -= (u8)off_entry; /* keep bitsleft exact */
			offset = (off_entry >> 16) +
				 (EXTRACT_VARBITS8(saved_bitbuf, off_entry) >>
				  ((off_entry >> 8) & 0x1F));
			/*
			 * Validate the match offset.  Because every entry in
			 * offset_decode_results[] (including the unused symbols
			 * 30 and 31) produces an offset in [1,
			 * DEFLATE_MAX_MATCH_OFFSET], this check is guaranteed
			 * to pass once at least DEFLATE_MAX_MATCH_OFFSET bytes
			 * have been written to 'out'.
			 */
			if (check_offset) {
				FASTLOOP_SAFETY_CHECK(offset <=
						      out_next - ctx->out);
			} else {
				ASSERT(offset >= 1 &&
				       offset <= DEFLATE_MAX_MATCH_OFFSET);
				ASSERT(out_next - ctx->out >=
				       DEFLATE_MAX_MATCH_OFFSET);
			}

			/*
			 * Preload the next iteration's litlen index and bit
			 * total before copying the match so the L1 load
			 * overlaps with match copying.
			 */
			if (PRELOAD_LITLEN) {
				idx = (u32)bitbuf & litlen_tablemask;
				total = totals[idx];
			}

			src = out_next - offset;
			dst = out_next;
			out_next += length;

			/*
			 * Copy the match using SIMD instructions if available,
			 * otherwise using word loads/stores if
			 * UNALIGNED_ACCESS_IS_FAST, otherwise byte-by-byte.
			 * Up to FASTLOOP_MAX_MATCH_OVERRUN bytes past the end
			 * of the match may be overwritten.
			 */
#ifdef COPY_MATCH
			COPY_MATCH(dst, src, offset, out_next);
#else
			STATIC_ASSERT(FASTLOOP_MAX_MATCH_OVERRUN >=
				      5 * WORDBYTES - 1);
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
				 * offset == 1 is run-length encoding, which is
				 * common and worth handling specially.
				 * Broadcast the single byte across a word via
				 * multiplication; copy 4 words per iteration
				 * so auto-vectorization stays aligned to 16 B.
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
				 * 2 <= offset < WORDBYTES: load one word 'v'
				 * whose first 'offset' bytes hold the
				 * repeating pattern, then store 'v' at stride
				 * 'offset' to avoid per-step reloads and
				 * store-to-load forwarding stalls.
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
		}
	} while (in_next < in_fastloop_end && out_next < out_fastloop_end);

#undef PRELOAD_LITLEN
	ctx->in_next = in_next;
	ctx->out_next = out_next;
	ctx->bitbuf = bitbuf;
	ctx->bitsleft = bitsleft;
	return res;
}
#undef WHOLE_STEP

static NOINLINE ATTRIBUTES enum fastloop_result
ADD_SUFFIX(decompress_fastloop_checked)(struct libdeflate_decompressor * restrict d,
					struct fastloop_ctx * restrict ctx,
					const u8 * const in_fastloop_end,
					u8 * const out_fastloop_end,
					const u32 litlen_tablemask)
{
	return ADD_SUFFIX(decompress_fastloop_body)(d, ctx, in_fastloop_end,
						    out_fastloop_end,
						    litlen_tablemask, true);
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
						    litlen_tablemask, false);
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
	u8 * const out_fastloop_end =
		out_end - MIN(out_nbytes_avail, FASTLOOP_MAX_BYTES_WRITTEN);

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

		{
			bool want_compound =
				in_next < in_fastloop_end &&
				out_end - out_next >= COMPOUND_LITLEN_MIN_OUT_BYTES;
			u8 want_state = want_compound ?
					STATIC_CODES_COMPOUND :
					STATIC_CODES_SMALL;

			/*
			 * Reuse cached static tables if they are at least as
			 * capable as requested (compound tables also work in
			 * the generic loop for small blocks).  Setting
			 * static_codes_state before building is safe because
			 * the hardcoded static codeword lengths always succeed.
			 */
			if (d->static_codes_state >= want_state)
				goto have_decode_tables;
			d->static_codes_state = want_state;
		}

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

	/*
	 * Decompressing a Huffman block (either dynamic or static).
	 *
	 * Check the dynamic-block EOB-length gate here too so we skip
	 * capturing short offsets in build_offset_decode_table() when compound
	 * entries won't be built.  Static blocks skip the EOB gate because
	 * their EOB codeword is 7 bits, yet 7-bit length + 5-bit offset still
	 * fits in LITLEN_TABLEBITS (12) on 64-bit platforms.
	 */
	{
		bool is_dynamic =
			(block_type == DEFLATE_BLOCKTYPE_DYNAMIC_HUFFMAN);
		bool allow_compound =
			in_next < in_fastloop_end &&
			out_end - out_next >= COMPOUND_LITLEN_MIN_OUT_BYTES &&
			(!is_dynamic ||
			 d->u.l.lens[DEFLATE_END_OF_BLOCK] >=
			 COMPOUND_LITLEN_MIN_EOB_LEN);
		struct offset_short_syms offset_syms;

		STATIC_ASSERT(COMPOUND_LITLEN_MIN_OUT_BYTES >
			      FASTLOOP_MAX_BYTES_WRITTEN);
		SAFETY_CHECK(ADD_SUFFIX(build_offset_decode_table)(
				d, num_litlen_syms, num_offset_syms,
				allow_compound ? &offset_syms : NULL));
		SAFETY_CHECK(ADD_SUFFIX(build_litlen_decode_table)(
				d, num_litlen_syms, is_dynamic, allow_compound,
				allow_compound ? &offset_syms : NULL));
	}
have_decode_tables:
	litlen_tablemask = ((u32)1 << d->litlen_tablebits) - 1;

	/*
	 * Generic loop, with fastloop dispatch whenever we have enough output
	 * history (>= LITERAL_DUMMY_OFFSET + 1 bytes so literal dummy offsets
	 * stay in bounds and read initialized bytes) and enough remaining
	 * input and output space.  If the fastloop returns early on a litlen
	 * subtable pointer, we decode that one symbol here and re-enter the
	 * fastloop on the next iteration if bounds still permit.
	 */
	for (;;) {
		u32 idx, length, offset;
		u8 total;
		struct litlen_step step;
		const u8 *src;
		u8 *dst;

		if (in_next < in_fastloop_end &&
		    out_next < out_fastloop_end &&
		    out_next - (const u8 *)out >= LITERAL_DUMMY_OFFSET + 1) {
			struct fastloop_ctx ctx = {
				.out = out,
				.in_next = in_next,
				.out_next = out_next,
				.bitbuf = bitbuf,
				.bitsleft = (u8)bitsleft,
			};
			enum fastloop_result res;

			ASSERT(overread_count == 0);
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
			/* Whole entry: 1-2 literals or a complete short match */
			saved_bitbuf = bitbuf;
			bitbuf >>= total;
			bitsleft -= total;
			if (step.run == 0) {
				if (unlikely(out_next == out_end))
					return LIBDEFLATE_INSUFFICIENT_SPACE;
				*out_next++ = (u8)step.low;
				if (step.count == 2) {
					if (unlikely(out_next == out_end))
						return LIBDEFLATE_INSUFFICIENT_SPACE;
					*out_next++ = (u8)(step.low >> 8);
				}
				continue;
			}
			length = step.run;
			offset = step.base +
				 ((u32)(saved_bitbuf >> step.before) & step.low);
			if (unlikely(length > out_end - out_next))
				return LIBDEFLATE_INSUFFICIENT_SPACE;
			SAFETY_CHECK(offset <= out_next - (const u8 *)out);
			src = out_next - offset;
			dst = out_next;
			out_next += length;
			goto copy_match_generic;
		}

		if (unlikely(total == LITLEN_TOTAL_EXCEPTIONAL)) {
			if (step.aux == 0) {
				/* End of block */
				bitbuf >>= step.before;
				bitsleft -= step.before;
				goto block_done;
			}
			/* Subtable pointer */
			bitbuf >>= step.before;
			bitsleft -= step.before;
			entry = d->u.fast.subtables[
				step.base + EXTRACT_VARBITS(bitbuf, step.aux)];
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
			length = (entry >> 16) +
				 (EXTRACT_VARBITS8(saved_bitbuf, entry) >>
				  ((entry >> 8) & 0x1F));
		} else {
			/* Split length entry in main table */
			u32 len_total = total - LITLEN_TOTAL_EXCEPTIONAL;

			length = step.base +
				 ((u32)(bitbuf >> step.before) & step.low);
			bitbuf >>= len_total;
			bitsleft -= len_total;
		}
		if (unlikely(length > out_end - out_next))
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

		SAFETY_CHECK(offset <= out_next - (const u8 *)out);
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
#undef COPY_SHORT
