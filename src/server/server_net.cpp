#include "server_net.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

ServerNet::~ServerNet() {
    shutdown();
}

bool ServerNet::start(const std::string &host, std::uint16_t port) {
    std::signal(SIGPIPE, SIG_IGN);

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        return false;
    }

    int opt = 1;
    if (::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    int flags = ::fcntl(listen_fd_, F_GETFL, 0);
    if (flags < 0 || ::fcntl(listen_fd_, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    sockaddr_in addr{};
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);

    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) <= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    if (::listen(listen_fd_, SOMAXCONN) < 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

    running_ = true;
    return true;
}

void ServerNet::stop() {
    running_ = false;
}

void ServerNet::client_thread_loop(
    std::shared_ptr<ClientConnection> conn,
    LineCallback on_line,
    DisconnectCallback on_disconnect,
    ThreadExitCallback on_thread_exit
) {
    int fd = conn->fd;
    char buffer[4096];
    bool disconnected = false;

    while (running_) {
        {
            std::lock_guard<std::mutex> lock(conn->send_mux);
            if (conn->closed) {
                break;
            }
        }

        pollfd pfd{fd, POLLIN, 0};
        int rc = ::poll(&pfd, 1, 50);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            disconnected = true;
            break;
        }
        if (rc == 0) {
            continue;
        }

        if (pfd.revents & (POLLIN | POLLERR | POLLHUP)) {
            bool read_ok = true;
            while (true) {
                ssize_t bytes_read = ::recv(fd, buffer, sizeof(buffer), 0);
                if (bytes_read == 0) {
                    read_ok = false;
                    break;
                }
                if (bytes_read < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) {
                        continue;
                    }
                    read_ok = false;
                    break;
                }
                conn->rx_buf.append(buffer, static_cast<std::size_t>(bytes_read));
            }

            std::string line;
            while (true) {
                LineStatus status = conn->rx_buf.pop_line(line);
                if (status == LineStatus::OK) {
                    on_line(fd, line);
                    std::lock_guard<std::mutex> lock(conn->send_mux);
                    if (conn->closed) {
                        read_ok = false;
                        break;
                    }
                } else if (status == LineStatus::NEED_MORE) {
                    break;
                } else if (status == LineStatus::TOO_LONG) {
                    read_ok = false;
                    break;
                }
            }

            if (!read_ok) {
                disconnected = true;
                break;
            }
        }
    }

    if (disconnected) {
        on_disconnect(fd);
    }
    close_client(fd);
    if (on_thread_exit) {
        on_thread_exit(fd);
    }
}

void ServerNet::run(
    const LineCallback &on_line,
    const DisconnectCallback &on_disconnect,
    const ThreadExitCallback &on_thread_exit
) {
    while (running_) {
        if (listen_fd_ < 0) {
            break;
        }

        pollfd pfd{listen_fd_, POLLIN, 0};
        int ret = ::poll(&pfd, 1, 50);
        if (ret < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ret == 0) {
            continue;
        }

        if (pfd.revents & POLLIN) {
            while (running_) {
                sockaddr_in client_addr{};
                socklen_t addr_len = sizeof(client_addr);
                int client_fd =
                    ::accept(listen_fd_, reinterpret_cast<sockaddr *>(&client_addr), &addr_len);
                if (client_fd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    }
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }

                int flags = ::fcntl(client_fd, F_GETFL, 0);
                if (flags >= 0) {
                    ::fcntl(client_fd, F_SETFL, flags | O_NONBLOCK);
                }

                auto conn = std::make_shared<ClientConnection>();
                conn->fd = client_fd;
                {
                    std::lock_guard<std::mutex> lock(clients_mux_);
                    clients_[client_fd] = conn;
                    client_threads_[client_fd] = std::thread(
                        &ServerNet::client_thread_loop, this, conn, on_line, on_disconnect,
                        on_thread_exit
                    );
                }
            }
        }
    }

    std::vector<std::thread> remaining;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        for (auto &pair : client_threads_) {
            if (pair.second.joinable()) {
                remaining.push_back(std::move(pair.second));
            }
        }
        client_threads_.clear();
    }
    for (auto &t : remaining) {
        if (t.get_id() != std::this_thread::get_id()) {
            t.join();
        }
    }
}

void ServerNet::join_client_thread(int client_fd) {
    std::thread t;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        auto it = client_threads_.find(client_fd);
        if (it != client_threads_.end()) {
            t = std::move(it->second);
            client_threads_.erase(it);
        }
    }
    if (t.joinable() && t.get_id() != std::this_thread::get_id()) {
        t.join();
    }
}

bool ServerNet::send_line(int client_fd, const std::string &line) {
    std::shared_ptr<ClientConnection> conn;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        auto it = clients_.find(client_fd);
        if (it == clients_.end()) {
            return false;
        }
        conn = it->second;
    }

    std::lock_guard<std::mutex> lock(conn->send_mux);
    if (conn->closed || conn->fd < 0) {
        return false;
    }

    std::string payload = line;
    if (payload.empty() || payload.back() != '\n') {
        payload.push_back('\n');
    }

    const char *data = payload.data();
    std::size_t total_sent = 0;
    std::size_t total_len = payload.size();

    while (total_sent < total_len) {
        ssize_t sent = ::send(conn->fd, data + total_sent, total_len - total_sent, 0);
        if (sent < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                pollfd pfd{conn->fd, POLLOUT, 0};
                if (::poll(&pfd, 1, 100) <= 0) {
                    return false;
                }
                continue;
            }
            return false;
        }
        total_sent += static_cast<std::size_t>(sent);
    }

    return true;
}

void ServerNet::close_client(int client_fd) {
    std::shared_ptr<ClientConnection> conn;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        auto it = clients_.find(client_fd);
        if (it == clients_.end()) {
            return;
        }
        conn = it->second;
        clients_.erase(it);
    }

    std::lock_guard<std::mutex> lock(conn->send_mux);
    if (!conn->closed && conn->fd >= 0) {
        conn->closed = true;
        ::shutdown(conn->fd, SHUT_RDWR);
        ::close(conn->fd);
        conn->fd = -1;
    }
}

void ServerNet::shutdown() {
    stop();

    std::vector<std::shared_ptr<ClientConnection>> to_close;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        for (auto &pair : clients_) {
            to_close.push_back(pair.second);
        }
        clients_.clear();
    }

    for (auto &conn : to_close) {
        std::lock_guard<std::mutex> lock(conn->send_mux);
        if (!conn->closed && conn->fd >= 0) {
            conn->closed = true;
            ::shutdown(conn->fd, SHUT_RDWR);
            ::close(conn->fd);
            conn->fd = -1;
        }
    }

    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }

    std::vector<std::thread> remaining;
    {
        std::lock_guard<std::mutex> lock(clients_mux_);
        for (auto &pair : client_threads_) {
            if (pair.second.joinable()) {
                remaining.push_back(std::move(pair.second));
            }
        }
        client_threads_.clear();
    }
    for (auto &t : remaining) {
        if (t.get_id() != std::this_thread::get_id()) {
            t.join();
        }
    }
}
