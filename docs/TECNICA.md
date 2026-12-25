# SideGlass: documentación técnica

Describe el código de la versión 0.5.0 (archivo `VERSION`). La guía de uso está en el [README](../README.md); acá está cómo funciona por dentro y qué hay que saber antes de tocarlo.

Convención: "no verificado" significa que el código existe pero no hay registro de que se haya probado en condiciones reales.

## 1. Qué resuelve

SideGlass convierte una tablet o un teléfono Android en segundo monitor de Windows, por USB o por Wi-Fi. El toque en la tablet se traduce en acciones de mouse.

Son dos programas:

- **Host:** `SideGlass.exe`, C++20, Windows 10/11 x64. Captura una pantalla, la codifica por hardware y la envía. Trae adentro la configuración del monitor virtual; el APK va suelto al lado del exe (`SideGlass.apk`). El runtime de VC++ va enlazado en forma estática y Media Foundation se carga a demanda para que abra también en Windows N.
- **App:** Kotlin y Jetpack Compose, Android 8 o posterior (`minSdk 26`). Recibe el video, lo decodifica con MediaCodec y devuelve los toques.

El monitor extra lo crea un driver de terceros, [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver). Para Windows es un monitor más, y SideGlass transmite lo que se dibuja ahí.

Equipo de referencia: Ryzen 5 5600G con gráficos integrados (codificador AMD AMF) y Redmi Pad SE (Snapdragon 680, Android 15). Varias decisiones salen de los límites de esos dos equipos.

## 2. Mapa de componentes

```mermaid
flowchart LR
    subgraph PC["PC: SideGlass.exe"]
        GUI["gui.cpp<br/>ventana y ajustes"]
        ADB["adb.cpp"]
        SETUP["system_setup.cpp<br/>driver y firewall"]
        SRV["host_server.cpp<br/>sesiones"]
        SEC["secure.cpp<br/>handshake y AES-GCM"]
        DISC["discovery.cpp"]
        CAP["dxgi_capture.cpp"]
        CONV["d3d11_converter.cpp<br/>solo si hace falta NV12"]
        ENC["video_encoder.cpp<br/>NVENC, AMF o Media Foundation"]
    end
    VDD["Virtual Display Driver"]
    subgraph TAB["Tablet: app Android"]
        MAIN["MainActivity.kt"]
        UDC["UdpDiscoveryClient.kt"]
        CLI["TwinScreenStreamClient.kt"]
        SECK["Secure.kt"]
        REA["UdpFrameReassembler.kt"]
        DEC["H264Decoder.kt"]
        UI["DisplayScreen.kt"]
        PROV["PairingProvider.kt"]
    end
    VDD --> CAP --> ENC --> SRV
    CAP --> CONV --> ENC
    GUI --> SRV
    GUI --> ADB
    GUI -->|UAC| SETUP --> VDD
    SRV --- SEC
    DISC -. "UDP 55100" .-> UDC
    ADB -. "USB: clave, túnel, abrir app" .-> PROV
    ADB -.-> MAIN
    SRV == "TCP 55101 (y UDP de video en Wi-Fi)" ==> CLI
    CLI --- SECK
    CLI --> REA --> DEC --> UI
    CLI --> DEC
    UI -- "toques" --> CLI
```

| Pieza | Responsabilidad |
|---|---|
| `host/src/main.cpp` | Entrada. Sin argumentos abre la ventana; con argumentos corre en consola |
| `host/src/gui.cpp` | Ventana Dear ImGui sobre D3D11, ajustes, detección de tablets USB, visita guiada, tareas del usuario |
| `host/src/host_server.cpp` | Servidor: conexiones, emparejamiento, monitor virtual en reposo |
| `host/src/client_session.cpp` | Una tablet conectada: captura, codificación, envío y control |
| `host/src/send_queue.hpp` | Cola de envío, buffers reutilizados y ritmo por Wi-Fi |
| `host/src/pipeline.cpp` | Captura, conversión y codificador; también `--bench` |
| `host/src/touch_input.cpp` | Toques convertidos en movimientos y clics del mouse |
| `host/src/frame_scheduler.hpp` | Ritmo de cuadros y refresco en reposo, sin efectos secundarios |
| `host/src/protocol.hpp` | Paquetes, encabezados y `fit_stream_size()` |
| `host/src/secure.cpp` | Handshake, cifrado, código de emparejamiento y clave en disco |
| `host/src/logic.hpp` | Decisiones sin efectos secundarios, separadas para poder probarlas |
| `host/src/display_manager.cpp` | Enumera pantallas, reconoce la virtual por su id PnP, apaga HDR |
| `host/src/system_setup.cpp` | `--setup` y `--uninstall`: driver, resoluciones y firewall |
| `host/src/updater.cpp` | Descarga con SHA-256 y reemplazo atómico de actualizaciones, APK y `adb` |
| `host/src/tour.hpp` | Lógica de la visita guiada y emparejamiento inalámbrico por QR |

