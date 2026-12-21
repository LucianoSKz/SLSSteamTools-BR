#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
script="$root/scripts/slssteam-run.sh"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

case "$(uname -m)" in
    x86_64|amd64) arch=x86_64 ;;
    aarch64|arm64) arch=AArch64 ;;
    *) echo "arquitetura sem teste"; exit 0 ;;
esac

fixture="$tmp/fixture"
mkdir -p "$fixture/bin" "$fixture/tools" "$fixture/res"
printf 'so-novo\n' >"$fixture/bin/SLSsteam.so"
printf 'tool\n' >"$fixture/tools/ticket-grabber"
printf 'Plugins: yes\nDisableCloud: yes\n' >"$fixture/res/config.yaml"
printf 'netsock\n' >"$tmp/fix.so"

mkdir -p "$tmp/bin"
cat >"$tmp/bin/7z" <<'EOF'
#!/usr/bin/env bash
out=""
for a in "$@"; do case "$a" in -o*) out="${a#-o}" ;; esac; done
mkdir -p "$out"
cp -a "$FIXTURE/." "$out/"
EOF
chmod 755 "$tmp/bin/7z"
export FIXTURE="$fixture"

rel="$tmp/rel/releases/download/20260101"
mkdir -p "$rel"
printf '7z\n' >"$rel/SLSsteam-$arch-Any-release.7z"

preparar_home() {
    local home="$1" sh="$1/.steam/steam/steam.sh"
    mkdir -p "$home/.steam/steam/steamrt64" "$home/.local/share/CloudRedirect"
    : >"$home/.steam/steam/.steam-enable-steamrt64-client"
    : >"$home/.steam/steam/steamrt64/steam"
    chmod 755 "$home/.steam/steam/steamrt64/steam"
    : >"$home/.local/share/CloudRedirect/cloud_redirect.so"
    cat >"$sh" <<'EOF'
#!/usr/bin/env bash
STEAM_DEBUGGER=${DEBUGGER-}
"$STEAMROOT/$STEAMEXEPATH" "$@"
EOF
    chmod 755 "$sh"
}

rodar() {
    HOME="$1" PATH="$tmp/bin:$PATH" SLS_REPO_URL="file://$tmp/rel" \
        SLS_TAG=20260101 NETSOCK_URL="file://$tmp/fix.so" \
        bash "$script" >"$tmp/out" 2>&1 || { cat "$tmp/out"; exit 1; }
}

home="$tmp/home"
preparar_home "$home"
rodar "$home"

[ "$(cat "$home/.local/share/SLSsteam/SLSsteam.so")" = "so-novo" ] || { cat "$tmp/out"; echo "SLSsteam.so nao instalado"; exit 1; }
[ "$(cat "$home/.local/share/SLSsteam/version")" = "20260101" ] || { cat "$tmp/out"; echo "version errada"; exit 1; }
[ -f "$home/.config/SLSsteam/config.yaml" ] || { cat "$tmp/out"; echo "config.yaml nao instalado"; exit 1; }
[ -f "$home/.config/SLSsteam/tools/netsock/netsock.so" ] || { cat "$tmp/out"; echo "netsock nao instalado"; exit 1; }
grep -qx 'BootStrapperInhibitAll=enable' "$home/.steam/steam/steam.cfg" || { cat "$tmp/out"; echo "pin ausente"; exit 1; }
grep -qx 'BootStrapperForceSelfUpdate=disable' "$home/.steam/steam/steam.cfg" || { cat "$tmp/out"; echo "pin ausente"; exit 1; }
sh="$home/.steam/steam/steam.sh"
grep -q 'INJECT_SLS=' "$sh" || { cat "$tmp/out"; echo "INJECT_SLS ausente"; exit 1; }
grep -q 'INJECT_CR=' "$sh" || { cat "$tmp/out"; echo "INJECT_CR ausente"; exit 1; }
[ "$(head -5 "$sh" | grep -c 'INJECT_')" = "4" ] || { cat "$tmp/out"; echo "injecao fora do topo do steam.sh"; exit 1; }
bash -n "$sh" || { echo "steam.sh invalido"; exit 1; }

rodar "$home"
[ "$(grep -c 'INJECT_SLS=' "$sh")" = "1" ] || { cat "$tmp/out"; echo "segunda execucao duplicou a injecao"; exit 1; }
[ "$(grep -c 'INJECT_CR=' "$sh")" = "1" ] || { cat "$tmp/out"; echo "segunda execucao duplicou a injecao"; exit 1; }

home2="$tmp/home2"
preparar_home "$home2"
cat >"$home2/.steam/steam/steam.sh" <<'EOF'
#!/usr/bin/env bash
    INJECT_SLS="LD_AUDIT=$HOME/.local/share/SLSsteam/SLSsteam.so"
    echo "Loaded SLSsteam" & export $INJECT_SLS &> /dev/null
    source "$STEAM_CLIENT" "$@" &> /dev/null
EOF
chmod 755 "$home2/.steam/steam/steam.sh"
rodar "$home2"
grep -q 'INJECT_CR=' "$home2/.steam/steam/steam.sh" || { cat "$tmp/out"; echo "CR nao injetado no wrapper"; exit 1; }
bash -n "$home2/.steam/steam/steam.sh" || { echo "wrapper invalido"; exit 1; }
[ "$(grep -c 'INJECT_SLS=' "$home2/.steam/steam/steam.sh")" = "1" ] || { cat "$tmp/out"; echo "SLS duplicado no wrapper"; exit 1; }

home3="$tmp/home3"
preparar_home "$home3"
rm -f "$home3/.steam/steam/.steam-enable-steamrt64-client"
# shellcheck disable=SC2016
printf 'if [ ! -e "$STEAMROOT/.steam-disable-steamrt64-client" ]; then\n    exec "$STEAMROOT/steamrt64/steam" "$@"\nfi\n' >>"$home3/.steam/steam/steam.sh"
rodar "$home3"
grep -q 'INJECT_SLS=' "$home3/.steam/steam/steam.sh" || { cat "$tmp/out"; echo "cliente 64-bit padrao (sem marcador) nao aceito"; exit 1; }

echo "slssteam run test passed"
