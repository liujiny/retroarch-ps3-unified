/* Single-source definitions: bilinear filtering setting.
 * Grammar identical to settings_def_video_sync.h plus S_FLOAT and
 * the _NS no-sublabel variants; the descriptor argument span
 * matches SDESC_<kind>_ROW; row order is menu display order;
 * h2json.py parses these rows for the Crowdin source upload. */

S_BOOL(video_smooth, VIDEO_SMOOTH,
      "video_smooth",
      DEFAULT_VIDEO_SMOOTH, SD_FLAG_NONE, 0, CMD_EVENT_NONE,
      "Bilinear Filtering",
      "Add a slight blur to the image to soften hard pixel edges. This option has very little impact on performance. Should be disabled if using shaders.")
S_UINT(video_rsx_crt, VIDEO_RSX_CRT,
      "video_rsx_crt",
      DEFAULT_VIDEO_RSX_CRT, SD_FLAG_NONE, SDESC_RANGE_MINMAX, CMD_EVENT_NONE, 0, 4, 1, 0,
      setting_action_ok_uint, setting_get_string_representation_video_rsx_crt,
      "CRT Filter",
      "Built-in rotation-aware RSX CRT shaders (Off, zfast-crt, crt-gdv-mini, fakelottes, crt-easymode). Switches live in a single GPU pass.")