Los nombres internos conservan el nombre viejo del proyecto: el namespace C++ `twinscreen`, el paquete Android `com.twinscreen.app` y la etiqueta de log `TwinScreen`.

## 3. Recorridos de punta a punta

### 3.1 Conectar por USB y emparejar

1. `watcher_loop()` (`host/src/gui.cpp`) consulta los dispositivos y las pantallas cada 1,5 s. `Adb::devices()` (`host/src/adb.cpp`) pregunta directo al servidor de `adb` en `127.0.0.1:5037` (`host:devices-l`) sin abrir un proceso cada vez; solo lanza `adb devices -l` si el servidor todavía no está corriendo.
2. Si el servidor está corriendo, "Abrir la app sola al conectar el cable" está activado y la app está instalada, prepara la tablet una vez por conexión del cable:
   - Si la tablet ya tiene la misma versión, borra la copia local `SideGlass.apk`.
   - `Adb::pair()` manda el enlace `sideglass://pair?...` por la **entrada estándar** de `adb shell content write`.
   - `Adb::reverse()` crea el túnel `tcp:55101`.
   - `Adb::launch_app()` abre `MainActivity` con los extras `host=127.0.0.1` y `port=55101`.
3. En la tablet, `PairingProvider.openFile()` comprueba que quien llama sea el shell de adb, lee el enlace y guarda la clave con `PairingStore`.
4. `MainActivity.parseAutoConnect()` lee los extras y pide la conexión.
5. `TwinScreenStreamClient.streamToSurface()` crea un `StreamSession`, que dura una conexión: abre el TCP y hace el handshake con `Secure.clientHandshake()`.

El proveedor guarda la clave en un hilo aparte, así que puede no estar lista cuando la app se abre. Por eso `DisplayScreen.kt` permite un reintento incluso ante un error de emparejamiento.

Por Wi-Fi cambia el comienzo: la app escanea el QR (o se escribe el código), encuentra la PC con el descubrimiento de la sección 5.1 y elige la clave por el identificador que anuncia la PC.

**El monitor virtual acompaña a la tablet.** Con `auto_display` (activado por defecto), el hilo de sesión lo prende cuando una tablet ya emparejada se conecta, antes de elegir la pantalla. Tras 10 segundos sin ninguna no lo apaga: lo **estaciona** en diagonal a un monitor, sin compartir borde, donde el mouse no llega (`park_virtual_display()`). Como Windows trae activado «Facilitar el movimiento del cursor entre pantallas», que hace saltar el mouse a monitores que no se tocan, `hold_cursor()` lo limita a los demás monitores y repone ese límite cada 50 ms. Sus ventanas pasan al principal, también las que se abran ahí después, y vuelven con la tablet. El motivo es que quitar o agregar un monitor deja en negro un segundo a los demás, y moverlo no. Si no hay una esquina libre, se apaga.

Se apaga de verdad al detener, al cerrar la ventana y al apagar Windows. No se toca si se transmite un monitor físico, ni si el virtual es el principal o el único. Las ventanas de programas abiertos como administrador no se pueden mover y quedan en el monitor estacionado. Si SideGlass se cierra de golpe, el monitor queda como estaba hasta la próxima vez que se abra.

### 3.2 Un cuadro de video, del escritorio a la tablet

