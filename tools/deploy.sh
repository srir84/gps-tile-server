#!/bin/bash
# deploy.sh: the local service on this Mac (TESTING.md §12.6): a launchd user agent that runs
# `gpstiles serve` on the .gpt/.gpt2 files in datasets.conf. Usage: tools/deploy.sh deploy|rollback|undeploy|status|smoke
#   deploy    check datasets.conf, smoke-test the new program on its own (pre-flight), then copy it to
#             releases/<commit>-<time>, switch `current`, restart, smoke-test the service; anything red or
#             an interruption before the smoke test passes puts back what was there and exits 1
#   rollback  switch `current` and `previous`, restart, smoke test
#   undeploy  stop the service and remove its launchd file and start script (releases and logs are kept)
#   status    the service, its pid, the release, whether it answers
# Settings (tests change them; the defaults are the real service):
#   GPSTILES_HOME     install folder                         (~/.local/gpstiles)
#   GPSTILES_LABEL    launchd label                          (local.gpstiles.serve)
#   GPSTILES_PORT     port on 127.0.0.1                      (8080)
#   GPSTILES_AGENTS   folder for the launchd file            (~/Library/LaunchAgents)
#   GPSTILES_BINARY   program to install                     (build/gpstiles)
#   GPSTILES_RELEASE  release name                           (commit[-dirty]-YYYYmmddHHMMSS)
#   GPSTILES_THROTTLE seconds before launchd restarts it     (10)
set -u
cd "$(dirname "$0")/.." || exit 1

HOME_DIR=${GPSTILES_HOME:-$HOME/.local/gpstiles}
LABEL=${GPSTILES_LABEL:-local.gpstiles.serve}
PORT=${GPSTILES_PORT:-8080}
AGENTS=${GPSTILES_AGENTS:-$HOME/Library/LaunchAgents}
BINARY=${GPSTILES_BINARY:-build/gpstiles}
THROTTLE=${GPSTILES_THROTTLE:-10}
PLIST=$AGENTS/$LABEL.plist
DOMAIN=gui/$(id -u)
LOG=$HOME_DIR/logs/serve.log
# Bounded, direct requests: a server that never answers can't hang a deploy, and a proxy in the shell
# can't stand in for 127.0.0.1.
CURL=(curl -s --noproxy '*' --connect-timeout 2 --max-time 10)

say() {
    echo "deploy: $*"
}

die() {
    echo "deploy: $*" >&2
    exit 1
}

# The paths go into a start script and a launchd file: plain characters only.
for path in "$HOME_DIR" "$AGENTS"; do
    case $path in
    /*) ;;
    *) die "$path must be an absolute path" ;;
    esac
    case $path in
    *[!A-Za-z0-9._/\ -]*) die "unsafe characters in $path (allowed: letters, digits, space . _ - /)" ;;
    esac
done
case $PORT$THROTTLE in
'' | *[!0-9]*) die "bad port '$PORT' or throttle '$THROTTLE'" ;;
esac
[ "${#PORT}" -le 5 ] && [ "$PORT" -ge 1 ] && [ "$PORT" -le 65535 ] || die "bad port '$PORT' (1 to 65535)"
[ "${#THROTTLE}" -le 4 ] && [ "$THROTTLE" -ge 1 ] && [ "$THROTTLE" -le 3600 ] || die "bad throttle '$THROTTLE' (1 to 3600)"
case $LABEL in
'' | *[!A-Za-z0-9._-]*) die "bad label '$LABEL'" ;;
esac

loaded() {
    launchctl print "$DOMAIN/$LABEL" > /dev/null 2>&1
}

service_pid() {
    launchctl print "$DOMAIN/$LABEL" 2> /dev/null | awk '/^\tpid = / {print $3}'
}

# The pid listening on the port, if any.
listener_pid() {
    lsof -nP -iTCP:"$PORT" -sTCP:LISTEN -t 2> /dev/null | head -1
}

# The .gpt / .gpt2 files in datasets.conf (or a given config file), one path per line; blank lines and # comments are skipped.
datasets() {
    sed -e 's/#.*//' -e 's/[[:space:]]*$//' -e '/^$/d' "${1:-$HOME_DIR/datasets.conf}"
}

