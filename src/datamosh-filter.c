#include <obs-module.h>
#include <plugin-support.h>
#include <graphics/vec4.h>
#include <util/dstr.h>

#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>

#define CODEC_THREADS 4
/* x264 uses the minimum allowed by H.264, unless it has many reference frames */
#define FRAME_NUMBER_BITS 4
/* OBS renders at its own frame rate, so a slower source shows the same picture several times. This many identical
 * renders in a row are ignored; beyond that the picture is considered still and is processed anyway. */
#define MAX_SKIPPED_DUPLICATES 4
#define SETTING_REPETITIONS "repetitions"
#define SETTING_BREAKING "breaking"
#define SETTING_GLIDE "glide"
#define SETTING_KEYFRAMES "keyframes"
#define SETTING_KEYFRAME_INTERVAL "keyframe_interval"
/* The shortcut switches between 1 and this */
#define TOGGLED_REPETITIONS 4

/* Keyboard shortcuts. The one without a setting toggles the filter itself. */
static const struct {
	const char *setting;
	const char *text;
} TOGGLES[] = {
	{NULL, "Toggle.Filter"},
	{SETTING_REPETITIONS, "Toggle.Repetitions"},
	{SETTING_BREAKING, "Toggle.Breaking"},
	{SETTING_GLIDE, "Toggle.Glide"},
	{SETTING_KEYFRAMES, "Toggle.Keyframes"},
};

struct datamosh_filter {
	obs_source_t *context;
	obs_hotkey_id hotkeys[OBS_COUNTOF(TOGGLES)];

	int repetitions;
	bool breaking;
	bool glide;
	bool keyframes;
	int keyframe_interval;

	/* GPU side: the source is rendered into render, read back through stage, and the result is uploaded to
	 * texture */
	gs_texrender_t *render;
	gs_stagesurf_t *stage;
	gs_texture_t *texture;

	/* Size of the source that the pipeline below is set up for */
	uint32_t width;
	uint32_t height;
	bool ready;
	/* Whether this video frame has been handled: a filter can be rendered several times per frame */
	bool processed;
	bool has_output;
	int skipped;

	struct SwsContext *source_to_yuv;
	AVFrame *input;
	AVFrame *yuv;
	AVCodecContext *encoder;
	AVPacket *packet;
	AVPacket *glide_packet;
	AVCodecContext *decoder;
	AVFrame *decoded;
	struct SwsContext *decoded_to_source;
	AVFrame *output;
	int64_t next_pts;
	int frame_number;
};

