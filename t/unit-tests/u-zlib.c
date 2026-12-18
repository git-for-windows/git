#include "unit-test.h"
#include "git-zlib.h"

static const struct {
	void (*deflate_init)(git_zstream *, int);
	void (*inflate_init)(git_zstream *);
	int window_bits;
} formats[] = {
	{ git_deflate_init, git_inflate_init, 15 },
	{ git_deflate_init_raw, NULL, -15 },
	{ git_deflate_init_gzip, git_inflate_init_gzip_only, 15 + 16 },
};

static void native_compress(const struct strbuf *input, int window_bits,
			    struct strbuf *compressed)
{
	struct z_stream_s stream = { 0 };

	cl_assert_equal_i(deflateInit2(&stream, Z_DEFAULT_COMPRESSION,
				      Z_DEFLATED, window_bits, 8,
				      Z_DEFAULT_STRATEGY), Z_OK);
	strbuf_grow(compressed, deflateBound(&stream, input->len));
	stream.next_in = (unsigned char *)input->buf;
	stream.avail_in = input->len;
	stream.next_out = (unsigned char *)compressed->buf;
	stream.avail_out = compressed->alloc - 1;
	cl_assert_equal_i(deflate(&stream, Z_FINISH), Z_STREAM_END);
	strbuf_setlen(compressed, stream.total_out);
	cl_assert_equal_i(deflateEnd(&stream), Z_OK);
}

static void native_check(const struct strbuf *compressed, int window_bits,
			 const struct strbuf *input)
{
	struct z_stream_s stream = { 0 };
	struct strbuf decoded = STRBUF_INIT;

	strbuf_grow(&decoded, input->len + 1);
	cl_assert_equal_i(inflateInit2(&stream, window_bits), Z_OK);
	stream.next_in = (unsigned char *)compressed->buf;
	stream.avail_in = compressed->len;
	stream.next_out = (unsigned char *)decoded.buf;
	stream.avail_out = decoded.alloc - 1;
	cl_assert_equal_i(inflate(&stream, Z_FINISH), Z_STREAM_END);
	cl_assert_equal_i(stream.total_in, compressed->len);
	cl_assert_equal_i(stream.total_out, input->len);
	cl_assert(!memcmp(decoded.buf, input->buf, input->len));
	cl_assert_equal_i(inflateEnd(&stream), Z_OK);
	strbuf_release(&decoded);
}

static void process_stream(git_zstream *stream,
			   int (*run)(git_zstream *, int),
			   const struct strbuf *input, struct strbuf *output,
			   size_t chunk)
{
	unsigned char in_buf[64], out_buf[64];
	size_t fed = 0;
	int status;

	do {
		unsigned char *next_in;
		size_t avail_in, consumed, produced;

		if (!stream->avail_in) {
			stream->avail_in = input->len - fed;
			if (stream->avail_in > chunk)
				stream->avail_in = chunk;
			memcpy(in_buf, input->buf + fed, stream->avail_in);
			fed += stream->avail_in;
			stream->next_in = in_buf;
		}
		next_in = stream->next_in;
		avail_in = stream->avail_in;
		stream->next_out = out_buf;
		stream->avail_out = chunk;
		status = run(stream, fed == input->len ? Z_FINISH : Z_NO_FLUSH);
		cl_assert(status == Z_OK || status == Z_BUF_ERROR ||
			  status == Z_STREAM_END);
		cl_assert(stream->avail_in <= avail_in);
		cl_assert(stream->avail_out <= chunk);
		consumed = avail_in - stream->avail_in;
		produced = chunk - stream->avail_out;
		strbuf_add(output, out_buf, produced);
		/* Callers may overwrite consumed input and delivered output. */
		memset(next_in, 0xa5, consumed);
		memset(out_buf, 0xa5, sizeof(out_buf));
		cl_assert(status == Z_STREAM_END || consumed || produced);
	} while (status != Z_STREAM_END);

	cl_assert_equal_i(stream->total_in, input->len);
	cl_assert_equal_i(stream->total_out, output->len);
}

