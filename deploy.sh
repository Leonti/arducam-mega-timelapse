#!/usr/bin/env bash
# Copies this repository to the home server and rebuilds and restarts the
# timelapse server there. See "Deploying" in README.md.
set -euo pipefail

HOST=${DEPLOY_HOST:-leonti@192.168.1.154}
# Relative to the remote home directory.
DIR=${DEPLOY_DIR:-arducam-mega-timelapse}

cd "$(dirname "$0")"

# What git tracks, plus the server's gitignored .env and secrets. Everything
# else gitignored stays here: build output (server/target, firmware/.pio),
# the firmware's credentials in firmware/data, and local photos. --delete
# removes files deleted here; excluded paths on the server are left alone.
rsync -a --delete \
	--include=/server/.env \
	--include=/server/secrets/ \
	--include='/server/secrets/**' \
	--exclude=/.git/ \
	--filter=':- .gitignore' \
	./ "$HOST:$DIR/"

# Install the systemd user unit that runs compose (it also brings the server
# up at boot) and restart it, which rebuilds and recreates the containers.
ssh "$HOST" "bash -s -- $(printf %q "$DIR")" <<'EOF'
set -euo pipefail
dir=$1
unit=timelapse-server.service

mkdir -p ~/.config/systemd/user
sed "s|^WorkingDirectory=.*|WorkingDirectory=%h/$dir/server|" \
	"$dir/server/deploy/$unit" >~/.config/systemd/user/"$unit"
systemctl --user daemon-reload
systemctl --user enable "$unit"
# Start this user's units at boot, not at their first login.
loginctl enable-linger

# Compose's output goes to the journal, so show it while the restart runs.
since=$(date '+%Y-%m-%d %H:%M:%S')
journalctl --user -u "$unit" --since "$since" -n all -f -o cat &
rc=0
systemctl --user restart "$unit" || rc=$?
sleep 1 # lets journalctl print the last lines
kill $!
[ "$rc" = 0 ] || exit "$rc"

cd "$dir/server" && docker compose ps
EOF
