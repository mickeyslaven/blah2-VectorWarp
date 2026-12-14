#include "Cr8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace {
constexpr const char* CR8_EXPERIMENTAL_NOTICE =
  "Dragon Labs CR-8 (8 channels) \xe2\x80\x94 experimental support. Please contact the VectorWarp developers if you encounter any issues.";

void validate_settings(std::size_t channelCount, uint32_t fc, uint32_t fs,
    const Cr8::Settings& settings) {
  if (channelCount < Cr8::MIN_CHANNELS || channelCount > Cr8::MAX_CHANNELS) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 requires between 2 and 8 channels");
  }
  if (fs != Cr8::COMPLEX_SAMPLE_RATE_HZ) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 requires capture.fs to be 12500000 Hz (12.5 MS/s complex IQ per "
      "cr8-host-preview/dlcr.h; libdlcr v0.3.0 DLCR_SAMPLE_RATE=25e6 is rejected because "
      "libdlcr exposes no sample-rate setter or readback API)");
  }
  if (fc < Cr8::MIN_FREQ_HZ || fc > Cr8::MAX_FREQ_HZ) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 center frequency must be between 25 MHz and 1750 MHz");
  }
  if (settings.serial.size() > DLCR_SERIAL_LEN) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 serial number exceeds DLCR_SERIAL_LEN (16 characters)");
  }
  if (settings.clockSource != "internal" && settings.clockSource != "external") {
    throw std::invalid_argument(
      "Dragon Labs CR-8 clock_source must be 'internal' or 'external'");
  }
  if (!settings.requireCoherent) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 passive radar requires coherent tuning mode (dlcr_set_freq(..., true))");
  }
  if (settings.useStageGains) {
    if (settings.gainLna < 0 || settings.gainLna > 14 ||
        settings.gainMixer < 0 || settings.gainMixer > 15 ||
        settings.gainVga < 0 || settings.gainVga > 15) {
      throw std::invalid_argument(
        "Dragon Labs CR-8 stage gains out of range (LNA 0-14, mixer 0-15, VGA 0-15)");
    }
  } else if (settings.gain < 0 || settings.gain > 44) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 overall gain must be between 0 and 44");
  }
  if (settings.callbackBufferSamples == 0 || settings.ringBlocks < 2) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 callback buffer size and ring depth must be valid");
  }
}

std::string build_startup_receipt_json(
    const std::string& serial,
    const dlcr_dev_info_t& info,
    bool infoAvailable,
    std::size_t channelCount,
    uint32_t fc,
    uint32_t fs,
    const Cr8::Settings& settings,
    const blah2::cr8::DriverApi& api) {
  rapidjson::Document doc(rapidjson::kObjectType);
  auto& a = doc.GetAllocator();
  doc.AddMember("schema", "vectorwarp-cr8-startup-receipt-v1", a);
  doc.AddMember("receiver", "Cr8", a);
  doc.AddMember("label", "Dragon Labs CR-8", a);
  doc.AddMember("backend", "libdlcr", a);
  doc.AddMember("notice", rapidjson::Value(CR8_EXPERIMENTAL_NOTICE, a), a);
  doc.AddMember("experimental", true, a);
  doc.AddMember("hardwareQualified", false, a);
  doc.AddMember("binding", rapidjson::Value(api.bindingDescription ? api.bindingDescription : "unknown", a), a);
  doc.AddMember("serial", rapidjson::Value(serial.c_str(), a), a);
  doc.AddMember("channels", static_cast<uint64_t>(channelCount), a);
  doc.AddMember("requestedFrequencyHz", static_cast<uint64_t>(fc), a);
  doc.AddMember("configuredSampleRateHz", static_cast<uint64_t>(fs), a);
  doc.AddMember("headerDeclaredSampleRateHz", api.declaredSampleRateHz, a);
  doc.AddMember("sampleRateReadbackAvailable", false, a);
  doc.AddMember("clockSource", rapidjson::Value(settings.clockSource.c_str(), a), a);
  doc.AddMember("coherentModeRequested", settings.requireCoherent, a);
  doc.AddMember("calibrationRequested", settings.requireCoherent, a);
  doc.AddMember("calibrationVerified", false, a);
  doc.AddMember("calibrationCaveat",
    "libdlcr v0.3.0 dlcr_calibrate() contains an unimplemented TODO; driver return code 0 does not verify hardware phase calibration", a);
  doc.AddMember("continuityAttested", false, a);
  doc.AddMember("continuityCaveat",
    "libdlcr v0.3.0 callback_worker hardcodes drops=0 and decode_worker ignores packet bid; drops==0 does not attest lossless delivery", a);
  doc.AddMember("gainReadbackAvailable", false, a);
  doc.AddMember("useStageGains", settings.useStageGains, a);
  if (settings.useStageGains) {
    doc.AddMember("gainLna", settings.gainLna, a);
    doc.AddMember("gainMixer", settings.gainMixer, a);
    doc.AddMember("gainVga", settings.gainVga, a);
  } else {
    doc.AddMember("gain", settings.gain, a);
  }
  doc.AddMember("callbackBufferSamples", static_cast<uint64_t>(settings.callbackBufferSamples), a);
  doc.AddMember("devInfoAvailable", infoAvailable, a);
  if (infoAvailable) {
    rapidjson::Value hw(rapidjson::kObjectType);
    hw.AddMember("major", info.hw_ver_major, a);
    hw.AddMember("minor", info.hw_ver_minor, a);
    doc.AddMember("hardwareVersion", hw, a);
    rapidjson::Value fw(rapidjson::kObjectType);
    fw.AddMember("major", info.fw_ver_major, a);
    fw.AddMember("minor", info.fw_ver_minor, a);
    fw.AddMember("build", info.fw_ver_build, a);
    doc.AddMember("firmwareVersion", fw, a);
  }
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  doc.Accept(writer);
  return {buf.GetString(), buf.GetSize()};
}
}  // namespace

