/*
 * zlib wrappers to make sure we don't silently miss errors
 * at init time.
 */
#include "git-compat-util.h"
#include "config.h"
#include "gettext.h"
#include "git-zlib.h"
#include "thread-utils.h"

static const char *zerr_to_string(int status)
{
	switch (status) {
	case Z_MEM_ERROR:
		return "out of memory";
	case Z_VERSION_ERROR:
		return "wrong version";
	case Z_NEED_DICT:
		return "needs dictionary";
	case Z_DATA_ERROR:
		return "data stream error";
	case Z_STREAM_ERROR:
		return "stream consistency error";
	default:
		return "unknown error";
	}
}

/*
 * avail_in and avail_out in zlib are counted in uInt, which typically
 * limits the size of the buffer we can use to 4GB when interacting
 * with zlib in a single call to inflate/deflate.
 */
/* #define ZLIB_BUF_MAX ((uInt)-1) */
#define ZLIB_BUF_MAX ((uInt) 1024 * 1024 * 1024) /* 1GB */

/* uLong is 32-bit on Windows, even on 64-bit systems */
#define ULONG_MAX_VALUE maximum_unsigned_value_of_type(uLong)
static inline uInt zlib_buf_cap(size_t len)
{
	return (ZLIB_BUF_MAX < len) ? ZLIB_BUF_MAX : len;
}

static void zlib_pre_call(git_zstream *s)
{
	s->z.next_in = s->next_in;
	s->z.next_out = s->next_out;
	s->z.total_in = (uLong)(s->total_in & ULONG_MAX_VALUE);
	s->z.total_out = (uLong)(s->total_out & ULONG_MAX_VALUE);
	s->z.avail_in = zlib_buf_cap(s->avail_in);
	s->z.avail_out = zlib_buf_cap(s->avail_out);
}

static void zlib_post_call(git_zstream *s, int status)
{
	size_t bytes_consumed;
	size_t bytes_produced;

	bytes_consumed = s->z.next_in - s->next_in;
	bytes_produced = s->z.next_out - s->next_out;
	/*
	 * zlib's total_out/total_in are uLong which may wrap for >4GB.
	 * We track our own totals and verify only the low bits match.
	 */
	if ((s->z.total_out & ULONG_MAX_VALUE) !=
	    ((s->total_out + bytes_produced) & ULONG_MAX_VALUE))
		BUG("total_out mismatch");
	/*
	 * zlib does not update total_in when it returns Z_NEED_DICT,
	 * causing a mismatch here. Skip the sanity check in that case.
	 */
	if (status != Z_NEED_DICT &&
	    (s->z.total_in & ULONG_MAX_VALUE) !=
	    ((s->total_in + bytes_consumed) & ULONG_MAX_VALUE))
		BUG("total_in mismatch");

	s->total_out += bytes_produced;
	s->total_in += bytes_consumed;
	/* zlib-ng marks `next_in` as `const`, so we have to cast it away. */
	s->next_in = (unsigned char *) s->z.next_in;
	s->next_out = s->z.next_out;
	s->avail_in -= bytes_consumed;
	s->avail_out -= bytes_produced;
}

static void zlib_inflate_init(git_zstream *strm)
{
	int status;

	zlib_pre_call(strm);
	status = inflateInit(&strm->z);
	zlib_post_call(strm, status);
	if (status == Z_OK)
		return;
	die("inflateInit: %s (%s)", zerr_to_string(status),
	    strm->z.msg ? strm->z.msg : "no message");
}

static void zlib_inflate_init_gzip_only(git_zstream *strm)
{
	/*
	 * Use default 15 bits, +16 is to accept only gzip and to
	 * yield Z_DATA_ERROR when fed zlib format.
	 */
	const int windowBits = 15 + 16;
	int status;

	zlib_pre_call(strm);
	status = inflateInit2(&strm->z, windowBits);
	zlib_post_call(strm, status);
	if (status == Z_OK)
		return;
	die("inflateInit2: %s (%s)", zerr_to_string(status),
	    strm->z.msg ? strm->z.msg : "no message");
}

static void zlib_inflate_end(git_zstream *strm)
{
	int status;

	zlib_pre_call(strm);
	status = inflateEnd(&strm->z);
	zlib_post_call(strm, status);
	if (status == Z_OK)
		return;
	error("inflateEnd: %s (%s)", zerr_to_string(status),
	      strm->z.msg ? strm->z.msg : "no message");
}

