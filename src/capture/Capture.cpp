#include "Capture.h"
#include "kraken/Kraken.h"
#include "capture/PairedCpiSource.h"
#include <iostream>
#include <thread>
#include <csignal>
#include <cmath>
#include <limits>
#include <httplib.h>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

extern volatile sig_atomic_t STOP_SIGNAL;

// constants
const std::string Capture::VALID_TYPE[6] = {"RspDuo", "Usrp", "HackRF", "Kraken", "Cr8", "NetworkIQ"};

// constructor
Capture::Capture(std::string _type, uint32_t _fs, uint32_t _fc, std::string _path)
{
  static std::atomic<uint64_t> nextSession{0};
  liveSessionId = nextSession.fetch_add(1, std::memory_order_relaxed) + 1;
  type = _type;
  fs = _fs;
  fc = _fc;
  path = _path;
  replay = false;
  saveIq = false;
}

void Capture::configure_aircraft_clips(bool enabled, double preSeconds,
    double postSeconds) {
  if (replay || !enabled) return;
  if (!std::isfinite(preSeconds) || !std::isfinite(postSeconds) ||
      preSeconds < 0 || postSeconds < 0 || preSeconds + postSeconds <= 0 ||
      preSeconds + postSeconds > 10)
    throw std::invalid_argument("Invalid capture.aircraft_clips duration");
  automaticClips = true;
  // Queue coalescing may legally expand either side of the configured base
  // window up to the native ten-second cap.
  clipPreSeconds = 10;
  clipMaximumSeconds = 10;
}

Capture::SamplePosition Capture::live_sample_position() const
{
  if (replay) {
    std::lock_guard<std::mutex> lock(statusMutex);
    const auto& value=replayProgress.provenance;
    // A native MCHT clip can carry a continuous receiver epoch/sample range
    // even when it intentionally lacks exact bounded UTC or a portable v2
    // provenance contract. Do not discard that relative source clock.
    if (!value.contractValid && !value.sourceSampleAvailable) return {};
    const uint64_t base=value.sourceSampleAvailable ? value.sourceFirstSample : 0;
    const uint64_t queuedSamples = replayQueuedSamples.load(std::memory_order_acquire);
    if (queuedSamples>UINT64_MAX-base || replayProgress.generation>UINT64_MAX-value.epoch) return {};
    return {true,value.epoch+replayProgress.generation,base+queuedSamples,0,0,0,0,0,
      value.deviceTimeEpochTick,replayProgress.sampleRate,value.clockSource,
      value.deviceTimeSource,value.motherboard,value.subdevices};
  }
  if (!sourceReady.load(std::memory_order_acquire)) return {};
  const auto* kraken = dynamic_cast<const Kraken*>(device.get());
  if (kraken) {
    const auto value = kraken->sample_position();
    SamplePosition result;
    result.available = value.available;
    result.epoch = value.epoch;
    result.nextSample = value.nextSample;
    result.epochEstimateNanoseconds = value.epochEstimateNanoseconds;
    result.hostReceiptResidualNanoseconds = value.hostReceiptResidualNanoseconds;
    result.hostReceiptMaximumResidualNanoseconds = value.hostReceiptMaximumResidualNanoseconds;
    result.hostReceiptDriftPpm = value.hostReceiptDriftPpm;
    result.hostReceiptAnchors = value.hostReceiptAnchors;
    return result;
  }
  if (!device) return {};
  const auto value = device->sample_time_position();
  return {value.available, value.epoch, value.nextSample, 0,0,0,0,0,
    value.deviceTimeEpochTick, value.sampleRate, value.clockSource,
    value.timeSource, value.motherboard, value.subdevices};
}

std::vector<double> Capture::input_gain_db() const
{
  if(replay){std::lock_guard<std::mutex> lock(statusMutex);
    return replayProgress.provenance.perChannelGainDb;}
  if (!sourceReady.load(std::memory_order_acquire)) return {};
  return device ? device->recording_applied_gain_db() : std::vector<double>{};
}

