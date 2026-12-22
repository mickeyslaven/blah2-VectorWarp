#include "HackRf.h"

#include <array>
#include <chrono>
#include <complex>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <unordered_set>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

// constructor
static std::string asciiLower(std::string value)
{
  for (char& ch : value)
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
  return value;
}

HackRf::HackRf(std::string _type, uint32_t _fc, uint32_t _fs, 
  std::string _path, bool *_saveIq, std::vector<std::string> _serial,
  std::vector<uint32_t> _gainLna, std::vector<uint32_t> _gainVga, 
  std::vector<bool> _ampEnable)
    : Source(_type, _fc, _fs, _path, _saveIq)
{
  serial = _serial;
  for (auto& s : serial) s = asciiLower(s);
  ampEnable = _ampEnable;
  if (serial.size() != 2 || _gainLna.size() != 2 || _gainVga.size() != 2 ||
      ampEnable.size() != 2 || serial[0].empty() || serial[1].empty() || serial[0] == serial[1])
    throw std::invalid_argument("[HackRF] Two distinct serials and two gain/amplifier values are required.");

  // validate LNA gain
  std::unordered_set<uint32_t> validLna;
  for (uint32_t gain = 0; gain <= 40; gain += 8) {
    validLna.insert(gain);
  }
  for (uint32_t gain : _gainLna) {
    if (validLna.find(gain) == validLna.end()) {
      throw std::invalid_argument("Invalid LNA gain value");
    }
  }
  gainLna = _gainLna;

  // validate VGA gain
  std::unordered_set<uint32_t> validVga;
  for (uint32_t gain = 0; gain <= 62; gain += 2) {
    validVga.insert(gain);
  }
  for (uint32_t gain : _gainVga) {
    if (validVga.find(gain) == validVga.end()) {
      throw std::invalid_argument("Invalid VGA gain value");
    }
  }
  gainVga = _gainVga;
}

void HackRf::check_status(int status, std::string message)
{
  if (status != HACKRF_SUCCESS)
  {
    throw std::runtime_error("[HackRF] " + message + " (status=" + std::to_string(status) + ")");
  }
}

