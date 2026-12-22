#pragma once

#include <optional>
#include <string>

namespace twinscreen {

// Repositorio de las releases: único lugar a cambiar si se publica en otro.
inline constexpr wchar_t kReleasesApiPath[] = L"/repos/TizianoBertinetti/twinscreen/releases?per_page=10";
inline constexpr wchar_t kReleasesUrl[] = L"https://github.com/TizianoBertinetti/twinscreen/releases";

// Pregunta a GitHub por las releases publicadas (un GET anónimo, sin datos de la PC ni del usuario).
// nullopt si no hay una más nueva o si falla cualquier cosa (sin red, repo privado, sin releases).
std::optional<std::string> check_for_update();

} // namespace twinscreen
