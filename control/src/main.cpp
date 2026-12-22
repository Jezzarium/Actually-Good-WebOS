// The Control Center: a transparent overlay window over whatever is playing.
// Built directly on Wayland + EGL + wl_webos_shell + Luna registerNativeApp
// (no LG SDL2 windowing or struct-offset hooks).
//
// Over Home it draws the status pill (common/pill.h) as Home publishes it in
// the shared state (common/shell_state.h). Under the pill it opens the panel
// or the Inputs menu: from the pill (Home's focus or the pointer), or from
// the remote's Settings key (tv/settingskey.js) over any app, with a pill of
// its own above the dimmed screen.
//
// It stays loaded. Over Home it stays on screen without the remote, taking
// the pointer only over the pill (its input region); over other apps it moves
// its window off screen when closed, so opening it again is instant. It asks
// to stay loaded when another app comes to the front (keepWindowOnAppSwitch);
// should it be closed anyway, Home and tv/settings-key reload it hidden
// ({"hidden": true}): it then draws one transparent frame off screen, so its
// surface is already mapped when it is next shown.

#include "bluetooth.h"
#include "fonts.h"
#include "gfx.h"
#include "inputs.h"
#include "log.h"
#include "luna.h"
#include "panel.h"
#include "pill.h"
#include "shell_state.h"
#include "spring.h"
#include "tv.h"
#include "window.h"

#include <SDL_image.h>
#include <SDL_ttf.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include <sys/stat.h>

namespace {

// tv/settings-key touches this just before it reloads the app hidden (Home
// says so in the shared state instead). A relaunch that soon after is that
// reload reaching a copy still running, not a request to open.
const char *kPreloadMarker = "/tmp/lgtv-control.preload";
constexpr uint64_t kPreloadAge = 3000;
// Home publishes every frame, in front or not; older than this, it has
// stopped (crashed or closed), and its pill goes. (A screen capture holds up
// every app's frames for a second or two.)
constexpr uint64_t kHomeAlive = 3000;
// A request from Home this recent when the app starts is what started it.
constexpr uint64_t kRequestAge = 3000;
// A relaunch this soon after a request was handled is Home's launch for that
// same request (it launches when it thinks the app isn't running).
constexpr uint64_t kRequestRelaunch = 1500;
// Over Home, how often to look for a new wallpaper backdrop.
constexpr uint64_t kBackdropCheck = 250;
// The pill's focus while the panel is open: the home screen's springs.
constexpr float kFocusStiffness = 260, kFocusDamping = 26;

std::string assets_dir() {
    if (const char *env = std::getenv("CONTROL_ASSETS")) return env;
    return app::exe_dir() + "../assets";
}

bool preload_relaunch(const shell::HomeState &home, long long &consumed_marker, uint64_t &consumed_preload_ms) {
    struct stat st;
    if (stat(kPreloadMarker, &st) == 0) {
        long long mtime = st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        std::time_t wall = std::time(nullptr);
        if (mtime != consumed_marker && wall >= st.st_mtime && uint64_t(wall - st.st_mtime) * 1000 <= kPreloadAge) {
            consumed_marker = mtime;
            return true;
        }
    }
    uint64_t now = shell::now_ms();
    if (home.preload_ms && home.preload_ms != consumed_preload_ms && shell::since(now, home.preload_ms) <= kPreloadAge) {
        consumed_preload_ms = home.preload_ms;
        return true;
    }
    return false;
}

std::string lifecycle_event(json_object *reply) {
    std::string ev = get_string(reply, "event");
    if (ev.empty()) ev = get_string(reply, "message");
    return ev;
}

bool relaunch_is_hidden(json_object *reply) {
    json_object *params = nullptr;
    if (!json_object_object_get_ex(reply, "parameters", &params) &&
        !json_object_object_get_ex(reply, "params", &params)) {
        return false;
    }
    if (json_object_is_type(params, json_type_object)) return get_bool(params, "hidden");
    if (json_object_is_type(params, json_type_string)) {
        const char *s = json_object_get_string(params);
        return s && std::strstr(s, "\"hidden\":true") != nullptr;
    }
    return false;
}

// What a frame of the pill shows, to skip drawing the same one again.
struct PillFrame {
    float alpha = -1, focus[Pill::kButtons] = {};
    bool gear = false, glass = false;
    int minute = -1;
    unsigned backdrop = 0;  // Panel::backdrop_version(): a new wallpaper redraws the glass

