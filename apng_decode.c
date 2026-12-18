/*
 * APNG decoding on top of an unmodified libpng - see apng_decode.h.
 *
 * Structure (PNG Third Edition, section 11.3.6 and annex on APNG):
 *   acTL  num_frames, num_plays                    before the first IDAT
 *   fcTL  sequence, width, height, x, y, delay_num, delay_den,
 *         dispose_op, blend_op                     one per frame
 *   IDAT  the default image - frame 0 when an fcTL precedes it
 *   fdAT  sequence, then the data of the other frames
 * fcTL and fdAT share one sequence, starting at 0 with no gap.
 *
 * Errors in the animation chunks drop the animation and leave the default
 * image, as the specification recommends; a file without acTL, or with acTL
 * after the image data, is a still PNG and its fcTL/fdAT are ignored.
 */
#include "apng_decode.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <png.h>

/* Canvas and frames are kept as RGBA; this bounds what a file can ask for
 * (128 MB of canvas). */
#define APNGD_MAX_PIXELS (1u << 25)

enum { DISPOSE_NONE = 0, DISPOSE_BACKGROUND = 1, DISPOSE_PREVIOUS = 2 };
enum { BLEND_SOURCE = 0, BLEND_OVER = 1 };

typedef struct {
	const unsigned char *p;
	size_t n;
} apngd_seg;

typedef struct {
	unsigned w, h, x, y;
	unsigned delay_num, delay_den;
	unsigned dispose, blend;
	size_t first_seg, nb_segs;
	unsigned long long cts;
	unsigned dur;
} apngd_frame;

struct apngd {
	unsigned char *data;
	size_t size;
	unsigned char ihdr[13];
	const unsigned char *plte, *trns; /* whole chunks, copied as they are */
	size_t plte_n, trns_n;

	apngd_seg *segs;
	size_t nb_segs, alloc_segs;
	size_t idat_first, idat_nb;       /* the default image */

	apngd_frame *frames;
	unsigned nb_frames, alloc_frames;

	apngd_info info;
	int still;
	unsigned next, emitted;
	unsigned long long still_dur;

	unsigned char *canvas, *saved, *pix;
	unsigned prev_dispose, prev_x, prev_y, prev_w, prev_h;

	unsigned char *buf;               /* the PNG datastream given to libpng */
	size_t buf_alloc;

	/* libpng callbacks */
	int in_data, data_warn;
	char msg[160];
	const char *warning;
	char warnbuf[200];
};

/* ---- CRC-32 of the PNG specification (annex D), table built on first use */

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void)
{
	uint32_t n, k, c;
	for (n = 0; n < 256; n++) {
		c = n;
		for (k = 0; k < 8; k++)
			c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
		crc_table[n] = c;
	}
	crc_ready = 1;
}

static uint32_t crc_update(uint32_t crc, const unsigned char *p, size_t n)
{
	while (n--)
		crc = crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return crc;
}

static uint32_t be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static unsigned be16(const unsigned char *p)
{
	return ((unsigned)p[0] << 8) | p[1];
}

static void put32(unsigned char *p, uint32_t v)
{
	p[0] = (unsigned char)(v >> 24);
	p[1] = (unsigned char)(v >> 16);
	p[2] = (unsigned char)(v >> 8);
	p[3] = (unsigned char)v;
}

static int add_seg(apngd *d, const unsigned char *p, size_t n)
{
	if (d->nb_segs == d->alloc_segs) {
		size_t na = d->alloc_segs ? 2 * d->alloc_segs : 64;
		apngd_seg *s = (apngd_seg *)realloc(d->segs, na * sizeof(*s));
		if (!s)
			return -1;
		d->segs = s;
		d->alloc_segs = na;
	}
	d->segs[d->nb_segs].p = p;
	d->segs[d->nb_segs].n = n;
	d->nb_segs++;
	return 0;
}

