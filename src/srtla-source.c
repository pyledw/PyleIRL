#include <obs-module.h>
#include <plugin-support.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat_pthread.h"
#include "media-relay.h"

extern int srtla_rec_main(const char *listen_ip, int listen_port, const char *srt_host, int srt_port,
			  volatile int *stop_flag);
extern int srtla_get_group_count_by_port(int listen_port);
extern uint64_t srtla_get_total_bytes(int listen_port);
extern void srtla_reset_group_by_port(int listen_port);

struct srtla_source {
	struct media_relay relay;
	char *listen_ip;

	pthread_t srtla_thread;
	volatile int stop_flag;

	struct srtla_source *next;
};

static struct srtla_source *sources_head = NULL;
static pthread_mutex_t sources_mutex = PTHREAD_MUTEX_INITIALIZER;

static void srtla_build_url(const struct media_relay *relay, bool for_vlc, char *out_url, size_t out_size)
{
	if (for_vlc) {
		/* VLC's SRT module takes latency in milliseconds */
		snprintf(out_url, out_size, "srt://127.0.0.1:%d?mode=listener&latency=%d", relay->local_port,
			 relay->latency);
	} else {
		/* FFmpeg libsrt takes latency in microseconds (ms * 1000) */
		long long latency_us = (long long)(relay->latency > 0 ? relay->latency : 4000) * 1000LL;
		snprintf(out_url, out_size,
			 "srt://127.0.0.1:%d?mode=listener&latency=%lld&rcvbuf=16777216&sndbuf=16777216",
			 relay->local_port, latency_us);
	}
}

static const struct media_relay_ops srtla_relay_ops = {
	.get_peer_count = srtla_get_group_count_by_port,
	.get_total_bytes = srtla_get_total_bytes,
	.build_url = srtla_build_url,
};

#ifdef _WIN32
__declspec(dllexport)
#endif
bool srtla_is_audio_starved(int listen_port)
{
	return media_relay_is_audio_starved(MEDIA_RELAY_PROTO_SRTLA, listen_port);
}

#ifdef _WIN32
__declspec(dllexport)
#endif
bool srtla_is_media_playing(int listen_port)
{
	if (listen_port > 0 && srtla_get_group_count_by_port(listen_port) == 0)
		return false;
	return media_relay_is_playing(MEDIA_RELAY_PROTO_SRTLA, listen_port);
}

static const char *srtla_source_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "SRTLA Receiver";
}

static void srtla_stop_thread(struct srtla_source *context)
{
	context->stop_flag = 1;
	if (context->relay.thread_running) {
		pthread_join(context->srtla_thread, NULL);
		context->relay.thread_running = false;
	}
}

static void *srtla_thread_func(void *data)
{
	struct srtla_source *context = data;

	/* Allow internal media source listener socket to bind before forwarding */
	os_sleep_ms(300);
	if (context->stop_flag)
		return NULL;

	obs_log(LOG_INFO, "[SRTLA] Starting srtla_rec thread on IP %s, port %d -> 127.0.0.1:%d",
		(context->listen_ip && *context->listen_ip) ? context->listen_ip : "ANY", context->relay.listen_port,
		context->relay.local_port);

	srtla_rec_main(context->listen_ip, context->relay.listen_port, "127.0.0.1", context->relay.local_port,
		       &context->stop_flag);

	obs_log(LOG_INFO, "[SRTLA] Receiver thread exited (port %d)", context->relay.listen_port);
	return NULL;
}

static void *srtla_source_create(obs_data_t *settings, obs_source_t *source)
{
	struct srtla_source *context = bzalloc(sizeof(struct srtla_source));
	media_relay_init(&context->relay, source, MEDIA_RELAY_PROTO_SRTLA, &srtla_relay_ops);

	pthread_mutex_lock(&sources_mutex);
	context->next = sources_head;
	sources_head = context;
	pthread_mutex_unlock(&sources_mutex);

	if (settings) {
		/* Initial configuration will be applied by OBS calling update, or immediately if settings present */
		int req_port = (int)obs_data_get_int(settings, "listen_port");
		if (req_port > 0) {
			/* Keep listen_port = 0 until update resolves cross-protocol conflicts */
		}
	}

	return context;
}

static void srtla_source_destroy(void *data)
{
	struct srtla_source *context = data;
	if (!context)
		return;

	srtla_stop_thread(context);
	media_relay_cleanup(&context->relay);

	pthread_mutex_lock(&sources_mutex);
	struct srtla_source **curr = &sources_head;
	while (*curr) {
		if (*curr == context) {
			*curr = context->next;
			break;
		}
		curr = &(*curr)->next;
	}
	pthread_mutex_unlock(&sources_mutex);

	bfree(context->listen_ip);
	bfree(context);
}