1. **Aceptar.** `HostServer::Impl::run()` acepta la conexión y corre el handshake en un hilo corto. Solo un cliente autenticado llega a `serve_client()`.
2. **Negociar.** La app manda `ClientHello` con los límites de su decodificador, si soporta HEVC por hardware, el tamaño físico de su pantalla y, en Wi-Fi, su puerto UDP. `fit_stream_size()` achica la imagen lo justo para que entre. El host responde `Config`.
3. **Capturar.** `DxgiCapture::acquire_frame()` usa Desktop Duplication y dibuja el cursor encima con un shader.
4. **Decidir.** `FrameScheduler` (`host/src/frame_scheduler.hpp`) codifica apenas cambia algo, sobre una grilla que respeta el límite de fps sin retrasar cuadros nuevos. Con la imagen quieta espera 50 ms (`kSettle`), durante 1 s (`kRefine`) reenvía a `fps / 1,8` para afinar el texto y después baja a un refresco cada 100 ms (`kIdleGap`, ~10 fps). Si se pierde un cuadro por Wi-Fi, `refine()` vuelve al ritmo alto.
5. **Codificar.** Con AMF y tamaño nativo entra la textura BGRA directa. Si hay que escalar o se usa NVENC o Media Foundation, `d3d11_converter.cpp` pasa antes a NV12.
6. **Enviar.** Un hilo aparte saca los cuadros de una cola:
   - **USB (loopback):** un registro TCP cifrado por cuadro.
   - **Wi-Fi:** fragmentos UDP de hasta 1360 bytes, uno de paridad cada 6, espaciados por `UdpPacer`.
7. **Recibir.** En Wi-Fi, `UdpOpener` descarta datagramas falsos o repetidos, y `UdpFrameReassembler` arma el cuadro y recupera un fragmento perdido por grupo.
8. **Mostrar.** `H264Decoder` alimenta MediaCodec en modo asíncrono y dibuja en la `Surface`. A pesar del nombre, maneja H.264 y HEVC.

El codec preferido es HEVC si la tablet lo decodifica por hardware. `create_video_encoder()` prueba en orden: NVENC HEVC, NVENC H.264 (solo en GPU NVIDIA con driver 471.41 o posterior), AMF HEVC, AMF H.264, Media Foundation HEVC y Media Foundation H.264.

### 3.3 Un toque, de la tablet a Windows

1. `DisplayScreen.kt` interpreta el gesto y normaliza la posición a 0..65535 sobre el área del video.
2. Las acciones van a una cola. Los movimientos se pisan entre sí y salen como máximo uno cada 10 ms, para no acumular posiciones viejas.
3. `sendTouch()` escribe un paquete `Touch` por el canal TCP cifrado, también en Wi-Fi.
4. El hilo de control del host relee la posición actual del monitor al empezar un toque o clic derecho (`refresh_position()`), llama a `inject_touch_event()` para convertirla a coordenadas del escritorio virtual y usa `SendInput`. Si la sesión se corta en medio de un arrastre, `ButtonGuard` suelta el botón izquierdo.

Un dedo es clic y arrastre. Dos dedos mueven la rueda o, si no se desplazan, abren el panel de la app.

## 4. Datos y dónde se guardan

No hay base de datos ni servidor propio.

| Dónde | Qué | Escrito por |
|---|---|---|
| `%LOCALAPPDATA%\SideGlass\settings.ini` | Ajustes `clave=valor` (incluye `display_id` del monitor elegido y límites de la última tablet) | `save_settings()` en `gui.cpp` |
| `%LOCALAPPDATA%\SideGlass\pairing.key` | Clave de 32 bytes, cifrada con DPAPI para el usuario de Windows | `save_key()` en `secure.cpp` |
| `%LOCALAPPDATA%\SideGlass\sideglass.log` | Registro de la sesión; el anterior queda en `sideglass.anterior.log` | `log_sink.cpp` |
| `%LOCALAPPDATA%\SideGlass\consola.log` | Lo mismo, para los comandos de consola (`--bench`, `--list-displays`) | `log_sink.cpp` |
| `%LOCALAPPDATA%\SideGlass\stats.log` | Una línea por segundo de la última transmisión; la anterior queda en `stats.anterior.log` | `client_session.cpp` |
| `%LOCALAPPDATA%\SideGlass\setup.log` | Pasos de la configuración con administrador | `system_setup.cpp` |
| `SideGlass.apk` (junto al exe) | App Android suelta; se borra sola tras instalarla y se descarga de nuevo si falta | `package.ps1` / `download_apk()` en `updater.cpp` |
| `%LOCALAPPDATA%\SideGlass\platform-tools\adb.exe` | `adb` descargado desde la visita guiada si faltaba en el equipo | `download_adb()` en `updater.cpp` |
| `%LOCALAPPDATA%\SideGlass\monitor.txt` | Resolución y lado del monitor virtual al apagarlo, para reponerlos | `turn_off_virtual_display()` en `system_setup.cpp` |
| `C:\VirtualDisplayDriver\vdd_settings.xml` | Resoluciones del monitor virtual (archivo del driver) | `write_vdd_settings()` |
| `HKLM\SOFTWARE\SideGlass` | Marcas de lo que agregó el setup, para poder sacarlo | `system_setup.cpp` |
| Preferencias `sideglass_pairing` (app) | Claves de las PC, cifradas con Android Keystore | `PairingStore.kt` |
| Preferencias `twinscreen_prefs` (app) | Última IP y puerto escritos a mano | `ConnectViewModel.kt` |

