/*
PyleIRL OBS Plugin
Copyright (C) David W Pyle

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

#include <obs-module.h>
#include <plugin-support.h>
#include <obs-frontend-api.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
static bool wsa_initialized = false;
#endif

#include "media-relay.h"

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")
OBS_MODULE_AUTHOR("David W Pyle")

MODULE_EXPORT const char *obs_module_name(void)
{
	return "PyleIRL";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Native SRTLA and RIST receiver, multistreaming, automation, and web dashboard plugin for OBS Studio.";
}

extern struct obs_source_info srtla_source_info;
extern struct obs_source_info rist_source_info;
extern struct obs_source_info srtla_stats_filter_info;

extern void *create_srtla_dock();
extern void *create_srtla_multistream_dock();
extern void setup_srtla_menu();
extern void srtla_force_stop_all(void);
extern void rist_force_stop_all(void);
extern void pyleirl_shutdown(void);

char *srtla_get_frpc_path(void)
{
#ifdef _WIN32
	return obs_module_file("frpc.exe");
#else
	return obs_module_file("frpc");
#endif
}

static void frontend_event_cb(enum obs_frontend_event event, void *private_data)
{
	(void)private_data;
	if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		setup_srtla_menu();
	} else if (event == OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN || event == OBS_FRONTEND_EVENT_EXIT) {
		pyleirl_stop_recovery_worker();
		pyleirl_shutdown();
		srtla_force_stop_all();
		rist_force_stop_all();
	}
}

static void register_source_compat(struct obs_source_info *info)
{
	uint32_t host_version = obs_get_version();
	size_t info_size = sizeof(struct obs_source_info);

	if (host_version < MAKE_SEMANTIC_VERSION(30, 0, 0) && info_size > 368) {
		info_size = 368;
	} else if (host_version < MAKE_SEMANTIC_VERSION(31, 0, 0) && info_size > 408) {
		info_size = 408;
	}

	obs_register_source_s(info, info_size);
}

bool obs_module_load(void)
{
#ifdef _WIN32
	WSADATA wsa_data;
	if (WSAStartup(MAKEWORD(2, 2), &wsa_data) == 0) {
		wsa_initialized = true;
	} else {
		obs_log(LOG_ERROR, "WSAStartup failed in obs_module_load");
	}
#endif

	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	pyleirl_init_log_handler();
	register_source_compat(&srtla_source_info);
	register_source_compat(&rist_source_info);
	register_source_compat(&srtla_stats_filter_info);
	obs_frontend_add_dock_by_id("srtla_status_dock", "Bonding Status", create_srtla_dock());
	obs_frontend_add_dock_by_id("srtla_multistream_dock", "Multistream Status", create_srtla_multistream_dock());
	obs_frontend_add_event_callback(frontend_event_cb, NULL);
	pyleirl_start_recovery_worker();
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(frontend_event_cb, NULL);
	pyleirl_stop_recovery_worker();
	pyleirl_shutdown();
	srtla_force_stop_all();
	rist_force_stop_all();
	pyleirl_free_log_handler();

#ifdef _WIN32
	if (wsa_initialized) {
		WSACleanup();
		wsa_initialized = false;
	}
#endif

	obs_log(LOG_INFO, "plugin unloaded");
}
