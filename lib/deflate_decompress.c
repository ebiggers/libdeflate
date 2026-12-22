/*
 * deflate_decompress.c - a decompressor for DEFLATE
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
 * This is a highly optimized DEFLATE decompressor.  It is much faster than
 * vanilla zlib, typically over 3 times as fast, though results vary by CPU.
 *
 * Why this is faster than vanilla zlib:
 *
 * - Word accesses rather than byte accesses when reading input
 * - Word accesses rather than byte accesses when copying matches
 * - Faster Huffman decoding combined with various DEFLATE-specific tricks,
 *   including decoding 2 literals or a whole short match with a single
 *   table lookup when they fit in the table
 * - Larger bitbuffer variable that doesn't need to be refilled as often
 * - Other optimizations to remove unnecessary branches
 * - Only full-buffer decompression is supported, so the code doesn't need to
 *   support stopping and resuming decompression.
 * - On x86, a version of the decompression routine is compiled with BMI2,
 *   BMI, LZCNT, and SSSE3 enabled and is used automatically at runtime when
 *   supported.  On arm64, a version with NEON match copying is used.
 */

#include "lib_common.h"
#include "deflate_constants.h"

/*
 * If the expression passed to SAFETY_CHECK() evaluates to false, then the
 * decompression routine immediately returns LIBDEFLATE_BAD_DATA, indicating the
 * compressed data is invalid.  FASTLOOP_SAFETY_CHECK() does the same in the
 * fastloop function(s), returning FASTLOOP_BAD_DATA.
 *
 * Theoretically, these checks could be disabled for specialized applications
 * where all input to the decompressor will be trusted.
 */
#if 0
#  pragma message("UNSAFE DECOMPRESSION IS ENABLED. THIS MUST ONLY BE USED IF THE DECOMPRESSOR INPUT WILL ALWAYS BE TRUSTED!")
#  define SAFETY_CHECK(expr)		(void)(expr)
#  define FASTLOOP_SAFETY_CHECK(expr)	(void)(expr)
#else
#  define SAFETY_CHECK(expr)		if (unlikely(!(expr))) return LIBDEFLATE_BAD_DATA
#  define FASTLOOP_SAFETY_CHECK(expr)	if (unlikely(!(expr))) return FASTLOOP_BAD_DATA
#endif

/*****************************************************************************
 *				Input bitstream                              *
 *****************************************************************************/

/*
 * The state of the "input bitstream" consists of the following variables:
 *
 *	- in_next: a pointer to the next unread byte in the input buffer
 *
 *	- in_end: a pointer to just past the end of the input buffer
 *
 *	- bitbuf: a word-sized variable containing bits that have been read from
 *		  the input buffer or from the implicit appended zero bytes
 *
 *	- bitsleft: the number of bits in 'bitbuf' available to be consumed.
 *		    After REFILL_BITS_BRANCHLESS(), 'bitbuf' can actually
 *		    contain more bits than this.  However, only the bits counted
 *		    by 'bitsleft' can actually be consumed; the rest can only be
 *		    used for preloading.
 *
 *		    As a micro-optimization, we allow bits 8 and higher of
 *		    'bitsleft' to contain garbage.  When consuming the bits
 *		    associated with a decode table entry, this allows us to do
 *		    'bitsleft -= entry' instead of 'bitsleft -= (u8)entry'.
 *		    On some CPUs, this helps reduce instruction dependencies.
 *		    This does have the disadvantage that 'bitsleft' sometimes
 *		    needs to be cast to 'u8', such as when it's used as a shift
 *		    amount in REFILL_BITS_BRANCHLESS().  But that one happens
 *		    for free since most CPUs ignore high bits in shift amounts.
 *
 *		    The fastloop instead keeps 'bitsleft' exact to avoid a
 *		    zero-extension on each refill.
 *
 *	- overread_count: the total number of implicit appended zero bytes that
 *			  have been loaded into the bitbuffer, including any
 *			  counted by 'bitsleft' and any already consumed
 */

/*
 * The type for the bitbuffer variable ('bitbuf' described above).  For best
 * performance, this should have size equal to a machine word.
 *
 * 64-bit platforms have a significant advantage: they get a bigger bitbuffer
 * which they don't have to refill as often.
 */
typedef machine_word_t bitbuf_t;
#define BITBUF_NBITS	(8 * (int)sizeof(bitbuf_t))

/* BITMASK(n) returns a bitmask of length 'n'. */
#define BITMASK(n)	(((bitbuf_t)1 << (n)) - 1)

/*
 * MAX_BITSLEFT is the maximum number of consumable bits, i.e. the maximum value
 * of '(u8)bitsleft'.  This is the size of the bitbuffer variable, minus 1 if
 * the branchless refill method is being used (see REFILL_BITS_BRANCHLESS()).
 */
#define MAX_BITSLEFT	\
	(UNALIGNED_ACCESS_IS_FAST ? BITBUF_NBITS - 1 : BITBUF_NBITS)

/*
 * CONSUMABLE_NBITS is the minimum number of bits that are guaranteed to be
 * consumable (counted in 'bitsleft') immediately after refilling the bitbuffer.
 * Since only whole bytes can be added to 'bitsleft', the worst case is
 * 'MAX_BITSLEFT - 7': the smallest amount where another byte doesn't fit.
 */
#define CONSUMABLE_NBITS	(MAX_BITSLEFT - 7)

/*
 * FASTLOOP_PRELOADABLE_NBITS is the minimum number of bits that are guaranteed
 * to be preloadable immediately after REFILL_BITS_IN_FASTLOOP().  (It is *not*
 * guaranteed after REFILL_BITS(), since REFILL_BITS() falls back to a
 * byte-at-a-time refill method near the end of input.)  This may exceed the
 * number of consumable bits (counted by 'bitsleft').  Any bits not counted in
 * 'bitsleft' can only be used for precomputation and cannot be consumed.
 */
#define FASTLOOP_PRELOADABLE_NBITS	\
	(UNALIGNED_ACCESS_IS_FAST ? BITBUF_NBITS : CONSUMABLE_NBITS)

/*
 * CAN_CONSUME(n) is true if it's guaranteed that if the bitbuffer has just been
 * refilled, then it's always possible to consume 'n' bits from it.  'n' should
 * be a compile-time constant, to enable compile-time evaluation.
 */
#define CAN_CONSUME(n)	(CONSUMABLE_NBITS >= (n))

/*
 * CAN_CONSUME_AND_THEN_PRELOAD(consume_nbits, preload_nbits) is true if it's
 * guaranteed that after REFILL_BITS_IN_FASTLOOP(), it's always possible to
 * consume 'consume_nbits' bits, then preload 'preload_nbits' bits.  The
 * arguments should be compile-time constants to enable compile-time evaluation.
 */
#define CAN_CONSUME_AND_THEN_PRELOAD(consume_nbits, preload_nbits)	\
	(CONSUMABLE_NBITS >= (consume_nbits) &&				\
	 FASTLOOP_PRELOADABLE_NBITS >= (consume_nbits) + (preload_nbits))