static int zlib_inflate(git_zstream *strm, int flush)
{
	int status;

	for (;;) {
		zlib_pre_call(strm);
		/* Never say Z_FINISH unless we are feeding everything */
		status = inflate(&strm->z,
				 (strm->z.avail_in != strm->avail_in)
				 ? 0 : flush);
		if (status == Z_MEM_ERROR)
			die("inflate: out of memory");
		zlib_post_call(strm, status);

		/*
		 * Let zlib work another round, while we can still
		 * make progress.
		 */
		if ((strm->avail_out && !strm->z.avail_out) &&
		    (status == Z_OK || status == Z_BUF_ERROR))
			continue;
		break;
	}

	switch (status) {
	/* Z_BUF_ERROR: normal, needs more space in the output buffer */
	case Z_BUF_ERROR:
	case Z_OK:
	case Z_STREAM_END:
		return status;
	default:
		break;
	}
	error("inflate: %s (%s)", zerr_to_string(status),
	      strm->z.msg ? strm->z.msg : "no message");
	return status;
}

static size_t zlib_deflate_bound(git_zstream *strm, size_t size)
{
#if SIZE_MAX > ULONG_MAX
	if (size > maximum_unsigned_value_of_type(uLong))
		/*
		 * deflateBound() takes uLong, which is 32-bit on
		 * Windows. For inputs above that range, return zlib's
		 * stored-block formula (the conservative path it would
		 * itself use for an unknown stream state) plus the
		 * worst-case wrapper overhead.
		 */
		return size + (size >> 5) + (size >> 7) + (size >> 11)
			+ 7 + 18;
#endif
	return deflateBound(&strm->z, (uLong)size);
}

static void zlib_deflate_init(git_zstream *strm, int level)
{
	int status;

	memset(strm, 0, sizeof(*strm));
	zlib_pre_call(strm);
	status = deflateInit(&strm->z, level);
	zlib_post_call(strm, status);
	if (status == Z_OK)
		return;
	die("deflateInit: %s (%s)", zerr_to_string(status),
	    strm->z.msg ? strm->z.msg : "no message");
}

static void do_git_deflate_init(git_zstream *strm, int level, int windowBits)
{
	int status;

	memset(strm, 0, sizeof(*strm));
	zlib_pre_call(strm);
	status = deflateInit2(&strm->z, level,
				  Z_DEFLATED, windowBits,
				  8, Z_DEFAULT_STRATEGY);
	zlib_post_call(strm, status);
	if (status == Z_OK)
		return;
	die("deflateInit2: %s (%s)", zerr_to_string(status),
	    strm->z.msg ? strm->z.msg : "no message");
}

static void zlib_deflate_init_gzip(git_zstream *strm, int level)
{
	/*
	 * Use default 15 bits, +16 is to generate gzip header/trailer
	 * instead of the zlib wrapper.
	 */
	do_git_deflate_init(strm, level, 15 + 16);
}

static void zlib_deflate_init_raw(git_zstream *strm, int level)
{
	/*
	 * Use default 15 bits, negate the value to get raw compressed
	 * data without zlib header and trailer.
	 */
	do_git_deflate_init(strm, level, -15);
}

static int zlib_deflate_abort(git_zstream *strm)
{
	int status;

	zlib_pre_call(strm);
	status = deflateEnd(&strm->z);
	zlib_post_call(strm, status);
	return status;
}

static void zlib_deflate_end(git_zstream *strm)
{
	int status = zlib_deflate_abort(strm);

	if (status == Z_OK)
		return;
	error("deflateEnd: %s (%s)", zerr_to_string(status),
	      strm->z.msg ? strm->z.msg : "no message");
}

static int zlib_deflate_end_gently(git_zstream *strm)
{
	int status;

	zlib_pre_call(strm);
	status = deflateEnd(&strm->z);
	zlib_post_call(strm, status);
	return status;
}

static int zlib_deflate(git_zstream *strm, int flush)
{
	int status;

	for (;;) {
		zlib_pre_call(strm);

		/* Never say Z_FINISH unless we are feeding everything */
		status = deflate(&strm->z,
				 (strm->z.avail_in != strm->avail_in)
				 ? 0 : flush);
		if (status == Z_MEM_ERROR)
			die("deflate: out of memory");
		zlib_post_call(strm, status);

		/*
		 * Let zlib work another round, while we can still
		 * make progress.
		 */
		if ((strm->avail_out && !strm->z.avail_out) &&
		    (status == Z_OK || status == Z_BUF_ERROR))
			continue;
		break;
	}

	switch (status) {
	/* Z_BUF_ERROR: normal, needs more space in the output buffer */
	case Z_BUF_ERROR:
	case Z_OK:
	case Z_STREAM_END:
		return status;
	default:
		break;
	}
	error("deflate: %s (%s)", zerr_to_string(status),
	      strm->z.msg ? strm->z.msg : "no message");
	return status;
}

