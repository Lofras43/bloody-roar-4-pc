# Bloody Roar 4 para PC

**Español** · [English](README.en.md)

Port nativo para Windows de *Bloody Roar 4* (PlayStation 2, Estados Unidos, `SLUS-20795`), creado por **L53**.

No es un emulador: el código del juego se traduce a C++ a partir de **tu propio disco** y se compila en tu propio PC.

> [!IMPORTANT]
> Aquí **no hay nada del juego**: ni código, ni archivos, ni música. Necesitas la imagen `.iso` de tu propio disco. No pidas ni compartas copias del juego en este proyecto.

## Qué tiene

- Dibujo con la tarjeta gráfica hasta 2560 × 1792, o con el procesador
- Peleas en **16:9 real**, con más escenario a los lados y el marcador sin estirar
- **Texturas HD**: tu PC amplía letras y texturas 4 veces con IA, a partir de tu disco
- Juego **en línea en salas de hasta 6**: pelean dos, los demás miran y quien gana se queda
- **Repeticiones** de tus sesiones, con salto directo a cada pelea
- Teclado y mandos que se pueden cambiar botón por botón
- Menú en español e inglés, perfil con avatar, filtros, brillo y bordes suaves

## Cómo jugarlo

1. Descarga `BloodyRoar4.zip` de la sección **Releases** y descomprímelo.
2. Abre `BloodyRoar4.exe`. Windows puede avisar de que el editor es desconocido.
3. En **Instalar**, elige el `.iso` de tu disco.
4. Espera unos minutos. Tu PC traduce y prepara el juego **una sola vez**, sin instalar nada más. Verás una barra con el tiempo que falta.

Tardó unos 4 minutos en un PC de 12 núcleos; con 4 calculamos entre 10 y 15. Después el juego abre al momento.

**No repartas tu carpeta `game`:** lleva los archivos de tu disco y el juego ya traducido. Para invitar a alguien, pásale el enlace a esta página.

## Qué necesitas

- Windows 10 u 11 de 64 bits y un procesador con AVX2
- Una tarjeta gráfica con OpenGL 3.3 (sin ella dibuja el procesador)
- Unos 3 GB libres

## Jugar en línea

1. Si no están en la misma casa, instalen todos Radmin VPN o Tailscale y entren a la misma red.
2. Uno entra en **En línea > Crear sala** y manda la dirección a los demás.
3. Los demás la pegan y pulsan **Unirme**. Todos necesitan la misma versión.

Usa el puerto UDP 27420.

## Teclas durante el juego

| Tecla | Hace |
|---|---|
| F2 | Resolución |
| F3 | Brillo |
| F4 | Filtro de imagen |
| F5 | Contador de FPS |
| F6 | Texturas HD o las originales |
| F7 | Bordes suaves |
| F8 | Siguiente pelea, en una repetición |
| F11 | Pantalla completa |

Los controles se cambian en el menú, en **Controles**.

## Si algo falla

Abre un *issue* y cuenta qué pasó, tu tarjeta gráfica y tu procesador. Ayuda mucho el archivo `logs/jugar.err.log`. **Revísalo antes de subirlo** y borra las direcciones de tus amigos si aparecen.

## Compilarlo (solo si quieres cambiar algo)

En Ubuntu 24.04 o en su WSL. No hace falta el disco: lo que sale es la misma carpeta que se publica.

```bash
sudo apt install clang lld llvm mingw-w64 g++-mingw-w64-x86-64-posix cmake ninja-build python3 python3-pip git zip unzip
./build.sh
```

El resultado queda en `dist/BloodyRoar4.zip`.

## Cómo está hecho

Los detalles están en [docs/COMO_FUNCIONA.md](docs/COMO_FUNCIONA.md).

## Créditos

- Port, menú, música y video: **L53** (música y video hechos con Google Flow y Flow Music)
- [PS2Recomp](https://github.com/ran-j/PS2Recomp), de ran-j y colaboradores (GPL-3.0), en `third_party/`, con muchos cambios
- [BT3-Recomp](https://github.com/z3xox/BT3-Recomp), referencia para el modo en línea y el dibujo por tarjeta gráfica
- [Real-ESRGAN](https://github.com/xinntao/Real-ESRGAN), de Xintao Wang (BSD-3), para las texturas HD
- [paraLLEl-GS](https://github.com/Arntzen-Software/parallel-gs), [raylib](https://github.com/raysan5/raylib), FFmpeg, la tipografía Saira (OFL) y el compilador que trae [Zig](https://ziglang.org) (LLVM/Clang)

## Licencia y aviso legal

El código está bajo la [GPL-3.0](LICENSE). Proyecto de fans, sin ánimo de lucro ni relación con los dueños del juego. *Bloody Roar* y todo su contenido son de sus respectivos dueños.
