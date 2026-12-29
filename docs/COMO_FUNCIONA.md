# Cómo funciona

`third_party/PS2Recomp` parte del commit `eb8688b` de PS2Recomp y lleva dentro todos los cambios de este port.

| Parte | Dónde |
|---|---|
| Lo específico del juego (cámara 16:9, vídeos) | `overrides/Br4Overrides.cpp` |
| Menú, instalador, avatares, avisos de la sala | `ps2xRuntime/src/launcher/` |
| Salas, red, turnos, repeticiones, traducciones | `ps2xRuntime/src/net/` |
| Dibujo por OpenGL, texturas HD | `ps2xRuntime/src/lib/gs/` |
| Filtros, contador, teclas F | `ps2xRuntime/src/lib/host_picture.cpp` |

## Del disco al programa

El programa que se publica no lleva nada del juego. Al pulsar **Instalar**:

1. El menú copia los archivos del `.iso` a `game/` (`src/launcher/installer.cpp`).
2. `compilar/preparar.exe` (`ps2xPrepare`) traduce a C++ el ejecutable del juego, según `config/br4_auto.toml`, y los programas de la unidad vectorial.
3. Lo compila con el Clang que viene en `compilar/zig.exe`, usando todos los núcleos con prioridad baja. Las cabeceras van juntas en `base.h`, así que no hay que instalar nada.
4. El resultado es `game/programa-<clave>.dll`, que el programa carga al empezar (`src/module/game_module.cpp`). El C++ intermedio se borra.

La clave cambia cuando cambia algo que afecta a esa parte. En ese caso, una versión nueva pide prepararlo otra vez, sin volver a copiar el disco.

`config/imports.txt` es la lista de funciones del programa que el juego traducido usa. Si el enlace falla por un símbolo que falta, se añade ahí.

## En línea

Todas las copias calculan el mismo juego y solo viajan los botones (*lockstep*). Lo que dependería de cada PC, como la fecha, la tarjeta de memoria o el orden de los eventos, viene de la sesión. Las copias comparan su memoria por trozos para detectar diferencias. El final de cada pelea se lee de la memoria del juego, así que todas lo ven en el mismo cuadro.

**Por qué no hay rollback:** habría que rehacer varios cuadros dentro de uno. Calcular un cuadro de pelea, sin dibujar nada, cuesta unos 5 ms en el PC donde se midió, y el presupuesto total es de 16,7 ms con el juego usando ya buena parte. Además habría que guardar más de 32 MB de memoria en cada cuadro.

## Repeticiones

Un archivo `.br4r` guarda la tarjeta de memoria del principio y los botones de cada cuadro. Para verlo, el juego se vuelve a calcular. Hasta la pelea elegida no ejecuta los programas gráficos ni espera entre cuadros, y va varias veces más rápido. Solo sirve con la misma versión del programa.

## 16:9

La cámara de las peleas guarda su proporción, 4:3. El port la cambia por 16:9 antes de que el juego calcule sus matrices, así que se ve más escenario. El marcador se dibuja plano y por delante de todo: por eso se reconoce y se estrecha para que no se deforme. En una sala manda la opción de quien la creó, porque está en la memoria del juego.

## Publicar una versión

1. Sube el número en `BR4_VERSION` (`src/net/net_session.cpp`) y en `src/windows/app.rc`.
2. Crea en GitHub una *release* con la etiqueta de ese número, por ejemplo `v1.1`.

Quien compiló con `REPOSITORY=usuario/proyecto ./build.sh` verá el aviso en el menú.

## Pruebas

- `PS2X_SESSION_SCRIPT=<archivo>` juega solo; `PS2X_SESSION_HASH=<archivo>` anota sumas de la memoria para comparar.
- `PS2X_NET_HOST`, `PS2X_NET_JOIN`, `PS2X_NET_LAG`, `PS2X_NET_LOSS`: salas entre copias con una red mala simulada.
- `PS2X_GS_RECORD` y `PS2X_GS_REPLAY`: graban y repiten lo que se dibuja, para medir. **Esos archivos contienen datos del juego: no los subas.**