Al arrancar, `migrate_data_dir()` pasa la carpeta `TwinScreen` a `SideGlass` si la nueva todavía no existe.

Los cambios de ajustes en la ventana se guardan al momento, pero la transmisión los toma en la **próxima sesión**. El botón "Reconectar ahora" fuerza ese paso.

## 5. Protocolo

Los enteros van en big endian. Las fuentes de verdad son `host/src/protocol.hpp`, `host/src/secure.hpp` y sus pares en Kotlin.

| Puerto | Uso | Abierto por |
|---|---|---|
| 55100/UDP | Descubrimiento | PC y app |
| 55101/TCP | Handshake, control y video por USB | PC |
| Puerto efímero UDP | Video por Wi-Fi | App; lo informa en `ClientHello` |

### 5.1 Descubrimiento

La PC emite cada 1,5 s, por cada interfaz activa, un texto sin cifrar:

```text
SIDEGLASS|2|<nombre de la PC>|<puerto>|<ancho>|<alto>|<fps>|<id de la clave>
```

También contesta lo mismo a quien le mande `SIDEGLASS_PING`. El id son los primeros 8 bytes de un SHA-256 sobre una etiqueta fija y la clave: sirve para reconocer la PC, no para conectarse.

La app escucha, pregunta al broadcast `.255` cada 4 s y borra las PC que no ve hace 12 s. Si pasados 6 s no encontró ninguna, recorre las 254 direcciones de la subred, como mucho cada 30 s (`shouldSweep()`).

### 5.2 Handshake SGL2

```mermaid
sequenceDiagram
    participant A as App
    participant P as PC
    A->>P: conexión TCP
    P->>A: "SGL2", versión, id de clave, reto PC (32 bytes)
    A->>P: "SGL2", versión, reto app, HMAC de la app (56 bytes)
    Note over P: si el HMAC no coincide, corta
    P->>A: HMAC de la PC (32 bytes)
    Note over A,P: desde acá, todo cifrado
    A->>P: ClientHello
    P->>A: Config
```

- La clave compartida autentica a las dos partes con HMAC-SHA256. De ella y de los dos retos salen tres claves de sesión: TCP hacia la app, TCP hacia la PC y UDP hacia la app.
- **TCP:** largo (4 bytes), cifrado AES-256-GCM y etiqueta (16). El contador es implícito y estricto: un registro alterado, repetido o salteado termina la sesión.
- **UDP:** contador (8 bytes), cifrado y etiqueta (16). La app acepta desorden dentro de una ventana de 1024 y descarta repetidos (`ReplayWindow`).

### 5.3 Paquetes dentro del canal TCP

Cada registro descifrado lleva un solo paquete: encabezado de 12 bytes (`TWNS`, tipo, flags, 2 reservados, largo u32) y contenido.

| Tipo | Nombre | Sentido | Contenido |
|---|---|---|---|
| `0x01` | Config | PC a app | Ancho, alto, fps y flags (bit 0: seguir decodificando tras una pérdida, bit 1: HEVC) |
| `0x02` | VideoFrame | PC a app | Un cuadro completo Annex-B |
| `0x03` | Touch | App a PC | Acción, x, y. Acciones: 0 bajar, 1 mover, 2 soltar, 3 clic derecho, 4 rueda |
| `0x04` | Ping | PC a app | Vacío |
| `0x05` | RequestKeyFrame | App a PC | Vacío |
| `0x06` | ClientHello | App a PC | Puerto UDP, flags, límites del decodificador, pantalla en mm |
| `0x07` | Feedback | App a PC | Demora de cola, cuadros perdidos, kbps, cuadros mostrados |

`ClientHello` admite 4, 12 o 16 bytes; los campos que faltan quedan en 0. Si la app no informa límites, el host asume 1920×1088.

### 5.4 Video por UDP

Encabezado de 20 bytes, también cifrado: `TW`, flags, reservado, id de cuadro, índice, cantidad de fragmentos, tamaño del cuadro y hora de envío en microsegundos. En los datagramas de paridad el índice es el número de grupo.

