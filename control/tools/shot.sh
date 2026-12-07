#!/bin/sh
# shot.sh out.png [keys...]: press remote keys on the TV, then capture the screen here.
set -e
[ $# -ge 1 ] || { echo "usage: $0 out.png [keys...]" >&2; exit 2; }
out=$1; shift
HOST=${LGTV_HOST:-lgtv}
cmds=
for k in "$@"; do
    cmds="$cmds luna-send -n 1 luna://com.webos.service.networkinput/sendSpecialKey '{\"key\":\"$k\"}' </dev/null >/dev/null; sleep 0.4;"
done
ssh "$HOST" "$cmds sleep 0.5; luna-send -n 1 luna://com.webos.surfacemanager/captureCompositorOutput '{\"output\":\"/tmp/cap.png\",\"format\":\"PNG\"}' </dev/null >/dev/null"
scp -q "$HOST:/tmp/cap.png" "$out"
