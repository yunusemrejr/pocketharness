// PocketHarness tests - a localhost HTTP server that gives scripted replies.
#pragma once

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "../src/common.h"

namespace pocket {
namespace test {

struct LocalServer {
    int fd = -1;
    std::string url;
    std::vector<std::string> requests;
    std::atomic<int> lingerMs{0};  // how long the connection stays open after a reply, unless the client hangs up
    std::thread worker;
    explicit LocalServer(std::vector<std::string> replies, int delayMs = 0,
                         std::function<void()> onRequest = {})
        : LocalServer(replies.size(), [replies](size_t i, const std::string&) { return replies[i]; }, delayMs, std::move(onRequest)) {}
    // A server that looks at each request before it answers.
    LocalServer(size_t count, std::function<std::string(size_t, const std::string&)> answer, int delayMs = 0,
                std::function<void()> onRequest = {}) {
        fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        if (fd < 0 || bind(fd, (sockaddr*)&addr, len) || listen(fd, 4) ||
            getsockname(fd, (sockaddr*)&addr, &len)) return;
        url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/v1";
        worker = std::thread([this, count, answer, delayMs, onRequest] {
            for (size_t i = 0; i < count;) {
                pollfd wait{fd, POLLIN, 0};
                if (poll(&wait, 1, 7000) <= 0) return;
                int client = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
                if (client < 0) return;
                timeval timeout{3, 0};
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
                std::string request;
                char buf[65536];
                for (size_t whole = 0; whole == 0 || request.size() < whole;) {
                    ssize_t n = recv(client, buf, sizeof(buf), 0);
                    if (n <= 0) break;
                    request.append(buf, n);
                    size_t end = whole ? 0 : request.find("\r\n\r\n");
                    if (whole || end == std::string::npos) continue;
                    size_t key = toLower(request.substr(0, end)).find("content-length:");
                    whole = end + 4 + (key == std::string::npos ? 0 : strtoul(request.c_str() + key + 15, nullptr, 10));
                }
                if (request.empty()) { close(client); continue; }  // port-only health probes
                const std::string reply = answer(i++, request);
                requests.push_back(request);
                if (onRequest) onRequest();
                if (delayMs) std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
                size_t sent = 0;
                while (sent < reply.size()) {
                    ssize_t n = send(client, reply.data() + sent, reply.size() - sent, MSG_NOSIGNAL);
                    if (n <= 0) break;
                    sent += n;
                }
                pollfd hungUp{client, POLLIN, 0};
                if (lingerMs) poll(&hungUp, 1, lingerMs);
                close(client);
            }
        });
    }
    void join() { if (worker.joinable()) worker.join(); }
    // For one that would answer more requests than came.
    void stop() { if (fd >= 0) shutdown(fd, SHUT_RDWR); join(); }
    ~LocalServer() { stop(); if (fd >= 0) close(fd); }
};

// `headers`: further complete lines, each ending in \r\n.
inline std::string http(const std::string& body, int status = 200, const std::string& headers = "") {
    return "HTTP/1.1 " + std::to_string(status) + " Test\r\nContent-Type: text/event-stream\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n" + headers + "Connection: close\r\n\r\n" + body;
}

}  // namespace test
}  // namespace pocket
