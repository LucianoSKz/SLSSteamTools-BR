#!/usr/bin/env bash
# ============================================================================
#  Instalador do CloudRedirect pt-BR.
#
#  Baixa o SLSsteam e o CloudRedirect, trava a Steam na versao compativel e
#  deixa tudo pronto: hook, CLI, UI, icones e entrada de menu.
#
#  Uso:  curl -fsSL https://raw.githubusercontent.com/LucianoSkx/SLSSteamTools-BR/main/scripts/install.sh | bash
# ============================================================================
set -euo pipefail

# ── Caminhos ───────────────────────────────────────────────────────────────
ApplicationDirectory=$HOME/.local/share/applications
IconRoot=$HOME/.local/share/icons/hicolor
CloudRedirectDir=$HOME/.local/share/CloudRedirect
CloudRedirectAppDir=$CloudRedirectDir/app
SteamInstallDir=$HOME/.steam/steam
FlatpakSteamInstallDir=$HOME/.var/app/com.valvesoftware.Steam/.steam/steam

# ── URLs ───────────────────────────────────────────────────────────────────
CR_BRANCH="${CR_BRANCH:-main}"
CR_REL="https://github.com/LucianoSkx/SLSSteamTools-BR/releases/download/latest"
CR_RAW="https://raw.githubusercontent.com/LucianoSkx/SLSSteamTools-BR/$CR_BRANCH"
CloudRedirectLib="$CR_REL/cloud_redirect.so"
CloudRedirectCLI="$CR_REL/cloud_redirect_cli"
CloudRedirectUI="$CR_REL/cloud_redirect_ui"
CloudRedirectSums="$CR_REL/SHA256SUMS"

# ── Cores e mensagens ──────────────────────────────────────────────────────
c_reset='\033[0m'; c_green='\033[1;32m'; c_yellow='\033[1;33m'
c_red='\033[1;31m'; c_cyan='\033[1;36m'; c_bold='\033[1m'
info()  { printf "${c_cyan}[info]${c_reset} %s\n" "$*"; }
ok()    { printf "${c_green}[ ok ]${c_reset} %s\n" "$*"; }
warn()  { printf "${c_yellow}[aviso]${c_reset} %s\n" "$*" >&2; }
die()   { printf "${c_red}[erro]${c_reset} %s\n" "$*" >&2; exit 1; }
titulo(){ printf "\n${c_bold}==> %s${c_reset}\n" "$*"; }

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# Download atomico (temp + mv): nunca deixa arquivo parcial no destino.
baixar() {
    local url="$1" alvo="$2"
    curl -fsSL --retry 3 --connect-timeout 15 -o "$TMP/dl.$$" "$url" \
        || die "falha ao baixar $url"
    mv -f "$TMP/dl.$$" "$alvo"
}

# Baixa conferindo o SHA256 publicado junto do artefato.
baixar_verificado() {
    local url="$1" alvo="$2" nome expected actual tmp
    nome="$(basename "$alvo")"
    tmp="$(mktemp "$TMP/verify.XXXXXX")" || die "impossivel criar arquivo temporario"
    baixar "$url" "$tmp"
    baixar "$CloudRedirectSums" "$TMP/SHA256SUMS"
    expected="$(awk -v f="$nome" '$2 == f { print $1 }' "$TMP/SHA256SUMS")"
    actual="$(sha256sum "$tmp" | awk '{ print $1 }')"
    if [ -z "$expected" ] || [ "$expected" != "$actual" ]; then
        die "checksum de $nome nao confere (esperado ${expected:-ausente})"
    fi
    mv -f "$tmp" "$alvo"
}

checar_requisitos() {
    local falta=0 cmd
    for cmd in curl sha256sum; do
        command -v "$cmd" >/dev/null 2>&1 || { warn "falta o comando: $cmd"; falta=1; }
    done
    command -v 7z >/dev/null 2>&1 || command -v 7zz >/dev/null 2>&1 \
        || { warn "falta o comando: 7z (pacote 7zip)"; falta=1; }
    [ "$falta" -eq 0 ] || die "instale as dependencias acima e rode de novo"

    if [ -d "$FlatpakSteamInstallDir" ]; then
        die "Steam flatpak detectada; este instalador so suporta Steam nativa"
    fi
    [ -d "$SteamInstallDir" ] || die "Steam nativa nao encontrada em $SteamInstallDir"
}