void HackRf::start()
{
  try {
  std::lock_guard<std::mutex> deviceLock(deviceMutex);
  {
    std::lock_guard<std::mutex> lock(pairingMutex);
    if (stopRequested) return;
  }
  startupAccepted = false;
  resolvedSerial = {};
  // global hackrf config
  int status;
  status = hackrf_init();
  check_status(status, "Failed to initialise HackRF");
  apiStarted = true;
  std::unique_ptr<hackrf_device_list_t, decltype(&hackrf_device_list_free)>
    list(hackrf_device_list(), hackrf_device_list_free);
  if (!list || list->devicecount < 2 || !list->serial_numbers)
    throw std::runtime_error("[HackRF] Failed to find 2 HackRF devices with readable serials.");

  // libhackrf_open_by_serial accepts a suffix and chooses the first match.
  // Resolve each configured suffix uniquely against one enumeration snapshot,
  // then open its exact list index so USB enumeration order cannot swap roles.
  std::array<int, 2> selected{{-1, -1}};
  for (unsigned role = 0; role < 2; ++role) {
    unsigned matches = 0;
    for (int index = 0; index < list->devicecount; ++index) {
      if (!list->serial_numbers[index]) continue;
      const std::string found = asciiLower(std::string(list->serial_numbers[index]));
      if (found.size() >= serial[role].size() &&
          found.compare(found.size() - serial[role].size(),
            serial[role].size(), serial[role]) == 0) {
        selected[role] = index;
        ++matches;
      }
    }
    const char* name = role == 0 ? "reference" : "surveillance";
    if (matches == 0)
      throw std::runtime_error(std::string("[HackRF] Configured ") + name +
        " serial matches no connected HackRF.");
    if (matches != 1)
      throw std::runtime_error(std::string("[HackRF] Configured ") + name +
        " serial matches multiple HackRF devices; use a longer serial.");
  }
  if (selected[0] == selected[1])
    throw std::runtime_error("[HackRF] Reference and surveillance serials select the same device.");
  for(unsigned role=0;role<2;++role)
    resolvedSerial[role]=list->serial_numbers[selected[role]];

  // surveillance config
  status = hackrf_device_list_open(list.get(), selected[1], &dev[1]);
  check_status(status, "Failed to open device.");
  status = hackrf_set_freq(dev[1], fc);
  check_status(status, "Failed to set frequency.");
  status = hackrf_set_sample_rate(dev[1], fs);
  check_status(status, "Failed to set sample rate.");
  status = hackrf_set_amp_enable(dev[1], ampEnable[1] ? 1 : 0);
  check_status(status, "Failed to set AMP status.");
  status = hackrf_set_lna_gain(dev[1], gainLna[1]);
  check_status(status, "Failed to set LNA gain.");
  status = hackrf_set_vga_gain(dev[1], gainVga[1]);
  check_status(status, "Failed to set VGA gain.");
  status = hackrf_set_hw_sync_mode(dev[1], 1);
  check_status(status, "Failed to enable hardware synchronising.");
  status = hackrf_set_clkout_enable(dev[1], 1); 
  check_status(status, "Failed to set CLKOUT on survillance device");


  // reference config
  status = hackrf_device_list_open(list.get(), selected[0], &dev[0]);
  check_status(status, "Failed to open device.");
  status = hackrf_set_freq(dev[0], fc);
  check_status(status, "Failed to set frequency.");
  status = hackrf_set_sample_rate(dev[0], fs);
  check_status(status, "Failed to set sample rate.");
  status = hackrf_set_amp_enable(dev[0], ampEnable[0] ? 1 : 0);
  check_status(status, "Failed to set AMP status.");
  status = hackrf_set_lna_gain(dev[0], gainLna[0]);
  check_status(status, "Failed to set LNA gain.");
  status = hackrf_set_vga_gain(dev[0], gainVga[0]);
  check_status(status, "Failed to set VGA gain.");
  // Explicitly clear trigger/clock-output state on the reference radio so
  // swapping reference and surveillance serials without a power cycle never
  // deadlocks hardware sync or creates CLKOUT contention.
  status = hackrf_set_hw_sync_mode(dev[0], 0);
  check_status(status, "Failed to clear hardware synchronising on reference device.");
  status = hackrf_set_clkout_enable(dev[0], 0);
  check_status(status, "Failed to disable CLKOUT on reference device.");
  startupAccepted = true;
  } catch (...) {
    stop();
    throw;
  }
}

void HackRf::stop()
{
  {
    std::lock_guard<std::mutex> lock(pairingMutex);
    stopRequested = true;
    pairing.accepting = false;
    pairing.monitoring = false;
  }
  processCv.notify_all();
  std::lock_guard<std::mutex> deviceLock(deviceMutex);
  for (auto& device : dev) if (device) {
    hackrf_stop_rx(device); hackrf_close(device); device = nullptr;
  }
  if (apiStarted) { hackrf_exit(); apiStarted = false; }
}

