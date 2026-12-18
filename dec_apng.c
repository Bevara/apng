/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / APNG decoder filter, based on libpng
 *  (http://www.libpng.org/pub/png/libpng.html).
 *
 *  APNG (animated PNG, part of PNG Third Edition) adds three chunks to PNG:
 *  acTL (frame count, loop count), fcTL (frame rectangle, delay, dispose and
 *  blend operations) and fdAT (frame data). The frames are decoded by an
 *  unmodified libpng, one PNG datastream per frame, and composited on a canvas
 *  by apng_decode.c, which does not see GPAC.
 *
 *  The filter takes the whole file and works like a demuxer: its output pid is
 *  created once the chunks have been read, so that the picture size is known
 *  when the graph is resolved, which happens at configure time, before any
 *  data flows. It then gives one frame per process call, each one the whole
 *  canvas. A still PNG is simply the one-frame case, and so is a file whose
 *  animation is invalid: its default image is shown, as the specification
 *  recommends.
 *
 *  Output is RGB: an RGBA pid has no adaptation path to the image writer in
 *  this build, so the alpha of the canvas is dropped, as the PNG decoder of
 *  this player does. The loop count is not applied: one pass is output.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>
#include <stdlib.h>

#include "apng_decode.h"

typedef struct
{
	GF_FilterPid *ipid, *opid;
	apngd *dec;
	apngd_info info;
	u32 nb_out;
	Bool done;
} GF_APNGDecCtx;

static GF_Err apngdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_APNGDecCtx *ctx = (GF_APNGDecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
			gf_filter_pid_remove(ctx->opid);
		ctx->opid = NULL;
		ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	ctx->ipid = pid;
	/* the whole file in one packet */
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	return GF_OK;
}

static Bool apngdec_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	if (evt->base.type == GF_FEVT_PLAY)
		gf_filter_post_process_task(filter);
	return GF_FALSE;
}

static GF_Err apngdec_open(GF_Filter *filter, GF_APNGDecCtx *ctx, const u8 *data, u32 size)
{
	const char *err = NULL;

	/* the data is copied: the packet can go */
	ctx->dec = apngd_open(data, size, &err);
	if (!ctx->dec)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[APNGDec] Cannot decode this file: %s\n", err ? err : "unknown error"));
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	apngd_get_info(ctx->dec, &ctx->info);
	if (apngd_warning(ctx->dec))
		GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[APNGDec] %s\n", apngd_warning(ctx->dec)));
	GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[APNGDec] %ux%u, %s, %u frame(s)%s, timescale %u, duration %u\n",
		ctx->info.width, ctx->info.height, ctx->info.animated ? "animated" : "still",
		ctx->info.frames, ctx->info.default_hidden ? ", default image not part of the animation" : "",
		ctx->info.timescale, (u32)ctx->info.duration));

	ctx->opid = gf_filter_pid_new(filter);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_RGB));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(ctx->info.width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(ctx->info.height));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(ctx->info.width * 3));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(ctx->info.timescale));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NB_FRAMES, &PROP_UINT(ctx->info.frames));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DURATION,
		&PROP_FRAC64_INT((s64)ctx->info.duration, ctx->info.timescale));
	/* the frame rate is only exact when every frame has the same delay;
	 * otherwise the average one is given */
	if (ctx->info.frame_duration)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_FPS, &PROP_FRAC_INT(ctx->info.timescale, ctx->info.frame_duration));
	else if (ctx->info.duration && ctx->info.duration * 1000 < 0xFFFFFFFFull)
		gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_FPS,
			&PROP_FRAC_INT((s32)((u64)ctx->info.frames * ctx->info.timescale * 1000 / ctx->info.duration), 1000));
	return GF_OK;
}

static GF_Err apngdec_process(GF_Filter *filter)
{
	GF_APNGDecCtx *ctx = (GF_APNGDecCtx *)gf_filter_get_udta(filter);
	GF_FilterPacket *pck;
	u8 *out;
	unsigned long long cts;
	unsigned dur;
	u32 vsize;
	int r;

	if (ctx->done)
		return GF_EOS;

	if (!ctx->dec)
	{
		const u8 *data;
		u32 size;
		GF_Err e;
		if (!ctx->ipid)
			return GF_OK;
		pck = gf_filter_pid_get_packet(ctx->ipid);
		if (!pck)
		{
			if (gf_filter_pid_is_eos(ctx->ipid))
			{
				ctx->done = GF_TRUE;
				return GF_EOS;
			}
			return GF_OK;
		}
		data = gf_filter_pck_get_data(pck, &size);
		e = data ? apngdec_open(filter, ctx, data, size) : GF_IO_ERR;
		gf_filter_pid_drop_packet(ctx->ipid);
		if (e)
		{
			/* no output pid exists yet: without this, the session waits
			 * for one forever and the page never gets its answer */
			ctx->done = GF_TRUE;
			gf_filter_setup_failure(filter, e);
			return e;
		}
	}

	if (gf_filter_pid_would_block(ctx->opid))
		return GF_OK;

	vsize = ctx->info.width * ctx->info.height * 3;
	pck = gf_filter_pck_new_alloc(ctx->opid, vsize, &out);
	if (!pck)
		return GF_OUT_OF_MEM;
	r = apngd_next(ctx->dec, out, &cts, &dur);
	if (r <= 0)
	{
		gf_filter_pck_discard(pck);
		/* GF_LOG is a block: braces around it */
		if (r < 0) {
			GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[APNGDec] Image data could not be decoded\n"));
		} else if (apngd_warning(ctx->dec)) {
			GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[APNGDec] %s\n", apngd_warning(ctx->dec)));
		}
		GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[APNGDec] %u frame(s) output\n", ctx->nb_out));
		gf_filter_pid_set_eos(ctx->opid);
		ctx->done = GF_TRUE;
		return r < 0 ? GF_NON_COMPLIANT_BITSTREAM : GF_EOS;
	}
	gf_filter_pck_set_cts(pck, (u64)cts);
	gf_filter_pck_set_duration(pck, dur);
	gf_filter_pck_set_sap(pck, GF_FILTER_SAP_1);
	gf_filter_pck_send(pck);
	ctx->nb_out++;

	gf_filter_post_process_task(filter);
	return GF_OK;
}

static void apngdec_finalize(GF_Filter *filter)
{
	GF_APNGDecCtx *ctx = (GF_APNGDecCtx *)gf_filter_get_udta(filter);
	apngd_close(ctx->dec);
	ctx->dec = NULL;
}

static const GF_FilterCapability APNGDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "apng|png"),
		CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_MIME, "image/apng|image/vnd.mozilla.apng|image/png"),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister APNGDecoderRegister = {
	.name = "apngdec",
	GF_FS_SET_DESCRIPTION("APNG (animated PNG) decoder")
		GF_FS_SET_HELP("This filter decodes animated PNG (APNG) files using libpng: every frame is composited onto the canvas following its dispose and blend operations and output in turn, with the timing carried by the file. A still PNG gives one frame.")
			.private_size = sizeof(GF_APNGDecCtx),
	SETCAPS(APNGDecCaps),
	.configure_pid = apngdec_configure_pid,
	.process = apngdec_process,
	.process_event = apngdec_process_event,
	.finalize = apngdec_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE apngdec_register(GF_FilterSession *session)
{
	return &APNGDecoderRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_apngdec(void) {
    gf_filter_auto_register("apngdec", apngdec_register);
}