Cr8::Cr8(std::string type, uint32_t fc, uint32_t fs, std::string path,
    bool* saveIq, std::size_t channelCount, Settings settings)
  : Cr8(std::move(type), fc, fs, std::move(path), saveIq, channelCount,
        std::move(settings), blah2::cr8::native_driver_api()) {}

Cr8::Cr8(std::string type, uint32_t fc, uint32_t fs, std::string path,
    bool* saveIq, std::size_t channelCount, Settings settings,
    const blah2::cr8::DriverApi& driverApi)
  : Source(std::move(type), fc, fs, std::move(path), saveIq,
           static_cast<uint32_t>(channelCount)),
    channelCount_(channelCount),
    settings_(std::move(settings)),
    api_(driverApi),
    channelMask_(blah2::cr8::channel_mask_for_count(channelCount)),
    clockEnum_(settings_.clockSource == "external" ? DLCR_CLOCK_EXTERNAL : DLCR_CLOCK_INTERNAL) {
  validate_settings(channelCount_, this->fc, this->fs, settings_);
  provenanceSnapshot_ = std::make_shared<const SessionProvenanceSnapshot>(
    SessionProvenanceSnapshot{"", false});
  // Pre-reserve free pool slots to avoid allocation churn in callback steady state.
  freePool_.reserve(settings_.ringBlocks);
  for (std::size_t i = 0; i < std::min<std::size_t>(settings_.ringBlocks, 4); ++i) {
    blah2::IqBlock block(channelCount_);
    for (auto& ch : block) {
      ch.reserve(settings_.callbackBufferSamples);
    }
    freePool_.push_back(std::move(block));
  }
}

Cr8::~Cr8() {
  stop();
}

void Cr8::close_device_unlocked() noexcept {
  if (!dev_) return;
  if (streaming_ && api_.stop) {
    (void)api_.stop(dev_);
    streaming_ = false;
  }
  if (api_.disable_channel) {
    // libdlcr v0.3.0 returns -1 (UNIMPLEMENTED) for disable_channel; ignore cleanly on teardown.
    (void)api_.disable_channel(dev_, channelMask_);
  }
  if (api_.close) {
    api_.close(dev_);
  }
  dev_ = nullptr;
}

