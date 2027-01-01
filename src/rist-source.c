#include <obs-module.h>
#include <plugin-support.h>
#include <util/bmem.h>
#include <util/platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "compat_pthread.h"
#include "media-relay.h"
#include "rist_rec.h"

struct rist_source {
	struct media_relay relay;
	char *listen_ip;

	int rist_profile;
	char *rist_passphrase;
	int rist_key_size;
	int rist_stream_id;

	pthread_t rist_thread;
	volatile int stop_flag;

	struct rist_source *next;
};

static struct rist_source *sources_head = NULL;
static pthread_mutex_t sources_mutex = PTHREAD_MUTEX_INITIALIZER;

static void rist_build_url(const struct media_relay *relay, bool for_vlc, char *out_url, size_t out_size)
{
	if (for_vlc) {
		snprintf(out_url, out_size, "udp://@127.0.0.1:%d", relay->local_port);
	} else {
		snprintf(out_url, out_size,
			 "udp://127.0.0.1:%d?pkt_size=1316&buffer_size=16777216&fifo_size=1000000&overrun_nonfatal=1",
			 relay->local_port);
	}
}

static const struct media_relay_ops rist_relay_ops = {
	.get_peer_count = rist_get_peer_count_by_port,
	.get_total_bytes = rist_get_total_bytes,
	.build_url = rist_build_url,
};

#ifdef _WIN32
__declspec(dllexport)
#endif
bool rist_is_audio_starved(int listen_port)
{
	return media_relay_is_audio_starved(MEDIA_RELAY_PROTO_RIST, listen_port);
}

#ifdef _WIN32
__declspec(dllexport)
#endif
bool rist_is_media_playing(int listen_port)
{
	if (listen_port > 0 && rist_get_peer_count_by_port(listen_port) == 0)
		return false;
	return media_relay_is_playing(MEDIA_RELAY_PROTO_RIST, listen_port);
}

static const char *rist_source_get_name(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return "RIST Receiver";
}

static void rist_stop_thread(struct rist_source *context)
{
	context->stop_flag = 1;
	if (context->relay.thread_running) {
		pthread_join(context->rist_thread, NULL);
		context->relay.thread_running = false;
	}
}

static void *rist_thread_func(void *data)
{
	struct rist_source *context = data;

	os_sleep_ms(300);
	if (context->stop_flag)
		return NULL;

	obs_log(LOG_INFO, "[RIST] Starting RIST receiver on IP %s, port %d -> 127.0.0.1:%d",
		(context->listen_ip && *context->listen_ip) ? context->listen_ip : "ANY", context->relay.listen_port,
		context->relay.local_port);

	struct rist_config r_cfg = {0};
	if (context->listen_ip) {
		strncpy(r_cfg.listen_ip, context->listen_ip, sizeof(r_cfg.listen_ip) - 1);
	}
	r_cfg.listen_port = context->relay.listen_port;
	r_cfg.local_srt_port = context->relay.local_port;
	r_cfg.stop_flag = &context->stop_flag;
	r_cfg.profile = context->rist_profile;
	r_cfg.buffer_ms = context->relay.latency;
	if (context->rist_passphrase) {
		strncpy(r_cfg.passphrase, context->rist_passphrase, sizeof(r_cfg.passphrase) - 1);
	}
	r_cfg.key_size = context->rist_key_size;
	r_cfg.stream_id = context->rist_stream_id;

	rist_rec_main(&r_cfg);

	obs_log(LOG_INFO, "[RIST] Receiver thread exited (port %d)", context->relay.listen_port);
	return NULL;
}

static void *rist_source_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);
	struct rist_source *context = bzalloc(sizeof(struct rist_source));
	media_relay_init(&context->relay, source, MEDIA_RELAY_PROTO_RIST, &rist_relay_ops);

	pthread_mutex_lock(&sources_mutex);
	context->next = sources_head;
	sources_head = context;
	pthread_mutex_unlock(&sources_mutex);

	return context;
}

static void rist_source_destroy(void *data)
{
	struct rist_source *context = data;
	if (!context)
		return;

	rist_stop_thread(context);
	media_relay_cleanup(&context->relay);

	pthread_mutex_lock(&sources_mutex);
	struct rist_source **curr = &sources_head;
	while (*curr) {
		if (*curr == context) {
			*curr = context->next;
			break;
		}
		curr = &(*curr)->next;
	}
	pthread_mutex_unlock(&sources_mutex);

	bfree(context->listen_ip);
	bfree(context->rist_passphrase);
	bfree(context);
}