static void check_codecs(const struct strbuf *input)
{
	static const size_t chunks[] = { 1, 64 };
	size_t i, j;

	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		for (j = 0; j < ARRAY_SIZE(chunks); j++) {
			git_zstream encoder = { 0 }, decoder = { 0 };
			struct strbuf compressed = STRBUF_INIT;
			struct strbuf decoded = STRBUF_INIT;

			formats[i].deflate_init(&encoder, Z_DEFAULT_COMPRESSION);
			process_stream(&encoder, git_deflate, input,
				       &compressed, chunks[j]);
			git_deflate_end(&encoder);
			native_check(&compressed, formats[i].window_bits, input);

			if (formats[i].inflate_init) {
				strbuf_reset(&compressed);
				native_compress(input, formats[i].window_bits,
						&compressed);
				formats[i].inflate_init(&decoder);
				process_stream(&decoder, git_inflate,
					       &compressed, &decoded, chunks[j]);
				git_inflate_end(&decoder);
				cl_assert_equal_i(decoded.len, input->len);
				cl_assert(!memcmp(decoded.buf, input->buf, input->len));
			}
			strbuf_release(&decoded);
			strbuf_release(&compressed);
		}
	}
}

void test_zlib__empty_streams(void)
{
	struct strbuf input = STRBUF_INIT;

	check_codecs(&input);
}

void test_zlib__binary_streams(void)
{
	static const char bytes[] = "hello\0hello";
	struct strbuf input = STRBUF_INIT;

	strbuf_add(&input, bytes, sizeof(bytes) - 1);
	check_codecs(&input);
	strbuf_release(&input);
}

void test_zlib__streams_larger_than_history_window(void)
{
	const size_t size = 300000;
	struct strbuf input = STRBUF_INIT;
	size_t i;

	strbuf_grow(&input, size);
	for (i = 0; i < size; i++)
		input.buf[i] = 'a' + i % 23;
	strbuf_setlen(&input, size);
	check_codecs(&input);
	strbuf_release(&input);
}

static void compress_once(const struct strbuf *input, size_t format,
			  struct strbuf *compressed)
{
	git_zstream stream = { 0 };
	size_t bound;

	formats[format].deflate_init(&stream, Z_DEFAULT_COMPRESSION);
	bound = git_deflate_bound(&stream, input->len);
	strbuf_grow(compressed, bound);
	stream.next_in = (unsigned char *)input->buf;
	stream.avail_in = input->len;
	stream.next_out = (unsigned char *)compressed->buf;
	stream.avail_out = bound;
	cl_assert_equal_i(git_deflate(&stream, Z_FINISH), Z_STREAM_END);
	cl_assert_equal_i(stream.total_in, input->len);
	strbuf_setlen(compressed, stream.total_out);
	git_deflate_end(&stream);
	native_check(compressed, formats[format].window_bits, input);
}

void test_zlib__deflate_bound_finishes_in_one_call(void)
{
	struct strbuf input = STRBUF_INIT;
	size_t i;

	strbuf_addchars(&input, 'a', 1000);
	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		struct strbuf compressed = STRBUF_INIT;

		compress_once(&input, i, &compressed);
		strbuf_release(&compressed);
	}
	strbuf_release(&input);
}

void test_zlib__flush_modes(void)
{
	static const int modes[] = {
		Z_PARTIAL_FLUSH, Z_SYNC_FLUSH, Z_FULL_FLUSH
	};
	struct strbuf input = STRBUF_INIT;
	size_t i;

	strbuf_addstr(&input, "before the flush, after the flush");
	for (i = 0; i < ARRAY_SIZE(modes); i++) {
		git_zstream stream = { 0 };
		struct strbuf compressed = STRBUF_INIT;
		unsigned char out[64];
		size_t split = strlen("before the flush,");
		int status;

		git_deflate_init(&stream, Z_DEFAULT_COMPRESSION);
		stream.next_in = (unsigned char *)input.buf;
		stream.avail_in = split;
		do {
			stream.next_out = out;
			stream.avail_out = sizeof(out);
			cl_assert_equal_i(git_deflate(&stream, modes[i]), Z_OK);
			strbuf_add(&compressed, out, sizeof(out) - stream.avail_out);
		} while (!stream.avail_out);
		cl_assert_equal_i(stream.avail_in, 0);
		stream.next_out = out;
		stream.avail_out = sizeof(out);
		cl_assert_equal_i(git_deflate(&stream, modes[i]), Z_BUF_ERROR);
		cl_assert_equal_i(stream.avail_out, sizeof(out));

		stream.next_in = (unsigned char *)input.buf + split;
		stream.avail_in = input.len - split;
		do {
			stream.next_out = out;
			stream.avail_out = sizeof(out);
			status = git_deflate(&stream, Z_FINISH);
			cl_assert(status == Z_OK || status == Z_STREAM_END);
			strbuf_add(&compressed, out, sizeof(out) - stream.avail_out);
		} while (status != Z_STREAM_END);
		git_deflate_end(&stream);
		native_check(&compressed, 15, &input);
		strbuf_release(&compressed);
	}
	strbuf_release(&input);
}

