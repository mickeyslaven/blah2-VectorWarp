#include "Socket.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <limits>
#include <poll.h>
#include <sys/socket.h>

namespace {

int querySocketError(int fd, int fallbackErrno) {
    int soErr = 0;
    socklen_t len = sizeof(soErr);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len) == 0 && soErr != 0)
        return soErr;
    return fallbackErrno;
}

int remainingPollMs(std::chrono::steady_clock::time_point deadline) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return 0;
    const auto remainingUs = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
    const long long remainingMs = (remainingUs + 999) / 1000;
    return static_cast<int>(std::clamp<long long>(remainingMs, 1, std::numeric_limits<int>::max()));
}

void closeQuietly(asio::ip::tcp::socket& socket) {
    asio::error_code ignored;
    if (socket.is_open()) socket.close(ignored);
}

[[noreturn]] void failAndClose(asio::ip::tcp::socket& socket, const asio::error_code& ec) {
    closeQuietly(socket);
    throw asio::system_error(ec);
}

} // namespace

Socket::Socket(const std::string& ip, uint16_t port, int timeoutMs)
    : endpoint(asio::ip::make_address(ip), port),
      socket(io_context),
      sendTimeoutMs(std::max(1, timeoutMs)) {
    try {
        socket.open(endpoint.protocol());
        const int fd = socket.native_handle();
#ifdef SO_NOSIGPIPE
        int noSigPipe = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
        socket.non_blocking(true);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(sendTimeoutMs);
        asio::error_code ec;
        socket.connect(endpoint, ec);
        if (ec == asio::error::in_progress || ec == asio::error::would_block) {
            while (true) {
                const int pollMs = remainingPollMs(deadline);
                if (pollMs <= 0)
                    failAndClose(socket, asio::error::timed_out);
                pollfd pfd{};
                pfd.fd = fd;
                pfd.events = POLLOUT;
                const int rc = ::poll(&pfd, 1, pollMs);
                if (rc == 0)
                    failAndClose(socket, asio::error::timed_out);
                if (rc < 0) {
                    if (errno == EINTR) continue;
                    failAndClose(socket, asio::error_code(errno, asio::error::get_system_category()));
                }
                const int err = querySocketError(fd, (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ? ECONNREFUSED : 0);
                if (err != 0)
                    failAndClose(socket, asio::error_code(err, asio::error::get_system_category()));
                break;
            }
        } else if (ec) {
            failAndClose(socket, ec);
        }
    } catch (const std::exception& e) {
        closeQuietly(socket);
        std::cerr << "Error connecting to endpoint: " << e.what() << std::endl;
        throw;
    }
}

Socket::~Socket() = default;

void Socket::sendData(const std::string& data) {
    if (!socket.is_open())
        throw asio::system_error(asio::error::broken_pipe);
    if (data.empty())
        return;

    const int fd = socket.native_handle();
    const char* ptr = data.data();
    std::size_t remaining = data.size();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(sendTimeoutMs);
#ifdef MSG_NOSIGNAL
    constexpr int kFlags = MSG_NOSIGNAL;
#else
    constexpr int kFlags = 0;
#endif

    while (remaining > 0) {
        if (std::chrono::steady_clock::now() >= deadline)
            failAndClose(socket, asio::error::timed_out);

        const ssize_t sent = ::send(fd, ptr, remaining, kFlags);
        if (sent > 0) {
            ptr += sent;
            remaining -= static_cast<std::size_t>(sent);
            if (remaining > 0 && std::chrono::steady_clock::now() >= deadline)
                failAndClose(socket, asio::error::timed_out);
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int pollMs = remainingPollMs(deadline);
            if (pollMs <= 0)
                failAndClose(socket, asio::error::timed_out);
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int rc = ::poll(&pfd, 1, pollMs);
            if (rc == 0)
                failAndClose(socket, asio::error::timed_out);
            if (rc < 0) {
                if (errno == EINTR) continue;
                failAndClose(socket, asio::error_code(errno, asio::error::get_system_category()));
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                const int err = querySocketError(fd, EPIPE);
                failAndClose(socket, asio::error_code(err, asio::error::get_system_category()));
            }
            continue;
        }
        const int err = (sent == 0) ? EPIPE : errno;
        failAndClose(socket, asio::error_code(err, asio::error::get_system_category()));
    }
}