void HackRf::process(IqData *buffer1, IqData *buffer2)
{
  try {
    if (!buffer1 || !buffer2 || buffer1 == buffer2)
      throw std::invalid_argument("[HackRF] Two distinct IQ queues are required.");
    int status;
    channels[0] = {this, buffer1, 0};
    channels[1] = {this, buffer2, 1};
    reset_pairing(buffer1, buffer2);
    {
      std::lock_guard<std::mutex> lock(pairingMutex);
      if (stopRequested) return;
      terminalError.clear();
    }
    {
      std::lock_guard<std::mutex> deviceLock(deviceMutex);
      {
        std::lock_guard<std::mutex> lock(pairingMutex);
        if (stopRequested) return;
      }
      if (!dev[0] || !dev[1])
        throw std::runtime_error("[HackRF] Devices are not open.");
      const int64_t startSteadyNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
      lastCallbackSteadyNs[0].store(startSteadyNs, std::memory_order_release);
      lastCallbackSteadyNs[1].store(startSteadyNs, std::memory_order_release);
      status = hackrf_start_rx(dev[1], rx_callback, &channels[1]);
      check_status(status, "Failed to start RX streaming.");
      status = hackrf_start_rx(dev[0], rx_callback, &channels[0]);
      check_status(status, "Failed to start RX streaming.");
    }
    std::string fatal;
    {
      std::unique_lock<std::mutex> lock(pairingMutex);
      pairing.monitoring = !stopRequested && terminalError.empty();
      const auto pollInterval = std::chrono::milliseconds(monitorPollMs > 0 ? monitorPollMs : 2000);
      const int64_t stallTimeoutNs =
        (callbackStallTimeoutMs > 0 ? callbackStallTimeoutMs : 10000) * 1000000LL;
      constexpr unsigned kMaxInProcessStallRestarts = 2;
      unsigned stallRestarts = 0;
      while (!stopRequested && terminalError.empty()) {
        if (processCv.wait_for(lock, pollInterval,
            [&] { return stopRequested || !terminalError.empty(); })) {
          break;
        }
        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count();
        const bool refStalled =
          (nowNs - lastCallbackSteadyNs[0].load(std::memory_order_acquire)) >= stallTimeoutNs;
        const bool survStalled =
          (nowNs - lastCallbackSteadyNs[1].load(std::memory_order_acquire)) >= stallTimeoutNs;
        if (!refStalled && !survStalled) continue;
        std::string reason;
        if (refStalled && survStalled) {
          reason = "USB RX stream stalled on both reference and surveillance radios (no callbacks)";
        } else if (survStalled) {
          reason = (pairing.callbacks[1] == 0 && pairing.callbacks[0] > 0)
            ? "surveillance radio never triggered while reference streamed (check hardware sync/trigger cable)"
            : "surveillance radio RX callbacks stalled while reference continued streaming";
        } else {
          reason = (pairing.callbacks[0] == 0 && pairing.callbacks[1] > 0)
            ? "reference radio produced no RX callbacks while surveillance streamed"
            : "reference radio RX callbacks stalled while surveillance continued streaming";
        }
        const bool canRestart = stallRestarts < kMaxInProcessStallRestarts &&
          invalidate_pair_locked(reason);
        if (canRestart) {
          ++stallRestarts;
          pairing.accepting = false;
          pairing.reason = reason + "; attempting bounded in-process HackRF RX restart (" +
            std::to_string(stallRestarts) + "/" + std::to_string(kMaxInProcessStallRestarts) + ")";
          std::cerr << "[HackRF] " << pairing.reason << "\n";
          lock.unlock();
          recording_epoch_discontinuity(reason);
          bool restarted = false;
          std::string restartError;
          {
            std::lock_guard<std::mutex> deviceLock(deviceMutex);
            bool stoppedNow = false;
            {
              std::lock_guard<std::mutex> stateLock(pairingMutex);
              stoppedNow = stopRequested;
            }
            if (!stoppedNow && dev[0] && dev[1]) {
              (void)hackrf_stop_rx(dev[0]);
              (void)hackrf_stop_rx(dev[1]);
              {
                std::lock_guard<std::mutex> stateLock(pairingMutex);
                stoppedNow = stopRequested;
                if (!stoppedNow) {
                  pairing.drainRequired = false;
                  pairing.drainSeen = {};
                  pairing.qualificationObserved = 0;
                  pairing.accepting = true;
                  pairing.state = "requalifying";
                  pairing.reason = "in-process RX restart complete; awaiting two matched callback pairs";
                }
              }
              if (!stoppedNow) {
                const int64_t restartNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
                lastCallbackSteadyNs[0].store(restartNs, std::memory_order_release);
                lastCallbackSteadyNs[1].store(restartNs, std::memory_order_release);
                const int s1 = hackrf_start_rx(dev[1], rx_callback, &channels[1]);
                const int s0 = (s1 == HACKRF_SUCCESS) ?
                  hackrf_start_rx(dev[0], rx_callback, &channels[0]) : s1;
                if (s1 == HACKRF_SUCCESS && s0 == HACKRF_SUCCESS) {
                  restarted = true;
                } else {
                  if (s1 == HACKRF_SUCCESS) (void)hackrf_stop_rx(dev[1]);
                  restartError = "in-process RX restart failed (status=" +
                    std::to_string(s1 != HACKRF_SUCCESS ? s1 : s0) + ")";
                }
              }
            }
          }
          lock.lock();
          if (restarted) continue;
          if (stopRequested) break;
          if (!restartError.empty()) reason += "; " + restartError;
        }
        pairing.accepting = false;
        pairing.qualified = false;
        pairing.monitoring = false;
        pairing.state = "unavailable";
        pairing.reason = reason + "; bounded in-process restart budget exhausted";
        qualified.store(false, std::memory_order_release);
        terminalError = pairing.reason;
        std::cerr << "[HackRF] " << terminalError << "\n";
        const std::string terminalReason = terminalError;
        lock.unlock();
        recording_discontinuity(terminalReason);
        lock.lock();
        break;
      }
      fatal = terminalError;
      pairing.accepting = false;
      pairing.monitoring = false;
    }
    if (!fatal.empty()) throw std::runtime_error("[HackRF] " + fatal);
  } catch (...) {
    stop();
    throw;
  }
}

