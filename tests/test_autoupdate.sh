#!/bin/sh
set -eu

DAEMON=$(realpath "$1")
export DAEMON
TMP=$(mktemp -d /tmp/flyboard-autoupdate-integration.XXXXXX)
trap 'rc=$?; if [ "$rc" -ne 0 ]; then cat "$TMP/daemon.log" "$TMP/commands.log" >&2 2>/dev/null || true; fi; rm -rf "$TMP"' EXIT HUP INT TERM
BIN="$TMP/bin"
REMOTE="$TMP/remote.git"
WORK="$TMP/work"
NODE="$TMP/node"
RELEASE_JSON="$TMP/release.json"
MOCK_ROOT="$TMP"
export MOCK_ROOT
mkdir -p "$BIN"

cat > "$BIN/brew" <<'EOF'
#!/bin/sh
printf 'brew %s\n' "$*" >> "$MOCK_ROOT/commands.log"
if [ "$1" = outdated ] && [ -f "$MOCK_ROOT/brew-broken" ]; then exit 1; fi
case "$1" in
    --cache) printf '%s/brew-cache\n' "$MOCK_ROOT" ;;
    --prefix) printf '%s/homebrew\n' "$MOCK_ROOT" ;;
    outdated) if [ -f "$MOCK_ROOT/brew-outdated" ]; then printf 'cwist (4.4.3) < 4.4.4\n'; exit 1; fi ;;
    list) if [ -f "$MOCK_ROOT/old-kegs" ]; then printf 'cwist 4.4.4 4.4.3 4.4.2\n'; else printf 'cwist 4.4.4\n'; fi ;;
    cleanup) rm -f "$MOCK_ROOT/old-kegs" ;;
esac
EOF
cat > "$BIN/systemctl" <<'EOF'
#!/bin/sh
printf 'systemctl %s\n' "$*" >> "$MOCK_ROOT/commands.log"
EOF
cat > "$BIN/make" <<'EOF'
#!/bin/sh
printf 'make %s\n' "$*" >> "$MOCK_ROOT/commands.log"
if [ -f "$MOCK_ROOT/make-broken" ]; then exit 2; fi
for arg in "$@"; do
    case "$arg" in
        CWIST_PREFIX=*)
            [ "$arg" = "CWIST_PREFIX=$MOCK_ROOT/homebrew/opt/cwist" ] || exit 9
            ;;
        fly_board.new)
            if [ -f "$MOCK_ROOT/site-script" ]; then cp "$MOCK_ROOT/site-script" fly_board.new
            else printf 'new-flyboard\n' > fly_board.new
            fi
            chmod +x fly_board.new
            ;;
        fly-autoupdate.new)
            if [ "${SELF_EXEC_TEST:-0}" = 1 ]; then cp "$DAEMON" fly-autoupdate.new
            else printf 'new-autoupdate\n' > fly-autoupdate.new
            fi
            chmod +x fly-autoupdate.new
            ;;
    esac
done
EOF
cat > "$BIN/runuser" <<'EOF'
#!/bin/sh
printf 'runuser %s\n' "$*" >> "$MOCK_ROOT/commands.log"
[ "$1" = '-u' ] && [ "$3" = '--' ] && [ "$4" = 'env' ] || exit 9
shift 4
exec /usr/bin/env "$@"
EOF
chmod +x "$BIN/brew" "$BIN/systemctl" "$BIN/make" "$BIN/runuser"

git init -q --bare "$REMOTE"
git init -q -b main "$WORK"
cd "$WORK"
git config user.name 'Autoupdate Test'
git config user.email 'autoupdate@example.invalid'
printf '/fly_board\n/fly-autoupdate\n/fly_board.prev\n/fly-autoupdate.prev\n/data/\n' > .gitignore
printf 'version-one\n' > tracked.txt
printf 'upstream-theme\n' > blog.settings
git add .gitignore tracked.txt blog.settings
git commit -q -m 'initial release'
git tag v0.0.1
git remote add origin "$REMOTE"
git push -q -u origin main
git push -q origin v0.0.1

git clone -q --branch main "$REMOTE" "$NODE"
cd "$NODE"
git config user.name 'Autoupdate Test'
git config user.email 'autoupdate@example.invalid'
mkdir -p data
printf 'old-flyboard\n' > fly_board
printf 'old-autoupdate\n' > fly-autoupdate
chmod +x fly_board fly-autoupdate
printf 'last=v0.0.1\nfailed=\n' > data/.autoupdate.state

