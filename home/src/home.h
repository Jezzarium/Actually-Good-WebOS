#pragma once

// The home screen: wallpaper, a status pill (clock, Inputs, Control Center,
// settings) at the top right, a glass dock of favourite apps, and the grid of
// all other apps below it. Moving down into the grid scrolls the page up and
// blurs the wallpaper.
//
// The pill is drawn by the Control Center (control/), the overlay app that is
// on screen everywhere; Home lays it out, moves focus through it and publishes
// how it should look in the shared state (common/shell_state.h). Inputs and
// the Control Center open there.
//
// Long-pressing OK on a tile opens a menu to move or hide it. Moving picks the
// tile up (it wiggles) and the arrows carry it through the dock and grid.
// The gear button beside Inputs opens the settings sheet: wallpapers and the
// day/night appearance.

#include "apps.h"
#include "gfx.h"
#include "icons.h"
#include "layout.h"
#include "pill.h"
#include "shell_state.h"
#include "spring.h"
#include "wallpaper.h"

#include <SDL.h>

#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

class Home {
public:
    // assets: the folder holding wallpapers/.
    bool init(int w, int h, const char *font_path, const std::string &assets);
    // OK acts on release, so a long press can mean something else.
    void key_down(SDL_Keycode key, bool repeat);
    void key_up(SDL_Keycode key);
    // The Magic Remote pointer, in screen pixels.
    void pointer_move(float x, float y);
    void pointer_down();
    void pointer_up();
    void wheel(int steps);  // positive: up
    void pointer_hidden();  // LG hides the pointer after a while or on a key
    void focus_gained();    // the window has the remote again: back in front, or an overlay closed
    void focus_lost();      // another app or overlay took the remote: cancel any held press
    void options();         // Play/Pause: the focused tile's menu, like a long press
    void update(float dt);
    void render(Painter &p);
    bool needs_render() const { return needs_render_; }
    bool is_foreground() const { return foreground_home_; }
    bool has_urgent_timer() const { return tile_left_out_ || (holding_ && !held_long_); }
    void mark_dirty(int frames = 2) { dirty_ = std::max(dirty_, frames); }

    // All of LG's launch points; the layout decides order and what is hidden.
    void set_apps(const std::vector<App> &apps);
    // Launch and preload metadata from applicationManager/listApps.
    void set_app_meta(std::map<std::string, AppMeta> meta);
    // Currently running app ids from applicationManager/running.
    void set_running_apps(std::set<std::string> running);
    // Shown in the empty dock while there are no apps: why (empty: nothing).
    void set_status(const std::string &message);
    // Where the layout is saved (empty: nowhere yet); loads it and its
    // wallpaper. Call before the first frame.
    void set_layout_path(const std::string &path);
    // Loads every tile's icon before returning, for a complete first frame.
    void load_icons_now(int timeout_ms);

    // Apps, and the Control Center when it isn't running. params: JSON, or empty.
    // no_splash: skip LG's splash screen (Transitions.qml covers it).
    std::function<void(const std::string &app_id, const std::string &params, bool no_splash)> on_launch;
    // Silent background preload of an app using a verified safe preload mode.
    std::function<void(const std::string &app_id, const std::string &preload_mode)> on_preload;
    // Ask main.cpp to refresh the running app list from applicationManager/running.
    std::function<void()> on_refresh_running;
    // The tile of the app last opened from Home, as JSON (empty once it is
    // gone): where it sits and how it looks, for tv/Transitions.qml, which
    // zooms it to full screen as the app opens and shrinks the app back into
    // it on the way Home. Sent before the launch, and again whenever the tile
    // moves. main.cpp sets it as a property of Home's window.
    std::function<void(const std::string &json)> on_tile;
    // Home has drawn that tile again after leaving it out for the
    // transition: the card drawn over it can go. A new value each time.
    std::function<void(const std::string &count)> on_tile_back;

private:
    // Focus rows: kPill is the status pill (column 0 Inputs, 1 Control Center,
    // 2 settings), 0 the dock, 1.. the grid rows.
    static constexpr int kPill = -1;

    struct Tile {
        App app;
        Texture name;   // in-tile title
        Texture label;  // caption under the focused grid tile
        Texture icon;   // cached from icons_
        Color top{}, bottom{};
        bool cached = false;
        Spring focus;
        Spring lean_x, lean_y;  // -1..1, see kLean* in home.cpp
        Spring x, y;            // drawn position, sliding to its slot
    };

    // A glass list of rows with a sliding highlight: the tile menu and Home
    // Settings.
    struct Menu {
        struct Row {
            Texture label, detail;  // detail: dim text at the right, may be empty
            Texture thumb;          // a small picture left of the detail (not owned)
        };
        std::vector<Row> rows;
        Texture title;  // optional header
        int focus = 0;
        bool open = false;
        Spring anim, highlight;
        Rect rect{};  // where it was last drawn

        void show();
        void hide() { open = false, anim.target = 0; }
    };
    enum class MenuResult { kNone, kChosen, kClosed };

