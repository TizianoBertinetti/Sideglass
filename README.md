# SideGlass

Usá una tablet o un teléfono Android como segundo monitor de Windows, por cable USB o por Wi-Fi. La pantalla táctil hace de mouse: clic, arrastre y rueda. No hay teclado.

Todo se maneja desde un solo programa, `SideGlass.exe`, que instala la app para Android en la tablet y configura el monitor virtual. El monitor extra lo crea el driver [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver); SideGlass captura esa pantalla, la codifica por hardware y la manda a la tablet, que la decodifica y devuelve los toques.

![Ventana de SideGlass en la PC](docs/capturas/host.png)

## Qué hace

- Transmite un monitor virtual de Windows 10/11 a una app Android (8 o posterior), por USB (túnel `adb`) o por Wi-Fi.
- Codifica con el motor de tu placa: AMD AMF, NVIDIA NVENC o, en Intel y las demás, Media Foundation. Usa HEVC si la tablet lo decodifica por hardware y H.264 si no.
- Exige emparejamiento: sin la clave de tu PC no se ve la pantalla ni se mandan toques. Todo el tráfico va cifrado.
- Por Wi-Fi ajusta el bitrate según la congestión de la red y tolera pérdidas de paquetes.

## Requisitos

- **PC:** Windows 10 u 11 de 64 bits. Se probó con una GPU AMD (Ryzen 5 5600G). El soporte para NVIDIA (driver 471.41 o posterior) e Intel está programado, pero **todavía no se probó** en esas placas; si NVENC no arranca, usa Media Foundation.
- **Tablet o teléfono:** Android 8 o posterior. Se usó en una Redmi Pad SE (Android 15); **no se probó en otros equipos**.
- **Por USB:** [Android Platform-Tools](https://developer.android.com/tools/releases/platform-tools) (`adb`) y la Depuración USB activada. SideGlass no los incluye: si faltan, la visita guiada ofrece bajarlos de Google. Busca `adb` en `adb\adb.exe` junto al exe, en el SDK de Android y en el `PATH`.
- **Por Wi-Fi:** la PC y la tablet en la misma red, marcada como **privada** en Windows.

## Descargar e instalar

Todavía no hay una release publicada; la versión actual del código es la 0.5.0. Cuando exista, estará en [Releases](https://github.com/TizianoBertinetti/sideglass/releases). Mientras tanto se puede compilar (ver más abajo).

1. En **Releases**, bajá `SideGlass-<versión>-windows-x64.zip` y `SHA256SUMS.txt`. El exe todavía no tiene firma digital: Windows puede mostrar un aviso de SmartScreen, y `LEEME-SMARTSCREEN.txt` explica cómo seguir. Un zip que termina en `-NO-PUBLICAR` lleva una app Android de depuración.
2. Comprobá la descarga (PowerShell) y compará con `SHA256SUMS.txt`:

   ```powershell
   Get-FileHash .\SideGlass-*-windows-x64*.zip -Algorithm SHA256
   ```

3. Descomprimí el zip en una carpeta propia y abrí `SideGlass.exe`.
   - **SmartScreen:** mientras el exe no tenga firma digital, Windows muestra «Windows protegió su PC». Tocá **Más información → Ejecutar de todas formas**, solo si bajaste el archivo de este repositorio y el SHA-256 coincide.
4. En **Sistema**, tocá **Configurar Windows (administrador)**. Hace cuatro cosas:
   - Escribe las resoluciones en `C:\VirtualDisplayDriver\vdd_settings.xml`. Si ya tenías uno, lo respalda y solo agrega las que faltan.
   - Si no hay monitor virtual, descarga Virtual Display Driver 26.12.3 (firmado, unos 190 KB), comprueba su SHA-256 y lo instala. Si Windows pregunta si confiás en el editor, tocá **Instalar**.
   - Abre los puertos 55100/UDP y 55101/TCP en el firewall, solo para redes privadas.
   - Comprueba que el monitor virtual haya quedado instalado.

### La app en la tablet

- **Con la visita guiada:** al abrir SideGlass por primera vez pregunta si ya tenés la app y, si no, la instala por cable, por depuración inalámbrica (Android 11 o más nuevo) o te da el link. Después marca en la ventana qué tocar. Se repite desde **Tablet → Ver la visita guiada**.
- **Por USB (recomendado):** conectá el cable, aceptá «Permitir depuración USB» y en la sección **Tablet** tocá **Instalar app**. El emparejamiento es automático. HyperOS/MIUI puede pedir confirmar la instalación o activar «Instalar vía USB».
- **Sin cable:** bajá el APK de la misma release, abrilo en la tablet y permití instalar apps de origen desconocido para el navegador o el gestor de archivos que uses.

### Actualizaciones y espacio

Al abrir, SideGlass consulta GitHub (se puede apagar) y avisa si hay una versión nueva. En **Sistema**, **Actualizar y reiniciar** la descarga, comprueba su SHA-256 y reemplaza el programa; si algo falla, queda la versión que tenías. Nunca se actualiza sin que lo pidas.

La app de Android viene en el zip como `SideGlass.apk`. Una vez instalada en la tablet, **Sistema → Borrar la copia** la saca de la PC. Vuelve con cada versión nueva, y **Instalar app** la descarga si falta.

## Primer uso

1. Abrí SideGlass en la PC. Empieza a transmitir solo (se puede apagar en **Sistema**).
2. **USB:** con el cable conectado, la app se abre sola en la tablet, ya emparejada.
3. **Wi-Fi:** en la PC, sección **Tablet → Emparejar por Wi-Fi (mostrar QR)**. En la app, **Escanear QR** (o escribí el código que aparece debajo del QR). Es una sola vez por PC. Después elegí la PC en la lista.
4. En **Pantalla** elegí la resolución marcada como recomendada y arrastrá el monitor al lado donde tengas la tablet.

Con dos dedos quietos (o la pestaña del borde izquierdo) se abre el panel de la app, con fps, Mbps y latencia de decodificación. Con dos dedos que se desplazan se mueve la rueda.

## Cómo funciona por dentro

```mermaid
flowchart LR
    VDD["Monitor virtual<br/>(Virtual Display Driver)"] --> CAP["Captura<br/>Desktop Duplication"]
    CAP --> ENC["Codificador<br/>AMF, NVENC o Media Foundation"]
    ENC --> NET["Cifrado AES-256-GCM"]
    NET -- "USB: TCP 55101 por adb<br/>Wi-Fi: UDP con paridad" --> DEC["App Android<br/>MediaCodec"]
    DEC --> SCR["Pantalla de la tablet"]
    SCR -- "toques, por TCP cifrado" --> INP["SendInput<br/>(mouse de Windows)"]
```

El host (C++20) captura, codifica y envía; la app (Kotlin, Compose) recibe, decodifica y dibuja. El descubrimiento usa UDP 55100 y la conexión TCP 55101. Decisiones que dan forma al programa:

- **Capturar y codificar en el mismo hilo.** Las dos etapas comparten el dispositivo D3D11, y un hilo de captura aparte bloqueado en `AcquireNextFrame` frenaba al codificador: en una prueba con la captura separada salieron 9 a 13 fps con 76 a 110 ms de codificación, contra unos 33 fps y 4,5 ms en un solo hilo (escritorio quieto, 2026-12-17). Costo: la captura espera a que termine cada codificación.
- **Achicar la imagen al límite del decodificador.** La app informa lo que aguanta su MediaCodec y el host escala lo justo. En la Redmi Pad SE, 1920×1200 pasa a 1736×1088. Costo: pierde algo de nitidez cuando el tamaño no coincide, y por eso el setup agrega resoluciones como 1728×1080 que entran sin escalar.
- **USB por TCP, Wi-Fi por UDP con paridad.** Por cable un registro TCP cifrado por cuadro es simple y seguro. Por Wi-Fi los cuadros salen en fragmentos de hasta 1360 bytes con uno de paridad cada 6, y un ritmo de envío que evita ráfagas. Costo: dos caminos de recepción y un datagrama más cada seis.
- **Bitrate adaptativo y intra-refresh en Wi-Fi.** La app mide cuánto crece la demora sobre su mínimo (la cola que se forma en la red) y la PC baja el bitrate antes de que haya pérdidas. Con AMF y NVENC, el intra-refresh renueva la imagen por franjas en unos 0,5 s tras una pérdida, sin esperar un cuadro clave. Costo: una imagen dañada tarda ese tiempo en curarse.
- **Clave compartida en lugar de red abierta.** Se empareja una vez con QR, código o USB, y el handshake autentica a las dos partes con HMAC-SHA256; las claves de sesión salen de esa clave y de dos retos. Costo: hay que emparejar, todas las tablets comparten la misma clave y las versiones anteriores a la 0.5.0 no conectan.

## Compilar y probar

Requisitos: Visual Studio 2022 (C++), CMake 3.21 o posterior, JDK 17 y el SDK de Android (`ANDROID_HOME` o `android/local.properties`).

```text
host/        SideGlass.exe (C++20): interfaz Dear ImGui, captura DXGI, AMF / NVENC / Media Foundation
android/     App (Kotlin, Compose, MediaCodec)
protocol/    Vectores de prueba compartidos entre C++ y Kotlin
scripts/     package.ps1: tests, APK, exe, zip y SHA-256 en dist/
```

```powershell
$env:JAVA_HOME = "C:\Program Files\Microsoft\jdk-17.0.20.101-hotspot"
.\scripts\package.ps1
```

`package.ps1` corre los tests y arma el zip y `SHA256SUMS.txt` en `dist/` (borra `dist/` antes). A mano: primero la app (CMake copia el APK al lado del exe si existe al configurar), después el host.

```powershell
.\android\gradlew.bat -p android testDebugUnitTest lintDebug assembleDebug
cmake -S host -B host/build -G "Visual Studio 17 2022" -A x64
cmake --build host/build --config Release
ctest --test-dir host/build -C Release
.\host\build\Release\sideglass_tests.exe --bench    # costo del cifrado por cuadro
```

Hay 17 pruebas en C++ (protocolo, handshake, emparejamiento, setup del driver, ritmo de cuadros, actualización y visita guiada) y 28 tests de JVM en la app (seguridad, interoperabilidad con el host, reensamblado UDP y estimación de demora). No cubren la captura, los codificadores, la interfaz ni la instalación real del driver.

Medido en la PC de desarrollo: AMF codifica un cuadro en unos 4,2 ms y Media Foundation en unos 7,5 ms (`--bench`, 2026-12-17); cifrar un cuadro de 69 KB cuesta menos de 0,1 ms en el percentil 99. **No se midió la latencia total ni el cifrado en la tablet.**

La versión sale del archivo `VERSION`. Una etiqueta `v<versión>` dispara el workflow, que deja la release **en borrador**; con etiqueta, falla si falta alguno de los cuatro secretos de la firma del APK. Diagnóstico sin ventana: `SideGlass.exe --help` (`--serve`, `--bench`, `--list-displays`, `--setup`, `--uninstall`).

## Limitaciones

- Una tablet a la vez.
- La tablet funciona como mouse: no hay multitáctil, presión de lápiz ni teclado, y no hay audio.
- Sin monitor virtual no se transmite nada, salvo que elijas un monitor físico en **Pantalla a capturar** (la tablet muestra una copia).
- Con Media Foundation no hay intra-refresh: en Wi-Fi, después de una pérdida la app pide un cuadro clave y la imagen puede congelarse hasta que llega.
- La calidad por Wi-Fi depende de la red; conviene la PC conectada por cable al router.
- Descubrimiento y video solo por IPv4.
- La versión 0.5.0 se usó por USB, con el cifrado nuevo, en una Redmi Pad SE. **Falta probar** en equipos reales el Wi-Fi de esta versión, la instalación de la app desde la visita guiada y la del driver en una PC limpia.

## Datos y privacidad

- No hay cuentas, telemetría ni servidores propios. El video no sale de tu red local o del cable.
- La PC guarda en `%LOCALAPPDATA%\SideGlass` los ajustes, los registros y la clave (cifrada con DPAPI). La app guarda la clave cifrada con Android Keystore.
- El QR y el código **son la clave**: no los compartas ni los muestres en capturas. **Copiar código** le pide a Windows que no lo guarde en el historial del portapapeles ni lo sincronice; otros programas igual pueden leerlo mientras esté copiado. **Generar clave nueva** desempareja todos los equipos.
- La PC anuncia en la red local su nombre, la resolución y un identificador de la clave (no la clave) para que la app la encuentre.
- Por USB la clave se entrega por la entrada estándar de `adb` a un proveedor de la app que solo el shell de adb puede usar.
- **Versión nueva:** al abrir, SideGlass consulta las releases en la API de GitHub. No envía datos tuyos (GitHub ve tu IP, como en cualquier visita). Se apaga en **Sistema**.
- **Lector de QR:** usa el de Google Play services, que procesa la imagen en el equipo; Google puede recolectar datos de diagnóstico según los [términos de ML Kit](https://developers.google.com/ml-kit/terms). Con el código manual no se usa.

### Desinstalar

1. En **Sistema**, tocá **Desinstalar la configuración (administrador)**: quita las reglas del firewall, el driver (solo si lo instaló SideGlass) y lo que se agregó en `vdd_settings.xml`. Lo que hayas cambiado después se conserva: antes de editarlo se guarda una copia al lado (`.bak`), y un archivo creado por SideGlass solo se borra si sigue igual.
2. Borrá `SideGlass.exe` y la carpeta `%LOCALAPPDATA%\SideGlass`.
3. En la tablet, desinstalá la app.

## Reportar un problema

Abrí un [issue](https://github.com/TizianoBertinetti/sideglass/issues) con la versión, la GPU, el modelo de la tablet y el registro (**Sistema → Abrir carpeta de registros**: `sideglass.log`, `sideglass.anterior.log`, `stats.log`, `setup.log`). Revisalos antes de adjuntarlos: incluyen direcciones IP locales y el nombre de la PC, y algún mensaje de error o un registro de una versión anterior puede incluir rutas con tu nombre de usuario de Windows.

| Síntoma | Qué mirar |
|---|---|
| La app no encuentra la PC | Red marcada como privada, misma red, firewall configurado |
| «No está emparejada» | Emparejá de nuevo con el QR; puede haberse generado una clave nueva |
| Aviso de versiones distintas | Actualizá PC y tablet a la misma versión (**Actualizar app**) |
| Imagen a tirones | Elegí la resolución recomendada; por Wi-Fi, bajá el bitrate |

## Licencia

MIT (`LICENSE`). Avisos de terceros en `THIRD_PARTY_NOTICES.md`.
