#include "media-relay.h"

#include <plugin-support.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <media-io/audio-io.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#endif

/* =========================================================================
 * 1. Unified Global OBS Log Handler & External Decoder Telemetry
 * ========================================================================= */

static pthread_mutex_t log_stats_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t srtla_global_lost_history[30] = {0};
static uint32_t srtla_global_retries_history[30] = {0};
static int srtla_global_history_index = 0;
static uint32_t srtla_global_lost = 0;
static uint32_t srtla_global_retries = 0;
static uint32_t srtla_global_queue = 0;
static uint32_t srtla_last_pktdrop = 0;
static uint32_t srtla_last_quality_events = 0;
static uint32_t srtla_last_underruns = 0;

static double srtla_global_quality = 100.0;
static uint32_t srtla_recent_corrupt_drops = 0;
static uint32_t srtla_recent_pes_mismatches = 0;
static uint32_t srtla_recent_decoder_errors = 0;
static uint32_t srtla_recent_underruns = 0;
static uint64_t srtla_last_quality_eval_ns = 0;

static log_handler_t original_log_handler = NULL;
static void *original_log_param = NULL;
static bool log_handler_installed = false;

static void srtla_update_quality_metrics_locked(void)
{
	uint64_t now_ns = os_gettime_ns();
	if (srtla_last_quality_eval_ns == 0) {
		srtla_last_quality_eval_ns = now_ns;
		return;
	}

	double target_q = 100.0;
	target_q -= (double)(srtla_recent_corrupt_drops * 5.0);
	target_q -= (double)(srtla_recent_pes_mismatches * 2.5);
	target_q -= (double)(srtla_recent_decoder_errors * 3.0);
	target_q -= (double)(srtla_recent_underruns * 10.0);

	if (srtla_global_queue > 0 && srtla_global_queue < 500) {
		target_q -= (double)(500 - srtla_global_queue) * 0.1;
	}

	if (target_q < 0.0)
		target_q = 0.0;
	if (target_q > 100.0)
		target_q = 100.0;

	if (target_q < srtla_global_quality) {
		srtla_global_quality = target_q;
	} else {
		srtla_global_quality = (srtla_global_quality * 0.85) + (target_q * 0.15);
	}

	if (now_ns - srtla_last_quality_eval_ns >= 1000000000ULL) {
		srtla_last_quality_eval_ns = now_ns;
		srtla_recent_corrupt_drops = 0;
		srtla_recent_pes_mismatches = 0;
		srtla_recent_decoder_errors = 0;
		srtla_recent_underruns = 0;
	}
}

void srtla_get_external_stats(double *quality, uint32_t *lost, uint32_t *retries, uint32_t *queue, uint32_t *rtt)
{
	pthread_mutex_lock(&log_stats_mutex);
	srtla_update_quality_metrics_locked();
	if (quality)
		*quality = srtla_global_quality;
	if (lost)
		*lost = srtla_global_lost;
	if (retries)
		*retries = srtla_global_retries;
	if (queue)
		*queue = srtla_global_queue;
	if (rtt)
		*rtt = 0;
	pthread_mutex_unlock(&log_stats_mutex);
}

static void pyleirl_unified_log_handler(int log_level, const char *msg, va_list args, void *param)
{
	if (original_log_handler) {
		va_list args_copy;
		va_copy(args_copy, args);
		original_log_handler(log_level, msg, args_copy, original_log_param);
		va_end(args_copy);
	}

	(void)param;
	if (!msg)
		return;

	char buffer[2048];
	vsnprintf(buffer, sizeof(buffer), msg, args);

	/* Fast pre-check before locking */
	bool is_corrupt = (strstr(buffer, "Packet corrupt") != NULL);
	bool is_pes = (!is_corrupt && strstr(buffer, "PES packet size mismatch") != NULL);
	bool is_dec_err = (!is_corrupt && !is_pes &&
			   (strstr(buffer, "non-existing PPS") != NULL || strstr(buffer, "no frame!") != NULL));
	bool is_underrun = (!is_corrupt && !is_pes && !is_dec_err && strstr(buffer, "Audio underrun") != NULL);
	bool is_irl_stats = (strstr(buffer, "[irl-source] Stats:") != NULL);

	if (!is_corrupt && !is_pes && !is_dec_err && !is_underrun && !is_irl_stats)
		return;

	pthread_mutex_lock(&log_stats_mutex);
	if (is_corrupt) {
		srtla_recent_corrupt_drops++;
		srtla_global_lost_history[srtla_global_history_index]++;
		srtla_global_lost++;
	} else if (is_pes) {
		srtla_recent_pes_mismatches++;
	} else if (is_dec_err) {
		srtla_recent_decoder_errors++;
	} else if (is_underrun) {
		srtla_recent_underruns++;
	}

	if (is_irl_stats) {
		uint32_t buf = 0;
		uint32_t pktdrop = 0;
		uint32_t quality_events = 0;
		uint32_t underruns = 0;

		const char *buf_ptr = strstr(buffer, "buf=");
		if (buf_ptr)
			sscanf(buf_ptr, "buf=%ums", &buf);

		const char *pktdrop_ptr = strstr(buffer, "pktdrop=");
		if (pktdrop_ptr)
			sscanf(pktdrop_ptr, "pktdrop=%u", &pktdrop);

		const char *quality_events_ptr = strstr(buffer, "quality_events=");
		if (quality_events_ptr)
			sscanf(quality_events_ptr, "quality_events=%u", &quality_events);

		const char *underruns_ptr = strstr(buffer, "underruns=");
		if (underruns_ptr)
			sscanf(underruns_ptr, "underruns=%u", &underruns);

		uint32_t delta_lost = (pktdrop >= srtla_last_pktdrop) ? (pktdrop - srtla_last_pktdrop) : 0;
		uint32_t delta_retries =
			(quality_events >= srtla_last_quality_events) ? (quality_events - srtla_last_quality_events) : 0;
		uint32_t delta_underruns = (underruns >= srtla_last_underruns) ? (underruns - srtla_last_underruns) : 0;

		srtla_recent_underruns += delta_underruns;
		srtla_last_pktdrop = pktdrop;
		srtla_last_quality_events = quality_events;
		srtla_last_underruns = underruns;
		srtla_global_queue = buf;

		srtla_global_lost_history[srtla_global_history_index] += delta_lost;
		srtla_global_retries_history[srtla_global_history_index] = delta_retries;
		srtla_global_history_index = (srtla_global_history_index + 1) % 30;

		srtla_global_lost = 0;
		srtla_global_retries = 0;
		for (int i = 0; i < 30; i++) {
			srtla_global_lost += srtla_global_lost_history[i];
			srtla_global_retries += srtla_global_retries_history[i];
		}
	}
	pthread_mutex_unlock(&log_stats_mutex);
}