std::shared_ptr<const blah2::LiveAcquisitionIdentity> Capture::live_acquisition_identity(
    uint64_t expectedGeneration, uint64_t captureEpoch,
    uint64_t firstSample, uint64_t endSample) const try
{
  if (replay || !sourceReady.load(std::memory_order_acquire) || !device ||
      !liveSessionId || endSample <= firstSample || !fs ||
      input_generation() != expectedGeneration) return {};
  const auto before = live_sample_position();
  if (!before.available || before.epoch != captureEpoch || before.nextSample < endSample)
    return {};
  const auto metadata = device->live_acquisition_metadata();
  const auto after = live_sample_position();
  if (input_generation() != expectedGeneration || !after.available ||
      after.epoch != captureEpoch || after.nextSample < before.nextSample ||
      (before.sampleRate && before.sampleRate != fs) ||
      (after.sampleRate && after.sampleRate != fs)) return {};
  return std::make_shared<const blah2::LiveAcquisitionIdentity>(blah2::LiveAcquisitionIdentity{
    liveSessionId, expectedGeneration, captureEpoch, firstSample, endSample, fc, fs, metadata});
}
catch (...) { return {}; } // Optional evidence cannot stop ordinary radar.

uint64_t Capture::input_generation() const
{
  if (replay) return replayGeneration.load(std::memory_order_acquire);
  if (!sourceReady.load(std::memory_order_acquire)) return 0;
  return device ? device->processing_epoch() : 0;
}

void Capture::process(IqData *buffer1, IqData *buffer2, c4::yml::NodeRef config, 
  std::string ip_capture, uint16_t port_capture)
{
  process(std::vector<IqData *>{buffer1, buffer2}, config, ip_capture,
    port_capture);
}

