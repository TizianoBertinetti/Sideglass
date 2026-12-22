// Emparejamiento autenticado y cifrado (protocolo SGL2). Fuente de verdad junto con
// android/.../data/security/Secure.kt: se cambian juntos, con los vectores de protocol/vectors.txt.
//
// Clave de 32 bytes compartida (QR o código manual). Handshake en TCP, antes de cualquier mensaje:
//   PC  -> app: "SGL2" | versión u16 | 0 u16 | id de la clave (8) | reto PC (16)            = 32 bytes
//   app -> PC:  "SGL2" | versión u16 | 0 u16 | reto app (16) | HMAC(app)                    = 56 bytes
//   PC  -> app: HMAC(pc)                                                                    = 32 bytes
// Desde ahí todo va en AES-256-GCM, con una clave y un contador por sentido y por canal:
//   TCP: registros largo u32 | cifrado | etiqueta(16); nonce = 4 ceros + contador u64.
//   UDP (video PC -> app): contador u64 | cifrado | etiqueta(16); la app descarta repetidos.
#pragma once

#include <winsock2.h>
#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace twinscreen {

inline constexpr uint16_t kProtocolVersion = 2;
inline constexpr size_t kKeySize = 32;
inline constexpr size_t kNonceSize = 16;
inline constexpr size_t kMacSize = 32;
inline constexpr size_t kTagSize = 16;
inline constexpr size_t kHostHelloSize = 32;
inline constexpr size_t kClientReplySize = 56;
inline constexpr size_t kUdpCounterSize = 8;
inline constexpr size_t kUdpOverhead = kUdpCounterSize + kTagSize;

using Key = std::array<uint8_t, kKeySize>;
using Nonce16 = std::array<uint8_t, kNonceSize>;
using Mac = std::array<uint8_t, kMacSize>;
using KeyId = std::array<uint8_t, 8>;

bool random_bytes(std::span<uint8_t> out) noexcept;
Mac hmac_sha256(const Key& key, std::initializer_list<std::span<const uint8_t>> parts);
std::array<uint8_t, 32> sha256(std::span<const uint8_t> data);
bool constant_time_equal(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept;

// Identificador público de la clave: deja a la app elegir la clave de esta PC sin revelarla.
KeyId key_id(const Key& key);
std::string hex(std::span<const uint8_t> data);

std::array<uint8_t, kHostHelloSize> host_hello(const Key& key, const Nonce16& nonce_pc);
Mac client_mac(const Key& key, std::span<const uint8_t> hello, std::span<const uint8_t> reply_prefix);
Mac host_mac(const Key& key, std::span<const uint8_t> hello, std::span<const uint8_t> reply_prefix);
// channel: "tcp-h2c", "tcp-c2h" o "udp-h2c".
Key session_key(const Key& key, std::string_view channel, std::span<const uint8_t> nonce_pc,
                std::span<const uint8_t> nonce_client);

// AES-256-GCM con contador como nonce. No es seguro entre hilos: un objeto por sentido y canal.
class GcmStream {
public:
    GcmStream() = default;
    ~GcmStream();
    GcmStream(const GcmStream&) = delete;
    GcmStream& operator=(const GcmStream&) = delete;

    bool init(const Key& key) noexcept;
    // out = cifrado + etiqueta (plain.size() + 16 bytes).
    bool seal(uint64_t counter, std::span<const uint8_t> plain, uint8_t* out) noexcept;
    // sealed = cifrado + etiqueta; out recibe sealed.size() - 16 bytes. False si fue alterado.
    bool open(uint64_t counter, std::span<const uint8_t> sealed, uint8_t* out) noexcept;

private:
    BCRYPT_KEY_HANDLE key_ = nullptr;
};

// Registros TCP de una sesión. send() y recv() pueden usarse desde dos hilos distintos (uno cada uno).
class SecureChannel {
public:
    bool init(const Key& send_key, const Key& recv_key) noexcept;
    // Un registro con head + body. False si falla el cifrado o el socket.
    bool send(SOCKET sock, std::span<const uint8_t> head, std::span<const uint8_t> body = {});
    // Lee un registro completo. False si el socket falla, el largo es inválido o fue alterado.
    bool recv(SOCKET sock, std::vector<uint8_t>& plain, size_t max_plain);

    // Versiones sin socket, para tests y para el propio send/recv.
    bool seal_record(std::span<const uint8_t> head, std::span<const uint8_t> body, std::vector<uint8_t>& out);
    bool open_record(std::span<const uint8_t> sealed, std::vector<uint8_t>& plain);

private:
    GcmStream send_;
    GcmStream recv_;
    uint64_t send_counter_ = 0;
    uint64_t recv_counter_ = 0;
    std::vector<uint8_t> send_plain_;
    std::vector<uint8_t> send_wire_;
    std::vector<uint8_t> recv_wire_;
};

// Datagramas UDP de video (solo PC -> app).
class UdpSealer {
public:
    bool init(const Key& key) noexcept { return gcm_.init(key); }
    // out necesita plain.size() + kUdpOverhead bytes. Devuelve el largo escrito (0 = error).
    size_t seal(std::span<const uint8_t> plain, uint8_t* out) noexcept;

private:
    GcmStream gcm_;
    uint64_t counter_ = 0;
};

struct SessionKeys {
    Key tcp_h2c{};
    Key tcp_c2h{};
    Key udp_h2c{};
};

enum class HandshakeResult {
    Ok,
    OldApp,          // la app habla el protocolo viejo (sin cifrado)
    VersionMismatch, // la app usa otra versión de SGL
    Rejected,        // no tiene la clave: tablet sin emparejar
    Failed,          // red, tiempo agotado o basura
};

// Lado PC del handshake, con un plazo para el total. Sin Ok no hay que leer nada más del cliente.
HandshakeResult server_handshake(SOCKET sock, const Key& key, std::chrono::milliseconds timeout,
                                 SessionKeys& keys, uint16_t* client_version = nullptr,
                                 std::stop_token cancel = {});

// Código manual: la clave (32) + 3 bytes de control en base32 sin letras confundibles, en grupos de 4.
std::string pairing_code(const Key& key);
std::optional<Key> parse_pairing_code(std::string_view text);
std::string base64url(std::span<const uint8_t> data);
std::string pairing_uri(const Key& key, std::string_view pc_name);

// Clave de esta PC, cifrada con DPAPI (usuario actual). La crea si falta o no se puede leer.
std::optional<Key> load_or_create_key(const std::filesystem::path& file, std::string& error);
bool save_key(const std::filesystem::path& file, const Key& key);

} // namespace twinscreen
