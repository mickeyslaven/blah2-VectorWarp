#include "Socket.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <limits>
#include <poll.h>
#include <sys/socket.h>

namespace {

constexpr int kInterruptiblePollSliceMs = 200;
constexpr int kInitialReconnectBackoffMs = 200;
constexpr int kMaxReconnectBackoffMs = 1000;
constexpr int kMaxReconnectConnectTimeoutMs = 5000;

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

std::mutex& sharedSocketCerrMutex() {
    static std::mutex mutex;
    return mutex;
}

} // namespace

Socket::Socket(const std::string& ip, uint16_t port, int timeoutMs,
               bool asyncLiveMode, std::string channelName,
               std::size_t maxQueuedFrames, std::size_t maxQueuedBytes)
    : endpoint(asio::ip::make_address(ip), port),
      socket(io_context),
      sendTimeoutMs(std::max(1, timeoutMs)),
      asyncLive(asyncLiveMode),
      channelName_(channelName.empty() ? (ip + ":" + std::to_string(port)) : std::move(channelName)),
      maxQueuedFrames_(std::max<std::size_t>(1, maxQueuedFrames)),
      maxQueuedBytes_(std::max<std::size_t>(64 * 1024, maxQueuedBytes)),
      maxPayloadBytes_(std::max<std::size_t>(kDefaultMaxPayloadBytes, maxQueuedBytes_)) {
    if (asyncLive) {
        writerThread_ = std::thread([this] { writerLoop(); });
        return;
    }

    asio::error_code ec;
    if (!connectBounded(sendTimeoutMs, false, ec)) {
        closeQuietly(socket);
        const asio::system_error err(ec ? ec : asio::error::connection_refused);
        std::cerr << "Error connecting to endpoint: " << err.what() << std::endl;
        throw err;
    }
}

Socket::~Socket() {
    if (asyncLive) {
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            stop_.store(true, std::memory_order_release);
        }
        queueCv_.notify_all();
        if (writerThread_.joinable())
            writerThread_.join();
    }
    closeQuietly(socket);
}

bool Socket::connectBounded(int timeoutMs, bool interruptible, asio::error_code& ecOut) {
    ecOut.clear();
    closeQuietly(socket);

    asio::error_code ec;
    socket.open(endpoint.protocol(), ec);
    if (ec) {
        ecOut = ec;
        closeQuietly(socket);
        return false;
    }

    const int fd = socket.native_handle();
#ifdef SO_NOSIGPIPE
    int noSigPipe = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &noSigPipe, sizeof(noSigPipe));
#endif
    socket.non_blocking(true, ec);
    if (ec) {
        ecOut = ec;
        closeQuietly(socket);
        return false;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(1, timeoutMs));
    socket.connect(endpoint, ec);
    if (!ec) return true;

    if (ec != asio::error::in_progress && ec != asio::error::would_block) {
        ecOut = ec;
        closeQuietly(socket);
        return false;
    }

    while (true) {
        if (interruptible && stop_.load(std::memory_order_acquire)) {
            ecOut = asio::error::operation_aborted;
            closeQuietly(socket);
            return false;
        }
        const int remMs = remainingPollMs(deadline);
        if (remMs <= 0) {
            ecOut = asio::error::timed_out;
            closeQuietly(socket);
            return false;
        }
        const int pollMs = interruptible ? std::min(remMs, kInterruptiblePollSliceMs) : remMs;
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        const int rc = ::poll(&pfd, 1, pollMs);
        if (rc == 0) {
            if (std::chrono::steady_clock::now() >= deadline) {
                ecOut = asio::error::timed_out;
                closeQuietly(socket);
                return false;
            }
            continue;
        }
        if (rc < 0) {
            if (errno == EINTR) continue;
            ecOut = asio::error_code(errno, asio::error::get_system_category());
            closeQuietly(socket);
            return false;
        }
        const int err = querySocketError(fd, (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) ? ECONNREFUSED : 0);
        if (err != 0) {
            ecOut = asio::error_code(err, asio::error::get_system_category());
            closeQuietly(socket);
            return false;
        }
        return true;
    }
}

