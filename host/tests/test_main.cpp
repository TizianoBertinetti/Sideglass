// Tests de consola sin framework:
//   sideglass_tests                  pruebas (ctest)
//   sideglass_tests --write-vectors  regenera protocol/vectors.txt (compartido con Kotlin)
//   sideglass_tests --interop        acepta una conexión en 127.0.0.1 para el test de Kotlin
//   sideglass_tests --bench          costo del cifrado por cuadro a 50 Mbps y 90 fps
#include "annexb.hpp"
#include "frame_scheduler.hpp"
#include "host_server.hpp"
#include "logic.hpp"
#include "net_raii.hpp"
#include "protocol.hpp"
#include "qr.hpp"
#include "secure.hpp"
#include "send_queue.hpp"
#include "system_setup.hpp"
#include "touch_input.hpp"
#include "tour.hpp"
#include "udp_stream.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <thread>

#undef small // lo define rpcndr.h

using namespace twinscreen;
using namespace std::chrono_literals;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << __FILE__ << ":" << __LINE__ << ": FALLO: " << #cond << "\n";     \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

Key test_key() {
    Key k{};
    for (size_t i = 0; i < k.size(); ++i) k[i] = static_cast<uint8_t>(i);
    return k;
}

std::span<const uint8_t> text(std::string_view s) {
    return {reinterpret_cast<const uint8_t*>(s.data()), s.size()};
}

// Valores que C++ y Kotlin tienen que calcular igual, byte por byte.
std::map<std::string, std::string> compute_vectors() {
    const Key key = test_key();
    Nonce16 pc{}, client{};
    for (size_t i = 0; i < 16; ++i) {
        pc[i] = static_cast<uint8_t>(0xA0 + i);
        client[i] = static_cast<uint8_t>(0xB0 + i);
    }
    const auto hello = host_hello(key, pc);
    std::vector<uint8_t> prefix = {'S', 'G', 'L', '2', 0, 2, 0, 0};
    prefix.insert(prefix.end(), client.begin(), client.end());

    std::map<std::string, std::string> v;
    v["key"] = hex(key);
    v["nonce_pc"] = hex(pc);
    v["nonce_client"] = hex(client);
    v["key_id"] = hex(key_id(key));
    v["host_hello"] = hex(hello);
    v["client_mac"] = hex(client_mac(key, hello, prefix));
    v["host_mac"] = hex(host_mac(key, hello, prefix));
    const Key h2c = session_key(key, "tcp-h2c", pc, client);
    const Key c2h = session_key(key, "tcp-c2h", pc, client);
    const Key udp = session_key(key, "udp-h2c", pc, client);
    v["tcp_h2c"] = hex(h2c);
    v["tcp_c2h"] = hex(c2h);
    v["udp_h2c"] = hex(udp);

    // Dos registros TCP PC -> app seguidos (contadores 0 y 1) y dos datagramas UDP.
    SecureChannel channel;
    channel.init(h2c, c2h);
    std::vector<uint8_t> rec0, rec1;
    channel.seal_record(text("hola "), text("tablet"), rec0);
    channel.seal_record(text("segundo"), {}, rec1);
    v["record0"] = hex(rec0);
    v["record1"] = hex(rec1);
    UdpSealer sealer;
    sealer.init(udp);
    std::array<uint8_t, 64> d0{}, d1{};
    const size_t n0 = sealer.seal(text("cuadro"), d0.data());
    const size_t n1 = sealer.seal(text("cuadro"), d1.data());
    v["datagram0"] = hex(std::span<const uint8_t>(d0.data(), n0));
    v["datagram1"] = hex(std::span<const uint8_t>(d1.data(), n1));

    // Un cuadro partido en datagramas UDP: dos fragmentos y la paridad.
    v["udp_max_payload"] = std::to_string(kUdpMaxPayload);
    v["udp_fec_group"] = std::to_string(kFecGroupSize);
    std::vector<uint8_t> frame(kUdpMaxPayload + 40);
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<uint8_t>(i * 7 + 13);
    std::vector<uint8_t> dgram(kUdpHeaderSize + kUdpMaxPayload);
    int index = 0;
    split_frame(frame, kFrameFlagKeyFrame, 77, dgram, [](size_t, bool) {}, [] { return 0x01020304u; }, [&](size_t len) {
        v[std::format("udp_frame{}", index++)] = hex(std::span<const uint8_t>(dgram.data(), len));
        return true;
    });

    v["pairing_code"] = pairing_code(key);
    const std::string uri = pairing_uri(key, "PC-de-prueba");
    v["pairing_uri"] = uri;
    if (const auto code = qr::encode(uri)) {
        std::string rows;
        for (int y = 0; y < code->size; ++y) {
            for (int x = 0; x < code->size; ++x) rows += code->dark(x, y) ? '1' : '0';
            if (y + 1 < code->size) rows += '/';
        }
        v["qr"] = rows;
    }
    return v;
}

std::map<std::string, std::string> read_vectors() {
    std::map<std::string, std::string> out;
    std::ifstream f(SIDEGLASS_VECTORS);
    std::string line;
    while (std::getline(f, line)) {
        const auto eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        std::string value = line.substr(eq + 1);
        if (!value.empty() && value.back() == '\r') value.pop_back();
        out[line.substr(0, eq)] = value;
    }
    return out;
}

void test_vectors() {
    const auto expected = read_vectors();
    const auto actual = compute_vectors();
    CHECK(!expected.empty());
    CHECK(expected == actual);
}

void test_tampered_and_repeated_records_are_rejected() {
    const Key a = session_key(test_key(), "tcp-h2c", text("x"), text("y"));
    const Key b = session_key(test_key(), "tcp-c2h", text("x"), text("y"));
    CHECK(a != b); // claves separadas por sentido y canal
    SecureChannel pc, app;
    CHECK(pc.init(a, b));
    CHECK(app.init(b, a));

    std::vector<uint8_t> wire, plain;
    CHECK(pc.seal_record(text("toque"), {}, wire));
    const std::span<const uint8_t> sealed(wire.data() + 4, wire.size() - 4);
    auto altered = std::vector<uint8_t>(sealed.begin(), sealed.end());
    altered[0] ^= 1;
    CHECK(!app.open_record(altered, plain));
    CHECK(app.open_record(sealed, plain));
    CHECK(std::string(plain.begin(), plain.end()) == "toque");
    CHECK(!app.open_record(sealed, plain));      // repetido
    CHECK(!pc.open_record(sealed, plain));       // reflejado al que lo mandó
    CHECK(!app.open_record(sealed.first(8), plain));

    // Un registro salteado también corta: los contadores son estrictos en TCP.
    std::vector<uint8_t> second, third;
    CHECK(pc.seal_record(text("dos"), {}, second));
    CHECK(pc.seal_record(text("tres"), {}, third));
    CHECK(!app.open_record(std::span<const uint8_t>(third).subspan(4), plain));
}

void test_parse_packet() {
    auto record = std::vector<uint8_t>();
    const auto header = encode_header(PacketType::Touch, 8);
    record.assign(header.begin(), header.end());
    record.resize(kHeaderSize + 8);
    PacketView view;
    CHECK(parse_packet(record, view));
    CHECK(view.type == PacketType::Touch && view.payload.size() == 8);
    record.push_back(0); // el largo declarado no coincide
    CHECK(!parse_packet(record, view));
    CHECK(!parse_packet(std::span<const uint8_t>(record).first(4), view));
}

