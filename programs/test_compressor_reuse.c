/*
 * test_compressor_reuse.c
 *
 * Test that a compressor's output doesn't depend on what it compressed before.
 * One compressor compresses inputs of many sizes, sometimes right after a call
 * with too little output space.  Each output must equal a new compressor's
 * output and decompress to the input.
 */

#include "test_util.h"

static u32 seed = 1;

static u32
next_rand(void)
{
	seed = seed * 1103515245 + 12345;
	return seed >> 8;
}

int
tmain(int argc, tchar *argv[])
{
	static const int levels[] = { 1, 2, 6 };
	/* Sizes around level 1's limit for copying its input, and others */
	static const size_t sizes[] = {
		60, 333, 1023, 1024, 1025, 3000, 20000, 40000, 70000,
	};
	const size_t data_nbytes = 1 << 18;
	u8 *data;
	u8 *out1, *out2, *decompressed;
	struct libdeflate_decompressor *d;
	size_t out_nbytes_avail;
	size_t i;
	int l;

	begin_program(argv);

	/*
	 * Data with matches of many lengths and distances, and with runs of
	 * zeros and of a 7-byte pattern that are longer than the longest match
	 */
	data = xmalloc(data_nbytes);
	for (i = 0; i < data_nbytes; i++) {
		const u32 r = next_rand();

		if (i >= 70000 && r % 16 < 5) {
			const size_t len = 1 + (r >> 4) % 40;
			const size_t dist = 1 + (r >> 10) % 60000;
			size_t j;

			for (j = 0; j < len && i < data_nbytes; j++, i++)
				data[i] = data[i - dist];
			i--;
		} else {
			data[i] = r % 9 == 0 ? 0 : 'a' + r % 23;
		}
	}
	for (i = 1000; i + 4000 < data_nbytes; i += 9000) {
		size_t j;

		memset(&data[i], 0, 300 + i % 1500);
		for (j = i + 2000; j < i + 2300 + i % 1300; j++)
			data[j] = data[j - 7];
	}

	d = libdeflate_alloc_decompressor();
	ASSERT(d != NULL);
	out_nbytes_avail = 80000;
	out1 = xmalloc(out_nbytes_avail);
	out2 = xmalloc(out_nbytes_avail);
	decompressed = xmalloc(70000);

	for (l = 0; l < ARRAY_LEN(levels); l++) {
		struct libdeflate_compressor *c =
			libdeflate_alloc_compressor(levels[l]);
		int round;

		ASSERT(c != NULL);
		for (round = 0; round < 400; round++) {
			const u32 r = next_rand();
			const size_t in_nbytes = r % 4 == 0 ?
				sizes[(r >> 2) % ARRAY_LEN(sizes)] :
				1 + (r >> 2) % 2500;
			struct libdeflate_compressor *fresh =
				libdeflate_alloc_compressor(levels[l]);
			u8 *buf, *buf_end, *in;
			size_t n1, n2, n;

			/* Guarded, to catch a read past the input */
			alloc_guarded_buffer(in_nbytes, &buf, &buf_end);
			in = buf_end - in_nbytes;
			memcpy(in, &data[next_rand() %
					 (data_nbytes - in_nbytes)], in_nbytes);

			ASSERT(fresh != NULL);
			n2 = libdeflate_deflate_compress(fresh, in, in_nbytes,
							 out2,
							 out_nbytes_avail);
			ASSERT(n2 != 0);
			/* Running out of space mustn't change the next output. */
			if ((r >> 20) % 4 == 0)
				ASSERT(libdeflate_deflate_compress(c, in,
						in_nbytes, out1, n2 - 1) == 0);
			n1 = libdeflate_deflate_compress(c, in, in_nbytes, out1,
							 out_nbytes_avail);
			ASSERT(n1 == n2);
			ASSERT(memcmp(out1, out2, n1) == 0);
			ASSERT(libdeflate_deflate_decompress(
					d, out1, n1, decompressed, in_nbytes,
					&n) == LIBDEFLATE_SUCCESS);
			ASSERT(n == in_nbytes);
			ASSERT(memcmp(in, decompressed, in_nbytes) == 0);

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
