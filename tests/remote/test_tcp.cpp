#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest.h"

#include "aether/remote/remote_publisher.h"
#include "aether/remote/remote_subscriber.h"
#include "aether/remote/wire.h"

#include <atomic>
#include <csignal>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

// ---------------------------------------------------------------------------
// Helper: start and stop the daemon for each test
// ---------------------------------------------------------------------------

static pid_t g_daemon_pid = -1;

static void start_daemon() {
    g_daemon_pid = fork();
    if (g_daemon_pid == 0) {
        execl(AETHERD_PATH, "aetherd", nullptr);
        _exit(1);
    }
    usleep(200'000); // 200ms — give daemon time to bind
}

static void stop_daemon() {
    if (g_daemon_pid > 0) {
        kill(g_daemon_pid, SIGTERM);
        waitpid(g_daemon_pid, nullptr, 0);
        g_daemon_pid = -1;
    }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

TEST_CASE("tcp pub then sub receives message") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "test", 4);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");
    const char* msg = "hello over tcp";
    REQUIRE(aether::remote_publish(pub, "test", 4, msg, strlen(msg)));
    aether::remote_disconnect(pub);

    char buf[aether::MAX_PAYLOAD];
    int n = aether::remote_consume(sub, buf, sizeof(buf), 2000);

    CHECK(n == static_cast<int>(strlen(msg)));
    CHECK(memcmp(buf, msg, strlen(msg)) == 0);

    aether::remote_disconnect(sub);
    stop_daemon();
}

TEST_CASE("tcp sub receives multiple messages") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "multi", 5);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");
    for (int i = 0; i < 5; ++i) {
        char msg[32];
        int len = snprintf(msg, sizeof(msg), "msg-%d", i);
        REQUIRE(aether::remote_publish(pub, "multi", 5, msg, len));
    }
    aether::remote_disconnect(pub);

    for (int i = 0; i < 5; ++i) {
        char expected[32];
        int exp_len = snprintf(expected, sizeof(expected), "msg-%d", i);

        char buf[aether::MAX_PAYLOAD];
        int n = aether::remote_consume(sub, buf, sizeof(buf), 2000);

        CHECK(n == exp_len);
        CHECK(memcmp(buf, expected, exp_len) == 0);
    }

    aether::remote_disconnect(sub);
    stop_daemon();
}

TEST_CASE("tcp fan-out to multiple subscribers") {
    start_daemon();

    auto sub1 = aether::remote_subscriber("127.0.0.1", "fanout", 6);
    auto sub2 = aether::remote_subscriber("127.0.0.1", "fanout", 6);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");
    const char* msg = "broadcast";
    REQUIRE(aether::remote_publish(pub, "fanout", 6, msg, strlen(msg)));
    aether::remote_disconnect(pub);

    char buf1[aether::MAX_PAYLOAD];
    int n1 = aether::remote_consume(sub1, buf1, sizeof(buf1), 2000);
    CHECK(n1 == static_cast<int>(strlen(msg)));
    CHECK(memcmp(buf1, msg, strlen(msg)) == 0);

    char buf2[aether::MAX_PAYLOAD];
    int n2 = aether::remote_consume(sub2, buf2, sizeof(buf2), 2000);
    CHECK(n2 == static_cast<int>(strlen(msg)));
    CHECK(memcmp(buf2, msg, strlen(msg)) == 0);

    aether::remote_disconnect(sub1);
    aether::remote_disconnect(sub2);
    stop_daemon();
}

TEST_CASE("tcp topic isolation") {
    start_daemon();

    auto sub_alpha = aether::remote_subscriber("127.0.0.1", "alpha", 5);
    auto sub_beta  = aether::remote_subscriber("127.0.0.1", "beta", 4);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");
    const char* msg = "for-alpha";
    REQUIRE(aether::remote_publish(pub, "alpha", 5, msg, strlen(msg)));
    aether::remote_disconnect(pub);

    // alpha subscriber should receive the message
    char buf[aether::MAX_PAYLOAD];
    int n = aether::remote_consume(sub_alpha, buf, sizeof(buf), 2000);
    CHECK(n == static_cast<int>(strlen(msg)));
    CHECK(memcmp(buf, msg, strlen(msg)) == 0);

    // beta subscriber should time out — no messages for its topic
    n = aether::remote_consume(sub_beta, buf, sizeof(buf), 500);
    CHECK(n == -1);

    aether::remote_disconnect(sub_alpha);
    aether::remote_disconnect(sub_beta);
    stop_daemon();
}