static void srtla_source_update(void *data, obs_data_t *settings)
{
	struct srtla_source *context = data;
	if (!context || !settings)
		return;

	int req_port = (int)obs_data_get_int(settings, "listen_port");
	int new_listen_port = media_relay_resolve_listen_port(&context->relay, req_port, settings);
	int new_local_port = media_relay_allocate_local_port(&context->relay, new_listen_port);

	const char *new_listen_ip = obs_data_get_string(settings, "listen_ip");
	bool listen_ip_changed = false;
	if (new_listen_ip) {
		if (!context->listen_ip || strcmp(context->listen_ip, new_listen_ip) != 0)
			listen_ip_changed = true;
	} else if (context->listen_ip) {
		listen_ip_changed = true;
	}

	const char *new_engine = obs_data_get_string(settings, "playback_engine");
	if (!new_engine || !*new_engine)
		new_engine = "irl_source";
	bool engine_changed =
		(!context->relay.playback_engine || strcmp(context->relay.playback_engine, new_engine) != 0);

	int new_latency = (int)obs_data_get_int(settings, "latency");
	if (new_latency <= 0)
		new_latency = 4000;
	bool latency_changed = (context->relay.latency != new_latency);

	int new_player_buf = obs_data_has_user_value(settings, "player_buffer_ms")
				     ? (int)obs_data_get_int(settings, "player_buffer_ms")
				     : 1500;
	if (new_player_buf < 100)
		new_player_buf = 1500;
	bool player_buf_changed = (context->relay.player_buffer_ms != new_player_buf);

	bool new_hw_decode = obs_data_get_bool(settings, "hw_decode");
	bool hw_decode_changed = (context->relay.hw_decode != new_hw_decode);

	bool new_adaptive_sync = obs_data_has_user_value(settings, "adaptive_sync")
					 ? obs_data_get_bool(settings, "adaptive_sync")
					 : true;
	bool adaptive_changed = (context->relay.adaptive_sync != new_adaptive_sync);

	int new_sync_offset_ms = (int)obs_data_get_int(settings, "audio_sync_offset_ms");
	if (context->relay.audio_sync_offset_ms != new_sync_offset_ms) {
		context->relay.audio_sync_offset_ms = new_sync_offset_ms;
		media_relay_apply_sync_offset(&context->relay);
	}

	pthread_mutex_lock(&context->relay.media_mutex);
	bool has_media = (context->relay.media_source != NULL);
	pthread_mutex_unlock(&context->relay.media_mutex);

	bool media_restart_needed = (!has_media || context->relay.local_port != new_local_port || engine_changed ||
				     hw_decode_changed || adaptive_changed || latency_changed || player_buf_changed);
	bool thread_restart_needed = (context->relay.listen_port != new_listen_port ||
				      context->relay.local_port != new_local_port || listen_ip_changed ||
				      latency_changed || !context->relay.thread_running);

	if (thread_restart_needed || media_restart_needed) {
		srtla_stop_thread(context);
		context->relay.auto_reset_count = 0;

		if (engine_changed) {
			bfree(context->relay.playback_engine);
			context->relay.playback_engine = bstrdup(new_engine);
		}
		context->relay.latency = new_latency;
		context->relay.player_buffer_ms = new_player_buf;
		context->relay.hw_decode = new_hw_decode;
		context->relay.adaptive_sync = new_adaptive_sync;
		context->relay.listen_port = new_listen_port;
		context->relay.local_port = new_local_port;
		context->relay.stopped = false;

		bfree(context->listen_ip);
		context->listen_ip = new_listen_ip ? bstrdup(new_listen_ip) : NULL;

		if (media_restart_needed) {
			media_relay_reload_sync(&context->relay);
		}

		context->stop_flag = 0;
		if (pthread_create(&context->srtla_thread, NULL, srtla_thread_func, context) == 0) {
			context->relay.thread_running = true;
		}
	}
}

void srtla_reload_media_source(void *data)
{
	struct srtla_source *context = data;
	if (context) {
		media_relay_request_async_reload(&context->relay);
	}
}

static void srtla_source_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct srtla_source *context = data;
	if (context)
		media_relay_video_render(&context->relay);
}

static void srtla_source_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct srtla_source *context = data;
	if (context)
		media_relay_video_tick(&context->relay);
}

static uint32_t srtla_source_get_width(void *data)
{
	struct srtla_source *context = data;
	return context ? media_relay_get_width(&context->relay) : 0;
}

static uint32_t srtla_source_get_height(void *data)
{
	struct srtla_source *context = data;
	return context ? media_relay_get_height(&context->relay) : 0;
}

static void srtla_source_show(void *data)
{
	struct srtla_source *context = data;
	if (context)
		media_relay_show(&context->relay);
}

static void srtla_source_hide(void *data)
{
	struct srtla_source *context = data;
	if (context)
		media_relay_hide(&context->relay);
}