void pyleirl_init_log_handler(void)
{
	if (!log_handler_installed) {
		base_get_log_handler(&original_log_handler, &original_log_param);
		base_set_log_handler(pyleirl_unified_log_handler, NULL);
		log_handler_installed = true;
	}
}

void pyleirl_free_log_handler(void)
{
	if (log_handler_installed) {
		if (original_log_handler) {
			base_set_log_handler(original_log_handler, original_log_param);
		}
		log_handler_installed = false;
	}
}

/* =========================================================================
 * 2. Global Relay Registry & Cross-Protocol Port Conflict Resolution
 * ========================================================================= */

static struct media_relay *global_relays_head = NULL;
static pthread_mutex_t registry_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool is_udp_loopback_port_free(int port)
{
	if (port <= 0 || port > 65535)
		return false;

#ifdef _WIN32
	SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return true;
#else
	int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0)
		return true;
#endif
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

	int rc = bind(s, (struct sockaddr *)&addr, sizeof(addr));
#ifdef _WIN32
	closesocket(s);
#else
	close(s);
#endif
	return (rc == 0);
}

static bool is_port_claimed_locked(const struct media_relay *self, int candidate_port)
{
	for (struct media_relay *r = global_relays_head; r; r = r->next_global) {
		if (r == self)
			continue;
		if (r->listen_port == candidate_port || r->local_port == candidate_port)
			return true;
	}
	return false;
}

int media_relay_resolve_listen_port(struct media_relay *self, int requested_port, obs_data_t *settings)
{
	if (requested_port <= 0 || requested_port > 65535)
		requested_port = 5000;

	pthread_mutex_lock(&registry_mutex);
	if (self->listen_port == 0) {
		int candidate = requested_port;
		while (is_port_claimed_locked(self, candidate)) {
			candidate++;
			if (candidate > 65000)
				candidate = 5000;
		}
		pthread_mutex_unlock(&registry_mutex);
		if (settings && candidate != requested_port) {
			obs_data_set_int(settings, "listen_port", candidate);
		}
		return candidate;
	} else {
		bool conflict = is_port_claimed_locked(self, requested_port);
		pthread_mutex_unlock(&registry_mutex);
		if (conflict) {
			obs_log(LOG_WARNING,
				"[%s] Listen port %d is already in use by another SRTLA/RIST receiver! Reverting to %d.",
				self->proto_label, requested_port, self->listen_port);
			if (settings) {
				obs_data_set_int(settings, "listen_port", self->listen_port);
			}
			return self->listen_port;
		}
		return requested_port;
	}
}

int media_relay_allocate_local_port(struct media_relay *self, int listen_port)
{
	int base_candidate = listen_port + 1000;
	if (base_candidate > 65000 || base_candidate <= 1024)
		base_candidate = 15000 + (listen_port % 20000);

	/* Keep existing local_port if it maps cleanly and isn't claimed by anyone else */
	pthread_mutex_lock(&registry_mutex);
	if (self->local_port > 0 && self->listen_port == listen_port &&
	    !is_port_claimed_locked(self, self->local_port)) {
		int keep = self->local_port;
		pthread_mutex_unlock(&registry_mutex);
		return keep;
	}

	int candidate = base_candidate;
	for (int attempts = 0; attempts < 500; attempts++) {
		if (candidate != listen_port && !is_port_claimed_locked(self, candidate)) {
			if (candidate == self->local_port || is_udp_loopback_port_free(candidate)) {
				pthread_mutex_unlock(&registry_mutex);
				return candidate;
			}
		}
		candidate++;
		if (candidate > 65000)
			candidate = 15000;
	}
	pthread_mutex_unlock(&registry_mutex);
	return base_candidate;
}

/* =========================================================================
 * 3. Thread-Safe Media Source Wrapper & Audio Capture Forwarding
 * ========================================================================= */

static obs_source_t *media_relay_acquire_source(struct media_relay *relay)
{
	if (!relay)
		return NULL;
	obs_source_t *ref = NULL;
	pthread_mutex_lock(&relay->media_mutex);
	if (relay->media_source) {
		ref = obs_source_get_ref(relay->media_source);
	}
	pthread_mutex_unlock(&relay->media_mutex);
	return ref;
}

static void media_relay_reset_stream_counters(struct media_relay *relay)
{
	relay->last_audio_time = 0;
	relay->current_stream_hz = 0.0;
	relay->starved_since = 0;
	relay->ts_window_start = 0;
	relay->frames_in_window = 0;
	relay->initial_delay_set = false;
	relay->current_audio_drift = 0;
	relay->session_start_time = 0;
	relay->total_audio_frames_session = 0;

	relay->diag_last_log_time = 0;
	relay->diag_last_ts = 0;
	relay->diag_call_count = 0;
	relay->diag_total_frames = 0;
	relay->diag_min_gap = (uint64_t)-1;
	relay->diag_max_gap = 0;
}