Source::SampleTimePosition HackRf::sample_time_position() const
{
  if (!qualified.load(std::memory_order_acquire)) return {};
  return {true, epoch.load(std::memory_order_acquire),
    nextSample.load(std::memory_order_acquire), 0, fs};
}

std::string HackRf::startup_receipt_json() const
{
  rapidjson::Document document(rapidjson::kObjectType);
  auto& allocator = document.GetAllocator();
  const bool accepted = startupAccepted.load();
  document.AddMember("schema", 1, allocator);
  document.AddMember("receiver", "HackRF", allocator);
  document.AddMember("status", rapidjson::Value(accepted ? "accepted" : "pending", allocator), allocator);
  document.AddMember("hardwareVerified",false,allocator);
  document.AddMember("readbackAvailable",false,allocator);
  document.AddMember("physicalRfVerified",false,allocator);
  document.AddMember("setterAcceptance",accepted,allocator);
  rapidjson::Value requested(rapidjson::kObjectType);
  requested.AddMember("frequency", fc, allocator);
  requested.AddMember("sampleRate", fs, allocator);
  rapidjson::Value serials(rapidjson::kArrayType), lna(rapidjson::kArrayType),
    vga(rapidjson::kArrayType), amplifiers(rapidjson::kArrayType);
  for (unsigned channel = 0; channel < 2; ++channel) {
    serials.PushBack(rapidjson::Value(serial[channel].c_str(), allocator), allocator);
    lna.PushBack(gainLna[channel], allocator);
    vga.PushBack(gainVga[channel], allocator);
    amplifiers.PushBack(ampEnable[channel], allocator);
  }
  requested.AddMember("serials", serials, allocator);
  requested.AddMember("lnaGainDb", lna, allocator);
  requested.AddMember("vgaGainDb", vga, allocator);
  requested.AddMember("ampEnabled", amplifiers, allocator);
  document.AddMember("requested", requested, allocator);
  rapidjson::Value derived(rapidjson::kObjectType);
  derived.AddMember("basebandFilterPolicy",
    "libhackrf-sample-rate-auto-at-most-0.75-fs", allocator);
  derived.AddMember("independentReadback", false, allocator);
  document.AddMember("derived", derived, allocator);
  rapidjson::Value identity(rapidjson::kObjectType),resolved(rapidjson::kArrayType),roles(rapidjson::kArrayType);
  for(const auto& value:resolvedSerial)
    resolved.PushBack(rapidjson::Value(value.c_str(),allocator),allocator);
  roles.PushBack("reference",allocator); roles.PushBack("surveillance",allocator);
  identity.AddMember("complete", accepted && !resolvedSerial[0].empty() &&
    !resolvedSerial[1].empty() && resolvedSerial[0] != resolvedSerial[1], allocator);
  identity.AddMember("resolvedSerials",resolved,allocator);
  identity.AddMember("roles",roles,allocator);
  document.AddMember("deviceIdentity",identity,allocator);
  if (accepted) {
    rapidjson::Value synchronization(rapidjson::kObjectType);
    synchronization.AddMember("policy", "shared-clock-hardware-trigger-v1", allocator);
    synchronization.AddMember("clockOutputRole", "surveillance", allocator);
    synchronization.AddMember("hardwareTriggerRole", "surveillance", allocator);
    synchronization.AddMember("startOrder", "surveillance-then-reference", allocator);
    synchronization.AddMember("physicalWiringVerified", false, allocator);
    synchronization.AddMember("hardwareTimestampAvailable", false, allocator);
    document.AddMember("synchronization", synchronization, allocator);
  } else document.AddMember("synchronization", rapidjson::Value(rapidjson::kNullType), allocator);
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  document.Accept(writer);
  return {buffer.GetString(), buffer.GetSize()};
}