static obs_properties_t *srtla_source_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);
	media_relay_add_common_properties(props, "SRTLA Bind IP (empty for ANY)", "SRTLA Listen Port (UDP)");
	return props;
}

static void srtla_source_get_defaults(obs_data_t *settings)
{
	media_relay_set_common_defaults(settings);
}

struct obs_source_info srtla_source_info = {
	.id = "srtla_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = srtla_source_get_name,
	.create = srtla_source_create,
	.destroy = srtla_source_destroy,
	.update = srtla_source_update,
	.get_properties = srtla_source_get_properties,
	.get_defaults = srtla_source_get_defaults,
	.show = srtla_source_show,
	.hide = srtla_source_hide,
	.video_render = srtla_source_video_render,
	.video_tick = srtla_source_video_tick,
	.get_width = srtla_source_get_width,
	.get_height = srtla_source_get_height,
};

void srtla_force_stop(void *data)
{
	struct srtla_source *context = data;
	if (!context)
		return;
	srtla_stop_thread(context);
	srtla_reset_group_by_port(context->relay.listen_port);
	media_relay_stop_media(&context->relay);
}

void srtla_force_start(void *data)
{
	struct srtla_source *context = data;
	if (!context)
		return;
	obs_data_t *settings = obs_source_get_settings(context->relay.owner_source);
	if (settings) {
		srtla_source_update(context, settings);
		obs_data_release(settings);
	}
}

static int collect_all_srtla_sources(struct srtla_source ***out_targets)
{
	int count = 0;
	pthread_mutex_lock(&sources_mutex);
	for (struct srtla_source *s = sources_head; s; s = s->next)
		count++;
	if (count > 0) {
		*out_targets = calloc((size_t)count, sizeof(struct srtla_source *));
		int i = 0;
		for (struct srtla_source *s = sources_head; s; s = s->next)
			(*out_targets)[i++] = s;
	}
	pthread_mutex_unlock(&sources_mutex);
	return count;
}

void srtla_force_stop_all(void)
{
	struct srtla_source **targets = NULL;
	int count = collect_all_srtla_sources(&targets);
	for (int i = 0; i < count; i++)
		srtla_force_stop(targets[i]);
	free(targets);
}

void srtla_force_start_all(void)
{
	struct srtla_source **targets = NULL;
	int count = collect_all_srtla_sources(&targets);
	for (int i = 0; i < count; i++)
		srtla_force_start(targets[i]);
	free(targets);
}

void srtla_force_restart_all(void)
{
	struct srtla_source **targets = NULL;
	int count = collect_all_srtla_sources(&targets);
	for (int i = 0; i < count; i++) {
		srtla_force_stop(targets[i]);
		srtla_force_start(targets[i]);
	}
	free(targets);
}

void srtla_force_reload_all(void)
{
	struct srtla_source **targets = NULL;
	int count = collect_all_srtla_sources(&targets);
	for (int i = 0; i < count; i++) {
		if (targets[i])
			media_relay_request_async_reload(&targets[i]->relay);
	}
	free(targets);
}

void srtla_auto_recover_hung_sources(void)
{
	media_relay_auto_recover(MEDIA_RELAY_PROTO_SRTLA);
}

void srtla_get_all_receivers_json(char *out_buffer, int max_len)
{
	media_relay_get_receivers_json(MEDIA_RELAY_PROTO_SRTLA, out_buffer, max_len);
}

static struct srtla_source *find_srtla_source_by_name(const char *name)
{
	if (!name)
		return NULL;
	struct srtla_source *target = NULL;
	pthread_mutex_lock(&sources_mutex);
	for (struct srtla_source *s = sources_head; s; s = s->next) {
		const char *s_name = obs_source_get_name(s->relay.owner_source);
		if (s_name && strcmp(s_name, name) == 0) {
			target = s;
			break;
		}
	}
	pthread_mutex_unlock(&sources_mutex);
	return target;
}

void srtla_force_start_by_name(const char *name)
{
	struct srtla_source *target = find_srtla_source_by_name(name);
	if (target)
		srtla_force_start(target);
}

void srtla_force_stop_by_name(const char *name)
{
	struct srtla_source *target = find_srtla_source_by_name(name);
	if (target)
		srtla_force_stop(target);
}

void srtla_force_restart_by_name(const char *name)
{
	struct srtla_source *target = find_srtla_source_by_name(name);
	if (target) {
		srtla_force_stop(target);
		srtla_force_start(target);
	}
}

void srtla_force_reload_by_name(const char *name)
{
	struct srtla_source *target = find_srtla_source_by_name(name);
	if (target)
		media_relay_request_async_reload(&target->relay);
}

void srtla_populate_receivers_list(obs_property_t *p)
{
	media_relay_populate_receivers_list(p);
}