void Cr8::start() {
  std::lock_guard<std::mutex> lock(controlMutex_);
  if (running_.load(std::memory_order_acquire)) return;

  if (!api_.available || !api_.open || !api_.close || !api_.start || !api_.stop ||
      !api_.enable_channel || !api_.set_freq || !api_.set_clock_source) {
    throw std::runtime_error(
      "Dragon Labs CR-8 libdlcr driver is not linked in this build; install libdlcr for hardware qualification");
  }
  if (api_.declaredSampleRateHz != static_cast<double>(COMPLEX_SAMPLE_RATE_HZ)) {
    throw std::runtime_error(
      "Dragon Labs CR-8 libdlcr header reports DLCR_SAMPLE_RATE=" +
      std::to_string(static_cast<uint64_t>(api_.declaredSampleRateHz)) +
      " Hz instead of verified 12500000 Hz complex IQ (cr8-host-preview/dlcr.h); "
      "failing closed on incompatible libdlcr header/driver rate contract");
  }

  std::string targetSerial = settings_.serial;
  if (targetSerial.empty() && api_.list_devices && api_.free_device_list) {
    dlcr_info_t* devices = nullptr;
    const int found = api_.list_devices(&devices);
    if (found < 0) {
      throw std::runtime_error(
        "Dragon Labs CR-8 dlcr_list_devices failed with code " + std::to_string(found));
    }
    if (found == 0 || !devices) {
      if (devices) api_.free_device_list(devices);
      throw std::runtime_error("No Dragon Labs CR-8 device found via libdlcr");
    }
    char serialBuf[DLCR_SERIAL_LEN + 1]{};
    std::memcpy(serialBuf, devices[0].serial, DLCR_SERIAL_LEN);
    serialBuf[DLCR_SERIAL_LEN] = '\0';
    targetSerial = serialBuf;
    api_.free_device_list(devices);
  }

  dlcr_t* opened = nullptr;
  const int openErr = api_.open(&opened, targetSerial.c_str());
  if (openErr != 0 || !opened) {
    throw std::runtime_error(
      "Dragon Labs CR-8 dlcr_open failed with code " + std::to_string(openErr));
  }
  dev_ = opened;
  resolvedSerial_ = targetSerial;

  try {
    if (api_.get_dev_info) {
      std::memset(&devInfo_, 0, sizeof(devInfo_));
      api_.get_dev_info(dev_, &devInfo_);
      devInfoAvailable_ = true;
    }

    const int clkErr = api_.set_clock_source(dev_, clockEnum_);
    if (clkErr != 0) {
      throw std::runtime_error(
        "Dragon Labs CR-8 dlcr_set_clock_source failed with code " + std::to_string(clkErr));
    }

    const int enErr = api_.enable_channel(dev_, channelMask_);
    if (enErr != 0) {
      throw std::runtime_error(
        "Dragon Labs CR-8 dlcr_enable_channel failed with code " + std::to_string(enErr) +
        " (unimplemented in libdlcr v0.3.0; refusing unverified channel enable state)");
    }

    if (settings_.useStageGains) {
      if (!api_.set_lna_gain || !api_.set_mixer_gain || !api_.set_vga_gain) {
        throw std::runtime_error("Dragon Labs CR-8 stage gain setters unavailable in libdlcr");
      }
      if (const int err = api_.set_lna_gain(dev_, channelMask_, settings_.gainLna); err != 0) {
        throw std::runtime_error("Dragon Labs CR-8 dlcr_set_lna_gain failed with code " + std::to_string(err));
      }
      if (const int err = api_.set_mixer_gain(dev_, channelMask_, settings_.gainMixer); err != 0) {
        throw std::runtime_error("Dragon Labs CR-8 dlcr_set_mixer_gain failed with code " + std::to_string(err));
      }
      if (const int err = api_.set_vga_gain(dev_, channelMask_, settings_.gainVga); err != 0) {
        throw std::runtime_error("Dragon Labs CR-8 dlcr_set_vga_gain failed with code " + std::to_string(err));
      }
    } else {
      if (!api_.set_gain) {
        throw std::runtime_error("Dragon Labs CR-8 dlcr_set_gain unavailable in libdlcr");
      }
      if (const int err = api_.set_gain(dev_, channelMask_, settings_.gain); err != 0) {
        throw std::runtime_error("Dragon Labs CR-8 dlcr_set_gain failed with code " + std::to_string(err));
      }
    }

    const int freqErr = api_.set_freq(dev_, channelMask_, static_cast<double>(fc),
      settings_.requireCoherent);
    if (freqErr != 0) {
      throw std::runtime_error(
        "Dragon Labs CR-8 coherent dlcr_set_freq failed with code " + std::to_string(freqErr));
    }

    startupReceiptJson_ = build_startup_receipt_json(
      resolvedSerial_, devInfo_, devInfoAvailable_, channelCount_, fc, fs, settings_, api_);
    auto nextProvenance = std::make_shared<const SessionProvenanceSnapshot>(
      SessionProvenanceSnapshot{resolvedSerial_, devInfoAvailable_});

    const bool isRestart = hasStartedOnce_;
    {
      std::lock_guard<std::mutex> pubLock(publishMutex_);
      std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
      std::lock_guard<std::mutex> qLock(queueMutex_);
      retuneInProgress_ = false;
      ++retuneGeneration_;
      const uint64_t newGen = activeSessionGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
      recycle_data_blocks_locked();
      pendingOverflowDiscontinuity_ = false;
      callbackFaultPending_.store(false, std::memory_order_release);
      samplePositionAvailable_.store(false, std::memory_order_release);
      queueSerialSnapshot_ = resolvedSerial_;
      if (isRestart) {
        const uint64_t freshEpoch = sampleEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
        nextEpochSample_.store(0, std::memory_order_release);
        QueuedBlock restartMarker;
        restartMarker.isDiscontinuity = true;
        restartMarker.epochAlreadyAdvanced = true;
        restartMarker.sessionGeneration = newGen;
        restartMarker.discontinuityEpoch = freshEpoch;
        restartMarker.discontinuityReason =
          "Dragon Labs CR-8 stream restarted (epoch " + std::to_string(freshEpoch) + ")";
        queue_.push_back(std::move(restartMarker));
      } else {
        nextEpochSample_.store(0, std::memory_order_release);
      }
      {
        // Publish recorder/sample-position provenance snapshot atomically inside the
        // epoch/session transition fence after samplePositionAvailable_ is cleared so
        // sample_time_position() never pairs a new serial with an old available epoch.
        std::lock_guard<std::mutex> provLock(provenanceMutex_);
        provenanceSnapshot_ = std::move(nextProvenance);
      }
      queueStopped_ = false;
      stopRequested.store(false, std::memory_order_release);
      running_.store(true, std::memory_order_release);
    }

    const int startErr = api_.start(dev_, settings_.callbackBufferSamples,
      &Cr8::callback_trampoline, this);
    if (startErr != 0) {
      throw std::runtime_error(
        "Dragon Labs CR-8 dlcr_start failed with code " + std::to_string(startErr));
    }
    streaming_ = true;
    hasStartedOnce_ = true;
    if (isRestart) {
      queueCv_.notify_all();
    }
  } catch (...) {
    {
      std::lock_guard<std::mutex> pubLock(publishMutex_);
      std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
      std::lock_guard<std::mutex> qLock(queueMutex_);
      activeSessionGeneration_.fetch_add(1, std::memory_order_acq_rel);
      stopGeneration_.fetch_add(1, std::memory_order_acq_rel);
      running_.store(false, std::memory_order_release);
      stopRequested.store(true, std::memory_order_release);
      queueStopped_ = true;
      pendingOverflowDiscontinuity_ = false;
      callbackFaultPending_.store(false, std::memory_order_release);
      recycle_data_blocks_locked();
    }
    queueCv_.notify_all();
    {
      std::unique_lock<std::mutex> cbLock(callbackStateMutex_);
      inFlightCv_.wait(cbLock, [&] { return inFlightCallbacks_ == 0; });
    }
    close_device_unlocked();
    {
      std::unique_lock<std::mutex> cbLock(callbackStateMutex_);
      inFlightCv_.wait(cbLock, [&] { return inFlightCallbacks_ == 0; });
    }
    {
      std::lock_guard<std::mutex> qLock(queueMutex_);
      pendingOverflowDiscontinuity_ = false;
      callbackFaultPending_.store(false, std::memory_order_release);
      recycle_data_blocks_locked();
      queueStopped_ = true;
    }
    if (callbacksReceived_.load(std::memory_order_acquire) > 0) {
      hasStartedOnce_ = true;
    }
    queueCv_.notify_all();
    throw;
  }
}

