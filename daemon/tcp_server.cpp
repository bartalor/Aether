#include "tcp_server.h"
#include "aether/remote/wire.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

static constexpr int    MAX_EPOLL_EVENTS  = 64;

// ---------------------------------------------------------------------------
// Per-client state
// ---------------------------------------------------------------------------

enum class ClientRole : uint8_t {
    Unknown,
    Publisher,
    Subscriber,
};

enum class ClientState : uint8_t {
    Reading,       // waiting for inbound data
    WriteBlocked,  // send buffer full, waiting for EPOLLOUT
};

static constexpr size_t MAX_READ_BUF  = sizeof(aether::WireHeader) +
                                         aether::MAX_PAYLOAD + aether::MAX_TOPIC_LEN + 4;
static constexpr size_t MAX_WRITE_BUF = sizeof(aether::WireHeader) +
                                         aether::MAX_PAYLOAD;

struct TcpClient {
    int           fd;
    ClientRole    role      = ClientRole::Unknown;
    ClientState   state     = ClientState::Reading;
    std::string   topic;

    // Partial read buffer (inbound)
    uint8_t       read_buf[MAX_READ_BUF];
    size_t        read_pos  = 0;

    // Partial write buffer (outbound)
    uint8_t       write_buf[MAX_WRITE_BUF];
    size_t        write_len = 0;
    size_t        write_pos = 0;
};

// ---------------------------------------------------------------------------
// Globals — all owned by the single event loop thread
// ---------------------------------------------------------------------------

static int         g_listen_fd      = -1;
static int         g_epoll_fd       = -1;
static int         g_shutdown_efd   = -1;
static std::thread g_server_thread;

static std::unordered_map<int, TcpClient> g_clients;
static std::unordered_map<std::string, std::vector<int>> g_topic_subs;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void epoll_add(int fd, uint32_t events) {
    epoll_event ev{};
    ev.events  = events;
    ev.data.fd = fd;
    epoll_ctl(g_epoll_fd, EPOLL_CTL_ADD, fd, &ev);
}

static void epoll_mod(int fd, uint32_t events) {
    epoll_event ev{};
    ev.events  = events;
    ev.data.fd = fd;
    epoll_ctl(g_epoll_fd, EPOLL_CTL_MOD, fd, &ev);
}

static void epoll_del(int fd) {
    epoll_ctl(g_epoll_fd, EPOLL_CTL_DEL, fd, nullptr);
}

static void remove_client(int fd) {
    auto it = g_clients.find(fd);
    if (it != g_clients.end()) {
        if (it->second.role == ClientRole::Subscriber &&
            !it->second.topic.empty()) {
            auto& subs = g_topic_subs[it->second.topic];
            subs.erase(std::remove(subs.begin(), subs.end(), fd), subs.end());
            if (subs.empty())
                g_topic_subs.erase(it->second.topic);
        }
        g_clients.erase(it);
    }
    epoll_del(fd);
    close(fd);
}

// ---------------------------------------------------------------------------
// Accept new connections — loop until EAGAIN (level-triggered epoll)
// ---------------------------------------------------------------------------

static void accept_new_clients() {
    while (true) {
        sockaddr_in client_addr{};
        socklen_t addr_len = sizeof(client_addr);
        int fd = accept4(g_listen_fd,
                         reinterpret_cast<sockaddr*>(&client_addr),
                         &addr_len, SOCK_NONBLOCK);
        if (fd < 0) break;

        int opt = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

        fprintf(stderr, "[aetherd] tcp client connected: %s:%d\n",
                inet_ntoa(client_addr.sin_addr),
                ntohs(client_addr.sin_port));

        TcpClient client{};
        client.fd = fd;
        g_clients[fd] = client;
        epoll_add(fd, EPOLLIN);
    }
}

// ---------------------------------------------------------------------------
// Forward declaration
// ---------------------------------------------------------------------------

static void try_send(TcpClient& client);

// ---------------------------------------------------------------------------
// Publisher: fan out payload to all subscribers on the topic
// ---------------------------------------------------------------------------

static void handle_publish(const uint8_t* body, uint32_t body_len) {
    if (body_len < 4) return;
    uint32_t topic_len;
    std::memcpy(&topic_len, body, 4);
    if (4 + topic_len > body_len) return;

    std::string topic_name(reinterpret_cast<const char*>(body + 4), topic_len);
    const uint8_t* payload = body + 4 + topic_len;
    const uint32_t payload_len = body_len - 4 - topic_len;

    auto it = g_topic_subs.find(topic_name);
    if (it == g_topic_subs.end()) return;

    for (int sub_fd : it->second) {
        auto cit = g_clients.find(sub_fd);
        if (cit == g_clients.end()) continue;
        TcpClient& sub = cit->second;
        if (sub.state == ClientState::WriteBlocked) continue;

        aether::WireHeader whdr{};
        whdr.msg_type = aether::MsgType::Message;
        whdr.body_len = payload_len;

        std::memcpy(sub.write_buf, &whdr, sizeof(whdr));
        std::memcpy(sub.write_buf + sizeof(whdr), payload, payload_len);
        sub.write_len = sizeof(whdr) + payload_len;
        sub.write_pos = 0;

        try_send(sub);
    }
}

// ---------------------------------------------------------------------------
// Handle readable client fd
// ---------------------------------------------------------------------------