void test_zlib__inflate_errors(void)
{
	static unsigned char corrupt[][8] = {
		{ 0 },
		{ 0x78, 0x9c, 0x07, 0, 0, 0, 0, 1 },
		{ 0x78, 0x9c, 0x03, 0, 0, 0, 0, 0 },
	};
	unsigned char out[64];
	size_t i;

	for (i = 0; i < ARRAY_SIZE(corrupt); i++) {
		git_zstream stream = { 0 };

		git_inflate_init(&stream);
		stream.next_in = corrupt[i];
		stream.avail_in = sizeof(corrupt[i]);
		stream.next_out = out;
		stream.avail_out = sizeof(out);
		cl_assert_equal_i(git_inflate(&stream, Z_NO_FLUSH), Z_DATA_ERROR);
		cl_assert(stream.z.msg != NULL);
		git_inflate_end(&stream);
	}
}

void test_zlib__preset_dictionary_is_distinct(void)
{
	unsigned char dictionary[] = { 0x78, 0xbb, 0x12, 0x34, 0x56, 0x78 };
	unsigned char out[64];
	git_zstream stream = { 0 };

	git_inflate_init(&stream);
	stream.next_in = dictionary;
	stream.avail_in = sizeof(dictionary);
	stream.next_out = out;
	stream.avail_out = sizeof(out);
	cl_assert_equal_i(git_inflate(&stream, Z_NO_FLUSH), Z_NEED_DICT);
	git_inflate_end(&stream);
}

void test_zlib__gzip_only_rejects_zlib(void)
{
	struct strbuf input = STRBUF_INIT, compressed = STRBUF_INIT;
	git_zstream stream = { 0 };
	unsigned char out[64];

	native_compress(&input, 15, &compressed);
	git_inflate_init_gzip_only(&stream);
	stream.next_in = (unsigned char *)compressed.buf;
	stream.avail_in = compressed.len;
	stream.next_out = out;
	stream.avail_out = sizeof(out);
	cl_assert_equal_i(git_inflate(&stream, Z_NO_FLUSH), Z_DATA_ERROR);
	git_inflate_end(&stream);
	strbuf_release(&compressed);
}

static void check_no_deflate_progress(int flush, size_t avail_out, int status)
{
	unsigned char input[] = "input", output[64];
	git_zstream stream = { 0 }, before;

	git_deflate_init(&stream, Z_DEFAULT_COMPRESSION);
	stream.next_in = input;
	stream.avail_in = sizeof(input);
	stream.next_out = output;
	stream.avail_out = avail_out;
	stream.total_in = 17;
	stream.total_out = 23;
	before = stream;
	cl_assert_equal_i(git_deflate(&stream, flush), status);
	cl_assert(stream.next_in == before.next_in);
	cl_assert(stream.next_out == before.next_out);
	cl_assert_equal_i(stream.avail_in, before.avail_in);
	cl_assert_equal_i(stream.avail_out, before.avail_out);
	cl_assert_equal_i(stream.total_in, before.total_in);
	cl_assert_equal_i(stream.total_out, before.total_out);
	cl_assert_equal_i(git_deflate_end_gently(&stream), Z_OK);
}

void test_zlib__rejected_deflate_preserves_progress(void)
{
	check_no_deflate_progress(99, 64, Z_STREAM_ERROR);
	check_no_deflate_progress(Z_FINISH, 0, Z_BUF_ERROR);
}

