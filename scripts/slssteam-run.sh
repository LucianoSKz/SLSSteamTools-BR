#!/usr/bin/env bash
# Instala/atualiza o SLSsteam a partir da release oficial (AceSLS) e injeta
# LD_AUDIT (SLSsteam) e LD_PRELOAD (CloudRedirect) no steam.sh.
#
# Uso:  curl -fsSL https://raw.githubusercontent.com/LucianoSkx/SLSSteamTools-BR/main/scripts/slssteam-run.sh | bash
#       ./scripts/slssteam-run.sh
set -euo pipefail

STEAM_DIR="$HOME/.steam/steam"
STEAM_SH="$STEAM_DIR/steam.sh"
STEAM_CFG="$STEAM_DIR/steam.cfg"
SLS_DIR="$HOME/.local/share/SLSsteam"
SLS_CFG_DIR="$HOME/.config/SLSsteam"
SLS_REPO_URL="${SLS_REPO_URL:-https://github.com/AceSLS/SLSsteam}"
NETSOCK_URL="${NETSOCK_URL:-https://runn.i.ng/yesyes0649/steamnetsock-patch/releases/download/latest/fix.so}"
SLS_TAG="${SLS_TAG:-}"

c_reset='\033[0m'; c_green='\033[1;32m'; c_yellow='\033[1;33m'; c_red='\033[1;31m'; c_cyan='\033[1;36m'
info() { printf "${c_cyan}[info]${c_reset} %s\n" "$*"; }
ok()   { printf "${c_green}[ ok ]${c_reset} %s\n" "$*"; }
warn() { printf "${c_yellow}[aviso]${c_reset} %s\n" "$*" >&2; }
die()  { printf "${c_red}[erro]${c_reset} %s\n" "$*" >&2; exit 1; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

baixar() {
    curl -fsSL --retry 3 --connect-timeout 15 -o "$TMP/dl.$$" "$1" \
        || die "falha ao baixar $1"
    mv -f "$TMP/dl.$$" "$2"
}

cliente_64() {
    [ -x "$STEAM_DIR/steamrt64/steam" ] || return 1
    if grep -q 'steam-disable-steamrt64-client' "$STEAM_DIR/steam.sh" 2>/dev/null; then
        [ ! -e "$STEAM_DIR/.steam-disable-steamrt64-client" ]
    else
        [ -e "$STEAM_DIR/.steam-enable-steamrt64-client" ]
    fi
}

arq_sls() {
    case "$(uname -m)" in
        x86_64|amd64) printf 'x86_64\n' ;;
        aarch64|arm64) printf 'AArch64\n' ;;
        *) die "arquitetura $(uname -m) sem release do SLSsteam" ;;
    esac
}

tag_release() {
    local url
    [ -n "$SLS_TAG" ] && { printf '%s\n' "$SLS_TAG"; return 0; }
    url="$(curl -fsSIL --max-time 20 -o /dev/null -w '%{url_effective}' "$SLS_REPO_URL/releases/latest")" \
        || die "falha ao consultar a release do SLSsteam"
    printf '%s\n' "${url##*/}"
}

garantir_pin() {
    local tmp
    mkdir -p "$(dirname "$STEAM_CFG")"
    if [ -f "$STEAM_CFG" ] \
        && grep -qx 'BootStrapperInhibitAll=enable' "$STEAM_CFG" \
        && grep -qx 'BootStrapperForceSelfUpdate=disable' "$STEAM_CFG"; then
        ok "steam.cfg ja esta travado"
        return 0
    fi
    tmp="$(mktemp "${STEAM_CFG}.tmp.XXXXXX")" || die "impossivel escrever em $STEAM_DIR"
    if [ -f "$STEAM_CFG" ]; then
        grep -vxE 'BootStrapperInhibitAll=.*|BootStrapperForceSelfUpdate=.*' "$STEAM_CFG" > "$tmp" || true
    fi
    printf 'BootStrapperInhibitAll=enable\nBootStrapperForceSelfUpdate=disable\n' >> "$tmp"
    mv -f "$tmp" "$STEAM_CFG" || die "falha ao gravar $STEAM_CFG"
    ok "steam.cfg travado"
}

bloco_injecao() {
    cat > "$1" <<'EOF'
INJECT_SLS="LD_AUDIT=$HOME/.local/share/SLSsteam/SLSsteam.so"
INJECT_CR="LD_PRELOAD=$HOME/.local/share/CloudRedirect/cloud_redirect.so"
export $INJECT_SLS &> /dev/null
export $INJECT_CR &> /dev/null
EOF
}

