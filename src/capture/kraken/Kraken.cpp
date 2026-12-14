#include "Kraken.h"

#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <memory>
#include <netdb.h>
#include <optional>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace
{
class ConnectionError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};
int64_t wall_clock_nanoseconds()
{
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
}
}

Kraken::Kraken(std::string type, uint32_t fc, uint32_t fs,
  std::string path, bool *saveIq, std::size_t channelCount,
  std::string heimdallHost, uint16_t heimdallPort)
  : Source(type, fc, fs, path, saveIq, channelCount), channelCount(channelCount),
    heimdallHost(heimdallHost), heimdallPort(heimdallPort)
{
  if (channelCount == 0 || channelCount > MAX_CHANNELS)
    throw std::invalid_argument(
      "KrakenSDR requires between one and five channels (use Dragon Labs CR-8 for 8-channel capture)");
  if (fs != SUITE_SAMPLE_RATE)
    throw std::invalid_argument(
      "KrakenSDR Suite V2 requires capture.fs to be 2400000");
  clipRecorder = std::make_unique<blah2::KrakenClipRecorder>(path,
    static_cast<uint32_t>(channelCount), fs, fc);
}

Kraken::~Kraken()
{
  stop();
}

int Kraken::current_socket_fd() const noexcept
{
  std::lock_guard<std::mutex> lock(socketMutex);
  return socketFd;
}

void Kraken::close_socket(bool doShutdown) noexcept
{
  int fd = -1;
  {
    std::lock_guard<std::mutex> lock(socketMutex);
    fd = socketFd;
    socketFd = -1;
  }
  if (fd >= 0)
  {
    if (doShutdown) shutdown(fd, SHUT_RDWR);
    close(fd);
  }
}

void Kraken::request_clip(const blah2::IqClipRequest& request)
{
  clipRecorder->request(request);
}

void Kraken::set_recording_context(blah2::RecordingContext context)
{
  Source::set_recording_context(context);
  clipRecorder->set_recording_context(std::move(context));
}

blah2::IqClipStatus Kraken::clip_status() const
{
  return clipRecorder->status();
}

Kraken::SamplePosition Kraken::sample_position() const
{
  return {samplePositionAvailable.load(std::memory_order_acquire),
    sampleEpoch.load(std::memory_order_relaxed),
    nextEpochSample.load(std::memory_order_relaxed),
    sampleEpochEstimateNanoseconds.load(std::memory_order_relaxed),
    hostReceiptResidualNanoseconds.load(std::memory_order_relaxed),
    hostReceiptMaximumResidualNanoseconds.load(std::memory_order_relaxed),
    hostReceiptDriftPpm.load(std::memory_order_relaxed),
    hostReceiptAnchors.load(std::memory_order_relaxed)};
}

Source::SampleTimePosition Kraken::sample_time_position() const
{
  const auto position = sample_position();
  return {position.available, position.epoch, position.nextSample, 0, fs};
}

std::vector<double> Kraken::actual_gain_db() const
{
  std::lock_guard<std::mutex> lock(provenanceMutex);
  if(!lastHeaderAvailable)return {};
  return {lastHeader.gains.begin(),lastHeader.gains.end()};
}

