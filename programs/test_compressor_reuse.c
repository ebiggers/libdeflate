/*
 * test_compressor_reuse.c
 *
 * Copyright 2026 Andrea Cappuccio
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
 * Test that a compressor that has already been used gives the same output as a
 * new one, at every compression level.  The matchfinders don't reset all their
 * state for small inputs, so this mixes small inputs with larger ones that
 * leave positions all over the hash tables.
 */

#include "test_util.h"

static u32 rand_state = 1;

static u32
next_rand(void)
{
	rand_state = rand_state * 1103515245 + 12345;
	return rand_state >> 8;
}

static size_t
choose_input_size(void)
{
	/* Sizes around the edges of the small-input paths, and others */
	static const size_t sizes[] = {
		0, 1, 3, 4, 5, 8, 64, 255, 1024, 2047, 2048, 2049, 4095, 4096, 4097,
		8192, 32767, 32768, 32769, 70000,
	};
	const u32 r = next_rand();

	if (r % 2 == 0)
		return sizes[(r >> 1) % ARRAY_LEN(sizes)];
	return (r >> 1) % 6000;
}

int
tmain(int argc, tchar *argv[])
{
	const size_t data_nbytes = 1 << 18;
	const size_t max_in_nbytes = 70000;
	u8 *data, *out1, *out2, *decompressed;
	size_t out_nbytes_avail;
	struct libdeflate_decompressor *d;
	size_t i;
	int level;

	begin_program(argv);

	/* Text-like data with matches at many lengths and offsets */
	data = xmalloc(data_nbytes);
	for (i = 0; i < data_nbytes; i++) {
		const u32 r = next_rand();

		if (i >= 1000 && r % 8 < 3) {
			size_t len = 3 + (r >> 3) % 50;
			const size_t offset = 1 + (r >> 9) % 1000;

			while (len-- && i < data_nbytes) {
				data[i] = data[i - offset];
				i++;
			}
			i--;
		} else {
			data[i] = (r >> 3) % 7 == 0 ? ' ' : 'a' + (r >> 6) % 26;
		}
	}

	d = libdeflate_alloc_decompressor();
	ASSERT(d != NULL);
	out_nbytes_avail = libdeflate_deflate_compress_bound(NULL,
							     max_in_nbytes);
	out1 = xmalloc(out_nbytes_avail);
	out2 = xmalloc(out_nbytes_avail);
	decompressed = xmalloc(max_in_nbytes);

	for (level = 0; level <= 12; level++) {
		struct libdeflate_compressor *c =
			libdeflate_alloc_compressor(level);
		int round;

		ASSERT(c != NULL);
		for (round = 0; round < 150; round++) {
			const size_t in_nbytes = choose_input_size();
			struct libdeflate_compressor *fresh;
			u8 *buf, *buf_end, *in;
			size_t n1, n2, n;

			/* Put the input right before a guard page. */
			alloc_guarded_buffer(in_nbytes, &buf, &buf_end);
			in = buf_end - in_nbytes;
			memcpy(in, &data[next_rand() %
					 (data_nbytes - in_nbytes + 1)],
			       in_nbytes);

			fresh = libdeflate_alloc_compressor(level);
			ASSERT(fresh != NULL);
			n1 = libdeflate_deflate_compress(c, in, in_nbytes,
							 out1, out_nbytes_avail);
			n2 = libdeflate_deflate_compress(fresh, in, in_nbytes,
							 out2, out_nbytes_avail);
			ASSERT(n1 != 0);
			ASSERT(n1 == n2);
			ASSERT(memcmp(out1, out2, n1) == 0);

			ASSERT(libdeflate_deflate_decompress(d, out1, n1,
							     decompressed,
							     in_nbytes, &n) ==
			       LIBDEFLATE_SUCCESS);
			ASSERT(n == in_nbytes);
			ASSERT(memcmp(decompressed, in, in_nbytes) == 0);

			libdeflate_free_compressor(fresh);
			free_guarded_buffer(buf, buf_end);
		}
		libdeflate_free_compressor(c);
	}

	libdeflate_free_decompressor(d);
	free(data);
	free(out1);
	free(out2);
	free(decompressed);
	return 0;
}