static apngd_frame *add_frame(apngd *d)
{
	if (d->nb_frames == d->alloc_frames) {
		unsigned na = d->alloc_frames ? 2 * d->alloc_frames : 16;
		apngd_frame *f = (apngd_frame *)realloc(d->frames, na * sizeof(*f));
		if (!f)
			return NULL;
		d->frames = f;
		d->alloc_frames = na;
	}
	memset(&d->frames[d->nb_frames], 0, sizeof(apngd_frame));
	return &d->frames[d->nb_frames++];
}

static unsigned long long gcd64(unsigned long long a, unsigned long long b)
{
	while (b) {
		unsigned long long t = a % b;
		a = b;
		b = t;
	}
	return a;
}

/* Frame timing. A delay of 10 ms or less is shown for 100 ms, as browsers do
 * (and as they do for GIF): files written for them rely on it, and a zero
 * duration has no meaning in a timed stream. The timescale is the least
 * common multiple of the delay denominators, so that every time is exact
 * (raised to a multiple of at least 1000); past 1 MHz it falls back to
 * milliseconds, rounded on the running sum. */
/* seconds to rounded milliseconds; llround is not exported by every solver */
static unsigned long long ms_round(double sec)
{
	return (unsigned long long)(sec * 1000 + 0.5);
}

static void compute_timing(apngd *d)
{
	unsigned i;
	unsigned long long ts = 1;
	int exact = 1;

	for (i = 0; i < d->nb_frames; i++) {
		apngd_frame *f = &d->frames[i];
		unsigned long long num = f->delay_num, den = f->delay_den ? f->delay_den : 100, g;
		if (num * 1000 <= 10 * den) {
			num = 1;
			den = 10;
		}
		g = gcd64(num, den);
		f->delay_num = (unsigned)(num / g);
		f->delay_den = (unsigned)(den / g);
		if (exact) {
			ts = ts / gcd64(ts, f->delay_den) * f->delay_den;
			if (ts > 1000000)
				exact = 0;
		}
	}
	/* a whole multiple, so that a file of one-second frames does not end up
	 * with a timescale of 1 */
	if (exact && ts < 1000)
		ts *= (1000 + ts - 1) / ts;
	if (exact) {
		unsigned long long t = 0;
		for (i = 0; i < d->nb_frames; i++) {
			apngd_frame *f = &d->frames[i];
			unsigned long long dur = (unsigned long long)f->delay_num * (ts / f->delay_den);
			if (dur > 0xFFFFFFFFull) {
				exact = 0;
				break;
			}
			f->cts = t;
			f->dur = (unsigned)dur;
			t += dur;
		}
		if (exact)
			d->info.duration = t;
	}
	if (!exact) {
		double sec = 0;
		ts = 1000;
		for (i = 0; i < d->nb_frames; i++) {
			apngd_frame *f = &d->frames[i];
			unsigned long long next;
			f->cts = ms_round(sec);
			sec += (double)f->delay_num / f->delay_den;
			next = ms_round(sec);
			f->dur = (unsigned)(next - f->cts);
		}
		d->info.duration = ms_round(sec);
	}
	d->info.timescale = (unsigned)ts;
	d->info.frame_duration = d->nb_frames ? d->frames[0].dur : 0;
	for (i = 1; i < d->nb_frames; i++)
		if (d->frames[i].dur != d->info.frame_duration)
			d->info.frame_duration = 0;
}

static void set_still(apngd *d)
{
	d->still = 1;
	d->info.animated = 0;
	d->info.default_hidden = 0;
	d->info.frames = 1;
	d->info.plays = 0;
	d->info.timescale = 1000;
	d->info.duration = 100;
	d->info.frame_duration = 100;
}