std::string Kraken::recording_provenance_json() const
{
  rapidjson::Document document(rapidjson::kObjectType);
  auto& allocator=document.GetAllocator();
  document.AddMember("schema","vectorwarp-kraken-recording-details-v1",allocator);
  document.AddMember("receiver","Kraken",allocator);
  rapidjson::Value endpoint(rapidjson::kObjectType);
  endpoint.AddMember("host",rapidjson::Value(heimdallHost.c_str(),allocator),allocator);
  endpoint.AddMember("port",heimdallPort,allocator);
  endpoint.AddMember("deviceIdentityAvailable",false,allocator);
  endpoint.AddMember("deviceIdentityReason","Heimdall V2 does not expose Kraken serial identity",allocator);
  document.AddMember("heimdall",endpoint,allocator);
  rapidjson::Value observed(rapidjson::kObjectType);
  std::lock_guard<std::mutex> lock(provenanceMutex);
  observed.AddMember("available",lastHeaderAvailable,allocator);
  if(lastHeaderAvailable) {
    observed.AddMember("phaseState",lastHeader.phaseState,allocator);
    observed.AddMember("noiseSource",lastHeader.noiseSource,allocator);
    observed.AddMember("frequencyChangeCounter",lastHeader.frequencyChangeCounter,allocator);
    observed.AddMember("groupIndex",lastHeader.currentGroupIndex,allocator);
    rapidjson::Value frequencies(rapidjson::kArrayType),gains(rapidjson::kArrayType);
    for(float value:lastHeader.frequencies) frequencies.PushBack(value,allocator);
    for(float value:lastHeader.gains) gains.PushBack(value,allocator);
    observed.AddMember("perChannelFrequencyHz",frequencies,allocator);
    observed.AddMember("perChannelGainDb",gains,allocator);
    observed.AddMember("synchronized",HeimdallFrame::is_synchronized_data(lastHeader),allocator);
    rapidjson::Value timing(rapidjson::kObjectType);
    timing.AddMember("available", lastHeader.timing.available, allocator);
    timing.AddMember("hardwareUtc", false, allocator);
    timing.AddMember("decisionGrade", false, allocator);
    timing.AddMember("usbAdcLatencyKnown", false, allocator);
    if (lastHeader.timing.available) {
      const auto& t = lastHeader.timing;
      timing.AddMember("basis", "usb-callback-host-receipt", allocator);
      timing.AddMember("epoch", t.epoch, allocator);
      timing.AddMember("firstSample", t.firstSample, allocator);
      timing.AddMember("anchorSample", t.anchorSample, allocator);
      timing.AddMember("transferSequence", t.transferSequence, allocator);
      timing.AddMember("bufferSequence", t.bufferSequence, allocator);
      timing.AddMember("monotonicRawNanoseconds", t.monotonicNanoseconds, allocator);
      timing.AddMember("taiNanoseconds", t.taiNanoseconds, allocator);
      timing.AddMember("realtimeNanoseconds", t.realtimeNanoseconds, allocator);
      timing.AddMember("clockReadSpanNanoseconds", t.clockReadSpanNanoseconds, allocator);
      timing.AddMember("systemMaxErrorNanoseconds", t.systemMaxErrorNanoseconds, allocator);
      timing.AddMember("hostClockDisciplined", bool(t.flags & 4), allocator);
    }
    observed.AddMember("ingestTiming", timing, allocator);
  }
  document.AddMember("observedFrame",observed,allocator);
  rapidjson::Value conditioning(rapidjson::kObjectType);
  conditioning.AddMember("sampleFormat","normalized-complex-float32",allocator);
  conditioning.AddMember("dcRemoval","per-frame-per-channel-mean",allocator);
  conditioning.AddMember("gainEqualization","attenuate-to-minimum-reported-channel-gain",allocator);
  conditioning.AddMember("inputGainSource","heimdall-v2-per-frame-metadata",allocator);
  conditioning.AddMember("alreadyAppliedToRecordedIq",true,allocator);
  document.AddMember("conditioning",conditioning,allocator);
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer); document.Accept(writer);
  return {buffer.GetString(),buffer.GetSize()};
}

void Kraken::start()
{
  running = true;
}

void Kraken::stop()
{
  running = false;
  close_socket(true);
}

void Kraken::process(IqData *buffer1, IqData *buffer2)
{
  process(std::vector<IqData *>{buffer1, buffer2});
}

void Kraken::process(const std::vector<IqData *>& buffers)
{
  if (buffers.empty() || buffers.size() > MAX_CHANNELS ||
      buffers.size() != channelCount)
    throw std::invalid_argument("Kraken buffers must match configured channels");
  process_heimdall(buffers);
}