bool Socket::sendBounded(const std::string& data, bool interruptible, asio::error_code& ecOut) {
    ecOut.clear();
    if (!socket.is_open()) {
        ecOut = asio::error::broken_pipe;
        return false;
    }
    if (data.empty())
        return true;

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
        if (interruptible && stop_.load(std::memory_order_acquire)) {
            ecOut = asio::error::operation_aborted;
            closeQuietly(socket);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ecOut = asio::error::timed_out;
            closeQuietly(socket);
            return false;
        }

        const ssize_t sent = ::send(fd, ptr, remaining, kFlags);
        if (sent > 0) {
            ptr += sent;
            remaining -= static_cast<std::size_t>(sent);
            if (remaining > 0 && std::chrono::steady_clock::now() >= deadline) {
                ecOut = asio::error::timed_out;
                closeQuietly(socket);
                return false;
            }
            continue;
        }
        if (sent < 0 && errno == EINTR)
            continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const int remMs = remainingPollMs(deadline);
            if (remMs <= 0) {
                ecOut = asio::error::timed_out;
                closeQuietly(socket);
                return false;
            }
            const int pollMs = interruptible ? std::min(remMs, kInterruptiblePollSliceMs) : remMs;
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            const int rc = ::poll(&pfd, 1, pollMs);
            if (rc == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    ecOut = asio::error::timed_out;
                    closeQuietly(socket);
                    return false;
                }
                continue;
            }
            if (rc < 0) {
                if (errno == EINTR) continue;
                ecOut = asio::error_code(errno, asio::error::get_system_category());
                closeQuietly(socket);
                return false;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                const int err = querySocketError(fd, EPIPE);
                ecOut = asio::error_code(err, asio::error::get_system_category());
                closeQuietly(socket);
                return false;
            }
            continue;
        }
        const int err = (sent == 0) ? EPIPE : errno;
        ecOut = asio::error_code(err, asio::error::get_system_category());
        closeQuietly(socket);
        return false;
    }

    sentFrames_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void Socket::logDrop(const char* reason, const std::string& detail) {
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        if (hasLoggedDrop_ && lastDropReason_ == reason &&
            (now - lastDropLog_) < std::chrono::seconds(5))
            return;
        hasLoggedDrop_ = true;
        lastDropReason_ = reason;
        lastDropLog_ = now;
    }
    std::lock_guard<std::mutex> cerrLock(sharedSocketCerrMutex());
    std::cerr << "LIVE_OUTPUT_DROP channel=" << channelName_
              << " reason=" << reason
              << " dropped=" << droppedFrames_.load(std::memory_order_relaxed)
              << " overwritten=" << droppedOverwritten_.load(std::memory_order_relaxed)
              << " write_failed=" << droppedWriteFailed_.load(std::memory_order_relaxed)
              << " oversized=" << droppedOversized_.load(std::memory_order_relaxed);
    if (!detail.empty())
        std::cerr << " detail=\"" << detail << "\"";
    std::cerr << std::endl;
}