/*
 * REFILL_BITS_BRANCHLESS() branchlessly refills the bitbuffer variable by
 * reading the next word from the input buffer and updating 'in_next' and
 * 'bitsleft' based on how many bits were refilled -- counting whole bytes only.
 * This is much faster than reading a byte at a time, at least if the CPU is
 * little endian and supports fast unaligned memory accesses.
 *
 * To avoid (u8) casts elsewhere, 'bitsleft' is allowed to contain garbage in
 * bits 8 and higher.  So that has to be taken into account here.
 *
 * Given that, the simplest way of branchlessly updating 'bitsleft' would be:
 *
 *	bitsleft += (MAX_BITSLEFT - (u8)bitsleft) & ~7;
 *
 * To make it faster, we define MAX_BITSLEFT to be 'BITBUF_NBITS - 1' rather
 * than BITBUF_NBITS, so that in binary it looks like 111111 or 11111.  Then,
 * we update 'bitsleft' by just setting the bits above the low 3 bits:
 *
 *	bitsleft |= MAX_BITSLEFT & ~7;
 *
 * That compiles down to a single instruction like 'orl $0x38, %edi'.  Using
 * 'MAX_BITSLEFT == BITBUF_NBITS - 1' also has the advantage that refills can be
 * done when '(u8)bitsleft == MAX_BITSLEFT' without invoking undefined behavior.
 *
 * 'in_next' can then be branchlessly updated using any of the following
 * methods (note that (u8)bitsleft <= MAX_BITSLEFT and MAX_BITSLEFT == 2^k - 1):
 *
 * (1)	in_next += (MAX_BITSLEFT - (u8)bitsleft) >> 3;
 *
 *	The compiler only knows (u8)bitsleft is in 0..255, not <= MAX_BITSLEFT,
 *	so it cannot easily turn the subtraction into an XOR/NOT and must
 *	instead emit a constant load and subtraction (e.g., 'mov $63; sub; shr'
 *	or 'sub; add').
 *
 * (2)	in_next += ((u8)bitsleft ^ MAX_BITSLEFT) >> 3;
 *
 *	On x86_64 with clang, this produces the best code ('movzbl + shrl $3 +
 *	xorl $7 + addq', where 'movzbl' can often be shared with '(u8)bitsleft'
 *	for the bitbuf shift, and only a single 'addq' updates 'in_next').  On
 *	arm64, both gcc and clang compile it to 3 instructions ('ubfx + eor +
 *	add' or 'lsr + eor + add') with no constant register.  On x86_64 with
 *	gcc, it emits an 8-bit partial-register shift ('shrb $3; xorl $7;
 *	movzbl'), which is slightly worse than (3) for gcc, but we prioritize
 *	x86_64 clang here.  So we use this method.
 *
 * (3)	in_next += (~bitsleft >> 3) & (MAX_BITSLEFT >> 3);
 *
 *	This avoids partial-register accesses on x86_64 gcc ('notl + shrl $3 +
 *	andl $7 + addq') and compiles to 'mvn + ubfx #3, #3 + add' on arm64,
 *	but on x86_64 clang it needs an extra instruction ('andl $7') compared
 *	to (2).
 *
 * (4)	in_next += sizeof(bitbuf_t) - 1;
 *	in_next -= (bitsleft >> 3) & 0x7;
 *
 *	In theory, this ignores the upper garbage bits of 'bitsleft' and could
 *	be combined with 'ubfx' on arm64 to shorten the dependency chain from
 *	'bitsleft' to 'in_next'.  In practice, however, compilers either update
 *	'in_next' twice in series ('sub + add $7/#7' with clang on both x86_64
 *	and arm64) or materialize '7' in a separate register ('mov x14, 7' on
 *	arm64 gcc, 'movl $7' on x86_64 gcc).
 */
#define REFILL_BITS_BRANCHLESS()					\
do {									\
	ASSERT((u8)bitsleft <= MAX_BITSLEFT);				\
	bitbuf |= get_unaligned_leword(in_next) << (u8)bitsleft;	\
	in_next += ((u8)bitsleft ^ MAX_BITSLEFT) >> 3;			\
	bitsleft |= MAX_BITSLEFT & ~7;					\
} while (0)

/*
 * Variant of REFILL_BITS_BRANCHLESS() for the fastloop, where 'bitsleft' is
 * kept exact in [0, MAX_BITSLEFT] with no garbage in bits 8+, avoiding
 * zero-extension of 'bitsleft' on each refill.
 */
#define REFILL_BITS_BRANCHLESS_EXACT()					\
do {									\
	ASSERT(bitsleft <= MAX_BITSLEFT);				\
	bitbuf |= get_unaligned_leword(in_next) << bitsleft;		\
	in_next += (bitsleft ^ MAX_BITSLEFT) >> 3;			\
	bitsleft |= MAX_BITSLEFT & ~7;					\
} while (0)

/*
 * REFILL_BITS() loads bits from the input buffer until the bitbuffer variable
 * contains at least CONSUMABLE_NBITS consumable bits.
 *
 * This checks for the end of input, and it doesn't guarantee
 * FASTLOOP_PRELOADABLE_NBITS, so it can't be used in the fastloop.
 *
 * If we would overread the input buffer, we just don't read anything, leaving
 * the bits zeroed but marking them filled.  This simplifies the decompressor
 * because it removes the need to always be able to distinguish between real
 * overreads and overreads caused only by the decompressor's own lookahead.
 *
 * We do still keep track of the number of bytes that have been overread, for
 * two reasons.  First, it allows us to determine the exact number of bytes that
 * were consumed once the stream ends or an uncompressed block is reached.
 * Second, it allows us to stop early if the overread amount gets so large (more
 * than sizeof bitbuf) that it can only be caused by a real overread.  (The
 * second part is arguably unneeded, since libdeflate is buffer-based; given
 * infinite zeroes, it will eventually either completely fill the output buffer
 * or return an error.  However, we do it to be slightly more friendly to the
 * not-recommended use case of decompressing with an unknown output size.)
 *
 * When UNALIGNED_ACCESS_IS_FAST, the byte-at-a-time loop is just a cold fallback
 * that is used near the end of the input.  In that case, disable unrolling of it
 * to avoid code bloat across the multiple expansions of REFILL_BITS().
 * Otherwise, the loop is the primary refill method, so leave the unrolling
 * decision to the compiler.  (In that case gcc can also restructure the loop
 * such that the hint would trigger an "ignoring loop annotation" warning.)
 */
#if UNALIGNED_ACCESS_IS_FAST
#  define REFILL_BITS_LOOP_HINT	NO_UNROLL_LOOP
#else
#  define REFILL_BITS_LOOP_HINT
#endif
#define REFILL_BITS()							\
do {									\
	if (UNALIGNED_ACCESS_IS_FAST &&					\
	    likely((size_t)(in_end - in_next) >= sizeof(bitbuf_t))) {	\
		REFILL_BITS_BRANCHLESS();				\
	} else {							\
		REFILL_BITS_LOOP_HINT					\
		while ((u8)bitsleft < CONSUMABLE_NBITS) {		\
			if (likely(in_next != in_end)) {		\
				bitbuf |= (bitbuf_t)*in_next++ <<	\
					  (u8)bitsleft;			\
			} else {					\
				overread_count++;			\
				SAFETY_CHECK(overread_count <=		\
					     sizeof(bitbuf_t));		\
			}						\
			bitsleft += 8;					\
		}							\
	}								\
} while (0)

/*
 * REFILL_BITS_IN_FASTLOOP() is like REFILL_BITS(), but it doesn't check for the
 * end of the input.  It can only be used in the fastloop.
 */
#define REFILL_BITS_IN_FASTLOOP()					\
do {									\
	STATIC_ASSERT(UNALIGNED_ACCESS_IS_FAST ||			\
		      FASTLOOP_PRELOADABLE_NBITS == CONSUMABLE_NBITS);	\
	if (UNALIGNED_ACCESS_IS_FAST) {					\
		REFILL_BITS_BRANCHLESS_EXACT();				\
	} else {							\
		while (bitsleft < CONSUMABLE_NBITS) {			\
			bitbuf |= (bitbuf_t)*in_next++ << bitsleft;	\
			bitsleft += 8;					\
		}							\
	}								\
} while (0)