/* Walks the chunks once. Returns NULL, or why the file cannot be shown. */
static const char *parse(apngd *d)
{
	const unsigned char *data = d->data;
	size_t pos = 8;
	int seen_ihdr = 0, idat_run = 0, idat_done = 0, actl = 0, frame0_mismatch = 0;
	int cur = -1, cur_has_data = 0, frame0_is_idat = 0;
	unsigned declared = 0, plays = 0;
	uint32_t seq = 0;
	const char *anim_err = NULL;
	unsigned W = 0, H = 0;

	while (pos + 12 <= d->size) {
		uint32_t len = be32(data + pos);
		const unsigned char *type = data + pos + 4, *body = data + pos + 8;
		int crc_ok, is_idat;

		if (len > 0x7FFFFFFFu || len > d->size - pos - 12) {
			if (!d->idat_nb)
				return "truncated file";
			anim_err = anim_err ? anim_err : "truncated file";
			break;
		}
		crc_ok = (crc_update(0xFFFFFFFFu, type, (size_t)len + 4) ^ 0xFFFFFFFFu) == be32(body + len);
		is_idat = !memcmp(type, "IDAT", 4);

		if (!seen_ihdr) {
			if (memcmp(type, "IHDR", 4) || len != 13 || !crc_ok)
				return "missing or damaged IHDR";
			W = be32(body);
			H = be32(body + 4);
			if (!W || !H || W > 0x7FFFFFFFu || H > 0x7FFFFFFFu)
				return "invalid picture size";
			if ((unsigned long long)W * H > APNGD_MAX_PIXELS)
				return "picture too large";
			memcpy(d->ihdr, body, 13);
			d->info.width = W;
			d->info.height = H;
			seen_ihdr = 1;
		} else if (is_idat) {
			if (!crc_ok)
				return "IDAT CRC error";
			if (idat_done) {
				anim_err = anim_err ? anim_err : "IDAT after the end of the image data";
			} else {
				if (!idat_run)
					d->idat_first = d->nb_segs;
				if (add_seg(d, body, len))
					return "out of memory";
				d->idat_nb++;
				idat_run = 1;
				if (cur >= 0) {
					/* an fcTL came before the image data: it is frame 0 */
					frame0_is_idat = 1;
					d->frames[cur].nb_segs++;
					cur_has_data = 1;
				}
			}
		} else if (!memcmp(type, "PLTE", 4)) {
			if (!crc_ok)
				return "PLTE CRC error";
			if (!idat_run && !d->plte) {
				d->plte = data + pos;
				d->plte_n = (size_t)len + 12;
			}
		} else if (!memcmp(type, "tRNS", 4)) {
			if (crc_ok && !idat_run && !d->trns) {
				d->trns = data + pos;
				d->trns_n = (size_t)len + 12;
			}
		} else if (!memcmp(type, "acTL", 4)) {
			if (idat_run) {
				/* too late: the file is a still PNG */
			} else if (actl) {
				anim_err = anim_err ? anim_err : "repeated acTL";
			} else if (!crc_ok || len != 8) {
				anim_err = anim_err ? anim_err : "damaged acTL";
				actl = 1;
			} else {
				declared = be32(body);
				plays = be32(body + 4);
				if (!declared || declared > 0x7FFFFFFFu || plays > 0x7FFFFFFFu)
					anim_err = anim_err ? anim_err : "invalid acTL values";
				actl = 1;
			}
		} else if (!memcmp(type, "fcTL", 4)) {
			apngd_frame *f;
			uint32_t fw, fh, fx, fy;
			if (!crc_ok || len != 26) {
				anim_err = anim_err ? anim_err : "damaged fcTL";
				goto next;
			}
			if (be32(body) != seq)
				anim_err = anim_err ? anim_err : "fcTL out of sequence";
			seq++;
			if (cur >= 0 && !cur_has_data)
				anim_err = anim_err ? anim_err : "frame without data";
			if (idat_run && !idat_done)
				idat_done = 1;
			fw = be32(body + 4);
			fh = be32(body + 8);
			fx = be32(body + 12);
			fy = be32(body + 16);
			if (!fw || !fh || (unsigned long long)fx + fw > W || (unsigned long long)fy + fh > H
				|| body[24] > DISPOSE_PREVIOUS || body[25] > BLEND_OVER) {
				anim_err = anim_err ? anim_err : "invalid fcTL values";
				if (!idat_run)
					frame0_mismatch = 1;
				goto next;
			}
			if (!idat_run && (fx || fy || fw != W || fh != H))
				frame0_mismatch = 1;
			f = add_frame(d);
			if (!f)
				return "out of memory";
			f->w = fw;
			f->h = fh;
			f->x = fx;
			f->y = fy;
			f->delay_num = be16(body + 20);
			f->delay_den = be16(body + 22);
			f->dispose = body[24];
			f->blend = body[25];
			f->first_seg = d->nb_segs;
			cur = (int)(d->nb_frames - 1);
			cur_has_data = 0;
		} else if (!memcmp(type, "fdAT", 4)) {
			if (!crc_ok || len < 4) {
				anim_err = anim_err ? anim_err : "damaged fdAT";
				goto next;
			}
			if (be32(body) != seq)
				anim_err = anim_err ? anim_err : "fdAT out of sequence";
			seq++;
			if (!idat_run || cur < 0 || (cur == 0 && frame0_is_idat)) {
				anim_err = anim_err ? anim_err : "fdAT without its fcTL";
				goto next;
			}
			if (d->frames[cur].nb_segs && d->frames[cur].first_seg + d->frames[cur].nb_segs != d->nb_segs) {
				anim_err = anim_err ? anim_err : "fdAT out of place";
				goto next;
			}
			if (add_seg(d, body + 4, len - 4))
				return "out of memory";
			d->frames[cur].nb_segs++;
			cur_has_data = 1;
		} else if (!memcmp(type, "IEND", 4)) {
			break;
		}
next:
		if (idat_run && !is_idat)
			idat_done = 1;
		pos += (size_t)len + 12;
	}

	if (!seen_ihdr)
		return "missing IHDR";
	if (!d->idat_nb)
		return "no image data";
	if (!actl) {
		set_still(d);
		return NULL;
	}
	/* the default image is frame 0 and its fcTL does not describe it: no
	 * picture of this file can be trusted */
	if (frame0_mismatch)
		return "fcTL of the default image does not match IHDR";
	if (cur >= 0 && !cur_has_data)
		anim_err = anim_err ? anim_err : "frame without data";
	if (!anim_err && d->nb_frames != declared)
		anim_err = "acTL num_frames does not match the frames";
	if (anim_err) {
		snprintf(d->warnbuf, sizeof(d->warnbuf), "animation dropped (%s), default image shown", anim_err);
		d->warning = d->warnbuf;
		set_still(d);
		return NULL;
	}
	d->info.animated = 1;
	d->info.default_hidden = !frame0_is_idat;
	d->info.frames = d->nb_frames;
	d->info.plays = plays;
	compute_timing(d);
	return NULL;
}