void Cr8::stop() {
  // Serialize the entire stop() transition under controlMutex_ so start() and
  // stop() can never interleave or leave running_ true with a closed device.
  std::lock_guard<std::mutex> lock(controlMutex_);

  // 1) Disable callback admission, invalidate active session generation (fencing any
  //    already-dequeued consumer block and draining any in-flight publish/record under
  //    publishMutex_), and update shutdown predicate under strict lock order
  //    (controlMutex_ -> publishMutex_ -> callbackStateMutex_ -> queueMutex_) before
  //    notifying queueCv_ to prevent a lost wakeup in process().
  {
    std::lock_guard<std::mutex> pubLock(publishMutex_);
    std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
    std::lock_guard<std::mutex> qLock(queueMutex_);
    activeSessionGeneration_.fetch_add(1, std::memory_order_acq_rel);
    stopGeneration_.fetch_add(1, std::memory_order_acq_rel);
    running_.store(false, std::memory_order_release);
    stopRequested.store(true, std::memory_order_release);
    queueStopped_ = true;
    pendingOverflowDiscontinuity_ = false;
    callbackFaultPending_.store(false, std::memory_order_release);
    recycle_data_blocks_locked();
  }
  queueCv_.notify_all();

  // 2) Wait for any already-entered callback to finish before stopping/closing
  //    hardware. Callbacks never acquire controlMutex_, so this barrier cannot
  //    deadlock.
  {
    std::unique_lock<std::mutex> cbLock(callbackStateMutex_);
    inFlightCv_.wait(cbLock, [&] { return inFlightCallbacks_ == 0; });
  }

  // 3) Stop and close hardware while still holding controlMutex_.
  close_device_unlocked();

  // 4) Re-verify no in-flight callbacks remain and leave queue stopped & clean.
  {
    std::unique_lock<std::mutex> cbLock(callbackStateMutex_);
    inFlightCv_.wait(cbLock, [&] { return inFlightCallbacks_ == 0; });
  }
  {
    std::lock_guard<std::mutex> qLock(queueMutex_);
    pendingOverflowDiscontinuity_ = false;
    callbackFaultPending_.store(false, std::memory_order_release);
    recycle_data_blocks_locked();
    queueStopped_ = true;
  }
  queueCv_.notify_all();
}

void Cr8::retune(uint32_t newFc) {
  if (newFc < MIN_FREQ_HZ || newFc > MAX_FREQ_HZ) {
    throw std::invalid_argument(
      "Dragon Labs CR-8 retune frequency must be between 25 MHz and 1750 MHz");
  }
  std::lock_guard<std::mutex> lock(controlMutex_);
  if (!dev_ || !api_.set_freq) {
    throw std::runtime_error("Dragon Labs CR-8 device is not open for retune");
  }

  // Host callback barrier: bump retune generation, block new callback admission,
  // and wait for every in-flight callback to exit so zero pre-retune host callbacks
  // can enqueue IQ after the retune epoch break.
  // Note: A host callback barrier cannot certify USB/FPGA samples already buffered
  // in hardware across a retune; hardware-level epoch certification requires
  // packet-level retune/sequence tags or a full stream restart in libdlcr.
  {
    std::unique_lock<std::mutex> cbLock(callbackStateMutex_);
    retuneInProgress_ = true;
    ++retuneGeneration_;
    inFlightCv_.wait(cbLock, [&] { return inFlightCallbacks_ == 0; });
  }

  const int err = api_.set_freq(dev_, channelMask_, static_cast<double>(newFc),
    settings_.requireCoherent);
  if (err != 0) {
    // Callbacks arriving during the failed set_freq window were dropped and hardware
    // tuner state may have partially transitioned. Always invalidate the old epoch
    // before reopening admission so post-failure IQ can never splice onto pre-retune IQ.
    {
      std::lock_guard<std::mutex> qlock(queueMutex_);
      enqueue_discontinuity_locked("Dragon Labs CR-8 retune failed; epoch invalidated",
        "Dragon Labs CR-8 coherent retune failed (code " + std::to_string(err) +
        "); epoch invalidated", true);
    }
    queueCv_.notify_one();
    {
      std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
      retuneInProgress_ = false;
    }
    throw std::runtime_error(
      "Dragon Labs CR-8 coherent retune dlcr_set_freq failed with code " + std::to_string(err));
  }

  fc = newFc;
  retunes_.fetch_add(1, std::memory_order_relaxed);
  startupReceiptJson_ = build_startup_receipt_json(
    resolvedSerial_, devInfo_, devInfoAvailable_, channelCount_, fc, fs, settings_, api_);

  {
    std::lock_guard<std::mutex> qlock(queueMutex_);
    enqueue_discontinuity_locked("Dragon Labs CR-8 retuned",
      "Dragon Labs CR-8 retuned to " + std::to_string(newFc) + " Hz", true);
  }
  queueCv_.notify_one();

  // Re-open callback admission for post-retune IQ belonging to the new generation.
  {
    std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
    retuneInProgress_ = false;
  }
}