/*
 * FASTLOOP_MAX_MATCH_OVERRUN is the maximum number of bytes past the end of a
 * match that match copying in the fastloop may write to.  The generic copy
 * implementation copies 5 words before checking the length, then 5 words per
 * loop iteration, so it overruns by at most '5 * WORDBYTES - 1' bytes.  The
 * architecture optimized implementations copy at most 48 bytes initially, then
 * at most 32 bytes per iteration, so they overrun by up to MAX(48 -
 * DEFLATE_MIN_MATCH_LEN, 32 - 1) = 45 bytes.  Conservatively use 47 here, which
 * would still be enough even if a change to copy 48 bytes per iteration occurs.
 */
#define FASTLOOP_MAX_MATCH_OVERRUN	MAX(5 * WORDBYTES - 1, 47)

/*
 * FASTLOOP_MAX_BYTES_WRITTEN is the worst-case maximum number of output bytes
 * that are written to during each iteration of the regular fastloop
 * (FASTLOOP_CHECKED or FASTLOOP_UNCHECKED).  A split match writes at most
 * DEFLATE_MAX_MATCH_LEN + FASTLOOP_MAX_MATCH_OVERRUN bytes; two unrolled whole
 * steps write at most 2 * WHOLE_MATCH_MAX_LEN + 2 bytes, which is much smaller.
 * FASTLOOP_SIMPLE checks each match length individually and reserves only
 * FASTLOOP_MAX_MATCH_OVERRUN bytes instead.
 */
#define FASTLOOP_MAX_BYTES_WRITTEN	\
	(DEFLATE_MAX_MATCH_LEN + FASTLOOP_MAX_MATCH_OVERRUN)

/*
 * Worst-case number of input bytes that may be read before 'in_next' is
 * checked against 'in_fastloop_end' at the end of a fastloop iteration.
 *
 * On 64-bit fast-unaligned platforms, the first iteration refills once before
 * the loop, advancing 'in_next' by up to DIV_ROUND_UP(MAX_BITSLEFT, 8) bytes.
 * The bottom-of-iteration refill then reads at most sizeof(bitbuf_t) bytes at
 * 'in_next' before 'in_next < in_fastloop_end' is checked.
 *
 * On 32-bit and strict-alignment platforms, up to 3 refills may run in the
 * split-match path (including a litlen subtable length of up to LENGTH_MAXBITS
 * bits), consuming at most LENGTH_MAXBITS + OFFSET_TABLEBITS bits before the
 * 3rd refill (conservatively bounded by LENGTH_MAXBITS + OFFSET_MAXBITS below).
 */
#define FASTLOOP_MAX_BYTES_READ						\
	((CAN_CONSUME_AND_THEN_PRELOAD(LENGTH_MAXBITS +			\
				       OFFSET_MAXBITS,			\
				       LITLEN_TABLEBITS) &&		\
	  CAN_CONSUME(OFFSET_MAXBITS)) ?				\
	 (DIV_ROUND_UP(MAX_BITSLEFT, 8) + sizeof(bitbuf_t)) :		\
	 (DIV_ROUND_UP(MAX_BITSLEFT + LENGTH_MAXBITS +			\
		       OFFSET_MAXBITS, 8) + sizeof(bitbuf_t)))

/*
 * Minimum remaining uncompressed output buffer space (in bytes) required (in
 * addition to 'in_next < in_fastloop_end') before generating compound
 * entries and allowing the litlen main table to grow to LITLEN_TABLEBITS.
 * For smaller blocks/buffers, the extra table-building work outweighs the
 * fastloop speedup.
 *
 * Note that it's based on the remaining output buffer space rather than the
 * size of the block, since the latter isn't known in advance.  This threshold
 * is a performance heuristic only, not a correctness invariant.
 */
#define COMPOUND_LITLEN_MIN_OUT_BYTES	8192

/*
 * Heuristics for small dynamic Huffman blocks inside a larger output buffer.
 * Because EOB occurs once per block, its codeword length approximates
 * log2(block_symbols).  When eob_len + 1 >= max_codeword_len (excluding
 * artificially short EOB codewords):
 *
 *	- If the block has at least COMPOUND_LITLEN_EOB_MIN_SYMS used symbols,
 *	  skip compound entries when eob_len < COMPOUND_LITLEN_MIN_EOB_LEN, and
 *	  otherwise cap max_table_bits at eob_len + 1 (limiting eob_len == 10
 *	  to 11 bits on 64-bit).
 *	- If the block has fewer used symbols (e.g. DNA or numeric CSV, where
 *	  even huge blocks have eob_len of 7-9), keep compound entries enabled
 *	  but cap max_table_bits at eob_len + 4 so repeated tiny blocks do not
 *	  build a full 12-bit table for rare pairs.
 */
#define COMPOUND_LITLEN_MIN_EOB_LEN	10
#define COMPOUND_LITLEN_EOB_MIN_SYMS	32

/*****************************************************************************
 *                              Huffman decoding                             *
 *****************************************************************************/

/*
 * The fastest way to decode Huffman-encoded data is basically to use a decode
 * table that maps the next TABLEBITS bits of data to their symbol.  Each entry
 * decode_table[i] maps to the symbol whose codeword is a prefix of 'i'.  A
 * symbol with codeword length 'n' has '2**(TABLEBITS-n)' entries in the table.
 *
 * Ideally, TABLEBITS and the maximum codeword length would be the same; some
 * compression formats are designed with this goal in mind.  Unfortunately, in
 * DEFLATE, the maximum litlen and offset codeword lengths are 15 bits, which is
 * too large for a practical TABLEBITS.  It's not *that* much larger, though, so
 * the workaround is to use a single level of subtables.  In the main table,
 * entries for prefixes of codewords longer than TABLEBITS contain a "pointer"
 * to the appropriate subtable along with the number of bits it is indexed with.
 *
 * The worst-case number of table entries needed, including subtables, is
 * precomputable; see the ENOUGH constants below.
 *
 * A useful optimization is to store the codeword lengths in the decode table so
 * that they don't have to be looked up by indexing a separate table that maps
 * symbols to their codeword lengths.  We basically do this; however, for the
 * litlen and offset codes we also implement some DEFLATE-specific optimizations
 * that build in the consideration of the "extra bits" and the
 * literal/length/end-of-block division.
 *
 * For the litlen code, we go a step further and sometimes decode 2 symbols with
 * a single main table lookup.  The motivation is that each lookup depends on
 * the previous one: the number of bits consumed by one symbol determines where
 * the next codeword starts, so the next table index isn't known until the
 * previous entry has been loaded.  Decoding is therefore limited by a serial
 * chain of load-to-use latencies.  However, Huffman coding gives the most
 * frequent symbols the shortest codewords, and in many blocks the most frequent
 * literals have codewords of only a few bits.  So the bits used to index the
 * main table often contain two complete codewords, and the entry for such an
 * index can describe both symbols.  There are two kinds of these "compound"
 * entries:
 *
 *	- 2-literal entries.  The fastloop writes both literals with a single
 *	  16-bit store, and it handles 1-literal and 2-literal entries without
 *	  branching on which kind of entry it has.
 *
 *	- Whole-match entries.  The index contains a length codeword, its
 *	  extra bits, and an offset codeword.  Only the extra offset bits
 *	  need to be extracted separately.
 *
 * Keep the bit counts separate from the decoded values so that the loads on
 * the critical path touch at most 4 KiB (2 KiB on 32-bit platforms).  Only
 * the main table uses this layout.  Subtables still use 32-bit entries and
 * always decode exactly one symbol.
 *
 * Compound entries aren't free, though.  To be useful they need a larger main
 * table, which takes longer to build and uses more L1 cache, and generating
 * them adds work to building the table.  So the litlen main table may use up to
 * LITLEN_TABLEBITS bits when compound entries are generated, but only up
 * to LITLEN_SMALL_TABLEBITS (11) bits otherwise.  Compound entries are
 * generated only when enough input and output space remains for the fastloop to
 * amortize the extra work (see COMPOUND_LITLEN_MIN_OUT_BYTES), and only when at
 * least one pair fits.  For small dynamic blocks (detected via the EOB codeword
 * length), compound entries may be skipped or restricted to a smaller main
 * table; see COMPOUND_LITLEN_MIN_EOB_LEN.  When compound entries are generated,
 * the main table is made just large enough to hold all of them and the longest
 * codeword, up to that limit (at most LITLEN_TABLEBITS bits).  Whether compound
 * entries are generated affects performance only, not correctness, as the
 * generic loop supports them too.
 *
 * Compound entries are filled in as part of build_litlen_decode_table()'s
 * incremental table doubling.  See build_litlen_decode_table() and
 * fill_compound_litlen_entries() in decompress_template.h.
 */

