# Automatic updates

`fly-autoupdate` is a small, standalone C daemon for production nodes. It
updates two inputs independently:

- **fly.board:** only the latest published, non-draft, non-prerelease GitHub
  release is eligible. A commit on `main` without a release does not trigger
  an update.
- **CWIST:** `brew outdated --formula c4punks/cwist/cwist` triggers an upgrade
  as soon as the tapped Homebrew formula offers a new version.

The daemon builds and restarts after either input changes. If both change in
one polling cycle, they share one build and restart.

## Preservation rules

The updater never runs `git clean` or a force push, and runs `git reset` only
for a FlyWire sync request (below).

- Source updates are fast-forward merges to the commit identified by the
  release tag. The tag must also be contained in `origin/main`.
- Tracked source modifications block the update. Local instance settings and
  generated `data/.compress/` changes are allowed; Git still refuses any merge
  that would overwrite those changes. Untracked files are not removed, and a
  conflicting merge is allowed to fail without a reset.
- Tracked files that `make` itself rewrites (`public/js/*.min.js`, the bundled
  font CSS) are restored before the update; they do not count as edits.
- Settings, databases, uploads, certificates, and secrets are not copied,
  rewritten, or deleted by the updater.
- `fly_board.new` is built before the live executable is touched. The current
  executable is preserved as the single rolling backup `fly_board.prev`.
- The new executable is renamed into place, the service is restarted, and
  systemd plus HTTP health checks must pass. A failed check restores
  `fly_board.prev` and records a failed fly.board release to prevent a restart
  loop.
- A failed release is retried only when a different release becomes latest,
  CWIST is upgraded, or an operator clears its state after fixing the cause.
- A Homebrew failure does not hold back a fly.board release; the release is
  built against the installed CWIST and the cycle is reported as failed.
- A release that is checked out but was never recorded as built (an
  interrupted update, a manual `git pull`) is built on the next cycle.
- Only the newest CWIST is kept. After the new build has passed its health
  check, older installed versions are removed with `brew cleanup`; older
  downloaded source archives are removed on every cycle. `fly_board.prev`
  links CWIST statically, so a rollback does not need them.

## FlyWire sync requests

A peer's sync request (`docs/flywire.md`) appears as `data/.autoupdate.sync`.
The daemon then starts a cycle at once and makes the checkout equal to the
latest release even if it has local edits, local commits, or a release marked
as failed. Before anything is overwritten:

- the old HEAD is kept as `refs/flyboard-backup/<time>`;
- every file the reset would change is copied to
  `data/.autoupdate.backup/<time>/`. If that fails, nothing is reset.

Local settings are put back afterwards. Backups are never deleted
automatically. A release that goes live on a node is announced to the other
nodes once.

## Build and test

```sh
make autoupdate
make check-autoupdate
```

The integration test uses real Git repositories and mocked Homebrew, build,
and systemd commands. It covers release-only updates, CWIST-only updates,
binary backup, repeated-release suppression, and preservation of tracked
local edits.

## systemd installation

Build `fly-autoupdate`, install `deploy/flyboard-autoupdate.service` as
`/etc/systemd/system/flyboard-autoupdate.service`, and adjust the environment
for the node. Replica units need `FLY_AUTOUPDATE_SERVICE` set to
`flyboard-replica.service` instead of the primary default. The daemon itself
runs as root for Git, executable installation, and systemd, but Homebrew
commands are run as `FLY_AUTOUPDATE_BREW_USER` through `runuser`; Homebrew's
root execution is neither needed nor allowed.

```sh
systemctl daemon-reload
systemctl enable --now flyboard-autoupdate.service
systemctl status flyboard-autoupdate.service
journalctl -u flyboard-autoupdate.service -n 100 --no-pager
```

The daemon holds `data/.autoupdate.lock`, so only one instance can operate on
a checkout. `--once` performs one polling cycle and is intended for diagnostics
and tests.

## Configuration

| Environment variable | Default | Purpose |
| --- | --- | --- |
| `FLY_AUTOUPDATE_ROOT` | `/root/fly.board` | Site and Git checkout root |
| `FLY_AUTOUPDATE_SERVICE` | `flyboard.service` | Application unit restarted after an update |
| `FLY_AUTOUPDATE_BREW` | `/home/linuxbrew/.linuxbrew/bin/brew` | Homebrew executable |
| `FLY_AUTOUPDATE_BREW_USER` | empty | Unprivileged account used for every brew command |
| `FLY_AUTOUPDATE_BREW_HOME` | `/home/USER` | Home directory for the brew account |
| `FLY_AUTOUPDATE_INTERVAL` | `300` | Poll interval in seconds, minimum 30 |
| `FLY_AUTOUPDATE_MAKE_JOBS` | `2` | Parallel build jobs |
| `FLY_AUTOUPDATE_HEALTH_URL` | `https://127.0.0.1/` | Local HTTP health endpoint; empty disables HTTP checks |
| `FLY_AUTOUPDATE_RELEASE_URL` | GitHub latest-release API | Release metadata endpoint |
| `FLY_AUTOUPDATE_STATE` | `ROOT/data/.autoupdate.state` | Durable release state |
| `FLY_AUTOUPDATE_LOCK` | `ROOT/data/.autoupdate.lock` | Single-instance lock |
| `FLY_AUTOUPDATE_CWIST` | `1` | Enable CWIST updates |
| `FLY_AUTOUPDATE_FLYBOARD` | `1` | Enable fly.board release updates |

Set a feature variable to `0`, `false`, or `off` to disable that input. Do not
put credentials in the unit or its environment; the default GitHub API and
Git remote need no authentication for public releases.

## State and recovery

`data/.autoupdate.state` records the last successful release and a release
whose health check failed. Both state and binary backups use temporary files,
`fsync`, and atomic rename. Do not delete the state to make an unchanged
release reinstall; first inspect the journal and the cause of the failure.

If manual recovery is required, keep the previous binary while diagnosing the
new source:

```sh
cd /root/fly.board
cp -p fly_board.prev fly_board.rollback
mv fly_board.rollback fly_board
systemctl restart flyboard.service  # Use flyboard-replica.service on replicas.
```

Fix the underlying build or health issue before clearing `failed=` from the
state file. Do not hard-reset by hand: use `./fly_board --flywire-sync` from
another node, which keeps backups and settings.
