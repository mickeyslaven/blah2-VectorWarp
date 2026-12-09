// Actual Kraken socket capture with loopback Heimdall frames, not an SDR.
#include "capture/kraken/Kraken.h"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <future>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <rapidjson/document.h>
#include <rapidjson/istreamwrapper.h>
#include <thread>

namespace blah2 {
struct KrakenClipRecorderTestAccess {
  static void hold(Kraken& source, std::mutex& gate,
      std::condition_variable& changed, bool& held, bool& release) {
    std::lock_guard<std::mutex> recorderLock(source.clipRecorder->mutex);
    std::unique_lock<std::mutex> gateLock(gate);
    held = true; changed.notify_one();
    changed.wait(gateLock, [&] { return release; });
  }
};
}

namespace {
void be(std::vector<uint8_t>& out, uint32_t value) {
  for (int shift : {24, 16, 8, 0}) out.push_back((value >> shift) & 255);
}
void le_float(std::vector<uint8_t>& out, float value) {
  uint32_t bits; std::memcpy(&bits, &value, sizeof(bits));
  for (int shift : {0, 8, 16, 24}) out.push_back((bits >> shift) & 255);
}
std::vector<uint8_t> frame(unsigned channels = 5, unsigned counter = 0,
    unsigned phase = 4, float frequency = 527000000.0F, float gain = 15.0F,
    unsigned noise = 0, unsigned retuning = 0) {
  std::vector<uint8_t> out;
  for (uint32_t word : {0x4d434851u, channels, 8u, phase, noise, counter, 0u, retuning}) be(out, word);
  for (unsigned ch = 0; ch < channels; ++ch) { le_float(out, frequency); le_float(out, gain); }
  for (unsigned ch = 0; ch < channels; ++ch)
    for (unsigned sample = 0; sample < 8; ++sample) {
      out.push_back(100 + ch + sample); out.push_back(120 + ch + 2 * sample);
    }
  return out;
}
std::vector<uint8_t> timed_frame(uint64_t sequence, uint64_t epoch = 1,
    uint32_t flags = 1, uint64_t hostJitter = 0) {
  auto out = frame(); out[3] = 'T';
  std::vector<uint8_t> extension;
  for (uint32_t word : {1u, 96u, flags, 0u}) be(extension, word);
  for (uint64_t value : {epoch, sequence * 8, sequence,
      uint64_t(1000000000 + sequence * 3333), uint64_t(0),
      uint64_t(1800000000000000000ULL + sequence * 3333 + hostJitter),
      uint64_t(100), uint64_t(0), sequence, (sequence + 1) * 8}) {
    be(extension, uint32_t(value >> 32)); be(extension, uint32_t(value));
  }
  out.insert(out.begin() + 72, extension.begin(), extension.end());
  return out;
}
struct Capture {
  int listener = -1, client = -1;
  bool record = false;
  std::vector<std::unique_ptr<IqData>> storage;
  std::vector<IqData*> buffers;
  std::unique_ptr<Kraken> source;
  std::promise<std::string> finished;
  std::future<std::string> result = finished.get_future();
  std::thread worker;
  explicit Capture(const std::string& recordingPath = "/unused") {
    listener = socket(AF_INET, SOCK_STREAM, 0); assert(listener >= 0);
    sockaddr_in address{}; address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
    assert(listen(listener, 2) == 0);
    socklen_t size = sizeof(address);
    assert(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    for (unsigned ch = 0; ch < 5; ++ch) { storage.emplace_back(new IqData(128)); buffers.push_back(storage.back().get()); }
    source.reset(new Kraken("Kraken", 527000000, 2400000, recordingPath, &record,
      5, "127.0.0.1", ntohs(address.sin_port)));
    source->start();
    worker = std::thread([this] {
      try { source->process(buffers); finished.set_value("stopped"); }
      catch (const std::exception& error) { finished.set_value(error.what()); }
    });
    accept_next();
  }
  void accept_next() {
    pollfd waiting{listener, POLLIN, 0}; assert(poll(&waiting, 1, 4000) == 1);
    client = accept(listener, nullptr, nullptr); assert(client >= 0);
  }
  void send_bytes(const std::vector<uint8_t>& bytes, bool fragmented = false) {
    for (size_t offset = 0; offset < bytes.size();) {
      const auto size = fragmented ? std::min<size_t>(7, bytes.size() - offset) : bytes.size() - offset;
      const auto sent = send(client, bytes.data() + offset, size, MSG_NOSIGNAL);
      assert(sent > 0); offset += static_cast<size_t>(sent);
    }
  }
  void disconnect() { shutdown(client, SHUT_RDWR); close(client); client = -1; }
  std::string finish(bool addSentinel = true) {
    // A deliberately mismatched complete frame terminates the actual capture
    // thread after every preceding frame; buffer assertions cannot race input.
    if (addSentinel) send_bytes(frame(4));
    assert(result.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
    auto text = result.get(); worker.join();
    if (addSentinel) assert(text.find("channel count does not match") != std::string::npos);
    return text;
  }
  void length(unsigned count) { for (const auto* buffer : buffers) assert(const_cast<IqData*>(buffer)->get_length() == count); }
  void wait_sample_position(uint64_t nextSample) {
    for (unsigned attempt = 0; attempt < 400; ++attempt) {
      const auto position = source->sample_position();
      if (position.available && position.nextSample == nextSample) return;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "Kraken sample position did not advance");
  }
  void wait_recording(const std::string& previous) {
    bool resumedInput = false;
    for (unsigned attempt = 0; attempt < 400; ++attempt) {
      source->service_recording(); // Model the separate Capture control loop.
      const auto status = source->recording_status();
      if (status.active && status.file != previous && status.samples == 8) return;
      if (!resumedInput && status.resumePending && status.file != previous) {
        // The boundary-triggering block arrived before preparation. Its gap
        // stays explicit; the next actual block owns the new source position.
        send_bytes(frame(5, 0, 4, 527000000.0F, 16.0F));
        resumedInput = true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "Kraken recording did not roll to the new setting epoch");
  }
  blah2::IqClipStatus wait_clip(uint64_t revision) {
    for (unsigned attempt = 0; attempt < 400; ++attempt) {
      const auto status = source->clip_status();
      if (status.revision == revision && !status.error.empty()) return status;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    assert(false && "Kraken clip status did not advance");
    return {};
  }
  ~Capture() {
    source->stop();
    if (client >= 0) close(client);
    if (listener >= 0) close(listener);
    if (worker.joinable()) worker.join();
  }
};
}
int main() {
  // No TAI/discipline/PPS is required for operational coherent samples.
  { Capture c; c.send_bytes(timed_frame(0), true); c.send_bytes(timed_frame(1, 1, 1, 200));
    c.finish(); c.length(16); }
  // USB loss, retune acquisition epochs, protocol downgrade, and reordered
  // transfers must not join samples across the boundary, regardless of TCP jitter.
  { Capture c; c.send_bytes(timed_frame(0)); c.send_bytes(timed_frame(2)); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(timed_frame(0)); c.send_bytes(timed_frame(1, 2)); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(timed_frame(1)); c.send_bytes(timed_frame(0)); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(timed_frame(0)); c.send_bytes(frame()); c.finish(); c.length(8); }
  { Capture c; auto packet = timed_frame(0); packet[75] = 2; c.send_bytes(packet);
    assert(c.finish(false).find("Unsupported Heimdall ingestion") != std::string::npos); c.length(0); }
  { Capture c; c.send_bytes({'x', 'M', 'x'}); c.send_bytes(frame(), true); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 1)); c.send_bytes(frame(5, 1)); c.finish(); c.length(16); }
  // Clip retention never blocks ingress. A deliberately held recorder mutex
  // drops its optional copy, but coherent inference chronology remains exact;
  // the dropped clip is explicitly invalid rather than spanning a hole.
  {
    Capture c;
    c.send_bytes(timed_frame(0)); c.send_bytes(timed_frame(1));
    c.wait_sample_position(16);
    blah2::IqClipRequest request;
    request.revision = 71; request.requestedEventTimeMs = 1800000000000LL;
    request.windowStartMs = 1800000000000LL;
    request.windowEndMs = 1800000000001LL;
    c.source->request_clip(request);
    std::mutex gate; std::condition_variable changed;
    bool held = false, release = false;
    std::thread holder([&] { blah2::KrakenClipRecorderTestAccess::hold(
      *c.source, gate, changed, held, release); });
    {
      std::unique_lock<std::mutex> lock(gate);
      assert(changed.wait_for(lock, std::chrono::seconds(2), [&] { return held; }));
    }
    c.send_bytes(timed_frame(2)); c.wait_sample_position(24);
    {
      std::lock_guard<std::mutex> lock(gate);
      release = true;
    }
    changed.notify_one(); holder.join();
    c.send_bytes(timed_frame(3)); c.wait_sample_position(32);
    const auto dropped = c.wait_clip(71);
    assert(dropped.revision == 71 && dropped.file.empty() &&
      dropped.error.find("recorder copy dropped") != std::string::npos);
    c.finish(); c.length(32);
    assert(c.source->processing_epoch() == 0);
  }
  // An actual acquisition gap remains a processing reset and invalidates the
  // active clip; it cannot be mistaken for optional recorder contention.
  {
    Capture c;
    c.send_bytes(timed_frame(0)); c.send_bytes(timed_frame(1));
    c.wait_sample_position(16);
    blah2::IqClipRequest request;
    request.revision = 72; request.requestedEventTimeMs = 1800000000000LL;
    request.windowStartMs = 1800000000000LL;
    request.windowEndMs = 1800000000001LL;
    c.source->request_clip(request);
    c.send_bytes(timed_frame(3)); c.finish(); c.length(8);
    const auto gap = c.source->clip_status();
    assert(c.source->processing_epoch() == 1 && gap.revision == 72 &&
      gap.file.empty() && gap.error.find("USB sample continuity changed") != std::string::npos);
  }
  // A bounded FIFO retirement is a processing epoch boundary. The main
  // consumer can therefore discard any tail it moved before this overflow
  // instead of forming a CPI from samples on opposite sides of the gap.
  { Capture c;
    for (unsigned block = 0; block < 17; ++block) c.send_bytes(frame());
    c.finish(); c.length(128);
    assert(c.source->processing_epoch() == 1);
    for (auto* buffer : c.buffers) assert(buffer->get_dropped_samples() == 8);
  }
  // A per-channel setting change is an epoch boundary even when the Suite's
  // frequency-change counter does not advance.
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 4, 527000000.0F, 16.0F));
    c.finish(); c.length(8); }
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 4, 527000128.0F, 15.0F));
    c.finish(); c.length(8); }
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 0)); c.send_bytes(frame()); c.finish(); c.length(8); }
  // Latest Suite tags non-coherent streams even when the low calibration byte
  // happens to be CALIBRATED.  They must create a discontinuity and never be
  // appended to the coherent passive-radar buffers.
  for (unsigned nonCoherent : {0x400u, 0x800u}) {
    Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 4 | nonCoherent));
    c.send_bytes(frame()); c.finish(); c.length(8);
  }
  // Active calibration noise and an in-progress retune also delimit an input
  // epoch; following coherent payload may resume only after buffers reset.
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 4, 527000000.0F, 15.0F, 1));
    c.send_bytes(frame()); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(frame()); c.send_bytes(frame(5, 0, 4, 527000000.0F, 15.0F, 0, 1));
    c.send_bytes(frame()); c.finish(); c.length(8); }
  { Capture c; c.send_bytes(frame()); auto partial = frame(); partial.resize(83);
    c.send_bytes(partial);
    const auto dropAt = std::chrono::steady_clock::now();
    c.disconnect(); c.accept_next();
    const auto reconnectMs = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - dropAt).count();
    c.send_bytes(frame(), true); c.finish(); c.length(8);
    assert(c.source->processing_epoch() >= 1);
    std::cout << "Kraken TCP disconnect/reconnect recovery passed (reconnect_ms=" << reconnectMs << ").\n";
  }
  for (float value : {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity()}) {
    { Capture c; c.send_bytes(frame(5, 0, 4, value));
      assert(c.finish(false).find("RF frequency metadata") != std::string::npos); c.length(0); }
    { Capture c; c.send_bytes(frame(5, 0, 4, 527000000.0F, value));
      assert(c.finish(false).find("gain metadata") != std::string::npos); c.length(0); }
  }
  // Portable IQ is already DC-removed and gain-equalized. A setting change
  // closes the old file incomplete and lazily records the new epoch with the
  // new observed gain and exact source-relative starting sample.
  {
    char pattern[] = "/tmp/vectorwarp-kraken-setting-XXXXXX";
    const char* directory = mkdtemp(pattern); assert(directory);
    Capture c(directory);
    const auto oldPath = c.source->open_file();
    c.send_bytes(frame());
    for (unsigned attempt = 0; attempt < 400 &&
        c.source->recording_status().samples != 8; ++attempt)
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(c.source->recording_status().samples == 8);
    c.send_bytes(frame(5, 0, 4, 527000000.0F, 16.0F));
    c.wait_recording(oldPath);
    const auto newPath = c.source->recording_status().file;
    c.finish(); c.length(16);
    c.source->close_file();
    std::ifstream sidecar(newPath + ".provenance.json"); assert(sidecar);
    rapidjson::IStreamWrapper stream(sidecar); rapidjson::Document provenance;
    provenance.ParseStream(stream); assert(!provenance.HasParseError());
    const auto& details = provenance["receiverDetails"];
    assert(details["conditioning"]["alreadyAppliedToRecordedIq"].GetBool());
    assert(details["observedFrame"]["perChannelGainDb"][0].GetFloat() == 16.0F);
    assert(provenance["timing"]["sourceFirstSample"] == "8");
    blah2::ReplayOptions options; options.receiver = "Kraken"; options.channels = 5;
    options.sampleRate = 2400000; options.frequency = 527000000;
    bool incomplete = false;
    try { blah2::RecordingReader old(oldPath, options); }
    catch (const std::exception& error) {
      incomplete = std::string(error.what()).find("not finished cleanly") != std::string::npos;
    }
    assert(incomplete);
    blah2::RecordingReader recovered(newPath, options);
    assert(recovered.provenance().contractValid && recovered.provenance().continuous &&
      !recovered.provenance().decisionGrade);
    std::filesystem::remove(oldPath); std::filesystem::remove(oldPath + ".provenance.json");
    std::filesystem::remove(newPath); std::filesystem::remove(newPath + ".provenance.json");
    std::filesystem::remove(newPath + ".acquisition.json");
    std::filesystem::remove(directory);
  }
  std::cout << "Kraken actual socket capture: setting-boundary, fragmentation/resync, calibration/noise/retune/noncoherent loss, recording rollover/replay, partial disconnect/reconnect and nonfinite cases passed. No SDR opened.\n";
}
