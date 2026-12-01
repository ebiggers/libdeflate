/*
 * x86/write_tokens.h - x86 implementations of level 1's token functions
 *
 * Copyright 2026 Parker Loflin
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

#ifndef LIB_X86_WRITE_TOKENS_H
#define LIB_X86_WRITE_TOKENS_H

#include "cpu_features.h"

#if HAVE_SSE2_NATIVE
/*
 * Write the tokens of a run of FAST_SKIP_LEN literals with SSE2: 16 literals at
 * a time, each pair forming the halves of a token.
 */
static forceinline void
deflate_fill_run_sse2(u8 * restrict tok, const u8 * restrict in)
{
	unsigned i;

	STATIC_ASSERT(FAST_SKIP_LEN % 16 == 0 && TOK_B_SHIFT >= 16);
	for (i = 0; i < FAST_SKIP_LEN; i += 16) {
		const __m128i v = _mm_loadu_si128((const void *)&in[i]);
		const __m128i a = _mm_and_si128(v, _mm_set1_epi16(255));
		const __m128i b = _mm_slli_epi16(_mm_srli_epi16(v, 8),
						 TOK_B_SHIFT - 16);

		_mm_storeu_si128((__m128i *)&tok[2 * i],
				 _mm_unpacklo_epi16(a, b));
		_mm_storeu_si128((__m128i *)&tok[2 * i + 16],
				 _mm_unpackhi_epi16(a, b));
	}
}
#define deflate_fill_run	deflate_fill_run_sse2
#endif /* HAVE_SSE2_NATIVE */

#if defined(ARCH_X86_64) && (defined(__GNUC__) || defined(__clang__))

/* Gathers into a zero vector, so that no gather waits for the previous one */
#define TOK_GATHER8(e_, idx_)						\
__extension__ ({							\
	__m256i ones_ = _mm256_set1_epi32(-1);				\
									\
	/* Hide the all-ones mask, so that the zero is kept */		\
	__asm__("" : "+x" (ones_));					\
	_mm256_mask_i32gather_epi32(_mm256_setzero_si256(),		\
				    (const int *)(e_), (idx_), ones_, 4); \
})

/*
 * pshufb masks: the one at offset k moves bytes k and up to the start and
 * zeroes the rest.  The alignment keeps each 16-byte load in one cache line.
 */
static const u8 _aligned_attribute(32) deflate_tail_shuffle[16 + 15] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15,
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
};

/*
 * Output a block's tokens with AVX2, eight at a time.  @e is the codeword
 * table, preceded by this function's scratch words.  Entries are looked up one
 * token at a time, or gathered if @gather (see X86_CPU_FEATURE_GATHER).
 *
 * Each token's bits are assembled in a 32-bit lane, pairs of lanes are merged
 * into 64 bits, and pairs of those into each 128-bit half.  Each half is
 * shifted to its bit position, ORed with the partial byte it starts in (kept
 * in a register), and stored.  In the rare case that this doesn't fit (a token
 * of 32 or more bits, or a half's first pair and shift over 64 bits), the eight
 * tokens are output as two groups of four, one item per lane.
 *
 * The caller leaves 32 bytes of room after the block, because each store
 * writes 16, and puts the end-of-block token and 7 empty tokens at @tok_end.
 */