std::string HackRf::health_json() const
{
  std::lock_guard<std::mutex> lock(pairingMutex);
  rapidjson::Document document(rapidjson::kObjectType);
  auto& allocator = document.GetAllocator();
  document.AddMember("schema", 1, allocator);
  document.AddMember("receiver", "HackRF", allocator);
  document.AddMember("monitoring", pairing.monitoring, allocator);
  rapidjson::Value state(rapidjson::kObjectType);
  state.AddMember("policy", "paired-callback-requalify-v2", allocator);
  state.AddMember("state", rapidjson::Value(pairing.state.c_str(), allocator), allocator);
  state.AddMember("qualified", pairing.qualified, allocator);
  const auto decimal = [&](uint64_t value) {
    const auto text = std::to_string(value);
    return rapidjson::Value(text.c_str(), allocator);
  };
  state.AddMember("epoch", decimal(pairing.epoch), allocator);
  rapidjson::Value callbacks(rapidjson::kArrayType), samples(rapidjson::kArrayType),
    discarded(rapidjson::kArrayType);
  for (unsigned channel = 0; channel < 2; ++channel) {
    callbacks.PushBack(decimal(pairing.callbacks[channel]), allocator);
    samples.PushBack(decimal(pairing.samples[channel]), allocator);
    discarded.PushBack(decimal(pairing.discarded[channel]), allocator);
  }
  state.AddMember("callbacks", callbacks, allocator);
  state.AddMember("samples", samples, allocator);
  state.AddMember("pairedCallbacks", decimal(pairing.pairedCallbacks), allocator);
  state.AddMember("pairedSamples", decimal(pairing.pairedSamples), allocator);
  state.AddMember("discontinuities", decimal(pairing.discontinuities), allocator);
  state.AddMember("requalifications", decimal(pairing.requalifications), allocator);
  state.AddMember("consecutiveDiscontinuities",
    decimal(pairing.consecutiveDiscontinuities), allocator);
  state.AddMember("retryBudget", decimal(MAX_CONSECUTIVE_DISCONTINUITIES), allocator);
  state.AddMember("qualificationRequiredPairs", REQUALIFICATION_PAIRS, allocator);
  state.AddMember("qualificationObservedPairs", pairing.qualificationObserved, allocator);
  state.AddMember("drainRequired", pairing.drainRequired, allocator);
  rapidjson::Value drainSeen(rapidjson::kArrayType);
  drainSeen.PushBack(pairing.drainSeen[0], allocator);
  drainSeen.PushBack(pairing.drainSeen[1], allocator);
  state.AddMember("drainSeen", drainSeen, allocator);
  state.AddMember("discardedSamples", discarded, allocator);
  state.AddMember("reason", rapidjson::Value(pairing.reason.c_str(), allocator), allocator);
  document.AddMember("pairing", state, allocator);
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  document.Accept(writer);
  return {buffer.GetString(), buffer.GetSize()};
}

std::string HackRf::recording_provenance_json() const
{
  rapidjson::Document document(rapidjson::kObjectType);
  auto& allocator = document.GetAllocator();
  document.AddMember("schema", "vectorwarp-hackrf-recording-provenance-v1", allocator);
  for (const auto& item : {std::pair<const char*, std::string>{"startup", startup_receipt_json()},
                           {"pairing", health_json()}}) {
    rapidjson::Document parsed;
    parsed.Parse(item.second.c_str());
    if (parsed.HasParseError() || !parsed.IsObject())
      throw std::runtime_error("[HackRF] Could not serialize recording provenance.");
    rapidjson::Value copied;
    copied.CopyFrom(parsed, allocator);
    document.AddMember(rapidjson::Value(item.first, allocator), copied, allocator);
  }
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  document.Accept(writer);
  return {buffer.GetString(), buffer.GetSize()};
}