static void close_pipeline(struct datamosh_filter *filter)
{
	obs_enter_graphics();
	gs_stagesurface_destroy(filter->stage);
	gs_texture_destroy(filter->texture);
	obs_leave_graphics();
	filter->stage = NULL;
	filter->texture = NULL;

	sws_freeContext(filter->source_to_yuv);
	sws_freeContext(filter->decoded_to_source);
	filter->source_to_yuv = NULL;
	filter->decoded_to_source = NULL;
	av_frame_free(&filter->input);
	av_frame_free(&filter->yuv);
	av_frame_free(&filter->decoded);
	av_frame_free(&filter->output);
	av_packet_free(&filter->packet);
	av_packet_free(&filter->glide_packet);
	avcodec_free_context(&filter->encoder);
	avcodec_free_context(&filter->decoder);
	filter->next_pts = 0;
	filter->skipped = 0;
	filter->has_output = false;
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

	/* Keyframes wipe out the glitches, so x264 must not insert any by itself: encode_frame asks for them.
	 * zerolatency makes every frame sent produce its packet immediately. */
	return av_opt_set(encoder->priv_data, "x264-params", "keyint=infinite:scenecut=0", 0) >= 0 &&
	       av_opt_set(encoder->priv_data, "profile", "baseline", 0) >= 0 &&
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

static AVFrame *alloc_picture(enum AVPixelFormat format, int width, int height)
{
	AVFrame *frame = av_frame_alloc();
	if (!frame)
		return NULL;

	frame->format = format;
	frame->width = width;
	frame->height = height;
	if (av_frame_get_buffer(frame, 0) < 0)
		av_frame_free(&frame);
	return frame;
}

static bool open_pipeline(struct datamosh_filter *filter)
{
	/* 4:2:0 chroma needs even dimensions */
	const int source_width = (int)filter->width;
	const int source_height = (int)filter->height;
	const int width = source_width & ~1;
	const int height = source_height & ~1;

	if (!width || !height)
		return false;

	if (!open_encoder(filter, width, height) || !open_decoder(filter)) {
		obs_log(LOG_ERROR, "datamosh: could not open the H.264 encoder or decoder");
		return false;
	}

	filter->source_to_yuv = sws_getContext(source_width, source_height, AV_PIX_FMT_BGRA, width, height,
					       AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
	filter->decoded_to_source = sws_getContext(width, height, AV_PIX_FMT_YUV420P, source_width, source_height,
						   AV_PIX_FMT_BGRA, SWS_BILINEAR, NULL, NULL, NULL);
	filter->packet = av_packet_alloc();
	filter->glide_packet = av_packet_alloc();
	filter->decoded = av_frame_alloc();
	filter->input = alloc_picture(AV_PIX_FMT_BGRA, source_width, source_height);
	filter->yuv = alloc_picture(AV_PIX_FMT_YUV420P, width, height);
	filter->output = alloc_picture(AV_PIX_FMT_BGRA, source_width, source_height);
	filter->stage = gs_stagesurface_create(filter->width, filter->height, GS_BGRA);
	filter->texture = gs_texture_create(filter->width, filter->height, GS_BGRA, 1, NULL, GS_DYNAMIC);
	if (!filter->source_to_yuv || !filter->decoded_to_source || !filter->packet || !filter->glide_packet ||
	    !filter->decoded || !filter->input || !filter->yuv || !filter->output || !filter->stage ||
	    !filter->texture)
		return false;

	obs_log(LOG_INFO, "datamosh: processing %dx%d as baseline H.264", source_width, source_height);
	return true;
}

static bool prepare_pipeline(struct datamosh_filter *filter, uint32_t width, uint32_t height)
{
	if (filter->width == width && filter->height == height)
		return filter->ready;

	close_pipeline(filter);
	filter->width = width;
	filter->height = height;

	const bool ready = open_pipeline(filter);
	if (!ready)
		close_pipeline(filter);
	filter->ready = ready;
	return ready;
}

/* Draws everything below this filter into a texture */
static bool render_input(struct datamosh_filter *filter, obs_source_t *target, obs_source_t *parent)
{
	gs_texrender_reset(filter->render);

	gs_blend_state_push();
	gs_blend_function(GS_BLEND_ONE, GS_BLEND_ZERO);

	const bool began = gs_texrender_begin(filter->render, filter->width, filter->height);
	if (began) {
		struct vec4 clear_color;
		vec4_zero(&clear_color);
		gs_clear(GS_CLEAR_COLOR, &clear_color, 0.0f, 0);
		gs_ortho(0.0f, (float)filter->width, 0.0f, (float)filter->height, -100.0f, 100.0f);

		const uint32_t flags = obs_source_get_output_flags(parent);
		const bool custom_draw = (flags & OBS_SOURCE_CUSTOM_DRAW) != 0;
		const bool async = (flags & OBS_SOURCE_ASYNC) != 0;

		if (target == parent && !custom_draw && !async)
			obs_source_default_render(target);
		else
			obs_source_video_render(target);

		gs_texrender_end(filter->render);
	}

	gs_blend_state_pop();
	return began;
}

/* Copies the rendered texture to memory. Returns false if there is nothing new to process. */
static bool read_input(struct datamosh_filter *filter)
{
	gs_stage_texture(filter->stage, gs_texrender_get_texture(filter->render));

	uint8_t *data;
	uint32_t linesize;
	if (!gs_stagesurface_map(filter->stage, &data, &linesize))
		return false;

	const size_t row = (size_t)filter->width * 4;
	bool changed = filter->next_pts == 0;

	for (uint32_t y = 0; y < filter->height; y++) {
		uint8_t *destination = filter->input->data[0] + (size_t)y * filter->input->linesize[0];
		const uint8_t *source = data + (size_t)y * linesize;

		if (changed || memcmp(destination, source, row) != 0) {
			memcpy(destination, source, row);
			changed = true;
		}
	}

	gs_stagesurface_unmap(filter->stage);

	if (!changed && filter->skipped < MAX_SKIPPED_DUPLICATES) {
		filter->skipped++;
		return false;
	}
	filter->skipped = 0;
	return true;
}

static bool encode_frame(struct datamosh_filter *filter)
{
	if (av_frame_make_writable(filter->yuv) < 0)
		return false;

	sws_scale(filter->source_to_yuv, (const uint8_t *const *)filter->input->data, filter->input->linesize, 0,
		  (int)filter->height, filter->yuv->data, filter->yuv->linesize);

	const bool wants_keyframe = filter->keyframes && filter->next_pts % filter->keyframe_interval == 0;
	filter->yuv->pict_type = wants_keyframe ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
	filter->yuv->pts = filter->next_pts++;
	return avcodec_send_frame(filter->encoder, filter->yuv) >= 0;
}

static size_t skip_exp_golomb(const uint8_t *data, size_t bit)
{
	size_t zeros = 0;
	while (!(data[bit / 8] & (0x80 >> (bit % 8)))) {
		zeros++;
		bit++;
	}
	return bit + 1 + zeros;
}

/* Overwrites frame_num in the header of every P slice. It comes after first_mb_in_slice, slice_type and
 * pic_parameter_set_id, which are all Exp-Golomb coded. */
static void set_frame_number(AVPacket *packet, int frame_number)
{
	for (int i = 0; i + 4 < packet->size; i++) {
		uint8_t *nal = packet->data + i;
		const bool is_p_slice = nal[0] == 0 && nal[1] == 0 && nal[2] == 1 && (nal[3] & 0x1f) == 1;
		if (!is_p_slice)
			continue;

		size_t bit = 4 * 8;
		for (int field = 0; field < 3; field++)
			bit = skip_exp_golomb(nal, bit);

		for (int shift = FRAME_NUMBER_BITS - 1; shift >= 0; shift--, bit++) {
			const uint8_t mask = (uint8_t)(0x80 >> (bit % 8));
			if ((frame_number >> shift) & 1)
				nal[bit / 8] |= mask;
			else
				nal[bit / 8] &= (uint8_t)~mask;
		}
	}
}

/* Returns whether there was a picture to show. It is written into filter->output. */
static bool decode_packet(struct datamosh_filter *filter, AVPacket *packet)
{
	bool has_picture = false;

	/* Dropped and repeated packets would make frame numbers jump, and the decoder hides pictures that look older than
	 * the last one. Number the packets in the order in which they are played instead. */
	if (packet->flags & AV_PKT_FLAG_KEY) {
		filter->frame_number = 0;
	} else {
		if (av_packet_make_writable(packet) < 0)
			return false;
		filter->frame_number = (filter->frame_number + 1) % (1 << FRAME_NUMBER_BITS);
		set_frame_number(packet, filter->frame_number);
	}

	if (avcodec_send_packet(filter->decoder, packet) < 0)
		return false;

	while (avcodec_receive_frame(filter->decoder, filter->decoded) >= 0) {
		has_picture = true;
		sws_scale(filter->decoded_to_source, (const uint8_t *const *)filter->decoded->data,
			  filter->decoded->linesize, 0, filter->decoded->height, filter->output->data,
			  filter->output->linesize);
	}

	return has_picture;
}

/* H.264 has no alpha channel: keep the transparency of the current input */
static void copy_alpha(struct datamosh_filter *filter)
{
	for (uint32_t y = 0; y < filter->height; y++) {
		const uint8_t *source = filter->input->data[0] + (size_t)y * filter->input->linesize[0];
		uint8_t *destination = filter->output->data[0] + (size_t)y * filter->output->linesize[0];

		for (uint32_t x = 0; x < filter->width; x++)
			destination[x * 4 + 3] = source[x * 4 + 3];
	}
}

/* Every frame is encoded, whatever the settings, and the glitches come from choosing which packets the decoder gets:
 * - repetitions: A B C is played as A A B B C C, which exaggerates motion. The copies share the duration of one frame,
 *   so only the last one is shown and no delay builds up.
 * - glide: A B C D is played as A B B B, which repeats the motion of B, the packet at the time glide was turned on.
 * - breaking: nothing is played, and the last picture stays. The first packet played afterwards describes motion from a
 *   picture that the decoder never got, and applies it to the old one. This takes precedence over the others.
 * - keyframes: a full picture is played regularly, even while gliding, which cleans up all glitches. */
static void process_frame(struct datamosh_filter *filter)
{
	if (!encode_frame(filter) || avcodec_receive_packet(filter->encoder, filter->packet) < 0)
		return;

	/* The decoder cannot start without the first packet, which is always a keyframe */
	const bool is_first = filter->next_pts == 1;
	const bool is_keyframe = (filter->packet->flags & AV_PKT_FLAG_KEY) != 0;

	if (!filter->glide)
		av_packet_unref(filter->glide_packet);
	else if (!filter->glide_packet->data && !is_keyframe)
		av_packet_ref(filter->glide_packet, filter->packet);

	AVPacket *packet = filter->glide_packet->data && !is_keyframe ? filter->glide_packet : filter->packet;
	bool has_picture = false;

	if (!filter->breaking || is_first) {
		for (int i = 0; i < filter->repetitions; i++)
			has_picture = decode_packet(filter, packet);
	}

	/* Without a new picture, the texture keeps the last one */
	if (has_picture) {
		copy_alpha(filter);
		gs_texture_set_image(filter->texture, filter->output->data[0], (uint32_t)filter->output->linesize[0],
				     false);
		filter->has_output = true;
	}
}

static bool is_hdr(enum gs_color_space space)
{
	return space == GS_CS_709_EXTENDED || space == GS_CS_709_SCRGB;
}

static enum gs_color_space datamosh_get_color_space(void *data, size_t count,
						    const enum gs_color_space *preferred_spaces)
{
	struct datamosh_filter *filter = data;
	obs_source_t *target = obs_filter_get_target(filter->context);
	const enum gs_color_space space = obs_source_get_color_space(target, count, preferred_spaces);

	return is_hdr(space) ? space : GS_CS_SRGB;
}

static void datamosh_video_render(void *data, gs_effect_t *unused)
{
	UNUSED_PARAMETER(unused);

	struct datamosh_filter *filter = data;
	obs_source_t *target = obs_filter_get_target(filter->context);
	obs_source_t *parent = obs_filter_get_parent(filter->context);

	const enum gs_color_space preferred[] = {GS_CS_SRGB, GS_CS_SRGB_16F, GS_CS_709_EXTENDED};

	/* The codec is 8-bit SDR, so HDR sources pass through untouched */
	if (!target || !parent ||
	    is_hdr(obs_source_get_color_space(target, OBS_COUNTOF(preferred), preferred))) {
		obs_source_skip_video_filter(filter->context);
		return;
	}

	if (!filter->processed) {
		filter->processed = true;

		const uint32_t width = obs_source_get_base_width(target);
		const uint32_t height = obs_source_get_base_height(target);

		if (width && height && prepare_pipeline(filter, width, height) &&
		    render_input(filter, target, parent) && read_input(filter))
			process_frame(filter);
	}

	if (!filter->has_output) {
		obs_source_skip_video_filter(filter->context);
		return;
	}

	gs_effect_t *effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_effect_set_texture(gs_effect_get_param_by_name(effect, "image"), filter->texture);
	while (gs_effect_loop(effect, "Draw"))
		gs_draw_sprite(filter->texture, 0, 0, 0);
}

static void datamosh_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);

	struct datamosh_filter *filter = data;
	filter->processed = false;

	/* A disabled filter is not rendered: start afresh when enabled again */
	if (filter->ready && !obs_source_enabled(filter->context)) {
		close_pipeline(filter);
		filter->width = 0;
	}
}

