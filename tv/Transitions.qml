// tvOS-style app transitions, drawn inside surface-manager (LG's compositor).
// transitions.js (a key filter) loads this as a layer over the app in front
// and LG's splash, and under everything else: the Control Center, the volume,
// notifications and LG's popups stay on top.
//
// Opening: just before Home (com.lgtvtweaks.home) launches an app from a
// tile, it sets the window property lgtvLaunch on its surface: where the tile
// is and how it looks. The tile grows from there to full screen, holds like a
// splash until the app has drawn, then fades away to show it.
//
// Going Home: when the Home or Back key goes down in that app, its picture is
// captured on the GPU (LG hides the app at once when Home comes back, so it
// must be taken first). When Home comes back the picture shrinks into the
// tile and crossfades into it as it lands. Video is on a plane of its own that
// the capture can't see, and an app may also go without a key; then the tile
// itself shrinks from full screen instead.
//
// Apps not opened from a tile, and switches that don't involve Home, keep
// LG's cut.

import QtQuick 2.12

Item {
    id: root
    objectName: "lgtvTransitions"
    anchors.fill: parent
    // Above LG's views lowered to -1 below, under all the others (at 0).
    z: -0.5

    // transitions.js's loader. surface-manager destroys it when the key filter
    // list changes (and makes a new one, which replaces this layer) or no
    // longer has us in it: this layer then stops and gives LG's views back.
    // (It stays, empty, until surface-manager restarts: destroying it from
    // here, as the loader goes, never completes.)
    property QtObject owner
    onOwnerChanged: if (!owner) release()

    readonly property string homeId: "com.lgtvtweaks.home"
    // LG's app view and the views LG stacks just above it (the splash,
    // spinners...): they go under this layer, keeping their order.
    readonly property var below: [views.fullscreen, views.starfishHCAP, views.starfishFloating,
        views.starfishInfiniteLoadingSpinner, views.starfishSpinner, views.starfishBootPopup, views.starfishImageSplash]
    property bool released: false

    property Item home: null      // Home's surface
    property var tile: null       // its lgtvLaunch, parsed
    property var pendingTile      // lgtvLaunch updates deferred while card is animating
    property int launches: -1     // tile.n when last read: a new n is a new launch
    property string front: ""     // the last app to open that isn't Home
    property string opening: ""   // the app the tile is zooming into
    property bool expanded: false
    property bool drawn: false
    property double snapped: 0    // when the snapshot was taken (ms since the epoch); 0: none
    property string snappedApp: ""
    property bool useSnapshot: false
    property bool homeShotShown: false
    property bool homeShotCaptured: false

    // Motion as in Apple's interfaces: springs, set by a damping ratio and a
    // response (the period of the undamped spring, in seconds), as Apple
    // describes them ("Designing Fluid Interfaces", WWDC 2018).
    readonly property real openMoveDamping: 0.9
    readonly property real openMoveResponse: 0.4
    readonly property real openGrowDamping: 0.86
    readonly property real openGrowResponse: 0.3
    readonly property real closeMoveDamping: 0.8
    readonly property real closeMoveResponse: 0.42
    readonly property real closeGrowDamping: 0.86
    readonly property real closeGrowResponse: 0.3

    // Precomputed spring coefficients so per-frame updates avoid repeated math.
    property var spOpenGrow: null
    property var spOpenMove: null
    property var spCloseGrow: null
    property var spCloseMove: null

    function makeSpring(damping, response) {
        var w = 2 * Math.PI / response;
        var decay = damping * w;
        var wd = w * Math.sqrt(1 - damping * damping);
        return { decay: decay, wd: wd, ratio: decay / wd };
    }
    function evalSpring(time, s) {
        var e = Math.exp(-s.decay * time);
        var a = s.wd * time;
        return 1 - e * (Math.cos(a) + s.ratio * Math.sin(a));
    }
    // When it is within a few pixels of the target over the screen's width.
    function settleTime(damping, response) {
        var w = 2 * Math.PI / response;
        return Math.log(1 / (0.003 * Math.sqrt(1 - damping * damping))) / (damping * w);
    }

    // Seconds into the open or close spring.
    property real elapsed: 0
    property bool closing: false
    property real curT: 0
    property real curMove: 0

    Component.onCompleted: {
        spOpenGrow = makeSpring(openGrowDamping, openGrowResponse);
        spOpenMove = makeSpring(openMoveDamping, openMoveResponse);
        spCloseGrow = makeSpring(closeGrowDamping, closeGrowResponse);
        spCloseMove = makeSpring(closeMoveDamping, closeMoveResponse);
        for (var i = 0; i < below.length; i++) {
            if (below[i]) below[i].z = -1;
        }
        // Loaded (again) while an app is in front: Home is hidden, not gone.
        var item = views.fullscreen.currentItem;
        if (item && item.appId !== homeId) front = item.appId;
        var surface = compositor.surfaceForApplication ? compositor.surfaceForApplication(homeId) : null;
        if (surface) watchHome(surface);
    }
    Component.onDestruction: release()

    // Stops for good and puts LG's views back as they were. Before a new layer
    // replaces this one, and when it goes.
    function release() {
        if (released) return;
        released = true;
        reset();
        for (var i = 0; i < below.length; i++) {
            if (below[i]) below[i].z = 0;
        }
    }

    Connections {
        target: views.fullscreen
        enabled: !root.released
        onSurfaceOpened: root.surfaceOpened(surfaceItem)
    }
    Connections {
        target: root.home
        enabled: !root.released
        ignoreUnknownSignals: true
        onWindowPropertiesChanged: {
            root.readTile(true);
            root.tileBack();
        }
    }
    // Capture Home's tile-less frame exactly once when Home draws it after open().
    Connections {
        id: homeRedraws
        target: null
        ignoreUnknownSignals: true
        onRedraw: root.captureHome()
    }
    function captureHome() {
        if (!opening || homeShotCaptured) return;
        homeShotCaptured = true;
        homeRedraws.target = null;
        homeShotFallback.stop();
        homeShot.scheduleUpdate();
    }
    // The opening app's next frame: it has drawn.
    Connections {
        id: redraws
        target: null
        ignoreUnknownSignals: true
        onRedraw: root.appDrawn()
    }

    function watchHome(item) {
        if (home === item) return;
        // A new surface: Home started again and counts its launches from 0.
        home = item;
        launches = -1;
        readTile(false);
        tileBackSeen = item.windowProperties ? item.windowProperties.lgtvTileBack : undefined;
    }

    // Home draws the tile again (lgtvTileBack changed). Its frames reach the
    // screen several frames after it says so, so the card, landed on the
    // tile, keeps watching a pixel of the tile's slot in LG's app view, and
    // card and shadow vanish in the very frame Home's tile is there.
    property var tileBackSeen
    property bool watching: false
    function tileBack() {
        var value = home && home.windowProperties ? home.windowProperties.lgtvTileBack : undefined;
        if (value === tileBackSeen) return;
        tileBackSeen = value;
        if (!closing || !card.visible) return;
        if (String(value).indexOf("cut:") === 0) {
            // The user moved focus or scrolled while closing, and Home has
            // drawn the tile again: hand over immediately without jumping.
            appear.stop();
            landWait.stop();
            if (Math.abs(curT) < 0.08) {
                watching = true;
                cutTimer.restart();
            } else if (!land.running) {
                land.start();
            }
        } else {
            watching = true;
            landWait.restart();
        }
    }

    function readTile(launch) {
        var json = home && home.windowProperties ? home.windowProperties.lgtvLaunch : undefined;
        var parsed = null;
        try {
            parsed = json ? JSON.parse(json) : null;
        } catch (e) {
            console.warn("[lgtv-tweaks] transitions: bad lgtvLaunch: " + json);
        }
        var isNew = parsed && parsed.n !== launches;
        if (card.visible && !isNew) {
            pendingTile = parsed;
            return;
        }
        pendingTile = undefined;
        tile = parsed;
        if (!isNew) return;
        launches = parsed.n;
        if (launch && views.fullscreen.currentItem === home) open(parsed.id);
    }

    function surfaceOpened(item) {
        if (!item) return;
        if (item.appId === homeId) {
            watchHome(item);
            var from = front;
            front = "";
            reset();
            if (from && tile && from === tile.id) close(from);
            return;
        }
        front = item.appId;
        // LG is hiding Home now: show the captured Home frame behind the zoom
        // until the card fills the screen.
        homeRedraws.target = null;
        if (opening && card.visible && curT < 0.995) {
            captureHome();
            homeShotShown = true;
        }
        if (item.appId === opening) {
            redraws.target = item.surface;
            drawWait.restart();
        } else if (opening) {
            reveal();  // something else came up instead
        }
    }

    // The Home or Back key went down. If Home comes back next, it shrinks
    // this picture of the app.
    function leaving() {
        if (released) return;
        var item = views.fullscreen.currentItem;
        if (!item || !tile || item.appId !== tile.id) return;
        if (playingVideo(item)) {
            snapped = 0;
            snappedApp = "";
            snapshotExpire.stop();
            return;
        }
        snapshot.sourceItem = views.fullscreen;
        snapshot.scheduleUpdate();  // drawn into its texture with the next frame
        snapped = Date.now();
        snappedApp = item.appId;
        snapshotExpire.restart();
    }

    // Whether LG has a video window for the app: it is on its own plane, and
    // a snapshot would show a black hole there.
    function playingVideo(item) {
        for (var p = item.parent; p; p = p.parent) {
            if (p.foregroundVideoWindowMgr === undefined) continue;
            var videos = p.foregroundVideoWindowMgr.getForegroundVideoWindow();
            if (!videos) return false;
            for (var i = 0; i < videos.length; i++) {
                if (videos[i].appId === item.appId) return true;
            }
            return false;
        }
        return false;
    }

    // Mostly on screen: Home may have scrolled it away.
    function onScreen(r) {
        return r && r.x > -r.w / 2 && r.y > -r.h / 2 && r.x + r.w / 2 < width && r.y + r.h / 2 < height;
    }

    // Imperative per-frame update of card and shadow geometry/uniforms: avoids
    // 20+ cascading QML property bindings firing on surface-manager's main thread.
    function applyMotion() {
        var r = tile;
        if (!r) return;
        var t = closing ? 1 - evalSpring(elapsed, spCloseGrow) : evalSpring(elapsed, spOpenGrow);
        var mv = closing ? 1 - evalSpring(elapsed, spCloseMove) : evalSpring(elapsed, spOpenMove);
        curT = t;
        curMove = mv;

        var rw = root.width, rh = root.height;
        var cw = r.w + (rw - r.w) * t;
        var ch = r.h + (rh - r.h) * t;
        var cx = (r.x + r.w * 0.5) * (1 - mv) + (rw * 0.5) * mv - cw * 0.5;
        var cy = (r.y + r.h * 0.5) * (1 - mv) + (rh * 0.5) * mv - ch * 0.5;

        card.x = cx;
        card.y = cy;
        card.width = cw;
        card.height = ch;
        card.cardSize = Qt.size(cw, ch);

        var rad = r.r * Math.max(0, 1 - t);
        card.radius = rad;

        var iconScale = 1 + 1.5 * t;
        var iw = r.iw * iconScale;
        var ih = r.ih * iconScale;
        card.iconRect = Qt.rect((cw - iw) * 0.5, (ch - ih) * 0.5, iw, ih);
        card.iconRadius = r.ir * iconScale;

        var sm = useSnapshot ? Math.max(0, Math.min(1, (t - 0.01) / 0.15)) : 0;
        card.snapMix = sm;
        if (sm > 0) {
            var cardAspect = cw / ch, screenAspect = rw / rh;
            card.snapScale = cardAspect < screenAspect
                             ? Qt.point(cardAspect / screenAspect, 1)
                             : Qt.point(1, screenAspect / cardAspect);
        }

        var shineAmt = r.shine ? r.shine * Math.max(0, 1 - t) : 0;
        card.shine = shineAmt > 0.001 ? Qt.vector3d(r.sx, r.sy, shineAmt) : Qt.vector3d(0, 0, 0);

        // Once the card fills the screen opaquely, stop drawing homeShot behind it.
        if (homeShotShown && cx <= 0.5 && cy <= 0.5 && cw >= rw - 1 && ch >= rh - 1 && rad <= 0.5) {
            homeShotShown = false;
        }

        // Shadow matches Home's focused tile at rest (t = 0) and fades smoothly
        // as the card lifts toward full screen, avoiding 2M occluded shadow pixels.
        var str = r.shadow ? 0.55 * r.shadow * Math.max(0, 1 - t * 1.5) : 0;
        shadow.strength = str;
        if (str > 0.005) {
            var b = shadow.blur;
            shadow.x = cx - b;
            shadow.y = cy + 16 * r.shadow - b;
            shadow.width = cw + 2 * b;
            shadow.height = ch + 2 * b;
            shadow.shapeSize = Qt.size(cw, ch);
        }
    }

    function open(appId) {
        reset();
        if (!onScreen(tile)) return;
        opening = appId;
        // Prepare off-screen 1x1 ShaderEffectSource (live: false) and capture
        // Home exactly once when its tile-less frame arrives on homeRedraws.
        homeShotShown = false;
        homeShotCaptured = false;
        homeShot.sourceItem = views.fullscreen;
        homeShot.visible = true;
        if (home && home.surface) homeRedraws.target = home.surface;
        homeShotFallback.restart();
        closing = false;
        elapsed = 0;
        lastClock = 0;
        applyMotion();
        card.opacity = 1;
        card.visible = true;
        expand.start();
        openTimeout.restart();
        watchdog.restart();
    }

    function appDrawn() {
        redraws.target = null;
        drawWait.stop();
        drawn = true;
        if (expanded) reveal();
    }

    function reveal() {
        if (!card.visible || fade.running) return;
        opening = "";
        homeShotShown = false;
        homeShotCaptured = false;
        homeShot.visible = false;
        homeRedraws.target = null;
        expand.stop();
        openTimeout.stop();
        drawWait.stop();
        redraws.target = null;
        fade.start();
    }

    function close(appId) {
        useSnapshot = snappedApp === appId && Date.now() - snapped < 1500;
        snapped = 0;
        snappedApp = "";
        snapshotExpire.stop();
        if (!onScreen(tile)) {
            reset();
            return;
        }
        closing = true;
        elapsed = 0;
        lastClock = 0;
        applyMotion();
        card.visible = true;
        // The tile's art, unlike the picture, isn't what was on screen: it
        // fades in as it starts to shrink.
        card.opacity = useSnapshot ? 1 : 0;
        if (!useSnapshot) appear.start();
        shrink.start();
        watchdog.restart();
    }

    function reset() {
        opening = "";
        expanded = drawn = false;
        expand.stop();
        fade.stop();
        shrink.stop();
        appear.stop();
        landWait.stop();
        cutTimer.stop();
        land.stop();
        openTimeout.stop();
        watchdog.stop();
        drawWait.stop();
        redraws.target = null;
        homeRedraws.target = null;
        homeShotFallback.stop();
        card.visible = false;
        watching = false;
        homeShotShown = false;
        homeShotCaptured = false;
        homeShot.visible = false;
        useSnapshot = false;
        if (pendingTile !== undefined) {
            tile = pendingTile;
            pendingTile = undefined;
        }
        letGo.restart();
    }

    // Releases an unused snapshot taken on Back/OK inside an app once it expires.
    Timer {
        id: snapshotExpire
        interval: 1600
        onTriggered: {
            root.snapped = 0;
            root.snappedApp = "";
            if (!card.visible) snapshot.sourceItem = null;
        }
    }

    // Lets go of LG's app view once the snapshots are no longer shown, a few
    // frames later.
    Timer {
        id: letGo
        interval: 300
        onTriggered: {
            if (!homeShot.visible) homeShot.sourceItem = null;
            // Unless a snapshot is waiting for Home.
            if (!root.snapped && !card.visible) snapshot.sourceItem = null;
        }
    }

    // The springs run on their own clock: elapsed goes up steadily, t follows
    // the curve.
    readonly property real openSettle: Math.max(settleTime(openMoveDamping, openMoveResponse),
                                                settleTime(openGrowDamping, openGrowResponse))
    readonly property real closeSettle: Math.max(settleTime(closeMoveDamping, closeMoveResponse),
                                                 settleTime(closeGrowDamping, closeGrowResponse))
    // A clock drives elapsed, but elapsed goes on at most a frame and a bit
    // per frame drawn: when LG holds the compositor up switching apps, the
    // card waits instead of jumping.
    property real clock: 0
    property real lastClock: 0
    onClockChanged: {
        var dt = clock - lastClock;
        lastClock = clock;
        if (dt <= 0) return;
        var settle = closing ? closeSettle : openSettle;
        elapsed = Math.min(settle, elapsed + Math.min(dt, 0.025));
        applyMotion();
        if (elapsed < settle) return;
        if (expand.running) {
            expand.stop();
            expanded = true;
            homeShotShown = false;
            homeShot.visible = false;
            homeRedraws.target = null;
            if (drawn) reveal();
        } else if (shrink.running) {
            shrink.stop();
            // Home draws the tile again soon and says so (tileBack()); the
            // card goes in that frame. Without word from it, it fades.
            if (!land.running && !cutTimer.running) landWait.start();
        }
    }
    NumberAnimation {
        id: expand
        target: root
        property: "clock"
        from: 0
        to: 60
        duration: 60000
    }
    NumberAnimation {
        id: fade
        target: card
        property: "opacity"
        to: 0
        duration: 250
        easing.type: Easing.InOutQuad
        onFinished: root.reset()
    }
    NumberAnimation {
        id: shrink
        target: root
        property: "clock"
        from: 0
        to: 60
        duration: 60000
    }
    Timer {
        id: landWait
        interval: 400
        // No word from Home, or its tile never seen: fade.
        onTriggered: land.start()
    }
    // Ends an interrupted close right after Home's tile frame lands, before
    // scrolling moves the tile away from the probe pixel.
    Timer {
        id: cutTimer
        interval: 65
        onTriggered: root.reset()
    }
    NumberAnimation {
        id: appear
        target: card
        property: "opacity"
        to: 1
        duration: 150
        easing.type: Easing.OutQuad
    }
    // On the tile, which looks the same underneath.
    NumberAnimation {
        id: land
        target: card
        property: "opacity"
        to: 0
        duration: 150
        easing.type: Easing.InOutQuad
        onFinished: root.reset()
    }
    // After its surface opens, the app's first new frame, or this long.
    Timer {
        id: drawWait
        interval: 100
        onTriggered: root.appDrawn()
    }
    // An app slow to open (or that never does) is shown, or Home, by then.
    Timer {
        id: openTimeout
        interval: 4000
        onTriggered: root.reveal()
    }
    // Ensures Home is captured before LG hides it even if Home's tile-less
    // frame committed just before lgtvLaunch arrived.
    Timer {
        id: homeShotFallback
        interval: 30
        onTriggered: root.captureHome()
    }
    // Whatever happens, the layer never stays on screen.
    Timer {
        id: watchdog
        interval: 5000
        onTriggered: root.reset()
    }

    // Both snapshots are of LG's app view (views.fullscreen), not of the
    // app's or Home's surface. Home keeps its framebuffer alpha at 1, so no
    // black backing rectangle is needed. While Home is still on screen it sits
    // 1x1 off-screen so scheduleUpdate() runs without overdrawing Home; once
    // LG hides Home it expands to full screen behind the card.
    ShaderEffectSource {
        id: homeShot
        x: root.homeShotShown ? 0 : -1
        y: 0
        width: root.homeShotShown ? root.width : 1
        height: root.homeShotShown ? root.height : 1
        visible: false
        live: false
    }

    // The app's picture, drawn by the card. Must be in the scene (1x1 just off
    // screen) so scheduleUpdate() captures on the next frame; mipmap: false
    // avoids a 1920x1080 mipmap generation stall on Home/Back key presses.
    ShaderEffectSource {
        id: snapshot
        x: -1
        width: 1
        height: 1
        live: false
        mipmap: false
    }

    Image {
        id: icon
        visible: false
        asynchronous: true
        mipmap: true
        source: root.tile && root.tile.icon ? "file://" + root.tile.icon : ""
    }

    // A few pixels of LG's app view at the tile's left edge, half way down
    // (clear of the corners, the icon and most of the highlight): there,
    // Home's tile is plain tile colour.
    ShaderEffectSource {
        id: probe
        x: -1
        width: 1
        height: 1
        live: true
        sourceItem: root.watching ? views.fullscreen : null
        sourceRect: root.tile ? Qt.rect(Math.round(root.tile.x + 12), Math.round(root.tile.y + root.tile.h / 2) - 1, 2, 2)
                              : Qt.rect(0, 0, 2, 2)
        textureSize: Qt.size(2, 2)
    }
    // What Home's tile has there.
    readonly property color probeColor: root.tile ? Qt.tint(root.tile.top, "#80" + root.tile.bottom.substr(1)) : "black"

    // The focused tile's shadow, as Home draws it (common/gfx.cpp), under the
    // card while it is small: there as the card lands, as Home draws its own.
    ShaderEffect {
        id: shadow
        readonly property real blur: 30
        visible: card.visible && strength > 0.005
        opacity: card.opacity

        property size shapeSize: Qt.size(0, 0)
        // Home keeps the unfocused tile's radius for the shadow.
        property real radius: root.tile ? root.tile.r / (1 + 0.1 * root.tile.shadow) : 0
        property real spread: blur
        property real strength: 0
        property variant probeTexture: probe
        property color probeColor: root.probeColor
        property real watching: root.watching ? 1 : 0

        fragmentShader: "
            varying highp vec2 qt_TexCoord0;
            uniform mediump float qt_Opacity;
            uniform highp vec2 shapeSize;
            uniform highp float radius;
            uniform highp float spread;
            uniform mediump float strength;
            uniform sampler2D probeTexture;
            uniform mediump vec4 probeColor;
            uniform mediump float watching;

            void main() {
                if (watching > 0.5 && all(lessThan(abs(texture2D(probeTexture, vec2(0.5)).rgb - probeColor.rgb), vec3(0.06)))) {
                    gl_FragColor = vec4(0.0);
                    return;
                }
                highp vec2 p = qt_TexCoord0 * (shapeSize + vec2(2.0 * spread)) - vec2(spread) - shapeSize * 0.5;
                highp vec2 q = abs(p) - shapeSize * 0.5 + vec2(radius);
                highp float d = min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - radius;
                mediump float a = 1.0 - smoothstep(-spread, spread, d);
                gl_FragColor = vec4(0.0, 0.0, 0.0, a * a * strength) * qt_Opacity;
            }"
    }

    // The tile (its colours and icon, rounded), or the app's picture, at any
    // size between the tile and the screen.
    ShaderEffect {
        id: card
        visible: false
        blending: radius > 0.5 || opacity < 0.999 || root.watching

        property size cardSize: Qt.size(root.width, root.height)
        property real radius: 0
        property color topColor: root.tile ? root.tile.top : "black"
        property color bottomColor: root.tile ? root.tile.bottom : "black"
        property variant iconTexture: icon
        property rect iconRect: Qt.rect(0, 0, 0, 0)
        property real iconRadius: 0
        property real iconShown: icon.status === Image.Ready && root.tile && root.tile.iw > 0 ? 1 : 0
        property variant snapTexture: snapshot
        property point snapScale: Qt.point(1, 1)
        property variant probeTexture: probe
        property color probeColor: root.probeColor
        property real watching: root.watching ? 1 : 0
        property vector3d shine: Qt.vector3d(0, 0, 0)
        property real snapMix: 0

        Behavior on iconShown { NumberAnimation { duration: 150 } }

        fragmentShader: "
            varying highp vec2 qt_TexCoord0;
            uniform mediump float qt_Opacity;
            uniform highp vec2 cardSize;
            uniform highp float radius;
            uniform mediump vec4 topColor;
            uniform mediump vec4 bottomColor;
            uniform sampler2D iconTexture;
            uniform highp vec4 iconRect;
            uniform highp float iconRadius;
            uniform mediump float iconShown;
            uniform sampler2D snapTexture;
            uniform highp vec2 snapScale;
            uniform mediump float snapMix;
            uniform highp vec3 shine;
            uniform sampler2D probeTexture;
            uniform mediump vec4 probeColor;
            uniform mediump float watching;

            highp float box(highp vec2 p, highp vec2 halfSize, highp float r) {
                highp vec2 q = abs(p) - halfSize + vec2(r);
                return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
            }

            void main() {
                if (watching > 0.5 && all(lessThan(abs(texture2D(probeTexture, vec2(0.5)).rgb - probeColor.rgb), vec3(0.06)))) {
                    gl_FragColor = vec4(0.0);
                    return;
                }
                highp vec2 p = qt_TexCoord0 * cardSize;
                mediump float inside = radius > 0.5
                    ? clamp(0.5 - box(p - cardSize * 0.5, cardSize * 0.5, radius), 0.0, 1.0)
                    : 1.0;

                // Fast path while shrinking the full-screen snapshot: skip tile gradient,
                // icon SDF/texture and shine exp() until crossfade starts.
                if (snapMix >= 0.999) {
                    mediump vec4 s = vec4(texture2D(snapTexture, 0.5 + (qt_TexCoord0 - 0.5) * snapScale).rgb, 1.0);
                    gl_FragColor = s * inside * qt_Opacity;
                    return;
                }

                mediump vec4 c = mix(topColor, bottomColor, qt_TexCoord0.y);
                if (iconShown > 0.0 && iconRect.z > 0.0 && iconRect.w > 0.0) {
                    highp vec2 ip = (p - iconRect.xy) / iconRect.zw;
                    if (ip.x >= 0.0 && ip.y >= 0.0 && ip.x <= 1.0 && ip.y <= 1.0) {
                        mediump float a = clamp(0.5 - box(p - iconRect.xy - iconRect.zw * 0.5, iconRect.zw * 0.5, iconRadius), 0.0, 1.0);
                        mediump vec4 i = texture2D(iconTexture, ip) * a * iconShown;
                        c = i + c * (1.0 - i.a);
                    }
                }
                if (shine.z > 0.001) {
                    highp vec2 sp = (qt_TexCoord0 - shine.xy) * vec2(1.0, cardSize.y / cardSize.x * 1.6);
                    mediump float glow = exp(-dot(sp, sp) * 4.0) * shine.z;
                    c = vec4(mix(c.rgb, vec3(1.0), glow), c.a);
                }
                if (snapMix > 0.0) {
                    mediump vec4 s = vec4(texture2D(snapTexture, 0.5 + (qt_TexCoord0 - 0.5) * snapScale).rgb, 1.0);
                    c = mix(c, s, snapMix);
                }
                gl_FragColor = c * inside * qt_Opacity;
            }"
    }
}