run_daemon() {
    PATH="$BIN:/usr/bin:/bin" \
    FLY_AUTOUPDATE_ROOT="$NODE" \
    FLY_AUTOUPDATE_SERVICE=flyboard-test.service \
    FLY_AUTOUPDATE_BREW="$BIN/brew" \
    FLY_AUTOUPDATE_BREW_USER="${BREW_USER:-}" \
    FLY_AUTOUPDATE_BREW_HOME="$TMP/brew-home" \
    FLY_AUTOUPDATE_RELEASE_URL="file://$RELEASE_JSON" \
    FLY_AUTOUPDATE_HEALTH_URL= \
    "$DAEMON" --once >> "$TMP/daemon.log" 2>&1
}

cd "$WORK"
printf 'version-two\n' > tracked.txt
git add tracked.txt
git commit -q -m 'second release'
git tag v0.0.2
git push -q origin main
git push -q origin v0.0.2
printf '{"tag_name":"v0.0.2","draft":false,"prerelease":false}\n' > "$RELEASE_JSON"
: > "$TMP/commands.log"
run_daemon
[ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]
[ "$(cat "$NODE/tracked.txt")" = 'version-two' ]
[ "$(cat "$NODE/fly_board")" = 'new-flyboard' ]
[ "$(cat "$NODE/fly_board.prev")" = 'old-flyboard' ]
[ "$(cat "$NODE/fly-autoupdate")" = 'new-autoupdate' ]
grep -q '^last=v0.0.2$' "$NODE/data/.autoupdate.state"
grep -q '^make ' "$TMP/commands.log"
printf 'PASS: published release fast-forwards and replaces binaries\n'

: > "$TMP/commands.log"
run_daemon
! grep -q '^make ' "$TMP/commands.log"
printf 'PASS: unchanged release does not rebuild\n'

printf 'local-theme\n' > "$NODE/blog.settings"
cd "$WORK"
printf 'version-three\n' > tracked.txt
git add tracked.txt
git commit -q -m 'third release'
git tag v0.0.3
git push -q origin main
git push -q origin v0.0.3
printf '{"tag_name":"v0.0.3","draft":false,"prerelease":false}\n' > "$RELEASE_JSON"
: > "$TMP/commands.log"
run_daemon
[ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]
[ "$(cat "$NODE/blog.settings")" = 'local-theme' ]
grep -q '^make ' "$TMP/commands.log"
printf 'PASS: instance settings survive a release update\n'

touch "$TMP/brew-outdated"
: > "$TMP/commands.log"
BREW_USER=brewtest run_daemon
grep -q '^runuser -u brewtest -- env ' "$TMP/commands.log"
grep -q 'brew upgrade c4punks/cwist/cwist' "$TMP/commands.log"
grep -q '^make ' "$TMP/commands.log"
! grep -q 'fly-autoupdate.new' "$TMP/commands.log"
[ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]
printf 'PASS: Homebrew CWIST update rebuilds without a fly.board release\n'
rm "$TMP/brew-outdated"

cd "$WORK"
printf 'version-four\n' > tracked.txt
git add tracked.txt
git commit -q -m 'fourth release'
git tag v0.0.4
git push -q origin main
git push -q origin v0.0.4
printf '{"tag_name":"v0.0.4","draft":false,"prerelease":false}\n' > "$RELEASE_JSON"
printf 'local-edit\n' >> "$NODE/tracked.txt"
before=$(git -C "$NODE" rev-parse HEAD)
: > "$TMP/commands.log"
run_daemon
[ "$(git -C "$NODE" rev-parse HEAD)" = "$before" ]
grep -q '^local-edit$' "$NODE/tracked.txt"
! grep -q '^make ' "$TMP/commands.log"
printf 'PASS: tracked local changes block updates without data loss\n'

