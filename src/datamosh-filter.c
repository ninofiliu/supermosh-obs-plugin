#include <obs-module.h>
#include <plugin-support.h>

#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#define CODEC_THREADS 4
#define STRETCH_FACTOR 2

struct datamosh_filter {
	/* Format of the incoming frames that the pipeline below is set up for */
	uint32_t width;
	uint32_t height;
	enum video_format format;
	bool ready;

	struct SwsContext *source_to_yuv;
	AVFrame *yuv;
	AVCodecContext *encoder;
	AVPacket *packet;
	AVCodecContext *decoder;
	AVFrame *decoded;
	struct SwsContext *decoded_to_source;
	int64_t next_pts;
};

/* H.264 baseline is 8-bit without alpha, so other formats are not supported */
static enum AVPixelFormat to_av_pixel_format(enum video_format format)
{
	switch (format) {
	case VIDEO_FORMAT_I420:
		return AV_PIX_FMT_YUV420P;
	case VIDEO_FORMAT_NV12:
		return AV_PIX_FMT_NV12;
	case VIDEO_FORMAT_YVYU:
		return AV_PIX_FMT_YVYU422;
	case VIDEO_FORMAT_YUY2:
		return AV_PIX_FMT_YUYV422;
	case VIDEO_FORMAT_UYVY:
		return AV_PIX_FMT_UYVY422;
	case VIDEO_FORMAT_RGBA:
		return AV_PIX_FMT_RGBA;
	case VIDEO_FORMAT_BGRA:
		return AV_PIX_FMT_BGRA;
	case VIDEO_FORMAT_BGRX:
		return AV_PIX_FMT_BGR0;
	case VIDEO_FORMAT_Y800:
		return AV_PIX_FMT_GRAY8;
	case VIDEO_FORMAT_I444:
		return AV_PIX_FMT_YUV444P;
	case VIDEO_FORMAT_BGR3:
		return AV_PIX_FMT_BGR24;
	case VIDEO_FORMAT_I422:
		return AV_PIX_FMT_YUV422P;
	default:
		return AV_PIX_FMT_NONE;
	}
}

static void close_pipeline(struct datamosh_filter *filter)
{
	sws_freeContext(filter->source_to_yuv);
	sws_freeContext(filter->decoded_to_source);
	filter->source_to_yuv = NULL;
	filter->decoded_to_source = NULL;
	av_frame_free(&filter->yuv);
	av_frame_free(&filter->decoded);
	av_packet_free(&filter->packet);
	avcodec_free_context(&filter->encoder);
	avcodec_free_context(&filter->decoder);
	filter->next_pts = 0;
	filter->ready = false;
}

static bool open_encoder(struct datamosh_filter *filter, int width, int height)
{
	const AVCodec *codec = avcodec_find_encoder_by_name("libx264");
	if (!codec)
		return false;

	AVCodecContext *encoder = filter->encoder = avcodec_alloc_context3(codec);
	if (!encoder)
		return false;

	encoder->width = width;
	encoder->height = height;
	encoder->pix_fmt = AV_PIX_FMT_YUV420P;
	encoder->time_base = (AVRational){1, 30};
	encoder->thread_count = CODEC_THREADS;

	/* zerolatency makes every frame sent produce its packet immediately */
	return av_opt_set(encoder->priv_data, "profile", "baseline", 0) >= 0 &&
	       av_opt_set(encoder->priv_data, "preset", "veryfast", 0) >= 0 &&
	       av_opt_set(encoder->priv_data, "tune", "zerolatency", 0) >= 0 &&
	       av_opt_set(encoder->priv_data, "crf", "23", 0) >= 0 && avcodec_open2(encoder, codec, NULL) >= 0;
}

static bool open_decoder(struct datamosh_filter *filter)
{
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
	if (!codec)
		return false;

	AVCodecContext *decoder = filter->decoder = avcodec_alloc_context3(codec);
	if (!decoder)
		return false;

	/* Frame threading would delay the output by several frames */
	decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
	decoder->thread_type = FF_THREAD_SLICE;
	decoder->thread_count = CODEC_THREADS;

	return avcodec_open2(decoder, codec, NULL) >= 0;
}

