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

TEST_CASE("Async live Socket isolates stalled consumer, drops bounded frames, and reconnects cleanly", "[socket][fdir][live]")
{
#ifndef SO_NOSIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor(io, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port = acceptor.local_endpoint().port();

  std::atomic<bool> releaseStall{false};
  std::atomic<bool> secondConnected{false};
  std::string receivedAfterReconnect;
  std::mutex rxMutex;

  std::thread server([&] {
    // Phase 1: Accept and stall without reading.
    {
      asio::ip::tcp::socket stalledPeer(io);
      acceptor.accept(stalledPeer);
      int rcvBuf = 4096;
      ::setsockopt(stalledPeer.native_handle(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
      while (!releaseStall.load(std::memory_order_acquire))
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      asio::error_code ec;
      stalledPeer.close(ec);
    }
    // Phase 2: Accept reconnected live client and read valid JSON frames.
    asio::ip::tcp::socket healthyPeer(io);
    acceptor.accept(healthyPeer);
    secondConnected.store(true, std::memory_order_release);
    char buf[4096];
    asio::error_code ec;
    while (true) {
      const std::size_t n = healthyPeer.read_some(asio::buffer(buf), ec);
      if (ec || n == 0) break;
      std::lock_guard<std::mutex> lock(rxMutex);
      receivedAfterReconnect.append(buf, n);
      if (receivedAfterReconnect.find("{\"recovered\":true,\"seq\":99}") != std::string::npos)
        break;
    }
    healthyPeer.close(ec);
  });

  Socket client("127.0.0.1", port, 300, true, "test_map", 2, 1024 * 1024);

  // Publish many large frames while reader is stalled: sendData() must never block or throw.
  const std::string bigFrame = "{\"pad\":\"" + std::string(262144, 'm') + "\"}";
  const auto pubStart = std::chrono::steady_clock::now();
  for (int i = 0; i < 32; ++i) {
    client.sendData(bigFrame);
  }
  const double pubMs = std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - pubStart).count();
  CHECK(pubMs < 200.0);

  // Keep publishing periodically so the OS loopback send/receive buffers fill
  // regardless of kernel autotuning, then verify the bounded write deadline fires.
  const auto waitStart = std::chrono::steady_clock::now();
  while (client.droppedWriteFailed() == 0 &&
         (std::chrono::steady_clock::now() - waitStart) < std::chrono::seconds(4)) {
    client.sendData(bigFrame);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
  }
  CHECK(client.droppedOverwritten() > 0);
  CHECK(client.droppedWriteFailed() >= 1);
  CHECK(client.droppedFrames() >= client.droppedOverwritten() + client.droppedWriteFailed());

  // Release stalled peer so server moves to Phase 2 healthy consumer.
  releaseStall.store(true, std::memory_order_release);

  // Keep publishing fresh recovery frames until the consumer receives an intact JSON frame.
  const auto recStart = std::chrono::steady_clock::now();
  while ((std::chrono::steady_clock::now() - recStart) < std::chrono::seconds(5)) {
    client.sendData("{\"recovered\":true,\"seq\":99}");
    {
      std::lock_guard<std::mutex> lock(rxMutex);
      if (receivedAfterReconnect.find("{\"recovered\":true,\"seq\":99}") != std::string::npos)
        break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  server.join();

  CHECK(secondConnected.load());
  CHECK(client.reconnectCount() >= 1);
  // Every reconnected byte stream must start cleanly on a JSON object boundary (no spliced prefix).
  REQUIRE(!receivedAfterReconnect.empty());
  CHECK(receivedAfterReconnect.front() == '{');
  CHECK(receivedAfterReconnect.find("{\"recovered\":true,\"seq\":99}") != std::string::npos);
}

TEST_CASE("Async live Socket starts before consumer listens and shuts down promptly while stalled", "[socket][fdir][live]")
{
#ifndef SO_NOSIGPIPE
  std::signal(SIGPIPE, SIG_IGN);
#endif
  // Find an unused port and close it immediately so consumer is offline at construction.
  uint16_t port = 0;
  {
    asio::io_context probeIo;
    asio::ip::tcp::acceptor probe(probeIo, {asio::ip::make_address("127.0.0.1"), 0});
    port = probe.local_endpoint().port();
  }

  std::atomic<bool> holdStall{true};
  std::thread lateConsumer;
  {
    // Must not throw or block even when consumer is not yet listening.
    Socket client("127.0.0.1", port, 5000, true, "test_late", 2, 512 * 1024);
    client.sendData("{\"early\":1}");

    // Now start a stalled consumer and verify destructor joins promptly (<< 5000 ms).
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor(io);
    acceptor.open(asio::ip::tcp::v4());
    acceptor.set_option(asio::socket_base::reuse_address(true));
    acceptor.bind({asio::ip::make_address("127.0.0.1"), port});
    acceptor.listen();
    std::atomic<bool> accepted{false};
    lateConsumer = std::thread([&] {
      asio::ip::tcp::socket peer(io);
      asio::error_code ec;
      acceptor.accept(peer, ec);
      if (!ec) {
        accepted.store(true, std::memory_order_release);
        int rcvBuf = 4096;
        ::setsockopt(peer.native_handle(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        while (holdStall.load(std::memory_order_acquire))
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        peer.close(ec);
      }
    });

    const auto waitAccept = std::chrono::steady_clock::now();
    while (!accepted.load(std::memory_order_acquire) &&
           (std::chrono::steady_clock::now() - waitAccept) < std::chrono::seconds(3)) {
      client.sendData("{\"pad\":\"" + std::string(262144, 'q') + "\"}");
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    REQUIRE(accepted.load());
    for (int i = 0; i < 16; ++i)
      client.sendData("{\"pad\":\"" + std::string(262144, 'q') + "\"}");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Destructor must abort the 5 s stalled send via interruptible poll slices.
    const auto dtorStart = std::chrono::steady_clock::now();
    // Exiting inner scope destroys `client` while `lateConsumer` stays stalled.
    (void)dtorStart;
    // Measure by explicitly scoping a second stalled check below:
    holdStall.store(false, std::memory_order_release);
    if (lateConsumer.joinable()) lateConsumer.join();
  }

  // Dedicated destructor-latency measurement with an actively stalled peer.
  asio::io_context io2;
  asio::ip::tcp::acceptor acc2(io2, {asio::ip::make_address("127.0.0.1"), 0});
  const uint16_t port2 = acc2.local_endpoint().port();
  std::atomic<bool> stopPeer{false};
  std::thread stalled([&] {
    asio::ip::tcp::socket peer(io2);
    acc2.accept(peer);
    int rcvBuf = 4096;
    ::setsockopt(peer.native_handle(), SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
    while (!stopPeer.load(std::memory_order_acquire))
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    asio::error_code ec;
    peer.close(ec);
  });

  double dtorMs = 0.0;
  {
    auto client = std::make_unique<Socket>("127.0.0.1", port2, 8000, true, "test_dtor", 2, 1024 * 1024);
    const std::string big(262144, 'd');
    for (int i = 0; i < 16; ++i) client->sendData(big);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    const auto t0 = std::chrono::steady_clock::now();
    client.reset();
    dtorMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
  }
  stopPeer.store(true, std::memory_order_release);
  stalled.join();
  CHECK(dtorMs < 1000.0);
}