# datasets.conf must list at least one readable file, by absolute path (launchd starts the service in /).
check_datasets() {
    local conf=${1:-$HOME_DIR/datasets.conf}
    [ -f "$conf" ] || { say "no $conf: write one .gpt or .gpt2 path per line"; return 1; }
    local path n=0
    while IFS= read -r path; do
        case $path in
        /*) ;;
        *) say "datasets.conf: '$path' is not an absolute path"; return 1 ;;
        esac
        [ -f "$path" ] && [ -r "$path" ] || { say "datasets.conf: can't read '$path'"; return 1; }
        n=$((n + 1))
    done < <(datasets "$conf")
    [ $n -gt 0 ] || { say "datasets.conf lists no .gpt or .gpt2 files"; return 1; }
}

# Smoke test of the server at a URL (TESTING.md §12.6): every dataset listed, tile 0/0/0 of each a real PNG,
# a bad URL → 404. Every request is bounded.
# 0 if a release's program has the map page (step 6 on): the page, compiled in, names its script. A release
# from before (step 5b) has none, and a rollback to it must still pass the smoke test.
has_page() {
    LC_ALL=C grep -q 'src="/app.js"' "$1" 2> /dev/null
}

# Smoke-tests the server at a URL running a release's program (the page is checked if the program has it).
smoke_url() {
    local url=$1 program=$2 conf=${3:-$HOME_DIR/datasets.conf} page list path id size code tile=$HOME_DIR/logs/smoke-tile.png
    if has_page "$program"; then # the map page: HTML, with its Content-Security-Policy, naming its script
        page=$("${CURL[@]}" -f -D - "$url/") || { say "smoke: the map page (/) didn't answer"; return 1; }
        printf '%s' "$page" | grep -qi '^content-type: text/html' &&
            printf '%s' "$page" | grep -qi "^content-security-policy: default-src 'none'" &&
            printf '%s' "$page" | grep -q 'src="/app.js"' || { say "smoke: / is not the map page"; return 1; }
    fi
    list=$("${CURL[@]}" -f "$url/api/datasets") || { say "smoke: /api/datasets didn't answer"; return 1; }
    while IFS= read -r path; do
        id=$(basename "$path")
        case $id in
        *.gpt2) id=${id%.gpt2} ;;
        *.gpt) id=${id%.gpt} ;;
        esac
        printf '%s' "$list" | grep -q "\"id\":\"$id\"" || { say "smoke: $id is not listed"; return 1; }
        # The whole tile, then decoded: every chunk's CRC, IEND last, the image data inflated to 256 rows.
        rm -f "$tile"
        "${CURL[@]}" -f -o "$tile" "$url/tiles/$id/0/0/0.png" || { say "smoke: tile 0/0/0 of $id didn't download"; return 1; }
        python3 -I tools/png_check.py "$tile" 2> /dev/null || { say "smoke: tile 0/0/0 of $id is not a whole 256 x 256 PNG"; return 1; }
    done < <(datasets "$conf")
    code=$("${CURL[@]}" -o /dev/null -w '%{http_code}' "$url/no-such-page")
    [ "$code" = 404 ] || { say "smoke: a bad URL answered '$code', not 404"; return 1; }
}

# The service passes when its own process (launchd's pid) listens on the port, within 15 s, and
# answers the smoke test. Another program on the port can't stand in for it.
smoke_service() {
    local pid listener tries=0
    while :; do
        pid=$(service_pid)
        listener=$(listener_pid)
        [ -n "$pid" ] && [ "$pid" = "$listener" ] && break
        tries=$((tries + 1))
        if [ $tries -ge 75 ]; then
            say "smoke: the service (pid ${pid:-none}) isn't listening on port $PORT (listener: ${listener:-none})"
            return 1
        fi
        sleep 0.2
    done
    smoke_url "http://127.0.0.1:$PORT" "$HOME_DIR/current/gpstiles" || return 1
    say "smoke test green: $(has_page "$HOME_DIR/current/gpstiles" && echo "the map page" || echo "no map page (a release from before step 6)"),"\
        "$(datasets | wc -l | tr -d ' ') dataset(s) listed and drawn, bad URL → 404, pid $pid (http://127.0.0.1:$PORT/)"
}

# Stops a process: TERM, then KILL if it is still there after 5 s (a program may ignore TERM).
stop_process() {
    kill "$1" 2> /dev/null || return 0
    for _ in $(seq 25); do
        kill -0 "$1" 2> /dev/null || break
        sleep 0.2
    done
    kill -9 "$1" 2> /dev/null
    wait "$1" 2> /dev/null
}

# Runs a program on the datasets on a free port and smoke-tests it, before the service is touched.
preflight() {
    local binary=$1 conf=${2:-$HOME_DIR/datasets.conf} log=$HOME_DIR/logs/preflight.log files=() line port= pid status=1 why=
    while IFS= read -r line; do
        files+=("$line")
    done < <(datasets "$conf")
    "$binary" serve --host 127.0.0.1 --port 0 "${files[@]}" > "$log" 2>&1 &
    pid=$!
    preflight_pid=$pid # stopped by the exit trap if the deploy is interrupted
    # A minute: the first start of a new program can take many seconds while macOS looks at it, or on a busy machine.
    for _ in $(seq 300); do
        port=$(sed -n 's|^gpstiles serve: http://127.0.0.1:\([0-9]*\)/$|\1|p' "$log")
        [ -n "$port" ] && break
        kill -0 "$pid" 2> /dev/null || break
        sleep 0.2
    done
    [ -n "$port" ] || ! kill -0 "$pid" 2> /dev/null || why=" (after a minute it doesn't say yet where it listens)"
    if [ -n "$port" ] && smoke_url "http://127.0.0.1:$port" "$binary" "$conf"; then
        status=0
    fi
    stop_process "$pid"
    preflight_pid=
    [ $status = 0 ] || say "pre-flight: the new program fails on these datasets$why. Its output: $(tail -3 "$log" | tr '\n' ' ')"
    return $status
}

# Writes the start script and the launchd file. The script reads datasets.conf at every start, so a
# changed list only needs a restart.
write_service() {
    mkdir -p "$AGENTS" "$HOME_DIR/logs" || return 1
    {
        echo '#!/bin/bash'
        echo "# Started by launchd ($LABEL): serves every .gpt/.gpt2 in datasets.conf on 127.0.0.1:$PORT."
        echo 'set -u'
        printf 'home=%q\n' "$HOME_DIR"
        echo 'files=()'
        echo 'while IFS= read -r line; do'
        echo '    files+=("$line")'
        echo "done < <(sed -e 's/#.*//' -e 's/[[:space:]]*\$//' -e '/^\$/d' \"\$home/datasets.conf\")"
        echo "exec \"\$home/current/gpstiles\" serve --host 127.0.0.1 --port $PORT \"\${files[@]}\""
    } > "$HOME_DIR/serve.sh.new" && chmod +x "$HOME_DIR/serve.sh.new" && mv -f "$HOME_DIR/serve.sh.new" "$HOME_DIR/serve.sh" ||
        return 1
    # Interactive: somebody waits in the browser for what this service answers. Without it macOS gives the time to all other programs first: while they
    # kept every processor busy, the map's scripts came after 7 s instead of 0.14 s.
    cat > "$PLIST.new" <<EOF || return 1
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key><string>$LABEL</string>
    <key>ProgramArguments</key><array><string>$HOME_DIR/serve.sh</string></array>
    <key>RunAtLoad</key><true/>
    <key>KeepAlive</key><true/>
    <key>ProcessType</key><string>Interactive</string>
    <key>ThrottleInterval</key><integer>$THROTTLE</integer>
    <key>StandardOutPath</key><string>$LOG</string>
    <key>StandardErrorPath</key><string>$LOG</string>
