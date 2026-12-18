# Robot vs exMBO — MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON (PS4) no PC

[English](README.md) · Português (Brasil)

Port nativo para Linux da versão de PS4 de **MOBILE SUIT GUNDAM EXTREME VS. MAXIBOOST ON**
(MBON): as versões europeia (**CUSA18683**), americana (**CUSA18758**) e asiática (**CUSA15006**), jogo base **1.00** com a
atualização **1.15**. O código x86-64 original do jogo roda direto no seu processador, um runtime
substitui as bibliotecas do sistema do PS4 e os comandos de GPU são traduzidos para Vulkan. Não há
emulação de CPU.

> [!IMPORTANT]
> **O port é só o port: o jogo não vem junto e não é distribuído aqui.** Nenhum arquivo do jogo
> (executável, dados, PKGs, chaves ou artes) faz parte do repositório ou dos downloads. Para jogar,
> você precisa da sua própria cópia, tirada de um PS4 seu. Este projeto não tem ligação com a Bandai
> Namco nem com a Sony.

## Requisitos

- Linux x86-64 (inclui SteamOS e Steam Deck), com uma GPU que tenha **Vulkan 1.3**.
- **Python 3.10+** e as dependências nativas do build: compilador C/C++, CMake, Ninja, SDL3,
  Vulkan e FFmpeg. No Ubuntu 24.04, `bash packaging/linux/ci-deps.sh` instala tudo; com Nix,
  `nix-shell`.
- Para compilar o launcher: [rustup](https://rustup.rs) (a versão está em
  `launcher-rust/rust-toolchain.toml`).
- Para rodar só um dump já extraído, o `run.sh` compila o runtime e o launcher na primeira vez.

## Preparar o jogo

1. Tenha os PKGs do **seu** jogo: o base 1.00 e a atualização 1.15. O projeto não fornece o jogo
   nem ajuda a consegui-lo.
2. Instale pelo launcher em **Jogo → Instalar a partir de PKG**, ou extraia para uma pasta e aponte
   o launcher para ela. O launcher grava o jogo em `~/Games/PS4/<TITLE_ID>` e a atualização em
   `<TITLE_ID>-UPDATE`.

Para o `run.sh`, o formato esperado é:

```text
extracted/CUSA18758/          # base 1.00 (eboot.bin, sce_module, sce_sys, ...)
extracted/CUSA18758-UPDATE/   # atualização 1.15
# ou, para a versão europeia:
extracted/CUSA18683/ + extracted/CUSA18683-UPDATE/
```

Mantenha o jogo e a atualização em **pastas separadas**. O port lê a atualização por cima do base
sem copiar nada, inclusive em disco exFAT/microSD. O `run.sh` também procura um dump ao lado do
port e em `~/Games/PS4`.

## Jogar

Do repositório:

```bash
./run.sh
```

Na primeira vez ele compila o que faltar, encontra o dump e abre o launcher. O **JOGAR** inicia o
jogo. Para iniciar sem o launcher:

```bash
EXMBO_NO_LAUNCHER=1 ./run.sh
```

Com o dump em outro lugar, o comando longo é:

```bash
EXMBO_GAME_DIR=$HOME/Games/PS4/CUSA18683 \
EXMBO_PATCH_DIR=$HOME/Games/PS4/CUSA18683-UPDATE \
EXMBO_UPDATE_VIEW=1 \
python3 run.py
# versão americana: CUSA18758 e CUSA18758-UPDATE
```

Desenvolvimento do launcher: `cargo build --release --manifest-path launcher-rust/Cargo.toml`.
Ele é chamado `exmbo-launcher` internamente, mas a janela e a marca são Robot vs exMBO.
Opções úteis: `--play`, `--game DIR`, `--update DIR`, `--data-dir DIR`, `--set CHAVE=VALOR`.

## Saves e SaveServ

- Saves e configurações ficam em `user/` (ou no `EXMBO_DATA_DIR` que você escolher). O jogo
  grava em `user/savedata/` e o port faz uma cópia de segurança em `user/savedata_backups/` a cada
  início. Para levar o progresso para outro PC, copie `user/savedata/`.
Variáveis antigas `SANCTUARY_*` continuam aceitas (copiadas para `EXMBO_*`, com um aviso).

- **SaveServ** é opcional: coloque `saveserv.so` em `plugins/` (ou aponte `EXMBO_PLUGINS_DIR`
  para outra pasta). Aparece uma aba **SaveServ** no menu do port: encontre ou digite o servidor,
  pareie o aparelho uma vez e sincronize. O save enviado é o blob `SaveDataMemory` do MBON,
  `user/savedata/<perfil>/<title id>.memory/memory.dat`. O pareamento é compartilhado com os outros
  jogos que usam SaveServ.

## LAN Battle

