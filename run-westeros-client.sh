#!/usr/bin/env bash
# Run a Wayland client against a running Westeros compositor.
#
# Runs whatever executable you pass -- resolved exactly as a shell would: a path
# (absolute or relative) is used as-is; a bare name is looked up on $PATH. No
# source-tree layout or install location is assumed.
#
#   ./run-westeros-client.sh ./build/examples/simple-shell-egl/simple_shell_egl
#   ./run-westeros-client.sh /abs/path/to/client --foo
#   ./run-westeros-client.sh weston-terminal            # a command on $PATH
#   WESTEROS_DISPLAY=westeros-1 ./run-westeros-client.sh some-client
#
# Start the compositor first (e.g. run-westeros-desktop.sh or run-westeros.sh).
# Env overrides: WESTEROS_DISPLAY (socket name, default westeros-0),
# WESTEROS_WAIT (seconds to wait for the socket, default 5).
set -u

die() { printf '%s\n' "$*" >&2; exit 1; }

[ $# -ge 1 ] || die "usage: $(basename "$0") <executable|path> [args...]"
CLIENT="$1"; shift

# Resolve like the shell: a path resolves to itself if executable; a bare name
# is looked up on $PATH. (A name in the current directory must be given as
# ./name, exactly as any shell requires.)
if resolved="$(command -v -- "$CLIENT" 2>/dev/null)" && [ -x "$resolved" ]; then
  CLIENT="$resolved"
else
  die "not an executable, and not a command on \$PATH: $CLIENT"
fi

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
SOCK="${WESTEROS_DISPLAY:-westeros-0}"

# Wait briefly for the compositor socket (it may still be coming up).
limit="${WESTEROS_WAIT:-5}"
waited=0
while [ ! -S "$XDG_RUNTIME_DIR/$SOCK" ]; do
  awk "BEGIN{exit !($waited >= $limit)}" \
    && die "compositor socket '$SOCK' not found in $XDG_RUNTIME_DIR; start Westeros first"
  sleep 0.1
  waited="$(awk "BEGIN{print $waited + 0.1}")"
done

echo "running $CLIENT on WAYLAND_DISPLAY=$SOCK"

# A Westeros client is an ordinary Wayland client: never LD_PRELOAD the backend
# into it (that is only for the compositor process).
exec env WAYLAND_DISPLAY="$SOCK" LD_PRELOAD= "$CLIENT" "$@"