static void rist_source_update(void *data, obs_data_t *settings)
{
	struct rist_source *context = data;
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

	int new_player_buf = obs_data_has_user_value(settings, "player_buffer_ms")
				     ? (int)obs_data_get_int(settings, "player_buffer_ms")
				     : 1500;
	if (new_player_buf < 100)
		new_player_buf = 1500;
	bool player_buf_changed = (context->relay.player_buffer_ms != new_player_buf);

	bool rist_config_changed = false;
	if (context->relay.latency != new_latency)
		rist_config_changed = true;

	int new_profile = (int)obs_data_get_int(settings, "rist_profile");
	int new_key_size = (int)obs_data_get_int(settings, "rist_key_size");
	int new_stream_id = (int)obs_data_get_int(settings, "rist_stream_id");
	const char *new_passphrase = obs_data_get_string(settings, "rist_passphrase");

	if (context->rist_profile != new_profile || context->rist_key_size != new_key_size ||
	    context->rist_stream_id != new_stream_id)
		rist_config_changed = true;
	if (new_passphrase && (!context->rist_passphrase || strcmp(context->rist_passphrase, new_passphrase) != 0))
		rist_config_changed = true;
	else if (!new_passphrase && context->rist_passphrase)
		rist_config_changed = true;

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
				     hw_decode_changed || adaptive_changed || player_buf_changed);
	bool thread_restart_needed = (context->relay.listen_port != new_listen_port ||
				      context->relay.local_port != new_local_port || listen_ip_changed ||
				      rist_config_changed || !context->relay.thread_running);

	if (thread_restart_needed || media_restart_needed) {
		rist_stop_thread(context);
		context->relay.auto_reset_count = 0;

		if (engine_changed) {
			bfree(context->relay.playback_engine);
			context->relay.playback_engine = bstrdup(new_engine);
		}
		context->rist_profile = new_profile;
		context->rist_key_size = new_key_size;
		context->rist_stream_id = new_stream_id;

		bfree(context->rist_passphrase);
		context->rist_passphrase = new_passphrase ? bstrdup(new_passphrase) : NULL;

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
		if (pthread_create(&context->rist_thread, NULL, rist_thread_func, context) == 0) {
			context->relay.thread_running = true;
		}
	}
}

void rist_reload_media_source(void *data)
{
	struct rist_source *context = data;
	if (context) {
		media_relay_request_async_reload(&context->relay);
	}
}

static void rist_source_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct rist_source *context = data;
	if (context)
		media_relay_video_render(&context->relay);
}

static void rist_source_video_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct rist_source *context = data;
	if (context)
		media_relay_video_tick(&context->relay);
}

static uint32_t rist_source_get_width(void *data)
{
	struct rist_source *context = data;
	return context ? media_relay_get_width(&context->relay) : 0;
}

static uint32_t rist_source_get_height(void *data)
{
	struct rist_source *context = data;
	return context ? media_relay_get_height(&context->relay) : 0;
}

static void rist_source_show(void *data)
{
	struct rist_source *context = data;
	if (context)
		media_relay_show(&context->relay);
}

static void rist_source_hide(void *data)
{
	struct rist_source *context = data;
	if (context)
		media_relay_hide(&context->relay);
}