void Kraken::process_heimdall(const std::vector<IqData *>& buffers)
{
  unsigned retryDelaySeconds = 1;
  while (running)
  {
    const auto attemptStart = std::chrono::steady_clock::now();
    try
    {
      stream_heimdall(buffers);
      retryDelaySeconds = 1;
    }
    catch (const ConnectionError& error)
    {
      close_socket(false);
      if (!running) return;
      if (std::chrono::steady_clock::now() - attemptStart >= std::chrono::seconds(10))
        retryDelaySeconds = 1;
      recording_epoch_discontinuity("Kraken input connection was interrupted", false);
      clipRecorder->discontinuity("Kraken input connection was interrupted");
      samplePositionAvailable.store(false, std::memory_order_release);
      {
        std::lock_guard<std::mutex> lock(provenanceMutex);
        lastHeaderAvailable=false;
      }
      clear_buffers(buffers, true);
      std::cerr << "[Kraken] " << error.what()
        << "; retrying in " << retryDelaySeconds << " second(s)" << std::endl;
      for (unsigned tick = 0; tick < retryDelaySeconds * 10 && running; ++tick)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      retryDelaySeconds = std::min(retryDelaySeconds * 2u, 15u);
    }
  }
}

void Kraken::stream_heimdall(const std::vector<IqData *>& buffers)
{
  connect_heimdall();
  std::optional<uint32_t> frequencyChangeCounter;
  std::vector<float> frequencies, gains;
  std::optional<HeimdallFrame::Header> previousHeader;
  bool resetPending = false;
  while (running)
  {
    const auto headerBytes = receive_header();
    auto header = HeimdallFrame::decode_header(headerBytes);
    std::vector<uint8_t> metadata(HeimdallFrame::metadata_size(header));
    receive_exact(metadata.data(), metadata.size());
    HeimdallFrame::decode_metadata(header, metadata);
    std::vector<uint8_t> payload(HeimdallFrame::payload_size(header));
    receive_exact(payload.data(), payload.size());
    const int64_t receiptNanoseconds = wall_clock_nanoseconds();
    if (previousHeader && !HeimdallFrame::timing_contiguous(*previousHeader, header)) {
      recording_epoch_discontinuity("Kraken upstream USB sample continuity changed", false);
      clipRecorder->discontinuity("Kraken upstream USB sample continuity changed");
      samplePositionAvailable.store(false, std::memory_order_release);
      resetPending = true;
    }
    previousHeader = header;

    if (header.numChannels != buffers.size())
      throw std::runtime_error(
        "Heimdall V2 channel count does not match BLAH2 configuration");
    if (frequencyChangeCounter &&
        *frequencyChangeCounter != header.frequencyChangeCounter) {
      recording_epoch_discontinuity("Kraken input retuned during recording", false);
      clipRecorder->discontinuity("Kraken input retuned during clip recording");
      samplePositionAvailable.store(false, std::memory_order_release);
      resetPending = true;
    }
    frequencyChangeCounter = header.frequencyChangeCounter;
    if (!HeimdallFrame::is_synchronized_data(header))
    {
      recording_epoch_discontinuity("Kraken input synchronization was lost", false);
      clipRecorder->discontinuity("Kraken input synchronization was lost during clip recording");
      samplePositionAvailable.store(false, std::memory_order_release);
      resetPending = true;
      continue;
    }
    for (float frequency : header.frequencies)
      if (std::abs(static_cast<double>(frequency) - fc) > 256.0)
        throw std::runtime_error(
          "Heimdall V2 frequency does not match BLAH2 configuration");
    if (!resetPending && ((!frequencies.empty() && frequencies != header.frequencies) ||
        (!gains.empty() && gains != header.gains))) {
      recording_epoch_discontinuity(
        "Kraken input per-channel frequency or gain metadata changed", false);
      clipRecorder->discontinuity(
        "Kraken input per-channel frequency or gain metadata changed");
      samplePositionAvailable.store(false, std::memory_order_release);
      resetPending = true;
    }
    frequencies = header.frequencies;
    gains = header.gains;
    {
      std::lock_guard<std::mutex> lock(provenanceMutex);
      lastHeader=header; lastHeaderAvailable=true;
    }
    if (resetPending)
    {
      samplePositionAvailable.store(false, std::memory_order_release);
      // Clear pre-boundary samples and publish the new processing epoch while
      // holding the same channel locks used by the CPI consumer.
      clear_buffers(buffers, true);
      resetPending = false;
    }

    const auto channels = HeimdallFrame::decode_payload(header, payload);
    blah2::KrakenClipRecorder::Position position;
    const bool recorded = clipRecorder->ingest(headerBytes, std::move(metadata),
      std::move(payload), header, &position, receiptNanoseconds);
    const bool hostReceiptDiscontinuity = recorded && position.discontinuity;
    if (hostReceiptDiscontinuity) {
      // The current frame begins a new host/sample epoch. Do not combine it
      // with pre-step buffered samples in one CPI or recording interval.
      recording_epoch_discontinuity("Kraken host-receipt/sample anchor discontinuity", false);
      samplePositionAvailable.store(false, std::memory_order_release);
      clear_buffers(buffers, true);
      continue;
    }

    // Publish decoded samples only after every discontinuity check has passed.
    // A consumer can therefore never drain the rejected boundary frame before
    // clear_buffers() advances the coordinated processing epoch.
    for (auto *buffer : buffers) buffer->lock();
    if (recorded && position.available)
    {
      sampleEpoch.store(position.epoch, std::memory_order_relaxed);
      nextEpochSample.store(position.nextSample, std::memory_order_relaxed);
      sampleEpochEstimateNanoseconds.store(position.epochEstimateNanoseconds,
        std::memory_order_relaxed);
      hostReceiptResidualNanoseconds.store(position.hostReceiptResidualNanoseconds,
        std::memory_order_relaxed);
      hostReceiptMaximumResidualNanoseconds.store(
        position.hostReceiptMaximumResidualNanoseconds, std::memory_order_relaxed);
      hostReceiptDriftPpm.store(position.hostReceiptDriftPpm,
        std::memory_order_relaxed);
      hostReceiptAnchors.store(position.hostReceiptAnchors,
        std::memory_order_relaxed);
      samplePositionAvailable.store(true, std::memory_order_release);
    }
    else if (samplePositionAvailable.load(std::memory_order_acquire))
    {
      // Clip retention is optional and may briefly lose its try-lock while
      // the coherent IQ stream remains contiguous. Preserve the independent
      // inference sample chronology; the recorder accounts the same skipped
      // samples when it next acquires its lock. Real upstream gaps already
      // clear availability and advance the processing epoch above.
      const uint64_t previous = nextEpochSample.load(std::memory_order_relaxed);
      if (previous > UINT64_MAX - header.samplesPerChannel)
        throw std::overflow_error("Kraken inference sample position exhausted");
      nextEpochSample.store(previous + header.samplesPerChannel,
        std::memory_order_release);
    }
    else samplePositionAvailable.store(false, std::memory_order_release);
    const bool queueOverflow = std::any_of(buffers.begin(), buffers.end(),
      [&](IqData* buffer) {
        return channels.front().size() >
          std::size_t(buffer->get_n() - buffer->get_length());
      });
    // Consumer-owned live chunks are intentionally outside these FIFO locks.
    // Advance the coordinated epoch before an append retires producer samples
    // so the consumer discards its old tail instead of bridging the gap.
    if (queueOverflow) advance_processing_epoch();
    for (std::size_t channel = 0; channel < channels.size(); channel++)
      buffers[channel]->append_unlocked(channels[channel]);
    for (auto it = buffers.rbegin(); it != buffers.rend(); ++it)
      (*it)->unlock();

    Source::SampleTimePosition recordingStart;
    if (recorded && position.available &&
        position.nextSample >= header.samplesPerChannel)
      recordingStart = {true, position.epoch,
        position.nextSample - header.samplesPerChannel,
        position.epochEstimateNanoseconds, fs};
    record_block(channels, recordingStart);
  }
}