rodar_slssteam() {
    titulo "1/2  SLSsteam"
    baixar "$CR_RAW/scripts/slssteam-run.sh" "$TMP/slssteam-run.sh"
    bash "$TMP/slssteam-run.sh"
}

exigir_cliente_64() {
    local msg="cliente 64-bit da Steam nao esta ativo em $SteamInstallDir"
    [ -x "$SteamInstallDir/steamrt64/steam" ] || die "$msg"
    if grep -q 'steam-disable-steamrt64-client' "$SteamInstallDir/steam.sh" 2>/dev/null; then
        [ ! -e "$SteamInstallDir/.steam-disable-steamrt64-client" ] || die "$msg"
    else
        [ -e "$SteamInstallDir/.steam-enable-steamrt64-client" ] || die "$msg"
    fi
}

el64() {
    [ "$(od -An -tx1 -N5 "$1" | tr -d ' \n')" = "7f454c4602" ]
}

instalar_hook() {
    info "baixando hook e CLI (64-bit)"
    baixar_verificado "$CloudRedirectLib" "$TMP/cloud_redirect.so"
    baixar_verificado "$CloudRedirectCLI" "$TMP/cloud_redirect_cli"
    el64 "$TMP/cloud_redirect.so" || die "cloud_redirect.so publicado nao e 64-bit"
    install -m 755 "$TMP/cloud_redirect.so" "$CloudRedirectDir/cloud_redirect.so"
    install -m 755 "$TMP/cloud_redirect_cli" "$CloudRedirectDir/cloud_redirect_cli"
}

instalar_ui() {
    info "baixando a UI"
    baixar_verificado "$CloudRedirectUI" "$TMP/cloud_redirect_ui"
    install -m 755 "$TMP/cloud_redirect_ui" "$CloudRedirectAppDir/cloud-redirect-ui"
}

instalar_cr() {
    titulo "2/2  CloudRedirect"
    mkdir -p "$CloudRedirectDir" "$CloudRedirectAppDir" "$ApplicationDirectory"

    instalar_hook
    install -m 755 "$CloudRedirectDir/cloud_redirect.so" "$CloudRedirectAppDir/cloud_redirect.so"
    install -m 755 "$CloudRedirectDir/cloud_redirect_cli" "$CloudRedirectAppDir/cloud_redirect_cli"

    instalar_ui

    local tam
    for tam in 16 24 32 48 64 128 256 512; do
        mkdir -p "$IconRoot/${tam}x${tam}/apps"
        baixar "$CR_RAW/ui-linux/src/icons/cloudredirect-$tam.png" "$TMP/icon-$tam.png"
        install -m 644 "$TMP/icon-$tam.png" "$IconRoot/${tam}x${tam}/apps/cloudredirect.png"
    done
    if command -v gtk-update-icon-cache >/dev/null 2>&1; then
        gtk-update-icon-cache -f -t "$IconRoot" >/dev/null 2>&1 || true
    fi

    cat > "$ApplicationDirectory/cloudredirect.desktop" <<EOF
[Desktop Entry]
Type=Application
Version=1.0
Name=CloudRedirect
GenericName=Gerenciador de saves na nuvem
Comment=Redireciona o Steam Cloud para provedores externos
Exec="$CloudRedirectAppDir/cloud-redirect-ui"
Icon=$IconRoot/256x256/apps/cloudredirect.png
Terminal=false
Categories=Game;
EOF
    chmod 755 "$ApplicationDirectory/cloudredirect.desktop"
    if command -v update-desktop-database >/dev/null 2>&1; then
        update-desktop-database -q "$ApplicationDirectory" >/dev/null 2>&1 || true
    fi
    if command -v kbuildsycoca6 >/dev/null 2>&1; then
        kbuildsycoca6 --noincremental >/dev/null 2>&1 || true
    fi
    ok "hook, CLI e UI instalados em $CloudRedirectDir"
}