void HackRf::reset_pairing(IqData* first, IqData* second)
{
  std::lock_guard<std::mutex> state(pairingMutex);
  std::unique_lock<IqData> firstLock(*first), secondLock(*second);
  const std::array<uint64_t, 2> discarded{{first->get_length(), second->get_length()}};
  const auto previousEpoch = pairing.epoch;
  first->clear(); second->clear();
  pairing = PairingState{};
  pairing.discarded = discarded;
  pairing.initialDrops = {first->get_dropped_samples(), second->get_dropped_samples()};
  if (previousEpoch == UINT64_MAX)
    throw std::overflow_error("[HackRF] Pairing epoch exhausted.");
  pairing.epoch = previousEpoch + 1;
  pairing.accepting = true;
  pairing.qualified = false;
  pairing.monitoring = false;
  pairing.state = "requalifying";
  pairing.reason = "awaiting two matched hardware-triggered callback pairs";
  epoch.store(pairing.epoch, std::memory_order_release);
  nextSample.store(0, std::memory_order_release);
  qualified.store(false, std::memory_order_release);
}

bool HackRf::invalidate_pair_locked(const std::string& reason)
{
  auto* first = channels[0].buffer;
  auto* second = channels[1].buffer;
  std::unique_lock<IqData> firstLock(*first), secondLock(*second);
  pairing.discarded[0] += first->get_length() + pairing.pending[0].size() +
    pairing.candidate[0].size();
  pairing.discarded[1] += second->get_length() + pairing.pending[1].size() +
    pairing.candidate[1].size();
  first->clear(); second->clear();
  pairing.pending = {};
  pairing.candidate = {};
  const bool epochAvailable = pairing.epoch != UINT64_MAX;
  if (epochAvailable) ++pairing.epoch;
  ++pairing.discontinuities;
  ++pairing.consecutiveDiscontinuities;
  pairing.epochSamples = 0;
  pairing.qualificationObserved = 0;
  pairing.drainSeen = {};
  pairing.drainRequired = true;
  pairing.initialDrops = {first->get_dropped_samples(), second->get_dropped_samples()};
  const bool recovering = epochAvailable &&
    pairing.consecutiveDiscontinuities <= MAX_CONSECUTIVE_DISCONTINUITIES;
  pairing.accepting = recovering;
  pairing.qualified = false;
  pairing.monitoring = recovering;
  pairing.state = recovering ? "requalifying" : "unavailable";
  pairing.reason = recovering ? reason +
    "; draining one callback per channel before two-pair requalification" :
    reason + "; bounded automatic recovery retry budget exhausted";
  epoch.store(pairing.epoch, std::memory_order_release);
  nextSample.store(0, std::memory_order_release);
  qualified.store(false, std::memory_order_release);
  return recovering;
}