struct git_zlib_backend {
	const char *name;
	void (*inflate_init)(git_zstream *);
	void (*inflate_init_gzip_only)(git_zstream *);
	void (*inflate_end)(git_zstream *);
	int (*inflate_run)(git_zstream *, int flush);
	size_t (*deflate_bound)(git_zstream *, size_t);
	void (*deflate_init)(git_zstream *, int level);
	void (*deflate_init_raw)(git_zstream *, int level);
	int (*deflate_abort)(git_zstream *);
	void (*deflate_end)(git_zstream *);
	int (*deflate_end_gently)(git_zstream *);
	int (*deflate_run)(git_zstream *, int flush);
};

static const struct git_zlib_backend zlib_backend = {
	.name = "zlib",
	.inflate_init = zlib_inflate_init,
	.inflate_init_gzip_only = zlib_inflate_init_gzip_only,
	.inflate_end = zlib_inflate_end,
	.inflate_run = zlib_inflate,
	.deflate_bound = zlib_deflate_bound,
	.deflate_init = zlib_deflate_init,
	.deflate_init_raw = zlib_deflate_init_raw,
	.deflate_abort = zlib_deflate_abort,
	.deflate_end = zlib_deflate_end,
	.deflate_end_gently = zlib_deflate_end_gently,
	.deflate_run = zlib_deflate,
};

#ifdef HAVE_SIROCCO
void *git_sirocco_inflate_new(int gzip);
int git_sirocco_inflate(void *strm, const unsigned char *next_in,
			size_t avail_in, unsigned char *next_out,
			size_t avail_out, int flush, size_t *consumed,
			size_t *produced, const char **msg);
void git_sirocco_inflate_free(void *strm);
void *git_sirocco_deflate_new(int level, int raw);
int git_sirocco_deflate(void *strm, const unsigned char *next_in,
			size_t avail_in, unsigned char *next_out,
			size_t avail_out, int flush, size_t *consumed,
			size_t *produced);
size_t git_sirocco_deflate_bound(const void *strm, size_t len);
int git_sirocco_deflate_end(void *strm);

static int sirocco_post_call(git_zstream *s, size_t consumed,
			     size_t produced, const char *msg,
			     int status, const char *operation)
{
	s->next_in += consumed;
	s->avail_in -= consumed;
	s->total_in += consumed;
	s->next_out += produced;
	s->avail_out -= produced;
	s->total_out += produced;
	s->z.msg = (char *)msg;
	if (status != Z_OK && status != Z_BUF_ERROR && status != Z_STREAM_END)
		error("%s: %s (%s)", operation, zerr_to_string(status),
		      msg ? msg : "no message");
	return status;
}

static void sirocco_inflate_init(git_zstream *s)
{
	s->backend_data = git_sirocco_inflate_new(0);
}

static void sirocco_inflate_init_gzip_only(git_zstream *s)
{
	s->backend_data = git_sirocco_inflate_new(1);
}

static void sirocco_inflate_end(git_zstream *s)
{
	git_sirocco_inflate_free(s->backend_data);
	s->backend_data = NULL;
	s->backend = NULL;
}

static int sirocco_inflate(git_zstream *s, int flush)
{
	size_t consumed, produced;
	const char *msg = NULL;
	int status = git_sirocco_inflate(s->backend_data,
					 s->next_in, s->avail_in,
					 s->next_out, s->avail_out, flush,
					 &consumed, &produced, &msg);

	return sirocco_post_call(s, consumed, produced, msg, status, "inflate");
}

static void do_sirocco_deflate_init(git_zstream *s, int level, int raw)
{
	memset(s, 0, sizeof(*s));
	s->backend_data = git_sirocco_deflate_new(level, raw);
	if (!s->backend_data)
		die("%s: %s (no message)", raw ? "deflateInit2" : "deflateInit",
		    zerr_to_string(Z_STREAM_ERROR));
}

static void sirocco_deflate_init(git_zstream *s, int level)
{
	do_sirocco_deflate_init(s, level, 0);
}

static void sirocco_deflate_init_raw(git_zstream *s, int level)
{
	do_sirocco_deflate_init(s, level, 1);
}

static int sirocco_deflate_abort(git_zstream *s)
{
	int status = git_sirocco_deflate_end(s->backend_data);

	s->backend_data = NULL;
	s->backend = NULL;
	return status;
}

static void sirocco_deflate_end(git_zstream *s)
{
	int status = sirocco_deflate_abort(s);

	if (status != Z_OK)
		error("deflateEnd: %s (no message)", zerr_to_string(status));
}

static int sirocco_deflate(git_zstream *s, int flush)
{
	size_t consumed, produced;
	int status = git_sirocco_deflate(s->backend_data,
					 s->next_in, s->avail_in,
					 s->next_out, s->avail_out, flush,
					 &consumed, &produced);

	return sirocco_post_call(s, consumed, produced, NULL, status, "deflate");
}