static void media_relay_audio_capture_cb(void *param, obs_source_t *source, const struct audio_data *audio_data,
					 bool muted)
{
	UNUSED_PARAMETER(source);
	UNUSED_PARAMETER(muted);
	struct media_relay *relay = param;
	if (!relay || !audio_data || audio_data->frames == 0 || relay->stopped || relay->destroying)
		return;

	struct obs_audio_info aoi;
	if (!obs_get_audio_info(&aoi) || aoi.samples_per_sec == 0)
		return;

	uint64_t now = os_gettime_ns();
	relay->last_audio_time = now;
	relay->recovery_attempts = 0;

	struct obs_source_audio out = {0};
	out.speakers = aoi.speakers;
	out.samples_per_sec = aoi.samples_per_sec;
	out.format = AUDIO_FORMAT_FLOAT_PLANAR;

	bool has_valid_plane = false;
	for (int i = 0; i < MAX_AV_PLANES; i++) {
		out.data[i] = audio_data->data[i];
		if (audio_data->data[i] != NULL)
			has_valid_plane = true;
	}
	if (!has_valid_plane)
		return;

	out.frames = audio_data->frames;

	int channels = (int)get_audio_channels(out.speakers);
	if (channels <= 0 || channels > MAX_AV_PLANES)
		channels = 2;

	float max_peak = 1e-9f;
	for (int c = 0; c < channels; c++) {
		if (out.data[c]) {
			const float *ch_data = (const float *)out.data[c];
			for (uint32_t i = 0; i < out.frames; i++) {
				float val = fabsf(ch_data[i]);
				if (val > max_peak)
					max_peak = val;
			}
		}
	}
	relay->current_audio_db = 20.0f * log10f(max_peak);

	out.timestamp = audio_data->timestamp;
	obs_source_output_audio(relay->owner_source, &out);

	if (!relay->initial_delay_set) {
		relay->session_start_time = now;
		relay->total_audio_frames_session = 0;
		relay->initial_delay_set = true;
	}
	relay->total_audio_frames_session += out.frames;

	/* Real-time 2s window stream sample-rate & delivery health monitor */
	if (relay->ts_window_start == 0 || now - relay->ts_window_start >= 2000000000ULL) {
		if (relay->ts_window_start != 0) {
			double elapsed_window_sec = (double)(now - relay->ts_window_start) / 1000000000.0;
			if (elapsed_window_sec > 0.0) {
				relay->current_stream_hz = (double)relay->frames_in_window / elapsed_window_sec;
				double expected_frames = elapsed_window_sec * (double)out.samples_per_sec;
				relay->current_audio_drift =
					(int64_t)(((expected_frames - (double)relay->frames_in_window) /
						   (double)out.samples_per_sec) *
						  1000000000.0);
			}
		}
		relay->ts_window_start = now;
		relay->frames_in_window = 0;
	}
	relay->frames_in_window += out.frames;

	/* Per-instance 10s diagnostic logging */
	relay->diag_call_count++;
	relay->diag_total_frames += out.frames;
	uint64_t ts_gap = (relay->diag_last_ts == 0 || out.timestamp < relay->diag_last_ts)
				  ? 0
				  : (out.timestamp - relay->diag_last_ts);
	relay->diag_last_ts = out.timestamp;

	if (ts_gap > 0) {
		if (ts_gap < relay->diag_min_gap)
			relay->diag_min_gap = ts_gap;
		if (ts_gap > relay->diag_max_gap)
			relay->diag_max_gap = ts_gap;
	}

	if (relay->diag_last_log_time == 0) {
		relay->diag_last_log_time = now;
	} else if (now - relay->diag_last_log_time >= 10000000000ULL) {
		double computed_hz =
			((double)relay->diag_total_frames / (double)(now - relay->diag_last_log_time)) * 1000000000.0;
		obs_log(LOG_INFO,
			"[%s Audio Diagnostic] Port %d | 10s Stats | calls: %d | total_frames: %llu | min_gap: %.2f ms | max_gap: %.2f ms | stream_hz: %.1f | obs_hz: %lu | current_ts: %llu",
			relay->proto_label, relay->listen_port, relay->diag_call_count,
			(unsigned long long)relay->diag_total_frames,
			(relay->diag_min_gap == (uint64_t)-1) ? 0.0 : (double)relay->diag_min_gap / 1000000.0,
			(double)relay->diag_max_gap / 1000000.0, computed_hz, (unsigned long)out.samples_per_sec,
			(unsigned long long)out.timestamp);

		relay->diag_call_count = 0;
		relay->diag_total_frames = 0;
		relay->diag_min_gap = (uint64_t)-1;
		relay->diag_max_gap = 0;
		relay->diag_last_log_time = now;
	}
}

static void media_relay_destroy_internal_source(struct media_relay *relay, obs_source_t *media, bool was_showing)
{
	if (media) {
		obs_source_remove_audio_capture_callback(media, media_relay_audio_capture_cb, relay);
		if (was_showing) {
			obs_source_dec_showing(media);
		}
		obs_source_dec_active(media);
		obs_source_release(media);
	}
	media_relay_reset_stream_counters(relay);
}