apngd *apngd_open(const unsigned char *data, size_t size, const char **err)
{
	static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	const char *e;
	apngd *d;
	size_t px;

	if (err)
		*err = NULL;
	if (!crc_ready)
		crc_init();
	if (!data || size < 8 + 25 || memcmp(data, sig, 8)) {
		if (err)
			*err = "not a PNG file";
		return NULL;
	}
	d = (apngd *)calloc(1, sizeof(apngd));
	if (!d || !(d->data = (unsigned char *)malloc(size))) {
		free(d);
		if (err)
			*err = "out of memory";
		return NULL;
	}
	memcpy(d->data, data, size);
	d->size = size;

	e = parse(d);
	if (!e) {
		px = (size_t)d->info.width * d->info.height * 4;
		d->canvas = (unsigned char *)calloc(1, px);
		d->pix = (unsigned char *)malloc(px);
		if (!d->canvas || !d->pix)
			e = "out of memory";
	}
	if (e) {
		apngd_close(d);
		if (err)
			*err = e;
		return NULL;
	}
	return d;
}

void apngd_get_info(const apngd *d, apngd_info *info)
{
	*info = d->info;
}

const unsigned char *apngd_canvas(const apngd *d)
{
	return d->canvas;
}

const char *apngd_warning(const apngd *d)
{
	return d->warning;
}

void apngd_close(apngd *d)
{
	if (!d)
		return;
	free(d->data);
	free(d->segs);
	free(d->frames);
	free(d->canvas);
	free(d->saved);
	free(d->pix);
	free(d->buf);
	free(d);
}