### 5.5 Cambiar el protocolo

1. Modificá C++ y Kotlin juntos y subí la versión en `secure.hpp` (`kProtocolVersion`) y `Secure.kt` (`PROTOCOL_VERSION`) si deja de ser compatible.
2. Regenerá los vectores con `sideglass_tests --write-vectors`.
3. Corré los tests de los dos lados: ambos comparan contra `protocol/vectors.txt`.

## 6. Concurrencia

### PC

| Hilo | Trabajo |
|---|---|
| Interfaz | Mensajes de Windows y dibujo; solo redibuja cuando algo cambia y pausa la vista previa si la ventana está oculta o minimizada (`window_on_screen()`) |
| `watcher_loop` | adb, emparejamiento inalámbrico de la visita guiada, pantallas y tipo de red |
| `task_loop` | Tareas del usuario, de a una (instalar app, setup, mover monitor, actualizar) |
| `preview_loop` | Vista previa por GDI, dos veces por segundo; solo se usa si falla la captura en vivo de `preview_capture.cpp` (Windows.Graphics.Capture, limitada a ~30 fps en el dispositivo de la ventana) |
| Aceptación | Un `select()` sobre el puerto TCP |
| Handshakes | Uno por conexión pendiente: hasta 8 en total y 4 por IP |
| Sesión | Captura y codificación, en orden |
| Control | Lee toques, pedidos de cuadro clave y feedback |
| Envío | Cifra y manda |
| `DiscoveryBeacon` | Anuncios y respuestas |

La interfaz y sus hilos comparten `Shared`, protegido por un mutex. El servidor publica su estado en `LiveStats`, que la ventana copia.

**No separes la captura de la codificación.** Las dos usan el mismo dispositivo D3D11, y un hilo bloqueado en `AcquireNextFrame` frena a AMF. Los números están en la sección 9.

### App

La lectura TCP, la recepción UDP y la entrega al decodificador son corrutinas en `Dispatchers.IO`. MediaCodec responde en un `HandlerThread` propio. El feedback y los pedidos de cuadro clave salen por un ejecutor de un solo hilo: escribir en TCP desde la corrutina UDP bloquearía la recepción cuando la red está congestionada.

Al recrearse la superficie puede haber dos sesiones superpuestas. `sessionGeneration` hace que solo la más nueva use la salida compartida.

## 7. Errores y recuperación

| Situación | Qué pasa |
|---|---|
| Handshake incompleto | La PC corta a los 4 s; la app espera como mucho 8 s por cada lectura del handshake |
| Cupo de handshakes lleno | Se descarta el más viejo de la IP que más ocupa (`handshake_to_drop()`) |
| Red lenta | Con 2 cuadros pendientes se saltean codificaciones. Nunca se tira un cuadro ya codificado, porque los siguientes dependen de él |
| Pérdida en Wi-Fi | La app sigue decodificando y pide un cuadro completo; repite el pedido cada 400 ms hasta que llega (`CleanFrameTracker`) |
| Arranque de la imagen | Por cable y por Wi-Fi, el decodificador espera un cuadro completo antes de dibujar; si no lo pudo tomar, lo vuelve a pedir |
| Se desenchufa el cable USB | Con el aviso de Android de que se sacó el cable (o tras un reintento fallido), la app busca durante 8 s la misma PC en la red, por su clave, y sigue por Wi-Fi. Al enchufarlo de nuevo, la PC la devuelve al cable |
| TCP mudo | La PC manda un Ping cada 2 s sin tráfico; la app corta a los 10 s |
| App muda en Wi-Fi | La PC cierra la sesión a los 10 s |
| Cambio de resolución | Termina la sesión y la app reconecta |
| Se pierde Desktop Duplication | Se vuelve a crear sin cerrar la sesión, si el tamaño no cambió |
| El codificador no responde en 100 ms | Se abandona el cuadro y se pide uno clave |
| Falla el decodificador | Termina la sesión y se reconecta |

La app reintenta hasta 3 veces, con 1,5 s entre intentos, y el contador vuelve a cero cuando hay imagen. Los errores de clave o de versión se reintentan una sola vez.

### Bitrate adaptativo (solo Wi-Fi)

La app manda `Feedback` cada 250 ms. `NetworkDelayEstimator` estima cuánto creció la demora sobre su mínimo reciente, que es la cola que se está formando en la red. `RateController` reacciona así:

| Condición | Efecto |
|---|---|
| Cola mayor a 80 ms o más de un cuadro perdido | Baja a 65 % |
| Cola mayor a 35 ms o un cuadro perdido | Baja a 85 % |
| Sin noticias por 1,2 s | Baja a 70 % |
| Cola menor a 15 ms y la red entrega al menos el 55 % del objetivo | Sube cerca de 8 % (mínimo 300 kbps), cada 750 ms o más |

Arranca en 6 Mbps o en el máximo configurado, si es menor. El piso es 1,5 Mbps. Los datagramas salen a 2,2 veces el bitrate, entre 2,5 y 60 Mbps, para evitar ráfagas.

## 8. Seguridad y privacidad

**Qué protege**

- Sin la clave no se ve la pantalla ni se mandan toques: antes del handshake no se interpreta ningún mensaje.
- Video, control y toques van cifrados y autenticados, por USB y por Wi-Fi.
- La clave no se imprime ni se escribe en `settings.ini`. Al copiar el código se le pide a Windows que no lo guarde en el historial del portapapeles.
- El proveedor de emparejamiento de la app exige el permiso `DUMP` y comprueba el UID de quien llama. La app tiene `allowBackup="false"`.
- El exe carga DLL solo desde System32. El proceso con administrador llama a `curl`, `tar`, `netsh` y `pnputil` por ruta completa.
- El driver se baja de una versión fija y se comprueba su SHA-256 antes de instalarlo.
- Las reglas de firewall valen solo para redes privadas.
- Un monitor físico se transmite únicamente si el usuario lo eligió.

**Qué no protege**

- El QR y el código **son la clave**. Quien los vea puede conectarse hasta que se genere una nueva.
- Las claves de sesión salen de la clave compartida, sin un intercambio efímero. Quien consiga la clave y haya grabado el tráfico podría descifrarlo.
- Todas las tablets emparejadas usan la misma clave: no se puede desemparejar una sola. "Generar clave nueva" desempareja a todas.
- El anuncio de red expone el nombre de la PC, la resolución y el id de la clave.

**Conexiones a internet**

- Al abrir, consulta las releases en la API de GitHub (`update_check.cpp`). Se puede apagar.
- Si el usuario lo pide, descarga actualizaciones o el APK de la misma versión desde GitHub Releases (`updater.cpp`, comprobados contra `SHA256SUMS.txt`), y desde la visita guiada puede descargar `adb` de Google (`dl.google.com`).
- El setup baja el driver si falta.
- El lector de QR usa Google Play services, con sus propios términos. Con el código manual no interviene.

## 9. Rendimiento medido

Todas las mediciones son del equipo de referencia. No hay medición de latencia total entre el escritorio y la tablet.

| Qué | Resultado | Fecha y condiciones |
|---|---|---|
| Codificación AMF | ~4,2 ms por cuadro | 2026-12-17, `--bench` |
| Codificación Media Foundation | ~7,5 ms | 2026-12-17, `--bench --encoder mf` |
| Con hilo de captura aparte | 9 a 13 fps, codificación 76 a 110 ms, captura a envío ~100 ms | 2026-12-17, cliente TCP simulado, escritorio quieto |
| Captura y codificación en un hilo | ~33 fps, codificación 4,5 ms, captura a envío 4,6 ms | Misma prueba |
| Transmisión por USB a la tablet | 29 fps en reposo, codificación ~4 ms, captura a envío ~4,5 ms | Versión 0.4, anotado el 2026-12-21 |
| Cifrado en la PC, cuadro de 69 KB | Menos de 0,1 ms en el percentil 99 | Sin fecha registrada |
| Descifrado del mismo cuadro | Mediana 0,021 ms | 2026-12-22, **en la JVM de la PC, no en la tablet** |

Los ~33 fps con el escritorio quieto eran el refresco en reposo del esquema anterior para un objetivo de 60, no un tope; con el `FrameScheduler` actual, tras 1 s quieto baja a ~10 fps.

La versión 0.5.0 agregó el cifrado y todavía no se midió en la tablet.

Para repetir las mediciones:

```powershell
.\host\build\Release\SideGlass.exe --bench 3 --bench-raw
.\host\build\Release\sideglass_tests.exe --bench
```

Si el benchmark da 0 cuadros, fijate que las pantallas estén encendidas: apagadas, Desktop Duplication no entrega nada. Durante una sesión el host las mantiene prendidas.

## 10. Decisiones técnicas