static obs_source_t *media_relay_create_internal_source(struct media_relay *relay)
{
	obs_source_t *new_media = NULL;

	char url[256] = {0};
	relay->ops.build_url(relay, false, url, sizeof(url));

	char source_name[256];
	const char *parent_name = obs_source_get_name(relay->owner_source);
	snprintf(source_name, sizeof(source_name), "%s_Internal", parent_name ? parent_name : relay->proto_label);

	bool use_vlc = (relay->playback_engine && strcmp(relay->playback_engine, "vlc") == 0);
	bool use_irl_source = (relay->playback_engine && strcmp(relay->playback_engine, "irl_source") == 0);
	bool use_smooth_media = (relay->playback_engine && strcmp(relay->playback_engine, "smooth_media") == 0);

	bool is_srtla = (relay->proto == MEDIA_RELAY_PROTO_SRTLA);
	int effective_latency_ms = (relay->latency > 0) ? relay->latency : 4000;
	long long latency_us = (long long)effective_latency_ms * 1000LL;
	int timeout_sec = is_srtla ? 90 : ((effective_latency_ms / 1000) + 5);
	int rw_timeout_us = is_srtla ? 90000000 : ((effective_latency_ms + 5000) * 1000);
	int buffer_target = (relay->player_buffer_ms >= 100) ? relay->player_buffer_ms : (is_srtla ? 1500 : 1200);

	if (use_smooth_media) {
		obs_data_t *sm_settings = obs_data_create();
		obs_data_set_string(sm_settings, "input", url);
		obs_data_set_string(sm_settings, "profile", "custom");
		obs_data_set_int(sm_settings, "stall_timeout_s", timeout_sec);
		obs_data_set_bool(sm_settings, "adaptive_buffer", relay->adaptive_sync);
		obs_data_set_int(sm_settings, "buffer_ms", buffer_target);
		obs_data_set_int(sm_settings, "max_buffer_ms", buffer_target + 1500);
		obs_data_set_int(sm_settings, "catchup_pct", relay->adaptive_sync ? 5 : 0);
		obs_data_set_bool(sm_settings, "keep_pitch", true);
		obs_data_set_bool(sm_settings, "hw_decode", relay->hw_decode);
		obs_data_set_bool(sm_settings, "hide_corrupt", false);
		obs_data_set_bool(sm_settings, "close_when_inactive", false);

		char ffmpeg_opts[256];
		if (is_srtla) {
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=+genpts recv_buffer_size=16777216 latency=%lld rw_timeout=%d",
				 latency_us, rw_timeout_us);
		} else {
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=+genpts recv_buffer_size=16777216 buffer_size=16777216 overrun_nonfatal=1 rw_timeout=%d",
				 rw_timeout_us);
		}
		obs_data_set_string(sm_settings, "ffmpeg_options", ffmpeg_opts);

		new_media = obs_source_create_private("smooth_media_source", source_name, sm_settings);
		obs_data_release(sm_settings);

		if (!new_media) {
			obs_log(LOG_WARNING,
				"[%s] Smooth Media Source creation failed (is obs-smooth-media installed?). Falling back to IRL Source / FFmpeg.",
				relay->proto_label);
			use_smooth_media = false;
			use_irl_source = true;
		} else {
			obs_log(LOG_INFO,
				"[%s] Created internal smooth_media_source on local port %d (buffer=%dms, latency=%dms, adaptive_sync=%s)",
				relay->proto_label, relay->local_port, buffer_target, effective_latency_ms,
				relay->adaptive_sync ? "true" : "false");
		}
	}

	if (use_irl_source) {
		obs_data_t *irl_settings = obs_data_create();
		obs_data_set_string(irl_settings, "url", url);
		obs_data_set_int(irl_settings, "reconnect_delay", 1);

		obs_data_set_int(irl_settings, "timeout_sec", timeout_sec);
		obs_data_set_int(irl_settings, "timeout", rw_timeout_us);
		obs_data_set_int(irl_settings, "connect_timeout", rw_timeout_us);
		obs_data_set_int(irl_settings, "buffer_target_ms", buffer_target);
		obs_data_set_int(irl_settings, "catchup_percent", 5);

		obs_data_set_bool(irl_settings, "low_latency_audio", false);
		obs_data_set_bool(irl_settings, "adaptive_speed", relay->adaptive_sync);
		/* obs-irl-source v2.x uses integer enum for hw_decode: 0 = Auto (On), 1 = Off (Software) */
		obs_data_set_int(irl_settings, "hw_decode", relay->hw_decode ? 0 : 1);
		obs_data_set_bool(irl_settings, "clear_on_disconnect", false);
		obs_data_set_bool(irl_settings, "clear_on_media_end", false);
		obs_data_set_bool(irl_settings, "restart_on_activate", false);
		obs_data_set_bool(irl_settings, "close_when_inactive", false);

		char ffmpeg_opts[256];
		if (is_srtla) {
			/* Do NOT pass nobuffer or discardcorrupt; pass latency in microseconds to override irl_source's 200ms default */
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=+genpts recv_buffer_size=16777216 latency=%lld rw_timeout=%d",
				 latency_us, rw_timeout_us);
		} else {
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=+genpts recv_buffer_size=16777216 buffer_size=16777216 overrun_nonfatal=1 rw_timeout=%d",
				 rw_timeout_us);
		}
		obs_data_set_string(irl_settings, "ffmpeg_options", ffmpeg_opts);

		new_media = obs_source_create_private("irl_source", source_name, irl_settings);
		obs_data_release(irl_settings);

		if (!new_media) {
			obs_log(LOG_WARNING,
				"[%s] IRL Source creation failed (is obs-irl-source installed?). Falling back to FFmpeg.",
				relay->proto_label);
			use_irl_source = false;
		} else {
			obs_log(LOG_INFO,
				"[%s] Created internal irl_source on local port %d (buffer=%dms, latency=%dms, hw_decode=%s, adaptive_sync=%s)",
				relay->proto_label, relay->local_port, buffer_target, effective_latency_ms,
				relay->hw_decode ? "auto" : "off", relay->adaptive_sync ? "true" : "false");
		}
	} else if (use_vlc) {
		obs_data_t *vlc_settings = obs_data_create();
		obs_data_array_t *playlist = obs_data_array_create();
		obs_data_t *item = obs_data_create();

		char vlc_url[256] = {0};
		relay->ops.build_url(relay, true, vlc_url, sizeof(vlc_url));

		obs_data_set_string(item, "value", vlc_url);
		obs_data_array_push_back(playlist, item);
		obs_data_release(item);

		obs_data_set_array(vlc_settings, "playlist", playlist);
		obs_data_array_release(playlist);

		obs_data_set_bool(vlc_settings, "loop", false);
		obs_data_set_bool(vlc_settings, "shuffle", false);
		obs_data_set_string(vlc_settings, "playback_behavior", "always_play");
		obs_data_set_int(vlc_settings, "network_caching", 0);
		obs_data_set_int(vlc_settings, "track", 1);
		obs_data_set_int(vlc_settings, "subtitle_track", 1);
		obs_data_set_bool(vlc_settings, "subtitle_enable", false);

		new_media = obs_source_create_private("vlc_source", source_name, vlc_settings);
		obs_data_release(vlc_settings);

		if (!new_media) {
			obs_log(LOG_WARNING,
				"[%s] VLC Video Source creation failed (is 64-bit VLC installed?). Falling back to FFmpeg.",
				relay->proto_label);
			use_vlc = false;
		} else {
			obs_log(LOG_INFO, "[%s] Created internal vlc_source on local port %d", relay->proto_label,
				relay->local_port);
		}
	}

	if (!use_vlc && !use_irl_source && !use_smooth_media) {
		obs_data_t *media_settings = obs_data_create();
		obs_data_set_string(media_settings, "input", url);
		obs_data_set_bool(media_settings, "is_local_file", false);
		obs_data_set_bool(media_settings, "hw_decode", relay->hw_decode);
		obs_data_set_bool(media_settings, "clear_on_media_end", false);
		obs_data_set_bool(media_settings, "restart_on_activate", false);
		obs_data_set_bool(media_settings, "close_when_inactive", false);
		obs_data_set_int(media_settings, "reconnect_delay_sec", 1);
		obs_data_set_int(media_settings, "buffering_mb", 0);

		char ffmpeg_opts[256];
		if (is_srtla) {
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=nobuffer+genpts recv_buffer_size=16777216 latency=%lld probesize=1048576 analyzeduration=2000000 rw_timeout=%d",
				 latency_us, rw_timeout_us);
		} else {
			snprintf(ffmpeg_opts, sizeof(ffmpeg_opts),
				 "fflags=nobuffer+genpts recv_buffer_size=16777216 buffer_size=16777216 overrun_nonfatal=1 probesize=1048576 analyzeduration=2000000 rw_timeout=%d",
				 rw_timeout_us);
		}
		obs_data_set_string(media_settings, "ffmpeg_options", ffmpeg_opts);

		new_media = obs_source_create_private("ffmpeg_source", source_name, media_settings);
		obs_data_release(media_settings);

		if (new_media) {
			obs_log(LOG_INFO, "[%s] Created internal ffmpeg_source on local port %d", relay->proto_label,
				relay->local_port);
		} else {
			obs_log(LOG_ERROR, "[%s] Failed to create internal ffmpeg_source", relay->proto_label);
		}
	}

	if (new_media) {
		obs_source_set_muted(new_media, true);
		obs_source_set_audio_mixers(new_media, 0);
		if (obs_source_get_monitoring_type(new_media) != OBS_MONITORING_TYPE_NONE) {
			obs_source_set_monitoring_type(new_media, OBS_MONITORING_TYPE_NONE);
		}

		if (!use_vlc && !use_irl_source && !use_smooth_media) {
			obs_source_set_async_decoupled(new_media, true);
			obs_source_set_async_unbuffered(new_media, true);
		}

		media_relay_apply_sync_offset(relay);
		obs_source_add_audio_capture_callback(new_media, media_relay_audio_capture_cb, relay);
		obs_source_inc_active(new_media);
	}

	relay->starved_since = 0;
	relay->last_recovery_time = os_gettime_ns();
	return new_media;
}

