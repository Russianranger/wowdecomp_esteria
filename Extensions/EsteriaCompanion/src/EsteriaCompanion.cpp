// Esteria companion link: the Android app's bottom-screen companion reads the game through it.
//
// The app (Esteria for Android) starts the client with ESTERIA_COMPANION_PORT (1..65535) and
// ESTERIA_COMPANION_TOKEN (64 hex digits) while its companion is on. A worker thread then keeps a TCP
// connection to 127.0.0.1:<port> (loopback only), introduces itself with the token, and carries
// length-prefixed frames both ways. Without both variables nothing starts and the Lua functions report
// no connection.
//
// Lua (game UI only): EsteriaCompanion_Send(text) queues one message for the app (the Esteria setup
// add-on's Companion.lua sends quest, bag and map snapshots as JSON) and returns whether a connection is
// up; EsteriaCompanion_IsConnected() returns that alone. The app's commands arrive as the event
// ESTERIA_COMPANION_COMMAND(text), signalled on the main thread; a command that arrives in the glue
// screens waits for the game UI.
//
// Textures: the app asks for files under Interface\ by path. The main thread reads them with the client's
// own CBLPFile, through the same file layers the client renders from (its MPQs, Esteria's icons and the
// Retail content), and returns B,G,R,A pixels, so the companion shows exactly the client's art.
//
// Frames: u32 length (big-endian; the type byte and the payload), u8 type, payload.
//   client -> app  'H'  "EC1 <token>"                       first frame of every connection
//                  'M'  UTF-8 text                          one EsteriaCompanion_Send
//                  'X'  u32 id, u16 w, u16 h, w*h*4 bytes   a texture (w = h = 0: not available)
//   app -> client  'C'  UTF-8 text                          -> ESTERIA_COMPANION_COMMAND
//                  'T'  u32 id, u16 max, path               the largest mip no wider than max
#include <winsock2.h>
#include <ws2tcpip.h>
#include "Engine/Source/BLPFile/blp.h"
#include "Engine/Source/FrameScript/FrameScript.h"
#include "WoW/Source/Extension/ExtensionMgr.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
constexpr uint32_t kMaxFrame = 8u << 20;      // the largest frame accepted either way
constexpr size_t kMaxQueued = 32u << 20;      // bytes waiting for the app; a message past this is dropped
constexpr size_t kMaxMessage = 256u << 10;    // one EsteriaCompanion_Send or command
constexpr size_t kMaxCommands = 256;          // commands waiting for the game UI
constexpr size_t kMaxTextureRequests = 1024;
constexpr size_t kMaxPath = 240;
constexpr uint32_t kMaxTextureSide = 1024;
constexpr int kCommandsPerFrame = 16;
constexpr int kTexturesPerFrame = 4;

uint32_t ReadBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
uint16_t ReadBE16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
void PutBE32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }
void PutBE16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }

struct TextureRequest {
    uint32_t id = 0;
    uint16_t max = 0;
    std::string path;
};

class Link {
public:
    // Reads the app's variables; false (and nothing starts) when either is missing or malformed.
    bool Configure() {
        const char* port = std::getenv("ESTERIA_COMPANION_PORT");
        const char* token = std::getenv("ESTERIA_COMPANION_TOKEN");
        if (!port || !token) return false;
        char* end = nullptr;
        long value = std::strtol(port, &end, 10);
        if (!end || *end || value < 1 || value > 65535) return false;
        if (std::strlen(token) != 64) return false;
        for (const char* c = token; *c; ++c) {
            if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'))) return false;
        }
        m_port = static_cast<uint16_t>(value);
        m_token = token;
        return true;
    }

    void Start() { m_thread = std::thread([this] { Run(); }); }

    void Stop() {
        m_stop = true;
        m_cv.notify_all();
        SOCKET s = m_socket.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) {
            shutdown(s, SD_BOTH);   // unblocks the worker's select or send
        }
        if (m_thread.joinable()) m_thread.join();
    }

    bool Connected() const { return m_connected.load(); }

    // Queues one frame for the app; false when there is no connection or too much is waiting.
    bool Send(char type, const void* payload, size_t size) {
        if (!m_connected || size + 1 > kMaxFrame) return false;
        std::vector<uint8_t> frame(5 + size);
        PutBE32(frame.data(), static_cast<uint32_t>(size + 1));
        frame[4] = static_cast<uint8_t>(type);
        if (size) std::memcpy(frame.data() + 5, payload, size);
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_outBytes + frame.size() > kMaxQueued) return false;
        m_outBytes += frame.size();
        m_out.push_back(std::move(frame));
        return true;
    }

    bool PopCommand(std::string& out) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_commands.empty()) return false;
        out = std::move(m_commands.front());
        m_commands.pop_front();
        return true;
    }

    bool PopTexture(TextureRequest& out) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_textures.empty()) return false;
        out = std::move(m_textures.front());
        m_textures.pop_front();
        return true;
    }

