# Cambios

## 0.5.0 (sin publicar)

Primera versión pensada para que la use otra persona.

### Seguridad
- La conexión ahora exige emparejamiento: clave de 32 bytes por QR, código manual o automática por USB.
- Autenticación mutua y AES-256-GCM en TCP y UDP, con claves separadas por sentido y canal y protección
  contra repeticiones. Un equipo sin emparejar no puede ver la pantalla ni mandar toques.
- La clave de la PC se guarda con DPAPI y la de la tablet con Android Keystore.
- Las DLL se cargan desde System32 y los programas del proceso elevado, por ruta completa.

### Instalación
- El setup instala el driver firmado de Virtual Display Driver (26.12.3, con SHA-256 comprobado) en vez
  del paquete de winget, que solo traía la app de control, y verifica que el monitor virtual quede instalado.
- No pisa una `vdd_settings.xml` existente: la respalda y solo agrega las resoluciones que faltan.
- Opción para quitar lo que agregó el setup, sin pisar lo que se haya cambiado después en `vdd_settings.xml`.
- Sin monitor virtual ya no se transmite un monitor físico, salvo que se lo elija.
- «Actualizar y reiniciar»: descarga la versión nueva, comprueba su SHA-256 y reemplaza el programa, con vuelta atrás si falla.
- La app de Android va suelta al lado del exe, que baja de 9 a menos de 2 MB. Se borra sola después de instalarla y vuelve con cada versión.
- Visita guiada: señala en la ventana qué tocar en cada paso, y puede instalar la app de la tablet por cable, por
  depuración inalámbrica o con un link. Si falta `adb`, ofrece bajarlo de Google.
- El exe ya no necesita el Visual C++ Redistributable y tiene información de versión.

### Video
- Codificador nativo de NVIDIA (NVENC), con latencia ultra baja e intra-refresh. Sin probar todavía en una placa NVIDIA.
- El programa abre también en Windows N, que no trae Media Foundation.
- El monitor virtual acompaña a la tablet: 10 segundos después de que se va queda fuera del alcance del mouse y
  sus ventanas pasan al monitor principal; al volver, todo regresa a su lugar. Al detener o cerrar se apaga.
  Se puede desactivar en Pantalla.
- La tablet a la derecha ya no se dibuja arriba cuando es más alta que el monitor.
- Mover la tablet de lado ya no puede dejar la imagen congelada: ante cualquier error la captura se vuelve a abrir.
- El límite de FPS se respeta: antes con 60 podían salir 85. Los cuadros repetidos ya no atrasan a los nuevos.
- Con la pantalla quieta, después de un segundo para afinar la imagen se mandan unos 10 cuadros por segundo en vez de 50.
- La ventana gasta cerca de la mitad de procesador: se dibuja solo si algo cambia, y la vista previa (30 FPS) se apaga si no se ve.
- Los equipos por USB se consultan al servidor de `adb` sin abrir un proceso cada segundo y medio.

### Arreglos
- Por Wi-Fi ya no quedan restos de la imagen anterior: ante una pérdida, la tablet pide un cuadro completo hasta recibirlo,
  y dejó de descartar cuadros cuando llegan varios juntos.
- Al desenchufar el cable, la tablet busca la misma PC por Wi-Fi y sigue sola.
- Si la tablet se desconectaba en medio de un arrastre, el botón del mouse quedaba apretado.
- Al mover la tablet de lugar durante una sesión, los toques caían donde estaba antes.
- La pantalla elegida se guarda por monitor: ya no cambia si Windows los reordena.

### Otros
- Logo nuevo.
- El programa pasa a llamarse SideGlass (exe, firewall, carpeta de datos). Los datos de `TwinScreen` se migran.
- Aviso de red pública, de versiones distintas entre PC y tablet y de versión nueva (se puede apagar).
- Con Media Foundation ya no se anuncia intra-refresh: la app pide un cuadro clave tras una pérdida.
- La resolución recomendada depende de lo que decodifica la tablet, no de un modelo en particular.
- La app solo barre la subred si no encontró ninguna PC.
- Se conserva el registro de la sesión anterior.

### Compatibilidad
- El protocolo cambió: la PC y la tablet tienen que tener las dos la 0.5.0 o posterior.
