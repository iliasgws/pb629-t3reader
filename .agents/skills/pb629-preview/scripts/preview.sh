#!/usr/bin/env bash
# Start the PB629 emulator and web screen, take a fresh screenshot, and write a
# house-style HTML preview. Prints the HTML path, the screenshot and the live URL.
set -euo pipefail

DEV="$HOME/pocketbook-dev/pb629-dev"
ROOT="$HOME/pocketbook-dev/eink-emulator"
OUT="$HOME/pocketbook-dev/visuals"
HERE="$(cd "$(dirname "$0")" && pwd)"
PORT=8090

mkdir -p "$OUT"

# Emulator
if ! "$ROOT/.venv/bin/python" "$ROOT/scripts/eink-qmp.py" --machine pb629 status >/dev/null 2>&1; then
    "$DEV/scripts/emu-start.sh" >/dev/null 2>&1 || true
    sleep 14
fi

# Web screen
if ! curl -s -o /dev/null -m 2 "http://127.0.0.1:$PORT/"; then
    "$DEV/scripts/emu-web-start.sh" >/dev/null 2>&1 || true
    sleep 2
fi

STAMP="$(date +%Y-%m-%d-%H%M)"
PNG="$OUT/pb629-screen-$STAMP.png"
"$DEV/scripts/qmp.sh" screendump "$PNG" >/dev/null 2>&1 || true

IP="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{print $7; exit}')"
[ -n "$IP" ] || IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
[ -n "$IP" ] || IP="127.0.0.1"
LIVE="http://${IP}:${PORT}/"

HTML="$OUT/pb629-preview-$STAMP.html"
cp "$HERE/../assets/preview.html" "$HTML"

python3 - "$HTML" "$PNG" "$LIVE" "$IP" "$STAMP" <<'PY'
import base64, html, sys
page, png, live, ip, stamp = sys.argv[1:]
text = open(page).read()
with open(png, "rb") as f:
    shot = "data:image/png;base64," + base64.b64encode(f.read()).decode("ascii")
text = text.replace("{{SCREENSHOT}}", shot)
text = text.replace("{{LIVE}}", html.escape(live))
text = text.replace("{{IP}}", html.escape(ip))
text = text.replace("{{STAMP}}", html.escape(stamp))
open(page, "w").write(text)
PY

echo "HTML: $HTML"
echo "Screenshot: $PNG"
echo "Live: $LIVE"