void Socket::writerLoop() {
    bool everConnected = false;
    bool hadFailure = false;
    int backoffMs = kInitialReconnectBackoffMs;
    auto nextReconnectAt = std::chrono::steady_clock::time_point{};

    // Attempt eager initial connect so healthy live startup has zero first-frame lag.
    if (!stop_.load(std::memory_order_acquire)) {
        asio::error_code ec;
        if (connectBounded(std::min(sendTimeoutMs, kMaxReconnectConnectTimeoutMs), true, ec)) {
            everConnected = true;
        } else if (!stop_.load(std::memory_order_acquire)) {
            hadFailure = true;
            nextReconnectAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoffMs);
            backoffMs = std::min(backoffMs * 2, kMaxReconnectBackoffMs);
        }
    }

    while (!stop_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [this] {
                return stop_.load(std::memory_order_acquire) || !queue_.empty();
            });
            if (stop_.load(std::memory_order_acquire))
                break;
        }

        if (!socket.is_open()) {
            const auto now = std::chrono::steady_clock::now();
            if (now < nextReconnectAt) {
                std::unique_lock<std::mutex> lock(queueMutex_);
                queueCv_.wait_until(lock, nextReconnectAt, [this] {
                    return stop_.load(std::memory_order_acquire);
                });
                if (stop_.load(std::memory_order_acquire))
                    break;
            }

            asio::error_code ec;
            const int connectMs = std::min(sendTimeoutMs, kMaxReconnectConnectTimeoutMs);
            if (!connectBounded(connectMs, true, ec)) {
                if (stop_.load(std::memory_order_acquire))
                    break;
                hadFailure = true;
                nextReconnectAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoffMs);
                backoffMs = std::min(backoffMs * 2, kMaxReconnectBackoffMs);
                logDrop("connect_failed", ec.message());
                continue;
            }

            backoffMs = kInitialReconnectBackoffMs;
            if (everConnected || hadFailure) {
                const uint64_t reconnects = reconnectCount_.fetch_add(1, std::memory_order_relaxed) + 1;
                std::lock_guard<std::mutex> cerrLock(sharedSocketCerrMutex());
                std::cerr << "LIVE_OUTPUT_CONNECTED channel=" << channelName_
                          << " reconnects=" << reconnects
                          << " dropped=" << droppedFrames_.load(std::memory_order_relaxed)
                          << std::endl;
            }
            everConnected = true;
            hadFailure = false;
        }

        std::string frame;
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            if (queue_.empty())
                continue;
            frame = std::move(queue_.front());
            queuedBytes_ -= frame.size();
            queue_.pop_front();
        }

        asio::error_code ec;
        if (!sendBounded(frame, true, ec)) {
            if (stop_.load(std::memory_order_acquire))
                break;
            hadFailure = true;
            droppedWriteFailed_.fetch_add(1, std::memory_order_relaxed);
            droppedFrames_.fetch_add(1, std::memory_order_relaxed);
            nextReconnectAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(backoffMs);
            backoffMs = std::min(backoffMs * 2, kMaxReconnectBackoffMs);
            const char* reason = (ec == asio::error::timed_out) ? "timed_out" : "write_error";
            logDrop(reason, ec.message());
            continue;
        }
        backoffMs = kInitialReconnectBackoffMs;
    }

    closeQuietly(socket);
}

Socket::EnqueueResult Socket::enqueueAsyncCommitOnly(const std::string& data) noexcept {
    if (!asyncLive || data.empty())
        return EnqueueResult::StoppedOrEmpty;
    if (data.size() > maxPayloadBytes_) {
        droppedOversized_.fetch_add(1, std::memory_order_relaxed);
        droppedFrames_.fetch_add(1, std::memory_order_relaxed);
        return EnqueueResult::DroppedOversized;
    }

    bool evicted = false;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (stop_.load(std::memory_order_acquire))
            return EnqueueResult::StoppedOrEmpty;
        while (!queue_.empty() &&
               (queue_.size() >= maxQueuedFrames_ || (queuedBytes_ + data.size()) > maxQueuedBytes_)) {
            queuedBytes_ -= queue_.front().size();
            queue_.pop_front();
            droppedOverwritten_.fetch_add(1, std::memory_order_relaxed);
            droppedFrames_.fetch_add(1, std::memory_order_relaxed);
            evicted = true;
        }
        queuedBytes_ += data.size();
        try {
            queue_.push_back(data);
        } catch (...) {
            queuedBytes_ -= data.size();
            droppedFrames_.fetch_add(1, std::memory_order_relaxed);
            return EnqueueResult::StoppedOrEmpty;
        }
    }
    queueCv_.notify_one();
    return evicted ? EnqueueResult::EnqueuedWithOverwrite : EnqueueResult::SentOrEnqueued;
}

void Socket::logEnqueueDrop(EnqueueResult result) {
    if (result == EnqueueResult::DroppedOversized)
        logDrop("oversized", "payload exceeds bounded live output limit");
    else if (result == EnqueueResult::EnqueuedWithOverwrite)
        logDrop("backpressure_overwrite");
}

void Socket::sendData(const std::string& data) {
    if (!asyncLive) {
        asio::error_code ec;
        if (!sendBounded(data, false, ec))
            throw asio::system_error(ec ? ec : asio::error::broken_pipe);
        return;
    }

    const auto result = enqueueAsyncCommitOnly(data);
    logEnqueueDrop(result);
}

void Socket::clearQueued() noexcept {
    if (!asyncLive)
        return;
    std::lock_guard<std::mutex> lock(queueMutex_);
    queue_.clear();
    queuedBytes_ = 0;
}
