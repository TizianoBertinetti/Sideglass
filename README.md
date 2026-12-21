# TwinScreen

Usa tu tablet Android (Redmi Pad SE 11", 1920×1200) como segundo monitor inalámbrico (Wi-Fi) o por USB para Windows, con soporte táctil y baja latencia.

![Interfaz de escritorio de Sideglass](docs/capturas/host.png)

## Uso: un solo programa

`TwinScreen.exe` hace todo desde su propia ventana:

1. Abrilo (doble clic). Arranca a transmitir solo (se puede desactivar en Calidad y opciones).
2. USB: conectá la tablet con la Depuración USB activada. TwinScreen crea el túnel `adb reverse` y abre la app en la tablet ya conectada. Si la app no está instalada, el botón Instalar app la instala (el `.apk` viene adentro del exe; HyperOS puede pedir confirmar en la tablet).
3. Wi-Fi: abrí la app en la tablet; encuentra la PC sola en la misma red.
4. Primera vez: el botón Configurar Windows (pide permiso de administrador) instala el monitor virtual si falta, agrega las resoluciones para la tablet (1728×1080 recomendada, sin escalado) y abre los puertos 55100/UDP y 55101/TCP del firewall en red privada. Después elegí la resolución del monitor virtual en la misma ventana.

La ventana muestra fps, Mbps, tiempo de codificación y captura a envío en vivo, el estado de la tablet, del monitor virtual y del firewall, y un registro. Configuración, registros y `stats.log` quedan en `%LOCALAPPDATA%\TwinScreen`.

Requisitos: Windows 10/11 x64, GPU AMD (AMF) u otra con Media Foundation, y [Android Platform-Tools](https://developer.android.com/tools/releases/platform-tools) para USB (se busca en el SDK de Android, en el `PATH` o en `adb\adb.exe` junto al exe).

## Arquitectura (v0.4)

```mermaid
flowchart LR
    subgraph PC["Windows Host (TwinScreen.exe, C++20)"]
        MON["Monitor virtual"] -->|"Captura"| DXGI["DXGI"]
        DXGI --> ENC["AMD AMF (VCN ~4 ms) / Media Foundation"]
        UI["Dear ImGui"] --- ENC
    end

    ENC -->|"UDP 55100 (FEC + bitrate adaptativo) o ADB reverse"| DEC["MediaCodec low-latency (Android)"]
    DEC --> TAB["Tablet Android (Kotlin y Compose)"]
    TAB -->|"Táctil a mouse (TCP 55101)"| PC
```

```text
TwinScreen/
├── host/       # TwinScreen.exe (C++20): interfaz Dear ImGui + servidor DXGI + AMD AMF / Media Foundation H.264
└── android/    # App Android: Kotlin + Compose + MediaCodec HW low-latency + TCP/UDP
```

| Componente | Cómo funciona |
|---|---|
| Host Windows (`host/`) | Captura el monitor virtual con DXGI, codifica con AMD AMF (VCN, ~4 ms por frame; convierte el color directo desde BGRA) o, si no hay AMD, con Media Foundation y shaders. Sube la prioridad de GPU para no quedar detrás de un juego, encodea apenas cambia la pantalla y mantiene 30 fps de refresco en reposo para que el texto quede nítido. Mientras hay una tablet conectada mantiene las pantallas encendidas. |
| Resolución automática | La app informa los límites de su decoder de hardware y el host elige el tamaño más grande compatible. La Redmi Pad SE (Snapdragon 680) decodifica hasta 1920×1088, así que un monitor virtual 1920×1200 se transmite a 1736×1088. Para no escalar nada, poné el monitor virtual en 1728×1080. |
| Wi-Fi y bitrate adaptativo | Video por UDP con FEC, intra-refresh (una pérdida se cura sola en ~0,5 s en vez de congelar la imagen) y bitrate adaptativo: la app mide cuánto se encola la red y el host ajusta el bitrate desde 1,5 Mbps hasta el máximo elegido. Para mejor resultado, conectá la PC al router por cable. |
| HDR | Si Windows tiene HDR activo en el monitor virtual, el host lo apaga porque la tablet es SDR y con HDR los colores se ven lavados (se puede mantener desde Calidad y opciones). |
| Cliente Android (`android/`) | Decoder `c2.qti.avc.decoder.low_latency` con opciones de baja latencia de Qualcomm, siempre muestra el frame más nuevo y traduce toques a mouse en Windows. HUD con 2 dedos o botón: transporte, resolución, fps, Mbps y latencia de decodificación. |

## Compilar

Primero la app Android (así queda embebida en el exe), después el host:

```powershell
$env:JAVA_HOME = "C:\Program Files\Microsoft\jdk-17.0.20.101-hotspot"
.\android\gradlew.bat -p android testDebugUnitTest assembleDebug
cmake -S host -B host/build -G "Visual Studio 17 2022" -A x64
cmake --build host/build --config Release
```

Resultado: `host\build\Release\TwinScreen.exe` (único archivo a distribuir). Si el `.apk` no existe al configurar CMake, el exe se compila igual pero sin la app adentro.

### Línea de comandos (diagnóstico)

```powershell
.\host\build\Release\TwinScreen.exe --help
.\host\build\Release\TwinScreen.exe --list-displays
.\host\build\Release\TwinScreen.exe --serve --bitrate 30M      # servidor sin ventana
.\host\build\Release\TwinScreen.exe --bench 5                   # captura + encode sin tablet
.\host\build\Release\TwinScreen.exe --bench 3 --bench-raw       # velocidad pura del encoder
```