static const char *datamosh_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return obs_module_text("Datamosh");
}

static void datamosh_update(void *data, obs_data_t *settings)
{
	struct datamosh_filter *filter = data;

	filter->repetitions = (int)obs_data_get_int(settings, SETTING_REPETITIONS);
	filter->breaking = obs_data_get_bool(settings, SETTING_BREAKING);
	filter->glide = obs_data_get_bool(settings, SETTING_GLIDE);
	filter->keyframes = obs_data_get_bool(settings, SETTING_KEYFRAMES);
	filter->keyframe_interval = (int)obs_data_get_int(settings, SETTING_KEYFRAME_INTERVAL);
}

static void toggle_setting(obs_source_t *context, const char *setting)
{
	obs_data_t *settings = obs_source_get_settings(context);
	if (strcmp(setting, SETTING_REPETITIONS) == 0)
		obs_data_set_int(settings, setting, obs_data_get_int(settings, setting) == 1 ? TOGGLED_REPETITIONS : 1);
	else
		obs_data_set_bool(settings, setting, !obs_data_get_bool(settings, setting));
	obs_data_release(settings);

	obs_source_update(context, NULL);
	/* Refreshes the checkboxes if the filter window is open */
	obs_source_update_properties(context);
}

static void hotkey_pressed(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	UNUSED_PARAMETER(hotkey);

	struct datamosh_filter *filter = data;

	if (!pressed)
		return;

	for (size_t i = 0; i < OBS_COUNTOF(TOGGLES); i++) {
		if (filter->hotkeys[i] != id)
			continue;

		if (TOGGLES[i].setting)
			toggle_setting(filter->context, TOGGLES[i].setting);
		else
			obs_source_set_enabled(filter->context, !obs_source_enabled(filter->context));
	}
}

