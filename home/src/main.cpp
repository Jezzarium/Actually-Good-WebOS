// The home screen app: a full-screen GLES2 window on the TV (direct Wayland +
// EGL + wl_webos_shell, no LG SDL hooks), or an SDL2 1920x1080 window on a
// desktop for development.

#include "fonts.h"
#include "gfx.h"
#include "home.h"
#include "log.h"
#include "luna.h"
#include "window.h"

#include <SDL_image.h>
#include <SDL_ttf.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <set>
#include <string>

#include <sys/stat.h>

namespace {

const char *kAppManager = "luna://com.webos.applicationManager/";
// How long the first frame may wait for the jail mounts (after a reboot) and
// for icons to decode.
const uint64_t kMountTimeoutMs = 3000;
const int kIconsTimeoutMs = 1000;

// The app manager runs developer apps chrooted in /var/palm/jail/<id>, where
// other apps' folders (and so their icons) don't exist, and nothing outside
// /tmp is writable. The jail's mounts live in the TV's main mount table, so
// ask the Homebrew Channel's root exec service to bind the app folders in
// read-only, and kDataDir (owned by the jail user) read-write. Idempotent;
// gone at reboot. Each bind is made a slave: other apps' mounts (an overlay
// per store app) still appear inside it, but unmounting it (tv/uninstall.sh)
// can't propagate back and unmount the real ones.
const char *kDataDir = "/var/lib/lgtv-home";
const char *kJailMounts =
    "J=/var/palm/jail/com.lgtvtweaks.home; D=/var/lib/lgtv-home; "
    "for d in /media/cryptofs/apps/usr/palm/applications /mnt/otncabi/usr/palm/applications "
    "/usr/palm/applications; do "
    "mkdir -p $J$d && { grep -q \" $J$d \" /proc/mounts || "
    "{ mount --bind $d $J$d && mount -o remount,bind,ro $J$d && mount --make-rslave $J$d; }; }; done; "
    "mkdir -p $D/wallpapers $J$D && chown -R 6067:5000 $D && "  // the jail's prisoner:jailer
    "{ grep -q \" $J$D \" /proc/mounts || { mount --bind $D $J$D && mount --make-rslave $J$D; }; }";

// Wallpapers and other assets: next to bin/ in the installed app, the source
// tree in a desktop build. HOME_ASSETS overrides both.
std::string assets_dir() {
    if (const char *env = std::getenv("HOME_ASSETS")) return env;
#ifdef LGTV_WEBOS
    return app::exe_dir() + "../assets";
#else
    return HOME_SOURCE_DIR "/assets";
#endif
}

std::string lifecycle_event(json_object *reply) {
    std::string ev = get_string(reply, "event");
    if (ev.empty()) ev = get_string(reply, "message");
    return ev;
}

}  // namespace

