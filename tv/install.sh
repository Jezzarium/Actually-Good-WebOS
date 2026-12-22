#!/bin/sh
# Install the home screen and the Control Center on a rooted TV (Homebrew Channel
# and its SSH server), from this machine: tv/install.sh
#
# Builds both apps (downloading Apple's SF Pro first if it isn't there yet;
# tools/get-sf-pro.sh), installs them, keeps Home resident, sends the Settings
# key to the Control Center and installs the boot scripts. Default-Home
# selection, boot persistence, idleApp fallback and LG Home preload management
# are handled by webosbrew Home Chooser (org.webosbrew.homechooser). Safe to run
# again, e.g. to update the apps. Removes the web Quick Settings (an earlier
# version) the Control Center replaces. Undo with tv/uninstall.sh.
#
#   --trim-preloads     (default) install tv/trim-preloads (stops LG preloading unused non-dock apps)
#   --no-trim-preloads  skip installing tv/trim-preloads
#   --no-build          install the .ipk files already in home/build and control/build
# Environment: LGTV_HOST, the ssh host of the TV (default lgtv, logged in as root).
set -e
cd "$(dirname "$0")/.."
HOST=${LGTV_HOST:-lgtv}
HOME_ID=com.lgtvtweaks.home
CONTROL_ID=com.lgtvtweaks.control
OLD_SETTINGS_ID=com.lgtvtweaks.settings  # the web Quick Settings
build=1 trim=1
for arg; do
    case "$arg" in
        --trim-preloads) trim=1 ;;
        --no-trim-preloads) trim= ;;
        --no-build) build= ;;
        *) echo "usage: $0 [--trim-preloads|--no-trim-preloads] [--no-build]" >&2; exit 2 ;;
    esac
done

tv() { ssh "$HOST" "$@"; }
# luna-send only prints over ssh when stdin is redirected.
luna() { tv "luna-send -n 1 '$1' '$2' </dev/null"; }
step() { echo "== $*"; }
# A shell function for the TV: kill a process and everything it started.
KILLTREE='killtree() { for c in $(pgrep -P "$1"); do killtree "$c"; done; kill "$1"; }'

if [ -n "$build" ]; then
    # SF Pro isn't in git (see tools/get-sf-pro.sh). Without it the apps build
    # with LG's own font, so a failed download only warns.
    if [ ! -f home/assets/fonts/SF-Pro-Display-Semibold.otf ] || [ ! -f control/assets/fonts/SF-Pro-Display-Regular.otf ]; then
        step "downloading SF Pro"
        tools/get-sf-pro.sh || echo "SF Pro not installed; the apps will use LG's font" >&2
    fi
    step building
    home/build.py
    control/build.py
fi
# The newest package of each app.
ipk() { ls -t "$1"/build/"$2"_*_all.ipk 2>/dev/null | head -1; }
for pkg in "$(ipk home $HOME_ID)" "$(ipk control $CONTROL_ID)"; do
    [ -f "$pkg" ] || { echo "no package in home/build or control/build; run without --no-build" >&2; exit 1; }
done

# A jail left empty by an earlier uninstall (see tv/uninstall.sh): clear it, so
# the jailer sets it up from scratch.
# Only empty folders go (rmdir), never files.
tv 'J=/var/palm/jail/com.lgtvtweaks.home
[ -d $J ] && [ ! -e $J/bin ] && ! grep -q " $J/" /proc/mounts && find $J -depth -type d -exec rmdir {} \; 2>/dev/null; true'