injetar_no_launcher() {
    local sh="$STEAM_SH" tmp blk
    [ -f "$sh" ] || die "steam.sh nao encontrado em $sh"
    if grep -q 'INJECT_SLS=' "$sh" && grep -q 'INJECT_CR=' "$sh"; then
        ok "steam.sh ja injeta SLSsteam e CloudRedirect"
        return 0
    fi
    tmp="$(mktemp "${sh}.tmp.XXXXXX")" || die "impossivel escrever em $sh"
    if grep -q 'INJECT_SLS=' "$sh"; then
        awk -v cr='INJECT_CR="LD_PRELOAD=$HOME/.local/share/CloudRedirect/cloud_redirect.so"' \
            -v exp_cr='export $INJECT_CR &> /dev/null' '
            /^[[:space:]]*INJECT_SLS=/ { print; print "    " cr; next }
            /export .*INJECT_SLS/ { print; print "        " exp_cr; next }
            { print }
        ' "$sh" > "$tmp"
    elif grep -q '^#!' < <(head -n1 "$sh"); then
        blk="$TMP/inject.sh"
        bloco_injecao "$blk"
        awk -v blkfile="$blk" '
            BEGIN { while ((getline linha < blkfile) > 0) bloco = bloco linha "\n" }
            NR == 1 { print; printf "%s", bloco; next }
            { print }
        ' "$sh" > "$tmp"
    elif grep -qF "source \"\$STEAM_CLIENT\"" "$sh"; then
        blk="$TMP/inject.sh"
        bloco_injecao "$blk"
        awk -v blkfile="$blk" '
            BEGIN { while ((getline linha < blkfile) > 0) bloco = bloco linha "\n" }
            /source "\$STEAM_CLIENT"/ { printf "%s", bloco }
            { print }
        ' "$sh" > "$tmp"
    else
        rm -f "$tmp"
        die "steam.sh sem ancora conhecida; atualize este script"
    fi
    bash -n "$tmp" || { rm -f "$tmp"; die "steam.sh ficou invalido; patch nao aplicado"; }
    chmod --reference="$sh" "$tmp" || { rm -f "$tmp"; die "falha ao preservar as permissoes de $sh"; }
    mv -f "$tmp" "$sh" || die "falha ao gravar $sh"
    ok "steam.sh injeta SLSsteam e CloudRedirect"
}

main() {
    local arch tag asset sete
    [ -d "$STEAM_DIR" ] || die "Steam nativa nao encontrada em $STEAM_DIR"
    [ -d "$HOME/.var/app/com.valvesoftware.Steam" ] && die "Steam flatpak detectada; este script so suporta Steam nativa"
    cliente_64 || die "o SLSsteam atual so publica x86_64 para o cliente Steam 64-bit"
    sete="$(command -v 7z || command -v 7zz || true)"
    [ -n "$sete" ] || die "instale o 7zip para extrair a release do SLSsteam"
    command -v curl >/dev/null 2>&1 || die "falta o comando curl"

    arch="$(arq_sls)"
    tag="$(tag_release)"
    asset="$SLS_REPO_URL/releases/download/$tag/SLSsteam-$arch-Any-release.7z"
    info "SLSsteam $tag ($arch)"
    baixar "$asset" "$TMP/sls.7z"
    local sha
    sha="$(sha256sum "$TMP/sls.7z" | awk '{print $1}')" || die "falta sha256sum"
    if [ -n "${SLS_SHA256:-}" ] && [ "$sha" != "$SLS_SHA256" ]; then
        die "sha256 do SLSsteam nao confere (obtido $sha, esperado $SLS_SHA256)"
    fi
    "$sete" x -y -o"$TMP/sls" "$TMP/sls.7z" >/dev/null || die "falha ao extrair $asset"
    [ -f "$TMP/sls/bin/SLSsteam.so" ] || die "release sem bin/SLSsteam.so"

    mkdir -p "$SLS_DIR" "$SLS_CFG_DIR"
    install -m 755 "$TMP/sls/bin/SLSsteam.so" "$SLS_DIR/SLSsteam.so"
    [ -d "$TMP/sls/tools" ] && cp -a "$TMP/sls/tools/." "$SLS_DIR/tools/"
    printf '%s\n' "$tag" > "$SLS_DIR/version"
    printf '%s\n' "$sha" > "$SLS_DIR/version.sha256"
    ok "SLSsteam.so instalado em $SLS_DIR"

    if [ -f "$SLS_CFG_DIR/config.yaml" ]; then
        ok "config.yaml do SLSsteam preservado"
    else
        install -m 600 "$TMP/sls/res/config.yaml" "$SLS_CFG_DIR/config.yaml"
        ok "config.yaml padrao instalado"
    fi

    mkdir -p "$SLS_CFG_DIR/tools/netsock"
    if curl -fsSL --retry 2 --connect-timeout 15 -o "$TMP/netsock.so" "$NETSOCK_URL" 2>/dev/null \
        && mv -f "$TMP/netsock.so" "$SLS_CFG_DIR/tools/netsock/netsock.so"; then
        ok "netsock atualizado"
    else
        rm -f "$TMP/netsock.so"
        warn "falha ao baixar o netsock; mantendo o instalado"
    fi

    if [ -e "$SLS_DIR/path/steam" ]; then
        mv -- "$SLS_DIR/path/steam" "$SLS_DIR/path/steam.bak"
        ok "wrapper antigo do setup.sh desativado"
    fi

    garantir_pin
    injetar_no_launcher
    printf '\n'
    ok "pronto. Reinicie a Steam; o SLSsteam carrega via LD_AUDIT"
}

main "$@"
