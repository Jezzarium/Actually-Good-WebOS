#pragma once

// The apps on the home screen, from applicationManager/listLaunchPoints, in
// the order LG Home keeps them.

#include <json-c/json.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

struct App {
    std::string id;
    std::string title;
    std::string icon;  // path to the sharpest icon the app provides; may be empty
    uint32_t color;    // tile background, 0xRRGGBB (LG's iconColor)
};

// Launch and preload metadata from applicationManager/listApps.
struct AppMeta {
    // Safe background preload mode for applicationManager/launch ("semi-full",
    // "partial"), or empty if preloading would steal foreground or is unsafe.
    std::string preload_mode;
    // Whether passing noSplash:true speeds up launch without stalling the app.
    // Trusted native apps (e.g. Apple TV / Apple Music) stall without LG's splash.
    bool no_splash = true;
};

// From a listLaunchPoints reply. Leaves out hidden entries, inputs (they live
// behind the Inputs button) and this app itself.
std::vector<App> apps_from_launch_points(json_object *reply, const std::string &self_id);

// From an applicationManager/listApps reply.
std::map<std::string, AppMeta> app_meta_from_list_apps(json_object *reply);

// The last list LG gave, kept on disk so the next start can draw the real
// home screen in its first frame, before the app manager answers.
std::vector<App> load_apps(const std::string &path);
void save_apps(const std::string &path, const std::vector<App> &apps);
bool operator==(const App &a, const App &b);
