/*
 * APNG (animated PNG) decoding on top of an unmodified libpng, with no GPAC
 * type: this file also builds natively, which is how it is checked against
 * other decoders (test_signals/tools/check_apng_samples.py).
 *
 * libpng only reads still pictures: its APNG chunks (acTL, fcTL, fdAT) are
 * kept as unknown chunks. Each frame is therefore handed to libpng as a PNG
 * datastream of its own - the file's IHDR with the frame's size, its PLTE and
 * tRNS, the frame's data as one IDAT - and the pictures are composited here,
 * on an RGBA canvas, following the dispose and blend operations of the
 * specification (PNG Third Edition, W3C 2025, which took APNG in).
 */
#ifndef APNG_DECODE_H
#define APNG_DECODE_H

#include <stddef.h>

typedef struct apngd apngd;

typedef struct {
	unsigned width, height;        /* canvas size, from IHDR */
	unsigned frames;               /* frames apngd_next will give */
	unsigned plays;                /* acTL num_plays, 0 = forever; 0 for a still */
	int animated;                  /* 1 if the file plays as an animation */
	int default_hidden;            /* the IDAT picture is not part of the animation */
	unsigned timescale;            /* unit of cts and durations */
	unsigned long long duration;   /* sum of the frame durations, in timescale */
	unsigned frame_duration;       /* the common duration, 0 if frames differ */
} apngd_info;

/* Reads the chunk structure. The data is copied. Returns NULL if the file is
 * not a PNG that can be shown at all; *err (if given) then holds a reason.
 * A file whose animation is invalid opens as its default image, still, as the
 * specification recommends - apngd_get_info tells which. */
apngd *apngd_open(const unsigned char *data, size_t size, const char **err);

void apngd_get_info(const apngd *d, apngd_info *info);

/* Decodes the next frame onto the canvas and writes it, RGB 8-bit, width*3
 * bytes per line, into rgb (alpha is dropped). cts and duration are in
 * info.timescale. Returns 1 for a frame, 0 when there are no more, -1 on an
 * error before any frame - later errors end the animation and return 0. */
int apngd_next(apngd *d, unsigned char *rgb, unsigned long long *cts, unsigned *duration);

/* The RGBA canvas as the last frame left it, before that frame's disposal. */
const unsigned char *apngd_canvas(const apngd *d);

/* Why the animation was dropped or stopped, NULL if it was not. */
const char *apngd_warning(const apngd *d);

void apngd_close(apngd *d);

#endif
