/**
 * @file AiAutomationBridge.cpp
 * @brief AI 原生多通道控制桥实现（Batch / Stdio / 跨平台 Local HTTP POST /rpc）
 */

#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
inline void CloseSocket(SocketHandle s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
inline void CloseSocket(SocketHandle s) { close(s); }
#endif

namespace vipterra::editor {

namespace {

std::string TrimAscii(const std::string& s) {
    std::size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    std::size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool IsLoopbackHostHeader(const std::string& rawHost) {
    std::string host = ToLowerAscii(TrimAscii(rawHost));
    if (host.empty()) return false;
    if (host.front() == '[') {
        const std::size_t closePos = host.find(']');
        if (closePos == std::string::npos) return false;
        const std::string ip = host.substr(0, closePos + 1);
        return ip == "[::1]";
    }
    const std::size_t colonPos = host.find(':');
    if (colonPos != std::string::npos) {
        host = host.substr(0, colonPos);
    }
    return host == "127.0.0.1" || host == "localhost";
}

void SendHttpJsonResponse(SocketHandle client, int statusCode, const char* statusText, const std::string& body) {
    std::ostringstream resp;
    resp << "HTTP/1.1 " << statusCode << " " << statusText << "\r\n"
         << "Content-Type: application/json; charset=utf-8\r\n"
         << "Content-Length: " << body.size() << "\r\n"
         << "Connection: close\r\n\r\n"
         << body;
    const std::string respStr = resp.str();
    std::size_t totalSent = 0;
    while (totalSent < respStr.size()) {
        const int sent = send(client, respStr.data() + totalSent, static_cast<int>(respStr.size() - totalSent), 0);
        if (sent <= 0) break;
        totalSent += static_cast<std::size_t>(sent);
    }
}

} // namespace

AiAutomationBridge::~AiAutomationBridge() {
    StopHttpServer();
}

bool AiAutomationBridge::RunBatchFile(
    EditorCommandRegistry& registry,
    const std::string& inputJsonPath,
    const std::string& outputReportPath
) {
    std::string text;
    if (!FileSystem::ReadTextFile(inputJsonPath, text)) {
        VIPTERRA_LOG_ERROR("AiBridge", "Unable to read batch command file: ", inputJsonPath);
        return false;
    }

    Json doc;
    try {
        doc = Json::parse(text);
    } catch (const std::exception& ex) {
        VIPTERRA_LOG_ERROR("AiBridge", "Failed to parse batch JSON: ", ex.what());
        return false;
    }

    Json results = Json::array();
    bool allOk = true;
    auto processOne = [&](const Json& cmd) {
        const Json res = registry.HandleJsonRpc(cmd);
        if (res.contains("error")) allOk = false;
        results.push_back(res);
    };

    if (doc.is_array()) {
        for (const auto& item : doc) processOne(item);
    } else if (doc.is_object() && doc.contains("commands") && doc["commands"].is_array()) {
        for (const auto& item : doc["commands"]) processOne(item);
    } else {
        processOne(doc);
    }

    Json report;
    report["allOk"] = allOk;
    report["count"] = results.size();
    report["results"] = std::move(results);

    if (!outputReportPath.empty()) {
        FileSystem::WriteTextFile(outputReportPath, report.dump(2));
    } else {
        std::cout << report.dump(2) << std::endl;
    }
    return allOk;
}

void AiAutomationBridge::RunStdioLoop(EditorCommandRegistry& registry) {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;
        try {
            const Json req = Json::parse(line);
            const Json res = registry.HandleJsonRpc(req);
            std::cout << res.dump() << std::endl;
            if (req.is_object() && req.value("method", "") == "editor.quit") break;
        } catch (const std::exception& ex) {
            Json err = {
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + ex.what()}}}
            };
            std::cout << err.dump() << std::endl;
        }
    }
}

bool AiAutomationBridge::StartHttpServer(int port) {
    if (m_running.load() || m_serverThread.joinable()) return false;
    if (port < 1 || port > 65535) {
        VIPTERRA_LOG_ERROR("AiBridge", "Invalid AI HTTP port (expected 1..65535): ", port);
        return false;
    }

#if defined(_WIN32)
    WSADATA wsaData{};
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        VIPTERRA_LOG_ERROR("AiBridge", "WSAStartup failed");
        return false;
    }
    m_wsaInitialized = true;
#endif

    SocketHandle serverSock = socket(AF_INET, SOCK_STREAM, 0);
    if (serverSock == kInvalidSocket) {
        VIPTERRA_LOG_ERROR("AiBridge", "Failed to create local HTTP socket");
#if defined(_WIN32)
        if (m_wsaInitialized) { WSACleanup(); m_wsaInitialized = false; }
#endif
        return false;
    }