static _target_attribute("avx2") void
deflate_write_tokens_avx2(u32 * const e, const u8 * const tok,
			  const u8 * const tok_end,
			  struct deflate_output_bitstream *os, const int gather)
{
	const __m256i zero = _mm256_setzero_si256();
	const __m256i c64 = _mm256_set1_epi64x(64);
	/* The codeword part of an entry */
	const __m256i m24 = _mm256_set1_epi32(0x00FFFFFF);
	/* The loop ends after outputting the eight that contain the end */
	const uintptr_t tok_stop =
		(uintptr_t)tok_end + (TOK_AHEAD - 1) * 8 * 4;
	/*
	 * Where each lookup method stops.  The unused one stops at 0, so a CPU
	 * that doesn't gather makes no extra test per eight tokens.
	 */
	const uintptr_t lookup_end = gather ? 0 : (uintptr_t)tok_end;
	const uintptr_t gather_end = gather ? (uintptr_t)tok_end : 0;
	u8 * const base = os->next;
	/* The position in the output, in bits from 'base' */
	size_t pos = os->bitcount;
	/*
	 * The eight tokens being looked up.  The ones being output are
	 * TOK_AHEAD groups behind, because a vector load of data from several
	 * stores waits until all of those stores have left the store buffer.
	 */
	const u8 *tok_b = tok;
	/* Output starts when tok_b gets here */
	const u8 * const tok_first = tok + TOK_AHEAD * 8 * 4;
	/* For four tokens as eight items: their entries, then the tokens */
	u8 * const four = (u8 *)(e - TOK_SCRATCH);
	/*
	 * The partial byte that the next half starts in.  It is kept here
	 * because reading it back from the output would wait for the previous
	 * store.  It starts as the bitstream's pending bits.
	 */
	__m128i tail = _mm_cvtsi32_si128((u8)os->bitbuf);

/* The set of words for the eight tokens at tok_; sets are used in turn */
#define TOK_WORDS(tok_)							\
	((u32 *)(four + 96 +						\
		 (((uintptr_t)(tok_) << 1) & (64 * (TOK_AREAS - 1)))))

	STATIC_ASSERT(TOK_AREAS > TOK_AHEAD &&
		      (TOK_AREAS & (TOK_AREAS - 1)) == 0);
	ASSERT(tok != NULL);