void Kraken::connect_heimdall()
{
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *addresses = nullptr;
  const std::string port = std::to_string(heimdallPort);
  if (getaddrinfo(heimdallHost.c_str(), port.c_str(), &hints, &addresses) != 0)
    throw ConnectionError("Unable to resolve Heimdall V2 host");
  std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(addresses, freeaddrinfo);
  for (auto *address = addresses; address; address = address->ai_next)
  {
    if (!running) throw ConnectionError("Kraken capture stopped");
    const int fd = socket(address->ai_family, address->ai_socktype,
      address->ai_protocol);
    if (fd < 0) continue;
    const int flags = fcntl(fd, F_GETFL, 0);
    bool connected = false;
    if (flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0)
    {
      if (connect(fd, address->ai_addr, address->ai_addrlen) == 0)
        connected = true;
      else if (errno == EINPROGRESS)
      {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (running && std::chrono::steady_clock::now() < deadline)
        {
          pollfd pfd{fd, POLLOUT, 0};
          const int ready = poll(&pfd, 1, 100);
          if (ready > 0)
          {
            int err = 0; socklen_t len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0)
              connected = true;
            break;
          }
          if (ready < 0 && errno != EINTR) break;
        }
      }
      if (connected) fcntl(fd, F_SETFL, flags);
    }
    else if (connect(fd, address->ai_addr, address->ai_addrlen) == 0)
      connected = true;
    if (connected)
    {
      timeval rcvTimeout{};
      rcvTimeout.tv_sec = 15;
      rcvTimeout.tv_usec = 0;
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));
      int keepAlive = 1;
      setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keepAlive, sizeof(keepAlive));
      {
        std::lock_guard<std::mutex> lock(socketMutex);
        if (!running)
        {
          close(fd);
          throw ConnectionError("Kraken capture stopped");
        }
        if (socketFd >= 0) close(socketFd);
        socketFd = fd;
      }
      std::cout << "[Kraken] Connected to KrakenSDR Suite V2 Heimdall at "
        << heimdallHost << ":" << heimdallPort << std::endl;
      return;
    }
    close(fd);
  }
  throw ConnectionError("Unable to connect to Heimdall V2");
}