/* OBS ignores hotkeys registered on filters, so they are registered on the source that the filter is added to. The uuid
 * tells apart several filters on the same source, and stays the same when OBS restarts. */
static void datamosh_filter_add(void *data, obs_source_t *source)
{
	struct datamosh_filter *filter = data;
	struct dstr name = {0};
	struct dstr description = {0};

	for (size_t i = 0; i < OBS_COUNTOF(TOGGLES); i++) {
		dstr_printf(&name, "Supermosh.%s.%s", TOGGLES[i].text, obs_source_get_uuid(filter->context));
		dstr_printf(&description, "%s: %s", obs_source_get_name(filter->context),
			    obs_module_text(TOGGLES[i].text));
		filter->hotkeys[i] =
			obs_hotkey_register_source(source, name.array, description.array, hotkey_pressed, filter);
	}

	dstr_free(&name);
	dstr_free(&description);
}

static void datamosh_filter_remove(void *data, obs_source_t *source)
{
	UNUSED_PARAMETER(source);

	struct datamosh_filter *filter = data;

	for (size_t i = 0; i < OBS_COUNTOF(TOGGLES); i++)
		obs_hotkey_unregister(filter->hotkeys[i]);
}

static void *datamosh_create(obs_data_t *settings, obs_source_t *context)
{
	struct datamosh_filter *filter = bzalloc(sizeof(*filter));

	filter->context = context;
	obs_enter_graphics();
	filter->render = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
	obs_leave_graphics();
	datamosh_update(filter, settings);
	return filter;
}