TEST_CASE("tcp large payload at MAX_PAYLOAD") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "big", 3);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");

    // Fill a MAX_PAYLOAD-sized buffer with a recognizable pattern
    char payload[aether::MAX_PAYLOAD];
    for (uint32_t i = 0; i < aether::MAX_PAYLOAD; ++i)
        payload[i] = static_cast<char>('A' + (i % 26));

    REQUIRE(aether::remote_publish(pub, "big", 3, payload, aether::MAX_PAYLOAD));
    aether::remote_disconnect(pub);

    char buf[aether::MAX_PAYLOAD];
    int n = aether::remote_consume(sub, buf, sizeof(buf), 2000);
    CHECK(n == static_cast<int>(aether::MAX_PAYLOAD));
    CHECK(memcmp(buf, payload, aether::MAX_PAYLOAD) == 0);

    aether::remote_disconnect(sub);
    stop_daemon();
}

TEST_CASE("tcp subscriber survives publisher disconnect") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "disc", 4);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");
    const char* msg = "before-disconnect";
    REQUIRE(aether::remote_publish(pub, "disc", 4, msg, strlen(msg)));
    aether::remote_disconnect(pub);

    // Subscriber should still receive the message
    char buf[aether::MAX_PAYLOAD];
    int n = aether::remote_consume(sub, buf, sizeof(buf), 2000);
    CHECK(n == static_cast<int>(strlen(msg)));
    CHECK(memcmp(buf, msg, strlen(msg)) == 0);

    // No more messages — should time out, not crash
    n = aether::remote_consume(sub, buf, sizeof(buf), 500);
    CHECK(n == -1);

    aether::remote_disconnect(sub);
    stop_daemon();
}

TEST_CASE("tcp publisher survives subscriber disconnect") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "drop", 4);
    usleep(50'000);

    auto pub = aether::remote_publisher("127.0.0.1");

    // Disconnect the subscriber before publishing
    aether::remote_disconnect(sub);
    usleep(50'000); // give daemon time to notice the hangup

    // Publishing to a topic with no subscribers should succeed (not crash)
    const char* msg = "after-sub-left";
    CHECK(aether::remote_publish(pub, "drop", 4, msg, strlen(msg)));

    aether::remote_disconnect(pub);
    stop_daemon();
}

TEST_CASE("tcp remote_consume times out when no messages") {
    start_daemon();

    auto sub = aether::remote_subscriber("127.0.0.1", "empty", 5);

    char buf[aether::MAX_PAYLOAD];
    int n = aether::remote_consume(sub, buf, sizeof(buf), 500);
    CHECK(n == -1);

    aether::remote_disconnect(sub);
    stop_daemon();
}

// ---------------------------------------------------------------------------
// Stress test
// ---------------------------------------------------------------------------

TEST_CASE("tcp stress: multiple publishers and subscribers") {
    constexpr int NUM_PUBS       = 3;
    constexpr int MSGS_PER_PUB   = 100;
    constexpr int TOTAL_MSGS     = NUM_PUBS * MSGS_PER_PUB;
    constexpr int NUM_SUBS       = 2;

    start_daemon();

    // Start subscribers first
    std::vector<std::thread> sub_threads;
    std::atomic<int> sub_counts[NUM_SUBS];
    for (int i = 0; i < NUM_SUBS; ++i)
        sub_counts[i].store(0);

    for (int s = 0; s < NUM_SUBS; ++s) {
        sub_threads.emplace_back([&sub_counts, s]() {
            auto sub = aether::remote_subscriber("127.0.0.1", "stress", 6);
            char buf[aether::MAX_PAYLOAD];
            int received = 0;
            while (received < TOTAL_MSGS) {
                int n = aether::remote_consume(sub, buf, sizeof(buf), 5000);
                if (n <= 0) break;
                ++received;
            }
            sub_counts[s].store(received);
            aether::remote_disconnect(sub);
        });
    }

    usleep(100'000); // let subscribers register

    // Launch publishers concurrently
    std::vector<std::thread> pub_threads;
    for (int p = 0; p < NUM_PUBS; ++p) {
        pub_threads.emplace_back([p]() {
            auto pub = aether::remote_publisher("127.0.0.1");
            for (int i = 0; i < MSGS_PER_PUB; ++i) {
                char msg[64];
                int len = snprintf(msg, sizeof(msg), "pub%d-msg%d", p, i);
                aether::remote_publish(pub, "stress", 6, msg, len);
            }
            aether::remote_disconnect(pub);
        });
    }

    for (auto& t : pub_threads)  t.join();
    for (auto& t : sub_threads)  t.join();

    for (int s = 0; s < NUM_SUBS; ++s) {
        INFO("subscriber ", s);
        CHECK(sub_counts[s].load() == TOTAL_MSGS);
    }

    stop_daemon();
}