void Cr8::request_reset(const std::string& reason) {
  resets_.fetch_add(1, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> qlock(queueMutex_);
    enqueue_discontinuity_locked("Dragon Labs CR-8 capture reset requested",
      reason.empty() ? "Dragon Labs CR-8 capture reset requested" : reason, true);
  }
  queueCv_.notify_one();
}

void Cr8::recycle_data_blocks_locked() {
  for (auto& entry : queue_) {
    if (!entry.isDiscontinuity && !entry.channels.empty() &&
        freePool_.size() < settings_.ringBlocks) {
      freePool_.push_back(std::move(entry.channels));
    }
  }
  queue_.clear();
}

void Cr8::enqueue_discontinuity_locked(const char* fallbackReason, std::string reason,
    bool discardStaleData) {
  // Enforce strict bounded queue capacity (<= settings_.ringBlocks) including markers:
  // 1) If discardStaleData or queue is at capacity, discard pre-gap data blocks that
  //    will be invalidated by this epoch break anyway.
  // 2) Coalesce consecutive discontinuity markers in place so markers can never grow unbounded.
  if (discardStaleData || queue_.size() >= settings_.ringBlocks) {
    recycle_data_blocks_locked();
  }
  const uint64_t currentGen = activeSessionGeneration_.load(std::memory_order_acquire);
  if (!queue_.empty() && queue_.back().isDiscontinuity) {
    queue_.back().sessionGeneration = currentGen;
    queue_.back().discontinuityReason = !reason.empty() ? std::move(reason) : fallbackReason;
    return;
  }
  QueuedBlock marker;
  marker.isDiscontinuity = true;
  marker.sessionGeneration = currentGen;
  marker.discontinuityReason = !reason.empty() ? std::move(reason) : fallbackReason;
  queue_.push_back(std::move(marker));
}

void Cr8::callback_trampoline(dlcr_complex_t* samples[DLCR_CHANNEL_COUNT],
    size_t count, size_t drops, void* ctx) {
  if (!ctx) return;
  static_cast<Cr8*>(ctx)->handle_samples(samples, count, drops);
}

