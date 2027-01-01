# SLSSteamTools-BR

CloudRedirect em português para Steam no Linux: mantém o
[SLSsteam](https://github.com/AceSLS/SLSsteam) e leva os saves do Steam Cloud
para o provedor que você escolher. UI Qt6 nativa.

## Instalar

```sh
curl -fsSL https://raw.githubusercontent.com/LucianoSkx/SLSSteamTools-BR/main/scripts/install.sh | bash
```

O instalador baixa o SLSsteam e o CloudRedirect (hook, CLI e UI 64-bit da
release `latest`, com SHA256), trava o cliente em `steam.cfg` e deixa hook,
CLI, UI e atalho prontos. Reinicie a Steam no fim; para atualizar, rode o
mesmo comando. O download do SLSsteam cai para uma cópia já instalada se a
rede falhar — o CloudRedirect exige a release (sem fallback de compilação).

Requisitos: Linux x86_64, Steam nativa com cliente 64-bit ativo
(`steamrt64/steam`), `curl`, `sha256sum`, `7z`/`7zz` (pacote 7zip) e `python3`
(para forçar o Online). A UI pré-compilada exige Qt6 Quick em runtime (vem no
KDE Plasma/Arch; sem ele, a UI não abre). Flatpak não é suportado.

## Plugins Lua (ASSella)

Baixa depots, chaves e os plugins Lua do SLSsteam (`spacebunny`, `styx`,
`lobster`, `lettuce`), além de preencher `AdditionalDepots:`/`DecryptionKeys:`.
Usa o instalador do [ASSella-BR](https://github.com/LucianoSkx/ASSella-BR) (fork pt-BR) e precisa de `libfuse2` (no Arch, `fuse2`):

```sh
curl -fsSL https://raw.githubusercontent.com/LucianoSkx/ASSella-BR/main/install.sh | bash
curl -fsSL https://raw.githubusercontent.com/LucianoSkx/ASSella-BR/main/install.sh | bash -s -- --uninstall
```

Guia passo a passo, Steam Deck e troubleshooting: [assella.pages.dev](https://assella.pages.dev/).

Dados em `~/.local/share/ACCELA/`; os `.lua` ficam em
`~/.config/SLSsteam/plugins/`. Para ligar/desligar sem apagar nada:
`scripts/toggle-plugins.sh on|off`.

## Configuração

O hook só carrega com `DisableCloud: no` em
`~/.config/SLSsteam/config.yaml`; o instalador ajusta e mantém `Plugins: yes`.
Também trava Online no próximo logon (`WantsOfflineMode`/`AutoLogin` em
`loginusers.vdf` + `ePersonaState: 1`/`PersonaStateDesired: 1` no
`localconfig.vdf`, com backup `.bak-forcar-online`; sem tocar no pin).

### Saves de jogos sem Steam Cloud

Jogos sem regras `ufs/savefiles` no `appinfo.vdf` (sem suporte a Steam Cloud)
usam regras manuais em `~/.config/CloudRedirect/manual_rules.json`:

```json
{
  "271590": [
    { "root": "%GameInstall%", "path": "saves", "pattern": "*.sav", "recursive": true }
  ]
}
```

Chave = AppID; cada regra aceita `root` (com ou sem `%...%`, por exemplo
`GameInstall`, `WinAppDataLocal`, `WinSavedGames`), `path`, `pattern` (padrão
`*`) e `recursive` (padrão `false`). As regras somam-se às do `appinfo.vdf` e
valem para apps do namespace (plugins Lua do SLSsteam / `AdditionalApps`).

## Remover

```sh
curl -fsSL https://raw.githubusercontent.com/LucianoSkx/SLSSteamTools-BR/main/scripts/uninstall.sh | bash -s -- --yes
```

Apaga hook, CLI, UI, ícones e menus em `~/.local/share/CloudRedirect/` e
`~/.local/share/applications/`; preserva `~/.config/CloudRedirect/` (config,
tokens e saves) e deixa Steam/SLSsteam/launcher como estão (o `steam.sh` pode
manter a linha do CloudRedirect — remova `INJECT_CR` manualmente se quiser).
Se houver Flatpak do CloudRedirect, ela também é desinstalada.

## Outros scripts

`pin-client.sh` (trava/destrava o cliente), `toggle-plugins.sh` (liga/desliga
os plugins Lua) e `diagnose.sh` (coleta logs **e sobe o tarball para
uguu/catbox**; use `DIAG_OUT=~/diag.tar.gz` para só gerar o arquivo) em
`scripts/`.

## Créditos

| Projeto | O que veio dele |
|---|---|
| [crghofficial/cloudredirect](https://github.com/crghofficial/cloudredirect) | Projeto original do CloudRedirect (hook, CLI e UI). |
| [AceSLS/SLSsteam](https://github.com/AceSLS/SLSsteam) | SLSsteam, carregado via `LD_AUDIT`. |
| [LucianoSkx/ASSella-BR](https://github.com/LucianoSkx/ASSella-BR) | Depots, chaves e plugins Lua (fork pt-BR do [niwia/ASSella](https://github.com/niwia/ASSella)). |
| [Deadboy666/h3adcr-b](https://github.com/Deadboy666/h3adcr-b) | Inspirado no injetor anterior (não é mais dependência). |

Licença MIT © 2026 Selectively11, mantida em [LICENSE](LICENSE).