static size_t sirocco_deflate_bound(git_zstream *s, size_t size)
{
	return git_sirocco_deflate_bound(s->backend_data, size);
}

static const struct git_zlib_backend sirocco_backend = {
	.name = "sirocco",
	.inflate_init = sirocco_inflate_init,
	.inflate_init_gzip_only = sirocco_inflate_init_gzip_only,
	.inflate_end = sirocco_inflate_end,
	.inflate_run = sirocco_inflate,
	.deflate_bound = sirocco_deflate_bound,
	.deflate_init = sirocco_deflate_init,
	.deflate_init_raw = sirocco_deflate_init_raw,
	.deflate_abort = sirocco_deflate_abort,
	.deflate_end = sirocco_deflate_end,
	.deflate_end_gently = sirocco_deflate_abort,
	.deflate_run = sirocco_deflate,
};
#endif

static const struct git_zlib_backend *const backends[] = {
	&zlib_backend,
#ifdef HAVE_SIROCCO
	&sirocco_backend,
#endif
};

static const struct git_zlib_backend *selected_backend;
static pthread_once_t backend_once = PTHREAD_ONCE_INIT;

static int zlib_backend_config(const char *key, const char *value,
			       const struct config_context *ctx UNUSED,
			       void *data)
{
	char **backend = data;

	if (!strcmp(key, "core.zlibbackend")) {
		free(*backend);
		*backend = xstrdup(value ? value : "");
	}
	return 0;
}

static void choose_backend(void)
{
	const struct git_zlib_backend *backend = &zlib_backend;
	char *configured = NULL;
	const char *name = getenv("GIT_TEST_ZLIB_BACKEND");
	size_t i;

	if (!name || !*name) {
		read_early_config(NULL, zlib_backend_config, &configured);
		name = configured;
	}
	if (name) {
		for (i = 0; i < ARRAY_SIZE(backends); i++)
			if (!strcasecmp(name, backends[i]->name))
				break;
		if (i == ARRAY_SIZE(backends))
			die(_("unavailable or invalid zlib backend: '%s'"),
			    name);
		backend = backends[i];
	}
	free(configured);
#ifdef __GNUC__
	__atomic_store_n(&selected_backend, backend, __ATOMIC_RELAXED);
#else
	selected_backend = backend;
#endif
}

static const struct git_zlib_backend *default_backend(void)
{
	int ret;
#ifdef __GNUC__
	const struct git_zlib_backend *backend =
		__atomic_load_n(&selected_backend, __ATOMIC_RELAXED);

	if (backend)
		return backend;
#endif
	ret = pthread_once(&backend_once, choose_backend);
	if (ret)
		die(_("cannot initialize zlib backend: %s"), strerror(ret));
	return selected_backend;
}

const char *git_zlib_backend_name(const git_zstream *strm)
{
	return strm->backend->name;
}

static const struct git_zlib_backend *stream_backend(git_zstream *strm)
{
	return strm->backend ? strm->backend : &zlib_backend;
}

void git_inflate_init(git_zstream *strm)
{
	const struct git_zlib_backend *backend = default_backend();

	backend->inflate_init(strm);
	strm->backend = backend;
}

void git_inflate_init_gzip_only(git_zstream *strm)
{
	const struct git_zlib_backend *backend = default_backend();

	backend->inflate_init_gzip_only(strm);
	strm->backend = backend;
}

void git_inflate_end(git_zstream *strm)
{
	stream_backend(strm)->inflate_end(strm);
}

int git_inflate(git_zstream *strm, int flush)
{
	return stream_backend(strm)->inflate_run(strm, flush);
}

size_t git_deflate_bound(git_zstream *strm, size_t size)
{
	return stream_backend(strm)->deflate_bound(strm, size);
}

void git_deflate_init(git_zstream *strm, int level)
{
	const struct git_zlib_backend *backend = default_backend();

	backend->deflate_init(strm, level);
	strm->backend = backend;
}

void git_deflate_init_gzip(git_zstream *strm, int level)
{
	/* Gzip writers may call zlib's deflateSetHeader() directly. */
	zlib_deflate_init_gzip(strm, level);
	strm->backend = &zlib_backend;
}

void git_deflate_init_raw(git_zstream *strm, int level)
{
	const struct git_zlib_backend *backend = default_backend();

	backend->deflate_init_raw(strm, level);
	strm->backend = backend;
}

int git_deflate_abort(git_zstream *strm)
{
	return stream_backend(strm)->deflate_abort(strm);
}

void git_deflate_end(git_zstream *strm)
{
	stream_backend(strm)->deflate_end(strm);
}

int git_deflate_end_gently(git_zstream *strm)
{
	return stream_backend(strm)->deflate_end_gently(strm);
}

int git_deflate(git_zstream *strm, int flush)
{
	return stream_backend(strm)->deflate_run(strm, flush);
}
