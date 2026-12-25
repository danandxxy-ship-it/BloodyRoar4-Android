<p align="center"><img src="docs/img/banner.png" alt="Bloody Roar 4 para Android" width="100%"></p>

<p align="center"><a href="README.md">English</a> · <b>Português (Brasil)</b> · <a href="README.es.md">Español</a></p>

# Bloody Roar 4 para Android

Port não oficial de **Bloody Roar 4** (PlayStation 2) para Android. O programa do jogo é recompilado estaticamente (MIPS → C++ → ARM64) com o [PS2Recomp](https://github.com/ran-j/PS2Recomp) e roda sobre uma reimplementação do hardware do PS2 ajustada para celular. Não é um emulador de uso geral: só roda este jogo.

**[Baixar o APK mais recente](../../releases/latest)**

> [!IMPORTANT]
> Os dados do jogo não estão incluídos: nem ISO, nem imagens, sons ou vídeos. Você precisa da sua própria cópia de Bloody Roar 4. Não há link para baixar o jogo aqui, então não peça nas issues.

## Recursos

- Imagem desenhada pela GPU, em 16:9 ou 4:3, ajustada ao recorte e aos cantos de cada tela
- 120 quadros por segundo em telas de 120 Hz: os 60 do jogo e um criado entre cada dois (dá para desligar)
- Controles na tela que podem ser movidos, redimensionados, deixados transparentes e escondidos, em dois estilos
- Gamepad Bluetooth e USB, com L2/R2 analógicos; o analógico esquerdo também vale como direcional, e os controles da tela somem
- Salvamento em cartão de memória e contador de FPS opcional

## Requisitos

| | |
|---|---|
| Android | 9 ou mais novo |
| Processador | ARM de 64 bits (arm64-v8a) |
| Vídeo | OpenGL ES 3.2 |
| Jogo | Bloody Roar 4, **versão americana (NTSC-U), SLUS-20795**, em arquivo `.iso` |

As versões europeia e japonesa não funcionam. O app confere o disco quando você o escolhe. O SHA-256 do `SLUS_207.95` de dentro do disco precisa ser:

```
6d998e509aa036d8a6b20dc8edf7a32f499103e45eddd52626400a6fd155c2cd
```

## Como jogar

1. Instale o APK.
2. Copie a sua ISO para o celular e deixe-a lá: o jogo lê dela enquanto você joga.
3. Abra o app e toque em **Escolher ISO do jogo**.
4. Toque em **Jogar**.

| Botão | O que faz |
|---|---|
| **Tela: 16:9 / 4:3** | Formato da imagem |
| **Imagem: 120 fps / 60 fps** | Liga ou desliga os quadros criados |
| **Personalizar controles** | Editor dos controles da tela |

## Solução de problemas

| Mensagem | O que significa |
|---|---|
| "Isso não é uma imagem de disco ISO" | O arquivo não é uma ISO. Se estiver compactado, extraia antes. |
| "Este disco é …" | É outro jogo ou outra região. Precisa ser o SLUS-20795. |
| "O executável do disco não bate…" | O disco foi modificado ou é de outra revisão. |

Ao [abrir uma issue](../../issues), informe o modelo do celular, a versão do Android e o que o app mostrou. **Não anexe arquivos do jogo.**

## Problemas conhecidos

- Os vídeos (abertura e outros) não tocam.
- Testado em um celular, um Realme (RMX5000): lutas entre 51 e 58 quadros do jogo por segundo na maior parte do tempo, com quedas para 44 a 46 nos trechos mais pesados. O celular esquenta, e quente ele fica mais lento.
- Não há modo em rede.

## Compilar (Windows)

Você precisa de git, CMake, Ninja, Visual Studio 2022 (C++), Android SDK com NDK 27.3.13750724 e plataforma 34, e JDK 17 ou 21.

```powershell
powershell -ExecutionPolicy Bypass -File tools\1_dependencias.ps1
powershell -ExecutionPolicy Bypass -File tools\2_gerar_jogo.ps1 -Iso "D:\Bloody Roar 4.iso"
powershell -ExecutionPolicy Bypass -File tools\3_compilar.ps1 -Jobs 3
```

O passo 2 cria cerca de 42 mil arquivos C++ a partir da sua cópia. O passo 3 leva perto de 1 hora na primeira vez em um PC de 4 núcleos. Não envie para o repositório a ISO nem os arquivos gerados no passo 2; o `.gitignore` já os deixa de fora.

## Pastas

| Pasta | Conteúdo |
|---|---|
| `PS2Recomp/` | Recompilador e runtime (commit `2c5fbb9`), com as mudanças deste port |
| `PS2Recomp/ps2xRuntime/src/lib/gs/gs_gpu*.inl` | Gráficos do PS2 na GPU do celular (OpenGL ES 3.2) |
| `PS2Recomp/ps2xRuntime/src/lib/gs/frame_interp.inl` | O quadro criado entre dois do jogo |
| `PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.inl` | Recompilador da VU1 para ARM64 |
| `PS2Recomp/ps2xRuntime/src/lib/{vu,iop}_worker.inl` | VU1 e som em threads próprias |
| `game/config/` | Lista de funções e configuração do recompilador para a versão americana |
| `game/overrides/` | Ajustes específicos do jogo |
| `android/` | O app (Kotlin): tela inicial, controles de toque e editor de controles |
| `patches/` | Ajuste de gamepad no raylib 5.5 |

## Créditos

- Port para Android por [danandxxy-ship-it](https://github.com/danandxxy-ship-it)
- [PS2Recomp](https://github.com/ran-j/PS2Recomp) (GPL-3.0): recompilador e runtime
- [bloody-roar4-recomp](https://github.com/recomp-code/bloody-roar4-recomp) (GPL-3.0): port para Windows de onde vieram as mudanças no PS2Recomp, os ajustes do jogo e o script `iso_extract`
- [PCSX2](https://github.com/PCSX2/pcsx2) (GPL-3.0+): SPU2 e DEV9
- [raylib](https://github.com/raysan5/raylib), [sse2neon](https://github.com/DLTcollab/sse2neon), ELFIO, fmt, toml11, nlohmann/json
- paul_met: patch de 16:9 da versão americana

## Licença e aviso legal

O código deste repositório está sob a [GPL-3.0](LICENSE), como os projetos em que se baseia. Essa licença não cobre o jogo, os dados dele nem o código derivado dele, que pertencem aos respectivos donos.

Este é um projeto de fã, sem vínculo com a Hudson Soft, a Eighting, a Konami ou a Sony e sem o apoio delas. Todas as marcas pertencem aos seus donos.