void Kraken::receive_exact(void *data, std::size_t length)
{
  auto *bytes = static_cast<uint8_t *>(data);
  std::size_t received = 0;
  while (received < length)
  {
    const int fd = current_socket_fd();
    if (fd < 0) throw ConnectionError("Heimdall V2 socket closed");
    const ssize_t count = recv(fd, bytes + received, length - received, 0);
    if (count == 0) throw ConnectionError("Heimdall V2 closed connection");
    if (count < 0)
    {
      if (errno == EINTR) continue;
      throw ConnectionError(std::strerror(errno));
    }
    received += static_cast<std::size_t>(count);
  }
}

std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> Kraken::receive_header()
{
  constexpr std::array<uint8_t, 4> magic{'M', 'C', 'H', 'Q'};
  std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> header{};
  std::size_t matched = 0;
  while (matched < magic.size())
  {
    uint8_t byte;
    receive_exact(&byte, 1);
    if (byte == magic[matched] || (matched == 3 && byte == 'T'))
      header[matched++] = byte;
    else
      matched = byte == magic[0] ? 1 : 0;
  }
  receive_exact(header.data() + magic.size(), header.size() - magic.size());
  return header;
}

void Kraken::clear_buffers(const std::vector<IqData *>& buffers,
  bool advanceProcessingEpoch)
{
  for (auto *buffer : buffers) buffer->lock();
  for (auto *buffer : buffers) buffer->clear();
  if (advanceProcessingEpoch) advance_processing_epoch();
  for (auto it = buffers.rbegin(); it != buffers.rend(); ++it)
    (*it)->unlock();
}