private:
    void Run() {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
        bool reported = false;
        while (!m_stop) {
            SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s != INVALID_SOCKET) {
                sockaddr_in address = {};
                address.sin_family = AF_INET;
                address.sin_port = htons(m_port);
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                if (connect(s, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0) {
                    BOOL on = TRUE;
                    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&on), sizeof(on));
                    m_socket = s;
                    if (!m_stop) Session(s);
                    m_socket = INVALID_SOCKET;
                    if (m_connected.exchange(false)) std::fputs("ESTERIA_COMPANION disconnected\n", stderr);
                    std::lock_guard<std::mutex> lock(m_mutex);
                    m_out.clear();   // what was queued for that connection is stale
                    m_outBytes = 0;
                    m_textures.clear();
                } else if (!reported) {
                    std::fputs("ESTERIA_COMPANION waiting for the app\n", stderr);
                    reported = true;
                }
                closesocket(s);
            }
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::seconds(2), [this] { return m_stop.load(); });
        }
        WSACleanup();
    }

    static bool SendAll(SOCKET s, const uint8_t* data, size_t size) {
        while (size) {
            int chunk = size > (1u << 20) ? int(1u << 20) : int(size);
            int sent = send(s, reinterpret_cast<const char*>(data), chunk, 0);
            if (sent <= 0) return false;
            data += sent;
            size -= static_cast<size_t>(sent);
        }
        return true;
    }

    void Session(SOCKET s) {
        std::string hello = "EC1 " + m_token;
        std::vector<uint8_t> first(5 + hello.size());
        PutBE32(first.data(), static_cast<uint32_t>(hello.size() + 1));
        first[4] = 'H';
        std::memcpy(first.data() + 5, hello.data(), hello.size());
        if (!SendAll(s, first.data(), first.size())) return;
        m_connected = true;
        std::fputs("ESTERIA_COMPANION connected\n", stderr);
        std::vector<uint8_t> in;
        std::vector<char> buffer(64u << 10);
        while (!m_stop) {
            std::deque<std::vector<uint8_t>> batch;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                batch.swap(m_out);
                m_outBytes = 0;
            }
            for (const auto& frame : batch) {
                if (!SendAll(s, frame.data(), frame.size())) return;
            }
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(s, &readable);
            timeval wait = {0, 20000};
            int ready = select(0, &readable, nullptr, nullptr, &wait);
            if (ready == SOCKET_ERROR) return;
            if (ready == 0) continue;
            int got = recv(s, buffer.data(), static_cast<int>(buffer.size()), 0);
            if (got <= 0) return;
            in.insert(in.end(), buffer.begin(), buffer.begin() + got);
            size_t at = 0;
            while (in.size() - at >= 5) {
                uint32_t length = ReadBE32(&in[at]);
                if (length < 1 || length > kMaxFrame) return;   // not the app's protocol: drop the connection
                if (in.size() - at - 4 < length) break;
                Dispatch(static_cast<char>(in[at + 4]), &in[at + 5], length - 1);
                at += 4 + size_t(length);
            }
            in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(at));
        }
    }

    void Dispatch(char type, const uint8_t* payload, size_t size) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (type == 'C') {
            if (size > kMaxMessage) return;
            if (m_commands.size() >= kMaxCommands) m_commands.pop_front();
            m_commands.emplace_back(reinterpret_cast<const char*>(payload), size);
        } else if (type == 'T') {
            if (size < 7 || size > 6 + kMaxPath) return;
            if (m_textures.size() >= kMaxTextureRequests) return;
            TextureRequest request;
            request.id = ReadBE32(payload);
            request.max = ReadBE16(payload + 4);
            request.path.assign(reinterpret_cast<const char*>(payload + 6), size - 6);
            m_textures.push_back(std::move(request));
        }
    }

    uint16_t m_port = 0;
    std::string m_token;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_connected{false};
    std::atomic<SOCKET> m_socket{INVALID_SOCKET};
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::vector<uint8_t>> m_out;
    size_t m_outBytes = 0;
    std::deque<std::string> m_commands;
    std::deque<TextureRequest> m_textures;
};

Link* s_link = nullptr;