/*
 * These are the TABLEBITS values we use for each of the DEFLATE Huffman codes,
 * along with their corresponding ENOUGH values.
 *
 * For the precode, we use PRECODE_TABLEBITS == 7 since this is the maximum
 * precode codeword length.  This avoids ever needing subtables.
 *
 * For the litlen and offset codes, we cannot realistically avoid ever needing
 * subtables, since litlen and offset codewords can be up to 15 bits.  A higher
 * TABLEBITS reduces the number of lookups that need a subtable, which increases
 * performance; however, it increases memory usage and makes building the table
 * take longer, which decreases performance.  We choose values that work well in
 * practice, making subtables rarely needed without making the tables too large.
 *
 * Use up to 12 bits for the litlen table on 64-bit platforms.  On 32-bit
 * platforms, limit it to 11 so that even with 13 extra offset bits a whole
 * match fits in the 24 bits guaranteed by a single refill.
 *
 * Our choice of OFFSET_TABLEBITS == 8 is a bit low; without any special
 * considerations, 9 would fit the trade-off curve better.  However, there is a
 * performance benefit to using exactly 8 bits when it is a compile-time
 * constant, as many CPUs can take the low byte more easily than the low 9 bits.
 *
 * zlib treats its equivalents of TABLEBITS as maximum values; whenever it
 * builds a table, it caps the actual table_bits to the longest codeword.
 * However, having the table bits be a compile-time constant is beneficial to
 * the performance of the decode loop, so there is a trade-off.  libdeflate uses
 * dynamic table_bits for the litlen table only, due to its larger maximum size:
 * when compound entries are disabled (or none fit in LITLEN_TABLEBITS bits),
 * the main table is capped at min(LITLEN_SMALL_TABLEBITS, max_codeword_len);
 * when compound entries are generated, table_bits is expanded up to
 * LITLEN_TABLEBITS as needed to fit the longest codeword and the longest
 * compound pair <= LITLEN_TABLEBITS bits.  PRECODE_TABLEBITS and
 * OFFSET_TABLEBITS are smaller, so going dynamic there isn't as useful, and
 * OFFSET_TABLEBITS=8 is useful as mentioned above.
 *
 * For dynamic blocks, the EOB codeword length can also suppress compound
 * entries or limit the compound table size; see build_litlen_decode_table().
 *
 * Each TABLEBITS value has a corresponding ENOUGH value that gives the
 * worst-case maximum number of decode table entries (including the main table
 * and all subtables for precode and offset, or just subtables for litlen's SoA
 * layout).  The ENOUGH value depends on three parameters:
 *
 *	(1) the maximum number of symbols in the code (DEFLATE_NUM_*_SYMS)
 *	(2) the maximum number of main table bits (*_TABLEBITS)
 *	(3) the maximum allowed codeword length (DEFLATE_MAX_*_CODEWORD_LEN)
 *
 * The ENOUGH values were computed using scripts/enough.py.
 */
#define PRECODE_TABLEBITS	7
#define PRECODE_ENOUGH		128	/* enough.py 19 7 7	*/
#define LITLEN_SMALL_TABLEBITS	11
#if SIZE_MAX > UINT32_MAX
#  define LITLEN_TABLEBITS	12
#else
#  define LITLEN_TABLEBITS	11
#endif
/*
 * Worst-case number of litlen subtable entries.  Subtables only exist when
 * table_bits >= LITLEN_SMALL_TABLEBITS (11): the EOB-based compound limits only
 * apply when eob_len + 1 >= max_codeword_len and always keep max_table_bits >=
 * eob_len + 1, so they never push codewords into subtables.  The worst case
 * therefore remains at table_bits == 11: enough.py 288 11 15 = 2342, so
 * 2342 - 2048 = 294 subtable entries (vs. 286 at 12).  This also exceeds
 * DEFLATE_NUM_LITERALS (256), so build_litlen_decode_table() can alias
 * short_lits[] to subtables[].
 */
#define LITLEN_SUBTABLE_ENOUGH	294
#define OFFSET_TABLEBITS	8
#define OFFSET_ENOUGH		402	/* enough.py 32 8 15	*/

/*
 * The litlen main table uses a structure of arrays (SoA):
 *
 *	d->u.fast.totals[idx]:
 *		< 128:  "whole" step (1-2 literals or a complete short match).
 *		        Value is total bits consumed (<= WHOLE_MATCH_MAX_BITS).
 *		== 128: EOB (subtable_bits == 0) or subtable pointer.
 *		> 128:  "split" match length (offset decoded separately).
 *		        Value is 128 + len_cw_bits + len_extra_bits.
 *
 *	d->u.fast.steps[idx]: 8-byte payload for the entry.
 *
 * Copying 16 bytes at a time lets literals and short matches use the same
 * instructions.  For a match, requiring offset >= 16 ensures the 16-byte load
 * never overlaps the preceding 2-byte store at out_next, never overlaps its
 * destination, and never reads uninitialized bytes past out_next.  This avoids
 * store-to-load forwarding stalls and keeps MemorySanitizer clean.  Check the
 * base of each offset symbol so this holds for every value of the extra bits.
 * Thus offset symbol 7 (distances 13..16) remains a split match.
 *
 * For literals we use the same offset calculation as for matches, but
 * shift out all but the top bit.  Masking it with the literals gives 0
 * or 1, yielding a dummy offset of 128 or 129.  This keeps the dummy load
 * away from recent stores to avoid forwarding stalls, without requiring
 * much history before entering the fastloop.
 */
#define LITLEN_TOTAL_EXCEPTIONAL	128
#define WHOLE_MATCH_MAX_LEN		16
#define WHOLE_MATCH_MIN_DIST		WHOLE_MATCH_MAX_LEN
#define WHOLE_MATCH_MAX_BITS		(LITLEN_TABLEBITS + \
					 DEFLATE_MAX_EXTRA_OFFSET_BITS)
#define MAX_SHORT_LENGTHS		(WHOLE_MATCH_MAX_LEN - \
					 DEFLATE_MIN_MATCH_LEN + 1)
#define LITERAL_DUMMY_OFFSET		128
#define LITERAL_SHIFT			(BITBUF_NBITS - 1)

/*
 * Keep each payload to 8 bytes for scaled indexing.  Fields not used by
 * an entry are zero.  For matches, the offset (whole match) or length
 * (split match) is base + ((bitbuf >> shift) & low).
 *
 * For literals, low holds the bytes to store, in little-endian order.
 * For EOB and subtable pointers, shift is the number of bits to drop.
 * A subtable pointer also stores the starting index in base.
 */
struct litlen_step {
	u16 low;
	u16 base;
	u8 shift;
	u8 num_lits;		/* 1 or 2 for literals */
	u8 subtable_bits;	/* Nonzero only for subtable pointers */
	u8 output_len;		/* Bytes produced by a whole step */
};

/*
 * Store a litlen_step entry as a single 64-bit write on little-endian
 * platforms.  Assigning a compound literal causes gcc and clang to emit
 * several narrow stores per entry.
 */
