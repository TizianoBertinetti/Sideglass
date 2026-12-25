#include "secure.hpp"

#include "net_raii.hpp"
#include "protocol.hpp"

#include <wincrypt.h>
#include <dpapi.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <system_error>

namespace twinscreen {

namespace {

constexpr std::array<uint8_t, 4> kSecureMagic = {'S', 'G', 'L', '2'};
constexpr std::string_view kCrockford = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
constexpr size_t kCodeChecksum = 3;

std::span<const uint8_t> bytes(std::string_view s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

std::array<uint8_t, 12> gcm_nonce(uint64_t counter) {
    std::array<uint8_t, 12> n{};
    for (int i = 0; i < 8; ++i) n[4 + i] = static_cast<uint8_t>(counter >> (56 - 8 * i));
    return n;
}

BCRYPT_ALG_HANDLE aes_gcm_algorithm() {
    static const BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE h = nullptr;
        if (BCryptOpenAlgorithmProvider(&h, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return BCRYPT_ALG_HANDLE{};
        if (BCryptSetProperty(h, BCRYPT_CHAINING_MODE, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                              sizeof(BCRYPT_CHAIN_MODE_GCM), 0) != 0) {
            BCryptCloseAlgorithmProvider(h, 0);
            return BCRYPT_ALG_HANDLE{};
        }
        return h;
    }();
    return alg;
}

// Lee exactamente out.size() bytes sin pasar del plazo total (mandar de a un byte no lo estira).
// Espera en tramos cortos para que se pueda cancelar sin cerrar el socket desde otro hilo.
bool recv_before(SOCKET sock, std::span<uint8_t> out, std::chrono::steady_clock::time_point deadline,
                 const std::stop_token& cancel) {
    size_t got = 0;
    while (got < out.size()) {
        const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0 || cancel.stop_requested()) return false;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        timeval tv{};
        tv.tv_usec = static_cast<long>(std::min<long long>(left.count(), 20'000));
        const int ready = select(0, &rfds, nullptr, nullptr, &tv);
        if (ready < 0) return false;
        if (ready == 0) continue;
        const int n = recv(sock, reinterpret_cast<char*>(out.data() + got), static_cast<int>(out.size() - got), 0);
        if (n <= 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

} // namespace

bool random_bytes(std::span<uint8_t> out) noexcept {
    return BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

Mac hmac_sha256(const Key& key, std::initializer_list<std::span<const uint8_t>> parts) {
    Mac out{};
    std::vector<uint8_t> data;
    for (const auto& p : parts) data.insert(data.end(), p.begin(), p.end());
    BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, const_cast<PUCHAR>(key.data()), static_cast<ULONG>(key.size()),
               data.data(), static_cast<ULONG>(data.size()), out.data(), static_cast<ULONG>(out.size()));
    return out;
}

std::array<uint8_t, 32> sha256(std::span<const uint8_t> data) {
    std::array<uint8_t, 32> out{};
    BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(data.data()),
               static_cast<ULONG>(data.size()), out.data(), static_cast<ULONG>(out.size()));
    return out;
}

bool constant_time_equal(std::span<const uint8_t> a, std::span<const uint8_t> b) noexcept {
    if (a.size() != b.size()) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

std::string hex(std::span<const uint8_t> data) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 15]);
    }
    return out;
}

KeyId key_id(const Key& key) {
    std::vector<uint8_t> data;
    constexpr std::string_view label = "sideglass2|id|";
    data.insert(data.end(), label.begin(), label.end());
    data.insert(data.end(), key.begin(), key.end());
    const auto digest = sha256(data);
    KeyId id{};
    std::copy_n(digest.begin(), id.size(), id.begin());
    return id;
}

std::array<uint8_t, kHostHelloSize> host_hello(const Key& key, const Nonce16& nonce_pc) {
    std::array<uint8_t, kHostHelloSize> hello{};
    std::memcpy(hello.data(), kSecureMagic.data(), 4);
    write_be16(hello.data() + 4, kProtocolVersion);
    const auto id = key_id(key);
    std::memcpy(hello.data() + 8, id.data(), id.size());
    std::memcpy(hello.data() + 16, nonce_pc.data(), nonce_pc.size());
    return hello;
}

Mac client_mac(const Key& key, std::span<const uint8_t> hello, std::span<const uint8_t> reply_prefix) {
    return hmac_sha256(key, {bytes("sideglass2|client|"), hello, reply_prefix});
}

Mac host_mac(const Key& key, std::span<const uint8_t> hello, std::span<const uint8_t> reply_prefix) {
    return hmac_sha256(key, {bytes("sideglass2|host|"), hello, reply_prefix});
}

Key session_key(const Key& key, std::string_view channel, std::span<const uint8_t> nonce_pc,
                std::span<const uint8_t> nonce_client) {
    const std::string label = "sideglass2|enc|" + std::string(channel) + "|";
    return hmac_sha256(key, {bytes(label), nonce_pc, nonce_client});
}

GcmStream::~GcmStream() {
    if (key_) BCryptDestroyKey(key_);
}

bool GcmStream::init(const Key& key) noexcept {
    if (key_) {
        BCryptDestroyKey(key_);
        key_ = nullptr;
    }
    const auto alg = aes_gcm_algorithm();
    return alg && BCryptGenerateSymmetricKey(alg, &key_, nullptr, 0, const_cast<PUCHAR>(key.data()),
                                             static_cast<ULONG>(key.size()), 0) == 0;
}

bool GcmStream::seal(uint64_t counter, std::span<const uint8_t> plain, uint8_t* out) noexcept {
    if (!key_) return false;
    auto nonce = gcm_nonce(counter);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce.data();
    info.cbNonce = static_cast<ULONG>(nonce.size());
    info.pbTag = out + plain.size();
    info.cbTag = kTagSize;
    ULONG written = 0;
    return BCryptEncrypt(key_, const_cast<PUCHAR>(plain.data()), static_cast<ULONG>(plain.size()), &info, nullptr, 0,
                         out, static_cast<ULONG>(plain.size()), &written, 0) == 0 &&
           written == plain.size();
}

bool GcmStream::open(uint64_t counter, std::span<const uint8_t> sealed, uint8_t* out) noexcept {
    if (!key_ || sealed.size() < kTagSize) return false;
    const size_t len = sealed.size() - kTagSize;
    auto nonce = gcm_nonce(counter);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info;
    BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce.data();
    info.cbNonce = static_cast<ULONG>(nonce.size());
    info.pbTag = const_cast<PUCHAR>(sealed.data() + len);
    info.cbTag = kTagSize;
    ULONG written = 0;
    return BCryptDecrypt(key_, const_cast<PUCHAR>(sealed.data()), static_cast<ULONG>(len), &info, nullptr, 0, out,
                         static_cast<ULONG>(len), &written, 0) == 0 &&
           written == len;
}

bool SecureChannel::init(const Key& send_key, const Key& recv_key) noexcept {
    send_counter_ = 0;
    recv_counter_ = 0;
    return send_.init(send_key) && recv_.init(recv_key);
}

bool SecureChannel::seal_record(std::span<const uint8_t> head, std::span<const uint8_t> body,
                                std::vector<uint8_t>& out) {
    send_plain_.assign(head.begin(), head.end());
    send_plain_.insert(send_plain_.end(), body.begin(), body.end());
    out.resize(4 + send_plain_.size() + kTagSize);
    write_be32(out.data(), static_cast<uint32_t>(send_plain_.size() + kTagSize));
    return send_.seal(send_counter_++, send_plain_, out.data() + 4);
}

bool SecureChannel::open_record(std::span<const uint8_t> sealed, std::vector<uint8_t>& plain) {
    if (sealed.size() < kTagSize) return false;
    plain.resize(sealed.size() - kTagSize);
    if (!recv_.open(recv_counter_, sealed, plain.data())) return false;
    ++recv_counter_;
    return true;
}

bool SecureChannel::send(SOCKET sock, std::span<const uint8_t> head, std::span<const uint8_t> body) {
    return seal_record(head, body, send_wire_) && send_all(sock, send_wire_);
}

bool SecureChannel::recv(SOCKET sock, std::vector<uint8_t>& plain, size_t max_plain) {
    std::array<uint8_t, 4> len_bytes{};
    if (!recv_all(sock, len_bytes)) return false;
    const size_t len = read_be32(len_bytes.data());
    if (len < kTagSize || len > max_plain + kTagSize) return false;
    recv_wire_.resize(len);
    return recv_all(sock, recv_wire_) && open_record(recv_wire_, plain);
}

size_t UdpSealer::seal(std::span<const uint8_t> plain, uint8_t* out) noexcept {
    const uint64_t counter = counter_++;
    write_be32(out, static_cast<uint32_t>(counter >> 32));
    write_be32(out + 4, static_cast<uint32_t>(counter));
    if (!gcm_.seal(counter, plain, out + kUdpCounterSize)) return 0;
    return plain.size() + kUdpOverhead;
}

HandshakeResult server_handshake(SOCKET sock, const Key& key, std::chrono::milliseconds timeout,
                                 SessionKeys& keys, uint16_t* client_version, std::stop_token cancel) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    Nonce16 nonce_pc{};
    if (!random_bytes(nonce_pc)) return HandshakeResult::Failed;
    const auto hello = host_hello(key, nonce_pc);
    if (!send_all(sock, hello)) return HandshakeResult::Failed;

    std::array<uint8_t, kClientReplySize> reply{};
    const std::span<uint8_t> all(reply);
    if (!recv_before(sock, all.first(4), deadline, cancel)) return HandshakeResult::Failed;
    // La app vieja manda su ClientHello ("TWNS...") sin esperar ningún reto.
    if (std::memcmp(reply.data(), kMagic.data(), 4) == 0) return HandshakeResult::OldApp;
    if (std::memcmp(reply.data(), kSecureMagic.data(), 4) != 0) return HandshakeResult::Failed;
    if (!recv_before(sock, all.subspan(4, 4), deadline, cancel)) return HandshakeResult::Failed;
    const uint16_t version = read_be16(reply.data() + 4);
    if (client_version) *client_version = version;
    if (version != kProtocolVersion) return HandshakeResult::VersionMismatch;
    if (!recv_before(sock, all.subspan(8), deadline, cancel)) return HandshakeResult::Failed;

    const auto prefix = all.first(kClientReplySize - kMacSize);
    const auto expected = client_mac(key, hello, prefix);
    if (!constant_time_equal(expected, all.last(kMacSize))) return HandshakeResult::Rejected;
    const auto proof = host_mac(key, hello, prefix);
    if (!send_all(sock, proof)) return HandshakeResult::Failed;

    const auto nonce_client = all.subspan(8, kNonceSize);
    keys.tcp_h2c = session_key(key, "tcp-h2c", nonce_pc, nonce_client);
    keys.tcp_c2h = session_key(key, "tcp-c2h", nonce_pc, nonce_client);
    keys.udp_h2c = session_key(key, "udp-h2c", nonce_pc, nonce_client);
    return HandshakeResult::Ok;
}

std::string pairing_code(const Key& key) {
    std::vector<uint8_t> data(key.begin(), key.end());
    const auto digest = sha256(key);
    data.insert(data.end(), digest.begin(), digest.begin() + kCodeChecksum);
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    int chars = 0;
    for (uint8_t b : data) {
        acc = (acc << 8) | b;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            if (chars && chars % 4 == 0) out.push_back('-');
            out.push_back(kCrockford[(acc >> bits) & 31]);
            ++chars;
        }
    }
    return out;
}

std::optional<Key> parse_pairing_code(std::string_view text) {
    std::vector<uint8_t> data;
    uint32_t acc = 0;
    int bits = 0;
    for (char c : text) {
        if (c == '-' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        const auto pos = kCrockford.find(c);
        if (pos == std::string_view::npos) return std::nullopt;
        acc = (acc << 5) | static_cast<uint32_t>(pos);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            data.push_back(static_cast<uint8_t>(acc >> bits));
        }
        if (data.size() > kKeySize + kCodeChecksum) return std::nullopt;
    }
    if (data.size() != kKeySize + kCodeChecksum) return std::nullopt;
    Key key{};
    std::copy_n(data.begin(), kKeySize, key.begin());
    const auto digest = sha256(key);
    if (!std::equal(digest.begin(), digest.begin() + kCodeChecksum, data.begin() + kKeySize)) return std::nullopt;
    return key;
}

std::string base64url(std::span<const uint8_t> data) {
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (uint8_t b : data) {
        acc = (acc << 8) | b;
        bits += 8;
        while (bits >= 6) {
            bits -= 6;
            out.push_back(kB64[(acc >> bits) & 63]);
        }
    }
    if (bits) out.push_back(kB64[(acc << (6 - bits)) & 63]);
    return out;
}

std::string pairing_uri(const Key& key, std::string_view pc_name) {
    std::string name;
    for (char c : pc_name) {
        const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-';
        if (safe && name.size() < 32) name.push_back(c);
    }
    return "sideglass://pair?v=" + std::to_string(kProtocolVersion) + "&k=" + base64url(key) + "&n=" + name;
}

bool save_key(const std::filesystem::path& file, const Key& key) {
    DATA_BLOB in{static_cast<DWORD>(key.size()), const_cast<BYTE*>(key.data())};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"SideGlass", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return false;
    const auto tmp = std::filesystem::path(file).concat(L".tmp");
    bool ok = false;
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(out.pbData), out.cbData);
        f.close(); // recién acá se nota un disco lleno
        ok = !f.fail();
    }
    LocalFree(out.pbData);
    std::error_code ec;
    if (ok) std::filesystem::rename(tmp, file, ec);
    return ok && !ec;
}

std::optional<Key> load_or_create_key(const std::filesystem::path& file, std::string& error) {
    {
        std::ifstream f(file, std::ios::binary);
        if (f) {
            std::vector<uint8_t> sealed((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            DATA_BLOB in{static_cast<DWORD>(sealed.size()), sealed.data()};
            DATA_BLOB out{};
            if (!sealed.empty() &&
                CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) {
                std::optional<Key> key;
                if (out.cbData == kKeySize) {
                    key.emplace();
                    std::memcpy(key->data(), out.pbData, kKeySize);
                }
                SecureZeroMemory(out.pbData, out.cbData);
                LocalFree(out.pbData);
                if (key) return key;
            }
            // Ilegible (otro usuario o archivo roto): se reemplaza y hay que volver a emparejar.
        }
    }
    Key key{};
    if (!random_bytes(key) || !save_key(file, key)) {
        error = "No se pudo crear la clave de emparejamiento.";
        return std::nullopt;
    }
    return key;
}

} // namespace twinscreen