void media_relay_apply_sync_offset(struct media_relay *relay)
{
	if (!relay || !relay->owner_source)
		return;
	int64_t offset_ns = (int64_t)relay->audio_sync_offset_ms * 1000000LL;
	obs_source_set_sync_offset(relay->owner_source, offset_ns);
}

void media_relay_stop_media(struct media_relay *relay)
{
	if (!relay)
		return;

	relay->stopped = true;
	relay->pending_async_reload = false;

	pthread_mutex_lock(&relay->op_mutex);

	obs_source_t *old_media = NULL;
	bool was_showing = false;
	pthread_mutex_lock(&relay->media_mutex);
	old_media = relay->media_source;
	relay->media_source = NULL;
	was_showing = relay->is_showing;
	pthread_mutex_unlock(&relay->media_mutex);

	if (old_media) {
		media_relay_destroy_internal_source(relay, old_media, was_showing);
	}

	relay->connected_since = 0;
	relay->last_audio_time = 0;
	relay->last_video_time = 0;
	relay->last_video_ts = 0;
	relay->last_media_time = 0;
	relay->last_network_bytes = 0;
	relay->last_network_time = 0;
	relay->starved_since = 0;
	relay->initial_delay_set = false;
	relay->current_audio_drift = 0;
	relay->current_audio_db = -100.0f;
	relay->last_recovery_time = 0;
	relay->recovery_attempts = 0;

	pthread_mutex_unlock(&relay->op_mutex);
}

void media_relay_reload_sync(struct media_relay *relay)
{
	if (!relay || relay->destroying)
		return;

	pthread_mutex_lock(&relay->op_mutex);
	if (relay->destroying || relay->stopped) {
		pthread_mutex_unlock(&relay->op_mutex);
		return;
	}

	obs_log(LOG_INFO, "[%s] Reloading internal media player for listen port %d (local %d)...", relay->proto_label,
		relay->listen_port, relay->local_port);

	obs_source_t *old_media = NULL;
	bool was_showing = false;
	pthread_mutex_lock(&relay->media_mutex);
	old_media = relay->media_source;
	relay->media_source = NULL;
	was_showing = relay->is_showing;
	pthread_mutex_unlock(&relay->media_mutex);

	if (old_media) {
		media_relay_destroy_internal_source(relay, old_media, was_showing);
		/* Allow previous media source socket to cleanly release its local UDP port */
		os_sleep_ms(250);
	}

	if (relay->destroying || relay->stopped) {
		pthread_mutex_unlock(&relay->op_mutex);
		return;
	}

	obs_source_t *new_media = media_relay_create_internal_source(relay);
	if (!new_media) {
		pthread_mutex_unlock(&relay->op_mutex);
		return;
	}

	pthread_mutex_lock(&relay->media_mutex);
	if (relay->destroying || relay->stopped) {
		pthread_mutex_unlock(&relay->media_mutex);
		media_relay_destroy_internal_source(relay, new_media, false);
		pthread_mutex_unlock(&relay->op_mutex);
		return;
	}
	if (relay->is_showing) {
		obs_source_inc_showing(new_media);
	}
	relay->media_source = new_media;
	pthread_mutex_unlock(&relay->media_mutex);
	pthread_mutex_unlock(&relay->op_mutex);
}