| Decisión | Alternativa descartada | Qué costó |
|---|---|---|
| Capturar y codificar en el mismo hilo | Hilo de captura propio | La captura espera a que termine cada codificación |
| NVENC y AMF nativos primero, Media Foundation de respaldo | Solo Media Foundation | Tres codificadores para mantener, y headers de AMF y NVENC en el repo |
| Entrada BGRA directa a AMF | Convertir siempre a NV12 | Solo sirve sin escalado, así que el conversor sigue existiendo |
| Conversión con shaders | `ID3D11VideoProcessor` (~15 ms por cuadro en esta GPU, según `d3d11_converter.hpp`) | Shaders propios |
| Achicar al límite del decodificador | Mandar siempre la resolución nativa | Pierde nitidez si no coincide. En la Redmi Pad SE, 1920×1200 pasa a 1736×1088 |
| Intra-refresh en Wi-Fi | Cuadro clave después de cada pérdida | Una imagen dañada tarda unos 0,5 s en curarse |
| UDP con paridad en Wi-Fi, TCP en USB | Un solo transporte | Dos caminos de recepción, y un datagrama más cada 6 |
| Clave compartida por QR, código o USB | Conexión abierta en la red local (así era antes de 0.5.0) | Hay que emparejar, y las versiones viejas no conectan |
| Un solo exe con el setup adentro y el APK suelto al lado | Embeber el APK en el exe o scripts de PowerShell separados | Hay que compilar la app antes de empaquetar y distribuir dos archivos en el zip (a cambio, el exe queda más chico y el APK se puede borrar tras instalarlo) |
| Driver oficial con versión y hash fijos | Paquete de winget, que no trae el driver | Actualizarlo exige cambiar el código |

La lista de resoluciones que se instala (`host/resources/vdd_settings.xml`) incluye 1728×1080 porque entra en decodificadores limitados a 1920×1088 sin escalar.

## 11. Pruebas

### Host

`host/tests/test_main.cpp` es un ejecutable sin framework, con 17 funciones de prueba. `ctest` lo registra como un único caso (`sideglass_tests`). Cubre:

- vectores del protocolo, registros alterados, repetidos y salteados;
- handshake correcto, clave equivocada, versión distinta, app vieja, plazo y cancelación;
- código de emparejamiento, clave cifrada en disco y QR;
- mezcla y limpieza de `vdd_settings.xml`, identificación del driver, resolución recomendada, aviso de red pública, comparación de versiones y migración de datos;
- ritmo de cuadros y refresco en reposo (`FrameScheduler`), verificación de `SHA256SUMS.txt` y reemplazo atómico de archivos (`replace_files`), y pasos de la visita guiada con emparejamiento inalámbrico (`tour.hpp`).

### App

Son 28 tests de JVM en `android/app/src/test`: 9 de seguridad, 4 de interoperabilidad, 12 de reensamblado UDP y 3 de estimación de demora.

`SecureInteropTest.kt` levanta el ejecutable de tests de C++ y prueba el handshake y el tráfico real por loopback. Necesita la variable `SIDEGLASS_INTEROP_EXE`; `scripts/package.ps1` la define.

### Qué no cubren

- Captura, codificadores y conversión de color: se prueban en vivo con `sideglass_tests --client`.
- La interfaz de los dos lados, los gestos y MediaCodec.
- La instalación real del driver y del firewall.

**No verificado en 0.5.0:** el flujo por Wi-Fi en una tablet real, la instalación de la app desde la visita guiada, el setup y la desinstalación en una PC limpia, y el workflow de GitHub Actions. Tampoco se probaron NVENC ni Media Foundation en placas NVIDIA o Intel.

## 12. Compilar, empaquetar y publicar

Requisitos: Visual Studio 2022 con C++, CMake 3.21 o posterior, JDK 17 y el SDK de Android 35.

El orden importa: CMake copia al lado de `SideGlass.exe` el APK que encuentra **al configurar** (`SideGlass.apk`). Si no hay ninguno, avisa y no lo copia.

```powershell
.\android\gradlew.bat -p android testDebugUnitTest lintDebug assembleDebug
cmake -S host -B host/build -G "Visual Studio 17 2022" -A x64
cmake --build host/build --config Release
ctest --test-dir host/build -C Release
```

`scripts/package.ps1` hace todo junto: tests, APK, exe, zip y `SHA256SUMS.txt` en `dist/`. **Borra `dist/` antes de armar.**