static forceinline void
store_litlen_step(struct litlen_step *dst, u16 low, u16 base,
		  u8 shift, u8 num_lits, u8 subtable_bits, u8 output_len)
{
	STATIC_ASSERT(sizeof(struct litlen_step) == 8);
	STATIC_ASSERT(offsetof(struct litlen_step, low) == 0);
	STATIC_ASSERT(offsetof(struct litlen_step, base) == 2);
	STATIC_ASSERT(offsetof(struct litlen_step, shift) == 4);
	STATIC_ASSERT(offsetof(struct litlen_step, num_lits) == 5);
	STATIC_ASSERT(offsetof(struct litlen_step, subtable_bits) == 6);
	STATIC_ASSERT(offsetof(struct litlen_step, output_len) == 7);

	if (CPU_IS_LITTLE_ENDIAN()) {
		u64 v = (u64)low | ((u64)base << 16) |
			((u64)shift << 32) | ((u64)num_lits << 40) |
			((u64)subtable_bits << 48) | ((u64)output_len << 56);
		memcpy(dst, &v, sizeof(v));
	} else {
		*dst = (struct litlen_step){
			.low = low,
			.base = base,
			.shift = shift,
			.num_lits = num_lits,
			.subtable_bits = subtable_bits,
			.output_len = output_len,
		};
	}
}

/*
 * Offset symbols eligible for whole matches, grouped by codeword length.
 * The symbols with length n are in [start[n], end[n]).  Bit n of len_mask
 * indicates whether this range is nonempty.
 */
struct offset_short_syms {
	u8  start[LITLEN_TABLEBITS];
	u8  end[LITLEN_TABLEBITS];
	u8  sym[DEFLATE_NUM_OFFSET_SYMS];
	u16 cw[DEFLATE_NUM_OFFSET_SYMS];
	u32 len_mask;
};

/*
 * A short match length, including the value of its extra bits, that
 * could be paired with an offset codeword.
 */
struct short_match_length {
	u16 word;    /* bit-reversed len cw | (extra_val << len_cw_bits) */
	u8  bits;    /* len_cw_bits + len_extra_bits */
	u8  bytes;   /* match length in 3..WHOLE_MATCH_MAX_LEN */
};

/*
 * make_decode_table_entry() creates a decode table entry for the given symbol
 * by combining the static part 'decode_results[sym]' with the dynamic part
 * 'len', which is the remaining codeword length (the codeword length for main
 * table entries, or the codeword length minus TABLEBITS for subtable entries).
 *
 * In all cases, we add 'len' to each of the two low-order bytes to create the
 * appropriately-formatted decode table entry.  See the definitions of the
 * *_decode_results[] arrays below, where the entry format is described.
 */
static forceinline u32
make_decode_table_entry(const u32 decode_results[], u32 sym, u32 len)
{
	return decode_results[sym] + (len << 8) + len;
}

/*
 * Here is the format of our precode decode table entries.  Bits not explicitly
 * described contain zeroes:
 *
 *	Bit 20-16:  presym
 *	Bit 10-8:   codeword length [not used]
 *	Bit 2-0:    codeword length
 *
 * The precode decode table never has subtables, since we use
 * PRECODE_TABLEBITS == DEFLATE_MAX_PRE_CODEWORD_LEN.
 *
 * precode_decode_results[] contains the static part of the entry for each
 * symbol.  make_decode_table_entry() produces the final entries.
 */
static const u32 precode_decode_results[] = {
#define ENTRY(presym)	((u32)presym << 16)
	ENTRY(0)   , ENTRY(1)   , ENTRY(2)   , ENTRY(3)   ,
	ENTRY(4)   , ENTRY(5)   , ENTRY(6)   , ENTRY(7)   ,
	ENTRY(8)   , ENTRY(9)   , ENTRY(10)  , ENTRY(11)  ,
	ENTRY(12)  , ENTRY(13)  , ENTRY(14)  , ENTRY(15)  ,
	ENTRY(16)  , ENTRY(17)  , ENTRY(18)  ,
#undef ENTRY
};

/* Litlen and offset decode table entry flags */

/* Indicates a literal entry in a litlen subtable */
#define HUFFDEC_LITERAL			0x80000000

/*
 * Indicates that HUFFDEC_SUBTABLE_POINTER or HUFFDEC_END_OF_BLOCK is set.
 *
 * In litlen subtable entries, this bit overlaps the low bit of the literal
 * value.  So it's meaningful only when HUFFDEC_LITERAL is not set.
 */
#define HUFFDEC_EXCEPTIONAL		0x00008000

/* Indicates a subtable pointer entry in offset_decode_table */
#define HUFFDEC_SUBTABLE_POINTER	0x00004000

/*
 * Indicates an end-of-block entry in a litlen subtable when
 * HUFFDEC_EXCEPTIONAL is also set.
 */
#define HUFFDEC_END_OF_BLOCK		0x00002000

/* Location of the literal value in litlen subtable literal entries */
#define HUFFDEC_LITERAL1_SHIFT		15

/*
 * Temporary state used by build_litlen_decode_table() when generating compound
 * (2-literal and whole-match) entries in the litlen main table.  Fields are
 * initialized selectively on the hot path to avoid clearing the whole struct:
 *
 *	- min_lit_cw_len, num_lengths, and min_match_bits are always set when
 *	  compound entries are enabled (have_lits || have_lengths).
 *	- lit_start[] and lit_end[] are initialized and valid only when
 *	  have_lits is true (2 * min_lit_cw_len <= table_bits).
 *	- lengths[0..num_lengths - 1] and min_match_bits (nonzero) are valid
 *	  only when have_lengths is true (offset_syms != NULL).
 */
struct litlen_compound_syms {
	u16 lit_start[LITLEN_TABLEBITS];
	u16 lit_end[LITLEN_TABLEBITS];
	struct short_match_length lengths[MAX_SHORT_LENGTHS];
	unsigned num_lengths;
	unsigned min_lit_cw_len;
	unsigned min_match_bits;
};

/*
 * Format of the temporary short_lits[] entries (aliased to
 * d->u.fast.subtables[]) used when generating 2-literal entries:
 *
 *	Bit 23-16:  literal value
 *	Bit 10-0:   codeword (bit-reversed; bit 9-0 on 32-bit)
 */
#define SHORT_LIT_MAX_CW_LEN		(LITLEN_TABLEBITS - 1)
#define SHORT_LIT_CODEWORD_MASK		((1U << SHORT_LIT_MAX_CW_LEN) - 1)
#define MAKE_SHORT_LIT(sym, codeword)	(((u32)(sym) << 16) | (codeword))

/* Maximum number of bits that can be consumed by decoding a match length */
#define LENGTH_MAXBITS		(DEFLATE_MAX_LITLEN_CODEWORD_LEN + \
				 DEFLATE_MAX_EXTRA_LENGTH_BITS)

