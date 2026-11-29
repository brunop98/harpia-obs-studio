#include <obs-module.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("mac-capture", "en-US")
MODULE_EXPORT const char *obs_module_description(void)
{
	return "macOS screen, system audio and microphone capture";
}

extern struct obs_source_info coreaudio_input_capture_info;
extern struct obs_source_info sck_video_capture_info;
extern struct obs_source_info sck_audio_capture_info;

extern bool is_screen_capture_available(void) WEAK_IMPORT_ATTRIBUTE;

bool obs_module_load(void)
{
	if (is_screen_capture_available()) {
		obs_register_source(&sck_video_capture_info);
		if (__builtin_available(macOS 13.0, *))
			obs_register_source(&sck_audio_capture_info);
	}
	obs_register_source(&coreaudio_input_capture_info);
	return true;
}