git -C "$NODE" restore tracked.txt
cd "$WORK"
printf 'version-five\n' > tracked.txt
git add tracked.txt
git commit -q -m 'fifth release'
git tag v0.0.5
git push -q origin main
git push -q origin v0.0.5
printf '{"tag_name":"v0.0.5","draft":false,"prerelease":false}\n' > "$RELEASE_JSON"
: > "$TMP/commands.log"
set +e
PATH="$BIN:/usr/bin:/bin" \
FLY_AUTOUPDATE_ROOT="$NODE" \
FLY_AUTOUPDATE_SERVICE=flyboard-test.service \
FLY_AUTOUPDATE_BREW="$BIN/brew" \
FLY_AUTOUPDATE_BREW_USER= \
FLY_AUTOUPDATE_RELEASE_URL="file://$RELEASE_JSON" \
FLY_AUTOUPDATE_HEALTH_URL= \
SELF_EXEC_TEST=1 \
timeout 8 "$DAEMON" >> "$TMP/daemon.log" 2>&1
rc=$?
set -e
[ "$rc" -eq 0 ] || [ "$rc" -eq 124 ]
! grep -q 'another updater is running' "$TMP/daemon.log"
grep -q 'restarting with the updated updater' "$TMP/daemon.log"
grep -q '^last=v0.0.5$' "$NODE/data/.autoupdate.state"
[ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]
printf 'PASS: updater re-exec releases its singleton lock\n'

publish() {
    cd "$WORK"
    printf '%s\n' "$1" > tracked.txt
    git commit -q -am "release $1"
    git tag "$1"
    git push -q origin main
    git push -q origin "$1"
    printf '{"tag_name":"%s","draft":false,"prerelease":false}\n' "$1" > "$RELEASE_JSON"
    : > "$TMP/commands.log"
}

publish v0.0.6
touch "$TMP/brew-broken"
run_daemon
[ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]
grep -q '^make ' "$TMP/commands.log"
grep -q '^last=v0.0.6$' "$NODE/data/.autoupdate.state"
grep -q '^ok=0$' "$NODE/data/.autoupdate.status"
rm "$TMP/brew-broken"
printf 'PASS: a Homebrew failure does not hold back a fly.board release\n'

publish v0.0.7
git -C "$NODE" pull -q --ff-only origin main
run_daemon
grep -q '^make ' "$TMP/commands.log"
grep -q '^last=v0.0.7$' "$NODE/data/.autoupdate.state"
printf 'PASS: merged source without a recorded build is built\n'

publish v0.0.8
touch "$TMP/make-broken"
run_daemon
grep -q '^failed=v0.0.8$' "$NODE/data/.autoupdate.state"
rm "$TMP/make-broken"
: > "$TMP/commands.log"
run_daemon
! grep -q '^make ' "$TMP/commands.log"
touch "$TMP/brew-outdated"
run_daemon
rm "$TMP/brew-outdated"
grep -q '^make ' "$TMP/commands.log"
grep -q '^last=v0.0.8$' "$NODE/data/.autoupdate.state"
printf 'PASS: a failed release is retried once CWIST changes\n'

request_sync() { printf 'from=test\n' > "$NODE/data/.autoupdate.sync"; }
same_commit() { [ "$(git -C "$NODE" rev-parse HEAD)" = "$(git -C "$WORK" rev-parse HEAD)" ]; }

