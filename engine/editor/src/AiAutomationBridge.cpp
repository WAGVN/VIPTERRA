/**
 * @file AiAutomationBridge.cpp
 * @brief AI 原生多通道控制桥实现（Batch / Stdio / 跨平台 Local HTTP POST /rpc）
 */

#include "vipterra/editor/AiAutomationBridge.h"
#include "vipterra/core/FileSystem.h"
#include "vipterra/core/Log.h"

#include <chrono>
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
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr SocketHandle kInvalidSocket = -1;
inline void CloseSocket(SocketHandle s) { close(s); }
#endif

namespace vipterra::editor {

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
    if (m_running.load() || port <= 0) return false;
    m_port = port;
    m_running.store(true);

    m_serverThread = std::thread([this, port]() {
#if defined(_WIN32)
        WSADATA wsaData{};
        WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
        SocketHandle serverSock = socket(AF_INET, SOCK_STREAM, 0);
        if (serverSock == kInvalidSocket) {
            VIPTERRA_LOG_ERROR("AiBridge", "Failed to create local HTTP socket");
            m_running.store(false);
            return;
        }

        int opt = 1;
        setsockopt(serverSock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // 仅监听 127.0.0.1，保障本地安全
        addr.sin_port = htons(static_cast<std::uint16_t>(port));

        if (bind(serverSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
            listen(serverSock, 8) < 0) {
            VIPTERRA_LOG_ERROR("AiBridge", "Failed to bind port: 127.0.0.1:", port);
            CloseSocket(serverSock);
            m_running.store(false);
            return;
        }

        VIPTERRA_LOG_INFO("AiBridge", "AI HTTP JSON-RPC service started: http://127.0.0.1:", port, "/rpc");

        while (m_running.load()) {
            fd_set readSet;
            FD_ZERO(&readSet);
            FD_SET(serverSock, &readSet);
            timeval tv{0, 100000}; // 100ms 超时以便及时响应停止信号
            if (select(static_cast<int>(serverSock) + 1, &readSet, nullptr, nullptr, &tv) <= 0) continue;

            SocketHandle client = accept(serverSock, nullptr, nullptr);
            if (client == kInvalidSocket) continue;

            std::string raw;
            char buf[4096];
            while (true) {
                const int n = recv(client, buf, sizeof(buf), 0);
                if (n <= 0) break;
                raw.append(buf, static_cast<std::size_t>(n));
                const std::size_t headerEnd = raw.find("\r\n\r\n");
                if (headerEnd != std::string::npos) {
                    std::size_t contentLen = 0;
                    const std::size_t clPos = raw.find("Content-Length:");
                    if (clPos != std::string::npos) {
                        contentLen = static_cast<std::size_t>(std::strtoul(raw.c_str() + clPos + 15, nullptr, 10));
                    }
                    if (raw.size() >= headerEnd + 4 + contentLen) break;
                }
                if (raw.size() > 4 * 1024 * 1024) break;
            }

            const std::size_t bodyStart = raw.find("\r\n\r\n");
            const std::string body = (bodyStart != std::string::npos) ? raw.substr(bodyStart + 4) : "";

            auto req = std::make_shared<PendingRequest>();
            req->body = body;
            {
                std::lock_guard<std::mutex> lock(m_queueMutex);
                m_queue.push_back(req);
            }

            // 等待主线程消费完成（最多 30 秒，适配较慢的导出或步进模拟指令）
            for (int wait = 0; wait < 3000 && m_running.load(); ++wait) {
                {
                    std::lock_guard<std::mutex> lock(m_queueMutex);
                    if (req->done) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }

            std::ostringstream resp;
            resp << "HTTP/1.1 200 OK\r\n"
                 << "Content-Type: application/json; charset=utf-8\r\n"
                 << "Content-Length: " << req->response.size() << "\r\n"
                 << "Connection: close\r\n\r\n"
                 << req->response;
            const std::string respStr = resp.str();
            send(client, respStr.c_str(), static_cast<int>(respStr.size()), 0);
            CloseSocket(client);
        }

        CloseSocket(serverSock);
#if defined(_WIN32)
        WSACleanup();
#endif
    });

    return true;
}

void AiAutomationBridge::PumpPendingRequests(EditorCommandRegistry& registry) {
    std::vector<std::shared_ptr<PendingRequest>> batch;
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        for (auto& r : m_queue) {
            if (!r->done) batch.push_back(r);
        }
        m_queue.clear();
    }

    for (auto& req : batch) {
        try {
            const Json j = Json::parse(req->body);
            req->response = registry.HandleJsonRpc(j).dump();
        } catch (const std::exception& ex) {
            req->response = Json{
                {"jsonrpc", "2.0"},
                {"id", nullptr},
                {"error", {{"code", -32700}, {"message", std::string("Parse error: ") + ex.what()}}}
            }.dump();
        }
        std::lock_guard<std::mutex> lock(m_queueMutex);
        req->done = true;
    }
}

void AiAutomationBridge::StopHttpServer() {
    if (!m_running.load()) return;
    m_running.store(false);
    if (m_serverThread.joinable()) {
        m_serverThread.join();
    }
}

} // namespace vipterra::editor