struct SocketPair {
    UniqueSocket server, client;
};

SocketPair loopback_pair() {
    UniqueSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(addr);
    bind(listener.get(), reinterpret_cast<sockaddr*>(&addr), len);
    listen(listener.get(), 1);
    getsockname(listener.get(), reinterpret_cast<sockaddr*>(&addr), &len);
    SocketPair pair;
    pair.client.reset(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    connect(pair.client.get(), reinterpret_cast<sockaddr*>(&addr), len);
    pair.server.reset(accept(listener.get(), nullptr, nullptr));
    return pair;
}

// Hace de app: responde el reto con `key`. Devuelve true si la PC probó tener la misma clave.
bool fake_app(SOCKET sock, const Key& key, uint16_t version, SessionKeys* keys = nullptr) {
    std::array<uint8_t, kHostHelloSize> hello{};
    if (!recv_all(sock, hello)) return false;
    std::array<uint8_t, kClientReplySize> reply{'S', 'G', 'L', '2'};
    write_be16(reply.data() + 4, version);
    random_bytes(std::span<uint8_t>(reply).subspan(8, kNonceSize));
    const auto prefix = std::span<const uint8_t>(reply).first(kClientReplySize - kMacSize);
    const auto mac = client_mac(key, hello, prefix);
    std::copy(mac.begin(), mac.end(), reply.begin() + prefix.size());
    if (!send_all(sock, reply)) return false;
    if (keys) {
        const auto nonce_pc = std::span<const uint8_t>(hello).last(kNonceSize);
        const auto nonce_client = prefix.last(kNonceSize);
        *keys = {.tcp_h2c = session_key(key, "tcp-h2c", nonce_pc, nonce_client),
                 .tcp_c2h = session_key(key, "tcp-c2h", nonce_pc, nonce_client),
                 .udp_h2c = session_key(key, "udp-h2c", nonce_pc, nonce_client)};
    }
    Mac proof{};
    return recv_all(sock, proof) && constant_time_equal(proof, host_mac(key, hello, prefix));
}

HandshakeResult handshake_with(const std::function<void(SOCKET)>& app) {
    auto pair = loopback_pair();
    std::thread client([&] {
        app(pair.client.get());
        // Solo la salida: cortar también la entrada con datos sin leer resetea la conexión y el host
        // puede perder lo que se le mandó.
        shutdown(pair.client.get(), SD_SEND);
    });
    SessionKeys keys;
    const auto result = server_handshake(pair.server.get(), test_key(), 500ms, keys);
    pair.server.reset();
    client.join();
    return result;
}

void test_handshake() {
    bool proved = false;
    CHECK(handshake_with([&](SOCKET s) { proved = fake_app(s, test_key(), kProtocolVersion); }) == HandshakeResult::Ok);
    CHECK(proved);

    Key other = test_key();
    other[0] ^= 1;
    proved = true;
    CHECK(handshake_with([&](SOCKET s) { proved = fake_app(s, other, kProtocolVersion); }) == HandshakeResult::Rejected);
    CHECK(!proved); // a un desconocido la PC no le prueba nada

    // Tablet sin la clave de esta PC: la app responde con el HMAC en cero para que acá se avise.
    CHECK(handshake_with([](SOCKET s) {
              std::array<uint8_t, kHostHelloSize> hello{};
              if (!recv_all(s, hello)) return;
              std::array<uint8_t, kClientReplySize> reply{'S', 'G', 'L', '2'};
              write_be16(reply.data() + 4, kProtocolVersion);
              send_all(s, reply);
          }) == HandshakeResult::Rejected);

    CHECK(handshake_with([](SOCKET s) { fake_app(s, test_key(), 99); }) == HandshakeResult::VersionMismatch);

    // App vieja: manda su ClientHello sin cifrar apenas conecta.
    CHECK(handshake_with([](SOCKET s) {
              const auto header = encode_header(PacketType::ClientHello, 16);
              send_all(s, header);
          }) == HandshakeResult::OldApp);

    // Un toque sin emparejar es basura: nunca llega a la sesión.
    CHECK(handshake_with([](SOCKET s) {
              std::array<uint8_t, kClientReplySize> junk{'T', 'O', 'C', 'A'};
              send_all(s, junk);
          }) == HandshakeResult::Failed);

    // El plazo es total: con un encabezado válido, mandar el resto de a un byte no lo estira.
    const auto start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::duration took{};
    auto pair = loopback_pair();
    std::thread slow([&] {
        std::array<uint8_t, 8> head{'S', 'G', 'L', '2'};
        write_be16(head.data() + 4, kProtocolVersion);
        send_all(pair.client.get(), head);
        for (int i = 0; i < 20; ++i) {
            std::this_thread::sleep_for(100ms);
            const std::array<uint8_t, 1> byte{0};
            if (!send_all(pair.client.get(), byte)) break;
        }
    });
    SessionKeys keys;
    CHECK(server_handshake(pair.server.get(), test_key(), 500ms, keys) == HandshakeResult::Failed);
    took = std::chrono::steady_clock::now() - start;
    pair.server.reset();
    slow.join();
    CHECK(took >= 450ms && took < 900ms);
}

// Un handshake pendiente se puede descartar sin esperar su plazo.
void test_handshake_cancel() {
    auto pair = loopback_pair();
    std::stop_source cancel;
    std::thread later([&] {
        std::this_thread::sleep_for(50ms);
        cancel.request_stop();
    });
    SessionKeys keys;
    const auto start = std::chrono::steady_clock::now();
    CHECK(server_handshake(pair.server.get(), test_key(), 5s, keys, nullptr, cancel.get_token()) ==
          HandshakeResult::Failed);
    CHECK(std::chrono::steady_clock::now() - start < 1s);
    later.join();
}

void test_handshake_to_drop() {
    CHECK(handshake_to_drop({1, 2, 2, 3, 3, 3}) == 3); // el más viejo de la IP que más ocupa
    CHECK(handshake_to_drop({7, 8}) == 0);             // empate: el más viejo
}

void test_pairing_code_and_key_file() {
    const Key key = test_key();
    const auto code = pairing_code(key);
    CHECK(code.size() == 56 + 13);
    CHECK(parse_pairing_code(code) == key);
    std::string messy = code;
    std::transform(messy.begin(), messy.end(), messy.begin(),
                   [](unsigned char c) { return c == '-' ? ' ' : static_cast<char>(std::tolower(c)); });
    CHECK(parse_pairing_code(messy) == key);
    std::string wrong = code;
    wrong[0] = wrong[0] == '0' ? '1' : '0';
    CHECK(!parse_pairing_code(wrong));
    CHECK(!parse_pairing_code("ABCD"));
    CHECK(!parse_pairing_code(code + "0000"));

    const auto dir = std::filesystem::temp_directory_path() / std::format("sg-test-{}", GetCurrentProcessId());
    std::filesystem::create_directories(dir);
    std::string error;
    const auto first = load_or_create_key(dir / "pairing.key", error);
    CHECK(first.has_value());
    CHECK(load_or_create_key(dir / "pairing.key", error) == first); // persiste
    std::ifstream f(dir / "pairing.key", std::ios::binary);
    const std::string stored((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    // DPAPI: la clave no queda en claro en el disco.
    CHECK(std::search(stored.begin(), stored.end(), reinterpret_cast<const char*>(first->data()),
                      reinterpret_cast<const char*>(first->data()) + first->size()) == stored.end());
    std::filesystem::remove_all(dir);
}

void test_qr() {
    const auto small = qr::encode("sideglass");
    CHECK(small && small->size == 21);
    CHECK(small && small->dark(0, 0) && !small->dark(1, 1) && small->dark(3, 3)); // patrón de búsqueda
    CHECK(!qr::encode(std::string(400, 'a'))); // no entra: se informa, no se trunca
}

// Los bytes exactos que entiende la app de Android: si cambian acá, una tablet sin actualizar no conecta.
void test_wire_format() {
    const auto header = encode_header(PacketType::VideoFrame, 0x01020304, 0x03);
    CHECK((header == std::array<uint8_t, 12>{'T', 'W', 'N', 'S', 2, 3, 0, 0, 1, 2, 3, 4}));
    CHECK(encode_header(PacketType::Ping, 0)[5] == 0);
    CHECK((encode_config({0x0102, 0x0304, 0x0506, 0x0708}) == std::array<uint8_t, 8>{1, 2, 3, 4, 5, 6, 7, 8}));
    CHECK((encode_udp_header(9, 0x01020304, 0x0506, 0x0708, 0x090A0B0C, 0x0D0E0F10) ==
           std::array<uint8_t, 20>{'T', 'W', 9, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}));
    static_assert(kDefaultDiscoveryPort == 55100 && kDefaultStreamPort == 55101);

    std::vector<uint8_t> bytes(16);
    for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<uint8_t>(i + 1);
    const auto first = [&](size_t n) { return std::span<const uint8_t>(bytes).first(n); };
    const auto touch = decode_touch(first(8));
    CHECK(touch.action == 1 && touch.x_norm == 0x0304 && touch.y_norm == 0x0506);
    CHECK(decode_touch(first(7)).action == 0 && decode_touch(first(7)).x_norm == 0);
    const auto fb = decode_feedback(first(10));
    CHECK(fb.queue_delay_ms == 0x0102 && fb.lost_frames == 0x0304 && fb.recv_kbps == 0x05060708 && fb.rendered_frames == 0x090A);
    const auto empty = decode_feedback(first(9));
    CHECK(empty.lost_frames == 0 && empty.recv_kbps == 0 && empty.rendered_frames == 0);

    // Cada versión de la app manda un saludo más largo; las viejas tienen que seguir entrando
    const auto full = decode_client_hello(first(16));
    CHECK(full.udp_port == 0x0102 && full.flags == 0x0304 && full.max_width == 0x0506 && full.max_height == 0x0708);
    CHECK(full.max_blocks_per_frame == 0x090A0B0C && full.screen_w_mm == 0x0D0E && full.screen_h_mm == 0x0F10);
    const auto older = decode_client_hello(first(12));
    CHECK(older.max_blocks_per_frame == 0x090A0B0C && older.screen_w_mm == 0 && older.screen_h_mm == 0);
    const auto oldest = decode_client_hello(first(4));
    CHECK(oldest.udp_port == 0x0102 && oldest.max_width == 0 && decode_client_hello(first(3)).udp_port == 0);

    const auto record = [](uint32_t announced, size_t real) {
        const auto h = encode_header(PacketType::Touch, announced);
        std::vector<uint8_t> out(h.begin(), h.end());
        out.resize(h.size() + real, 7);
        return out;
    };
    PacketView view;
    for (const uint32_t n : {0u, 1u, 0x0203u, 0x012345u}) {
        const auto r = record(n, n);
        CHECK(parse_packet(r, view) && view.type == PacketType::Touch && view.payload.size() == n);
    }
    for (const uint32_t n : {1u, 0x0100u, 0x010000u, 0x01000000u}) CHECK(!parse_packet(record(n, 0), view));
    auto wrong = record(0, 0);
    CHECK(!parse_packet(std::span<const uint8_t>(wrong).first(11), view));
    wrong[3] = 'X';
    CHECK(!parse_packet(wrong, view));
}

void test_config_flags_and_versions() {
    CHECK(config_flags(false, false) == 0);
    CHECK(config_flags(true, false) == kConfigFlagIntraRefresh);
    CHECK(config_flags(false, true) == kConfigFlagHevc);

    CHECK(parse_version("v1.2.3") == (std::array<int, 3>{1, 2, 3}));
    CHECK(parse_version("0.5") == (std::array<int, 3>{0, 5, 0}));
    CHECK(!parse_version("beta"));
    CHECK(newer_release(R"([{"tag_name":"v0.5.0"},{"tag_name": "v0.10.0"}])", "0.5.0") == "0.10.0");
    CHECK(!newer_release(R"([{"tag_name":"v0.5.0"}])", "0.5.0"));
    CHECK(!newer_release(R"({"message":"Not Found"})", "0.5.0"));
    CHECK(!newer_release("", "0.5.0"));
    CHECK(parse_version("V1.2.3.4") == (std::array<int, 3>{1, 2, 3}));
    CHECK(parse_version("9.10-beta.7") == (std::array<int, 3>{9, 10, 0}));
    CHECK(parse_version("1.") == (std::array<int, 3>{1, 0, 0}));
    CHECK(!parse_version("v"));
    CHECK(!parse_version(":1")); // ':' y '/' son los vecinos de los dígitos
    CHECK(!parse_version("/1"));
    CHECK(newer_release(R"([{"tag_name":null},{"tag_name":"v0.6.2"}])", "0.6.1") == "0.6.2");
    CHECK(!newer_release(R"([{"tag_name":)", "0.5.0")); // respuesta cortada
    CHECK(!newer_release(R"([{"tag_name":"v0.6)", "0.5.0"));
}

void test_vdd_merge() {
    const std::string ours =
        "<vdd_settings><resolutions>\n<resolution><width>1728</width><height>1080</height></resolution>\n"
        "<resolution><width>1920</width><height>1200</height></resolution>\n</resolutions></vdd_settings>";
    const std::string theirs =
        "<vdd_settings><monitors><count>3</count></monitors><resolutions>\n"
        "<resolution><width> 1920 </width><height>1200</height></resolution>\n</resolutions></vdd_settings>";
    const auto merged = merge_vdd_settings(theirs, ours);
    CHECK(merged.has_value());
    if (merged) {
        CHECK(merged->find("<count>3</count>") != std::string::npos); // no se pisa lo ajeno
        CHECK(merged->find("<width>1728</width>") != std::string::npos);
        CHECK(merged->find("<width>1920</width>") == std::string::npos); // no se duplica
        CHECK(!merge_vdd_settings(*merged, ours));                      // ya está todo
        // Desinstalar vuelve al original...
        CHECK(remove_added_resolutions(*merged, ours, theirs) == theirs);
        // ...y conserva lo que se cambió después, sin volver al respaldo.
        auto edited = *merged;
        edited.replace(edited.find("<count>3</count>"), 16, "<count>2</count>");
        const auto cleaned = remove_added_resolutions(edited, ours, theirs);
        CHECK(cleaned && cleaned->find("<count>2</count>") != std::string::npos);
        CHECK(cleaned && cleaned->find("<width>1728</width>") == std::string::npos);
        CHECK(cleaned && cleaned->find("<width> 1920 </width>") != std::string::npos);
        // Una resolución agregada que el usuario cambió ya es suya.
        auto changed = *merged;
        changed.replace(changed.find("<width>1728</width>"), 19, "<width>1600</width>");
        CHECK(!remove_added_resolutions(changed, ours, theirs));
        // Otro programa reformateó el archivo: se va la línea entera y nada más, con cualquier fin de línea.
        const std::string block = "<resolution><width>1728</width><height>1080</height></resolution>";
        for (const std::string eol : {"\n", "\r\n"}) {
            const std::string head = "<vdd_settings>" + eol + "<resolutions>" + eol;
            const std::string tail = "</resolutions>" + eol + "</vdd_settings>";
            CHECK(remove_added_resolutions(head + "\t  " + block + eol + tail, ours, theirs) == head + tail);
        }
    }
    CHECK(!merge_vdd_settings("<otra cosa/>", ours));
}

void test_network_warning() {
    CHECK(!should_warn_public_network({}));
    CHECK(!should_warn_public_network({{false, true}}));
    CHECK(should_warn_public_network({{true, true}}));
    CHECK(!should_warn_public_network({{false, true}, {true, false}})); // adaptador virtual no identificado
    CHECK(should_warn_public_network({{true, false}}));
}

void test_vdd_device_id() {
    CHECK(is_vdd_device_id(L"Root\\MttVDD"));
    CHECK(is_vdd_device_id(L"MONITOR\\MTT1337\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0000"));
    CHECK(!is_vdd_device_id(L"Root\\Parsec\\VDA")); // otro adaptador "virtual display"
    CHECK(!is_vdd_device_id(L"MONITOR\\PSCCDD0\\{4d36e96e-e325-11ce-bfc1-08002be10318}\\0001"));
    CHECK(!is_vdd_device_id(L"PCI\\VEN_1002&DEV_1638"));
    CHECK(!is_vdd_device_id(L""));
}

void test_recommended_mode() {
    ClientHello tablet{};
    tablet.max_width = 1920;
    tablet.max_height = 1088;
    tablet.max_blocks_per_frame = 8160;
    const std::vector<std::array<uint16_t, 2>> modes = {{1920, 1200}, {1920, 1080}, {1728, 1080}, {1280, 800}};
    CHECK(recommended_mode(modes, tablet, 237, 148) == 2); // pantalla 16:10
    CHECK(recommended_mode(modes, tablet, 0, 0) == 1);     // forma desconocida: el más grande
    CHECK(recommended_mode({{3840, 2160}}, tablet, 0, 0) == -1);
    CHECK(recommended_mode({{1280, 800}, {1728, 1080}}, tablet, 237, 148) == 1); // misma forma: el más grande
    CHECK(recommended_mode({{1920, 1080}, {1280, 800}}, tablet, 237, 148) == 1); // la forma pesa más que el tamaño
    CHECK(recommended_mode({{1280, 800}, {1920, 1080}}, tablet, 237, 148) == 0);
    CHECK(recommended_mode({{1920, 1080}, {1280, 800}}, tablet, 237, 0) == 0); // media medida no dice la forma
    CHECK(!fits_decoder(1920, 1200, tablet) && fits_decoder(1920, 1080, tablet));
}

void test_fit_stream_size() {
    CHECK(fit_stream_size(0, 0, {}).width == 64);
    CHECK(fit_stream_size(0, 1080, {}).width == 64 && fit_stream_size(1920, 0, {}).height == 64);
    CHECK(fit_stream_size(64, 64, {}).width == 64 && fit_stream_size(64, 64, {}).height == 64);
    ClientHello impossible;
    impossible.max_blocks_per_frame = 1; // un límite que nada cumple: la mitad, no cero
    CHECK(fit_stream_size(1920, 1200, impossible).width == 960 && fit_stream_size(1920, 1200, impossible).height == 600);
    ClientHello narrow;
    narrow.max_width = 1280;
    CHECK(fit_stream_size(1920, 1200, narrow).width == 1280 && fit_stream_size(1920, 1200, narrow).height == 800);
    ClientHello low;
    low.max_height = 600;
    CHECK(fit_stream_size(1920, 1200, low).width == 960 && fit_stream_size(1920, 1200, low).height == 600);
    ClientHello hello;
    auto fit = fit_stream_size(1920, 1200, hello);
    CHECK(fit.width == 1920 && fit.height == 1200);
    hello.max_width = 1920;
    hello.max_height = 1920; // acá deciden los macrobloques, no el ancho ni el alto
    hello.max_blocks_per_frame = 8160;
    fit = fit_stream_size(1920, 1200, hello);
    CHECK(fit.width % 8 == 0 && fit.height % 2 == 0 && fit.width < 1920);
    CHECK((fit.width + 63) / 64 * 4 * ((fit.height + 15) / 16) <= 8160); // AMF redondea el ancho a 64
    CHECK(fit.width == 1792 && fit.height >= 1118); // sin achicar de más
    CHECK(std::abs(fit.width * 1200.0 / (fit.height * 1920.0) - 1) < 0.01);
}

void test_client_messages() {
    const std::array<uint8_t, 16> hello = {0x15, 0xB3, 0, 5, 0x07, 0x80, 0x04, 0x40, 0, 0, 0x1F, 0xE0, 0, 246, 0, 153};
    const auto full = decode_client_hello(hello);
    CHECK(full.udp_port == 5555 && full.flags == 5 && full.max_width == 1920 && full.max_height == 1088);
    CHECK(full.max_blocks_per_frame == 8160 && full.screen_w_mm == 246 && full.screen_h_mm == 153);
    const auto older = decode_client_hello(std::span(hello).first(12)); // apps anteriores
    CHECK(older.udp_port == 5555 && older.max_blocks_per_frame == 8160 && older.screen_w_mm == 0);
    const auto oldest = decode_client_hello(std::span(hello).first(4));
    CHECK(oldest.udp_port == 5555 && oldest.flags == 5 && oldest.max_width == 0);
    CHECK(decode_client_hello(std::span(hello).first(3)).udp_port == 0);

    const std::array<uint8_t, 10> feedback = {0, 40, 0, 2, 0, 0, 0x4E, 0x20, 0, 15};
    const auto fb = decode_feedback(feedback);
    CHECK(fb.queue_delay_ms == 40 && fb.lost_frames == 2 && fb.recv_kbps == 20000 && fb.rendered_frames == 15);
    CHECK(decode_feedback(std::span(feedback).first(9)).queue_delay_ms == 0);

    const std::array<uint8_t, 8> touch = {4, 0, 0x12, 0x34, 0x80, 0x78, 0, 0};
    const auto ev = decode_touch(touch);
    CHECK(ev.action == 4 && ev.x_norm == 0x1234 && ev.y_norm == 0x8078);
    CHECK(decode_touch(std::span(touch).first(7)).action == 0);
}

void test_split_frame() {
    std::vector<uint8_t> frame(7 * kUdpMaxPayload + 5, 1), dgram(kUdpHeaderSize + kUdpMaxPayload);
    std::vector<size_t> sizes;
    size_t paced = 0, pending = 0;
    CHECK(split_frame(frame, 0, 1, dgram, [&](size_t len, bool flush) { pending += len; if (flush) paced += std::exchange(pending, 0); },
                      [] { return 0u; }, [&](size_t len) { sizes.push_back(len); return true; }));
    CHECK(sizes.size() == 10); // 8 fragmentos y 2 de paridad
    CHECK(sizes[6] == kUdpHeaderSize + kUdpMaxPayload && sizes[8] == kUdpHeaderSize + 5);
    size_t total = 0;
    for (const size_t s : sizes) total += s;
    CHECK(paced == total && pending == 0);
    int sent = 0;
    CHECK(!split_frame(frame, 0, 1, dgram, [](size_t, bool) {}, [] { return 0u; }, [&](size_t) { return ++sent < 3; }));
    CHECK(sent == 3);
}

void test_rate_controller() {
    const auto t0 = RateController::Clock::now();
    const auto report = [](uint16_t delay, uint16_t lost, uint32_t kbps = 50'000) { return Feedback{delay, lost, kbps, 10}; };
    {
        RateController rate(20'000'000, 30'000'000);
        CHECK(rate.on_feedback(report(100, 0), t0) == 13'000'000u);
        CHECK(!rate.on_feedback(report(100, 0), t0 + 200ms)); // todavía se ve la cola de antes
        CHECK(rate.on_feedback(report(20, 1), t0 + 301ms) == 11'050'000u);
        CHECK(!rate.on_feedback(report(20, 0), t0 + 5s)); // ni bien ni mal: se queda
        CHECK(!rate.on_feedback(report(0, 0, 1000), t0 + 5s)); // con poco movimiento no se sabe si entra más
        CHECK(rate.on_feedback(report(0, 0), t0 + 5s) == 11'050'000u + 11'050'000u / 12);
        CHECK(!rate.on_feedback(report(0, 0), t0 + 5700ms));
        CHECK(rate.queue_delay() == 0);
    }
    {
        RateController rate(2'000'000, 30'000'000);
        for (int i = 0; i < 10; ++i) rate.on_feedback(report(200, 5), t0 + i * 400ms);
        CHECK(rate.bitrate() == 1'500'000);
        for (int i = 0; i < 100; ++i) rate.on_feedback(report(0, 0), t0 + 10s + i * 800ms);
        CHECK(rate.bitrate() == 30'000'000);
    }
    {
        RateController rate(10'000'000, 30'000'000);
        CHECK(!rate.on_tick(t0)); // antes del primer informe no se corta
        rate.arm(t0);
        CHECK(!rate.on_tick(t0 + 1199ms));
        CHECK(rate.on_tick(t0 + 1200ms) == 7'000'000u);
        CHECK(!rate.on_tick(t0 + 1500ms));
    }
}

void test_data_dir_migration() {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / std::format("sg-migrate-{}", GetCurrentProcessId());
    fs::remove_all(root);
    fs::create_directories(root / "TwinScreen");
    std::ofstream(root / "TwinScreen" / "settings.ini") << "fps=90\n";

    migrate_data_dir(root / "TwinScreen", root / "SideGlass");
    CHECK(fs::exists(root / "SideGlass" / "settings.ini"));

    // Con la carpeta nueva ya creada no se toca ni se pisa nada.
    fs::create_directories(root / "TwinScreen");
    std::ofstream(root / "TwinScreen" / "settings.ini") << "fps=30\n";
    migrate_data_dir(root / "TwinScreen", root / "SideGlass");
    std::string line;
    std::ifstream in(root / "SideGlass" / "settings.ini");
    std::getline(in, line);
    in.close();
    CHECK(line == "fps=90");
    CHECK(fs::exists(root / "TwinScreen" / "settings.ini"));

    std::ofstream(root / "x.log") << "sesion 1";
    keep_previous_log(root / "x.log");
    CHECK(fs::exists(root / "x.anterior.log") && !fs::exists(root / "x.log"));
    fs::remove_all(root);
}

void test_update_files() {
    const std::string h(64, 'a'), upper(64, 'B');
    const auto sums = h + "  SideGlass-0.6.0.apk\r\n" + upper + "  SideGlass-0.6.0-windows-x64.zip\n";
    CHECK(find_sha256(sums, "SideGlass-0.6.0.apk") == h);
    CHECK(find_sha256(sums, "SideGlass-0.6.0-windows-x64.zip") == std::string(64, 'b'));
    CHECK(!find_sha256(sums, "0.6.0.apk")); // nombre completo, no un final parecido
    CHECK(!find_sha256(std::string(64, 'z') + "  x", "x") && !find_sha256("", "x"));

    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / std::format("sg-update-{}", GetCurrentProcessId());
    fs::remove_all(root);
    fs::create_directories(root);
    auto write = [&](const char* name, const char* text) { std::ofstream(root / name) << text; };
    auto read = [&](const char* name) {
        std::string line;
        std::ifstream in(root / name);
        std::getline(in, line);
        return line;
    };
    std::string err;
    write("app.exe", "viejo");
    write("app.nuevo", "nuevo");
    write("apk.nuevo", "apk"); // el usuario había borrado el APK: vuelve con la versión nueva
    CHECK(replace_files({{root / "app.nuevo", root / "app.exe"}, {root / "apk.nuevo", root / "app.apk"}}, err));
    CHECK(read("app.exe") == "nuevo" && read("app.apk") == "apk" && !fs::exists(root / "app.exe.old"));

    // Si el segundo falla, el primero vuelve a su versión anterior y no queda nada a medias.
    write("app.nuevo", "roto");
    CHECK(!replace_files({{root / "app.nuevo", root / "app.exe"}, {root / "no-existe", root / "app.apk"}}, err));
    CHECK(read("app.exe") == "nuevo" && read("app.apk") == "apk" && !fs::exists(root / "app.exe.old"));
    fs::remove_all(root);
}

// Servidor de una sola conexión para SecureInteropTest.kt: handshake, lee un registro y lo devuelve
// por TCP y por dos datagramas UDP al puerto que venga en los primeros 2 bytes.
int interop_server() {
    UniqueSocket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int len = sizeof(addr);
    if (bind(listener.get(), reinterpret_cast<sockaddr*>(&addr), len) != 0 || listen(listener.get(), 1) != 0) return 1;
    getsockname(listener.get(), reinterpret_cast<sockaddr*>(&addr), &len);
    std::cout << ntohs(addr.sin_port) << std::endl;

    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(listener.get(), &fds);
    timeval tv{20, 0};
    if (select(0, &fds, nullptr, nullptr, &tv) <= 0) return 1;
    UniqueSocket client(accept(listener.get(), nullptr, nullptr));
    const DWORD timeout = 10000;
    setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
    SessionKeys keys;
    if (server_handshake(client.get(), test_key(), 10s, keys) != HandshakeResult::Ok) return 2;
    SecureChannel channel;
    channel.init(keys.tcp_h2c, keys.tcp_c2h);
    std::vector<uint8_t> request;
    if (!channel.recv(client.get(), request, 4096) || request.size() < 2) return 3;

    UdpSealer sealer;
    sealer.init(keys.udp_h2c);
    UniqueSocket udp(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    sockaddr_in dest = addr;
    dest.sin_port = htons(read_be16(request.data()));
    std::vector<uint8_t> datagram(request.size() + kUdpOverhead);
    for (int i = 0; i < 2; ++i) {
        const size_t n = sealer.seal(request, datagram.data());
        sendto(udp.get(), reinterpret_cast<const char*>(datagram.data()), static_cast<int>(n), 0,
               reinterpret_cast<const sockaddr*>(&dest), sizeof(dest));
    }
    return channel.send(client.get(), request) && channel.send(client.get(), request) ? 0 : 4;
}

double percentile(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v[static_cast<size_t>(p * static_cast<double>(v.size() - 1))];
}

// Un cuadro a 50 Mbps y 90 fps son ~69 KB: un registro TCP, o los datagramas UDP (con paridad FEC).
int bench() {
    constexpr size_t kFrame = 50'000'000 / 8 / 90;
    constexpr int kFrames = 2000;
    std::vector<uint8_t> frame(kFrame);
    random_bytes(frame);
    SecureChannel channel;
    channel.init(test_key(), test_key());
    UdpSealer sealer;
    sealer.init(test_key());
    const auto header = encode_header(PacketType::VideoFrame, static_cast<uint32_t>(frame.size()));
    std::vector<uint8_t> wire;
    std::vector<uint8_t> datagram(kUdpHeaderSize + kUdpMaxPayload);
    std::vector<uint8_t> out(datagram.size() + kUdpOverhead);
    const size_t fragments = (kFrame + kUdpMaxPayload - 1) / kUdpMaxPayload;
    const size_t datagrams = fragments + (fragments + kFecGroupSize - 1) / kFecGroupSize;
    std::vector<double> tcp, udp;
    for (int i = 0; i < kFrames; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        channel.seal_record(header, frame, wire);
        const auto t1 = std::chrono::steady_clock::now();
        for (size_t d = 0; d < datagrams; ++d) sealer.seal(datagram, out.data());
        const auto t2 = std::chrono::steady_clock::now();
        tcp.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        udp.push_back(std::chrono::duration<double, std::milli>(t2 - t1).count());
    }
    std::cout << std::format("cuadro de {} bytes, {} cuadros\n", kFrame, kFrames);
    std::cout << std::format("TCP (1 registro):    mediana {:.3f} ms, p99 {:.3f} ms\n", percentile(tcp, 0.5),
                             percentile(tcp, 0.99));
    std::cout << std::format("UDP ({} datagramas): mediana {:.3f} ms, p99 {:.3f} ms\n", datagrams,
                             percentile(udp, 0.5), percentile(udp, 0.99));
    return percentile(tcp, 0.99) < 1.0 && percentile(udp, 0.99) < 1.0 ? 0 : 1;
}

// Simula el bucle de captura: cambios a `content_fps` en una pantalla de `hz`, con jitter.
struct PacingResult {
    double fps = 0;         // cuadros enviados por segundo
    double repeated = 0;    // de esos, los que no traían nada nuevo
    double max_wait_ms = 0; // lo que esperó un cambio antes de codificarse
};

PacingResult simulate_pacing(int hz, double content_fps, uint16_t limit) {
    using namespace std::chrono;
    twinscreen::FrameScheduler sched(limit);
    const auto t0 = steady_clock::now();
    constexpr int kSeconds = 10;
    PacingResult r;
    int sent = 0, repeated = 0;
    int64_t tick = 0, shown = -1;
    int64_t pending_since_us = -1;
    for (int64_t us = 0; us < kSeconds * 1'000'000; us += 100) {
        const auto now = t0 + microseconds(us);
        const int64_t jitter = (tick * 7919) % 1500; // hasta 1,5 ms tarde
        if (us >= tick * 1'000'000 / hz + jitter) {
            const auto content = static_cast<int64_t>(static_cast<double>(tick) / hz * content_fps + 1e-6);
            if (content != shown) {
                shown = content;
                sched.mark_dirty(now);
                if (pending_since_us < 0) pending_since_us = us;
            }
            ++tick;
        }
        if (!sched.should_encode(now, false)) continue;
        ++sent;
        if (pending_since_us < 0) ++repeated;
        else r.max_wait_ms = std::max(r.max_wait_ms, static_cast<double>(us - pending_since_us) / 1000.0);
        pending_since_us = -1;
        sched.on_encoded(now);
    }
    r.fps = static_cast<double>(sent) / kSeconds;
    r.repeated = static_cast<double>(repeated) / kSeconds;
    return r;
}

void test_frame_pacing() {
    // Un video de 60 (o 24, o 30) en la pantalla de 90 Hz sale a su ritmo, sin repetidos ni esperas
    for (const double content : {24.0, 30.0, 60.0}) {
        const auto r = simulate_pacing(90, content, 90);
        CHECK(std::abs(r.fps - content) < 1.0);
        CHECK(r.repeated == 0);
        CHECK(r.max_wait_ms < 0.2);
    }
    // Movimiento continuo a la misma frecuencia que el límite: no pierde cuadros
    CHECK(std::abs(simulate_pacing(90, 90, 90).fps - 90) < 1.0);
    CHECK(std::abs(simulate_pacing(60, 60, 60).fps - 60) < 1.0);
    // Pantallas más rápidas que el límite: no lo pasa de largo y lo alcanza
    for (const int hz : {120, 144, 240}) {
        const double fps = simulate_pacing(hz, hz, 90).fps;
        CHECK(fps > 85 && fps < 93);
    }
    // Pantalla quieta: un segundo a fps/1.8 para afinar la imagen y después 10 por segundo
    const auto idle = simulate_pacing(90, 0, 90);
    CHECK(idle.fps > 13 && idle.fps < 15);
}

void test_tour() {
    using enum TourStep;
    CHECK(tour_advance(Setup, {.needs_setup = true}) == std::nullopt);
    CHECK(tour_advance(Setup, {}) == Start);
    CHECK(tour_advance(Start, {}) == std::nullopt);
    CHECK(tour_advance(Start, {.running = true}) == OpenTablet);
    CHECK(tour_advance(OpenTablet, {.running = true}) == std::nullopt);
    CHECK(tour_advance(OpenTablet, {.running = true, .tablet_open = true}) == ShowQr);
    CHECK(tour_advance(ShowQr, {.running = true, .tablet_open = true, .pairing_shown = true}) == ScanQr);
    CHECK(tour_advance(ScanQr, {.running = true, .pairing_shown = true}) == OpenTablet);
    CHECK(tour_advance(ScanQr, {.running = true, .streaming = true}) == Place);
    // Instalando no se salta sola aunque ya haya una tablet en vivo
    CHECK(tour_advance(Usb, {.running = true, .streaming = true}) == std::nullopt);

    const WirelessPair code{"sideglass-1a2b", "clave"};
    CHECK(code.qr() == "WIFI:T:ADB;S:sideglass-1a2b;P:clave;;");
    CHECK(code.address("List of discovered mdns services\r\nadb-X\t_adb-tls-connect._tcp\t10.0.0.2:1\r\n"
                       "sideglass-1a2b\t_adb-tls-pairing._tcp\t10.0.0.4:3\r\n") == "10.0.0.4:3");
    CHECK(!code.address("otro\t_adb-tls-pairing._tcp\t10.0.0.4:3\n"));
    CHECK(!code.address("sideglass-1a2b\t_adb-tls-pairing._tcp\t10.0.0.4:3&calc\n"));

    for (const float y : {0.0f, 100.0f, 400.0f, 720.0f}) {
        const TourBox hole{560, y, 140, 34};
        const TourBox c = tour_card_place(hole, 400, 220, 720, 800, 12);
        CHECK(c.x >= 0 && c.x + c.w <= 720 && c.y >= 0 && c.y + c.h <= 800);
        CHECK(c.y >= hole.y + hole.h || c.y + c.h <= hole.y);
    }
}

void test_display_side() {
    // Monitor de 1920x1080 y tablet de 1920x1200 centrada en cada lado (como la deja set_display_position).
    CHECK(side_of(0, 0, 1920, 1080, 1920, -60, 1920, 1200) == DisplayPosition::Right);
    CHECK(side_of(0, 0, 1920, 1080, -1920, -60, 1920, 1200) == DisplayPosition::Left);
    CHECK(side_of(0, 0, 1920, 1080, 0, -1200, 1920, 1200) == DisplayPosition::Top);
    CHECK(side_of(0, 0, 1920, 1080, 0, 1080, 1920, 1200) == DisplayPosition::Bottom);
    for (const DisplayPosition pos : {DisplayPosition::Right, DisplayPosition::Left, DisplayPosition::Top, DisplayPosition::Bottom}) {
        for (const auto [w, h] : {std::pair{1920L, 1200L}, std::pair{1280L, 800L}, std::pair{2560L, 1600L}}) {
            const auto [x, y] = origin_at(pos, 0, 0, 1920, 1080, w, h);
            CHECK(side_of(0, 0, 1920, 1080, x, y, w, h) == pos); // al prenderlo vuelve al mismo lado
        }
    }
    // Estacionado: en diagonal, sin compartir borde con ningún monitor.
    const ScreenRect main{0, 0, 1920, 1080};
    CHECK(share_edge(main, {1920, -60, 1920, 1200}));
    CHECK(!share_edge(main, {1920, 1080, 1920, 1200}));
    CHECK(share_edge(main, {1919, 1080, 1920, 1200}));
    CHECK((parking_spot({main}, 1920, 1200) == std::pair{1920L, 1080L}));
    for (const auto& other : {ScreenRect{1920, 0, 2560, 1440}, ScreenRect{-1280, 56, 1280, 1024}, ScreenRect{0, 1080, 1920, 1080}}) {
        const std::vector<ScreenRect> two{main, other};
        const auto spot = parking_spot(two, 1920, 1200);
        CHECK(spot.has_value());
        if (spot) CHECK(!share_edge({spot->first, spot->second, 1920, 1200}, main) && !share_edge({spot->first, spot->second, 1920, 1200}, other));
    }
    HostConfig config;
    CHECK(!config.manages_display());
    config.auto_display = true;
    CHECK(config.manages_display());
    config.requested_display_id = R"(\\?\DISPLAY#SAN2206#5&4c0409e&0&UID260)";
    CHECK(!config.manages_display()); // se transmite un monitor físico: el virtual no se toca
    config.requested_display_id = R"(\\?\DISPLAY#MTT1337#1&28a6823a&0&UID256)";
    CHECK(config.manages_display());
    // Más ancha que el monitor: arriba y abajo empieza más a la izquierda que él.
    CHECK(side_of(0, 0, 1280, 1024, -320, -1200, 1920, 1200) == DisplayPosition::Top);
    CHECK(side_of(0, 0, 1280, 1024, -320, 1024, 1920, 1200) == DisplayPosition::Bottom);
}

void test_send_queue() {
    SendQueue queue;
    queue.push({.is_video = true});
    queue.push({}); // un ping no cuenta como video pendiente
    CHECK(queue.pending_video() == 1);
    OutgoingPacket pkt;
    CHECK(queue.pop(pkt) && pkt.is_video);
    CHECK(queue.pending_video() == 1); // sigue pendiente hasta que termina de salir
    CHECK(queue.video_done() == 1 && queue.pending_video() == 0);
    CHECK(queue.pop(pkt) && !pkt.is_video);

    // fail() despierta a quien esperaba, y lo que llega después se descarta
    bool popped = true;
    std::thread waiting([&] { OutgoingPacket p; popped = queue.pop(p); });
    queue.fail();
    waiting.join();
    CHECK(!popped && queue.failed());
    queue.push({.is_video = true});
    CHECK(queue.pending_video() == 0 && !queue.pop(pkt));
}

void test_send_stats() {
    SendStats stats;
    stats.on_sent(1000, 4.0);
    stats.on_sent(3000, 8.0);
    const auto w = stats.take();
    CHECK(w.frames == 2 && w.bytes == 4000 && w.latency_ms() == 6.0 && w.max_latency_ms == 8.0);
    CHECK(w.fps(0.5) == 4.0 && std::abs(w.mbps(1.0) - 0.032) < 1e-9);
    CHECK(stats.take().frames == 0 && stats.take().latency_ms() == 0.0); // la ventana empieza de nuevo
    CHECK(stats.total().frames == 2);
}

void test_buffer_pool() {
    BufferPool pool;
    auto buf = pool.acquire();
    buf.assign(100, 1);
    const auto* data = buf.data();
    pool.release(std::move(buf));
    const auto again = pool.acquire();
    CHECK(again.data() == data && again.empty());
}

void test_starts_picture() {
    const auto frame = [](std::initializer_list<uint8_t> headers) {
        std::vector<uint8_t> out;
        for (const uint8_t h : headers) out.insert(out.end(), {0, 0, 0, 1, h, 0x42, 0x42});
        return out;
    };
    CHECK(starts_picture(frame({0x09, 0x67, 0x68, 0x65}), false)); // aud, sps, pps, idr
    CHECK(starts_picture(frame({0x09, 0x65}), false));
    CHECK(!starts_picture(frame({0x09, 0x41}), false));
    CHECK(!starts_picture(frame({0x41, 0x65}), false)); // the first slice decides
    CHECK(starts_picture(frame({0x46, 0x40, 0x42, 0x44, 0x28}), true));
    CHECK(starts_picture(frame({0x26}), true));
    CHECK(!starts_picture(frame({0x46, 0x02}), true));
    CHECK(!starts_picture({}, false));
    const std::vector<uint8_t> cut{0, 0, 1};
    CHECK(!starts_picture(cut, false));
    // Lo justo: código de 3 bytes al principio y el encabezado como último byte
    const auto raw = [](std::initializer_list<uint8_t> bytes, bool hevc) {
        const std::vector<uint8_t> v(bytes);
        return starts_picture(v, hevc);
    };
    CHECK(raw({0, 0, 1, 0x65}, false));
    CHECK(raw({0, 0, 1, 0x26}, true));
    CHECK(!raw({0, 5, 1, 0x65}, false)); // no son códigos de inicio
    CHECK(!raw({5, 0, 1, 0x65}, false));
    CHECK(!raw({0, 0, 2, 0x65}, false));
    CHECK(!raw({0, 0, 1, 0x44, 0, 0, 1, 0x65}, false)); // la partición 4 también es imagen
    CHECK(!raw({0, 0, 1, 0x3E, 0, 0, 1, 0x26}, true));  // 31: el último tipo de imagen en HEVC
    CHECK(raw({0, 0, 1, 0x42, 0, 0, 1, 0x26}, true));   // 33: encabezado
}

void test_udp_pacer() {
    using namespace std::chrono;
    UdpPacer pacer;
    pacer.set_rate_bps(8e6); // 1 byte por microsegundo
    const auto start = steady_clock::now();
    for (int i = 0; i < 21; ++i) pacer.wait_and_account(1000);
    // El primero sale ya; los otros 20 esperan 1 ms cada uno. Nunca antes de tiempo.
    CHECK(steady_clock::now() - start >= milliseconds(19));
}

void test_key_frame_due() {
    using std::chrono::milliseconds;
    CHECK(key_frame_due(true, false, true, milliseconds(200)) && !key_frame_due(true, false, true, milliseconds(199)));
    CHECK(key_frame_due(true, true, true, milliseconds(400)) && !key_frame_due(true, true, true, milliseconds(399)));
    CHECK(!key_frame_due(false, false, false, milliseconds(5000))); // por cable nada se pierde
    CHECK(key_frame_due(false, true, false, milliseconds(1000)));   // la tablet todavía no mostró nada
    CHECK(!key_frame_due(false, true, true, milliseconds(5000)));
}

void test_touch_position() {
    // Monitor de 1920x1080 y la tablet a su izquierda: el escritorio empieza en -1920
    DisplayInfo tablet;
    tablet.left = -1920;
    tablet.top = 0;
    tablet.width = 1920;
    tablet.height = 1080;
    const VirtualDesktop desk{-1920, 0, 3840, 1080};
    CHECK((to_virtual_desktop(tablet, {.x_norm = 0, .y_norm = 0}, desk) == std::pair{0L, 0L}));
    const auto [x, y] = to_virtual_desktop(tablet, {.x_norm = 65535, .y_norm = 65535}, desk);
    CHECK(y == 65535);
    CHECK(std::lround(x * 3839 / 65535.0) == 1919); // último píxel de la tablet, no el primero del monitor
    tablet.left = 0;
    CHECK(to_virtual_desktop(tablet, {.x_norm = 65535, .y_norm = 0}, desk).first == 65535);
}

// Se conecta a un SideGlass abierto como si fuera la tablet y cuenta lo que llega (diagnóstico, sin GUI):
//   sideglass_tests --client <ip> <puerto> <archivo de clave> <segundos> [udp]
// Sale con 0 si llegó video y la sesión siguió viva hasta el final.
int client_session(const std::string& ip, uint16_t port, const std::string& key_file, int seconds, bool udp) {
    std::string err;
    const auto key = load_or_create_key(key_file, err);
    if (!key) return 1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
    UniqueSocket tcp(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (connect(tcp.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) return 2;
    SessionKeys keys;
    if (!fake_app(tcp.get(), *key, kProtocolVersion, &keys)) return 3;
    SecureChannel channel;
    channel.init(keys.tcp_c2h, keys.tcp_h2c);

    UniqueSocket video(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    sockaddr_in local{};
    local.sin_family = AF_INET;
    int len = sizeof(local);
    bind(video.get(), reinterpret_cast<sockaddr*>(&local), len);
    getsockname(video.get(), reinterpret_cast<sockaddr*>(&local), &len);
    const int buffer = 4 * 1024 * 1024;
    setsockopt(video.get(), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buffer), sizeof(buffer));

    std::array<uint8_t, 4> hello{};
    write_be16(hello.data(), udp ? ntohs(local.sin_port) : 0);
    const auto send = [&](PacketType type, std::span<const uint8_t> payload) {
        return channel.send(tcp.get(), encode_header(type, static_cast<uint32_t>(payload.size())), payload);
    };
    if (!send(PacketType::ClientHello, hello)) return 4;

    using clock = std::chrono::steady_clock;
    const auto end = clock::now() + std::chrono::seconds(seconds);
    auto next_report = clock::now() + 250ms;
    int configs = 0, frames = 0, pings = 0, datagrams = 0;
    uint64_t bytes = 0, window = 0;
    bool open = true;
    std::vector<uint8_t> record;
    std::array<char, 2048> dgram{};
    while (open && clock::now() < end) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(tcp.get(), &fds);
        FD_SET(video.get(), &fds);
        timeval tv{0, 50'000};
        select(0, &fds, nullptr, nullptr, &tv);
        if (FD_ISSET(tcp.get(), &fds)) {
            PacketView packet;
            open = channel.recv(tcp.get(), record, 16 * 1024 * 1024) && parse_packet(record, packet);
            if (!open) break;
            if (packet.type == PacketType::Config) ++configs;
            if (packet.type == PacketType::Ping) ++pings;
            if (packet.type == PacketType::VideoFrame) {
                ++frames;
                bytes += packet.payload.size();
            }
        }
        if (FD_ISSET(video.get(), &fds)) {
            const int n = recv(video.get(), dgram.data(), static_cast<int>(dgram.size()), 0);
            if (n > 0) {
                ++datagrams;
                bytes += static_cast<uint64_t>(n);
                window += static_cast<uint64_t>(n);
            }
        }
        if (udp && clock::now() >= next_report) { // como la app: sin demora y mostrando cuadros
            std::array<uint8_t, 10> fb{};
            write_be32(fb.data() + 4, static_cast<uint32_t>(std::exchange(window, 0) * 8 / 250));
            write_be16(fb.data() + 8, 10);
            open = send(PacketType::Feedback, fb);
            next_report += 250ms;
        }
    }
    std::cout << std::format("{} config={} cuadros={} datagramas={} pings={} {:.1f} Mbps {}\n",
                             udp ? "UDP" : "TCP", configs, frames, datagrams, pings,
                             static_cast<double>(bytes) * 8 / 1e6 / seconds, open ? "viva" : "CORTADA");
    return open && configs == 1 && (udp ? datagrams : frames) > 0 ? 0 : 5;
}

} // namespace

int main(int argc, char* argv[]) {
    WinsockGuard wsa;
    const std::string_view mode = argc > 1 ? argv[1] : "";
    if (mode == "--interop") return interop_server();
    if (mode == "--bench") return bench();
    if (mode == "--client" && argc >= 6) {
        return client_session(argv[2], static_cast<uint16_t>(std::stoi(argv[3])), argv[4], std::stoi(argv[5]), argc > 6);
    }
    if (mode == "--write-vectors") {
        std::ofstream f(SIDEGLASS_VECTORS, std::ios::binary | std::ios::trunc);
        f << "# Vectores del protocolo SGL2, compartidos por los tests de C++ y de Kotlin.\n"
             "# Se regeneran con: sideglass_tests --write-vectors (solo al cambiar el protocolo).\n";
        for (const auto& [k, v] : compute_vectors()) f << k << '=' << v << '\n';
        return f ? 0 : 1;
    }
    test_vectors();
    test_tampered_and_repeated_records_are_rejected();
    test_parse_packet();
    test_handshake();
    test_handshake_cancel();
    test_handshake_to_drop();
    test_pairing_code_and_key_file();
    test_qr();
    test_wire_format();
    test_config_flags_and_versions();
    test_vdd_merge();
    test_network_warning();
    test_vdd_device_id();
    test_recommended_mode();
    test_fit_stream_size();
    test_client_messages();
    test_split_frame();
    test_rate_controller();
    test_data_dir_migration();
    test_frame_pacing();
    test_update_files();
    test_tour();
    test_display_side();
    test_send_queue();
    test_send_stats();
    test_buffer_pool();
    test_udp_pacer();
    test_starts_picture();
    test_key_frame_due();
    test_touch_position();
    if (g_failures == 0) std::cout << "OK\n";
    return g_failures == 0 ? 0 : 1;
}