/* ---- one frame through libpng */

typedef struct {
	const unsigned char *p;
	size_t n, pos;
} apngd_reader;

static void read_fn(png_structp png, png_bytep out, size_t n)
{
	apngd_reader *r = (apngd_reader *)png_get_io_ptr(png);
	if (n > r->n - r->pos)
		png_error(png, "unexpected end of data");
	memcpy(out, r->p + r->pos, n);
	r->pos += n;
}

static void error_fn(png_structp png, png_const_charp msg)
{
	apngd *d = (apngd *)png_get_error_ptr(png);
	snprintf(d->msg, sizeof(d->msg), "%s", msg ? msg : "libpng error");
	png_longjmp(png, 1);
}

/* Benign errors are warnings when reading. Once the image data is being read,
 * the only ones left are about its amount ("Too much image data", "Extra
 * compressed data"): an fdAT sequence of the wrong size, which the APNG
 * specification makes an error. */
static void warning_fn(png_structp png, png_const_charp msg)
{
	apngd *d = (apngd *)png_get_error_ptr(png);
	if (d->in_data) {
		d->data_warn = 1;
		snprintf(d->msg, sizeof(d->msg), "%s", msg ? msg : "libpng warning");
	}
}

/* A PNG datastream for one picture: the file's IHDR with the frame's size,
 * PLTE and tRNS, the frame's data as a single IDAT, IEND. */
static size_t build_stream(apngd *d, unsigned w, unsigned h, size_t first, size_t nb)
{
	static const unsigned char sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
	static const unsigned char iend[12] = { 0, 0, 0, 0, 'I', 'E', 'N', 'D', 0xAE, 0x42, 0x60, 0x82 };
	size_t data_n = 0, need, i, o;
	unsigned char *b, *idat;

	for (i = 0; i < nb; i++)
		data_n += d->segs[first + i].n;
	need = 8 + 25 + d->plte_n + d->trns_n + 12 + data_n + 12;
	if (data_n > 0x7FFFFFFFu)
		return 0;
	if (need > d->buf_alloc) {
		b = (unsigned char *)realloc(d->buf, need);
		if (!b)
			return 0;
		d->buf = b;
		d->buf_alloc = need;
	}
	b = d->buf;
	memcpy(b, sig, 8);
	o = 8;
	put32(b + o, 13);
	memcpy(b + o + 4, "IHDR", 4);
	put32(b + o + 8, w);
	put32(b + o + 12, h);
	memcpy(b + o + 16, d->ihdr + 8, 5);
	put32(b + o + 21, crc_update(0xFFFFFFFFu, b + o + 4, 17) ^ 0xFFFFFFFFu);
	o += 25;
	if (d->plte) {
		memcpy(b + o, d->plte, d->plte_n);
		o += d->plte_n;
	}
	if (d->trns) {
		memcpy(b + o, d->trns, d->trns_n);
		o += d->trns_n;
	}
	put32(b + o, (uint32_t)data_n);
	memcpy(b + o + 4, "IDAT", 4);
	idat = b + o + 4;
	o += 8;
	for (i = 0; i < nb; i++) {
		memcpy(b + o, d->segs[first + i].p, d->segs[first + i].n);
		o += d->segs[first + i].n;
	}
	put32(b + o, crc_update(0xFFFFFFFFu, idat, data_n + 4) ^ 0xFFFFFFFFu);
	o += 4;
	memcpy(b + o, iend, 12);
	return o + 12;
}

/* Decodes the stream in d->buf to RGBA 8-bit. Colour is taken as stored:
 * no gamma or colour-space conversion, as the PNG decoder of this player. */