</dict>
</plist>
EOF
    mv -f "$PLIST.new" "$PLIST"
}

# (Re)loads the service from its launchd file, so a changed file always takes effect.
# launchd sometimes refuses a bootstrap right after a bootout ("Bootstrap failed: 5: Input/output error" in 2
# of 3 real deploys of step 6; the cause wasn't found, and quick bootout-bootstrap runs by hand never failed).
# So: wait until the old job is gone, then try up to 5 times, a second apart; a job that loaded anyway counts.
restart() {
    if loaded; then
        launchctl bootout "$DOMAIN/$LABEL" 2> /dev/null || return 1
    fi
    for _ in $(seq 50); do
        loaded || break
        sleep 0.1
    done
    if loaded; then # still the old job: a job loaded below would look like the new one
        say "launchd still has the old job 5 s after stopping it"
        return 1
    fi
    for _ in 1 2 3 4 5; do
        launchctl bootstrap "$DOMAIN" "$PLIST" 2> "$HOME_DIR/logs/launchctl.log" && return 0
        loaded && return 0 # the old job was gone, so this is the new one
        sleep 1
    done
    say "launchctl bootstrap failed 5 times: $(tr '\n' ' ' < "$HOME_DIR/logs/launchctl.log")"
    return 1
}

# Stops the service. Waits up to 5 s for async launchctl bootout teardown; returns 1 if still loaded.
stop_service() {
    if loaded; then
        launchctl bootout "$DOMAIN/$LABEL" 2> /dev/null
    fi
    for _ in $(seq 50); do
        loaded || break
        sleep 0.1
    done
    ! loaded
}