    bool same(const PillFrame &o) const {
        auto near = [](float a, float b) { return std::abs(a - b) < 0.002f; };
        for (int i = 0; i < Pill::kButtons; i++) {
            if (!near(focus[i], o.focus[i])) return false;
        }
        return near(alpha, o.alpha) && gear == o.gear && glass == o.glass && minute == o.minute &&
               backdrop == o.backdrop;
    }
};

struct Region {
    int x = 0, y = 0, w = -1, h = -1;  // w -1: never set
    bool operator==(const Region &o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
};

}  // namespace

int main(int argc, char **argv) {
    // Launched by the app manager (argv[1] is its JSON), stderr is /dev/null.
    if (argc > 1 && argv[1][0] == '{' && std::freopen("/tmp/lgtv-control.log", "w", stderr)) {
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    }
    bool start_hidden = argc > 1 && std::strstr(argv[1], "\"hidden\":true");

    bool running = true;
    bool relaunched = false;
    Luna luna;
    if (!luna.connect(shell::kControlAppId)) {
        LOG("control: no Luna bus");
    } else {
        const char *reg_method =
            (argc > 1 && std::strstr(argv[1], "\"registerApp\"")) ? "registerApp" : "registerNativeApp";
        luna.subscribe(std::string("luna://com.webos.applicationManager/") + reg_method, R"({"subscribe":true})",
                       [&relaunched, &running, reg_method](json_object *reply) {
                           std::string ev = lifecycle_event(reply);
                           if (ev == "relaunch") {
                               if (relaunch_is_hidden(reply)) {
                                   LOG("control: relaunch with hidden:true, ignored");
                               } else {
                                   relaunched = true;
                               }
                           } else if (ev == "close") {
                               running = false;
                           } else if (!get_bool(reply, "returnValue", true)) {
                               LOG("control: %s: %s", reg_method, json_object_to_json_string(reply));
                           }
                       });
    }

    if (TTF_Init() != 0 || !(IMG_Init(IMG_INIT_PNG) & IMG_INIT_PNG)) {
        LOG("init: TTF/IMG init failed");
        return 1;
    }

    app::WindowOptions opts;
    opts.app_id = shell::kControlAppId;
    opts.title = "Control Center";
    opts.width = 1920;
    opts.height = 1080;
    opts.overlay = true;
    opts.alpha = true;
    opts.start_hidden = start_hidden;
    opts.keep_on_app_switch = true;
    opts.back_exit_keys = true;

    app::Window window;
    if (!window.create(opts)) {
        LOG("init: Window::create failed");
        return 1;
    }

    int w = 0, h = 0;
    window.drawable_size(&w, &h);

    Painter painter;
    if (!painter.init(w, h)) return 1;
    // The window is composited as premultiplied: colour blended by its alpha,
    // alpha accumulated.
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

    Tv tv(luna);
    Bluetooth bt(tv);
    Panel panel;
    if (!panel.init(assets_dir(), assets_dir() + "/icons", &tv, &bt)) return 1;
    tv.changed = [&panel](const std::string &id) { panel.setting_changed(id); };
    tv.error = [&panel](const std::string &message) {
        LOG("control: %s", message.c_str());
        panel.show_toast(message);
    };
    bt.changed = [&panel]() { panel.devices_changed(); };
    luna.subscribe("luna://com.webos.service.eim/getAllInputStatus", R"({"subscribe":true})",
                   [&panel](json_object *reply) {
                       std::vector<Input> inputs = inputs_from_status(reply);
                       if (!inputs.empty()) panel.set_inputs(inputs);
                   });

    // The pill, in Home's font so the layouts match.
    TTF_Font *pill_font = TTF_OpenFont(fonts::ui(assets_dir(), fonts::Weight::Semibold).c_str(), 28);
    if (!pill_font) {
        LOG("control: pill font: %s", TTF_GetError());
        return 1;
    }
    Pill pill;
    pill.init(pill_font);
    Rect pr = pill.rect();
    panel.set_anchor(pr.x + pr.w, pr.y + pr.h + 14);
    const Texture glyphs[Pill::kButtons] = {panel.icon("pill-inputs"), panel.icon("pill-control"),
                                            panel.icon("pill-settings")};

    shell::State shared;
    if (!shared.open()) LOG("control: no shared state; no pill over Home");
    shell::HomeState home = shared.home();
    shell::ControlState me = shared.control();  // its request count carries on
    me.pointer_button = -1;
    uint32_t handled_request = home.request_seq;
    uint64_t handled_at = 0, backdrop_checked = 0;
    // If this process itself was cold-started by a preload, consume that marker
    // so a real Settings key press right after isn't mistaken for the preload.
    long long consumed_marker = start_hidden ? shell::mtime_ns(kPreloadMarker) : 0;
    uint64_t consumed_preload_ms = start_hidden ? home.preload_ms : 0;
    shell::Foreground fg;
    fg.update();

    // While open, the pill's focus is the app's own: lit only while focus is
    // on the pill, not while it is in the panel or menu under it.
    Spring pill_focus[Pill::kButtons];
    int pill_button = Pill::kControl;
    bool over_home = false;   // opened over Home: its glass and its gear
    std::string opened_over;  // the foreground app when it opened

    auto home_alive = [&]() { return home.alive_ms && shell::since(shell::now_ms(), home.alive_ms) < kHomeAlive; };
    // Home in front and drawing: its pill is shown.
    auto home_front = [&]() { return fg.is_home() && home.front && home_alive(); };
    auto root_button = [&]() { return panel.root() == Panel::Root::kInputs ? Pill::kInputs : Pill::kControl; };
    auto ask_home = [&](shell::HomeRequest request, int arg = 0) {
        me.request = request;
        me.request_arg = int8_t(arg);
        me.request_seq++;
    };

    bool on_screen = !start_hidden;
    auto open = [&](Panel::Root root) {
        bool was_open = panel.is_open();
        if (!was_open) {
            over_home = fg.is_home();
            opened_over = over_home ? std::string(shell::kHomeAppId) : fg.id;
            // From where Home's pill focus was, so it doesn't jump.
            for (int i = 0; i < Pill::kButtons; i++) pill_focus[i].snap(home_front() ? home.pill_focus[i] : 0);
        }
        panel.open(root, over_home);
        pill_button = root_button();
        if (!on_screen) window.set_property("windowPosX", "0");
        window.set_property("needFocus", "true");
        on_screen = true;
    };
    // The remote goes back to the app at once; the panel fades out.
    auto close = [&](bool fade) {
        if (!panel.is_open()) return;
        window.set_property("needFocus", "false");
        // Focus on the pill stays where it is: Home moves its own there. So
        // does the button of the menu that was open, if Home's focus is in the
        // pill (it opened the other one from there).
        bool home_on_pill = *std::max_element(home.pill_focus, home.pill_focus + Pill::kButtons) > 0.5f;
        if (over_home && home_front() && (!panel.active() || home_on_pill)) {
            ask_home(shell::kFocusPill, panel.active() ? root_button() : pill_button);
        }
        panel.close(fade);
    };
    auto press_pill = [&](int button) {
        if (button == Pill::kSettings) {
            // Home Settings is Home's own sheet.
            close(true);
            ask_home(shell::kOpenHomeSettings);
            return;
        }
        Panel::Root root = button == Pill::kInputs ? Panel::Root::kInputs : Panel::Root::kSettings;
        if (panel.is_open() && panel.root() == root) close(true);
        else open(root);
    };
    auto open_requested = [&](uint8_t request) {
        if (request == shell::kOpenPanel) open(Panel::Root::kSettings);
        else if (request == shell::kOpenInputs) open(Panel::Root::kInputs);
    };
    panel.on_close = [&]() { close(true); };
    panel.on_leave_top = [&]() {
        panel.set_active(false);
        pill_button = root_button();
    };

    // Shown at start: Home's request that started it, or the Settings key.
    if (!start_hidden) {
        uint64_t now = shell::now_ms();
        bool requested = home.request != shell::kNoRequest && home.request_ms &&
                         shell::since(now, home.request_ms) < kRequestAge;
        if (requested) open_requested(home.request);
        else open(Panel::Root::kSettings);
        handled_at = now;
    }

    // A hidden start still draws one (empty) frame, off screen.
    bool premap = start_hidden;
    bool drew = true;
    bool was_panel_drawn = false;
    uint64_t last_focus_release_ms = 0;
    Region region;
    PillFrame last_pill;
    uint64_t last = app::monotonic_ns();
    while (running) {
        luna.pump();
        app::Event e;
        // Off screen: wake for events every 50 ms. Over Home with nothing
        // changing: every 8 ms, so pill fades stay locked in step with Home.
        bool got = drew || premap ? window.poll_event(e) : window.wait_event(e, on_screen ? 8 : 50);
        for (; got; got = window.poll_event(e)) {
            if (e.type == app::EventType::kQuit) {
                running = false;
                continue;
            }
            if (e.type == app::EventType::kFocusGained && !panel.is_open()) {
                // The compositor gives a new overlay the remote even when it asks
                // not to ("false" reads as true then); it lets go on a change.
                // Rate-limit so a transient focus event can never loop.
                uint64_t now_ms = shell::now_ms();
                if (!last_focus_release_ms || shell::since(now_ms, last_focus_release_ms) >= 500) {
                    last_focus_release_ms = now_ms;
                    window.set_property("needFocus", "true", false);
                    window.set_property("needFocus", "false", true);
                }
                continue;
            }
            if (e.type == app::EventType::kPointerLeave) {
                me.pointer_button = -1;
                continue;
            }
            bool pill_visible = panel.is_open() || (home_front() && home.pill_alpha > 0.5f);
            if (e.type == app::EventType::kPointerMove || e.type == app::EventType::kPointerUp) {
                int button = pill_visible ? pill.hit(e.x, e.y) : -1;
                if (e.type == app::EventType::kPointerUp) {
                    if (button >= 0) press_pill(button);
                    else if (panel.is_open()) {
                        panel.pointer_move(e.x, e.y);
                        panel.pointer_click();
                    }
                } else if (!panel.is_open()) {
                    // Over Home: Home moves its focus to the button.
                    if (button != me.pointer_button) {
                        me.pointer_button = int8_t(button);
                        if (button >= 0) me.pointer_seq++;
                    }
                } else if (button >= 0) {
                    panel.set_active(false);
                    pill_button = button;
                } else {
                    if (panel.rect().contains(e.x, e.y)) panel.set_active(true);
                    panel.pointer_move(e.x, e.y);
                }
                continue;
            }
            if (!panel.is_open()) continue;
            if (e.type == app::EventType::kExitKey) {
                close(true);
                continue;
            }
            if (e.type == app::EventType::kOptionsKey) {
                if (panel.active()) panel.options();
                continue;
            }
            if (e.type == app::EventType::kKeyDown || e.type == app::EventType::kKeyUp) {
                if (!panel.active()) {
                    // Focus on the pill: Left/Right along it, Down back to the panel.
                    if (e.type != app::EventType::kKeyDown) {
                        panel.key_up(e.key);
                        continue;
                    }
                    int buttons = pill.gear() ? Pill::kButtons : Pill::kSettings;
                    if (e.key == SDLK_LEFT || e.key == SDLK_RIGHT) {
                        int next = pill_button + (e.key == SDLK_RIGHT ? 1 : -1);
                        if (next >= 0 && next < buttons) pill_button = next;
                        else pill_focus[pill_button].v += (e.key == SDLK_RIGHT ? 4 : -4);  // bump at the ends
                    } else if (e.key == SDLK_DOWN) {
                        panel.set_active(true);
                    } else if (e.key == SDLK_RETURN && !e.repeat) {
                        press_pill(pill_button);
                    } else if ((e.key == SDLK_AC_BACK || e.key == SDLK_ESCAPE) && !e.repeat) {
                        close(true);
                    }
                    continue;
                }
                if (e.type == app::EventType::kKeyDown) panel.key_down(e.key, e.repeat);
                else panel.key_up(e.key);
            }
            if (e.type == app::EventType::kWheel && e.wheel_y) panel.wheel(e.wheel_y);
        }

        home = shared.home();
        uint64_t now = shell::now_ms();
        // Another app came to the front (the Home key, an input...). The panel
        // outlives the switch, but not over the new app: it goes at once, as
        // the compositor no longer draws it promptly.
        if (fg.update() && panel.is_open() && fg.id != opened_over) close(false);
        if (home.request_seq != handled_request) {
            handled_request = home.request_seq;
            handled_at = now;
            if (home.request_ms && shell::since(now, home.request_ms) < kRequestAge) open_requested(home.request);
        }
        me.alive_ms = now;
        shared.set_control(me);
        if (relaunched) {
            relaunched = false;
            // The Settings key launches the app: open it, or close it when it
            // is already open.
            if (preload_relaunch(home, consumed_marker, consumed_preload_ms)) LOG("control: relaunch from a preload, ignored");
            else if (handled_at && shell::since(now, handled_at) < kRequestRelaunch) LOG("control: relaunch for Home's request, ignored");
            else if (panel.is_open()) close(true);
            else open(Panel::Root::kSettings);
        }
        tv.update();
        bt.update();

        uint64_t counter = app::monotonic_ns();
        double elapsed = double(counter - last) / 1e9;
        last = counter;
        if (elapsed > 0.05 && panel.is_open() && drew) LOG("control: slow frame %.0f ms", elapsed * 1000);
        // First frame after idle steps by one 60 Hz frame instead of the sleep
        // gap; steady frames absorb minor Wayland callback jitter.
        float dt;
        if (!drew) dt = 1.f / 60.f;
        else if (elapsed >= 0.011 && elapsed <= 0.022) dt = 1.f / 60.f;
        else dt = float(std::min(elapsed, 0.05));
        panel.update(dt);
        bool pill_animating = false;
        for (int i = 0; i < Pill::kButtons; i++) {
            pill_focus[i].target = !panel.active() && pill_button == i ? 1 : 0;
            if (pill_focus[i].step(dt, kFocusStiffness, kFocusDamping)) pill_animating = true;
        }

        // Where the window is and what it takes. Over Home the pill is always
        // there (faded out in the grid); elsewhere only while the panel is.
        bool pill_over_home = home_front();
        bool want_on_screen = !panel.faded_out() || pill_over_home;
        pill.set_gear(pill_over_home);
        if (!pill.gear()) pill_button = std::min<int>(pill_button, Pill::kControl);
        pill.refresh_clock();
        pr = pill.rect();
        Region want;
        if (panel.is_open()) want = {0, 0, w, h};
        else if (pill_over_home && home.pill_alpha > 0.5f) want = {int(pr.x), int(pr.y), int(pr.w), int(pr.h)};
        else want = {0, 0, 0, 0};
        if (!want_on_screen) want = {0, 0, 0, 0};

        // The pill as it should look now. While the panel is open over Home
        // it is the app's own; closing, it blends back into Home's.
        float k = panel.shown();
        PillFrame frame;
        frame.alpha = pill_over_home ? std::max(home.pill_alpha, k) : k;
        for (int i = 0; i < Pill::kButtons; i++) {
            float home_focus = pill_over_home ? home.pill_focus[i] : 0;
            frame.focus[i] = home_focus + (pill_focus[i].x - home_focus) * k;
        }
        frame.gear = pill.gear();
        if (fg.is_home() && now - backdrop_checked > kBackdropCheck) {
            panel.load_backdrop();
            backdrop_checked = now;
        }
        frame.glass = fg.is_home() && panel.backdrop().id;
        frame.backdrop = panel.backdrop_version();
        frame.minute = pill.minute();

        if (want_on_screen && !on_screen) {
            window.set_property("windowPosX", "0");
            on_screen = true;
            last_pill = PillFrame{};  // draw it
        }
        if (!(want == region)) {
            if (!window.set_input_region(want.x, want.y, want.w, want.h)) {
                LOG("control: can't set the input region");
            }
            region = want;
        }

        bool panel_drawn = !panel.faded_out();
        bool panel_changed = panel_drawn != was_panel_drawn || (panel_drawn && panel.needs_render());
        bool leaving = on_screen && !want_on_screen;
        drew = premap || leaving || panel_changed || (panel_drawn && pill_animating) ||
               (on_screen && !frame.same(last_pill));
        if (!drew) continue;
        was_panel_drawn = panel_drawn;
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        if (want_on_screen) {
            // The screen dims behind the panel; the pill stays above it, as
            // the bar the menus hang from.
            Rect screen{0, 0, float(w), float(h)};
            if (k > 0.01f) painter.fill(screen, 0, rgb(0x000000, 0.30f), rgb(0x000000, 0.30f), k);
            if (frame.glass) painter.set_backdrop(panel.backdrop());
            pill.draw(painter, frame.alpha, frame.focus, glyphs, frame.glass);
            if (panel_drawn) panel.render(painter);
        }
        window.swap();
        last_pill = frame;
        if (!want_on_screen && (on_screen || premap)) {
            // The empty frame is up: out of the way, so it costs the compositor nothing.
            window.set_property("windowPosX", "1920");
            on_screen = false;
            premap = false;
            drew = false;
        }
        premap = false;
    }

    window.destroy();
    IMG_Quit();
    TTF_Quit();
    return 0;
}