	/* Otherwise, clang peels the first lookups (no gcc pragma fits here) */
#ifdef __clang__
	NO_UNROLL_LOOP
#endif
	for (;; tok_b += 8 * 4) {
		/* Nothing is looked up past the eight with the end */
		if ((uintptr_t)tok_b <= lookup_end) {
			u32 * const wl = TOK_WORDS(tok_b);
			ptrdiff_t k = -8;

			NO_UNROLL_LOOP
			do {
				const u32 t0 = get_unaligned_le32(
						tok_b + 8 * 4 + 4 * k);

				wl[8 + k] = e[t0 & ((1 << TOK_X_SHIFT) - 1)];
				wl[16 + k] = e[t0 >> TOK_B_SHIFT];
			} while (++k != 0);
		} else if ((uintptr_t)tok_b <= gather_end) {
			u32 * const wl = TOK_WORDS(tok_b);
			const __m256i tg = _mm256_loadu_si256(
					(const __m256i *)tok_b);

			_mm256_storeu_si256((__m256i *)wl,
				TOK_GATHER8(e, _mm256_and_si256(tg,
						_mm256_set1_epi32(
						(1 << TOK_X_SHIFT) - 1))));
			_mm256_storeu_si256((__m256i *)(wl + 8),
				TOK_GATHER8(e, _mm256_srli_epi32(tg,
						TOK_B_SHIFT)));
		}
		if (tok_b >= tok_first) {
			const u8 * const tok_s = tok_b - TOK_AHEAD * 8 * 4;
			const u32 * const ws = TOK_WORDS(tok_s);
			/* All eight (2), or the first or second four (0, 1) */
			size_t half = 2;
			/* Where the code below gets the tokens and entries */
			const u8 *pt = tok_s;
			const u8 *pw = (const u8 *)ws;

			for (;;) {
				const __m256i t = _mm256_loadu_si256(
						(const __m256i *)pt);
				const __m256i ea = _mm256_loadu_si256(
						(const __m256i *)pw);
				const __m256i eb = _mm256_loadu_si256(
						(const __m256i *)(pw + 32));
				/* The extra offset bits of each token */
				const __m256i x = _mm256_srli_epi32(
					_mm256_slli_epi32(t, 32 - TOK_B_SHIFT),
					32 - (TOK_B_SHIFT - TOK_X_SHIFT));
				const __m256i na = _mm256_srli_epi32(ea, 24);
				/* The second item's codeword and extra bits */
				const __m256i second = _mm256_or_si256(
					_mm256_blend_epi16(zero, eb, 0x55),
					_mm256_sllv_epi32(x, _mm256_srli_epi32(
						_mm256_slli_epi32(eb, 8), 24)));
				/* The bits and the bit count of each token */
				const __m256i bits = _mm256_or_si256(
					_mm256_and_si256(ea, m24),
					_mm256_sllv_epi32(second, na));
				const __m256i n = _mm256_add_epi32(
					na, _mm256_srli_epi32(eb, 24));
				/* The bit counts of each pair and each half */
				__m256i nq = _mm256_sad_epu8(n, zero);
				const __m256i nh = _mm256_add_epi64(
					nq, _mm256_srli_si256(nq, 8));
				const size_t pos2 = pos +
					(size_t)_mm_cvtsi128_si64(
						_mm256_castsi256_si128(nh));
				/* Each half's shift, given to its first pair */
				const __m256i shift = _mm256_cvtepu8_epi64(
					_mm_cvtsi32_si128((pos & 7) |
							  ((pos2 & 7) << 16)));
				/* Two tokens in each 64-bit element */
				__m256i q = _mm256_sllv_epi64(
					_mm256_or_si256(
					_mm256_blend_epi32(zero, bits, 0x55),
					_mm256_sllv_epi64(
						_mm256_srli_epi64(bits, 32),
						_mm256_blend_epi32(
							zero, n, 0x55))),
					shift);
				__m256i bad;

				nq = _mm256_add_epi64(nq, shift);
				/*
				 * A count, always below 64, is 32 or more if
				 * its bit 5 is set; move that bit to the top
				 * for vpmovmskb.
				 */
				bad = _mm256_or_si256(
					_mm256_slli_epi32(n, 31 - 5),
					_mm256_cmpgt_epi64(nq, c64));
				if (likely(_mm256_movemask_epi8(bad) == 0)) {
					/* Four tokens in each 128-bit half */
					q = _mm256_blend_epi32(
						_mm256_or_si256(q,
							_mm256_sllv_epi64(
							_mm256_srli_si256(q, 8),
							nq)),
						_mm256_srlv_epi64(q,
							_mm256_sub_epi64(c64,
							_mm256_slli_si256(
								nq, 8))),
						0xCC);
					{
						const size_t pa = pos >> 3;
						const size_t pb = pos2 >> 3;
						const size_t pos3 = pos2 +
							(size_t)_mm_cvtsi128_si64(
							_mm256_extracti128_si256(nh, 1));
						__m128i h;

						/* Next tail: h's last byte */
						h = _mm_or_si128(
							_mm256_castsi256_si128(q),
							tail);
						_mm_storeu_si128(
							(__m128i *)(base + pa), h);
						tail = _mm_shuffle_epi8(h,
							_mm_loadu_si128((const __m128i *)
							&deflate_tail_shuffle[pb - pa]));
						h = _mm_or_si128(
							_mm256_extracti128_si256(q, 1),
							tail);
						_mm_storeu_si128(
							(__m128i *)(base + pb), h);
						tail = _mm_shuffle_epi8(h,
							_mm_loadu_si128((const __m128i *)
							&deflate_tail_shuffle[
								(pos3 >> 3) - pb]));
						pos = pos3;
					}
					/* All eight, or the second four? */
					if (likely(half != 0))
						break;
					half = 1;
				} else {
					ASSERT(half == 2);
					half = 0;
				}
				/* Four tokens as eight items, one per lane */
				_mm256_storeu_si256((__m256i *)(four + 64),
					_mm256_slli_epi64(_mm256_cvtepu32_epi64(
					_mm_loadu_si128((const __m128i *)
						(tok_s + 16 * half))), 32));
				_mm256_storeu_si256((__m256i *)four,
					_mm256_cvtepu32_epi64(
					_mm_loadu_si128((const __m128i *)
						(ws + 4 * half))));
				_mm256_storeu_si256((__m256i *)(four + 32),
					_mm256_slli_epi64(_mm256_cvtepu32_epi64(
					_mm_loadu_si128((const __m128i *)
						(ws + 8 + 4 * half))), 32));
				pt = four + 64;
				pw = four;
			}
			/* Was the end of the block in those eight? */
			if ((uintptr_t)tok_b > tok_stop)
				break;
		}
	}
	/* The pending bits are the only ones in their output byte. */
	os->next = base + (pos >> 3);
	os->bitcount = pos & 7;
	os->bitbuf = *os->next;
}
#define deflate_write_tokens_avx2	deflate_write_tokens_avx2

#endif /* ARCH_X86_64 && (__GNUC__ || __clang__) */

#endif /* LIB_X86_WRITE_TOKENS_H */
