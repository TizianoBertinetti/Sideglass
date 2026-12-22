# SideGlass

Usá una tablet o un teléfono Android como segundo monitor de Windows, por cable USB o por Wi-Fi, con la pantalla táctil como mouse (clic, arrastre, clic derecho y rueda; no hay teclado).

Todo se maneja desde un solo programa, `SideGlass.exe`, que trae adentro la app para Android.

## Requisitos

- **PC:** Windows 10 u 11 de 64 bits. Se probó con una GPU AMD (Ryzen 5 5600G, codificador AMF). Con otras GPU usa Media Foundation, **que no se probó** en NVIDIA ni Intel.
- **Tablet o teléfono:** Android 8 o posterior. Se usó en una Redmi Pad SE (Android 15); **no se probó en otros equipos**.
- **Por USB:** [Android Platform-Tools](https://developer.android.com/tools/releases/platform-tools) (`adb`) y la Depuración USB activada. SideGlass no los incluye: busca `adb` en `adb\adb.exe` junto al exe, en el SDK de Android y en el `PATH`.
- **Por Wi-Fi:** la PC y la tablet en la misma red, marcada como **privada** en Windows.

## Descargar e instalar

1. En la sección **Releases** del repositorio, bajá `SideGlass-<versión>-windows-x64.zip` y `SHA256SUMS.txt`. Mientras el exe o el APK no tengan firma, el nombre termina en `-SIN-FIRMAR.zip` y adentro hay un `AVISO-SIN-FIRMAR.txt` que dice qué falta firmar.
2. Comprobá la descarga (PowerShell) y compará con `SHA256SUMS.txt`:

   ```powershell
   Get-FileHash .\SideGlass-*-windows-x64*.zip -Algorithm SHA256
   ```

3. Descomprimí el zip en una carpeta propia y abrí `SideGlass.exe`.
   - **SmartScreen:** mientras el exe no tenga firma digital, Windows muestra «Windows protegió su PC». Tocá **Más información → Ejecutar de todas formas**, solo si bajaste el archivo de este repositorio y el SHA-256 coincide.
4. En **Sistema**, tocá **Configurar Windows (administrador)**. Hace cuatro cosas:
   - Escribe las resoluciones en `C:\VirtualDisplayDriver\vdd_settings.xml`. Si ya tenías uno, lo respalda y solo agrega las que faltan.
   - Si no hay monitor virtual, descarga [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) 26.12.3 (firmado, unos 190 KB), comprueba su SHA-256 y lo instala. Si Windows pregunta si confiás en el editor, tocá **Instalar**.
   - Abre los puertos 55100/UDP y 55101/TCP en el firewall, solo para redes privadas.
   - Comprueba que el monitor virtual haya quedado instalado.

### La app en la tablet

- **Por USB (recomendado):** conectá el cable, aceptá «Permitir depuración USB» y en la sección **Tablet** tocá **Instalar app**. El emparejamiento es automático. HyperOS/MIUI puede pedir confirmar la instalación o activar «Instalar vía USB».
- **Sin cable:** bajá el APK de la misma release, abrilo en la tablet y permití instalar apps de origen desconocido para el navegador o el gestor de archivos que uses.

## Primer uso

1. Abrí SideGlass en la PC. Empieza a transmitir solo (se puede apagar en **Sistema**).
2. **USB:** con el cable conectado, la app se abre sola en la tablet, ya emparejada.
3. **Wi-Fi:** en la PC, sección **Tablet → Emparejar por Wi-Fi (mostrar QR)**. En la app, **Escanear QR** (o escribí el código que aparece debajo del QR). Es una sola vez por PC. Después elegí la PC en la lista.
4. En **Pantalla** elegí la resolución marcada como recomendada y arrastrá el monitor al lado donde tengas la tablet.

Con dos dedos (o la pestaña del borde izquierdo) se abre el panel de la app, con fps, Mbps y latencia de decodificación.

## Limitaciones

- Una tablet a la vez.
- La tablet funciona como mouse: no hay multitáctil, presión de lápiz ni teclado, y no hay audio.
- Sin monitor virtual no se transmite nada, salvo que elijas un monitor físico en **Pantalla a capturar** (la tablet muestra una copia).
- Con Media Foundation no hay intra-refresh: en Wi-Fi, después de una pérdida la imagen puede congelarse hasta que llega un cuadro clave.
- La calidad por Wi-Fi depende de la red; conviene la PC conectada por cable al router.
- La versión 0.5.0 (emparejamiento, cifrado y setup nuevo) se verificó con tests automáticos, **no se probó todavía en una tablet real ni en una PC limpia**.

## Seguridad

- Solo se conecta quien tiene la clave de 32 bytes de tu PC (QR, código o USB). Todo lo demás se corta antes de leer cualquier mensaje.
- Video, control y toques viajan cifrados con AES-256-GCM, con claves distintas por sesión, sentido y canal.
- El QR y el código **son la clave**: no los compartas ni los muestres en capturas. **Copiar código** le pide a Windows que no lo guarde en el historial del portapapeles ni lo sincronice; otros programas igual pueden leerlo mientras esté copiado. **Generar clave nueva** desempareja todos los equipos.
- La PC anuncia en la red local su nombre, la resolución y un identificador de la clave (no la clave) para que la app la encuentre.
- Por USB la clave se entrega por la entrada estándar de `adb` a un proveedor de la app que solo el shell de adb puede usar.

## Datos y privacidad

- No hay cuentas, telemetría ni servidores propios. El video no sale de tu red local o del cable.
- La PC guarda en `%LOCALAPPDATA%\SideGlass` los ajustes, los registros y la clave (cifrada con DPAPI). La app guarda la clave cifrada con Android Keystore.
- **Versión nueva:** al abrir, SideGlass consulta las releases en la API de GitHub. No envía datos tuyos (GitHub ve tu IP, como en cualquier visita). Se apaga en **Sistema**.
- **Lector de QR:** usa el de Google Play services, que procesa la imagen en el equipo; Google puede recolectar datos de diagnóstico según los [términos de ML Kit](https://developers.google.com/ml-kit/terms). Con el código manual no se usa.

## Desinstalar

1. En **Sistema**, tocá **Desinstalar la configuración (administrador)**: quita las reglas del firewall, el driver (solo si lo instaló SideGlass) y lo que se agregó en `vdd_settings.xml`. Lo que hayas cambiado después se conserva: antes de editarlo se guarda una copia al lado (`.bak`), y un archivo creado por SideGlass solo se borra si sigue igual.
2. Borrá `SideGlass.exe` y la carpeta `%LOCALAPPDATA%\SideGlass`.
3. En la tablet, desinstalá la app.

## Problemas y soporte

Abrí un *issue* en el repositorio con la versión, la GPU, el modelo de la tablet y el registro (**Sistema → Abrir carpeta de registros**: `sideglass.log`, `sideglass.anterior.log`, `stats.log`, `setup.log`). Revisalos antes de adjuntarlos: incluyen direcciones IP locales y el nombre de la PC, y algún mensaje de error o un registro de una versión anterior puede incluir rutas con tu nombre de usuario de Windows.

| Síntoma | Qué mirar |
|---|---|
| La app no encuentra la PC | Red marcada como privada, misma red, firewall configurado |
| «No está emparejada» | Emparejá de nuevo con el QR; puede haberse generado una clave nueva |
| Aviso de versiones distintas | Actualizá PC y tablet a la misma versión (**Actualizar app**) |
| Imagen a tirones | Elegí la resolución recomendada; por Wi-Fi, bajá el bitrate |

## Para quien desarrolla

```text
host/        SideGlass.exe (C++20): interfaz Dear ImGui, captura DXGI, AMD AMF / Media Foundation
android/     App (Kotlin, Compose, MediaCodec)
protocol/    Vectores de prueba compartidos entre C++ y Kotlin
scripts/     package.ps1: tests, APK, exe, zip y SHA-256 en dist/
```

Requisitos: Visual Studio 2022 (C++), CMake, JDK 17 y el SDK de Android (`ANDROID_HOME` o `android/local.properties`).

```powershell
$env:JAVA_HOME = "C:\Program Files\Microsoft\jdk-17.0.20.101-hotspot"
.\scripts\package.ps1
```

A mano: primero la app (CMake embebe el APK si existe al configurar), después el host.

```powershell
.\android\gradlew.bat -p android testDebugUnitTest lintDebug assembleDebug
cmake -S host -B host/build -G "Visual Studio 17 2022" -A x64
cmake --build host/build --config Release
ctest --test-dir host/build -C Release
.\host\build\Release\sideglass_tests.exe --bench    # costo del cifrado por cuadro
```

La versión sale del archivo `VERSION`. Una etiqueta `v<versión>` dispara el workflow, que deja la release **en borrador**. Con etiqueta, el workflow falla si no está el secreto `SIDEGLASS_KEYSTORE_BASE64`.

Diagnóstico sin ventana: `SideGlass.exe --help` (`--serve`, `--bench`, `--list-displays`, `--setup`, `--uninstall`).

### Protocolo

`host/src/secure.hpp` y `android/.../data/security/Secure.kt` describen el handshake y el cifrado (versión 2). Se cambian juntos, con los vectores de `protocol/vectors.txt`.

Costo medido del cifrado en la PC de desarrollo (cuadro de 69 KB, 50 Mbps a 90 fps): menos de 0,1 ms en el percentil 99, por TCP o por UDP. **En la tablet no se midió.**

## Licencia

MIT (`LICENSE`). Avisos de terceros en `THIRD_PARTY_NOTICES.md`.