static obs_properties_t *rist_source_get_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_set_flags(props, OBS_PROPERTIES_DEFER_UPDATE);

	media_relay_add_common_properties(props, "RIST Bind IP (empty for ANY)", "RIST Listen Port (UDP)");

	obs_property_t *prof_list =
		obs_properties_add_list(props, "rist_profile", "RIST Profile", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(prof_list, "Simple", 0);
	obs_property_list_add_int(prof_list, "Main", 1);
	obs_property_list_add_int(prof_list, "Advanced", 2);

	obs_properties_add_text(props, "rist_passphrase", "RIST Encryption Passphrase", OBS_TEXT_PASSWORD);

	obs_property_t *key_list =
		obs_properties_add_list(props, "rist_key_size", "RIST Key Size", OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(key_list, "128", 128);
	obs_property_list_add_int(key_list, "256", 256);
	obs_properties_add_int(props, "rist_stream_id", "RIST Stream ID (0 for default)", 0, 65535, 1);

	return props;
}

static void rist_source_get_defaults(obs_data_t *settings)
{
	media_relay_set_common_defaults(settings);
	obs_data_set_default_int(settings, "rist_profile", 1);
	obs_data_set_default_string(settings, "rist_passphrase", "");
	obs_data_set_default_int(settings, "rist_key_size", 128);
	obs_data_set_default_int(settings, "rist_stream_id", 0);
}

struct obs_source_info rist_source_info = {
	.id = "rist_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = rist_source_get_name,
	.create = rist_source_create,
	.destroy = rist_source_destroy,
	.update = rist_source_update,
	.get_properties = rist_source_get_properties,
	.get_defaults = rist_source_get_defaults,
	.show = rist_source_show,
	.hide = rist_source_hide,
	.video_render = rist_source_video_render,
	.video_tick = rist_source_video_tick,
	.get_width = rist_source_get_width,
	.get_height = rist_source_get_height,
};

void rist_force_stop(void *data)
{
	struct rist_source *context = data;
	if (!context)
		return;
	rist_stop_thread(context);
	media_relay_stop_media(&context->relay);
}

void rist_force_start(void *data)
{
	struct rist_source *context = data;
	if (!context)
		return;
	obs_data_t *settings = obs_source_get_settings(context->relay.owner_source);
	if (settings) {
		rist_source_update(context, settings);
		obs_data_release(settings);
	}
}

static int collect_all_rist_sources(struct rist_source ***out_targets)
{
	int count = 0;
	pthread_mutex_lock(&sources_mutex);
	for (struct rist_source *s = sources_head; s; s = s->next)
		count++;
	if (count > 0) {
		*out_targets = calloc((size_t)count, sizeof(struct rist_source *));
		int i = 0;
		for (struct rist_source *s = sources_head; s; s = s->next)
			(*out_targets)[i++] = s;
	}
	pthread_mutex_unlock(&sources_mutex);
	return count;
}

void rist_force_stop_all(void)
{
	struct rist_source **targets = NULL;
	int count = collect_all_rist_sources(&targets);
	for (int i = 0; i < count; i++)
		rist_force_stop(targets[i]);
	free(targets);
}

void rist_force_start_all(void)
{
	struct rist_source **targets = NULL;
	int count = collect_all_rist_sources(&targets);
	for (int i = 0; i < count; i++)
		rist_force_start(targets[i]);
	free(targets);
}

void rist_force_restart_all(void)
{
	struct rist_source **targets = NULL;
	int count = collect_all_rist_sources(&targets);
	for (int i = 0; i < count; i++) {
		rist_force_stop(targets[i]);
		rist_force_start(targets[i]);
	}
	free(targets);
}

void rist_force_reload_all(void)
{
	struct rist_source **targets = NULL;
	int count = collect_all_rist_sources(&targets);
	for (int i = 0; i < count; i++) {
		if (targets[i])
			media_relay_request_async_reload(&targets[i]->relay);
	}
	free(targets);
}

void rist_auto_recover_hung_sources(void)
{
	media_relay_auto_recover(MEDIA_RELAY_PROTO_RIST);
}

void rist_get_all_receivers_json(char *out_buffer, int max_len)
{
	media_relay_get_receivers_json(MEDIA_RELAY_PROTO_RIST, out_buffer, max_len);
}

static struct rist_source *find_rist_source_by_name(const char *name)
{
	if (!name)
		return NULL;
	struct rist_source *target = NULL;
	pthread_mutex_lock(&sources_mutex);
	for (struct rist_source *s = sources_head; s; s = s->next) {
		const char *s_name = obs_source_get_name(s->relay.owner_source);
		if (s_name && strcmp(s_name, name) == 0) {
			target = s;
			break;
		}
	}
	pthread_mutex_unlock(&sources_mutex);
	return target;
}

void rist_force_start_by_name(const char *name)
{
	struct rist_source *target = find_rist_source_by_name(name);
	if (target)
		rist_force_start(target);
}

void rist_force_stop_by_name(const char *name)
{
	struct rist_source *target = find_rist_source_by_name(name);
	if (target)
		rist_force_stop(target);
}

void rist_force_restart_by_name(const char *name)
{
	struct rist_source *target = find_rist_source_by_name(name);
	if (target) {
		rist_force_stop(target);
		rist_force_start(target);
	}
}

void rist_force_reload_by_name(const char *name)
{
	struct rist_source *target = find_rist_source_by_name(name);
	if (target)
		media_relay_request_async_reload(&target->relay);
}

void rist_populate_receivers_list(obs_property_t *p)
{
	media_relay_populate_receivers_list(p);
}