/*
 * Format of u32 entries in d->u.fast.subtables[] (litlen subtable entries; the
 * main table uses the SoA 'totals[]' + 'steps[]' format described above).
 * Subtable entries always decode exactly 1 symbol.  Bits not explicitly
 * described contain zeroes:
 *
 *	Literals:
 *		Bit 31:     1 (HUFFDEC_LITERAL)
 *		Bit 22-15:  literal value (overlaps HUFFDEC_EXCEPTIONAL)
 *		Bit 11-8:   remaining codeword length [not used]
 *		Bit 3-0:    remaining codeword length
 *	Lengths:
 *		Bit 31:     0 (!HUFFDEC_LITERAL)
 *		Bit 24-16:  length base value (3..258)
 *		Bit 15:     0 (!HUFFDEC_EXCEPTIONAL)
 *		Bit 11-8:   remaining codeword length
 *		Bit 4-0:    remaining codeword length + number of extra bits
 *	End of block:
 *		Bit 31:     0 (!HUFFDEC_LITERAL)
 *		Bit 15:     1 (HUFFDEC_EXCEPTIONAL)
 *		Bit 13:     1 (HUFFDEC_END_OF_BLOCK)
 *		Bit 11-8:   remaining codeword length [not used]
 *		Bit 3-0:    remaining codeword length
 *
 * This format has several desirable properties:
 *
 *	- The codeword length, length slot base, and number of extra length bits
 *	  are all built in.  This eliminates the need to separately look up this
 *	  information by indexing separate arrays by symbol or length slot.
 *
 *	- The low byte is the number of bits that need to be removed from the
 *	  bitstream, including any extra bits so that they don't need to be
 *	  removed separately.  Ignoring bits 8+ of 'bitsleft' allows
 *	  'bitsleft -= entry' instead of 'bitsleft -= (u8)entry'.  Furthermore,
 *	  the low byte is always less than 32 (so bits 7-5 are always 0), which
 *	  allows 'bitbuf >>= entry & (BITBUF_NBITS - 1)' instead of
 *	  'bitbuf >>= (u8)entry' on both 32-bit and 64-bit platforms (letting
 *	  the mask fold into the shift instruction) and allows
 *	  EXTRACT_VARBITS8(word, entry) to use 'entry' without masking to u8.
 *
 *	- Bit 12 is 0, allowing bits 11-8 to be extracted with '& 0x1F'
 *	  rather than '& 0xF'.  When used to shift a 32-bit value, this masking
 *	  happens implicitly on most architectures via the shift amount being
 *	  truncated, saving an 'and' instruction.
 *
 * litlen_decode_results[] contains the static part of each symbol's entry.
 * make_decode_table_entry() uses it to build subtable entries, and
 * build_litlen_decode_table() also reads its length bases and extra-bit counts
 * when building the SoA main table.
 */
static const u32 litlen_decode_results[] = {

	/* Literals */
#define ENTRY(literal)	(HUFFDEC_LITERAL | \
			 ((u32)(literal) << HUFFDEC_LITERAL1_SHIFT))
	ENTRY(0)   , ENTRY(1)   , ENTRY(2)   , ENTRY(3)   ,
	ENTRY(4)   , ENTRY(5)   , ENTRY(6)   , ENTRY(7)   ,
	ENTRY(8)   , ENTRY(9)   , ENTRY(10)  , ENTRY(11)  ,
	ENTRY(12)  , ENTRY(13)  , ENTRY(14)  , ENTRY(15)  ,
	ENTRY(16)  , ENTRY(17)  , ENTRY(18)  , ENTRY(19)  ,
	ENTRY(20)  , ENTRY(21)  , ENTRY(22)  , ENTRY(23)  ,
	ENTRY(24)  , ENTRY(25)  , ENTRY(26)  , ENTRY(27)  ,
	ENTRY(28)  , ENTRY(29)  , ENTRY(30)  , ENTRY(31)  ,
	ENTRY(32)  , ENTRY(33)  , ENTRY(34)  , ENTRY(35)  ,
	ENTRY(36)  , ENTRY(37)  , ENTRY(38)  , ENTRY(39)  ,
	ENTRY(40)  , ENTRY(41)  , ENTRY(42)  , ENTRY(43)  ,
	ENTRY(44)  , ENTRY(45)  , ENTRY(46)  , ENTRY(47)  ,
	ENTRY(48)  , ENTRY(49)  , ENTRY(50)  , ENTRY(51)  ,
	ENTRY(52)  , ENTRY(53)  , ENTRY(54)  , ENTRY(55)  ,
	ENTRY(56)  , ENTRY(57)  , ENTRY(58)  , ENTRY(59)  ,
	ENTRY(60)  , ENTRY(61)  , ENTRY(62)  , ENTRY(63)  ,
	ENTRY(64)  , ENTRY(65)  , ENTRY(66)  , ENTRY(67)  ,
	ENTRY(68)  , ENTRY(69)  , ENTRY(70)  , ENTRY(71)  ,
	ENTRY(72)  , ENTRY(73)  , ENTRY(74)  , ENTRY(75)  ,
	ENTRY(76)  , ENTRY(77)  , ENTRY(78)  , ENTRY(79)  ,
	ENTRY(80)  , ENTRY(81)  , ENTRY(82)  , ENTRY(83)  ,
	ENTRY(84)  , ENTRY(85)  , ENTRY(86)  , ENTRY(87)  ,
	ENTRY(88)  , ENTRY(89)  , ENTRY(90)  , ENTRY(91)  ,
	ENTRY(92)  , ENTRY(93)  , ENTRY(94)  , ENTRY(95)  ,
	ENTRY(96)  , ENTRY(97)  , ENTRY(98)  , ENTRY(99)  ,
	ENTRY(100) , ENTRY(101) , ENTRY(102) , ENTRY(103) ,
	ENTRY(104) , ENTRY(105) , ENTRY(106) , ENTRY(107) ,
	ENTRY(108) , ENTRY(109) , ENTRY(110) , ENTRY(111) ,
	ENTRY(112) , ENTRY(113) , ENTRY(114) , ENTRY(115) ,
	ENTRY(116) , ENTRY(117) , ENTRY(118) , ENTRY(119) ,
	ENTRY(120) , ENTRY(121) , ENTRY(122) , ENTRY(123) ,
	ENTRY(124) , ENTRY(125) , ENTRY(126) , ENTRY(127) ,
	ENTRY(128) , ENTRY(129) , ENTRY(130) , ENTRY(131) ,
	ENTRY(132) , ENTRY(133) , ENTRY(134) , ENTRY(135) ,
	ENTRY(136) , ENTRY(137) , ENTRY(138) , ENTRY(139) ,
	ENTRY(140) , ENTRY(141) , ENTRY(142) , ENTRY(143) ,
	ENTRY(144) , ENTRY(145) , ENTRY(146) , ENTRY(147) ,
	ENTRY(148) , ENTRY(149) , ENTRY(150) , ENTRY(151) ,
	ENTRY(152) , ENTRY(153) , ENTRY(154) , ENTRY(155) ,
	ENTRY(156) , ENTRY(157) , ENTRY(158) , ENTRY(159) ,
	ENTRY(160) , ENTRY(161) , ENTRY(162) , ENTRY(163) ,
	ENTRY(164) , ENTRY(165) , ENTRY(166) , ENTRY(167) ,
	ENTRY(168) , ENTRY(169) , ENTRY(170) , ENTRY(171) ,
	ENTRY(172) , ENTRY(173) , ENTRY(174) , ENTRY(175) ,
	ENTRY(176) , ENTRY(177) , ENTRY(178) , ENTRY(179) ,
	ENTRY(180) , ENTRY(181) , ENTRY(182) , ENTRY(183) ,
	ENTRY(184) , ENTRY(185) , ENTRY(186) , ENTRY(187) ,
	ENTRY(188) , ENTRY(189) , ENTRY(190) , ENTRY(191) ,
	ENTRY(192) , ENTRY(193) , ENTRY(194) , ENTRY(195) ,
	ENTRY(196) , ENTRY(197) , ENTRY(198) , ENTRY(199) ,
	ENTRY(200) , ENTRY(201) , ENTRY(202) , ENTRY(203) ,
	ENTRY(204) , ENTRY(205) , ENTRY(206) , ENTRY(207) ,
	ENTRY(208) , ENTRY(209) , ENTRY(210) , ENTRY(211) ,
	ENTRY(212) , ENTRY(213) , ENTRY(214) , ENTRY(215) ,
	ENTRY(216) , ENTRY(217) , ENTRY(218) , ENTRY(219) ,
	ENTRY(220) , ENTRY(221) , ENTRY(222) , ENTRY(223) ,
	ENTRY(224) , ENTRY(225) , ENTRY(226) , ENTRY(227) ,
	ENTRY(228) , ENTRY(229) , ENTRY(230) , ENTRY(231) ,
	ENTRY(232) , ENTRY(233) , ENTRY(234) , ENTRY(235) ,
	ENTRY(236) , ENTRY(237) , ENTRY(238) , ENTRY(239) ,
	ENTRY(240) , ENTRY(241) , ENTRY(242) , ENTRY(243) ,
	ENTRY(244) , ENTRY(245) , ENTRY(246) , ENTRY(247) ,
	ENTRY(248) , ENTRY(249) , ENTRY(250) , ENTRY(251) ,
	ENTRY(252) , ENTRY(253) , ENTRY(254) , ENTRY(255) ,