# A node with edits, its own commit, its own settings and an untracked file in
# the way of a new upstream one.
cd "$WORK"
printf 'upstream\n' > added.txt
git add added.txt
publish v0.0.9
printf 'edited\n' >> "$NODE/tracked.txt"
git -C "$NODE" commit -q -am 'local commit'
local_head=$(git -C "$NODE" rev-parse HEAD)
printf 'dirty\n' >> "$NODE/tracked.txt"
printf 'mine\n' > "$NODE/added.txt"
printf 'my-theme\n' > "$NODE/blog.settings"
run_daemon
[ "$(git -C "$NODE" rev-parse HEAD)" = "$local_head" ]
! grep -q '^make ' "$TMP/commands.log"
request_sync
run_daemon
same_commit
grep -q '^make ' "$TMP/commands.log"
[ "$(cat "$NODE/tracked.txt")" = v0.0.9 ]
[ "$(cat "$NODE/added.txt")" = upstream ]
[ "$(cat "$NODE/blog.settings")" = my-theme ]
[ ! -e "$NODE/data/.autoupdate.sync" ]
grep -q '^last=v0.0.9$' "$NODE/data/.autoupdate.state"
set -- "$NODE"/data/.autoupdate.backup/*
grep -q '^dirty$' "$1/tracked.txt"
[ "$(cat "$1/added.txt")" = mine ]
[ "$(git -C "$NODE" for-each-ref --format='%(objectname)' refs/flyboard-backup)" = "$local_head" ]
printf 'PASS: a sync request aligns a diverged node and keeps settings and backups\n'

: > "$TMP/commands.log"
request_sync
run_daemon
! grep -q '^make ' "$TMP/commands.log"
[ ! -e "$NODE/data/.autoupdate.sync" ]
printf 'PASS: a sync request on an aligned node does nothing\n'

cat > "$TMP/site-script" <<'EOF'
#!/bin/sh
printf 'site %s\n' "$*" >> "$MOCK_ROOT/commands.log"
EOF
chmod +x "$TMP/site-script"
printf 'nodes=a,b\n' > "$NODE/flywire.settings"
mkdir -p "$WORK/public/js"
printf 'min\n' > "$WORK/public/js/app.min.js"
git -C "$WORK" add public
publish v0.0.10
run_daemon
[ "$(grep -c '^site --flywire-sync$' "$TMP/commands.log")" = 1 ]
: > "$TMP/commands.log"
printf 'dirty\n' >> "$NODE/tracked.txt"
request_sync
run_daemon
grep -q '^make ' "$TMP/commands.log"
! grep -q '^site ' "$TMP/commands.log"
[ "$(cat "$NODE/tracked.txt")" = v0.0.10 ]
printf 'PASS: a new release is announced to the peers exactly once\n'

printf 'rebuilt here\n' > "$NODE/public/js/app.min.js"
printf 'min2\n' > "$WORK/public/js/app.min.js"
publish v0.0.11
run_daemon
same_commit
[ "$(cat "$NODE/public/js/app.min.js")" = min2 ]
printf 'PASS: files rewritten by make do not block a release\n'

# The waiting daemon reacts to a request at once, not at the next interval.
publish v0.0.12
printf 'dirty\n' >> "$NODE/tracked.txt"
rm "$TMP/site-script"
( sleep 4; request_sync ) &
set +e
PATH="$BIN:/usr/bin:/bin" FLY_AUTOUPDATE_ROOT="$NODE" FLY_AUTOUPDATE_SERVICE=flyboard-test.service \
FLY_AUTOUPDATE_BREW="$BIN/brew" FLY_AUTOUPDATE_BREW_USER= FLY_AUTOUPDATE_RELEASE_URL="file://$RELEASE_JSON" \
FLY_AUTOUPDATE_HEALTH_URL= SELF_EXEC_TEST=1 timeout 20 "$DAEMON" >> "$TMP/daemon.log" 2>&1
set -e
wait
same_commit
grep -q '^last=v0.0.12$' "$NODE/data/.autoupdate.state"
printf 'PASS: a waiting updater reacts to a sync request\n'

CACHE="$TMP/brew-cache/downloads"
mkdir -p "$CACHE"
touch -d '2 days ago' "$CACHE/aa--cwist-4.4.3.tar.gz" "$CACHE/cc--curl-8.0.tar.gz"
touch -d '1 day ago' "$CACHE/zz--cwist-4.4.4.tar.gz"
touch "$CACHE/bb--cwist-4.5.tar.gz"
run_daemon
[ "$(ls "$CACHE" | tr '\n' ' ')" = 'bb--cwist-4.5.tar.gz cc--curl-8.0.tar.gz ' ]
printf 'PASS: old CWIST source archives do not pile up\n'

! grep -q '^brew cleanup' "$TMP/commands.log"
touch "$TMP/old-kegs" "$TMP/brew-outdated" "$TMP/make-broken"
: > "$TMP/commands.log"
run_daemon
! grep -q '^brew cleanup' "$TMP/commands.log"
rm "$TMP/make-broken"
run_daemon
rm "$TMP/brew-outdated"
[ "$(grep -E '^(brew cleanup|systemctl restart)' "$TMP/commands.log" | tail -2 | tr '\n' '|')" = \
  'systemctl restart flyboard-test.service|brew cleanup c4punks/cwist/cwist|' ]
run_daemon
[ "$(grep -c '^brew cleanup' "$TMP/commands.log")" = 1 ]
printf 'PASS: old CWIST versions are removed once the new build is healthy\n'

printf 'autoupdate integration tests passed\n'
