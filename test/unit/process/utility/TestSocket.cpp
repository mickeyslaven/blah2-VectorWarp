#include <catch2/catch_test_macros.hpp>
#include "process/utility/Socket.h"
#include "process/utility/WriteAll.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <thread>
#include <vector>
#include <sys/socket.h>

struct PartialStream {
  std::string received;
  size_t failAfter = 100000;
  template<class Buffers>
  size_t write_some(const Buffers& buffers, asio::error_code& error) {
    if (received.size() >= failAfter) {
      error = asio::error::connection_reset;
      return 0;
    }
    const size_t count = std::min<size_t>(7, asio::buffer_size(buffers));
    std::string part(count, '\0');
    asio::buffer_copy(asio::buffer(part), buffers, count);
    received += part;
    error.clear();
    return count;
  }
};

TEST_CASE("Partial TCP writes never skip frame data", "[socket]")
{
  PartialStream stream;
  const std::string payload = "{\"frame\":\"" + std::string(10000, 'x') + "\"}\r\n";
  vectorwarp::writeAll(stream, payload);
  CHECK(stream.received == payload);
}

TEST_CASE("A broken frame connection reaches the processor error handler", "[socket]")
{
  PartialStream stream;
  stream.failAfter = 7;
  CHECK_THROWS_AS(vectorwarp::writeAll(stream, std::string(50, 'x')), asio::system_error);
  CHECK(stream.received.size() == 7);
}

TEST_CASE("Socket handles disconnected reader without SIGPIPE death", "[socket][fdir]")
{
#ifndef SO_NOSIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port = acceptor.local_endpoint().port();
  std::thread server([&] {
    asio::ip::tcp::socket peer(io);
    acceptor.accept(peer);
    asio::error_code ec;
    peer.close(ec);
  });

  Socket client("127.0.0.1", port, 500);
  server.join();

  bool threw = false;
  const std::string chunk(65536, 'a');
  for (int i = 0; i < 64 && !threw; ++i) {
    try {
      client.sendData(chunk);
    } catch (const asio::system_error&) {
      threw = true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(threw);
  // Once faulted, subsequent writes fail closed immediately instead of splicing frames.
  CHECK_THROWS_AS(client.sendData("tail"), asio::system_error);
}

TEST_CASE("Socket enforces absolute send deadline against stalled reader", "[socket][fdir]")
{
#ifndef SO_NOSIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port = acceptor.local_endpoint().port();
  std::atomic<bool> done{false};
  std::thread server([&] {
    asio::ip::tcp::socket peer(io);
    acceptor.accept(peer);
    int rcvBuf = 4096;
    ::setsockopt(peer.native_handle(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    while (!done.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    asio::error_code ec;
    peer.close(ec);
  });

  Socket client("127.0.0.1", port, 400);
  const std::string chunk(262144, 'z');
  bool timedOut = false;
  double failingCallSec = 0.0;
  for (int i = 0; i < 256 && !timedOut; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    try {
      client.sendData(chunk);
    } catch (const asio::system_error& e) {
      failingCallSec = std::chrono::duration<double>(
          std::chrono::steady_clock::now() - t0).count();
      if (e.code() == asio::error::timed_out) timedOut = true;
      else throw;
    }
  }
  done.store(true, std::memory_order_release);
  server.join();

  CHECK(timedOut);
  CHECK(failingCallSec >= 0.30);
  CHECK(failingCallSec <= 1.50);
  // Socket must be closed after partial-frame timeout to prevent JSON splicing.
  CHECK_THROWS_AS(client.sendData("after-timeout"), asio::system_error);
}

TEST_CASE("Socket enforces one absolute deadline even when a slow reader makes partial progress", "[socket][fdir]")
{
#ifndef SO_NOSIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port = acceptor.local_endpoint().port();
  std::atomic<bool> done{false};
  std::atomic<std::size_t> bytesRead{0};
  std::thread server([&] {
    asio::ip::tcp::socket peer(io);
    acceptor.accept(peer);
    int rcvBuf = 4096;
    ::setsockopt(peer.native_handle(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    // Slowly trickle 512 bytes every 25 ms (~20 KiB/s) so partial ::send() calls
    // repeatedly succeed, while never draining an 8 MiB frame within 450 ms.
    char buf[512];
    asio::error_code ec;
    while (!done.load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(25));
      const std::size_t n = peer.read_some(asio::buffer(buf), ec);
      if (ec || n == 0) break;
      bytesRead.fetch_add(n, std::memory_order_relaxed);
    }
    peer.close(ec);
  });

  Socket client("127.0.0.1", port, 450);
  const std::string hugeFrame(8 * 1024 * 1024, 's');
  const auto t0 = std::chrono::steady_clock::now();
  bool timedOut = false;
  try {
    client.sendData(hugeFrame);
  } catch (const asio::system_error& e) {
    timedOut = (e.code() == asio::error::timed_out);
  }
  const double elapsedSec = std::chrono::duration<double>(
      std::chrono::steady_clock::now() - t0).count();
  done.store(true, std::memory_order_release);
  server.join();

  CHECK(timedOut);
  CHECK(bytesRead.load() > 0);
  CHECK(elapsedSec >= 0.35);
  CHECK(elapsedSec <= 1.50);
  CHECK_THROWS_AS(client.sendData("after-slow-timeout"), asio::system_error);
}

TEST_CASE("Socket preserves high healthy loopback throughput and exact bytes", "[socket][fdir]")
{
  constexpr std::size_t kFrames = 256;
  constexpr std::size_t kFrameBytes = 131072; // 32 MiB total
  const std::size_t expectedBytes = kFrames * kFrameBytes;
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port = acceptor.local_endpoint().port();
  std::atomic<std::size_t> totalRead{0};
  std::atomic<uint64_t> checksum{0};
  std::thread server([&] {
    asio::ip::tcp::socket peer(io);
    acceptor.accept(peer);
    std::vector<char> buf(kFrameBytes);
    uint64_t sum = 0;
    std::size_t got = 0;
    asio::error_code ec;
    while (got < expectedBytes) {
      const std::size_t n = peer.read_some(asio::buffer(buf), ec);
      if (ec || n == 0) break;
      for (std::size_t i = 0; i < n; ++i) sum += static_cast<unsigned char>(buf[i]);
      got += n;
    }
    checksum.store(sum, std::memory_order_release);
    totalRead.store(got, std::memory_order_release);
  });

  Socket client("127.0.0.1", port);
  const std::string payload(kFrameBytes, 'K');
  const auto t0 = std::chrono::steady_clock::now();
  for (std::size_t i = 0; i < kFrames; ++i) client.sendData(payload);
  server.join();
  const double elapsedSec = std::chrono::duration<double>(
      std::chrono::steady_clock::now() - t0).count();
  const double mibPerSec = (double(expectedBytes) / (1024.0 * 1024.0)) / std::max(elapsedSec, 1e-6);

  REQUIRE(totalRead.load() == expectedBytes);
  REQUIRE(checksum.load() == uint64_t(expectedBytes) * static_cast<unsigned char>('K'));
  CHECK(mibPerSec >= 100.0);
}