link_to() {
    ln -sfn "$1" "$HOME_DIR/$2"
}

# Keeps the start script, launchd file, and datasets.conf as they are, for undo. A backup is
# published only once it is complete; returns 1 if one can't be written (nothing may change then).
save_service() {
    rm -f "$HOME_DIR/serve.sh.old" "$PLIST.old" "$HOME_DIR/datasets.conf.old"
    if [ -f "$HOME_DIR/serve.sh" ]; then
        cp -p "$HOME_DIR/serve.sh" "$HOME_DIR/serve.sh.old.new" && mv -f "$HOME_DIR/serve.sh.old.new" "$HOME_DIR/serve.sh.old" ||
            return 1
    fi
    if [ -f "$PLIST" ]; then
        cp -p "$PLIST" "$PLIST.old.new" && mv -f "$PLIST.old.new" "$PLIST.old" || return 1
    fi
    if [ -f "$HOME_DIR/datasets.conf" ]; then
        cp -p "$HOME_DIR/datasets.conf" "$HOME_DIR/datasets.conf.old.new" &&
            mv -f "$HOME_DIR/datasets.conf.old.new" "$HOME_DIR/datasets.conf.old" || return 1
    fi
}

# The port can't change under an installed service: a rollback would check the wrong one.
check_port_unchanged() {
    [ ! -f "$HOME_DIR/serve.sh" ] || grep -q -- "--port $PORT " "$HOME_DIR/serve.sh" ||
        die "the service is installed on another port: run make undeploy first to change the port. Nothing changed"
}

# One deploy, rollback or undeploy at a time per installation. The lock goes with the exit trap.
lock() {
    mkdir -p "$HOME_DIR" || exit 1
    mkdir "$HOME_DIR/.lock" 2> /dev/null || die "another deploy, rollback or undeploy is running (or remove $HOME_DIR/.lock)"
    trap on_exit EXIT INT TERM HUP
}

