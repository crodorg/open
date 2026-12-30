#!/bin/sh
# viewers.sh — each small viewer opens a web file inside the sandbox, on a
# private Xvfb (never the real screen) and a private tmux server: the window
# shows within 5 s and the process lives 3 s. Real $HOME, so the viewers'
# own config goes through sandbox_binds[]. Needs Xvfb, xdotool, ffmpeg.
set -u
here=$(cd "$(dirname "$0")" && pwd)
OPEN=${OPEN:-$here/../open-test}
export OPEN_RULES=${OPEN_RULES:-$here/../rules}
t=$(mktemp -d)
D=$((70 + $(od -An -N1 -tu1 /dev/urandom) % 100))
while [ -e "/tmp/.X$D-lock" ] || [ -e "/tmp/.X11-unix/X$D" ]; do D=$((D + 1)); done
P=$((20000 + $(od -An -N2 -tu2 /dev/urandom) % 20000))
xvfb= srv=
L=viewers-$$
trap 'tmux -L $L kill-server 2>/dev/null; kill $srv $xvfb 2>/dev/null; rm -rf "$t"' EXIT INT TERM
pass=0 fail=0
check() {
	case $3 in
	$2) pass=$((pass + 1)) ;;
	*)  fail=$((fail + 1)); printf 'FAIL %s\n  want: %s\n  got:  %s\n' "$1" "$2" "$3" ;;
	esac
}
enc() { python3 -c 'import sys, urllib.parse; print("open:" + urllib.parse.quote(sys.argv[1], safe=""))' "$1"; }

mkdir -p "$t/www" "$t/bin" "$t/shim"
# the modeline must set nothing: with it, line 1 would start with a number
printf 'first line of the web text\nsecond\n# vim: set number:\n' > "$t/www/w.txt"
ffmpeg -loglevel error -f lavfi -i testsrc=size=160x120:rate=10 -t 5 -c:v libvpx "$t/www/v.webm"
ffmpeg -loglevel error -f lavfi -i testsrc=size=64x48 -frames:v 1 "$t/www/p.png"
ffmpeg -loglevel error -f lavfi -i testsrc=size=64x48 -frames:v 1 -f image2 -c:v png - |
	python3 -c '
import sys, zlib
png = sys.stdin.buffer.read()
# a one-page PDF that draws nothing: zathura only has to open it
body = b"%PDF-1.4\n1 0 obj<</Type/Catalog/Pages 2 0 R>>endobj\n2 0 obj<</Type/Pages/Kids[3 0 R]/Count 1>>endobj\n3 0 obj<</Type/Page/Parent 2 0 R/MediaBox[0 0 200 200]>>endobj\n"
xref = len(body)
body += b"xref\n0 4\n0000000000 65535 f \n" + b"".join(b"%010d 00000 n \n" % body.find(b"%d 0 obj" % i) for i in (1, 2, 3))
body += b"trailer<</Size 4/Root 1 0 R>>\nstartxref\n%d\n%%%%EOF\n" % xref
open(sys.argv[1], "wb").write(body)' "$t/www/d.pdf"
(cd "$t/www" && exec python3 -m http.server -b 127.0.0.1 "$P" >/dev/null 2>&1) & srv=$!
Xvfb ":$D" -screen 0 1024x768x24 -nolisten tcp >/dev/null 2>&1 & xvfb=$!
i=0
while [ ! -S "/tmp/.X11-unix/X$D" ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.5
kill -0 "$xvfb" 2>/dev/null || { echo "viewers.sh: Xvfb :$D did not start" >&2; exit 1; }
export DISPLAY=":$D" NOTIFY_CMD=true OPENER_TMPDIR="$t/tmp" OPEN_WEB_ALLOW=127.0.0.1/32
unset XAUTHORITY
# mpv: no sound out of a test; the wrapper must be visible inside the sandbox
printf '#!/bin/sh\nexec /usr/bin/mpv --ao=null "$@"\n' > "$t/bin/mpv"
chmod +x "$t/bin/mpv"
printf '#!/bin/sh\nexec %s -L %s "$@"\n' "$(command -v tmux)" "$L" > "$t/shim/tmux"
chmod +x "$t/shim/tmux"

alive() {   # alive PATTERN — a process whose argv holds PATTERN, 3 s on
	sleep 3
	pgrep -f -- "$1" >/dev/null && echo alive || echo dead
}
win() { timeout 5 xdotool search --sync --onlyvisible --class "$1" 2>/dev/null | head -n 1 | grep -q . && echo window || echo none; }

out=$("$OPEN" "$(enc "http://127.0.0.1:$P/d.pdf")" </dev/null 2>&1)
check zathura-open "" "$out"
check zathura-win  window "$(win zathura)"
check zathura-live alive "$(alive 'zathura /tmp/.*/d.pdf')"

out=$("$OPEN" "$(enc "http://127.0.0.1:$P/p.png")" </dev/null 2>&1)
check nsxiv-open "" "$out"
check nsxiv-win  window "$(win nsxiv)"
check nsxiv-live alive "$(alive 'nsxiv /tmp/.*/p.png')"

out=$(MEDIA_PLAYER=$t/bin/mpv OPENTEST_BIND=$t/bin "$OPEN" "$(enc "http://127.0.0.1:$P/v.webm")" </dev/null 2>&1)
check mpv-open "" "$out"
check mpv-win  window "$(win mpv)"
check mpv-live alive "$(alive 'mpv --ao=null --vo=x11 --hwdec=no /tmp/.*/v.webm')"

PATH=$t/shim:$PATH
tmux new-session -d -s main -x 100 -y 20
out=$(TEXT_EDITOR=nvim "$OPEN" "$(enc "http://127.0.0.1:$P/w.txt")" </dev/null 2>&1)
check nvim-open "" "$out"
sleep 2
wi=$(tmux list-windows -t =main -F '#{window_index} #{window_name}' | awk '$2 == "nvim:w.txt" { print $1 }')
check nvim-window "?*" "$wi"
check nvim-pane "first line of the web text*" "$(tmux capture-pane -p -t "=main:$wi" 2>&1)"
check nvim-live alive "$(alive 'nvim --clean --cmd set nomodeline -- /tmp/.*/w.txt')"

printf '%d passed, %d failed\n' "$pass" "$fail"
[ "$fail" -eq 0 ]
