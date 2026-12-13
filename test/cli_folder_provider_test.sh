#!/usr/bin/env bash
# End-to-end CLI coverage against the real binary, folder provider (file-backed).
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cli="${1:-$root/cloud_redirect_cli}"
home="$(mktemp -d)"
trap 'rm -rf "$home"' EXIT

mkdir -p "$home/.config/CloudRedirect" "$home/saves/77/42" "$home/saves/77/99" "$home/saves/88/43"
printf hello-save > "$home/saves/77/42/a.sav"
printf y > "$home/saves/77/99/b.sav"
printf '{"hp":10}' > "$home/saves/88/43/stats.json"
printf '{"provider":"folder","sync_folder_path":"%s"}\n' "$home/saves" \
  > "$home/.config/CloudRedirect/config.json"

fail=0
# check <desc> <expected_rc> <json-substring> <cmd> [args...]
# Runs the CLI and asserts the last {...} output line contains the substring.
check() {
    local desc="$1"; shift
    local expect_rc="$1"; shift
    local want="$1"; shift
    local out rc json
    rc=0
    out="$(HOME="$home" XDG_CONFIG_HOME="$home/.config" "$cli" "$@" 2>&1)" || rc=$?
    if [ "$rc" != "$expect_rc" ]; then
        echo "FAIL [$desc] rc=$rc want $expect_rc"; fail=1; return
    fi
    json="$(printf '%s\n' "$out" | awk '/^\{.*\}$/ { value=$0 } END { print value }')"
    if ! grep -q "$want" <<<"$json"; then
        echo "FAIL [$desc] missing '$want' in: $json"; fail=1
    fi
}

check "auth-status" 0 '"authenticated":true' auth-status folder
check "list-remote-app-ids" 0 '"42"' list-remote-app-ids folder 77
check "list-remote-apps" 0 '"file_count":1' list-remote-apps folder 77
check "list-remote-app-files" 0 '77/42/a.sav' list-remote-app-files folder 77 42
check "list-blobs-empty" 0 '"complete":true' list-blobs folder 77 42
check "download-blob" 0 '"content":"hello-save"' download-blob folder 77 42 a.sav
check "download-blob-missing" 1 '"found":false' download-blob folder 77 42 missing.sav
check "list-all-stats" 0 'hp' list-all-stats folder
check "delete-blobs-idempotent" 0 '"deleted":1' delete-blobs folder 77 42 nope.sav
check "delete-blobs-traversal" 1 '"failed":1' delete-blobs folder 77 42 ../evil
check "sync-remote-app" 0 '"drained":true' sync-remote-app folder 77 42 "$home/saves/"
check "sync-all-remote-apps" 0 '"count":' sync-all-remote-apps folder 77 "$home/saves/"
check "publish-full-manifest" 0 '"manifest_published":true' publish-full-manifest folder 77 42 "$home/saves/"
check "gc-blobs" 0 '"success":true' gc-blobs folder 77 42 "$home/saves/"
check "prune-local-legacy" 0 '"success":true' prune-local-legacy-metadata "$home/saves/"
check "invalid-args" 1 'Invalid account_id' sync-remote-app folder 0 42 "$home/saves/"
# missing-args prints only a usage error (no JSON); assert via raw output.
out="$(HOME="$home" XDG_CONFIG_HOME="$home/.config" "$cli" auth-status 2>&1)" || true
grep -q 'requires' <<<"$out" || { echo "FAIL [missing-args]"; fail=1; }

# scan-all discovers accounts from the intercept storage root.
mkdir -p "$home/.steam/steam/cloud_redirect/storage/555"
check "scan-all" 0 '"success":true' scan-all folder
rmdir "$home/.steam/steam/cloud_redirect/storage/555" "$home/.steam/steam/cloud_redirect/storage" "$home/.steam/steam/cloud_redirect" "$home/.steam/steam" "$home/.steam"

# migrate folder->folder: the same key already exists, so it must skip, not fail.
check "migrate-self" 0 '"migrated":0' migrate folder folder

# Unknown command and usage.
out="$(HOME="$home" XDG_CONFIG_HOME="$home/.config" "$cli" nope 2>&1)" || true
grep -q 'Unknown command' <<<"$out" || { echo "FAIL [unknown-cmd]"; fail=1; }

if [ "$fail" = 0 ]; then
    echo "CLI folder provider test passed"
else
    echo "CLI folder provider test FAILED"
    exit 1
fi