int HackRf::rx_callback(hackrf_transfer* transfer)
{
  if (!transfer || !transfer->rx_ctx || !transfer->buffer) return -1;
  auto& channel = *static_cast<ChannelContext*>(transfer->rx_ctx);
  auto& source = *channel.source;
  if (channel.channel < 2) {
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
    source.lastCallbackSteadyNs[channel.channel].store(nowNs, std::memory_order_release);
  }
  const bool validLength = transfer->buffer_length > 0 &&
    transfer->valid_length == transfer->buffer_length &&
    transfer->valid_length % 2 == 0;
  const auto count = transfer->valid_length > 0 ?
    static_cast<uint64_t>(transfer->valid_length / 2) : 0;
  std::vector<std::complex<float>> incoming;
  if (validLength) {
    incoming.resize(count);
    const auto* bytes = reinterpret_cast<const int8_t*>(transfer->buffer);
    for (uint64_t i = 0; i < count; ++i)
      incoming[i] = {float(bytes[i*2]), float(bytes[i*2+1])};
  }

  std::string discontinuity;
  blah2::IqBlock recorded;
  SampleTimePosition recordedStart;
  bool terminal = false;
  {
    std::lock_guard<std::mutex> state(source.pairingMutex);
    auto& pairing = source.pairing;
    if (!pairing.accepting) return -1;
    ++pairing.callbacks[channel.channel];
    pairing.samples[channel.channel] += count;
    if (!validLength) {
      pairing.discarded[channel.channel] += count;
      discontinuity = "HackRF callback was short or had an invalid sample length";
    } else if (pairing.state == "requalifying" && pairing.drainRequired) {
      pairing.discarded[channel.channel] += count;
      if (pairing.drainSeen[channel.channel])
        discontinuity = "HackRF drain callback progression diverged";
      else {
        pairing.drainSeen[channel.channel] = true;
        if (pairing.drainSeen[0] && pairing.drainSeen[1]) {
          pairing.drainRequired = false;
          pairing.reason = "drain guard complete; awaiting two matched callback pairs";
        }
      }
    } else if (!pairing.pending[channel.channel].empty()) {
      pairing.discarded[channel.channel] += count;
      discontinuity = "HackRF callback progression diverged before its paired callback arrived";
    } else pairing.pending[channel.channel] = std::move(incoming);

    if (discontinuity.empty() && !pairing.pending[0].empty() &&
        !pairing.pending[1].empty()) {
      if (pairing.pending[0].size() != pairing.pending[1].size()) {
        discontinuity = "HackRF paired callback sample progression diverged";
      } else {
        uint64_t pairsToPublish = 1;
        if (pairing.state == "requalifying") {
          for (unsigned role = 0; role < 2; ++role)
            pairing.candidate[role].insert(pairing.candidate[role].end(),
              pairing.pending[role].begin(), pairing.pending[role].end());
          pairing.pending = {};
          ++pairing.qualificationObserved;
          pairsToPublish = pairing.qualificationObserved;
          if (pairing.qualificationObserved < REQUALIFICATION_PAIRS) {
            pairing.reason = "awaiting second matched callback pair";
            return 0;
          }
        }
        const auto& publish = pairing.state == "requalifying" ?
          pairing.candidate : pairing.pending;
        auto* first = source.channels[0].buffer;
        auto* second = source.channels[1].buffer;
        std::unique_lock<IqData> firstLock(*first), secondLock(*second);
        const auto currentFirst = first->get_length();
        const auto currentSecond = second->get_length();
        const auto pairSamples = publish[0].size();
        const bool dropChanged =
          first->get_dropped_samples() != pairing.initialDrops[0] ||
          second->get_dropped_samples() != pairing.initialDrops[1];
        if (dropChanged || currentFirst != currentSecond ||
            pairSamples > first->get_n() - std::min<uint64_t>(currentFirst, first->get_n()) ||
            pairSamples > second->get_n() - std::min<uint64_t>(currentSecond, second->get_n())) {
          discontinuity = "HackRF paired FIFO overflow or asymmetric queue progression";
        } else {
          first->append_unlocked(publish[0]);
          second->append_unlocked(publish[1]);
          pairing.pairedCallbacks += pairsToPublish;
          pairing.pairedSamples += pairSamples;
          recordedStart = {true, pairing.epoch, pairing.epochSamples, 0, source.fs};
          pairing.epochSamples += pairSamples;
          const bool wasRequalifying = pairing.state == "requalifying";
          pairing.qualified = true;
          pairing.state = "qualified";
          pairing.qualificationObserved = REQUALIFICATION_PAIRS;
          pairing.drainRequired = false;
          pairing.drainSeen = {};
          if (wasRequalifying && pairing.discontinuities) ++pairing.requalifications;
          pairing.consecutiveDiscontinuities = 0;
          pairing.reason = "paired hardware-triggered callbacks are aligned";
          source.nextSample.store(pairing.epochSamples, std::memory_order_release);
          source.qualified.store(true, std::memory_order_release);
          if (source.recording_wants_samples()) {
            recorded.resize(2);
            recorded[0] = publish[0];
            recorded[1] = publish[1];
          }
          pairing.pending = {};
          pairing.candidate = {};
        }
      }
    }
    if (!discontinuity.empty()) {
      terminal = !source.invalidate_pair_locked(discontinuity);
      if (terminal && source.terminalError.empty())
        source.terminalError = pairing.reason;
    }
  }
  if (!discontinuity.empty()) {
    if (terminal) {
      source.recording_discontinuity(discontinuity);
      source.processCv.notify_all();
    } else {
      source.recording_epoch_discontinuity(discontinuity);
    }
    return terminal ? -1 : 0;
  }
  if (!recorded.empty()) source.record_block(recorded, recordedStart);
  return 0;
}