void media_relay_request_async_reload(struct media_relay *relay)
{
	if (!relay || relay->destroying || relay->stopped)
		return;
	relay->pending_async_reload = true;
}

/* =========================================================================
 * 4. Relay Instance Lifecycle & OBS Source Callbacks
 * ========================================================================= */

void media_relay_init(struct media_relay *relay, obs_source_t *owner_source, enum media_relay_protocol proto,
		      const struct media_relay_ops *ops)
{
	memset(relay, 0, sizeof(*relay));
	relay->owner_source = owner_source;
	relay->proto = proto;
	relay->proto_label = (proto == MEDIA_RELAY_PROTO_RIST) ? "RIST" : "SRTLA";
	relay->proto_json_id = (proto == MEDIA_RELAY_PROTO_RIST) ? "rist" : "srtla";
	if (ops) {
		relay->ops = *ops;
	}
	relay->player_buffer_ms = 1500;
	relay->adaptive_sync = true;
	relay->current_audio_db = -100.0f;
	relay->diag_min_gap = (uint64_t)-1;
	pthread_mutex_init(&relay->op_mutex, NULL);
	pthread_mutex_init(&relay->media_mutex, NULL);

	pthread_mutex_lock(&registry_mutex);
	relay->next_global = global_relays_head;
	global_relays_head = relay;
	pthread_mutex_unlock(&registry_mutex);
}

void media_relay_cleanup(struct media_relay *relay)
{
	if (!relay)
		return;

	relay->destroying = true;

	pthread_mutex_lock(&registry_mutex);
	struct media_relay **curr = &global_relays_head;
	while (*curr) {
		if (*curr == relay) {
			*curr = relay->next_global;
			break;
		}
		curr = &(*curr)->next_global;
	}
	pthread_mutex_unlock(&registry_mutex);

	media_relay_stop_media(relay);
	pthread_mutex_destroy(&relay->media_mutex);
	pthread_mutex_destroy(&relay->op_mutex);

	bfree(relay->playback_engine);
	relay->playback_engine = NULL;
}

static void media_relay_check_video_progress(struct media_relay *relay, obs_source_t *media, uint64_t now)
{
	if (!relay || !media)
		return;

	uint32_t base_w = obs_source_get_base_width(media);
	uint32_t base_h = obs_source_get_base_height(media);

	struct obs_source_frame *frame = obs_source_get_frame(media);
	if (frame) {
		if (frame->width > 0 && frame->height > 0 && frame->timestamp != relay->last_video_ts) {
			relay->last_video_time = now;
			relay->last_video_ts = frame->timestamp;
		}
		obs_source_release_frame(media, frame);
	}

	if (base_w > 0 && base_h > 0) {
		uint64_t current_media_time = obs_source_media_get_time(media);
		if (current_media_time != relay->last_media_time) {
			relay->last_video_time = now;
			relay->last_media_time = current_media_time;
		} else if (relay->last_network_time > 0 && (now - relay->last_network_time < 1500000000ULL)) {
			if (relay->last_audio_time == 0 || (now - relay->last_audio_time < 1500000000ULL)) {
				relay->last_video_time = now;
			}
		}
	}
}

void media_relay_video_render(struct media_relay *relay)
{
	obs_source_t *media = media_relay_acquire_source(relay);
	if (media) {
		obs_source_video_render(media);
		media_relay_check_video_progress(relay, media, os_gettime_ns());
		obs_source_release(media);
	}
}

void media_relay_video_tick(struct media_relay *relay)
{
	if (!relay)
		return;

	uint64_t now = os_gettime_ns();

	if (relay->listen_port > 0 && relay->thread_running && !relay->stopped) {
		if (relay->ops.get_peer_count) {
			if (relay->ops.get_peer_count(relay->listen_port) > 0) {
				if (relay->connected_since == 0)
					relay->connected_since = now;
			} else {
				relay->connected_since = 0;
			}
		}
		if (relay->ops.get_total_bytes) {
			uint64_t current_bytes = relay->ops.get_total_bytes(relay->listen_port);
			if (current_bytes != relay->last_network_bytes) {
				if (current_bytes > relay->last_network_bytes) {
					relay->last_network_time = now;
				}
				relay->last_network_bytes = current_bytes;
			}
		}
	}

	obs_source_t *media = media_relay_acquire_source(relay);
	if (media) {
		media_relay_check_video_progress(relay, media, now);
		obs_source_release(media);
	}

	if (now - relay->last_audio_time > 100000000ULL) {
		relay->current_audio_db = -100.0f;
	}
}

uint32_t media_relay_get_width(struct media_relay *relay)
{
	obs_source_t *media = media_relay_acquire_source(relay);
	if (!media)
		return 0;
	uint32_t w = obs_source_get_base_width(media);
	obs_source_release(media);
	return w;
}

uint32_t media_relay_get_height(struct media_relay *relay)
{
	obs_source_t *media = media_relay_acquire_source(relay);
	if (!media)
		return 0;
	uint32_t h = obs_source_get_base_height(media);
	obs_source_release(media);
	return h;
}

void media_relay_show(struct media_relay *relay)
{
	if (!relay)
		return;
	obs_source_t *ref = NULL;
	pthread_mutex_lock(&relay->media_mutex);
	relay->is_showing = true;
	if (relay->media_source) {
		ref = obs_source_get_ref(relay->media_source);
	}
	pthread_mutex_unlock(&relay->media_mutex);

	if (ref) {
		obs_source_inc_showing(ref);
		obs_source_release(ref);
	}
}

