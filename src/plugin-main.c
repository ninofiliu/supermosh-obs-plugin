#include <obs-module.h>
#include <plugin-support.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

extern struct obs_source_info stretch_filter_info;
extern struct obs_source_info glide_filter_info;
extern struct obs_source_info transition_filter_info;

bool obs_module_load(void)
{
	obs_register_source(&stretch_filter_info);
	obs_register_source(&glide_filter_info);
	obs_register_source(&transition_filter_info);
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_log(LOG_INFO, "plugin unloaded");
}