static bool open_pipeline(struct datamosh_filter *filter, const struct obs_source_frame *frame)
{
	const enum AVPixelFormat format = to_av_pixel_format(frame->format);
	if (format == AV_PIX_FMT_NONE) {
		obs_log(LOG_WARNING, "datamosh: unsupported video format %s", get_video_format_name(frame->format));
		return false;
	}

	/* 4:2:0 chroma needs even dimensions */
	const int source_width = (int)frame->width;
	const int source_height = (int)frame->height;
	const int width = source_width & ~1;
	const int height = source_height & ~1;

	if (!open_encoder(filter, width, height) || !open_decoder(filter)) {
		obs_log(LOG_ERROR, "datamosh: could not open the H.264 encoder or decoder");
		return false;
	}

	filter->source_to_yuv = sws_getContext(source_width, source_height, format, width, height, AV_PIX_FMT_YUV420P,
					       SWS_BILINEAR, NULL, NULL, NULL);
	filter->decoded_to_source = sws_getContext(width, height, AV_PIX_FMT_YUV420P, source_width, source_height,
						   format, SWS_BILINEAR, NULL, NULL, NULL);
	filter->packet = av_packet_alloc();
	filter->decoded = av_frame_alloc();
	filter->yuv = av_frame_alloc();
	if (!filter->source_to_yuv || !filter->decoded_to_source || !filter->packet || !filter->decoded || !filter->yuv)
		return false;

	filter->yuv->format = AV_PIX_FMT_YUV420P;
	filter->yuv->width = width;
	filter->yuv->height = height;
	if (av_frame_get_buffer(filter->yuv, 0) < 0)
		return false;

	obs_log(LOG_INFO, "datamosh: processing %dx%d %s as baseline H.264", source_width, source_height,
		get_video_format_name(frame->format));
	return true;
}

static bool prepare_pipeline(struct datamosh_filter *filter, const struct obs_source_frame *frame)
{
	if (filter->width == frame->width && filter->height == frame->height && filter->format == frame->format)
		return filter->ready;

	close_pipeline(filter);
	filter->width = frame->width;
	filter->height = frame->height;
	filter->format = frame->format;

	const bool ready = open_pipeline(filter, frame);
	if (!ready)
		close_pipeline(filter);
	filter->ready = ready;
	return ready;
}

static bool encode_frame(struct datamosh_filter *filter, const struct obs_source_frame *frame)
{
	if (av_frame_make_writable(filter->yuv) < 0)
		return false;

	sws_scale(filter->source_to_yuv, (const uint8_t *const *)frame->data, (const int *)frame->linesize, 0,
		  (int)frame->height, filter->yuv->data, filter->yuv->linesize);
	filter->yuv->pts = filter->next_pts++;
	return avcodec_send_frame(filter->encoder, filter->yuv) >= 0;
}

static void decode_packet(struct datamosh_filter *filter, const AVPacket *packet, struct obs_source_frame *output)
{
	if (avcodec_send_packet(filter->decoder, packet) < 0)
		return;

	while (avcodec_receive_frame(filter->decoder, filter->decoded) >= 0)
		sws_scale(filter->decoded_to_source, (const uint8_t *const *)filter->decoded->data,
			  filter->decoded->linesize, 0, filter->decoded->height, output->data,
			  (const int *)output->linesize);
}

/* The result is written back into the incoming frame, because libobs owns and recycles it */
static struct obs_source_frame *datamosh_filter_video(void *data, struct obs_source_frame *frame)
{
	struct datamosh_filter *filter = data;

	if (!prepare_pipeline(filter, frame) || !encode_frame(filter, frame))
		return frame;

	/* Stretch effect: packets A B C are played as A A B B C C, which applies all motion several times.
	 * The copies share the duration of one source frame, so only the last one is shown and no delay builds up. */
	while (avcodec_receive_packet(filter->encoder, filter->packet) >= 0) {
		for (int i = 0; i < STRETCH_FACTOR; i++)
			decode_packet(filter, filter->packet, frame);
		av_packet_unref(filter->packet);
	}

	return frame;
}

static const char *datamosh_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return obs_module_text("Datamosh");
}

static void *datamosh_create(obs_data_t *settings, obs_source_t *context)
{
	UNUSED_PARAMETER(settings);
	UNUSED_PARAMETER(context);
	return bzalloc(sizeof(struct datamosh_filter));
}

static void datamosh_destroy(void *data)
{
	struct datamosh_filter *filter = data;

	close_pipeline(filter);
	bfree(filter);
}

struct obs_source_info datamosh_filter_info = {
	.id = "supermosh_datamosh_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO,
	.get_name = datamosh_get_name,
	.create = datamosh_create,
	.destroy = datamosh_destroy,
	.filter_video = datamosh_filter_video,
};