#undef ENTRY

	/* End of block */
	HUFFDEC_EXCEPTIONAL | HUFFDEC_END_OF_BLOCK,

	/* Lengths */
#define ENTRY(length_base, num_extra_bits)	\
	(((u32)(length_base) << 16) | (num_extra_bits))
	ENTRY(3  , 0) , ENTRY(4  , 0) , ENTRY(5  , 0) , ENTRY(6  , 0),
	ENTRY(7  , 0) , ENTRY(8  , 0) , ENTRY(9  , 0) , ENTRY(10 , 0),
	ENTRY(11 , 1) , ENTRY(13 , 1) , ENTRY(15 , 1) , ENTRY(17 , 1),
	ENTRY(19 , 2) , ENTRY(23 , 2) , ENTRY(27 , 2) , ENTRY(31 , 2),
	ENTRY(35 , 3) , ENTRY(43 , 3) , ENTRY(51 , 3) , ENTRY(59 , 3),
	ENTRY(67 , 4) , ENTRY(83 , 4) , ENTRY(99 , 4) , ENTRY(115, 4),
	ENTRY(131, 5) , ENTRY(163, 5) , ENTRY(195, 5) , ENTRY(227, 5),
	ENTRY(258, 0) , ENTRY(258, 0) , ENTRY(258, 0) ,
#undef ENTRY
};

/* Maximum number of bits that can be consumed by decoding a match offset */
#define OFFSET_MAXBITS		(DEFLATE_MAX_OFFSET_CODEWORD_LEN + \
				 DEFLATE_MAX_EXTRA_OFFSET_BITS)

/*
 * Here is the format of our offset decode table entries.  Bits not explicitly
 * described contain zeroes:
 *
 *	Offsets:
 *		Bit 31-16:  offset base value
 *		Bit 15:     0 (!HUFFDEC_EXCEPTIONAL)
 *		Bit 14:     0 (!HUFFDEC_SUBTABLE_POINTER)
 *		Bit 11-8:   remaining codeword length
 *		Bit 4-0:    remaining codeword length + number of extra bits
 *	Subtable pointer:
 *		Bit 31-16:  index of start of subtable
 *		Bit 15:     1 (HUFFDEC_EXCEPTIONAL)
 *		Bit 14:     1 (HUFFDEC_SUBTABLE_POINTER)
 *		Bit 11-8:   number of subtable bits
 *		Bit 3-0:    number of main table bits
 *
 * Offset entries use the same layout as length entries in litlen subtables
 * (see litlen_decode_results[] above); subtable pointer entries point directly
 * into offset_decode_table[].
 */
static const u32 offset_decode_results[] = {
#define ENTRY(offset_base, num_extra_bits)	\
	(((u32)(offset_base) << 16) | (num_extra_bits))
	ENTRY(1     , 0)  , ENTRY(2     , 0)  , ENTRY(3     , 0)  , ENTRY(4     , 0)  ,
	ENTRY(5     , 1)  , ENTRY(7     , 1)  , ENTRY(9     , 2)  , ENTRY(13    , 2) ,
	ENTRY(17    , 3)  , ENTRY(25    , 3)  , ENTRY(33    , 4)  , ENTRY(49    , 4)  ,
	ENTRY(65    , 5)  , ENTRY(97    , 5)  , ENTRY(129   , 6)  , ENTRY(193   , 6)  ,
	ENTRY(257   , 7)  , ENTRY(385   , 7)  , ENTRY(513   , 8)  , ENTRY(769   , 8)  ,
	ENTRY(1025  , 9)  , ENTRY(1537  , 9)  , ENTRY(2049  , 10) , ENTRY(3073  , 10) ,
	ENTRY(4097  , 11) , ENTRY(6145  , 11) , ENTRY(8193  , 12) , ENTRY(12289 , 12) ,
	ENTRY(16385 , 13) , ENTRY(24577 , 13) , ENTRY(24577 , 13) , ENTRY(24577 , 13) ,
#undef ENTRY
};

/*
 * Number of consecutive small static Huffman blocks that may reuse a cached
 * STATIC_CODES_COMPOUND table before downgrading back to STATIC_CODES_SMALL.
 * Waiting avoids rebuild thrashing when small and large static blocks
 * alternate (e.g. a trailing small or empty static block), while downgrading
 * lets sustained streams of small static blocks return to FASTLOOP_SIMPLE.
 * The exact value is a heuristic crossover; in testing with 16 KiB + N x 128 B
 * static blocks, keeping the table avoids a 13-20% thrashing penalty whenever
 * N < threshold.
 */
#define STATIC_CODES_DOWNGRADE_COUNT	8

/* Cached state of the static Huffman decode tables in 'd'. */
enum static_codes_state {
	STATIC_CODES_NONE = 0,
	STATIC_CODES_SMALL,
	STATIC_CODES_COMPOUND,
};

/*
 * The main DEFLATE decompressor structure.  Since libdeflate only supports
 * full-buffer decompression, this structure doesn't store the entire
 * decompression state, most of which is in stack variables.  Instead, this
 * struct just contains the decode tables and some temporary arrays used for
 * building them, as these are too large to comfortably allocate on the stack.
 *
 * Storing the decode tables in the decompressor struct also allows the decode
 * tables for the static codes to be reused whenever two static Huffman blocks
 * are decoded without an intervening dynamic block, even across streams.
 */
struct libdeflate_decompressor {

	/*
	 * The arrays aren't all needed at the same time.  'precode_lens' and
	 * 'precode_decode_table' are unneeded after 'lens' has been filled.
	 * Furthermore, 'lens' need not be retained after building the litlen
	 * and offset decode tables.  In fact, 'lens' can be in union with
	 * 'fast' provided that 'offset_decode_table' is separate and is built
	 * first.
	 *
	 * 'fast.totals' is placed at offset 0 of the struct so the hottest
	 * load in the fastloop uses a zero-displacement addressing mode and
	 * all tables share the single base register 'd'.
	 */

	union {
		u8 precode_lens[DEFLATE_NUM_PRECODE_SYMS];

		struct {
			u8 lens[DEFLATE_NUM_LITLEN_SYMS +
				DEFLATE_NUM_OFFSET_SYMS +
				DEFLATE_MAX_LENS_OVERRUN];

			u32 precode_decode_table[PRECODE_ENOUGH];
		} l;

		struct {
			u8 totals[1U << LITLEN_TABLEBITS];
			struct litlen_step steps[1U << LITLEN_TABLEBITS];
			u32 subtables[LITLEN_SUBTABLE_ENOUGH];
		} fast;
	} u;

	u32 offset_decode_table[OFFSET_ENOUGH];

	/* used only during Huffman decode table building */
	u16 sorted_syms[DEFLATE_MAX_NUM_SYMS];

	u8 static_codes_state;
	u8 static_codes_small_count;
	bool litlen_has_whole_match;
	unsigned litlen_tablebits;