static int decode_png(apngd *d, size_t n, unsigned w, unsigned h, unsigned char *out, int strict)
{
	png_structp png;
	png_infop info;
	png_bytep *rows;
	apngd_reader rd;
	unsigned i;
	int ct;

	rd.p = d->buf;
	rd.n = n;
	rd.pos = 0;
	d->in_data = d->data_warn = 0;
	d->msg[0] = 0;
	rows = (png_bytep *)malloc(h * sizeof(png_bytep));
	if (!rows) {
		snprintf(d->msg, sizeof(d->msg), "out of memory");
		return -1;
	}
	for (i = 0; i < h; i++)
		rows[i] = out + (size_t)i * w * 4;
	png = png_create_read_struct(PNG_LIBPNG_VER_STRING, d, error_fn, warning_fn);
	info = png ? png_create_info_struct(png) : NULL;
	if (!info) {
		png_destroy_read_struct(&png, NULL, NULL);
		free(rows);
		snprintf(d->msg, sizeof(d->msg), "out of memory");
		return -1;
	}
	if (setjmp(png_jmpbuf(png))) {
		png_destroy_read_struct(&png, &info, NULL);
		free(rows);
		d->in_data = 0;
		return -1;
	}
	png_set_read_fn(png, &rd, read_fn);
	png_read_info(png, info);
	ct = png_get_color_type(png, info);
	if (ct == PNG_COLOR_TYPE_PALETTE)
		png_set_palette_to_rgb(png);
	if (ct == PNG_COLOR_TYPE_GRAY && png_get_bit_depth(png, info) < 8)
		png_set_expand_gray_1_2_4_to_8(png);
	if (png_get_valid(png, info, PNG_INFO_tRNS))
		png_set_tRNS_to_alpha(png);
	else if (!(ct & PNG_COLOR_MASK_ALPHA))
		png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
	if (png_get_bit_depth(png, info) == 16)
		png_set_scale_16(png);
	if (!(ct & PNG_COLOR_MASK_COLOR))
		png_set_gray_to_rgb(png);
	png_set_interlace_handling(png);
	png_read_update_info(png, info);
	if (png_get_image_width(png, info) != w || png_get_image_height(png, info) != h
		|| png_get_rowbytes(png, info) != (size_t)w * 4)
		png_error(png, "unexpected output layout");
	d->in_data = 1;
	png_read_image(png, rows);
	png_read_end(png, NULL);
	d->in_data = 0;
	png_destroy_read_struct(&png, &info, NULL);
	free(rows);
	if (strict && d->data_warn)
		return -1;
	return 0;
}

static void to_rgb(const apngd *d, unsigned char *rgb)
{
	size_t i, n = (size_t)d->info.width * d->info.height;
	const unsigned char *s = d->canvas;
	for (i = 0; i < n; i++, s += 4, rgb += 3) {
		rgb[0] = s[0];
		rgb[1] = s[1];
		rgb[2] = s[2];
	}
}

static void clear_rect(apngd *d, unsigned x, unsigned y, unsigned w, unsigned h)
{
	unsigned j;
	for (j = 0; j < h; j++)
		memset(d->canvas + (((size_t)(y + j) * d->info.width) + x) * 4, 0, (size_t)w * 4);
}

static void copy_rect(apngd *d, unsigned char *dst, const unsigned char *src,
	unsigned x, unsigned y, unsigned w, unsigned h)
{
	unsigned j;
	for (j = 0; j < h; j++) {
		size_t o = (((size_t)(y + j) * d->info.width) + x) * 4;
		memcpy(dst + o, src + o, (size_t)w * 4);
	}
}

/* APNG_BLEND_OP_OVER, non-premultiplied, with the formula of the PNG
 * specification ("Alpha channel processing"):
 *   a = as + ad (1 - as)        c = (cs as + cd ad (1 - as)) / a
 * on 8-bit values: a*255 = as*255 + ad*(255-as) is exact, and both results
 * are rounded to the nearest. */
static void blend_over(unsigned char *dp, const unsigned char *sp, unsigned w)
{
	unsigned i, k;
	for (i = 0; i < w; i++, dp += 4, sp += 4) {
		unsigned as = sp[3], ad, a255;
		if (as == 255) {
			memcpy(dp, sp, 4);
			continue;
		}
		if (as == 0)
			continue;
		ad = dp[3];
		a255 = as * 255 + ad * (255 - as);
		for (k = 0; k < 3; k++)
			dp[k] = (unsigned char)((sp[k] * as * 255 + dp[k] * ad * (255 - as) + a255 / 2) / a255);
		dp[3] = (unsigned char)((a255 + 127) / 255);
	}
}

