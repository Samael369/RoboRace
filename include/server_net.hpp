#pragma once

#include "net_buffer.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct ClientConnection {
    int fd = -1;
    NetBuffer rx_buf;
    std::mutex send_mux;
    bool closed = false;
};

class ServerNet {
  public:
    using LineCallback = std::function<void(int client_fd, const std::string &line)>;
    using DisconnectCallback = std::function<void(int client_fd)>;
    using ThreadExitCallback = std::function<void(int client_fd)>;

    ServerNet() = default;
    ~ServerNet();

    ServerNet(const ServerNet &) = delete;
    ServerNet &operator=(const ServerNet &) = delete;

    bool start(const std::string &host, std::uint16_t port);
    void
    run(const LineCallback &on_line,
        const DisconnectCallback &on_disconnect,
        const ThreadExitCallback &on_thread_exit = {});
    void stop();

    bool send_line(int client_fd, const std::string &line);
    void close_client(int client_fd);
    void join_client_thread(int client_fd);
    void shutdown();

  private:
    int listen_fd_ = -1;
    std::atomic<bool> running_{false};
    std::mutex clients_mux_;
    std::unordered_map<int, std::shared_ptr<ClientConnection>> clients_;
    std::unordered_map<int, std::thread> client_threads_;

    void client_thread_loop(
        std::shared_ptr<ClientConnection> conn,
        LineCallback on_line,
        DisconnectCallback on_disconnect,
        ThreadExitCallback on_thread_exit
    );
};