	/* The free() function for this struct, chosen at allocation time */
	free_func_t free_func;
};

/*****************************************************************************
 *                         Main decompression routine
 *****************************************************************************/

typedef enum libdeflate_result (*decompress_func_t)
	(struct libdeflate_decompressor * restrict d,
	 const void * restrict in, size_t in_nbytes,
	 void * restrict out, size_t out_nbytes_avail,
	 size_t *actual_in_nbytes_ret, size_t *actual_out_nbytes_ret);

struct fastloop_ctx {
	/*
	 * The 'out' pointer is an input only.  Keep it at offset 0 for cheap
	 * access in the checked fastloops.
	 */
	const u8 *out;
	/* The following are both inputs and outputs to the fastloop. */
	const u8 *in_next;
	u8 *out_next;
	bitbuf_t bitbuf;
	u32 bitsleft;
};

/*
 * Instantiate the fastloop three ways; see decompress_fastloop_body().
 *
 * - FASTLOOP_SIMPLE:    for tables with no whole-match entries (1- or 2-literal
 *                       entries only); checks every match offset and length.
 * - FASTLOOP_CHECKED:   for tables with whole-match entries while fewer than
 *                       32 KiB of output history exist; checks every offset.
 * - FASTLOOP_UNCHECKED: for tables with whole-match entries once at least
 *                       32 KiB of output history exist; omits offset checks.
 */
enum fastloop_type {
	FASTLOOP_SIMPLE,
	FASTLOOP_CHECKED,
	FASTLOOP_UNCHECKED,
};

enum fastloop_result {
	FASTLOOP_BLOCK_NOT_DONE,
	FASTLOOP_BLOCK_DONE,
	FASTLOOP_BAD_DATA,
};

/* Include architecture-specific implementation(s) if available. */
#undef DEFAULT_IMPL
#undef arch_select_decompress_func
#if defined(ARCH_X86_32) || defined(ARCH_X86_64)
#  include "x86/decompress_impl.h"
#elif defined(ARCH_ARM64)
#  include "arm/decompress_impl.h"
#endif

#ifndef DEFAULT_IMPL
#  define SUFFIX _default
#  undef ATTRIBUTES
#  undef EXTRACT_VARBITS
#  undef EXTRACT_VARBITS8
#  undef COPY_MATCH
#  include "decompress_template.h"
#  define DEFAULT_IMPL deflate_decompress_default
#endif

#ifdef arch_select_decompress_func
static enum libdeflate_result
dispatch_decomp(struct libdeflate_decompressor * restrict d,
		const void * restrict in, size_t in_nbytes,
		void * restrict out, size_t out_nbytes_avail,
		size_t *actual_in_nbytes_ret, size_t *actual_out_nbytes_ret);

static LIBDEFLATE_ATOMIC(decompress_func_t) decompress_func = dispatch_decomp;

/* Choose the best implementation at runtime. */
static enum libdeflate_result
dispatch_decomp(struct libdeflate_decompressor * restrict d,
		const void * restrict in, size_t in_nbytes,
		void * restrict out, size_t out_nbytes_avail,
		size_t *actual_in_nbytes_ret, size_t *actual_out_nbytes_ret)
{
	decompress_func_t f = arch_select_decompress_func();

	if (f == NULL)
		f = DEFAULT_IMPL;

	LIBDEFLATE_ATOMIC_STORE_RELAXED(&decompress_func, f);
	return f(d, in, in_nbytes, out, out_nbytes_avail,
		 actual_in_nbytes_ret, actual_out_nbytes_ret);
}
#  define decompress_impl LIBDEFLATE_ATOMIC_LOAD_RELAXED(&decompress_func)
#else
/* The best implementation is statically known, so call it directly. */
#  define decompress_impl DEFAULT_IMPL
#endif

/*
 * This is the main DEFLATE decompression routine.  See libdeflate.h for the
 * documentation.
 *
 * Note that the real code is in decompress_template.h.  The part here just
 * handles calling the appropriate implementation depending on the CPU features
 * at runtime.
 */
LIBDEFLATEAPI enum libdeflate_result
libdeflate_deflate_decompress_ex(struct libdeflate_decompressor *d,
				 const void *in, size_t in_nbytes,
				 void *out, size_t out_nbytes_avail,
				 size_t *actual_in_nbytes_ret,
				 size_t *actual_out_nbytes_ret)
{
	static u8 dummy;

	/*
	 * Buffers larger than PTRDIFF_MAX cannot be accepted, since pointer
	 * arithmetic would not be fully defined on such buffers.
	 *
	 * Also sanitize zero-length buffers, so that decompress_impl() doesn't
	 * do 'NULL + 0' which is undefined behavior before C29.
	 * 'in_nbytes == 0' cannot be a valid DEFLATE stream, so just return
	 * LIBDEFLATE_BAD_DATA right away for it.  'out_nbytes_avail == 0' is
	 * potentially valid, since a DEFLATE stream can decompress to zero
	 * bytes, so in that case just give 'out' a non-NULL address.
	 */
	if (unlikely(in_nbytes == 0 || in_nbytes > PTRDIFF_MAX))
		return LIBDEFLATE_BAD_DATA;
	if (unlikely(out_nbytes_avail == 0))
		out = &dummy;
	else if (unlikely(out_nbytes_avail > PTRDIFF_MAX))
		return LIBDEFLATE_BAD_DATA;

	return decompress_impl(d, in, in_nbytes, out, out_nbytes_avail,
			       actual_in_nbytes_ret, actual_out_nbytes_ret);
}

LIBDEFLATEAPI enum libdeflate_result
libdeflate_deflate_decompress(struct libdeflate_decompressor *d,
			      const void *in, size_t in_nbytes,
			      void *out, size_t out_nbytes_avail,
			      size_t *actual_out_nbytes_ret)
{
	return libdeflate_deflate_decompress_ex(d, in, in_nbytes,
						out, out_nbytes_avail,
						NULL, actual_out_nbytes_ret);
}

LIBDEFLATEAPI struct libdeflate_decompressor *
libdeflate_alloc_decompressor_ex(const struct libdeflate_options *options)
{
	struct libdeflate_decompressor *d;

	/*
	 * Note: if more fields are added to libdeflate_options, this code will
	 * need to be updated to support both the old and new structs.
	 */
	if (options->sizeof_options != sizeof(*options))
		return NULL;

	d = (options->malloc_func ? options->malloc_func :
	     libdeflate_default_malloc_func)(sizeof(*d));
	if (d == NULL)
		return NULL;
	/*
	 * Note that only certain parts of the decompressor actually must be
	 * initialized here:
	 *
	 * - 'static_codes_state' must be initialized to STATIC_CODES_NONE (0).
	 *
	 * - The first half of the main portion of each decode table must be
	 *   initialized to any value, to avoid reading from uninitialized
	 *   memory during table expansion in the table builders.  (Although,
	 *   this is really just to avoid warnings with dynamic tools like
	 *   valgrind, since the table builders are guaranteed to initialize
	 *   all entries eventually anyway.)
	 *
	 * - 'free_func' must be set.
	 *
	 * But for simplicity, we currently just zero the whole decompressor.
	 */
	memset(d, 0, sizeof(*d));
	d->free_func = options->free_func ?
		       options->free_func : libdeflate_default_free_func;
	return d;
}

LIBDEFLATEAPI struct libdeflate_decompressor *
libdeflate_alloc_decompressor(void)
{
	static const struct libdeflate_options defaults = {
		.sizeof_options = sizeof(defaults),
	};
	return libdeflate_alloc_decompressor_ex(&defaults);
}

LIBDEFLATEAPI void
libdeflate_free_decompressor(struct libdeflate_decompressor *d)
{
	if (d)
		d->free_func(d);
}
