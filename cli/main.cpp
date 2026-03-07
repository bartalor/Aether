#include "aether/local/control.h"
#include "aether/local/subscribe.h"
#include "aether/local/publish.h"
#include "aether/local/consume.h"
#include "aether/remote/remote_publisher.h"
#include "aether/remote/remote_subscriber.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static void usage() {
    fprintf(stderr,
        "Usage:\n"
        "  aether-cli pub  [--remote <host[:port]>] <topic> <message>\n"
        "  aether-cli sub  [--remote <host[:port]>] <topic>\n"
        "  aether-cli stats\n"
        "  aether-cli shutdown\n");
}

struct RemoteOpt {
    const char* host;  // null = local mode
    uint16_t port;
};

// Scan argv[start..argc) for --remote <host[:port]>.
// Returns the parsed option. Shifts remaining args down to fill the gap.
// argc is updated to reflect removed args.
static RemoteOpt parse_remote(int& argc, char* argv[], int start) {
    RemoteOpt opt{nullptr, aether::DEFAULT_TCP_PORT};

    for (int i = start; i < argc; ++i) {
        if (strcmp(argv[i], "--remote") != 0) continue;

        if (i + 1 >= argc) {
            fprintf(stderr, "error: --remote requires a host argument\n");
            std::exit(1);
        }

        // Parse host[:port]
        opt.host = argv[i + 1];
        char* colon = const_cast<char*>(strrchr(opt.host, ':'));
        if (colon) {
            *colon = '\0';
            int p = atoi(colon + 1);
            if (p <= 0 || p > 65535) {
                fprintf(stderr, "error: invalid port in --remote %s:%s\n",
                        opt.host, colon + 1);
                std::exit(1);
            }
            opt.port = static_cast<uint16_t>(p);
        }

        // Remove --remote and its value from argv
        int removed = 2;
        for (int j = i; j + removed < argc; ++j)
            argv[j] = argv[j + removed];
        argc -= removed;
        break;
    }

    return opt;
}

// Read the daemon PID from the PID file. Returns -1 on failure.
static pid_t read_daemon_pid() {
    FILE* f = fopen(aether::DAEMON_PID_PATH, "r");
    if (!f) {
        fprintf(stderr, "error: cannot open %s — is aetherd running?\n",
                aether::DAEMON_PID_PATH);
        return -1;
    }
    int pid = 0;
    if (fscanf(f, "%d", &pid) != 1 || pid <= 0) {
        fprintf(stderr, "error: invalid PID in %s\n", aether::DAEMON_PID_PATH);
        fclose(f);
        return -1;
    }
    fclose(f);
    return static_cast<pid_t>(pid);
}

// ---------------------------------------------------------------------------
// Subcommands
// ---------------------------------------------------------------------------

static int cmd_pub(const char* topic, const char* message, const RemoteOpt& remote) {
    const auto topic_len = static_cast<uint32_t>(strlen(topic));
    const auto msg_len   = static_cast<uint32_t>(strlen(message));

    if (remote.host) {
        aether::RemotePublisher pub = aether::remote_publisher(remote.host, remote.port);
        if (!aether::remote_publish(pub, topic, topic_len, message, msg_len)) {
            fprintf(stderr, "error: remote publish failed\n");
            aether::remote_disconnect(pub);
            return 1;
        }
        printf("published %u bytes to '%s' via %s:%u\n",
               msg_len, topic, remote.host, remote.port);
        aether::remote_disconnect(pub);
    } else {
        aether::Subscription sub = aether::subscribe(topic, topic_len);
        if (!aether::publish(sub.hdr, message, msg_len)) {
            fprintf(stderr, "error: publish failed (message too large?)\n");
            aether::unsubscribe(sub);
            return 1;
        }
        printf("published %u bytes to '%s'\n", msg_len, topic);
        aether::unsubscribe(sub);
    }

    return 0;
}

static int cmd_sub(const char* topic, const RemoteOpt& remote) {
    const auto topic_len = static_cast<uint32_t>(strlen(topic));

    if (remote.host) {
        aether::RemoteSubscriber rsub =
            aether::remote_subscriber(remote.host, topic, topic_len, remote.port);

        printf("subscribed to '%s' via %s:%u, waiting for messages... (Ctrl-C to stop)\n",
               topic, remote.host, remote.port);

        char buf[aether::MAX_PAYLOAD];
        while (true) {
            int n = aether::remote_consume(rsub, buf, sizeof(buf));
            if (n < 0) {
                fprintf(stderr, "[disconnected]\n");
                break;
            }
            fwrite(buf, 1, static_cast<size_t>(n), stdout);
            putchar('\n');
            fflush(stdout);
        }

        aether::remote_disconnect(rsub);
    } else {
        aether::Subscription sub = aether::subscribe(topic, topic_len);

        uint64_t read_seq = sub.hdr->write_seq.load(std::memory_order_relaxed);
        char buf[aether::SLOT_DATA_SIZE];
        uint32_t buf_len;

        printf("subscribed to '%s', waiting for messages... (Ctrl-C to stop)\n", topic);

        while (true) {
            buf_len = sizeof(buf);
            aether::ConsumeResult r = aether::consume(sub.hdr, buf, buf_len, read_seq);

            if (r == aether::ConsumeResult::Ok) {
                fwrite(buf, 1, buf_len, stdout);
                putchar('\n');
                fflush(stdout);
            } else if (r == aether::ConsumeResult::Lapped) {
                fprintf(stderr, "[lapped — skipped to seq %llu]\n",
                        static_cast<unsigned long long>(read_seq));
            } else {
                usleep(1000); // 1ms — avoid busy spin
            }
        }

        aether::unsubscribe(sub);
    }

    return 0;
}

static int cmd_stats() {
    pid_t pid = read_daemon_pid();
    if (pid < 0) return 1;

    if (kill(pid, SIGUSR1) != 0) {
        perror("kill(SIGUSR1)");
        return 1;
    }
    printf("sent SIGUSR1 to aetherd (pid %d) — check daemon stderr for stats\n", pid);
    return 0;
}

static int cmd_shutdown() {
    pid_t pid = read_daemon_pid();
    if (pid < 0) return 1;

    if (kill(pid, SIGTERM) != 0) {
        perror("kill(SIGTERM)");
        return 1;
    }
    printf("sent SIGTERM to aetherd (pid %d)\n", pid);
    return 0;
}

// ---------------------------------------------------------------------------
// Entry point
// ---------------------------------------------------------------------------

int main(int argc, char* argv[]) {
    if (argc < 2) {
        usage();
        return 1;
    }

    const char* cmd = argv[1];

    if (strcmp(cmd, "pub") == 0) {
        RemoteOpt remote = parse_remote(argc, argv, 2);
        if (argc != 4) {
            fprintf(stderr, "Usage: aether-cli pub [--remote <host[:port]>] <topic> <message>\n");
            return 1;
        }
        return cmd_pub(argv[2], argv[3], remote);
    }

    if (strcmp(cmd, "sub") == 0) {
        RemoteOpt remote = parse_remote(argc, argv, 2);
        if (argc != 3) {
            fprintf(stderr, "Usage: aether-cli sub [--remote <host[:port]>] <topic>\n");
            return 1;
        }
        return cmd_sub(argv[2], remote);
    }

    if (strcmp(cmd, "stats") == 0) {
        return cmd_stats();
    }

    if (strcmp(cmd, "shutdown") == 0) {
        return cmd_shutdown();
    }

    fprintf(stderr, "unknown command: %s\n", cmd);
    usage();
    return 1;
}