void Cr8::handle_samples(dlcr_complex_t* samples[DLCR_CHANNEL_COUNT],
    size_t count, size_t drops) noexcept {
  // Strictly non-blocking; never call any dlcr_* function (callback_worker holds dev->user_mtx).
  if (!running_.load(std::memory_order_acquire)) return;

  uint64_t entryGeneration = 0;
  {
    std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
    if (!running_.load(std::memory_order_acquire)) {
      return;
    }
    if (retuneInProgress_) {
      retuneStaleDropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    entryGeneration = retuneGeneration_;
    ++inFlightCallbacks_;
  }
  struct InFlightGuard {
    Cr8* self;
    ~InFlightGuard() {
      bool notify = false;
      {
        std::lock_guard<std::mutex> cbLock(self->callbackStateMutex_);
        if (self->inFlightCallbacks_ > 0) --self->inFlightCallbacks_;
        notify = (self->inFlightCallbacks_ == 0);
      }
      if (notify) self->inFlightCv_.notify_all();
    }
  } guard{this};

  callbacksReceived_.fetch_add(1, std::memory_order_relaxed);

  try {
    if (testForceCallbackException_.exchange(false, std::memory_order_acq_rel)) {
      throw std::runtime_error("injected callback exception");
    }

    if (!samples || count == 0) {
      std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
      std::lock_guard<std::mutex> lock(queueMutex_);
      if (queueStopped_ || !running_.load(std::memory_order_acquire)) {
        return;
      }
      malformedCallbacks_.fetch_add(1, std::memory_order_relaxed);
      enqueue_discontinuity_locked("Dragon Labs CR-8 received empty or null callback",
        "Dragon Labs CR-8 received empty or null callback", false);
      queueCv_.notify_one();
      return;
    }
    for (std::size_t ch = 0; ch < channelCount_; ++ch) {
      if (!samples[ch]) {
        std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (queueStopped_ || !running_.load(std::memory_order_acquire)) {
          return;
        }
        malformedCallbacks_.fetch_add(1, std::memory_order_relaxed);
        enqueue_discontinuity_locked("Dragon Labs CR-8 callback missing channel plane",
          "Dragon Labs CR-8 callback missing channel plane", false);
        queueCv_.notify_one();
        return;
      }
    }

    blah2::IqBlock copied;
    {
      std::lock_guard<std::mutex> lock(queueMutex_);
      if (!freePool_.empty()) {
        copied = std::move(freePool_.back());
        freePool_.pop_back();
      }
    }
    if (copied.size() != channelCount_) {
      copied.resize(channelCount_);
    }

    bool allFinite = true;
    for (std::size_t ch = 0; ch < channelCount_; ++ch) {
      auto& dst = copied[ch];
      dst.resize(count);
      const dlcr_complex_t* src = samples[ch];
      for (std::size_t i = 0; i < count; ++i) {
        const float re = src[i].re;
        const float im = src[i].im;
        if (!std::isfinite(re) || !std::isfinite(im)) {
          allFinite = false;
          break;
        }
        dst[i] = std::complex<float>(re, im);
      }
      if (!allFinite) break;
    }

    if (testCopyHook_) {
      testCopyHook_(testCopyHookCtx_);
    }

    if (!allFinite) {
      std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
      std::lock_guard<std::mutex> lock(queueMutex_);
      if (freePool_.size() < settings_.ringBlocks) {
        freePool_.push_back(std::move(copied));
      }
      if (queueStopped_ || !running_.load(std::memory_order_acquire)) {
        return;
      }
      malformedCallbacks_.fetch_add(1, std::memory_order_relaxed);
      enqueue_discontinuity_locked("Dragon Labs CR-8 callback contained non-finite IQ samples",
        "Dragon Labs CR-8 callback contained non-finite IQ samples", false);
      queueCv_.notify_one();
      return;
    }

    samplesReceived_.fetch_add(static_cast<uint64_t>(count), std::memory_order_relaxed);
    if (drops > 0) {
      driverReportedDrops_.fetch_add(static_cast<uint64_t>(drops), std::memory_order_relaxed);
    }

    // Re-check retune generation under lock hierarchy (callbackStateMutex_ -> queueMutex_)
    // so pre-retune IQ can never land after a retune epoch break.
    std::lock_guard<std::mutex> cbLock(callbackStateMutex_);
    std::lock_guard<std::mutex> lock(queueMutex_);
    if (retuneInProgress_ || entryGeneration != retuneGeneration_ ||
        queueStopped_ || !running_.load(std::memory_order_acquire)) {
      if (retuneInProgress_ || entryGeneration != retuneGeneration_) {
        retuneStaleDropped_.fetch_add(1, std::memory_order_relaxed);
      }
      if (freePool_.size() < settings_.ringBlocks) {
        freePool_.push_back(std::move(copied));
      }
      return;
    }

    if (drops > 0) {
      enqueue_discontinuity_locked("Dragon Labs CR-8 reported dropped samples",
        "Dragon Labs CR-8 reported " + std::to_string(drops) + " dropped sample(s)", false);
    }

    // Strict bounded queue cap across BOTH data blocks and markers.
    if (queue_.size() >= settings_.ringBlocks) {
      ringOverflows_.fetch_add(1, std::memory_order_relaxed);
      pendingOverflowDiscontinuity_ = true;
      if (freePool_.size() < settings_.ringBlocks) {
        freePool_.push_back(std::move(copied));
      }
      queueCv_.notify_one();
      return;
    }

    if (pendingOverflowDiscontinuity_) {
      pendingOverflowDiscontinuity_ = false;
      enqueue_discontinuity_locked("Dragon Labs CR-8 callback ring overflowed",
        "Dragon Labs CR-8 callback ring overflowed", false);
      if (queue_.size() >= settings_.ringBlocks) {
        ringOverflows_.fetch_add(1, std::memory_order_relaxed);
        pendingOverflowDiscontinuity_ = true;
        if (freePool_.size() < settings_.ringBlocks) {
          freePool_.push_back(std::move(copied));
        }
        queueCv_.notify_one();
        return;
      }
    }

    QueuedBlock block;
    block.isDiscontinuity = false;
    block.sessionGeneration = activeSessionGeneration_.load(std::memory_order_acquire);
    block.count = count;
    block.channels = std::move(copied);
    queue_.push_back(std::move(block));
    queueCv_.notify_one();
  } catch (...) {
    // Never silently drop IQ on callback exception: latch a noexcept fault flag
    // so process() guarantees an explicit epoch break and buffer clear even under OOM.
    callbackExceptions_.fetch_add(1, std::memory_order_relaxed);
    malformedCallbacks_.fetch_add(1, std::memory_order_relaxed);
    callbackFaultPending_.store(true, std::memory_order_release);
    try {
      std::lock_guard<std::mutex> lock(queueMutex_);
      pendingOverflowDiscontinuity_ = true;
    } catch (...) {}
    queueCv_.notify_one();
  }
}

void Cr8::clear_buffers(const std::vector<IqData*>& buffers, bool advanceProcessingEpoch) {
  for (auto* buffer : buffers) buffer->lock();
  for (auto* buffer : buffers) buffer->clear();
  if (advanceProcessingEpoch) advance_processing_epoch();
  for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) {
    (*it)->unlock();
  }
}

void Cr8::process(IqData* buffer1, IqData* buffer2) {
  process(std::vector<IqData*>{buffer1, buffer2});
}