void media_relay_hide(struct media_relay *relay)
{
	if (!relay)
		return;
	obs_source_t *ref = NULL;
	pthread_mutex_lock(&relay->media_mutex);
	relay->is_showing = false;
	if (relay->media_source) {
		ref = obs_source_get_ref(relay->media_source);
	}
	pthread_mutex_unlock(&relay->media_mutex);

	if (ref) {
		obs_source_dec_showing(ref);
		obs_source_release(ref);
	}
}

void media_relay_add_common_properties(obs_properties_t *props, const char *bind_ip_label, const char *port_label)
{
	obs_property_t *engine_list = obs_properties_add_list(props, "playback_engine", "Playback Engine",
							      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(engine_list, "IRL Source (Perfect Sync - Recommended)", "irl_source");
	obs_property_list_add_string(engine_list, "Smooth Media (obs-smooth-media)", "smooth_media");
	obs_property_list_add_string(engine_list, "FFmpeg (Built-in Media Source)", "ffmpeg");
	obs_property_list_add_string(engine_list, "VLC (VLC Video Source - Legacy)", "vlc");

	obs_properties_add_bool(props, "hw_decode", "Hardware Decoding");
	obs_properties_add_bool(props, "adaptive_sync", "Adaptive A/V Catch-up (IRL / Smooth Media)");
	obs_properties_add_int(props, "audio_sync_offset_ms", "Audio Sync Offset (ms)", -5000, 5000, 10);

	obs_properties_add_text(props, "listen_ip", bind_ip_label, OBS_TEXT_DEFAULT);
	obs_properties_add_int(props, "listen_port", port_label, 1, 65535, 1);
	obs_properties_add_int(props, "latency", "Transport Latency / ARQ (ms)", 100, 30000, 100);
	obs_properties_add_int(props, "player_buffer_ms", "Player Jitter Buffer (ms)", 100, 8000, 100);
}

void media_relay_set_common_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "playback_engine", "irl_source");
	obs_data_set_default_string(settings, "listen_ip", "");
	obs_data_set_default_bool(settings, "hw_decode", true);
	obs_data_set_default_bool(settings, "adaptive_sync", true);
	obs_data_set_default_int(settings, "audio_sync_offset_ms", 0);
	obs_data_set_default_int(settings, "listen_port", 5000);
	obs_data_set_default_int(settings, "latency", 4000);
	obs_data_set_default_int(settings, "player_buffer_ms", 1500);
}

/* =========================================================================
 * 5. Health Queries, JSON Export & Off-UI-Thread Background Recovery Worker
 * ========================================================================= */

static bool media_relay_is_starved_instance(struct media_relay *curr)
{
	if (!curr || !curr->ops.get_peer_count)
		return false;
	if (curr->ops.get_peer_count(curr->listen_port) > 0) {
		uint64_t now = os_gettime_ns();
		if (curr->last_video_time > 0 && (now - curr->last_video_time < 2000000000ULL)) {
			if (curr->starved_since > 0 && (now - curr->starved_since >= 6000000000ULL)) {
				return true;
			}
		}
	}
	return false;
}

bool media_relay_is_audio_starved(enum media_relay_protocol proto, int listen_port)
{
	bool starved = false;
	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *curr = global_relays_head; curr; curr = curr->next_global) {
		if (curr->proto == proto && curr->listen_port == listen_port) {
			starved = media_relay_is_starved_instance(curr);
			break;
		}
	}
	pthread_mutex_unlock(&registry_mutex);
	return starved;
}

bool media_relay_is_playing(enum media_relay_protocol proto, int listen_port)
{
	/* Collect matching relays under registry_mutex without holding it across OBS source calls */
	struct media_relay *matches[16] = {0};
	int match_count = 0;

	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *curr = global_relays_head; curr && match_count < 16; curr = curr->next_global) {
		if (curr->proto != proto)
			continue;
		if (listen_port > 0 && curr->listen_port != listen_port)
			continue;
		if (!curr->thread_running || curr->stopped || curr->destroying)
			continue;
		matches[match_count++] = curr;
	}
	pthread_mutex_unlock(&registry_mutex);

	uint64_t now = os_gettime_ns();
	for (int i = 0; i < match_count; i++) {
		struct media_relay *curr = matches[i];
		if (!curr->ops.get_peer_count || curr->ops.get_peer_count(curr->listen_port) == 0)
			continue;

		obs_source_t *media = media_relay_acquire_source(curr);
		bool has_video_dims = (media && obs_source_get_base_width(media) > 0 &&
				       obs_source_get_base_height(media) > 0);
		if (media)
			obs_source_release(media);

		bool audio_playing = (curr->last_audio_time > 0 && (now - curr->last_audio_time < 1500000000ULL));
		bool video_playing = (curr->last_video_time > 0 && (now - curr->last_video_time < 1500000000ULL));
		bool network_active = (curr->last_network_time > 0 && (now - curr->last_network_time < 2000000000ULL));

		if (!has_video_dims) {
			video_playing = false;
		} else if (network_active && (audio_playing || curr->last_audio_time == 0)) {
			video_playing = true;
		}

		if (!network_active) {
			continue;
		} else if (curr->last_audio_time > 0 && curr->last_video_time > 0) {
			if (audio_playing && video_playing)
				return true;
		} else if (curr->last_audio_time > 0) {
			if (audio_playing && has_video_dims) {
				return true;
			} else if (curr->connected_since > 0 && (now - curr->connected_since > 5000000000ULL)) {
				continue;
			} else if (audio_playing) {
				return true;
			}
		} else if (curr->last_video_time > 0 || has_video_dims) {
			if (video_playing)
				return true;
		}
	}

	return false;
}