# The exit trap: stops a pre-flight server, undoes a switch that hasn't passed its smoke test, unlocks.
on_exit() {
    local status=$?
    trap - EXIT INT TERM HUP
    [ -n "$preflight_pid" ] && stop_process "$preflight_pid"
    if [ "$switched" = 1 ]; then
        undo
        status=1
    fi
    rmdir "$HOME_DIR/.lock" 2> /dev/null
    exit $status
}

# Between switching `current` and a green smoke test, any exit (an error, Ctrl-C, a closed terminal)
# runs this: the old release back, or no service at all on a first install.
undo() {
    switched=0
    say "smoke test red or interrupted. The service log ends with: $(tail -3 "$LOG" 2> /dev/null | tr '\n' ' ')"
    if [ -n "$old_current" ]; then
        link_to "$old_current" current
        if [ -n "$old_previous" ]; then
            link_to "$old_previous" previous
        else
            rm -f "$HOME_DIR/previous"
        fi
        # The start script, launchd file, and last-known-good dataset list for old_current (so rolling
        # back to a v1-only release still comes back online if the failed upgrade added a .gpt2).
        [ -f "$HOME_DIR/serve.sh.old" ] && mv -f "$HOME_DIR/serve.sh.old" "$HOME_DIR/serve.sh"
        [ -f "$PLIST.old" ] && mv -f "$PLIST.old" "$PLIST"
        if [ -f "$HOME_DIR/$old_current/datasets.conf" ]; then
            cp -p "$HOME_DIR/$old_current/datasets.conf" "$HOME_DIR/datasets.conf.restore" &&
                mv -f "$HOME_DIR/datasets.conf.restore" "$HOME_DIR/datasets.conf"
        elif [ -f "$HOME_DIR/datasets.conf.old" ]; then
            mv -f "$HOME_DIR/datasets.conf.old" "$HOME_DIR/datasets.conf"
        fi
        rm -f "$HOME_DIR/datasets.conf.old"
        if restart && smoke_service; then
            say "rolled back to $old_current"
        else
            say "the rolled-back release fails its smoke test too: see $LOG"
        fi
    else
        stop_service || say "the service is still loaded: launchctl bootout gui/$(id -u)/$LABEL"
        rm -f "$HOME_DIR/current" "$HOME_DIR/previous" "$PLIST" "$PLIST.old" "$HOME_DIR/serve.sh.old" "$HOME_DIR/datasets.conf.old"
        say "first install failed: nothing is installed"
    fi
}

deploy() {
    [ -x "$BINARY" ] || die "$BINARY not found: run make first"
    lock
    mkdir -p "$HOME_DIR/logs" "$HOME_DIR/releases" || exit 1
    check_port_unchanged
    check_datasets || die "nothing changed"
    preflight "$BINARY" || die "nothing changed"
    local listener
    listener=$(listener_pid)
    if [ -n "$listener" ] && [ "$listener" != "$(service_pid)" ]; then
        die "port $PORT is used by another program (pid $listener): stop it first. Nothing changed"
    fi
    local release=${GPSTILES_RELEASE:-}
    if [ -z "$release" ]; then
        release=$(git rev-parse --short HEAD 2> /dev/null) || die "not a git checkout: set GPSTILES_RELEASE"
        [ -z "$(git status --porcelain -- src www Makefile 2> /dev/null)" ] || release=$release-dirty
        release=$release-$(date +%Y%m%d%H%M%S)
    fi
    case $release in
    '' | *[!A-Za-z0-9._-]*) die "bad release name '$release'" ;;
    esac
    # Never overwrite a release: the one running, or the one to roll back to, may be it.
    [ ! -e "$HOME_DIR/releases/$release" ] || die "release $release already exists. Nothing changed"
    mkdir "$HOME_DIR/releases/$release" &&
        cp "$BINARY" "$HOME_DIR/releases/$release/gpstiles" &&
        cp -p "$HOME_DIR/datasets.conf" "$HOME_DIR/releases/$release/datasets.conf" ||
        die "copy failed. Nothing changed"
    old_current=$(readlink "$HOME_DIR/current" 2> /dev/null)
    old_previous=$(readlink "$HOME_DIR/previous" 2> /dev/null)
    save_service || die "can't save the service files for a rollback. Nothing changed"
    switched=1
    link_to "releases/$release" current
    [ -n "$old_current" ] && link_to "$old_current" previous
    write_service || exit 1
    restart || exit 1
    say "release $release is current; smoke testing..."
    smoke_service || exit 1
    switched=0
    rm -f "$HOME_DIR/serve.sh.old" "$PLIST.old" "$HOME_DIR/datasets.conf.old"
}

