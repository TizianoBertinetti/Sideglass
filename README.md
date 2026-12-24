# SideGlass

![Windows](https://img.shields.io/badge/Windows-10%2F11-0078D6?logo=windows&logoColor=white)
![Android](https://img.shields.io/badge/Android-8.0%2B-3DDC84?logo=android&logoColor=white)
![Licencia MIT](https://img.shields.io/badge/licencia-MIT-blue)

**Usá una tablet o un teléfono Android como segundo monitor de Windows, por cable USB o por Wi-Fi.** La pantalla táctil hace de mouse: clic, arrastre y rueda.

[Versiones](https://github.com/TizianoBertinetti/sideglass/releases) · [Documentación técnica](docs/TECNICA.md) · [Cambios](CHANGELOG.md) · [Reportar un problema](https://github.com/TizianoBertinetti/sideglass/issues)

![SideGlass transmitiendo por USB: disposición de las pantallas, cuadros por segundo y latencia en la PC](docs/capturas/host.png)
<p align="center"><sub>Captura de la 0.4; la 0.5 suma la visita guiada.</sub></p>

## Por qué existe

Un segundo monitor cambia cómo trabajás, pero cuesta plata y lugar. Muchas veces ya hay uno en un cajón: la tablet. SideGlass la suma como un monitor más, al que arrastrás ventanas, y no como una copia de lo que ya ves.

## Qué hace

- **Windows la ve como un monitor más.** La acomodás en Configuración, al lado o arriba de tu pantalla.
- **La tocás y responde:** el dedo hace clic, arrastra y mueve la rueda.
- **La placa de video hace el trabajo pesado,** para que el procesador quede libre.
- **Si el Wi-Fi flojea, baja la calidad** antes que cortarse. Por cable no depende de la red.
- **Nadie más ve tu pantalla:** todo va cifrado y solo entra una tablet emparejada con tu PC.
- **Un solo programa hace la instalación:** agrega el monitor virtual, pone la app en la tablet y te guía.

No transmite audio, no tiene teclado ni multitáctil, y maneja una tablet a la vez.

## Instalar

Necesitás Windows 10 u 11 de 64 bits y Android 8 o posterior. Por USB, además, la depuración USB activada.

**Todavía no hay una versión publicada.** Cuando salga va a estar en [Releases](https://github.com/TizianoBertinetti/sideglass/releases); hasta entonces hay que [compilarla](#compilar).

1. Bajá `SideGlass-<versión>-windows-x64.zip` y descomprimilo. Para comprobar que es el original, abrí PowerShell en esa carpeta, escribí `Get-FileHash .\SideGlass-<versión>-windows-x64.zip` y compará el resultado con `SHA256SUMS.txt`.
2. Abrí `SideGlass.exe`. Windows puede mostrar «Windows protegió su PC» porque el programa todavía no tiene firma digital. Si lo bajaste de acá, tocá **Más información → Ejecutar de todas formas**.
3. En **Sistema**, tocá **Configurar Windows (administrador)**: instala el driver [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) y abre dos puertos del firewall, solo en redes privadas.
4. Seguí la visita guiada para instalar la app en la tablet. Por USB se empareja sola; por Wi-Fi, escaneás un QR una vez.

<details>
<summary><b>Si algo no anda</b></summary>

| Qué pasa | Qué mirar |
|---|---|
| La app no encuentra la PC | Misma red, marcada como **privada** en Windows, y el firewall configurado |
| «No está emparejada» | Emparejá de nuevo con el QR: puede haberse generado otra clave |
| Aviso de versiones distintas | Actualizá la PC y la tablet a la misma versión |
| Imagen a tirones | Elegí la resolución recomendada; por Wi-Fi, bajá la calidad o conectá la PC por cable al router |
| No instala por USB | SideGlass usa `adb`: si falta, la visita ofrece bajarlo de Google. HyperOS y MIUI pueden pedir activar «Instalar vía USB» |

Los registros están en **Sistema → Abrir carpeta de registros**. Revisalos antes de compartirlos: incluyen IP locales y el nombre de la PC.

</details>

<details>
<summary><b>Actualizar y desinstalar</b></summary>

- **Actualizar:** cuando hay una versión nueva, **Sistema → Actualizar y reiniciar** la baja y comprueba su SHA-256. Nunca lo hace sin que lo pidas.
- **Desinstalar:** en **Sistema**, tocá **Desinstalar la configuración (administrador)**, que quita las reglas del firewall y el driver si lo puso SideGlass. Después borrá el programa, `%LOCALAPPDATA%\SideGlass` y la app de la tablet.

</details>

## Dónde se probó

| Equipo | Estado |
|---|---|
| PC con Ryzen 5 5600G (AMD) y Redmi Pad SE, por USB | En uso con la 0.5.0 |
| Wi-Fi con la 0.5.0, y la instalación en una PC limpia | Falta probar en equipos reales |
| Placas NVIDIA e Intel | Programado, sin probar |
| Teléfonos y otras tablets | Sin probar |

En la PC de desarrollo, codificar un cuadro tarda unos 4 ms. La latencia total, de pantalla a pantalla, no está medida.

## Cómo funciona

```mermaid
flowchart LR
    VDD["Monitor virtual"] --> CAP["Captura (DXGI)"] --> ENC["Codificador de la placa"]
    ENC -->|"cifrado: USB por TCP, Wi-Fi por UDP"| APP["App Android (MediaCodec)"]
    APP -->|"toques"| INP["Mouse de Windows"]
```

- **Capturar y codificar en el mismo hilo.** Con hilos separados salían 9 a 13 cuadros por segundo; en uno solo, unos 33 con el escritorio quieto. A cambio, la captura espera a cada codificación.
- **Un camino para USB y otro para Wi-Fi.** Por cable alcanza con TCP; por Wi-Fi va UDP con paridad, para recuperar paquetes perdidos. A cambio, son dos recepciones para mantener.
- **Una clave compartida en vez de una red abierta.** A cambio hay que emparejar, y todas las tablets usan la misma clave.

El protocolo, la seguridad, las mediciones y el resto están en la [documentación técnica](docs/TECNICA.md).

## Compilar

Con Visual Studio 2022 (C++), CMake 3.21 o posterior, JDK 17 y el SDK de Android:

```powershell
.\android\gradlew.bat -p android testDebugUnitTest assembleDebug    # primero la app
cmake -S host -B host/build -G "Visual Studio 17 2022" -A x64
cmake --build host/build --config Release
ctest --test-dir host/build -C Release
```

Son 17 pruebas en C++ y 28 en Kotlin. No cubren la captura, los codificadores ni la interfaz.

## Privacidad y licencia

Sin cuentas, telemetría ni servidores propios: el video no sale de tu red o del cable. El QR y el código **son la clave**, no los compartas. Al abrir consulta en GitHub si hay una versión nueva (se apaga en **Sistema**), y el lector de QR es el de Google, que puede recolectar [datos de diagnóstico](https://developers.google.com/ml-kit/terms).

[MIT](LICENSE) © Tiziano Bertinetti. Componentes de terceros en [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