A LAN do próprio jogo já vem ligada: o perfil responde ao PSN localmente
(`EXMBO_NP=lan`, `EXMBO_HTTP=local`) e a patch `MBON.xml` troca **PS4 Tournaments** por
**LAN Battle** em **ONLINE BATTLE > LAN Battle**. Crie uma sala e entre com as outras máquinas na
mesma rede; o jogo usa a rede local dele (UDP 30000), não o `gvnet-server`. Na primeira entrada o
jogo pode mostrar uma vez o aviso offline *“Server communication failed.”*; OK continua para o
menu e para a LAN Battle. Até agora foram verificados a abertura do modo e a criação de uma sala
(1/16); uma partida entre duas máquinas ainda não foi validada.

## Jogo online (launcher) — build de teste

Este build de teste tem LAN Battle e salas com código de 16 caracteres. Em **Jogo → Online play**
escolha:

- **Off** — offline (padrão).
- **Local** — sobe um `gvnet-server` em `127.0.0.1` para duas instâncias no mesmo PC.
- **Host** — sobe o servidor e gera um código de sala; funciona na rede local e pela internet.
- **Join** — entra na sala de outra pessoa com o código de 16 caracteres (ou pelo endereço, na
  rede local).

O `run.sh` inicia o servidor nos modos Local e Host. Sem launcher, use `tools/online.sh`,
`tools/online.sh host` e `tools/online.sh join <ip>` (ou `run.sh --server` para só o servidor).
Os modos que dependem dos servidores da Sony e da publicadora (matchmaking, lojas, rankings)
continuam fora de alcance. Detalhes: [docs/online-server.md](docs/online-server.md) e
[docs/network-module.md](docs/network-module.md).

## Controles

Controles Xbox, DualSense, DualShock 4 e qualquer um reconhecido pelo SDL funcionam direto. O
mapeamento padrão do teclado é:

| Tecla | Botão do PS4 |
| --- | --- |
| W A S D | analógico esquerdo |
| setas | analógico direito |
| J | ✕ (Cross / Xbox A) |
| K | ○ (Circle / Xbox B) |
| I | □ (Square / Xbox X) |
| O | △ (Triangle / Xbox Y) |
| [ / P | L1 / R1 (LB / RB) |
| ; / L | L2 / R2 (LT / RT) |
| Z / C | L3 / R3 |
| Sem tecla | direcional (WASD continua no analógico esquerdo) |
| Enter | Options |
| Tab / Shift direito | touchpad esquerdo / direito (equivalente ao Select) |

As fileiras são **I O P [** e **J K L ;**. Shift direito usa o clique direito do
touchpad existente, não um botão Share separado. Mapeamentos personalizados salvos são mantidos.

O mapeamento pode ser mudado no launcher em **Controles** ou por `EXMBO_KEY_MAP` /
`EXMBO_PAD_MAP`. No jogo:

- **F1**, **Insert** ou **Select + Start** abre o menu do port (Game, Image, Sound, Controls,
  Performance, Overlay e uma aba por plugin). A combinação do controle é removida antes de o jogo
  vê-la, então o menu de pausa dele não abre atrás.
- **F10** alterna o overlay de desempenho: desligado, FPS, tudo.
- **F12** salva uma captura em `user/screenshots/`.
- **Esc**, **B** ou **○** fecha o menu do port.

No MBON o cursor do mouse fica livre para clicar nos menus e diálogos; o clique também pressiona
Cross, o botão direito volta e a roda move sliders.

## Situação e limitações conhecidas

- Funciona: tela de título, menus, uma partida a 60 FPS em 1080p, áudio por `libSceAjm`
  (AT9/MP3) e `sceAudioOut`, saves, LAN Battle (abertura e criação de sala) e troféus.
- **Jogo online pela internet/PSN: apenas build de teste.** A LAN e as salas por código de 16
  caracteres são o caminho suportado; os serviços da Sony e da publicadora (matchmaking, lojas,
  rankings) continuam fora de alcance.
- Efeitos e partículas desenhados pelo caminho de compute aparecem como triângulos vermelhos.
- Modelos podem aparecer com atraso no começo da partida (pop-in).
- Sem BGM: o jogo não escreve a porta de BGM, então o runtime de áudio não tem o que tocar.
- `libSceCes` (conversão de strings) está stubado e reporta erro de argumento.
- **4K não está disponível**: o render target 4K estoura a biblioteca de endereços da GPU.
- Resoluções suportadas: `native` (1080p), 720p, 900p, 1440p e 1800p.
- O resto do jogo ainda não foi validado de ponta a ponta, e o Windows/MSYS2 herdado não foi
  testado com o MBON.

## Relatar problemas

Abra uma issue com o modelo de bug e anexe `user/last_run.log` (o launcher abre em **Avançado →
Solução de problemas**). Depois de um travamento, anexe também `user/last_crash.log`. Diga a
versão do jogo (CUSA18683, CUSA18758 ou CUSA15006 + 1.15), o sistema e a GPU.