static void datamosh_destroy(void *data)
{
	struct datamosh_filter *filter = data;

	close_pipeline(filter);
	obs_enter_graphics();
	gs_texrender_destroy(filter->render);
	obs_leave_graphics();
	bfree(filter);
}

static void datamosh_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, SETTING_REPETITIONS, 1);
	obs_data_set_default_int(settings, SETTING_KEYFRAME_INTERVAL, 250);
}

static obs_properties_t *datamosh_get_properties(void *data)
{
	UNUSED_PARAMETER(data);

	obs_properties_t *props = obs_properties_create();
	obs_property_t *prop;

	prop = obs_properties_add_int_slider(props, SETTING_REPETITIONS, obs_module_text("Repetitions"), 1, 8, 1);
	obs_property_set_long_description(prop, obs_module_text("Repetitions.Description"));

	prop = obs_properties_add_bool(props, SETTING_BREAKING, obs_module_text("Breaking"));
	obs_property_set_long_description(prop, obs_module_text("Breaking.Description"));

	prop = obs_properties_add_bool(props, SETTING_GLIDE, obs_module_text("Glide"));
	obs_property_set_long_description(prop, obs_module_text("Glide.Description"));

	prop = obs_properties_add_bool(props, SETTING_KEYFRAMES, obs_module_text("Keyframes"));
	obs_property_set_long_description(prop, obs_module_text("Keyframes.Description"));

	prop = obs_properties_add_int_slider(props, SETTING_KEYFRAME_INTERVAL, obs_module_text("KeyframeInterval"), 10,
					     250, 1);
	obs_property_set_long_description(prop, obs_module_text("KeyframeInterval.Description"));

	return props;
}

struct obs_source_info datamosh_filter_info = {
	.id = "supermosh_datamosh_filter",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = datamosh_get_name,
	.create = datamosh_create,
	.destroy = datamosh_destroy,
	.update = datamosh_update,
	.get_defaults = datamosh_get_defaults,
	.get_properties = datamosh_get_properties,
	.video_render = datamosh_video_render,
	.video_get_color_space = datamosh_get_color_space,
	.filter_add = datamosh_filter_add,
	.filter_remove = datamosh_filter_remove,
	.video_tick = datamosh_video_tick,
};