#if defined(_WIN32)
    const int exclusiveOpt = 1;
    setsockopt(serverSock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusiveOpt), sizeof(exclusiveOpt));
#else
    int opt = 1;
    setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));
#endif

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 仅监听 127.0.0.1，保障本地安全
    addr.sin_port = htons(static_cast<std::uint16_t>(port));

    if (bind(serverSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
        listen(serverSock, 8) < 0) {
        VIPTERRA_LOG_ERROR("AiBridge", "Failed to bind port: 127.0.0.1:", port);
        CloseSocket(serverSock);
#if defined(_WIN32)
        if (m_wsaInitialized) { WSACleanup(); m_wsaInitialized = false; }
#endif
        return false;
    }

    m_port = port;
    m_serverSock = static_cast<std::intptr_t>(serverSock);
    m_running.store(true);
    VIPTERRA_LOG_INFO("AiBridge", "AI HTTP JSON-RPC service started: http://127.0.0.1:", port, "/rpc");

    m_serverThread = std::thread([this, serverSock]() {
        constexpr std::size_t kMaxHttpBytes = 4u * 1024u * 1024u;
        constexpr std::size_t kMaxHeaderBytes = 64u * 1024u;
        while (m_running.load()) {
#if defined(_WIN32)
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(serverSock, &readSet);
            timeval tv{0, 100000}; // 100ms 超时以便及时响应停止信号
            if (select(0, &readSet, nullptr, nullptr, &tv) <= 0) continue;
#else
            pollfd pfd{};
            pfd.fd = serverSock;
            pfd.events = POLLIN;
            if (poll(&pfd, 1, 100) <= 0 || (pfd.revents & POLLIN) == 0) continue;
#endif

            SocketHandle client = accept(serverSock, nullptr, nullptr);
            if (client == kInvalidSocket) continue;

#if defined(_WIN32)
            const DWORD ioTimeoutMs = 2000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&ioTimeoutMs), sizeof(ioTimeoutMs));
#else
            const timeval ioTv{2, 0};
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &ioTv, sizeof(ioTv));
            setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &ioTv, sizeof(ioTv));