rollback() {
    lock
    local now before roll_conf
    now=$(readlink "$HOME_DIR/current" 2> /dev/null)
    before=$(readlink "$HOME_DIR/previous" 2> /dev/null)
    [ -n "$before" ] && [ "$before" != "$now" ] || die "no previous release to roll back to"
    check_port_unchanged
    roll_conf=$HOME_DIR/datasets.conf
    if ! check_datasets "$roll_conf" || ! preflight "$HOME_DIR/$before/gpstiles" "$roll_conf"; then
        if [ -f "$HOME_DIR/$before/datasets.conf" ] &&
            check_datasets "$HOME_DIR/$before/datasets.conf" &&
            preflight "$HOME_DIR/$before/gpstiles" "$HOME_DIR/$before/datasets.conf"; then
            roll_conf=$HOME_DIR/$before/datasets.conf
            say "using $before's saved datasets.conf for rollback"
        else
            die "the previous release fails on these datasets. Nothing changed"
        fi
    fi
    old_current=$now
    old_previous=$before
    save_service || die "can't save the service files. Nothing changed"
    switched=1 # a red smoke test or an interruption swaps them back (on_exit → undo)
    if [ "$roll_conf" != "$HOME_DIR/datasets.conf" ]; then
        cp -p "$roll_conf" "$HOME_DIR/datasets.conf.new" &&
            mv -f "$HOME_DIR/datasets.conf.new" "$HOME_DIR/datasets.conf" || exit 1
    fi
    link_to "$before" current
    link_to "$now" previous
    write_service || exit 1
    restart || exit 1
    smoke_service || exit 1
    switched=0
    rm -f "$HOME_DIR/serve.sh.old" "$PLIST.old" "$HOME_DIR/datasets.conf.old"
    say "rolled back to $before (previous is now $now)"
}

status() {
    if loaded; then
        say "service $LABEL: loaded, pid $(service_pid)"
    else
        say "service $LABEL: not loaded"
    fi
    [ -L "$HOME_DIR/current" ] && say "current: $(readlink "$HOME_DIR/current")"
    [ -L "$HOME_DIR/previous" ] && say "previous: $(readlink "$HOME_DIR/previous")"
    if "${CURL[@]}" -f -o /dev/null "http://127.0.0.1:$PORT/api/datasets"; then
        say "answering on http://127.0.0.1:$PORT/ (listener pid $(listener_pid))"
    else
        say "not answering on http://127.0.0.1:$PORT/"
    fi
}

old_current=
old_previous=
switched=0
preflight_pid=
case ${1:-} in
deploy) deploy ;;
rollback) rollback ;;
undeploy)
    lock
    stop_service || die "the service is still loaded: launchctl bootout failed (gui/$(id -u)/$LABEL)"
    # The start script holds the port: removed with the launchd file, the next deploy may choose another one.
    rm -f "$PLIST" "$HOME_DIR/serve.sh"
    say "service $LABEL stopped and removed (files kept in $HOME_DIR)"
    ;;
status) status ;;
smoke) smoke_service ;;
*) die "usage: tools/deploy.sh deploy|rollback|undeploy|status|smoke" ;;
esac