    // Tile order and focus.
    int dock_count() const;
    int row_count() const;        // dock + grid rows
    int row_length(int row) const;
    int tile_index(int row, int col) const;
    void index_to_slot(int index, int *row, int *col) const;
    Rect tile_rect(int row, int col) const;  // unscrolled
    // dx, dy: the direction pressed, for the lean (0, 0 when not from a key).
    // scroll: bring the focused row into view (not when the pointer moved it).
    void move_focus(int row, int col, int dx, int dy, bool scroll = true);
    void press(SDL_Keycode key);  // a key, or OK released before a long press
    void activate();              // OK on the focused item
    void long_press();            // held OK: the tile menu
    bool hit_tile(float x, float y, int *row, int *col) const;
    std::vector<float> scroll_stops() const;
    void rebuild_tiles();         // from apps_ and layout_

    // Edit mode.
    void move_key(SDL_Keycode key);
    void save_layout();

    // Menus.
    MenuResult menu_key(Menu &m, SDL_Keycode key);
    int menu_hit(const Menu &m, float x, float y) const;
    void menu_pointer(Menu &m, float x, float y);
    void draw_menu(Painter &p, Menu &m, float x, float y, float width);

    // Settings.
    void open_settings();
    void settings_key(SDL_Keycode key);
    void refresh_settings();  // row details from layout_
    std::vector<std::string> wallpaper_names() const;
    std::string wallpaper_path(const std::string &name) const;
    void load_wallpaper_image();  // from layout_
    bool night_now() const;

    void draw_tile(Painter &p, int index);
    void tile_colors(const Tile &t, Color *top, Color *bottom) const;
    // For on_tile: the launched app's tile, settled (where it is heading).
    std::string tile_json(int index);
    void publish_tile();
    // The launched app's tile isn't drawn while tv/Transitions.qml draws it,
    // zooming out of it or shrinking back into it.
    void hide_tile(uint64_t ms);
    void interrupt_tile_close();
    bool tile_hidden(int index) const;

    // The Control Center: what Home publishes for it and asks of it.
    void request(shell::Request r);
    void launch_app(const std::string &app_id);
    bool maybe_preload(const std::string &app_id, int min_mem_mb);
    void update_preloads(bool animating);
    void watch_control();  // its requests, its pointer over the pill, whether it runs
    void publish();
    bool front();          // whether Home is the app in front

    int w_ = 0, h_ = 0;
    std::string assets_;
    Wallpaper wallpaper_;
    Spring night_;  // 0 day .. 1 night (dims the wallpaper)
    TTF_Font *tile_font_ = nullptr, *label_font_ = nullptr, *pill_font_ = nullptr, *title_font_ = nullptr;
    std::vector<App> apps_;  // everything LG lists
    std::vector<Tile> tiles_;
    Icons icons_;
    Layout layout_;
    std::string layout_path_;

    int row_ = 0, col_ = 0, dock_col_ = 0;
    Spring scroll_, grid_;
    Pill pill_;
    Spring pill_focus_[Pill::kButtons];  // Inputs, Control Center, settings
    float time_ = 0;

    // OK (or the pointer button) held down, for long presses.
    bool holding_ = false, held_long_ = false, hold_pointer_ = false;
    uint64_t hold_start_ms_ = 0;

    bool pointer_ = false;  // the pointer is in use (until a key is pressed)
    float px_ = 0, py_ = 0;
    bool rehover_ = false;  // re-pick the tile under the pointer once a wheel scroll settles

    Texture status_;

    shell::State shared_;
    shell::HomeState published_;
    uint32_t control_seq_ = 0;          // the last request from the Control Center handled
    uint32_t control_pointer_seq_ = 0;  // its pointer's last move onto a pill button
    uint64_t preloaded_ms_ = 0;         // when Home last loaded it
    shell::Foreground fg_;              // the app in front, from /tmp/lgtv-control.foreground
    bool foreground_home_ = true;
    bool focused_ = true;               // false while another app or overlay (e.g. LG Settings) has focus
    uint64_t leaving_until_ = 0;        // an app was just launched: the pill goes before LG switches
    long long leaving_written_ = 0;

    std::string launched_;    // the app last opened from a tile
    int launches_ = 0;        // tiles opened, so each opening is new to the compositor
    std::string tile_sent_;   // what on_tile last sent
    bool tile_dirty_ = false;
    uint64_t tile_hidden_until_ = 0;
    bool tile_left_out_ = false;   // in the frame being drawn
    bool tile_closing_ = false;    // left out for the shrink back (not opening)
    bool tile_interrupted_ = false;  // user moved focus/scrolled during closing
    bool tile_back_ = false;       // the last frame drew it again: say so
    int tile_backs_ = 0;
    int dirty_ = 3;                // frames to render even when springs are settled
    bool needs_render_ = true;

    // Speculative background preloading.
    std::map<std::string, AppMeta> app_meta_;
    std::set<std::string> running_apps_;
    std::map<std::string, uint64_t> preloaded_at_ms_;
    uint64_t focus_settled_at_ms_ = 0;
    bool focus_preloaded_ = true;
    int dock_warm_index_ = 0;
    uint64_t next_dock_warm_ms_ = 0;

    Menu tile_menu_;  // Move, Hide
    Menu settings_;
    bool moving_ = false;
    Spring wiggle_;   // 0..1, how much the picked-up tile wiggles
};