#endif

            std::string raw;
            char buf[4096];
            std::size_t headerEnd = std::string::npos;
            std::size_t contentLen = 0;
            bool hasContentLength = false;
            bool badLength = false;
            bool tooLarge = false;

            while (m_running.load()) {
                const int n = recv(client, buf, sizeof(buf), 0);
                if (n <= 0) break;
                raw.append(buf, static_cast<std::size_t>(n));
                if (headerEnd == std::string::npos) {
                    headerEnd = raw.find("\r\n\r\n");
                    if (headerEnd == std::string::npos) {
                        if (raw.size() > kMaxHeaderBytes) {
                            tooLarge = true;
                            break;
                        }
                        continue;
                    }
                    // 严格解析请求头并提取 Content-Length
                    const std::string hdrBlock = raw.substr(0, headerEnd);
                    std::istringstream hss(hdrBlock);
                    std::string line;
                    std::getline(hss, line); // 请求行
                    while (std::getline(hss, line)) {
                        const std::size_t colon = line.find(':');
                        if (colon == std::string::npos) continue;
                        const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
                        const std::string val = TrimAscii(line.substr(colon + 1));
                        if (key == "content-length") {
                            if (val.empty()) { badLength = true; break; }
                            for (char ch : val) {
                                if (!std::isdigit(static_cast<unsigned char>(ch))) { badLength = true; break; }
                            }
                            if (badLength) break;
                            errno = 0;
                            unsigned long long parsed = std::strtoull(val.c_str(), nullptr, 10);
                            if (errno == ERANGE || parsed > kMaxHttpBytes) {
                                tooLarge = true;
                                break;
                            }
                            contentLen = static_cast<std::size_t>(parsed);
                            hasContentLength = true;
                        }
                    }
                    if (badLength || tooLarge) break;
                }
                if (headerEnd != std::string::npos) {
                    if (raw.size() > headerEnd + 4 + kMaxHttpBytes) {
                        tooLarge = true;
                        break;
                    }
                    if (raw.size() >= headerEnd + 4 + contentLen) break;
                }
            }

            if (tooLarge) {
                SendHttpJsonResponse(client, 413, "Payload Too Large",
                    Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Payload Too Large"}}}}.dump());
                CloseSocket(client);
                continue;
            }
            if (headerEnd == std::string::npos || badLength) {
                SendHttpJsonResponse(client, 400, "Bad Request",
                    Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Malformed HTTP request"}}}}.dump());
                CloseSocket(client);
                continue;
            }

            const std::string hdrBlock = raw.substr(0, headerEnd);
            const std::size_t firstLineEnd = hdrBlock.find("\r\n");
            const std::string reqLine = TrimAscii(firstLineEnd == std::string::npos ? hdrBlock : hdrBlock.substr(0, firstLineEnd));
            std::istringstream rls(reqLine);
            std::string method;
            rls >> method;
            if (method != "POST") {
                SendHttpJsonResponse(client, 405, "Method Not Allowed",
                    Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Only POST is allowed"}}}}.dump());
                CloseSocket(client);
                continue;
            }

            bool hasOrigin = false;
            bool hostValid = true;
            std::string authHeader;
            if (firstLineEnd != std::string::npos) {
                std::istringstream hss(hdrBlock.substr(firstLineEnd + 2));
                std::string line;
                while (std::getline(hss, line)) {
                    const std::size_t colon = line.find(':');
                    if (colon == std::string::npos) continue;
                    const std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
                    const std::string val = TrimAscii(line.substr(colon + 1));
                    if (key == "origin") hasOrigin = true;
                    else if (key == "host") hostValid = IsLoopbackHostHeader(val);
                    else if (key == "authorization") authHeader = val;
                }
            }

            if (hasOrigin || !hostValid) {
                SendHttpJsonResponse(client, 403, "Forbidden",
                    Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Forbidden Origin or Host"}}}}.dump());
                CloseSocket(client);
                continue;
            }

            const char* envToken = std::getenv("VIPTERRA_AI_TOKEN");
            if (envToken && envToken[0] != '\0') {
                const std::string expected = std::string("Bearer ") + envToken;
                if (authHeader != expected) {
                    SendHttpJsonResponse(client, 401, "Unauthorized",
                        Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Unauthorized"}}}}.dump());
                    CloseSocket(client);
                    continue;
                }
            }

            const std::size_t availableBody = (raw.size() > headerEnd + 4) ? (raw.size() - (headerEnd + 4)) : 0u;
            if (hasContentLength && availableBody < contentLen) {
                SendHttpJsonResponse(client, 400, "Bad Request",
                    Json{{"jsonrpc","2.0"},{"id",nullptr},{"error",{{"code",-32600},{"message","Incomplete HTTP body"}}}}.dump());
                CloseSocket(client);
                continue;
            }
            const std::size_t sliceLen = hasContentLength ? contentLen : availableBody;
            const std::string body = raw.substr(headerEnd + 4, sliceLen);

            auto req = std::make_shared<PendingRequest>();
            req->body = body;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_queue.push_back(req);
            }

            // 通过条件变量等待主线程消费完成（最多 30 秒），避免轮询空转
            bool completed = false;
            std::string respBody;
            {
                std::unique_lock<std::mutex> lock(m_queueMutex);
                completed = m_queueCv.wait_for(lock, std::chrono::seconds(30), [&]() {
                    return req->done || !m_running.load();
                }) && req->done;
                if (completed) {
                    respBody = req->response;
                } else {
                    req->cancelled = true;
                }
            }

            if (completed) {
                SendHttpJsonResponse(client, 200, "OK", respBody);
            } else {
                const std::string timeoutJson = Json{
                    {"jsonrpc", "2.0"},
                    {"id", nullptr},
                    {"error", {{"code", -32001}, {"message", "RPC request timed out or server stopping"}}}
                }.dump();
                SendHttpJsonResponse(client, 504, "Gateway Timeout", timeoutJson);
            }
            CloseSocket(client);
        }

        CloseSocket(serverSock);
    });

    return true;
}

void AiAutomationBridge::PumpPendingRequests(EditorCommandRegistry& registry) {
    std::vector<std::shared_ptr<PendingRequest>> batch;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        for (auto& r : m_queue) {
            if (!r->done && !r->cancelled) batch.push_back(r);
        }
        m_queue.clear();
    }

    if (batch.empty()) return;

    for (auto& req : batch) {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (req->cancelled) continue;
        }
        std::string respStr;
        try {
            const Json j = Json::parse(req->body);
            respStr = registry.HandleJsonRpc(j).dump();
        } catch (const std::exception& ex) {
            respStr = Json{
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + ex.what()}}}
            }.dump();
        }
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            if (!req->cancelled) {
                req->response = std::move(respStr);
                req->done = true;
            }
        }
        m_queueCv.notify_all();
    }
}

void AiAutomationBridge::StopHttpServer() {
    m_running.store(false);
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        for (auto& r : m_queue) {
            r->cancelled = true;
        }
    }
    m_queueCv.notify_all();
    if (m_serverThread.joinable()) {
        m_serverThread.join();
    }
    m_serverSock = -1;
    m_port = 0;
#if defined(_WIN32)
    if (m_wsaInitialized) {
        WSACleanup();
        m_wsaInitialized = false;
    }
#endif
}

} // namespace vipterra::editor