void Cr8::process(const std::vector<IqData*>& buffers) {
  if (buffers.size() != channelCount_) {
    throw std::invalid_argument("Dragon Labs CR-8 buffers must match configured channel count");
  }
  for (auto* buffer : buffers) {
    if (!buffer) {
      throw std::invalid_argument("Dragon Labs CR-8 received null IqData buffer");
    }
  }

  uint64_t myStopGen = 0;
  {
    std::lock_guard<std::mutex> lock(queueMutex_);
    myStopGen = stopGeneration_.load(std::memory_order_acquire);
    if (queueStopped_) {
      return;
    }
  }

  while (true) {
    QueuedBlock item;
    bool faultBreak = false;
    uint64_t dequeuedGen = 0;
    std::string serialSnapshot;
    {
      std::unique_lock<std::mutex> lock(queueMutex_);
      queueCv_.wait(lock, [&] {
        return !queue_.empty() || queueStopped_ ||
          stopGeneration_.load(std::memory_order_acquire) != myStopGen ||
          callbackFaultPending_.load(std::memory_order_acquire);
      });
      if (queueStopped_ || stopGeneration_.load(std::memory_order_acquire) != myStopGen) {
        break;
      }
      if (callbackFaultPending_.exchange(false, std::memory_order_acq_rel)) {
        pendingOverflowDiscontinuity_ = false;
        recycle_data_blocks_locked();
        faultBreak = true;
        dequeuedGen = activeSessionGeneration_.load(std::memory_order_acquire);
      } else if (queue_.empty()) {
        continue;
      } else {
        item = std::move(queue_.front());
        queue_.pop_front();
        dequeuedGen = item.sessionGeneration;
        serialSnapshot = queueSerialSnapshot_;
      }
    }

    if (faultBreak) {
      for (auto* buffer : buffers) buffer->lock();
      std::unique_lock<std::mutex> pubLock(publishMutex_);
      if (stopGeneration_.load(std::memory_order_acquire) != myStopGen ||
          dequeuedGen != activeSessionGeneration_.load(std::memory_order_acquire)) {
        pubLock.unlock();
        for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
        break;
      }
      for (auto* buffer : buffers) buffer->clear();
      advance_processing_epoch();
      samplePositionAvailable_.store(false, std::memory_order_release);
      sampleEpoch_.fetch_add(1, std::memory_order_acq_rel);
      nextEpochSample_.store(0, std::memory_order_release);
      for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
      discontinuities_.fetch_add(1, std::memory_order_relaxed);
      recording_epoch_discontinuity("Dragon Labs CR-8 callback exception; epoch invalidated", false);
      continue;
    }

    if (item.isDiscontinuity) {
      for (auto* buffer : buffers) buffer->lock();
      std::unique_lock<std::mutex> pubLock(publishMutex_);
      if (stopGeneration_.load(std::memory_order_acquire) != myStopGen ||
          dequeuedGen != activeSessionGeneration_.load(std::memory_order_acquire)) {
        pubLock.unlock();
        for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
        break;
      }
      for (auto* buffer : buffers) buffer->clear();
      advance_processing_epoch();
      samplePositionAvailable_.store(false, std::memory_order_release);
      if (!item.epochAlreadyAdvanced) {
        sampleEpoch_.fetch_add(1, std::memory_order_acq_rel);
      }
      nextEpochSample_.store(0, std::memory_order_release);
      for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
      discontinuities_.fetch_add(1, std::memory_order_relaxed);
      recording_epoch_discontinuity(item.discontinuityReason, false);
      continue;
    }

    if (item.count == 0 || item.channels.size() != channelCount_) {
      continue;
    }

    bool overflow = false;
    bool staleGeneration = false;
    uint64_t blockFirstSample = 0;
    uint64_t blockEpoch = 0;
    for (auto* buffer : buffers) buffer->lock();
    {
      // Generation fence: acquire publishMutex_ AFTER buffers[] (matching the global
      // lock DAG) so stop()/start() cannot advance sampleEpoch_ or reset nextEpochSample_
      // while a valid publish+record is in progress, and any block dequeued before stop()
      // is discarded without publishing, recording, or mutating epoch/sample counters.
      std::unique_lock<std::mutex> pubLock(publishMutex_);
      if (stopGeneration_.load(std::memory_order_acquire) != myStopGen ||
          dequeuedGen != activeSessionGeneration_.load(std::memory_order_acquire)) {
        staleGeneration = true;
        pubLock.unlock();
        for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
      } else {
        for (auto* buffer : buffers) {
          if (item.count > static_cast<std::size_t>(buffer->get_n() - buffer->get_length())) {
            overflow = true;
            break;
          }
        }
        if (overflow) {
          for (auto* buffer : buffers) buffer->clear();
          advance_processing_epoch();
          samplePositionAvailable_.store(false, std::memory_order_release);
          sampleEpoch_.fetch_add(1, std::memory_order_acq_rel);
          nextEpochSample_.store(0, std::memory_order_release);
          for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();

          fifoOverflows_.fetch_add(1, std::memory_order_relaxed);
          discontinuities_.fetch_add(1, std::memory_order_relaxed);
          recording_epoch_discontinuity("Dragon Labs CR-8 capture FIFO overflow", false);
        } else {
          blockEpoch = sampleEpoch_.load(std::memory_order_acquire);
          blockFirstSample = nextEpochSample_.load(std::memory_order_relaxed);
          for (std::size_t ch = 0; ch < channelCount_; ++ch) {
            buffers[ch]->append_unlocked(item.channels[ch]);
          }
          if (blockFirstSample > std::numeric_limits<uint64_t>::max() - item.count) {
            for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();
            throw std::overflow_error("Dragon Labs CR-8 sample counter exhausted");
          }
          nextEpochSample_.store(blockFirstSample + item.count, std::memory_order_release);
          samplePositionAvailable_.store(true, std::memory_order_release);
          for (auto it = buffers.rbegin(); it != buffers.rend(); ++it) (*it)->unlock();

          samplesPublished_.fetch_add(static_cast<uint64_t>(item.count), std::memory_order_relaxed);
          Source::SampleTimePosition startPos{
            true, blockEpoch, blockFirstSample, -1, fs,
            settings_.clockSource, "cr8_libdlcr_unattested_host_callback_counter",
            "Dragon Labs CR-8", serialSnapshot};
          record_block(item.channels, startPos);
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(queueMutex_);
      if (freePool_.size() < settings_.ringBlocks) {
        freePool_.push_back(std::move(item.channels));
      }
    }
    if (staleGeneration) {
      break;
    }
  }
}

std::shared_ptr<const Cr8::SessionProvenanceSnapshot> Cr8::load_provenance_snapshot() const {
  std::lock_guard<std::mutex> lock(provenanceMutex_);
  return provenanceSnapshot_;
}

Source::SampleTimePosition Cr8::sample_time_position() const {
  const auto snap = load_provenance_snapshot();
  return {
    samplePositionAvailable_.load(std::memory_order_acquire),
    sampleEpoch_.load(std::memory_order_acquire),
    nextEpochSample_.load(std::memory_order_acquire),
    -1,
    fs,
    settings_.clockSource,
    "cr8_libdlcr_unattested_host_callback_counter",
    "Dragon Labs CR-8",
    snap ? snap->serial : std::string{}
  };
}

std::string Cr8::recording_provenance_json() const {
  const auto snap = load_provenance_snapshot();
  const std::string serial = snap ? snap->serial : std::string{};
  const bool devInfoAvail = snap ? snap->devInfoAvailable : false;
  rapidjson::Document doc(rapidjson::kObjectType);
  auto& a = doc.GetAllocator();
  doc.AddMember("schema", "vectorwarp-cr8-recording-details-v1", a);
  doc.AddMember("receiver", "Cr8", a);
  doc.AddMember("label", "Dragon Labs CR-8", a);
  doc.AddMember("backend", "libdlcr", a);
  doc.AddMember("notice", rapidjson::Value(CR8_EXPERIMENTAL_NOTICE, a), a);
  doc.AddMember("experimental", true, a);
  doc.AddMember("hardwareQualified", false, a);
  doc.AddMember("channels", static_cast<uint64_t>(channelCount_), a);
  doc.AddMember("configuredSampleRateHz", static_cast<uint64_t>(fs), a);
  doc.AddMember("headerDeclaredSampleRateHz", api_.declaredSampleRateHz, a);
  doc.AddMember("sampleRateReadbackAvailable", false, a);
  doc.AddMember("clockSource", rapidjson::Value(settings_.clockSource.c_str(), a), a);
  doc.AddMember("coherentModeRequested", settings_.requireCoherent, a);
  doc.AddMember("calibrationVerified", false, a);
  doc.AddMember("continuityAttested", false, a);
  doc.AddMember("gainReadbackAvailable", false, a);
  doc.AddMember("serial", rapidjson::Value(serial.c_str(), a), a);
  doc.AddMember("devInfoAvailable", devInfoAvail, a);
  const auto stats = telemetry();
  doc.AddMember("driverReportedDrops", stats.driverReportedDrops, a);
  doc.AddMember("ringOverflows", stats.ringOverflows, a);
  doc.AddMember("fifoOverflows", stats.fifoOverflows, a);
  doc.AddMember("discontinuities", stats.discontinuities, a);
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  doc.Accept(writer);
  return {buf.GetString(), buf.GetSize()};
}

std::string Cr8::startup_receipt_json() const {
  std::lock_guard<std::mutex> lock(controlMutex_);
  if (!startupReceiptJson_.empty()) return startupReceiptJson_;
  return build_startup_receipt_json(
    resolvedSerial_, devInfo_, devInfoAvailable_, channelCount_, fc, fs, settings_, api_);
}

std::string Cr8::health_json() const {
  const auto stats = telemetry();
  rapidjson::Document doc(rapidjson::kObjectType);
  auto& a = doc.GetAllocator();
  doc.AddMember("schema", "vectorwarp-cr8-health-v1", a);
  doc.AddMember("receiver", "Cr8", a);
  doc.AddMember("experimental", true, a);
  doc.AddMember("hardwareQualified", false, a);
  doc.AddMember("running", running_.load(std::memory_order_acquire), a);
  doc.AddMember("callbacksReceived", stats.callbacksReceived, a);
  doc.AddMember("samplesReceivedPerChannel", stats.samplesReceivedPerChannel, a);
  doc.AddMember("samplesPublishedPerChannel", stats.samplesPublishedPerChannel, a);
  doc.AddMember("driverReportedDrops", stats.driverReportedDrops, a);
  doc.AddMember("ringOverflows", stats.ringOverflows, a);
  doc.AddMember("fifoOverflows", stats.fifoOverflows, a);
  doc.AddMember("malformedCallbacks", stats.malformedCallbacks, a);
  doc.AddMember("callbackExceptions", stats.callbackExceptions, a);
  doc.AddMember("retuneStaleDropped", stats.retuneStaleDropped, a);
  doc.AddMember("discontinuities", stats.discontinuities, a);
  doc.AddMember("retunes", stats.retunes, a);
  doc.AddMember("resets", stats.resets, a);
  doc.AddMember("currentEpoch", stats.currentEpoch, a);
  doc.AddMember("continuityAttested", false, a);
  doc.AddMember("calibrationVerified", false, a);
  rapidjson::StringBuffer buf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buf);
  doc.Accept(writer);
  return {buf.GetString(), buf.GetSize()};
}

Cr8::Telemetry Cr8::telemetry() const {
  return {
    callbacksReceived_.load(std::memory_order_relaxed),
    samplesReceived_.load(std::memory_order_relaxed),
    samplesPublished_.load(std::memory_order_relaxed),
    driverReportedDrops_.load(std::memory_order_relaxed),
    ringOverflows_.load(std::memory_order_relaxed),
    fifoOverflows_.load(std::memory_order_relaxed),
    malformedCallbacks_.load(std::memory_order_relaxed),
    callbackExceptions_.load(std::memory_order_relaxed),
    retuneStaleDropped_.load(std::memory_order_relaxed),
    discontinuities_.load(std::memory_order_relaxed),
    retunes_.load(std::memory_order_relaxed),
    resets_.load(std::memory_order_relaxed),
    sampleEpoch_.load(std::memory_order_acquire)
  };
}