void media_relay_auto_recover(enum media_relay_protocol proto)
{
	struct media_relay *reload_targets[32] = {0};
	int reload_count = 0;
	uint64_t now = os_gettime_ns();

	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *s = global_relays_head; s && reload_count < 32; s = s->next_global) {
		if (s->proto != proto || !s->thread_running || s->stopped || s->destroying)
			continue;

		if (s->pending_async_reload) {
			s->pending_async_reload = false;
			reload_targets[reload_count++] = s;
			continue;
		}

		int peers = s->ops.get_peer_count ? s->ops.get_peer_count(s->listen_port) : 0;
		if (peers > 0) {
			if (s->connected_since == 0) {
				s->connected_since = now;
				s->last_recovery_time = now;
				s->recovery_attempts = 0;
			}

			bool in_cooldown =
				(s->last_recovery_time > 0 && (now - s->last_recovery_time < 10000000000ULL));

			bool audio_starved = false;
			if (s->last_audio_time > 0 && (now - s->last_audio_time < 2000000000ULL) &&
			    s->current_stream_hz > 0.0 && s->current_stream_hz < 30000.0) {
				if (s->starved_since == 0) {
					s->starved_since = now;
				} else if (now - s->starved_since >= 6000000000ULL) {
					audio_starved = true;
				}
			} else {
				s->starved_since = 0;
			}

			if (!in_cooldown && s->recovery_attempts < 2 && audio_starved) {
				s->recovery_attempts++;
				s->auto_reset_count++;
				s->last_recovery_time = now;
				s->starved_since = 0;

				obs_log(LOG_WARNING,
					"[%s] Port %d audio starved (%.1f Hz < 30kHz) for >6s! Auto-reloading media player (attempt %d/2).",
					s->proto_label, s->listen_port, s->current_stream_hz, s->recovery_attempts);
				reload_targets[reload_count++] = s;
			}
		} else {
			s->connected_since = 0;
			s->last_video_time = 0;
			s->last_audio_time = 0;
			s->starved_since = 0;
			s->initial_delay_set = false;
			s->current_audio_drift = 0;
			s->current_stream_hz = 0.0;
			s->last_recovery_time = 0;
			s->recovery_attempts = 0;
		}
	}
	pthread_mutex_unlock(&registry_mutex);

	for (int i = 0; i < reload_count; i++) {
		media_relay_reload_sync(reload_targets[i]);
	}
}

static void media_relay_process_pending_reloads_only(void)
{
	struct media_relay *reload_targets[32] = {0};
	int reload_count = 0;

	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *s = global_relays_head; s && reload_count < 32; s = s->next_global) {
		if (s->pending_async_reload && !s->stopped && !s->destroying) {
			s->pending_async_reload = false;
			reload_targets[reload_count++] = s;
		}
	}
	pthread_mutex_unlock(&registry_mutex);

	for (int i = 0; i < reload_count; i++) {
		media_relay_reload_sync(reload_targets[i]);
	}
}

static pthread_t recovery_worker_thread;
static volatile int recovery_worker_stop = 0;
static bool recovery_worker_running = false;

static void *pyleirl_recovery_worker_fn(void *arg)
{
	UNUSED_PARAMETER(arg);
	int tick = 0;
	while (!recovery_worker_stop) {
		os_sleep_ms(50);
		if (recovery_worker_stop)
			break;

		tick++;
		if (tick >= 20) {
			tick = 0;
			media_relay_auto_recover(MEDIA_RELAY_PROTO_SRTLA);
			media_relay_auto_recover(MEDIA_RELAY_PROTO_RIST);
		} else {
			media_relay_process_pending_reloads_only();
		}
	}
	return NULL;
}

void pyleirl_start_recovery_worker(void)
{
	if (!recovery_worker_running) {
		recovery_worker_stop = 0;
		if (pthread_create(&recovery_worker_thread, NULL, pyleirl_recovery_worker_fn, NULL) == 0) {
			recovery_worker_running = true;
		}
	}
}

void pyleirl_stop_recovery_worker(void)
{
	if (recovery_worker_running) {
		recovery_worker_stop = 1;
		pthread_join(recovery_worker_thread, NULL);
		recovery_worker_running = false;
	}
}

void media_relay_get_receivers_json(enum media_relay_protocol proto, char *out_buffer, int max_len)
{
	if (!out_buffer || max_len <= 0)
		return;

	struct dstr json = {0};
	dstr_init_copy(&json, "[");
	bool first = true;

	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *s = global_relays_head; s; s = s->next_global) {
		if (s->proto != proto)
			continue;
		if (!first)
			dstr_cat(&json, ",");
		first = false;

		const char *name = obs_source_get_name(s->owner_source);
		dstr_catf(
			&json,
			"{\"name\":\"%s\",\"listen_port\":%d,\"local_port\":%d,\"running\":%s,\"protocol\":\"%s\",\"audio_drift_ms\":%lld,\"audio_db\":%.1f,\"auto_reset_count\":%d,\"audio_starved\":%s}",
			name ? name : "Unknown", s->listen_port, s->local_port, s->thread_running ? "true" : "false",
			s->proto_json_id, (long long)(s->current_audio_drift / 1000000LL), s->current_audio_db,
			s->auto_reset_count, media_relay_is_starved_instance(s) ? "true" : "false");
	}
	pthread_mutex_unlock(&registry_mutex);

	dstr_cat(&json, "]");
	snprintf(out_buffer, (size_t)max_len, "%s", json.array ? json.array : "[]");
	dstr_free(&json);
}

void media_relay_populate_receivers_list(obs_property_t *p)
{
	obs_property_list_clear(p);
	pthread_mutex_lock(&registry_mutex);
	for (struct media_relay *s = global_relays_head; s; s = s->next_global) {
		const char *name = obs_source_get_name(s->owner_source);
		char label[256];
		char val_str[64];
		snprintf(label, sizeof(label), "[%s] %s (%d)", s->proto_label, name ? name : "Unknown",
			 s->listen_port);
		snprintf(val_str, sizeof(val_str), "%s:%d", s->proto_json_id, s->listen_port);
		obs_property_list_add_string(p, label, val_str);
	}
	pthread_mutex_unlock(&registry_mutex);
}
