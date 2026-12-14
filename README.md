# Resident Evil 4 — port experimental para Old 3DS

Port experimental do [re4dc](https://github.com/lamb2k/re4dc) (Resident Evil 4 para Dreamcast, por lamb2k) para o
**Nintendo 3DS original (Old 3DS)**. Port para 3DS por **hardwarelandia**.

O jogo roda o código recuperado do próprio RE4 sobre a camada de plataforma do Dreamcast do re4dc. No 3DS, a API do
KallistiOS é reimplementada em `port/3ds/kos3ds`: a lista de desenho do PowerVR é capturada e desenhada com citro3d,
o áudio AICA é mixado em software e tocado pelo DSP, e o disco GDEMU é lido do cartão SD.

> **Estado:** experimental. Chega ao título, aos menus, às cutscenes (~30 fps) e à gameplay na vila, mas a gameplay
> no Old 3DS ainda roda a poucos quadros por segundo. Inventário e rádio ainda travam. Não é o jogo completo.

## O que está implementado no 3DS

- Boot, título, menus e cutscenes; gameplay na vila (r100).
- Renderer citro3d com índices, recorte em banda de guarda e neblina de tabela do PVR.
- Cenário estático desenhado pela GPU do 3DS (shader `gm.v.pica`): os pedaços inteiros na frente da câmera não são
  transformados pelo processador.
- Distância de desenho curta com neblina (7 m por padrão) e LOD de animação para modelos distantes.
- Áudio AICA (PCM/ADPCM) mixado em software, saída pelo DSP.
- Leitura do disco GDEMU do SD com cache de blocos.
- Diagnóstico: `watch.txt` a cada 4 s (fps, tempo por etapa do desenho, memória, SD, tempo ocioso) e linha de status
  na tela de baixo; tratador de falhas da CPU com registro dos endereços.

## Como usar

1. Monte a imagem GDEMU da mesma versão do re4dc (Test 27) em `sdmc:/3ds/re4dc-3ds/disc/` (`disc.gdi` e as trilhas).
2. Copie o `re4dc-3ds.3dsx` para `sdmc:/3ds/re4dc-3ds/` e abra pelo Homebrew Launcher.

Arquivos opcionais em `sdmc:/3ds/re4dc-3ds/` (vazios, só a presença conta, exceto `distancia.txt`):

| Arquivo | Efeito |
|---|---|
| `distancia.txt` | distância de desenho em metros (ex.: `10`); `0` volta à distância e neblina originais |
| `gpu_off.txt` | desliga o cenário pela GPU |
| `nocull.txt` | desliga o corte por distância |
| `noanimlod.txt` | desliga o LOD de animação |
| `core1.txt` | desenha no segundo núcleo (padrão: núcleo principal) |

Os registros ficam em `sdmc:/3ds/re4dc-3ds/re4dc-3ds.log` e `watch.txt`.

## Compilar

`port/3ds/build.py` refaz os comandos de compilação gravados da build de Dreamcast (`build-recipe/`) com clang 18
para ARMv6K (hard-float, VFPv2), linka com ld.lld e gera o `.3dsx` com o 3dsxtool, sobre devkitARM/libctru/citro3d.
Os caminhos ficam em `port/3ds/toolchain.json` (`record_dir` deve apontar para a pasta `build-recipe/` deste repositório).

```sh
python3 port/3ds/build.py -j 2
```

Os assets de build do re4dc (Build-Assets da mesma versão) e o KallistiOS são necessários, como na build de Dreamcast.
Nenhum dado do jogo é distribuído neste repositório.

## Créditos

- **re4dc** — lamb2k e colaboradores: decompilação e port para Dreamcast (veja `README.re4dc.md`).
- **Port para 3DS** — hardwarelandia.
- devkitPro (libctru, citro3d, picasso, 3dsxtool), KallistiOS, sh4zam.

Resident Evil 4 é marca da Capcom. Este é um projeto de fãs, sem fins lucrativos; é preciso ter o jogo original.
Licença e avisos de terceiros: `LICENSE` e `THIRD_PARTY_NOTICES.md`.
