#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace twinscreen {

// App de Android que acompaña al programa: va suelta al lado del exe para poder borrarla.
std::filesystem::path local_apk();

// Baja el APK de esta misma versión desde la release y comprueba su SHA-256. false + `err` si falla.
bool download_apk(std::string& err);

// Baja las Platform-Tools de Google (adb) a la carpeta de datos del programa.
bool download_adb(std::string& err);

// Baja el paquete de `version` ("1.2.3"), comprueba su SHA-256 y reemplaza el exe y el APK. El programa
// abierto sigue siendo el viejo hasta reiniciarlo. Si algo falla queda todo como estaba.
bool install_update(const std::string& version, std::string& err);

// Borra lo que dejó la actualización anterior. Reintenta: el proceso viejo puede estar cerrándose.
void clean_update_leftovers();

} // namespace twinscreen
