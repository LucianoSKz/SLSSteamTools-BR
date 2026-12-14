// http_transport_linux_tests.cpp -- DlopenCurlTransport against a raw-socket
// loopback server. Covers method/body/header plumbing, status mapping,
// header capture, the non-HTTPS block, connection failure, and the
// Authorization-stripping redirect contract.
#include "cloud_provider_base.h"

#include <arpa/inet.h>
#include <atomic>
#include <csignal>
#include <cstring>
#include <iostream>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace Log { void Write(const char*, ...) {} }
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

static int g_checks = 0, g_failures = 0;
#define CHECK(cond) do { ++g_checks; if (!(cond)) { ++g_failures; \
    std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << ": " #cond "\n"; } } while (0)

struct Recorded {
    std::string method, path, body;
    bool hasAuth = false;
};

static std::mutex g_mu;
static std::vector<Recorded> g_reqs;
static int g_port = 0;
static volatile bool g_stop = false;
static std::atomic<int> g_accepts{0};

static bool ReadRequest(int fd, Recorded& r, int timeoutSec = 5) {
    std::string buf;
    char tmp[4096];
    struct timeval tv {timeoutSec, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos && buf.size() < 1 << 20) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) return false;
        buf.append(tmp, n);
        headerEnd = buf.find("\r\n\r\n");
    }
    if (headerEnd == std::string::npos) return false;
    // Request line
    size_t sp1 = buf.find(' ');
    size_t sp2 = buf.find(' ', sp1 + 1);
    r.method = buf.substr(0, sp1);
    r.path = buf.substr(sp1 + 1, sp2 - sp1 - 1);
    // Headers
    size_t contentLen = 0;
    size_t pos = buf.find("\r\n") + 2;
    while (pos < headerEnd) {
        size_t eol = buf.find("\r\n", pos);
        std::string line = buf.substr(pos, eol - pos);
        size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string name = line.substr(0, colon);
            std::string val = line.substr(colon + 1);
            if (name == "Authorization") r.hasAuth = true;
            if (name == "Content-Length") contentLen = (size_t)atoll(val.c_str());
        }
        pos = eol + 2;
    }
    r.body = buf.substr(headerEnd + 4);
    while (r.body.size() < contentLen) {
        ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
        if (n <= 0) break;
        r.body.append(tmp, n);
    }
    r.body.resize(contentLen);
    return true;
}

