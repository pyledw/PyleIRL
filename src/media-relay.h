#pragma once

#include <obs-module.h>
#include <stdbool.h>
#include <stdint.h>
#include "compat_pthread.h"

#ifdef __cplusplus
extern "C" {
#endif

enum media_relay_protocol {
	MEDIA_RELAY_PROTO_SRTLA = 0,
	MEDIA_RELAY_PROTO_RIST = 1
};

struct media_relay;

struct media_relay_ops {
	int (*get_peer_count)(int listen_port);
	uint64_t (*get_total_bytes)(int listen_port);
	void (*build_url)(const struct media_relay *relay, bool for_vlc, char *out_url, size_t out_size);
};

struct media_relay {
	obs_source_t *owner_source;
	enum media_relay_protocol proto;
	const char *proto_label;   /* "SRTLA" or "RIST" */
	const char *proto_json_id; /* "srtla" or "rist" */
	struct media_relay_ops ops;

	/* Lifecycle mutex serializing stop/reload operations across UI & worker threads */
	pthread_mutex_t op_mutex;

	/* Protected by media_mutex */
	pthread_mutex_t media_mutex;
	obs_source_t *media_source;
	bool is_showing;
	volatile bool stopped;
	volatile bool destroying;

	/* Configuration */
	int listen_port;
	int local_port;
	int latency;
	int player_buffer_ms;
	char *playback_engine;
	bool hw_decode;
	bool adaptive_sync;
	int audio_sync_offset_ms;

	/* Runtime thread state owned by protocol source */
	volatile bool thread_running;
	volatile bool pending_async_reload;

	/* Telemetry & sync health (atomic/monotonic timestamps in ns) */
	uint64_t last_audio_time;
	uint64_t last_video_time;
	uint64_t last_media_time;
	uint64_t last_video_ts;
	uint64_t last_network_bytes;
	uint64_t last_network_time;
	uint64_t connected_since;
	uint64_t starved_since;
	uint64_t last_recovery_time;
	int recovery_attempts;
	int auto_reset_count;

	double current_stream_hz;
	uint64_t ts_window_start;
	uint64_t frames_in_window;
	bool initial_delay_set;
	uint64_t session_start_time;
	uint64_t total_audio_frames_session;
	int64_t current_audio_drift;
	float current_audio_db;

	/* Per-instance 10s audio diagnostic counters (replaces static locals) */
	uint64_t diag_last_log_time;
	uint64_t diag_last_ts;
	int diag_call_count;
	uint64_t diag_total_frames;
	uint64_t diag_min_gap;
	uint64_t diag_max_gap;

	/* Intrusive global registry link (protected by registry_mutex) */
	struct media_relay *next_global;
};

/* Lifecycle & global background services */
void pyleirl_init_log_handler(void);
void pyleirl_free_log_handler(void);
void pyleirl_start_recovery_worker(void);
void pyleirl_stop_recovery_worker(void);

/* Relay instance lifecycle */
void media_relay_init(struct media_relay *relay, obs_source_t *owner_source, enum media_relay_protocol proto,
		      const struct media_relay_ops *ops);
void media_relay_cleanup(struct media_relay *relay);

/* Cross-protocol port conflict resolution */
int media_relay_resolve_listen_port(struct media_relay *self, int requested_port, obs_data_t *settings);
int media_relay_allocate_local_port(struct media_relay *self, int listen_port);

/* Thread-safe media player control */
void media_relay_reload_sync(struct media_relay *relay);
void media_relay_request_async_reload(struct media_relay *relay);
void media_relay_stop_media(struct media_relay *relay);
void media_relay_apply_sync_offset(struct media_relay *relay);

/* OBS source callbacks helpers */
void media_relay_video_render(struct media_relay *relay);
void media_relay_video_tick(struct media_relay *relay);
uint32_t media_relay_get_width(struct media_relay *relay);
uint32_t media_relay_get_height(struct media_relay *relay);
void media_relay_show(struct media_relay *relay);
void media_relay_hide(struct media_relay *relay);
void media_relay_add_common_properties(obs_properties_t *props, const char *bind_ip_label, const char *port_label);
void media_relay_set_common_defaults(obs_data_t *settings);

/* Queries & health */
bool media_relay_is_audio_starved(enum media_relay_protocol proto, int listen_port);
bool media_relay_is_playing(enum media_relay_protocol proto, int listen_port);
void media_relay_auto_recover(enum media_relay_protocol proto);
void media_relay_get_receivers_json(enum media_relay_protocol proto, char *out_buffer, int max_len);
void media_relay_populate_receivers_list(obs_property_t *p);

#ifdef __cplusplus
}
#endif