static int next_still(apngd *d, unsigned char *rgb, unsigned long long *cts, unsigned *duration)
{
	size_t n;
	if (d->next)
		return 0;
	n = build_stream(d, d->info.width, d->info.height, d->idat_first, d->idat_nb);
	if (!n || decode_png(d, n, d->info.width, d->info.height, d->canvas, 0))
		return -1;
	to_rgb(d, rgb);
	*cts = 0;
	*duration = (unsigned)d->info.duration;
	d->next = 1;
	d->emitted++;
	return 1;
}

int apngd_next(apngd *d, unsigned char *rgb, unsigned long long *cts, unsigned *duration)
{
	apngd_frame *f;
	unsigned dispose, j;
	size_t n;

	if (d->still)
		return next_still(d, rgb, cts, duration);
	if (d->next >= d->nb_frames)
		return 0;
	f = &d->frames[d->next];

	/* the previous frame's disposal, now that it has been shown */
	if (d->next) {
		if (d->prev_dispose == DISPOSE_BACKGROUND)
			clear_rect(d, d->prev_x, d->prev_y, d->prev_w, d->prev_h);
		else if (d->prev_dispose == DISPOSE_PREVIOUS)
			copy_rect(d, d->canvas, d->saved, d->prev_x, d->prev_y, d->prev_w, d->prev_h);
	}
	/* on the first frame there is nothing to go back to: the specification
	 * treats PREVIOUS as BACKGROUND there */
	dispose = f->dispose;
	if (!d->next && dispose == DISPOSE_PREVIOUS)
		dispose = DISPOSE_BACKGROUND;
	if (dispose == DISPOSE_PREVIOUS) {
		if (!d->saved) {
			d->saved = (unsigned char *)malloc((size_t)d->info.width * d->info.height * 4);
			if (!d->saved) {
				snprintf(d->msg, sizeof(d->msg), "out of memory");
				goto fail;
			}
		}
		copy_rect(d, d->saved, d->canvas, f->x, f->y, f->w, f->h);
	}

	n = build_stream(d, f->w, f->h, f->first_seg, f->nb_segs);
	if (!n) {
		snprintf(d->msg, sizeof(d->msg), "out of memory");
		goto fail;
	}
	if (decode_png(d, n, f->w, f->h, d->pix, 1))
		goto fail;

	for (j = 0; j < f->h; j++) {
		unsigned char *dp = d->canvas + (((size_t)(f->y + j) * d->info.width) + f->x) * 4;
		const unsigned char *sp = d->pix + (size_t)j * f->w * 4;
		if (f->blend == BLEND_SOURCE)
			memcpy(dp, sp, (size_t)f->w * 4);
		else
			blend_over(dp, sp, f->w);
	}
	to_rgb(d, rgb);
	*cts = f->cts;
	*duration = f->dur;
	d->prev_dispose = dispose;
	d->prev_x = f->x;
	d->prev_y = f->y;
	d->prev_w = f->w;
	d->prev_h = f->h;
	d->next++;
	d->emitted++;
	return 1;

fail:
	if (!d->emitted) {
		/* nothing shown yet: fall back to the default image */
		snprintf(d->warnbuf, sizeof(d->warnbuf), "frame %u: %s - animation dropped, default image shown", d->next, d->msg);
		d->warning = d->warnbuf;
		memset(d->canvas, 0, (size_t)d->info.width * d->info.height * 4);
		set_still(d);
		d->next = 0;
		return next_still(d, rgb, cts, duration);
	}
	snprintf(d->warnbuf, sizeof(d->warnbuf), "frame %u: %s - animation stopped", d->next, d->msg);
	d->warning = d->warnbuf;
	d->next = d->nb_frames;
	return 0;
}