void test_zlib__empty_inflate_without_output_space(void)
{
	struct strbuf input = STRBUF_INIT, compressed = STRBUF_INIT;
	git_zstream stream = { 0 };
	unsigned char out;

	native_compress(&input, 15, &compressed);
	git_inflate_init(&stream);
	stream.next_in = (unsigned char *)compressed.buf;
	stream.avail_in = compressed.len;
	stream.next_out = &out;
	stream.avail_out = 0;
	cl_assert_equal_i(git_inflate(&stream, Z_FINISH), Z_STREAM_END);
	cl_assert_equal_i(stream.total_out, 0);
	cl_assert(stream.next_out == &out);
	git_inflate_end(&stream);
	strbuf_release(&compressed);
}

void test_zlib__finish_can_resume_for_trailer(void)
{
	struct strbuf input = STRBUF_INIT, compressed = STRBUF_INIT;
	git_zstream stream = { 0 };
	unsigned char out[64];

	strbuf_addstr(&input, "a stream with a pending trailer");
	native_compress(&input, 15, &compressed);
	git_inflate_init(&stream);
	stream.next_in = (unsigned char *)compressed.buf;
	stream.avail_in = compressed.len - 1;
	stream.next_out = out;
	stream.avail_out = sizeof(out);
	cl_assert_equal_i(git_inflate(&stream, Z_FINISH), Z_BUF_ERROR);
	cl_assert_equal_i(stream.total_out, input.len);
	stream.avail_in = 1;
	cl_assert_equal_i(git_inflate(&stream, Z_FINISH), Z_STREAM_END);
	cl_assert_equal_i(stream.total_out, input.len);
	cl_assert(!memcmp(out, input.buf, input.len));
	git_inflate_end(&stream);
	strbuf_release(&compressed);
	strbuf_release(&input);
}

void test_zlib__deflate_cleanup(void)
{
	struct strbuf input = STRBUF_INIT, compressed = STRBUF_INIT;
	git_zstream stream = { 0 };
	unsigned char *out;

	strbuf_addchars(&input, 'a', 1000);
	compress_once(&input, 0, &compressed);
	out = xmalloc(compressed.len);
	git_deflate_init(&stream, Z_DEFAULT_COMPRESSION);
	cl_assert_equal_i(git_deflate_end_gently(&stream), Z_OK);

	git_deflate_init(&stream, Z_DEFAULT_COMPRESSION);
	stream.next_in = (unsigned char *)input.buf;
	stream.avail_in = input.len;
	stream.next_out = out;
	stream.avail_out = compressed.len;
	cl_assert_equal_i(git_deflate(&stream, Z_NO_FLUSH), Z_OK);
	cl_assert_equal_i(git_deflate_abort(&stream), Z_DATA_ERROR);

	git_deflate_init(&stream, Z_DEFAULT_COMPRESSION);
	stream.next_in = (unsigned char *)input.buf;
	stream.avail_in = input.len;
	stream.next_out = out;
	stream.avail_out = compressed.len - 1;
	cl_assert_equal_i(git_deflate(&stream, Z_FINISH), Z_OK);
	cl_assert_equal_i(stream.avail_in, 0);
	cl_assert_equal_i(git_deflate_end_gently(&stream), Z_OK);
	free(out);
	strbuf_release(&compressed);
	strbuf_release(&input);
}

void test_zlib__gzip_header_uses_native_state(void)
{
	struct gz_header_s header = { 0 };
	struct strbuf input = STRBUF_INIT, compressed = STRBUF_INIT;
	git_zstream stream = { 0 };

	git_deflate_init_gzip(&stream, Z_DEFAULT_COMPRESSION);
	header.os = 255;
	cl_assert_equal_i(deflateSetHeader(&stream.z, &header), Z_OK);
	process_stream(&stream, git_deflate, &input, &compressed, 64);
	git_deflate_end(&stream);
	native_check(&compressed, 15 + 16, &input);
	cl_assert_equal_i((unsigned char)compressed.buf[9], 255);
	strbuf_release(&compressed);
}

void test_zlib__zero_stream_cleanup(void)
{
	git_zstream stream = { 0 };
	unsigned char byte;

	stream.next_in = stream.next_out = &byte;
	cl_assert_equal_i(git_deflate_abort(&stream), Z_STREAM_ERROR);
}
