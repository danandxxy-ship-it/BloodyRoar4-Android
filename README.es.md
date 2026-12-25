<p align="center"><img src="docs/img/banner.png" alt="Bloody Roar 4 para Android" width="100%"></p>

<p align="center"><a href="README.md">English</a> · <a href="README.pt-BR.md">Português (Brasil)</a> · <b>Español</b></p>

# Bloody Roar 4 para Android

Port no oficial de **Bloody Roar 4** (PlayStation 2) para Android. El programa del juego se recompila estáticamente (MIPS → C++ → ARM64) con [PS2Recomp](https://github.com/ran-j/PS2Recomp) y se ejecuta sobre una reimplementación del hardware de PS2 ajustada para móviles. No es un emulador de uso general: solo ejecuta este juego.

**[Descargar el APK más reciente](../../releases/latest)**

> [!IMPORTANT]
> Los datos del juego no están incluidos: ni ISO, ni imágenes, sonidos o vídeos. Necesitas tu propia copia de Bloody Roar 4. Aquí no hay enlaces para descargarlo, así que no los pidas en las issues.

## Características

- Imagen dibujada por la GPU, en 16:9 o 4:3, ajustada a la muesca y a las esquinas de cada pantalla
- 120 fotogramas por segundo en pantallas de 120 Hz: los 60 del juego y uno generado entre cada dos (se puede desactivar)
- Controles táctiles que puedes mover, redimensionar, hacer transparentes y ocultar, en dos estilos
- Mandos Bluetooth y USB, con L2/R2 analógicos; el stick izquierdo también funciona como cruceta, y los controles táctiles se ocultan
- Guardado en tarjeta de memoria y contador de FPS opcional

## Requisitos

| | |
|---|---|
| Android | 9 o posterior |
| Procesador | ARM de 64 bits (arm64-v8a) |
| Gráficos | OpenGL ES 3.2 |
| Juego | Bloody Roar 4, **versión americana (NTSC-U), SLUS-20795**, en archivo `.iso` |

Las versiones europea y japonesa no funcionan. La app comprueba el disco cuando lo eliges. El SHA-256 del `SLUS_207.95` que está dentro del disco debe ser:

```
6d998e509aa036d8a6b20dc8edf7a32f499103e45eddd52626400a6fd155c2cd
```

## Cómo jugar

1. Instala el APK.
2. Copia tu propia ISO al móvil y déjala ahí: el juego la lee mientras juegas.
3. Abre la app y toca **Escolher ISO do jogo** (elegir la ISO del juego).
4. Toca **Jogar** (jugar).

Los menús de la app están por ahora en portugués de Brasil:

| Botón | Qué hace |
|---|---|
| **Tela: 16:9 / 4:3** | Formato de la imagen |
| **Imagem: 120 fps / 60 fps** | Activa o desactiva los fotogramas generados |
| **Personalizar controles** | Editor de los controles táctiles |

## Solución de problemas

| Mensaje | Qué significa |
|---|---|
| "Isso não é uma imagem de disco ISO" | El archivo no es una ISO. Si está comprimido, extráelo antes. |
| "Este disco é …" | Es otro juego u otra región. Debe ser el SLUS-20795. |
| "O executável do disco não bate…" | El disco fue modificado o es de otra revisión. |

Al [abrir una issue](../../issues), indica el modelo del móvil, la versión de Android y lo que mostró la app. **No adjuntes archivos del juego.**

## Problemas conocidos

- Los vídeos (la introducción y otros) no se reproducen.
- Probado en un móvil, un Realme (RMX5000): los combates van entre 51 y 58 fotogramas del juego por segundo la mayor parte del tiempo, con caídas a 44 a 46 en los momentos más pesados. El móvil se calienta y, cuando eso pasa, va más lento.
- No hay juego en red.

## Compilar (Windows)

Necesitas git, CMake, Ninja, Visual Studio 2022 (C++), el Android SDK con NDK 27.3.13750724 y plataforma 34, y JDK 17 o 21.

```powershell
powershell -ExecutionPolicy Bypass -File tools\1_dependencias.ps1
powershell -ExecutionPolicy Bypass -File tools\2_gerar_jogo.ps1 -Iso "D:\Bloody Roar 4.iso"
powershell -ExecutionPolicy Bypass -File tools\3_compilar.ps1 -Jobs 3
```

El paso 2 crea unos 42 000 archivos C++ a partir de tu copia. El paso 3 tarda cerca de una hora la primera vez en un PC de 4 núcleos. No subas al repositorio la ISO ni los archivos generados en el paso 2; el `.gitignore` ya los excluye.

## Carpetas

| Carpeta | Contenido |
|---|---|
| `PS2Recomp/` | Recompilador y runtime (commit `2c5fbb9`), con los cambios de este port |
| `PS2Recomp/ps2xRuntime/src/lib/gs/gs_gpu*.inl` | Gráficos de PS2 en la GPU del móvil (OpenGL ES 3.2) |
| `PS2Recomp/ps2xRuntime/src/lib/gs/frame_interp.inl` | El fotograma generado entre dos del juego |
| `PS2Recomp/ps2xRuntime/src/lib/vu/ps2_vu1_jit.inl` | Recompilador de la VU1 para ARM64 |
| `PS2Recomp/ps2xRuntime/src/lib/{vu,iop}_worker.inl` | VU1 y sonido en hilos propios |
| `game/config/` | Lista de funciones y configuración del recompilador para la versión americana |
| `game/overrides/` | Ajustes específicos del juego |
| `android/` | La app (Kotlin): pantalla inicial, controles táctiles y editor de controles |
| `patches/` | Ajuste de mandos en raylib 5.5 |

## Créditos

- Port para Android por [danandxxy-ship-it](https://github.com/danandxxy-ship-it)
- [PS2Recomp](https://github.com/ran-j/PS2Recomp) (GPL-3.0): recompilador y runtime
- [bloody-roar4-recomp](https://github.com/recomp-code/bloody-roar4-recomp) (GPL-3.0): port para Windows del que vienen los cambios en PS2Recomp, los ajustes del juego y el script `iso_extract`
- [PCSX2](https://github.com/PCSX2/pcsx2) (GPL-3.0+): SPU2 y DEV9
- [raylib](https://github.com/raysan5/raylib), [sse2neon](https://github.com/DLTcollab/sse2neon), ELFIO, fmt, toml11, nlohmann/json
- paul_met: parche 16:9 de la versión americana

## Licencia y aviso legal

El código de este repositorio está bajo la [GPL-3.0](LICENSE), como los proyectos en los que se basa. Esa licencia no cubre el juego, sus datos ni el código derivado de él, que pertenecen a sus respectivos dueños.

Este es un proyecto de fans, sin relación con Hudson Soft, Eighting, Konami ni Sony y sin su respaldo. Todas las marcas pertenecen a sus dueños.