static void handle_client_readable(int fd) {
    auto it = g_clients.find(fd);
    if (it == g_clients.end()) return;
    TcpClient& client = it->second;

    ssize_t n = recv(fd, client.read_buf + client.read_pos,
                     sizeof(client.read_buf) - client.read_pos, 0);
    if (n <= 0) {
        remove_client(fd);
        return;
    }
    client.read_pos += static_cast<size_t>(n);

    // Parse and dispatch complete wire messages
    while (true) {
        if (client.read_pos < sizeof(aether::WireHeader))
            return;

        aether::WireHeader whdr;
        std::memcpy(&whdr, client.read_buf, sizeof(whdr));

        size_t msg_len = sizeof(aether::WireHeader) + whdr.body_len;
        if (client.read_pos < msg_len)
            return;

        const uint8_t* body = client.read_buf + sizeof(aether::WireHeader);

        if (client.role == ClientRole::Unknown) {
            if (whdr.msg_type == aether::MsgType::Subscribe) {
                client.role  = ClientRole::Subscriber;
                client.topic = std::string(
                    reinterpret_cast<const char*>(body), whdr.body_len);
                g_topic_subs[client.topic].push_back(client.fd);
            } else if (whdr.msg_type == aether::MsgType::Publish) {
                client.role = ClientRole::Publisher;
                handle_publish(body, whdr.body_len);
            } else {
                remove_client(client.fd);
                return;
            }
        } else if (client.role == ClientRole::Publisher) {
            if (whdr.msg_type == aether::MsgType::Publish) {
                handle_publish(body, whdr.body_len);
            } else {
                remove_client(client.fd);
                return;
            }
        }

        // Compact: shift remaining bytes to front
        size_t remaining = client.read_pos - msg_len;
        if (remaining > 0)
            std::memmove(client.read_buf, client.read_buf + msg_len, remaining);
        client.read_pos = remaining;
    }
}

// ---------------------------------------------------------------------------
// Attempt to send write_buf contents (non-blocking)
// ---------------------------------------------------------------------------

static void try_send(TcpClient& client) {
    while (client.write_pos < client.write_len) {
        ssize_t n = send(client.fd,
                         client.write_buf + client.write_pos,
                         client.write_len - client.write_pos,
                         MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                client.state = ClientState::WriteBlocked;
                epoll_mod(client.fd, EPOLLIN | EPOLLOUT);
                return;
            }
            remove_client(client.fd);
            return;
        }
        client.write_pos += static_cast<size_t>(n);
    }

    // Fully sent
    client.write_pos = 0;
    client.write_len = 0;
    client.state     = ClientState::Reading;
    epoll_mod(client.fd, EPOLLIN);
}

// ---------------------------------------------------------------------------
// Handle writable client fd (drain pending write buffer)
// ---------------------------------------------------------------------------

static void handle_client_writable(int fd) {
    auto it = g_clients.find(fd);
    if (it == g_clients.end()) return;
    try_send(it->second);
}

// ---------------------------------------------------------------------------
// Main event loop
// ---------------------------------------------------------------------------

static void server_loop() {
    fprintf(stderr, "[aetherd] tcp server listening on port %u\n",
            aether::DEFAULT_TCP_PORT);

    epoll_event events[MAX_EPOLL_EVENTS];

    while (true) {
        int n = epoll_wait(g_epoll_fd, events, MAX_EPOLL_EVENTS, -1);

        for (int i = 0; i < n; ++i) {
            int fd = events[i].data.fd;
            uint32_t ev = events[i].events;

            if (fd == g_shutdown_efd)
                goto shutdown;

            if (fd == g_listen_fd) {
                accept_new_clients();
                continue;
            }

            // Client fd
            if (ev & (EPOLLERR | EPOLLHUP)) {
                remove_client(fd);
                continue;
            }
            if (ev & EPOLLIN)
                handle_client_readable(fd);
            if (ev & EPOLLOUT)
                handle_client_writable(fd);
        }
    }

shutdown:
    for (auto& [fd, client] : g_clients)
        close(fd);
    g_clients.clear();
    g_topic_subs.clear();

    fprintf(stderr, "[aetherd] tcp server stopped\n");
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

void start_tcp_server() {
    g_listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_listen_fd < 0) {
        perror("tcp socket");
        std::abort();
    }

    int opt = 1;
    setsockopt(g_listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(aether::DEFAULT_TCP_PORT);

    if (bind(g_listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        perror("tcp bind");
        std::abort();
    }

    if (listen(g_listen_fd, 16) < 0) {
        perror("tcp listen");
        std::abort();
    }

    set_nonblocking(g_listen_fd);

    g_epoll_fd = epoll_create1(0);
    if (g_epoll_fd < 0) {
        perror("epoll_create1");
        std::abort();
    }

    g_shutdown_efd = eventfd(0, EFD_NONBLOCK);
    if (g_shutdown_efd < 0) {
        perror("eventfd");
        std::abort();
    }

    epoll_add(g_listen_fd, EPOLLIN);
    epoll_add(g_shutdown_efd, EPOLLIN);

    g_server_thread = std::thread(server_loop);
}

void stop_tcp_server() {
    if (g_shutdown_efd >= 0) {
        uint64_t val = 1;
        [[maybe_unused]] auto _ =
            write(g_shutdown_efd, &val, sizeof(val));
    }

    if (g_server_thread.joinable())
        g_server_thread.join();

    if (g_shutdown_efd >= 0) { close(g_shutdown_efd);  g_shutdown_efd = -1; }
    if (g_epoll_fd >= 0)     { close(g_epoll_fd);      g_epoll_fd     = -1; }
    if (g_listen_fd >= 0)    { close(g_listen_fd);     g_listen_fd    = -1; }
}