for app in "home $HOME_ID" "control $CONTROL_ID"; do
    set -- $app
    pkg=$(ipk "$1" "$2")
    step "installing $(basename "$pkg")"
    # Close any resident copy first so the updated binary runs after install.
    luna luna://com.webos.applicationManager/closeByAppId "{\"id\":\"$2\"}" >/dev/null || true
    # dev/install only starts the install; follow its status until it's done,
    # and keep the package until then.
    tv "P=/tmp/$2.ipk L=/tmp/$2.install.log
        cat > \$P || exit 1
        luna-send -i luna://com.webos.appInstallService/dev/install \
            '{\"id\":\"$2\",\"ipkUrl\":\"/tmp/$2.ipk\",\"subscribe\":true}' </dev/null >\$L 2>&1 &
        pid=\$! ok=
        for i in \$(seq 1 120); do
            grep -q '\"state\":\"installed\"' \$L && { ok=1; break; }
            grep -qE '\"state\":\"[^\"]*fail|\"returnValue\":false' \$L && break
            sleep 1
        done
        kill \$pid 2>/dev/null; rm -f \$P
        [ -n \"\$ok\" ] && { echo installed; rm -f \$L; } || { echo 'install failed:'; tail -2 \$L; exit 1; }" < "$pkg"
done

if tv "[ -d /media/developer/apps/usr/palm/applications/$OLD_SETTINGS_ID ]"; then
    step "removing the web Quick Settings"
    luna luna://com.webos.applicationManager/closeByAppId "{\"id\":\"$OLD_SETTINGS_ID\"}" >/dev/null || true
    luna luna://com.webos.appInstallService/dev/remove "{\"id\":\"$OLD_SETTINGS_ID\"}"
    echo
fi

step "boot scripts"
scripts="settings-key remote-pointer"
if [ -n "$trim" ]; then
    scripts="$scripts trim-preloads"
else
    tv "$KILLTREE
rm -f /var/lib/webosbrew/init.d/trim-preloads
[ -f /tmp/trim-preloads.pid ] && killtree \$(cat /tmp/trim-preloads.pid) 2>/dev/null
rm -f /tmp/trim-preloads.pid; true"
fi
# Remove legacy default-home script and profile override from older installs so
# they don't fight webosbrew Home Chooser.
tv "$KILLTREE
rm -f /var/lib/webosbrew/init.d/default-home
[ -f /tmp/default-home.pid ] && killtree \$(cat /tmp/default-home.pid) 2>/dev/null
rm -f /tmp/default-home.pid
if [ -f /var/webos-profile/override/lgtvtweaks_profile.json ]; then
    rm -f /var/webos-profile/override/lgtvtweaks_profile.json
    luna-send -n 1 luna://com.webos.service.systemprofile/debug/rescan '{}' </dev/null >/dev/null
fi
true"
tv 'mkdir -p /var/lib/webosbrew/init.d /var/lib/lgtv-tweaks && cat > /var/lib/lgtv-tweaks/settingskey.js' < tv/settingskey.js
# The app transitions, loaded into surface-manager by settings-key.
for f in transitions.js Transitions.qml; do
    tv "cat > /var/lib/lgtv-tweaks/$f" < "tv/$f"
done
for s in $scripts; do
    tv "cat > /var/lib/webosbrew/init.d/$s && chmod 755 /var/lib/webosbrew/init.d/$s" < "tv/$s"
done

step "keep Home resident"
for NAME in com.webos.applicationManager.keepAliveApps com.webos.memorymanager.HomeGroup com.webos.memorymanager.KeepOnLaunchEx; do
    cur=$(luna luna://com.webos.service.config/getConfigs "{\"configNames\":[\"$NAME\"]}")
    extra="$HOME_ID"
    [ "$NAME" != com.webos.applicationManager.keepAliveApps ] && extra="$HOME_ID $CONTROL_ID"
    new=$(printf '%s' "$cur" | python3 -I -c '
import json, sys
name, *wanted = sys.argv[1:]
data = json.load(sys.stdin)
apps = data.get("configs", {}).get(name)
if not isinstance(apps, list):
    sys.exit("unexpected getConfigs reply for " + name)
added = [a for a in wanted if a not in apps]
if added:
    print(json.dumps({"configs": {name: apps + added}}, separators=(",", ":")))
' "$NAME" $extra)
    if [ -n "$new" ]; then luna luna://com.webos.service.config/setConfigs "$new"; else echo "$NAME: already"; fi
done
# Extend LG's 24-hour instant-boot refresh timer to 30 days (720 h / 43200 min)
# and let bootd open our Home directly even after a fault/refresh reboot.
luna luna://com.webos.service.config/setConfigs '{"configs":{"com.webos.service.tvpower.instantBootRefreshPeriod":720}}' >/dev/null
luna luna://com.webos.service.qbd/setResetTime '{"timeMin":43200}' >/dev/null || true
luna luna://com.webos.service.aos/setResetTime '{"timeMin":43200}' >/dev/null || true
cur=$(luna luna://com.webos.service.config/getConfigs '{"configNames":["com.webos.service.tvpower.fullHomeBootingPowerOnReasons"]}')
new=$(printf '%s' "$cur" | python3 -I -c '
import json, sys
name = "com.webos.service.tvpower.fullHomeBootingPowerOnReasons"
reasons = json.load(sys.stdin).get("configs", {}).get(name)
if isinstance(reasons, list):
    added = [r for r in ("rebootByFault", "rebootByOnRegular", "rebootByARRegular") if r not in reasons]
    if added:
        print(json.dumps({"configs": {name: reasons + added}}, separators=(",", ":")))
')
[ -n "$new" ] && luna luna://com.webos.service.config/setConfigs "$new" >/dev/null
# Keep the user's dock apps warm across switches.
tv 'if [ -f /var/lib/lgtv-home/layout.json ]; then
    dock=$(awk "/\"order\"/ { in_order=1; next }
         in_order && /\]/ { exit }
         in_order && /\"/ { sub(/^[^\"]*\"/, \"\"); sub(/\".*$/, \"\"); n++; if (n <= 6) print }" /var/lib/lgtv-home/layout.json)
    rka=""
    for app in $dock; do
        case ",$rka," in
            *",\"$app\","*) ;;
            *) rka="${rka:+$rka,}\"$app\"" ;;
        esac
    done
    [ -n "$rka" ] && luna-send -n 1 luna://com.webos.service.config/setConfigs \
        "{\"configs\":{\"com.webos.applicationManager.restrictedKeepAliveApps\":[$rka]}}" </dev/null >/dev/null
fi'

# Drop existing key filter entries so settings-key re-inserts them and
# surface-manager reloads updated settingskey.js / transitions.js / Transitions.qml.
KF=com.webos.surfacemanager.keyFilters
kf_cur=$(luna luna://com.webos.service.config/getConfigs "{\"configNames\":[\"$KF\"]}")
kf_stripped=$(printf '%s' "$kf_cur" | python3 -I -c '
import json, sys
name = sys.argv[1]
items = json.load(sys.stdin).get("configs", {}).get(name)
if isinstance(items, list):
    kept = [e for e in items if e.get("handler") not in ("handleQuickSettingsKey", "handleTransitionKeys")]
    if len(kept) != len(items):
        print(json.dumps({"configs": {name: kept}}, separators=(",", ":")))
' "$KF")
[ -n "$kf_stripped" ] && luna luna://com.webos.service.config/setConfigs "$kf_stripped" >/dev/null

step "starting the boot scripts"
# Stop a copy already running (with its children: its luna-send subscription and
# the loop reading it), so an update takes effect.
for s in $scripts; do
    tv "$KILLTREE; [ -f /tmp/$s.pid ] && killtree \$(cat /tmp/$s.pid) 2>/dev/null; rm -f /tmp/$s.pid
        /var/lib/webosbrew/init.d/$s </dev/null >/dev/null 2>&1"
done
if ! tv "[ -d /media/developer/apps/usr/palm/applications/org.webosbrew.homechooser ]"; then
    echo
    echo "NOTE: Home Chooser (org.webosbrew.homechooser) is not installed on the TV."
    echo "      Install it from Homebrew Channel, open it once, and select 'Home'."
else
    hc_choice=$(tv 'cat /var/lib/webosbrew/homechooser/home 2>/dev/null || true')
    if [ "$hc_choice" != "$HOME_ID" ]; then
        echo
        echo "NOTE: Home Chooser is installed, but 'Home' is not selected yet."
        echo "      Open Home Chooser on the TV and select 'Home'."
    fi
fi
luna luna://com.webos.applicationManager/launch "{\"id\":\"$HOME_ID\"}"
echo
step done
