/// @file Socket.h
/// @class Socket
/// @brief A class to implement network socket functionality.
/// @details Used to pass radar data from app to the API.
/// @author 30hours

#ifndef SOCKET_H
#define SOCKET_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <asio.hpp>

class Socket 
{
private:
    /// @brief Owned context must outlive this socket, including at program exit.
    /// Members are destroyed in reverse declaration order.
    asio::io_context io_context;

    /// @brief The ASIO endpoint.
    asio::ip::tcp::endpoint endpoint;

    /// @brief The ASIO socket.
    asio::ip::tcp::socket socket;

    /// @brief Single absolute deadline in milliseconds for connect and per-frame sends.
    int sendTimeoutMs;

    /// @brief Whether live output is isolated on a bounded async writer thread.
    bool asyncLive;

    /// @brief Diagnostic channel name for drop and reconnect reporting.
    std::string channelName_;

    /// @brief Bounded queue limits for async live mode.
    std::size_t maxQueuedFrames_;
    std::size_t maxQueuedBytes_;
    std::size_t maxPayloadBytes_;

    /// @brief Bounded queue state (async live mode only).
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::deque<std::string> queue_;
    std::size_t queuedBytes_ = 0;
    std::atomic<bool> stop_{false};
    std::thread writerThread_;

    /// @brief Drop and delivery counters.
    std::atomic<uint64_t> droppedFrames_{0};
    std::atomic<uint64_t> droppedOverwritten_{0};
    std::atomic<uint64_t> droppedWriteFailed_{0};
    std::atomic<uint64_t> droppedOversized_{0};
    std::atomic<uint64_t> sentFrames_{0};
    std::atomic<uint64_t> reconnectCount_{0};

    /// @brief Rate-limiting state for drop diagnostics.
    std::mutex logMutex_;
    std::chrono::steady_clock::time_point lastDropLog_{};
    std::string lastDropReason_;
    bool hasLoggedDrop_ = false;

    bool connectBounded(int timeoutMs, bool interruptible, asio::error_code& ecOut);
    bool sendBounded(const std::string& data, bool interruptible, asio::error_code& ecOut);
    void writerLoop();
    void logDrop(const char* reason, const std::string& detail = {});

public:
    static constexpr std::size_t kDefaultMaxQueuedFrames = 4;
    static constexpr std::size_t kDefaultMaxQueuedBytes = 16 * 1024 * 1024;
    static constexpr std::size_t kDefaultMaxPayloadBytes = 32 * 1024 * 1024;

    /// @brief Constructor for Socket.
    /// @param ip IP address of data destination.
    /// @param port Port of data destination.
    /// @param timeoutMs Bounded connect and per-frame send deadline in milliseconds.
    /// @param asyncLive Isolate live writes onto a bounded background writer thread.
    /// @param channelName Optional channel label for drop/reconnect logs.
    /// @param maxQueuedFrames Maximum pending frames buffered in async live mode.
    /// @param maxQueuedBytes Maximum pending bytes buffered in async live mode.
    Socket(const std::string& ip, uint16_t port, int timeoutMs = 10000,
           bool asyncLive = false, std::string channelName = {},
           std::size_t maxQueuedFrames = kDefaultMaxQueuedFrames,
           std::size_t maxQueuedBytes = kDefaultMaxQueuedBytes);

    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;

    /// @brief Destructor.
    /// @return Void.
    ~Socket();

    enum class EnqueueResult {
        SentOrEnqueued = 0,
        EnqueuedWithOverwrite = 1,
        DroppedOversized = 2,
        StoppedOrEmpty = 3
    };

    /// @brief Send one complete frame within a single absolute deadline.
    /// In asyncLive mode, enqueues into bounded memory without blocking or throwing.
    /// @param data String of complete data to send.
    /// @return Void.
    void sendData(const std::string& data);

    /// @brief Commit-only non-blocking enqueue for asyncLive mode without stderr logging.
    /// Safe to invoke inside a brief commit lock; call logEnqueueDrop(result) outside the lock.
    EnqueueResult enqueueAsyncCommitOnly(const std::string& data) noexcept;
    void logEnqueueDrop(EnqueueResult result);

    bool isAsyncLive() const noexcept { return asyncLive; }
    void clearQueued() noexcept;

    const std::string& channelName() const noexcept { return channelName_; }
    uint64_t droppedFrames() const noexcept { return droppedFrames_.load(std::memory_order_relaxed); }
    uint64_t droppedOverwritten() const noexcept { return droppedOverwritten_.load(std::memory_order_relaxed); }
    uint64_t droppedWriteFailed() const noexcept { return droppedWriteFailed_.load(std::memory_order_relaxed); }
    uint64_t droppedOversized() const noexcept { return droppedOversized_.load(std::memory_order_relaxed); }
    uint64_t sentFrames() const noexcept { return sentFrames_.load(std::memory_order_relaxed); }
    uint64_t reconnectCount() const noexcept { return reconnectCount_.load(std::memory_order_relaxed); }
};

#endif