// Only BLP files under Interface\, without "..", drive letters or control characters.
bool NormalizeTexturePath(const std::string& in, std::string& out) {
    if (in.empty() || in.size() > kMaxPath) return false;
    out.clear();
    for (char c : in) {
        if (c == '/') c = '\\';
        if (static_cast<unsigned char>(c) < 32 || c == ':' || c == '"' || c == '*' || c == '?') return false;
        out.push_back(c);
    }
    if (out.find("..") != std::string::npos || out.find("\\\\") != std::string::npos) return false;
    if (_strnicmp(out.c_str(), "Interface\\", 10) != 0) return false;
    size_t dot = out.find_last_of('.');
    size_t slash = out.find_last_of('\\');
    if (dot == std::string::npos || dot < slash) {
        out += ".blp";
    } else if (_stricmp(out.c_str() + dot, ".blp") != 0) {
        return false;
    }
    return true;
}

void AnswerTexture(const TextureRequest& request) {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> pixels;
    std::string path;
    if (NormalizeTexturePath(request.path, path)) {
        CBLPFile blp;
        if (blp.Open(path.c_str(), 0)) {
            uint32_t mip = 0;
            uint32_t max = request.max ? request.max : kMaxTextureSide;
            while (blp.IsValidMip(mip + 1) && (blp.Width(mip) > max || blp.Height(mip) > kMaxTextureSide)) ++mip;
            uint32_t w = blp.Width(mip), h = blp.Height(mip);
            uint8_t* data = nullptr;
            uint32_t stride = 0;
            if (w <= kMaxTextureSide && h <= kMaxTextureSide && blp.Lock(PIXEL_ARGB8888, mip, data, stride)) {
                if (!stride) stride = w * 4;   // an uncompressed source is returned in place
                if (data && stride >= w * 4) {
                    pixels.resize(size_t(w) * h * 4);
                    for (uint32_t row = 0; row < h; ++row) {
                        std::memcpy(&pixels[size_t(row) * w * 4], data + size_t(row) * stride, size_t(w) * 4);
                    }
                    width = w;
                    height = h;
                }
                blp.Unlock(mip);
            }
            blp.Close();
        }
    }
    std::vector<uint8_t> payload(8 + pixels.size());
    PutBE32(payload.data(), request.id);
    PutBE16(payload.data() + 4, static_cast<uint16_t>(width));
    PutBE16(payload.data() + 6, static_cast<uint16_t>(height));
    if (!pixels.empty()) std::memcpy(payload.data() + 8, pixels.data(), pixels.size());
    s_link->Send('X', payload.data(), payload.size());
}

int32_t Script_EsteriaCompanion_Send(lua_State* L) {
    size_t length = 0;
    const char* text = lua_tolstring(L, 1, &length);
    bool queued = s_link && text && length <= kMaxMessage && s_link->Send('M', text, length);
    lua_pushboolean(L, queued);
    return 1;
}

int32_t Script_EsteriaCompanion_IsConnected(lua_State* L) {
    lua_pushboolean(L, s_link && s_link->Connected());
    return 1;
}

class CompanionScript : public ClientScript {
public:
    CompanionScript() : ClientScript("EsteriaCompanion") {}

    void OnClientInitialized() override {
        auto* link = new Link();
        if (!link->Configure()) {
            delete link;
            return;
        }
        s_link = link;
        s_link->Start();
    }

    void OnUpdate(float) override {
        if (!s_link) return;
        // The event exists only in the game UI's state; in the glue screens commands wait.
        uint32_t event = sExtensionMgr->GetFrameScriptEventIndex("ESTERIA_COMPANION_COMMAND");
        if (event != UINT32_MAX) {
            for (int i = 0; i < kCommandsPerFrame; ++i) {
                std::string text;
                if (!s_link->PopCommand(text)) break;
                FrameScript_SignalEvent(event, "%s", text.c_str());
            }
        }
        for (int i = 0; i < kTexturesPerFrame; ++i) {
            TextureRequest request;
            if (!s_link->PopTexture(request)) break;
            AnswerTexture(request);
        }
    }

    void OnClientDestroy() override {
        if (!s_link) return;
        s_link->Stop();
        delete s_link;
        s_link = nullptr;
    }
};
}

void AddEsteriaCompanionExtension() {
    sExtensionMgr->RegisterLuaFunction("EsteriaCompanion_Send", Script_EsteriaCompanion_Send, FRAMESCRIPT_CONTEXTS_GAME);
    sExtensionMgr->RegisterLuaFunction("EsteriaCompanion_IsConnected", Script_EsteriaCompanion_IsConnected, FRAMESCRIPT_CONTEXTS_GAME);
    sExtensionMgr->RegisterFrameScriptEvent("ESTERIA_COMPANION_COMMAND", FRAMESCRIPT_CONTEXTS_GAME);
    new CompanionScript();
}