void Capture::process(const std::vector<IqData *>& buffers,
  c4::yml::NodeRef config, std::string ip_capture, uint16_t port_capture,
  uint32_t frameSamples)
{
  std::cout << (replay ? "Opening recording" : "Setting up device " + type) << std::endl;
  // Playback never constructs or initializes a physical receiver.
  if (!replay) {
    try {
      device = factory_source(type, config, buffers.size());
      if (!device) throw std::runtime_error("Capture backend is unavailable in this build");
      device->set_recording_context(recordingContext);
      if (automaticClips && type != "Kraken")
        device->configure_portable_clips(clipPreSeconds, clipMaximumSeconds);
      if (pairedCpiQueue) {
        if (auto* paired = dynamic_cast<PairedCpiSource*>(device.get())) {
          paired->set_paired_cpi_queue(pairedCpiQueue);
          pairedCpiQueueActive.store(true);
        } else {
          std::cerr << "RSPduo paired CPI queue unavailable in this receiver module; using FIFO capture\n";
        }
      }
      sourceReady.store(true, std::memory_order_release);
    } catch (const std::exception& error) {
      processing_error(error.what());
      request_input_failure();
    }
  }
  std::thread control([&] {
    httplib::Client cli("http://" + ip_capture + ":" + std::to_string(port_capture));
    cli.set_connection_timeout(0, 250000);
    cli.set_read_timeout(0, 500000);
    cli.set_write_timeout(0, 500000);
    bool deviceStopped = false;
    bool haveRecordingRevision = false;
    uint64_t recordingRevision = 0;
    auto applyRecordingRequest = [&](bool requested, uint64_t revision,
                                     bool revisioned) {
      const bool changed = revisioned ?
        (!haveRecordingRevision || revision != recordingRevision) : requested != saveIq;
      if (!changed) return;
      try {
        // A distinct revision is a distinct capture request, even when its
        // boolean value is unchanged: acknowledge it only after re-opening.
        if (saveIq) device->close_file();
        saveIq = requested;
        if (saveIq) device->open_file();
      } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
      if (revisioned) {
        haveRecordingRevision = true;
        recordingRevision = revision;
        std::lock_guard<std::mutex> lock(statusMutex);
        recordingRequestId = revision;
      }
    };
    auto applyClipRequest = [&](const rapidjson::Value& clip) {
      if (!clip.IsObject() || !clip.HasMember("pending") ||
          !clip["pending"].IsBool() || !clip["pending"].GetBool() ||
          !clip.HasMember("clipRevision") || !clip["clipRevision"].IsUint64() ||
          clip["clipRevision"].GetUint64() == 0)
        return;
      blah2::IqClipRequest value;
      value.revision = clip["clipRevision"].GetUint64();
      const auto integer_time = [&](const char* name, int64_t& output) {
        if (!clip.HasMember(name) || !clip[name].IsNumber()) return false;
        const double number = clip[name].GetDouble();
        if (!std::isfinite(number) || number < 0 ||
            number >= static_cast<double>(std::numeric_limits<int64_t>::max()) ||
            std::floor(number) != number)
          return false;
        output = static_cast<int64_t>(number);
        return true;
      };
      const auto ids = [&](const char* name, std::vector<std::string>& output) {
        if (!clip.HasMember(name) || !clip[name].IsArray()) return false;
        for (const auto& item : clip[name].GetArray()) {
          if (!item.IsString()) return false;
          output.emplace_back(item.GetString(), item.GetStringLength());
        }
        return true;
      };
      if (!integer_time("requestedEventTime", value.requestedEventTimeMs) ||
          !integer_time("windowStart", value.windowStartMs) ||
          !integer_time("windowEnd", value.windowEndMs) ||
          !ids("eventIds", value.eventIds) || !ids("passIds", value.passIds)) {
        std::lock_guard<std::mutex> lock(statusMutex);
        unsupportedClipRevision = value.revision;
        unsupportedClipError = "Invalid clip request from capture API";
        return;
      }
      if (automaticClips)
        device->request_clip(value);
      else {
        std::lock_guard<std::mutex> lock(statusMutex);
        unsupportedClipRevision = value.revision;
        unsupportedClipError = "Automatic IQ clips are disabled";
      }
    };
    while (!stopping.load()) {
      if (STOP_SIGNAL) request_stop();
      if (device && inputStopped.load() && !deviceStopped) {
        try { device->stop(); }
        catch (const std::exception& error) { processing_error(error.what()); }
        try { device->close_file(); }
        catch (const std::exception& error) { processing_error(error.what()); }
        deviceStopped = true;
      }
      // Replay intentionally has no receiver. Poll its controls independently
      // while keeping recording/clip operations restricted to a live device.
      if ((replay || device) && !inputStopped.load()) {
        const auto request = cli.Get("/capture/request");
        if (request && request->status == 200) {
          rapidjson::Document payload;
          payload.Parse(request->body.c_str());
          if (!payload.HasParseError() && payload.IsObject()) {
            if (device && payload.HasMember("recording") &&
                payload["recording"].IsBool() && payload.HasMember("revision") &&
                payload["revision"].IsUint64()) {
              applyRecordingRequest(payload["recording"].GetBool(),
                payload["revision"].GetUint64(), true);
              if (payload.HasMember("clip")) applyClipRequest(payload["clip"]);
            }
            if (replay && payload.HasMember("replay") && payload["replay"].IsObject()) {
              const auto& command=payload["replay"];
              if(command.HasMember("revision")&&command["revision"].IsUint64()&&
                 command.HasMember("paused")&&command["paused"].IsBool()&&
                 command.HasMember("seekSample")&&command["seekSample"].IsUint64()) {
                replayControl.publish({command["paused"].GetBool(),
                  command["seekSample"].GetUint64(), command["revision"].GetUint64()});
              }
            }
          }
        } else if (device && request && request->status == 404) {
          const auto legacy = cli.Get("/capture");
          if (legacy && legacy->status == 200 &&
              (legacy->body == "true" || legacy->body == "false"))
            applyRecordingRequest(legacy->body == "true", 0, false);
        }
      }
      if (device && !inputStopped.load()) device->service_recording();
      cli.Post("/api/processor/status", status_json(), "application/json");
      for (unsigned i=0; i<25 && !stopping.load() && !STOP_SIGNAL; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    if (device && !deviceStopped) {
      try { device->stop(); }
      catch (const std::exception& error) { processing_error(error.what()); }
      try { device->close_file(); } catch (const std::exception& error) { std::cerr << error.what() << '\n'; }
    }
  });
  try {
    if (replay) {
      replayOptions.receiver = type; replayOptions.channels = buffers.size();
      replayOptions.sampleRate = fs; replayOptions.frequency = fc;
      blah2::ReplayPlayer player;
      player.run(file, replayOptions, buffers, frameSamples, loop, inputStopped,
        [&](const blah2::ReplayProgress& value) {
          std::lock_guard<std::mutex> lock(statusMutex);
          replayProgress = value; replayGeneration.store(value.generation);
        }, [&] { return processingBusy.load(); }, [&] {
          return replayControl.snapshot();
        }, true, [&](uint64_t samples) {
          replayQueuedSamples.store(samples, std::memory_order_release);
        }, std::move(preopenedReplayReader));
    } else if (device) {
      device->start();
      device->process(buffers);
      if (!stopping.load()) {
        processing_error("Live receiver stopped unexpectedly");
        request_input_failure();
      }
    }
  } catch (const std::exception& error) {
    processing_failure_or_stop(error.what());
  }
  if (pairedCpiQueueActive.exchange(false) && pairedCpiQueue)
    pairedCpiQueue->close();
  // Keep status available at EOF or after an input error. The browser can show
  // what happened and restart with corrected settings instead of losing the API.
  control.join();

  // The receiver and its callbacks have stopped, and the receive-loop error
  // handler has completed. Publish the cumulative overflow counts once more
  // so drops or callback faults after the final CPI cannot disappear at exit.
  // The processing thread may still drain queues: lock in channel order, as
  // BufferLocks and the receiver do, and release before status/HTTP operations.
  try {
    std::vector<uint64_t> backlog, dropped;
    backlog.reserve(buffers.size());
    dropped.reserve(buffers.size());
    {
      std::vector<std::unique_lock<IqData>> locks;
      locks.reserve(buffers.size());
      for (auto* buffer : buffers) locks.emplace_back(*buffer);
      for (auto* buffer : buffers) {
        backlog.push_back(buffer->get_length());
        dropped.push_back(buffer->get_dropped_samples());
      }
    }
    if (pairedCpiQueue) {
      const auto queue = pairedCpiQueue->stats();
      if (queue.published || queue.discardedSamples || queue.trailingSamples || queue.discontinuities) {
        const uint64_t queued = uint64_t(pairedCpiQueue->backlog_samples());
        backlog.assign(buffers.size(), queued);
        dropped.assign(buffers.size(), queue.discardedSamples);
      }
    }
    rapidjson::Document finalStatus;
    finalStatus.Parse(status_json().c_str());
    if (finalStatus.HasParseError() || !finalStatus.IsObject())
      throw std::runtime_error("Could not serialize final capture status");
    auto& allocator = finalStatus.GetAllocator();
    rapidjson::Value backlogJson(rapidjson::kArrayType), droppedJson(rapidjson::kArrayType);
    for (uint64_t value : backlog) backlogJson.PushBack(value, allocator);
    for (uint64_t value : dropped) droppedJson.PushBack(value, allocator);
    finalStatus.AddMember("captureStopped", true, allocator);
    finalStatus.AddMember("captureBacklogSamples", backlogJson, allocator);
    finalStatus.AddMember("captureDroppedSamples", droppedJson, allocator);
    rapidjson::StringBuffer body;
    rapidjson::Writer<rapidjson::StringBuffer> writer(body);
    finalStatus.Accept(writer);
    httplib::Client finalClient("http://" + ip_capture + ":" + std::to_string(port_capture));
    finalClient.set_connection_timeout(0, 250000);
    finalClient.set_read_timeout(0, 500000);
    finalClient.set_write_timeout(0, 500000);
    finalClient.Post("/api/processor/status", body.GetString(), "application/json");
  } catch (const std::exception& error) {
    // A missing telemetry peer must not replace the receiver's actual error
    // or prevent shutdown. Qualification requires receipt of this final post.
    std::cerr << "Final capture status: " << error.what() << '\n';
  }
}

void Capture::processing_error(const std::string& error) {
  std::lock_guard<std::mutex> lock(statusMutex);
  captureError = error;
  std::cerr << "Radar input: " << error << '\n';
}

bool Capture::publish_status(const std::string& ip, uint16_t port) const {
  const auto deadline = std::chrono::steady_clock::now() +
    std::chrono::seconds(2);
  do {
    httplib::Client client("http://" + ip + ":" + std::to_string(port));
    client.set_connection_timeout(0, 250000);
    client.set_read_timeout(0, 500000);
    client.set_write_timeout(0, 500000);
    const auto response = client.Post("/api/processor/status", status_json(),
      "application/json");
    if (response && response->status >= 200 && response->status < 300)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

void Capture::processing_failure_or_stop(const std::string& error) {
  if (STOP_SIGNAL) {
    request_stop();
    return;
  }
  processing_error(error);
  request_input_failure();
}

std::string Capture::status_json() const {
  std::lock_guard<std::mutex> lock(statusMutex);
  rapidjson::Document document(rapidjson::kObjectType);
  auto& a = document.GetAllocator();
  auto text = [&](const char* name,const std::string& value) {
    document.AddMember(rapidjson::Value(name,a),rapidjson::Value(value.c_str(),a),a);
  };
  text("input",replay ? "replay" : "live"); text("receiver",type);
  text("state",captureError.empty() ? (replay ? replayProgress.state : "live") : "error");
  text("error",captureError); text("file",replay ? file : "");
  document.AddMember("sampleRate",fs,a); document.AddMember("frequency",fc,a);
  document.AddMember("positionSamples",replayProgress.samples,a);
  document.AddMember("totalSamples",replayProgress.total,a);
  document.AddMember("loops",replayProgress.loops,a);
  document.AddMember("trailingSamples",replayProgress.trailingSamples,a);
  document.AddMember("replayControlsAvailable", replay && captureError.empty() &&
    !inputStopped.load() && replayProgress.controlsAvailable, a);
  rapidjson::Value provenance(rapidjson::kObjectType);
  provenance.AddMember("present",replayProgress.provenance.present,a);
  provenance.AddMember("contractValid",replayProgress.provenance.contractValid,a);
  provenance.AddMember("legacy",replayProgress.provenance.legacy,a);
  provenance.AddMember("decisionGrade",replayProgress.provenance.decisionGrade,a);
  provenance.AddMember("exactTime",replayProgress.provenance.exactTime,a);
  provenance.AddMember("uncertaintyBounded",replayProgress.provenance.uncertaintyBounded,a);
  provenance.AddMember("configurationFingerprintValid",replayProgress.provenance.configurationFingerprintValid,a);
  provenance.AddMember("codeFingerprintMatches",replayProgress.provenance.codeFingerprintMatches,a);
  provenance.AddMember("acquisitionIntegrityValid",replayProgress.provenance.acquisitionIntegrityValid,a);
  provenance.AddMember("acquisitionHashTrusted",replayProgress.provenance.acquisitionHashTrusted,a);
  provenance.AddMember("exactAcquisition",replayProgress.provenance.exactAcquisition,a);
  provenance.AddMember("geographicSitesAvailable",replayProgress.provenance.geographicSitesAvailable,a);
  provenance.AddMember("geographicSitesReason",rapidjson::Value(replayProgress.provenance.geographicSitesReason.c_str(),a),a);
  rapidjson::Document sites;
  sites.Parse<rapidjson::kParseFullPrecisionFlag>(replayProgress.provenance.geographicSitesAvailable ?
    replayProgress.provenance.acquisitionContext.geographicSitesJson.c_str() : "null");
  rapidjson::Value sitesValue; sitesValue.CopyFrom(sites,a);
  provenance.AddMember("geographicSites",sitesValue,a);
  provenance.AddMember("gainProvenance",rapidjson::Value(replayProgress.provenance.gainProvenance.c_str(),a),a);
  provenance.AddMember("acquisitionReason",rapidjson::Value(replayProgress.provenance.acquisitionReason.c_str(),a),a);
  provenance.AddMember("recordingSha256",rapidjson::Value(replayProgress.provenance.recordingSha256.c_str(),a),a);
  provenance.AddMember("acquisitionSha256",rapidjson::Value(replayProgress.provenance.acquisitionSha256.c_str(),a),a);
  provenance.AddMember("schema",rapidjson::Value(replayProgress.provenance.schema.c_str(),a),a);
  provenance.AddMember("backend",rapidjson::Value(replayProgress.provenance.backend.c_str(),a),a);
  provenance.AddMember("timeSource",rapidjson::Value(replayProgress.provenance.timeSource.c_str(),a),a);
  provenance.AddMember("reason",rapidjson::Value(replayProgress.provenance.reason.c_str(),a),a);
  document.AddMember("replayProvenance",provenance,a);
  const bool receiverReady = sourceReady.load(std::memory_order_acquire);
  const auto recording = receiverReady && device ? device->recording_status() : Source::RecordingStatus{};
  document.AddMember("recording",recording.active,a);
  document.AddMember("recordingResumePending",recording.resumePending,a);
  text("recordingFile",recording.file); text("recordingError",recording.error);
  document.AddMember("recordedSamples",recording.samples,a);
  document.AddMember("recordingRequestId",recordingRequestId,a);
  blah2::IqClipStatus clip;
  if (receiverReady && device) clip = device->clip_status();
  if (unsupportedClipRevision > clip.revision)
    clip = {unsupportedClipRevision, true, {}, unsupportedClipError, 0};
  if (clip.terminal && clip.revision) {
    document.AddMember("clipRevision", clip.revision, a);
    text("clipError", clip.error);
    text("clipFile", clip.file);
    document.AddMember("clipSamples", clip.samples, a);
  }
  if (pairedCpiQueue) {
    const auto queue = pairedCpiQueue->stats();
    document.AddMember("pairedCpiQueue", pairedCpiQueueActive.load(), a);
    document.AddMember("pairedCpiBacklogSamples", uint64_t(pairedCpiQueue->backlog_samples()), a);
    document.AddMember("pairedCpiDropped", queue.discardedSamples, a);
    document.AddMember("pairedCpiTrailingSamples", queue.trailingSamples, a);
  }
  if ((type == "RspDuo" || type == "Usrp" || type == "HackRF" || type == "Cr8" || network_input()) &&
      receiverReady && device) {
    const auto receiptJson = blah2::receiver_startup_receipt(device);
    rapidjson::Document receipt;
    receipt.Parse(receiptJson.c_str());
    if (!receipt.HasParseError() && receipt.IsObject()) {
      rapidjson::Value copied;
      copied.CopyFrom(receipt, a);
      document.AddMember("receiverStartup", copied, a);
    }
    const auto healthJson = blah2::receiver_health(device);
    rapidjson::Document health;
    health.Parse(healthJson.c_str());
    if (!health.HasParseError() && health.IsObject()) {
      rapidjson::Value copied;
      copied.CopyFrom(health, a);
      document.AddMember("receiverHealth", copied, a);
    }
  }
  rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  document.Accept(writer); return buffer.GetString();
}

blah2::ReceiverSource Capture::factory_source(const std::string& type,
  c4::yml::NodeRef config, std::size_t channelCount)
{
    if (type == VALID_TYPE[3])
    {
      std::string heimdallHost = "127.0.0.1";
      uint16_t heimdallPort = 8091;
      if (config.has_child("heimdall"))
      {
        config["heimdall"]["host"] >> heimdallHost;
        config["heimdall"]["port"] >> heimdallPort;
      }
      return blah2::ReceiverSource(new Kraken(type, fc, fs, path, &saveIq,
        channelCount, heimdallHost, heimdallPort));
    }

    Blah2ReceiverConfig settings;
    settings.frequency = fc;
    settings.sampleRate = fs;
    settings.channels = channelCount;
    settings.recordingPath = path.c_str();
    settings.saveIq = &saveIq;
    // Adapter constructors copy these strings during the synchronous call.
    std::string address, subdev, timingSource = "internal", antenna[2], serial[2], rspduoSerial;
    std::string cr8Serial, cr8ClockSource = "internal";
    if (type == VALID_TYPE[5]) {
      config["endpoint"] >> address;
      settings.address = address.c_str();
    }
    else if (type == VALID_TYPE[0])
    {
        if (config.has_child("serial")) config["serial"] >> rspduoSerial;
        settings.rspduoSerial = rspduoSerial.c_str();
        bool dabNotch, rfNotch;
        config["agcSetPoint"] >> settings.agcSetPoint;
        config["bandwidthNumber"] >> settings.bandwidthNumber;
        config["gainReduction"][0] >> settings.gainReduction[0];
        config["gainReduction"][1] >> settings.gainReduction[1];
        config["lnaState"] >> settings.lnaState;
        config["dabNotch"] >> dabNotch;
        config["rfNotch"] >> rfNotch;
        settings.dabNotch = dabNotch;
        settings.rfNotch = rfNotch;
    }
    else if (type == VALID_TYPE[1])
    {
        config["address"] >> address;
        config["subdev"] >> subdev;
        if (config.has_child("timing_source")) config["timing_source"] >> timingSource;
        settings.address = address.c_str();
        settings.subdev = subdev.c_str();
        settings.timingSource = timingSource.c_str();
        for (unsigned i = 0; i < 2; ++i) {
          config["antenna"][i] >> antenna[i];
          settings.antenna[i] = antenna[i].c_str();
          config["gain"][i] >> settings.gain[i];
        }
    }
    else if (type == VALID_TYPE[2])
    {
      for (unsigned i = 0; i < 2; ++i) {
        bool ampEnable;
        config["serial"][i] >> serial[i];
        settings.serial[i] = serial[i].c_str();
        config["gain_lna"][i] >> settings.gainLna[i];
        config["gain_vga"][i] >> settings.gainVga[i];
        config["amp_enable"][i] >> ampEnable;
        settings.ampEnable[i] = ampEnable;
      }
    }
    else if (type == VALID_TYPE[4])
    {
      if (config.has_child("serial")) config["serial"] >> cr8Serial;
      if (config.has_child("cr8")) {
        const auto cr8 = config["cr8"];
        if (cr8.has_child("clock_source")) cr8["clock_source"] >> cr8ClockSource;
        if (cr8.has_child("gain_lna") && cr8.has_child("gain_mixer") &&
            cr8.has_child("gain_vga")) {
          settings.cr8UseStageGains = 1;
          cr8["gain_lna"] >> settings.cr8GainLna;
          cr8["gain_mixer"] >> settings.cr8GainMixer;
          cr8["gain_vga"] >> settings.cr8GainVga;
        } else if (cr8.has_child("gain")) {
          settings.cr8UseStageGains = 0;
          cr8["gain"] >> settings.cr8Gain;
        }
        if (cr8.has_child("callback_buffer_samples")) {
          cr8["callback_buffer_samples"] >> settings.cr8CallbackSamples;
        }
      }
      settings.cr8Serial = cr8Serial.c_str();
      settings.cr8ClockSource = cr8ClockSource.c_str();
    }
    return blah2::load_receiver(type, settings);
}

void Capture::set_replay(bool _loop, std::string _file, std::string format,
    uint32_t legacyBlockSamples, std::string provenanceMode,
    uint64_t startSample, bool unpaced)
{
  replay = true;
  loop = _loop;
  file = _file;
  replayOptions.format = std::move(format);
  replayOptions.legacyBlockSamples = legacyBlockSamples;
  replayOptions.provenanceMode = std::move(provenanceMode);
  replayOptions.unpaced = unpaced;
  // Seed the mailbox before playback starts. The player observes revision 1
  // before exposing any samples, so a bounded replay can begin on an exact
  // historical CPI boundary without a startup/control-thread race.
  if (startSample) replayControl.publish({false, startSample, 1});
}