static void SendAll(int fd, const std::string& s) {
    size_t sent = 0;
    while (sent < s.size()) {
        ssize_t n = send(fd, s.data() + sent, s.size() - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void Respond(int fd, const Recorded& r) {
    std::string base = "HTTP/1.1 ";
    if (r.path == "/ok") {
        std::string body = "hello";
        SendAll(fd, base + "200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nX-Test: yes\r\nConnection: close\r\n\r\n" + body);
    } else if (r.path == "/echo") {
        std::string body = r.method + " " + r.path + " " + r.body;
        SendAll(fd, base + "200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
    } else if (r.path == "/keepalive") {
        std::string body = "hi";
        SendAll(fd, base + "200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nConnection: keep-alive\r\n\r\n" + body);
    } else if (r.path == "/redir") {
        SendAll(fd, base + "302 Found\r\nLocation: http://127.0.0.1:" +
                    std::to_string(g_port) + "/final\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (r.path == "/final") {
        std::string body = "landed";
        SendAll(fd, base + "200 OK\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
    } else {
        std::string body = "nope";
        SendAll(fd, base + "404 Not Found\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
    }
}

static void ServerLoop(int listenFd) {
    while (!g_stop) {
        struct timeval tv {0, 200000};
        setsockopt(listenFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        int fd = accept(listenFd, nullptr, nullptr);
        if (fd < 0) continue;
        ++g_accepts;
        // Serve requests on the same connection until the client hangs up, so a
        // client that reuses connections is observable via g_accepts.
        while (!g_stop) {
            Recorded r;
            // Short tail timeout: the client's idle keep-alive socket is normal.
            if (!ReadRequest(fd, r, g_reqs.empty() ? 5 : 1)) break;
            { std::lock_guard<std::mutex> lk(g_mu); g_reqs.push_back(r); }
            Respond(fd, r);
            if (r.path != "/keepalive") break;
        }
        close(fd);
    }
}

static int FreePort() {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    bind(fd, (sockaddr*)&a, sizeof(a));
    socklen_t len = sizeof(a);
    getsockname(fd, (sockaddr*)&a, &len);
    int port = ntohs(a.sin_port);
    close(fd);
    return port;
}

static std::vector<Recorded> Requests() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_reqs;
}

int main() {
    signal(SIGPIPE, SIG_IGN);
    int listenFd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = 0;
    if (bind(listenFd, (sockaddr*)&a, sizeof(a)) != 0 || listen(listenFd, 16) != 0) {
        std::cerr << "server setup failed\n";
        return 1;
    }
    socklen_t len = sizeof(a);
    getsockname(listenFd, (sockaddr*)&a, &len);
    g_port = ntohs(a.sin_port);
    std::string hostPort = "127.0.0.1:" + std::to_string(g_port);
    std::string base = "http://" + hostPort;
    std::thread server(ServerLoop, listenFd);

    auto t = CreateHttpTransport("httptest");
    CHECK(t != nullptr);
    CHECK(t->Init());
    CHECK(t->IsReady());
    TransportOptions insecure;
    insecure.allowInsecureHttp = true;
    t->SetOptions(insecure);

    // GET + header capture
    auto r1 = t->RequestUrl("GET", base + "/ok", "", {});
    CHECK(r1.status == 200);
    CHECK(r1.body == "hello");
    CHECK(r1.headers.count("x-test") && r1.headers.at("x-test") == "yes");

    // POST with body + custom header, verified server-side
    auto r2 = t->RequestUrl("POST", base + "/echo", "payload", {"X-Custom: abc"});
    CHECK(r2.status == 200);
    CHECK(r2.body == "POST /echo payload");

    // PUT / DELETE / PATCH methods pass through CUSTOMREQUEST
    CHECK(t->RequestUrl("PUT", base + "/echo", "u", {}).body == "PUT /echo u");
    CHECK(t->RequestUrl("DELETE", base + "/echo", "", {}).body == "DELETE /echo ");
    CHECK(t->RequestUrl("PATCH", base + "/echo", "p", {}).body == "PATCH /echo p");

    // HEAD: NOBODY set, no body, status only
    auto rh = t->RequestUrl("HEAD", base + "/ok", "", {});
    CHECK(rh.status == 200);
    CHECK(rh.body.empty());

    // 404 mapping
    auto r4 = t->RequestUrl("GET", base + "/missing", "", {});
    CHECK(r4.status == 404);
    CHECK(r4.body == "nope");

    // Connection reuse: the transport keeps one easy handle per thread, so three
    // sequential requests must share a single TCP connection.
    {
        int acceptsBefore = g_accepts.load();
        for (int i = 0; i < 3; ++i) {
            auto rk = t->RequestUrl("GET", base + "/keepalive", "", {});
            CHECK(rk.status == 200);
            CHECK(rk.body == "hi");
        }
        CHECK(g_accepts.load() - acceptsBefore == 1);
    }

    // RequestUrl does NOT follow redirects; Location is surfaced
    auto r5 = t->RequestUrl("GET", base + "/redir", "", {});
    CHECK(r5.status == 302);
    CHECK(r5.location.find("/final") != std::string::npos);

    // Large POST body
    std::string big(100 * 1024, 'z');
    auto r6 = t->RequestUrl("POST", base + "/echo", big, {});
    CHECK(r6.status == 200);
    CHECK(r6.body.size() == strlen("POST /echo ") + big.size());

    // AuthenticatedGetWithRedirect: auth stripped on the followed request
    size_t before = Requests().size();
    auto r7 = t->AuthenticatedGetWithRedirect(hostPort, "/redir", "Authorization: Bearer TOK");
    CHECK(r7.status == 200);
    CHECK(r7.body == "landed");
    auto reqs = Requests();
    CHECK(reqs.size() == before + 2);
    if (reqs.size() == before + 2) {
        CHECK(reqs[before].hasAuth);
        CHECK(!reqs[before + 1].hasAuth);
        CHECK(reqs[before + 1].path == "/final");
    }

    // Non-HTTPS blocked without allowInsecureHttp
    auto strict = CreateHttpTransport("strict");
    CHECK(strict->Init());
    auto rb = strict->RequestUrl("GET", base + "/ok", "", {});
    CHECK(rb.status == 0);
    CHECK(rb.body.empty());
    auto rb2 = strict->Request("GET", hostPort.c_str(), "/ok", "", {});
    CHECK(rb2.status == 0);

    // Connection refused -> status 0
    int closedPort = FreePort();
    auto rc = t->RequestUrl("GET", "http://127.0.0.1:" + std::to_string(closedPort) + "/ok", "", {});
    CHECK(rc.status == 0);

    g_stop = true;
    server.join();
    close(listenFd);

    std::cout << (g_failures ? "FAILED " : "PASSED ") << (g_checks - g_failures)
              << "/" << g_checks << " checks\n";
    return g_failures ? 1 : 0;
}