- **Versión:** sale de `VERSION`; la leen CMake y Gradle.
- **Firma del APK:** variables `SIDEGLASS_KEYSTORE*` o `android/keystore.properties`, que no va a git. Sin eso se empaqueta el APK de debug.
- **Firma del exe:** variable `SIDEGLASS_SIGN_THUMBPRINT`.
- Si falta la firma del APK, el zip termina en `-NO-PUBLICAR` y adentro lleva `AVISO-NO-PUBLICAR.txt`. Si falta la firma del exe, el zip sale publicable pero incluye `LEEME-SMARTSCREEN.txt`.

`.github/workflows/release.yml` arma el paquete en cada push a `main` y en cada pull request. Con una etiqueta `v<versión>` exige que coincida con `VERSION` y que esté el keystore del APK, y deja la release **en borrador**. El workflow no configura la firma del exe, así que por ahora su zip incluye el aviso de SmartScreen.

### Diagnóstico

| Necesito | Cómo |
|---|---|
| Ver las pantallas detectadas | `SideGlass.exe --list-displays` |
| Correr sin ventana | `SideGlass.exe --serve` |
| Hacer de tablet contra un `--serve` abierto | `sideglass_tests.exe --client <ip> <puerto> <clave> <segundos> [udp]` |
| Guardar el video codificado | `SideGlass.exe --bench 5 --dump salida.h264` |
| Ver fps, codificación y envío | `stats.log` |
| Ver decodificación en la tablet | `adb -s <serie> logcat -s TwinScreen` |

## 13. Limitaciones y deuda conocida

**Límites de diseño**

- Una tablet a la vez. Una segunda pasa el handshake, pero espera sin recibir nada hasta que termina la sesión activa o se vence su tiempo de lectura.
- No hay audio, teclado, multitáctil ni presión. El host acepta clic derecho, pero la app actual no tiene un gesto que lo mande.
- Los puertos están fijos en la ventana, el firewall y el túnel USB. `--port` cambia solo el servidor de consola.
- El descubrimiento y el video usan solo IPv4. El barrido de la app supone una subred `/24`.
- El refresco gradual (*intra-refresh*) de AMD en HEVC no hace nada: en una Radeon integrada (Renoir) un cuadro dañado seguía igual 3 segundos después. Por eso las pérdidas se reparan con un cuadro completo. En H.264 y NVENC no está medido.

**Deuda**

- `gui.cpp` ronda las 2900 líneas y mezcla ajustes, hilos y dibujo.
- Quedan nombres viejos (`twinscreen`, `H264Decoder`, `AmfH264Encoder`) que ya no describen lo que hacen.

## 14. Mapa del repo

```text
VERSION                  única fuente de la versión
host/CMakeLists.txt      exe y tests
host/src/                código del host
host/resources/          ícono, resoluciones del driver y plantillas de versión
host/tests/              tests de consola
host/third_party/        Dear ImGui y headers de AMD AMF y NVIDIA NVENC
android/app/src/main/    app: data/ (red, seguridad, video), domain/, ui/
android/app/src/test/    tests de JVM
protocol/vectors.txt     vectores compartidos entre C++ y Kotlin
scripts/package.ps1      arma la release en dist/
.github/workflows/       build y release en borrador
```

Por dónde empezar según lo que quieras tocar:

| Quiero cambiar | Archivos |
|---|---|
| Latencia, fps o bitrate | `host/src/client_session.cpp`, `host/src/frame_scheduler.hpp`, `host/src/amf_encoder.cpp`, `host/src/nvenc_encoder.cpp` |
| Color o escalado | `host/src/d3d11_converter.cpp`, `host/src/amf_encoder.cpp` |
| Pérdidas en Wi-Fi | `UdpFrameReassembler.kt`, `NetworkDelayEstimator.kt`, `RateController` en `host/src/udp_stream.hpp` |
| Compatibilidad con otra tablet | `H264Decoder.kt`, `fit_stream_size()` en `host/src/protocol.hpp` |
| Gestos | `DisplayScreen.kt`, `host/src/touch_input.cpp` |
| Emparejamiento | `host/src/secure.cpp`, `Secure.kt`, `PairingStore.kt`, `PairingProvider.kt` |
| Instalación del driver | `host/src/system_setup.cpp`, `host/src/logic.hpp` |
| Actualizaciones y APK | `host/src/updater.cpp`, `host/src/update_check.cpp` |
| Visita guiada | `host/src/tour.hpp`, `host/src/gui.cpp` |
| Aspecto de la ventana | `host/src/gui.cpp` |