# Forca o status Online no proximo logon (sem tocar no pin do cliente).
# Edita com python3 preservando o formato VDF/JSON escapado; backup e
# validacao antes de gravar. Idempotente.
forcar_online() {
    command -v python3 >/dev/null 2>&1 || { warn "python3 ausente; nao forcei o status Online"; return 0; }
    python3 - "$SteamInstallDir" <<'PYEOF' || warn "nao forcei o status Online (verifique loginusers.vdf/localconfig.vdf)"
import pathlib, re, shutil, sys, tempfile
steam_dir = pathlib.Path(sys.argv[1])

def patch(path, subs):
    try:
        text = path.read_bytes().decode('utf-8')
    except (OSError, UnicodeDecodeError):
        # bytes fora do UTF-8 seriam descartados ao regravar o arquivo
        return False
    novo = text
    for pat, repl in subs:
        novo = re.sub(pat, repl, novo)
    if novo == text:
        return False
    # so grava se as chaves continuam balanceadas e quotadas
    if novo.count('{') != novo.count('}') or novo.count('"') % 2:
        return False
    bak = path.with_name(path.name + '.bak-forcar-online')
    try:
        shutil.copy2(path, bak)
        fd, tmp = tempfile.mkstemp(dir=str(path.parent), prefix=path.name + '.tmp.')
        pathlib.Path(tmp).write_text(novo)
        pathlib.Path(tmp).replace(path)
    except OSError:
        return False
    return True

lu = steam_dir / 'config' / 'loginusers.vdf'
if lu.is_file():
    patch(lu, [
        (r'("WantsOfflineMode"[ 	]+)"1"', r'"0"'),
        (r'("SkipOfflineModeWarning"[ 	]+)"0"', r'"1"'),
        (r'("AutoLogin"[ 	]+)"0"', r'"1"'),
    ])

for lc in sorted((steam_dir / 'userdata').glob('*/config/localconfig.vdf')):
    patch(lc, [
        (r'(ePersonaState\\":)\d+', r'\g<1>1'),
        (r'("PersonaStateDesired"[ \t]+)"\d+"', r'\g<1>"1"'),
        (r'("SignIntoFriends"[ \t]+)"\d+"', r'\g<1>"1"'),
    ])
    # PersonaStateDesired ausente = Steam acorda Offline; inserir ao lado do
    # FriendStoreLocalPrefs/PersonaName, com a mesma indentacao.
    try:
        lines = lc.read_bytes().decode('utf-8').splitlines()
    except (OSError, UnicodeDecodeError):
        lines = []
    if lines and not any('PersonaStateDesired' in l for l in lines):
        for idx, line in enumerate(lines):
            if 'FriendStoreLocalPrefs' in line or '"PersonaName"' in line:
                indent = line[:len(line) - len(line.lstrip())]
                lines.insert(idx + 1, indent + '"PersonaStateDesired"\t\t"1"')
                break
        novo = '\n'.join(lines) + '\n'
        if novo.count('{') == novo.count('}') and novo.count('"') % 2 == 0:
            try:
                shutil.copy2(lc, lc.with_name(lc.name + '.bak-forcar-online'))
                fd, tmp = tempfile.mkstemp(dir=str(lc.parent), prefix=lc.name + '.tmp.')
                pathlib.Path(tmp).write_text(novo)
                pathlib.Path(tmp).replace(lc)
            except OSError:
                pass
print('ok')
PYEOF
    ok "status Online forcado no proximo logon (reinicie a Steam)"
}

ajustar_sls_config() {
    local cfg="$HOME/.config/SLSsteam/config.yaml"
    [ -f "$cfg" ] || { warn "config do SLSsteam ausente; ajuste Plugins: yes e DisableCloud: no manualmente"; return 0; }
    if grep -qE '^[[:space:]]*Plugins:[[:space:]]*no' "$cfg"; then
        sed -i -E '/^[[:space:]]*Plugins:/ s/no/yes/' "$cfg" \
            || die "falha ao ajustar Plugins em $cfg"
        ok "Plugins: yes"
    fi
    if grep -qE '^[[:space:]]*DisableCloud:[[:space:]]*yes' "$cfg"; then
        sed -i -E '/^[[:space:]]*DisableCloud:/ s/yes/no/' "$cfg" \
            || die "falha ao ajustar DisableCloud em $cfg"
        ok "DisableCloud: no (CloudRedirect ativo)"
    fi
}

main() {
    printf '%b\n' "${c_bold}CloudRedirect pt-BR${c_reset}"
    checar_requisitos
    exigir_cliente_64
    rodar_slssteam
    ajustar_sls_config
    forcar_online
    instalar_cr

    printf "\n"
    ok "pronto. Reinicie a Steam; a UI abre pelo menu."
}

main "$@"