int main(int argc, char **argv) {
    // Launched by the app manager (argv[1] is its JSON), stderr is /dev/null.
    if (argc > 1 && argv[1][0] == '{' && std::freopen("/tmp/lgtv-home.log", "w", stderr)) {
        std::setvbuf(stderr, nullptr, _IONBF, 0);  // freopen makes it fully buffered
    }

    bool running = true;
    Luna luna;
    bool has_luna = luna.connect(shell::kHomeAppId);

    app::Window window;
    if (has_luna) {
        const char *reg_method =
            (argc > 1 && std::strstr(argv[1], "\"registerApp\"")) ? "registerApp" : "registerNativeApp";
        luna.subscribe(std::string(kAppManager) + reg_method, R"({"subscribe":true})",
                       [&window, &running, reg_method](json_object *reply) {
                           std::string ev = lifecycle_event(reply);
                           if (ev == "relaunch") {
                               window.set_fullscreen();
                           } else if (ev == "close") {
                               running = false;
                           } else if (!get_bool(reply, "returnValue", true)) {
                               LOG("home: %s: %s", reg_method, json_object_to_json_string(reply));
                           }
                       });
    }

    if (TTF_Init() != 0 ||
        (IMG_Init(IMG_INIT_JPG | IMG_INIT_PNG) & (IMG_INIT_JPG | IMG_INIT_PNG)) != (IMG_INIT_JPG | IMG_INIT_PNG)) {
        LOG("init: TTF/IMG init failed");
        return 1;
    }

    app::WindowOptions opts;
    opts.app_id = shell::kHomeAppId;
    opts.title = "Home";
    opts.width = 1920;
    opts.height = 1080;
    opts.overlay = false;
    opts.alpha = false;
    opts.back_exit_keys = true;
    if (!window.create(opts)) {
        LOG("init: Window::create failed");
        return 1;
    }

    int w = 0, h = 0;
    window.drawable_size(&w, &h);
    LOG("home: drawable %dx%d, %s", w, h, reinterpret_cast<const char *>(glGetString(GL_RENDERER)));

    const std::string font = std::getenv("HOME_FONT") ? std::getenv("HOME_FONT")
                                                      : fonts::ui(assets_dir(), fonts::Weight::Semibold);
    const uint64_t t0 = app::monotonic_ns();
    Painter painter;
    Home home;
    if (!painter.init(w, h) || !home.init(w, h, font.c_str(), assets_dir())) return 1;
    // Home covers the screen, so its window stays opaque: blend colour only and
    // keep the cleared alpha of 1. Blending alpha too left it below 1 wherever
    // something was drawn with partial alpha (every icon's rounded edge, at
    // night the whole wallpaper), and when LG composes the window over black
    // those pixels go dark: a black ring around each icon.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
    LOG("home: ready in %.0f ms", double(app::monotonic_ns() - t0) / 1e6);

    // Everything is in place before the first frame, so the screen appears
    // finished: the saved layout and wallpaper, the app list from the last run
    // and every icon. The live list replaces it once the app manager answers.
    std::vector<App> shown;
    // 0 in flight, 1 mounted, 2 timed out (in flight), 3 failed (retry periodically)
    auto mounts = std::make_shared<int>(1);
    uint64_t next_mount_retry = 0;
    std::function<void()> try_jail_mounts;
    if (has_luna) {
        const std::string data = kDataDir;
        // The jail mounts last until reboot, so usually the last run made
        // them; the folder's contents only show through the mount.
        // After a reboot, wait for them (briefly) so the layout can be read.
        *mounts = 0;
        try_jail_mounts = [&luna, mounts, &home, &shown, data, &next_mount_retry]() {
            json_object *exec = json_object_new_object();
            json_object_object_add(exec, "command", json_object_new_string(kJailMounts));
            luna.call("luna://org.webosbrew.hbchannel.service/exec", json_object_to_json_string(exec),
                      [mounts, &home, &shown, data, &next_mount_retry](json_object *reply) {
                          struct stat st;
                          bool ok = get_bool(reply, "returnValue") && stat((data + "/wallpapers").c_str(), &st) == 0;
                          if (!ok) {
                              LOG("home: jail mounts: %s", json_object_to_json_string(reply));
                              *mounts = 3;
                              next_mount_retry = shell::now_ms() + 5000;
                              return;
                          }
                          bool late = *mounts == 2 || *mounts == 3;
                          *mounts = 1;
                          if (late) {
                              home.set_layout_path(data + "/layout.json");
                              if (shown.empty()) {
                                  shown = load_apps(data + "/apps.json");
                                  if (!shown.empty()) home.set_apps(shown);
                              }
                          }
                      });
            json_object_put(exec);
        };
        struct stat st;
        if (stat((data + "/wallpapers").c_str(), &st) == 0) {
            *mounts = 1;
        } else {
            try_jail_mounts();
            for (uint64_t start = app::monotonic_ms(); !*mounts && app::monotonic_ms() - start < kMountTimeoutMs;) {
                luna.pump();
                app::sleep_ms(5);
            }
            if (!*mounts) *mounts = 2;
        }
        // Until they're done, a default layout with nothing saved.
        home.set_layout_path(*mounts == 1 ? data + "/layout.json" : "");
        shown = load_apps(data + "/apps.json");
        home.set_apps(shown);
        home.set_status("Loading apps\u2026");  // first run only: no saved list yet
        home.load_icons_now(kIconsTimeoutMs);

        auto show = [&home, &shown, data](json_object *reply) {
            json_object *list;
            if (!json_object_object_get_ex(reply, "launchPoints", &list)) {
                LOG("home: listLaunchPoints: %s", json_object_to_json_string(reply));
                home.set_status("Couldn't get the app list: " + get_string(reply, "errorText", "no answer"));
                return;
            }
            std::vector<App> apps = apps_from_launch_points(reply, shell::kHomeAppId);
            LOG("home: %zu apps", apps.size());
            home.set_status("No apps found");
            if (apps == shown) return;
            shown = apps;
            save_apps(data + "/apps.json", apps);
            home.set_apps(apps);
        };
        auto refresh_meta = [&luna, &home]() {
            luna.call(std::string(kAppManager) + "listApps", "{}", [&home](json_object *reply) {
                home.set_app_meta(app_meta_from_list_apps(reply));
            });
        };
        auto refresh_running = [&luna, &home]() {
            luna.call(std::string(kAppManager) + "running", "{}", [&home](json_object *reply) {
                json_object *list;
                if (!json_object_object_get_ex(reply, "running", &list) ||
                    !json_object_is_type(list, json_type_array)) {
                    return;
                }
                std::set<std::string> ids;
                for (size_t i = 0; i < json_object_array_length(list); i++) {
                    std::string id = get_string(json_object_array_get_idx(list, i), "id");
                    if (!id.empty()) ids.insert(std::move(id));
                }
                home.set_running_apps(std::move(ids));
            });
        };
        refresh_meta();
        refresh_running();

        // The first reply has the list; later ones describe one change, so
        // fetch the whole list again rather than patching it.
        luna.subscribe(std::string(kAppManager) + "listLaunchPoints", R"({"subscribe":true})",
                       [&luna, show, refresh_meta](json_object *reply) {
                           json_object *change;
                           if (json_object_object_get_ex(reply, "change", &change)) {
                               luna.call(std::string(kAppManager) + "listLaunchPoints", "{}", show);
                               refresh_meta();
                           } else {
                               show(reply);
                           }
                       });

        home.on_launch = [&luna](const std::string &id, const std::string &app_params, bool no_splash) {
            LOG("home: launch %s %s%s", id.c_str(), app_params.c_str(), no_splash ? " [noSplash]" : "");
            json_object *params = json_object_new_object();
            json_object_object_add(params, "id", json_object_new_string(id.c_str()));
            if (no_splash) json_object_object_add(params, "noSplash", json_object_new_boolean(true));
            if (!app_params.empty()) json_object_object_add(params, "params", json_tokener_parse(app_params.c_str()));
            luna.call(std::string(kAppManager) + "launch", json_object_to_json_string(params),
                      [id](json_object *reply) {
                          if (!get_bool(reply, "returnValue")) {
                              LOG("home: launch %s: %s", id.c_str(), json_object_to_json_string(reply));
                          }
                      });
            json_object_put(params);
        };
        home.on_preload = [&luna](const std::string &id, const std::string &mode) {
            json_object *params = json_object_new_object();
            json_object_object_add(params, "id", json_object_new_string(id.c_str()));
            json_object_object_add(params, "preload", json_object_new_string(mode.c_str()));
            json_object_object_add(params, "noSplash", json_object_new_boolean(true));
            luna.call(std::string(kAppManager) + "launch", json_object_to_json_string(params),
                      [id](json_object *reply) {
                          if (!get_bool(reply, "returnValue")) {
                              LOG("home: preload %s: %s", id.c_str(), json_object_to_json_string(reply));
                          }
                      });
            json_object_put(params);
        };
        home.on_refresh_running = refresh_running;
        home.on_tile = [&window](const std::string &json) {
            if (!window.set_property("lgtvLaunch", json.c_str())) LOG("home: can't set window properties");
        };
        home.on_tile_back = [&window](const std::string &count) {
            window.set_property("lgtvTileBack", count.c_str());
        };
    } else {
        LOG("home: no Luna bus");
        home.set_layout_path("/tmp/lgtv-home-layout.json");
        home.set_status("No apps: can't reach the TV's app manager");
        home.load_icons_now(kIconsTimeoutMs);
    }
    LOG("home: first frame ready at %.0f ms", double(app::monotonic_ns() - t0) / 1e6);

    uint64_t last = app::monotonic_ns(), stats_start = last;
    int frames = 0;
    double worst = 0;
    bool first_frame = true;
    bool was_rendering = true;
    while (running) {
        luna.pump();
        if (*mounts == 3 && try_jail_mounts && shell::now_ms() >= next_mount_retry) {
            *mounts = 2;
            try_jail_mounts();
        }
        app::Event e;
        bool got = false;
        if (was_rendering || first_frame) {
            got = window.poll_event(e);
        } else {
            int timeout = home.has_urgent_timer() ? 8 : (home.is_foreground() ? 16 : 100);
            got = window.wait_event(e, timeout);
        }
        for (; got; got = window.poll_event(e)) {
            switch (e.type) {
            case app::EventType::kQuit:
                running = false;
                break;
            case app::EventType::kKeyDown:
                home.key_down(e.key, e.repeat);
                break;
            case app::EventType::kKeyUp:
                home.key_up(e.key);
                break;
            case app::EventType::kExitKey:
                // Back and Exit come to us instead of LG's "exit the app?" dialog:
                // a home screen never exits.
                home.key_down(SDLK_AC_BACK, false);
                break;
            case app::EventType::kOptionsKey:
                home.options();
                break;
            case app::EventType::kCursorHide:
                home.pointer_hidden();
                break;
            case app::EventType::kCursorShow:
            case app::EventType::kPointerLeave:
                break;
            case app::EventType::kFocusGained:
                home.focus_gained();
                break;
            case app::EventType::kFocusLost:
                home.focus_lost();
                break;
            case app::EventType::kPointerMove:
                home.pointer_move(e.x, e.y);
                break;
            case app::EventType::kPointerDown:
                home.pointer_move(e.x, e.y);
                home.pointer_down();
                break;
            case app::EventType::kPointerUp:
                home.pointer_move(e.x, e.y);
                home.pointer_up();
                break;
            case app::EventType::kWheel:
                if (e.wheel_y) home.wheel(e.wheel_y);
                break;
            case app::EventType::kNone:
                break;
            }
        }

        uint64_t now = app::monotonic_ns();
        double dt = double(now - last) / 1e9;
        last = now;

        // Smooth vsync-locked timestep: when waking from idle, step by one
        // 60 Hz frame instead of the idle sleep gap; when animating continuously
        // on a 60 Hz panel, absorb +/-5 ms Wayland callback jitter so springs
        // don't oscillate in velocity between alternating frames.
        float step_dt;
        if (!was_rendering) {
            step_dt = 1.f / 60.f;
        } else if (dt >= 0.011 && dt <= 0.022) {
            step_dt = 1.f / 60.f;
        } else {
            step_dt = float(std::min(dt, 0.05));
        }

        home.update(step_dt);
        if (!home.needs_render() && !first_frame) {
            was_rendering = false;
            continue;
        }

        if (was_rendering && !first_frame) {
            if (dt > 0.1) LOG("home: slow frame %.0f ms", dt * 1000);
            worst = std::max(worst, dt);
        }
        // A full clear lets Mali's tiler skip loading the previous frame.
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        home.render(painter);
        window.swap();
        was_rendering = true;
        if (++frames, now - stats_start >= 5000000000ULL) {
            if (worst > 0) {
                LOG("home: %d frames in %.1fs, worst frame %.1f ms", frames,
                    double(now - stats_start) / 1e9, worst * 1000);
            }
            stats_start = now;
            frames = 0;
            worst = 0;
        }
        if (first_frame) {
            // The TV takes a while to show a new window; the first swap waits for it.
            LOG("home: first frame shown at %.0f ms", double(app::monotonic_ns() - t0) / 1e6);
            first_frame = false;
        }
    }

    window.destroy();
    IMG_Quit();
    TTF_Quit();
    return 0;
}
