#include "capture/ProcessingTopology.h"
#include "capture/Recording.h"
#include "capture/cr8/Cr8.h"
#include "data/IqData.h"
#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/WienerHopf.h"
#include "process/fusion/CoherentBeamBank.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <rapidjson/document.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace blah2 {
struct Cr8TestAccess {
  static void inject_next_callback_exception(Cr8& cr8) {
    cr8.testForceCallbackException_.store(true, std::memory_order_release);
  }
  static void set_copy_hook(Cr8& cr8, void (*hook)(void*), void* ctx) {
    std::lock_guard<std::mutex> lock(cr8.callbackStateMutex_);
    cr8.testCopyHook_ = hook;
    cr8.testCopyHookCtx_ = ctx;
  }
  static std::size_t queue_size(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.queueMutex_);
    return cr8.queue_.size();
  }
  static bool is_running(const Cr8& cr8) {
    return cr8.running_.load(std::memory_order_acquire);
  }
  static bool has_open_device(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.controlMutex_);
    return cr8.dev_ != nullptr;
  }
  static bool is_streaming(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.controlMutex_);
    return cr8.streaming_;
  }
  static bool is_queue_stopped(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.queueMutex_);
    return cr8.queueStopped_;
  }
  static bool front_is_discontinuity(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.queueMutex_);
    return !cr8.queue_.empty() && cr8.queue_.front().isDiscontinuity;
  }
  static uint64_t front_discontinuity_epoch(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.queueMutex_);
    return !cr8.queue_.empty() ? cr8.queue_.front().discontinuityEpoch : 0;
  }
  static std::string front_discontinuity_reason(const Cr8& cr8) {
    std::lock_guard<std::mutex> lock(cr8.queueMutex_);
    return !cr8.queue_.empty() ? cr8.queue_.front().discontinuityReason : std::string{};
  }
};
}  // namespace blah2

namespace {

constexpr double kPi = 3.14159265358979323846;

struct MockDlcrState {
  double declaredSampleRateHz = 12.5e6;
  int listReturnCount = 1;
  std::string deviceSerial = "CR8-MOCK-0001";
  int openReturn = 0;
  int enableChannelReturn = 0;
  int disableChannelReturn = 0;
  int setFreqReturn = 0;
  int setGainReturn = 0;
  int setClockReturn = 0;
  int startReturn = 0;

  std::mutex mtx;
  dlcr_callback_t callback = nullptr;
  void* ctx = nullptr;
  size_t requestedBufferSize = 0;
  dlcr_channel_t enabledMask = DLCR_CHAN_NONE;
  dlcr_clock_t clockSource = DLCR_CLOCK_INTERNAL;
  double lastFreqHz = 0.0;
  bool lastCoherent = false;
  int lastGain = -1;
  int lastLna = -1, lastMixer = -1, lastVga = -1;
  int enableCalls = 0;
  int disableCalls = 0;
  int setFreqCalls = 0;
  void (*setFreqHook)(void*) = nullptr;
  void* setFreqHookCtx = nullptr;
  void (*openHook)(void*) = nullptr;
  void* openHookCtx = nullptr;
  void (*startHook)(void*) = nullptr;
  void* startHookCtx = nullptr;
  void (*stopHook)(void*) = nullptr;
  void* stopHookCtx = nullptr;
  void (*closeHook)(void*) = nullptr;
  void* closeHookCtx = nullptr;
  int openCalls = 0;
  int startCalls = 0;
  int stopCalls = 0;
  int closeCalls = 0;
  bool opened = false;
  bool started = false;
};

struct MockDlcrDevice {
  MockDlcrState* state = nullptr;
};

MockDlcrState* gMockState = nullptr;

int mock_list_devices(dlcr_info_t** devices) {
  if (!gMockState) return -1;
  if (gMockState->listReturnCount <= 0) {
    *devices = nullptr;
    return gMockState->listReturnCount;
  }
  auto* arr = new dlcr_info_t[static_cast<std::size_t>(gMockState->listReturnCount)]{};
  std::strncpy(arr[0].serial, gMockState->deviceSerial.c_str(), DLCR_SERIAL_LEN);
  arr[0].serial[DLCR_SERIAL_LEN] = '\0';
  *devices = arr;
  return gMockState->listReturnCount;
}

void mock_free_device_list(dlcr_info_t* devices) {
  delete[] devices;
}

int mock_open(dlcr_t** dev, const char* /*serial*/) {
  if (!gMockState) return -1;
  void (*hook)(void*) = nullptr;
  void* hookCtx = nullptr;
  {
    std::lock_guard<std::mutex> lock(gMockState->mtx);
    if (gMockState->openReturn != 0) return gMockState->openReturn;
    gMockState->openCalls++;
    gMockState->opened = true;
    hook = gMockState->openHook;
    hookCtx = gMockState->openHookCtx;
  }
  if (hook) hook(hookCtx);
  auto* handle = new MockDlcrDevice{gMockState};
  *dev = reinterpret_cast<dlcr_t*>(handle);
  return 0;
}

void mock_close(dlcr_t* dev) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle) return;
  void (*hook)(void*) = nullptr;
  void* hookCtx = nullptr;
  if (handle->state) {
    std::lock_guard<std::mutex> lock(handle->state->mtx);
    hook = handle->state->closeHook;
    hookCtx = handle->state->closeHookCtx;
  }
  if (hook) hook(hookCtx);
  if (handle->state) {
    std::lock_guard<std::mutex> lock(handle->state->mtx);
    handle->state->closeCalls++;
    handle->state->opened = false;
    handle->state->started = false;
    handle->state->callback = nullptr;
    handle->state->ctx = nullptr;
  }
  delete handle;
}

void mock_get_dev_info(dlcr_t* /*dev*/, dlcr_dev_info_t* info) {
  info->hw_ver_major = 1;
  info->hw_ver_minor = 0;
  info->fw_ver_major = 0;
  info->fw_ver_minor = 3;
  info->fw_ver_build = 0;
}

int mock_start(dlcr_t* dev, size_t buffer_size, dlcr_callback_t callback, void* ctx) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle || !handle->state) return -1;
  void (*hook)(void*) = nullptr;
  void* hookCtx = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle->state->mtx);
    handle->state->startCalls++;
    if (handle->state->startReturn != 0) return handle->state->startReturn;
    handle->state->requestedBufferSize = buffer_size;
    handle->state->callback = callback;
    handle->state->ctx = ctx;
    handle->state->started = true;
    hook = handle->state->startHook;
    hookCtx = handle->state->startHookCtx;
  }
  if (hook) hook(hookCtx);
  return 0;
}

int mock_stop(dlcr_t* dev) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle || !handle->state) return -1;
  void (*hook)(void*) = nullptr;
  void* hookCtx = nullptr;
  {
    std::lock_guard<std::mutex> lock(handle->state->mtx);
    handle->state->stopCalls++;
    handle->state->started = false;
    handle->state->callback = nullptr;
    handle->state->ctx = nullptr;
    hook = handle->state->stopHook;
    hookCtx = handle->state->stopHookCtx;
  }
  if (hook) hook(hookCtx);
  return 0;
}

int mock_enable_channel(dlcr_t* dev, dlcr_channel_t channels) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle || !handle->state) return -1;
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->enableCalls++;
  if (handle->state->enableChannelReturn != 0) return handle->state->enableChannelReturn;
  handle->state->enabledMask = channels;
  return 0;
}

int mock_disable_channel(dlcr_t* dev, dlcr_channel_t /*channels*/) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle || !handle->state) return -1;
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->disableCalls++;
  return handle->state->disableChannelReturn;
}

int mock_set_freq(dlcr_t* dev, dlcr_channel_t /*channels*/, double freq, bool coherent) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  if (!handle || !handle->state) return -1;
  void (*hook)(void*) = nullptr;
  void* hookCtx = nullptr;
  int ret = 0;
  {
    std::lock_guard<std::mutex> lock(handle->state->mtx);
    handle->state->setFreqCalls++;
    handle->state->lastFreqHz = freq;
    handle->state->lastCoherent = coherent;
    hook = handle->state->setFreqHook;
    hookCtx = handle->state->setFreqHookCtx;
    ret = handle->state->setFreqReturn;
  }
  if (hook) hook(hookCtx);
  return ret;
}

int mock_set_lna_gain(dlcr_t* dev, dlcr_channel_t /*channels*/, int gain) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->lastLna = gain;
  return handle->state->setGainReturn;
}

int mock_set_mixer_gain(dlcr_t* dev, dlcr_channel_t /*channels*/, int gain) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->lastMixer = gain;
  return handle->state->setGainReturn;
}

int mock_set_vga_gain(dlcr_t* dev, dlcr_channel_t /*channels*/, int gain) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->lastVga = gain;
  return handle->state->setGainReturn;
}

int mock_set_gain(dlcr_t* dev, dlcr_channel_t /*channels*/, int gain) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->lastGain = gain;
  return handle->state->setGainReturn;
}

int mock_set_clock_source(dlcr_t* dev, dlcr_clock_t clock) {
  auto* handle = reinterpret_cast<MockDlcrDevice*>(dev);
  std::lock_guard<std::mutex> lock(handle->state->mtx);
  handle->state->clockSource = clock;
  return handle->state->setClockReturn;
}

blah2::cr8::DriverApi make_mock_api(MockDlcrState& state) {
  gMockState = &state;
  blah2::cr8::DriverApi api;
  api.available = true;
  api.declaredSampleRateHz = state.declaredSampleRateHz;
  api.bindingDescription = "host-test-mock-libdlcr";
  api.list_devices = &mock_list_devices;
  api.free_device_list = &mock_free_device_list;
  api.open = &mock_open;
  api.close = &mock_close;
  api.get_dev_info = &mock_get_dev_info;
  api.start = &mock_start;
  api.stop = &mock_stop;
  api.enable_channel = &mock_enable_channel;
  api.disable_channel = &mock_disable_channel;
  api.set_freq = &mock_set_freq;
  api.set_lna_gain = &mock_set_lna_gain;
  api.set_mixer_gain = &mock_set_mixer_gain;
  api.set_vga_gain = &mock_set_vga_gain;
  api.set_gain = &mock_set_gain;
  api.set_clock_source = &mock_set_clock_source;
  return api;
}

void emit_mock_block(MockDlcrState& state,
    std::array<std::vector<dlcr_complex_t>, DLCR_CHANNEL_COUNT>& planes,
    size_t count, size_t drops) {
  dlcr_callback_t cb = nullptr;
  void* ctx = nullptr;
  {
    std::lock_guard<std::mutex> lock(state.mtx);
    cb = state.callback;
    ctx = state.ctx;
  }
  REQUIRE(cb != nullptr);
  dlcr_complex_t* ptrs[DLCR_CHANNEL_COUNT]{};
  for (std::size_t ch = 0; ch < DLCR_CHANNEL_COUNT; ++ch) {
    ptrs[ch] = planes[ch].data();
  }
  cb(ptrs, count, drops, ctx);
}

std::array<std::vector<dlcr_complex_t>, DLCR_CHANNEL_COUNT> make_distinct_channel_planes(
    std::size_t count, float amplitudeScale = 1.0f, uint32_t phaseTag = 0) {
  std::array<std::vector<dlcr_complex_t>, DLCR_CHANNEL_COUNT> planes;
  for (std::size_t ch = 0; ch < DLCR_CHANNEL_COUNT; ++ch) {
    planes[ch].resize(count);
    const double freqCyclesPerSample = static_cast<double>(ch + 1) * 0.001;
    const double basePhase = static_cast<double>(ch) * 0.35 + static_cast<double>(phaseTag) * 0.5;
    const float amp = amplitudeScale * (0.1f + 0.08f * static_cast<float>(ch));
    for (std::size_t i = 0; i < count; ++i) {
      const double phi = 2.0 * kPi * freqCyclesPerSample * static_cast<double>(i) + basePhase;
      planes[ch][i].re = amp * static_cast<float>(std::cos(phi));
      planes[ch][i].im = amp * static_cast<float>(std::sin(phi));
    }
  }
  return planes;
}

template <typename Pred>
bool wait_until(Pred pred, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return pred();
}

}  // namespace

TEST_CASE("ProcessingTopology separates KrakenSDR (5ch) and Dragon Labs CR-8 (8ch)") {
  const auto krakenAdapter = blah2::capture_topology::adapter("Kraken");
  REQUIRE(krakenAdapter.coherent);
  REQUIRE(krakenAdapter.variableChannels);
  REQUIRE(krakenAdapter.maxChannels == 5);

  const auto cr8Adapter = blah2::capture_topology::adapter("Cr8");
  REQUIRE(cr8Adapter.coherent);
  REQUIRE(cr8Adapter.variableChannels);
  REQUIRE_FALSE(cr8Adapter.appliedGains);
  REQUIRE(cr8Adapter.maxChannels == 8);

  // KrakenSDR accepts 5 channels and rejects 6..8.
  {
    blah2::capture_topology::Request req;
    req.channelCount = 5;
    req.maxChannels = krakenAdapter.maxChannels;
    req.coherent = true;
    req.referenceMode = "dedicated";
    req.referenceChannel = 0;
    const auto topo = blah2::capture_topology::resolve(req);
    REQUIRE(topo.channelCount == 5);
    REQUIRE(topo.surveillanceChannels.size() == 4);
  }
  for (uint32_t badCh : {6u, 7u, 8u}) {
    blah2::capture_topology::Request req;
    req.channelCount = badCh;
    req.maxChannels = krakenAdapter.maxChannels;
    req.coherent = true;
    REQUIRE_THROWS_AS(blah2::capture_topology::resolve(req), std::invalid_argument);
  }

  // Dragon Labs CR-8 accepts 8 channels (1 ref + 7 surv) and rejects 9.
  {
    blah2::capture_topology::Request req;
    req.channelCount = 8;
    req.maxChannels = cr8Adapter.maxChannels;
    req.coherent = true;
    req.referenceMode = "dedicated";
    req.referenceChannel = 0;
    const auto topo = blah2::capture_topology::resolve(req);
    REQUIRE(topo.channelCount == 8);
    REQUIRE(topo.referenceChannel == 0);
    REQUIRE(topo.surveillanceChannels == std::vector<uint32_t>({1, 2, 3, 4, 5, 6, 7}));
  }
  {
    blah2::capture_topology::Request req;
    req.channelCount = 9;
    req.maxChannels = cr8Adapter.maxChannels;
    req.coherent = true;
    REQUIRE_THROWS_AS(blah2::capture_topology::resolve(req), std::invalid_argument);
  }
}

TEST_CASE("Cr8 enforces cr8-host-preview rate contract and fails closed on libdlcr v0.3.0 defects") {
  bool saveIq = false;
  Cr8::Settings settings;

  // Reject v0.3.0 25 MS/s real-ADC macro and non-12.5 MS/s rates at construction.
  {
    MockDlcrState state;
    auto api = make_mock_api(state);
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 25000000, "/tmp/cr8", &saveIq, 8, settings, api),
      std::invalid_argument);
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 2400000, "/tmp/cr8", &saveIq, 8, settings, api),
      std::invalid_argument);
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 8000000, "/tmp/cr8", &saveIq, 8, settings, api),
      std::invalid_argument);
    // Reject out-of-range channel counts and non-coherent mode.
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 9, settings, api),
      std::invalid_argument);
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 1, settings, api),
      std::invalid_argument);
    Cr8::Settings nonCoherent = settings;
    nonCoherent.requireCoherent = false;
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 8, nonCoherent, api),
      std::invalid_argument);
    // Reject out-of-range frequency and gains.
    REQUIRE_THROWS_AS(Cr8("Cr8", 20000000, 12500000, "/tmp/cr8", &saveIq, 8, settings, api),
      std::invalid_argument);
    REQUIRE_THROWS_AS(Cr8("Cr8", 1800000000, 12500000, "/tmp/cr8", &saveIq, 8, settings, api),
      std::invalid_argument);
    Cr8::Settings badGain = settings;
    badGain.gain = 45;
    REQUIRE_THROWS_AS(Cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 8, badGain, api),
      std::invalid_argument);
  }

  // Fail closed when header reports v0.3.0 DLCR_SAMPLE_RATE=25e6.
  {
    MockDlcrState state;
    state.declaredSampleRateHz = 25e6;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 8, settings, api);
    REQUIRE_THROWS_AS(cr8.start(), std::runtime_error);
    REQUIRE_FALSE(state.opened);
  }

  // Fail closed when dlcr_enable_channel returns -1 (exact libdlcr v0.3.0 dlcr.c:540 behavior).
  {
    MockDlcrState state;
    state.enableChannelReturn = -1;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 8, settings, api);
    REQUIRE_THROWS_AS(cr8.start(), std::runtime_error);
    REQUIRE(state.enableCalls == 1);
    REQUIRE(state.closeCalls == 1);
    REQUIRE_FALSE(state.started);
  }

  // Native driver table reflects exact compiled <dlcr.h> DLCR_SAMPLE_RATE and fails closed
  // when libdlcr shared library is not linked on the host.
  {
    const auto& nativeApi = blah2::cr8::native_driver_api();
    REQUIRE(nativeApi.declaredSampleRateHz == Catch::Approx(static_cast<double>(DLCR_SAMPLE_RATE)));
    if (!nativeApi.available) {
      Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8", &saveIq, 8, settings);
      REQUIRE_THROWS_AS(cr8.start(), std::runtime_error);
    }
  }
}

TEST_CASE("Cr8 ingests real 87,040-sample 8-channel planar blocks with exact channel ordering and gap epoch bumps") {
  constexpr std::size_t kRealDlcrBlockSamples = (1024u * 2040u) / 24u;
  REQUIRE(kRealDlcrBlockSamples == 87040u);

  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.clockSource = "external";
  settings.gain = 28;
  settings.callbackBufferSamples = kRealDlcrBlockSamples;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-test", &saveIq, 8, settings, api);
  cr8.start();

  REQUIRE(state.enabledMask == DLCR_CHAN_ALL);
  REQUIRE(state.clockSource == DLCR_CLOCK_EXTERNAL);
  REQUIRE(state.lastCoherent == true);
  REQUIRE(state.lastFreqHz == Catch::Approx(527000000.0));
  REQUIRE(state.lastGain == 28);
  REQUIRE(state.requestedBufferSize == kRealDlcrBlockSamples);

  // Verify startup receipt & provenance never falsely claim hardware qualification,
  // lossless continuity, or verified phase calibration.
  {
    rapidjson::Document receipt;
    receipt.Parse(cr8.startup_receipt_json().c_str());
    REQUIRE_FALSE(receipt.HasParseError());
    REQUIRE(receipt["experimental"].GetBool() == true);
    REQUIRE(receipt["hardwareQualified"].GetBool() == false);
    REQUIRE(receipt["continuityAttested"].GetBool() == false);
    REQUIRE(receipt["calibrationVerified"].GetBool() == false);
    REQUIRE(receipt["sampleRateReadbackAvailable"].GetBool() == false);
    REQUIRE(receipt["gainReadbackAvailable"].GetBool() == false);
    REQUIRE(std::string(receipt["notice"].GetString()).find("experimental support") != std::string::npos);
    REQUIRE(cr8.recording_applied_gain_db().empty());
  }

  // Test native FloatCaptureBlocks ingress across all 8 channels (CH0..CH7).
  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    auto buf = std::make_unique<IqData>(static_cast<uint32_t>(kRealDlcrBlockSamples * 3));
    buf->enable_float_capture(static_cast<uint32_t>(kRealDlcrBlockSamples), 2);
    buffers.push_back(buf.get());
    owned.push_back(std::move(buf));
  }

  std::thread consumer([&] { cr8.process(buffers); });

  const uint64_t initialProcEpoch = cr8.processing_epoch();
  auto block0 = make_distinct_channel_planes(kRealDlcrBlockSamples, 1.0f, 0);
  emit_mock_block(state, block0, kRealDlcrBlockSamples, 0);

  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));

  // Verify all 8 channels received exact 87,040 planar samples with intact CH0..CH7 ordering.
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == kRealDlcrBlockSamples);
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained.size() == kRealDlcrBlockSamples);
    for (std::size_t idx : {std::size_t{0}, std::size_t{17}, std::size_t{43520}, kRealDlcrBlockSamples - 1}) {
      REQUIRE(drained[idx].real() == Catch::Approx(block0[ch][idx].re).margin(1e-6f));
      REQUIRE(drained[idx].imag() == Catch::Approx(block0[ch][idx].im).margin(1e-6f));
    }
  }
  REQUIRE(cr8.processing_epoch() == initialProcEpoch);
  REQUIRE(cr8.sample_time_position().epoch == 0);
  REQUIRE(cr8.sample_time_position().nextSample == kRealDlcrBlockSamples);

  // Enqueue a partial pre-gap block, then inject a gap (drops = 2040) + post-gap block.
  // Pre-gap samples MUST be discarded and epoch MUST bump (zero silent splicing!).
  auto preGap = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.5f, 1);
  emit_mock_block(state, preGap, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));

  auto postGap = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.9f, 7);
  emit_mock_block(state, postGap, kRealDlcrBlockSamples, 2040);

  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 1 &&
      cr8.sample_time_position().epoch == 1 &&
      cr8.sample_time_position().nextSample == kRealDlcrBlockSamples;
  }));

  // Buffers MUST contain ONLY the post-gap 87,040 samples (not 2*87,040 spliced!).
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == kRealDlcrBlockSamples);
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained[0].real() == Catch::Approx(postGap[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(postGap[ch][0].im).margin(1e-6f));
  }

  // Test coherent retune -> bumps epoch and clears pre-retune samples.
  emit_mock_block(state, preGap, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));
  cr8.retune(611000000);
  REQUIRE(state.lastFreqHz == Catch::Approx(611000000.0));
  REQUIRE(state.lastCoherent == true);
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 2 &&
      cr8.sample_time_position().epoch == 2;
  }));
  buffers[0]->lock();
  REQUIRE(buffers[0]->get_length() == 0);
  buffers[0]->unlock();

  // Test explicit reset + NaN rejection -> each bumps epoch.
  cr8.request_reset("manual-sync-reset");
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 3;
  }));

  auto badNan = make_distinct_channel_planes(1024, 1.0f, 3);
  badNan[5][100].re = std::numeric_limits<float>::quiet_NaN();
  emit_mock_block(state, badNan, 1024, 0);
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 4;
  }));

  const auto stats = cr8.telemetry();
  REQUIRE(stats.driverReportedDrops == 2040);
  REQUIRE(stats.retunes == 1);
  REQUIRE(stats.resets == 1);
  REQUIRE(stats.malformedCallbacks == 1);
  REQUIRE(stats.discontinuities == 4);

  cr8.stop();
  consumer.join();
  REQUIRE(state.stopCalls >= 1);
  REQUIRE(state.closeCalls == 1);
}

TEST_CASE("8-channel CR-8 (1 ref + 7 surv) round-trips recording and CPU WienerHopf -> Ambiguity -> CoherentBeamBank") {
  constexpr uint32_t kFs = 100000;  // Fast deterministic CPU unit rate for DSP verification
  constexpr uint32_t kSamples = 4096;
  constexpr uint32_t kDelayBins = 12;
  constexpr int32_t kTargetDelay = 5;
  constexpr double kTargetDopplerHz = 122.0703125;  // Exact FFT bin (5 / (4096/100000))
  constexpr double kFc = 527000000.0;

  // Build deterministic wideband pseudo-random reference (CH0) + 7 surveillance channels (CH1..CH7)
  // placed on a 7-element UCA with a coherent delayed+Doppler-shifted target echo.
  constexpr double kRadiusM = 0.25;
  constexpr double kLambda = 299792458.0 / kFc;
  constexpr double kTargetAzRad = 0.6;
  std::vector<std::array<double, 3>> uca7(7);
  for (std::size_t k = 0; k < 7; ++k) {
    const double ang = 2.0 * kPi * static_cast<double>(k) / 7.0;
    uca7[k] = {kRadiusM * std::cos(ang), kRadiusM * std::sin(ang), 0.0};
  }

  blah2::IqBlock block(8, std::vector<std::complex<float>>(kSamples));
  uint64_t rng = 0x123456789abcdefULL;
  auto nextUniform = [&]() -> float {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<float>(static_cast<int32_t>(rng >> 33)) / 1073741824.0f;
  };
  for (uint32_t n = 0; n < kSamples; ++n) {
    block[0][n] = {nextUniform(), nextUniform()};
  }
  for (std::size_t s = 0; s < 7; ++s) {
    const double phaseSteer = (2.0 * kPi / kLambda) *
      (uca7[s][0] * std::cos(kTargetAzRad) + uca7[s][1] * std::sin(kTargetAzRad));
    const std::complex<double> steer(std::cos(phaseSteer), std::sin(phaseSteer));
    for (uint32_t n = 0; n < kSamples; ++n) {
      // Strong direct-path clutter (20x) + weak target echo at (kTargetDelay, kTargetDopplerHz).
      std::complex<double> val = 2.0 * std::complex<double>(block[0][n]);
      if (n >= static_cast<uint32_t>(kTargetDelay)) {
        const double t = static_cast<double>(n) / static_cast<double>(kFs);
        const double dopPhi = 2.0 * kPi * kTargetDopplerHz * t;
        const std::complex<double> dop(std::cos(dopPhi), std::sin(dopPhi));
        val += 0.25 * steer * dop * std::complex<double>(block[0][n - kTargetDelay]);
      }
      block[s + 1][n] = std::complex<float>(static_cast<float>(val.real()),
        static_cast<float>(val.imag()));
    }
  }

  // Round-trip 8-channel portable recording via RecordingWriter / RecordingReader.
  const auto tempFile = (std::filesystem::temp_directory_path() / "vectorwarp-cr8-8ch-test.iq").string();
  std::filesystem::remove(tempFile);
  {
    blah2::RecordingWriter writer(tempFile, {8, kFs, static_cast<uint32_t>(kFc), 0, "blah2"});
    writer.append(block);
    writer.close();
  }
  blah2::IqBlock replayed;
  {
    blah2::ReplayOptions opts;
    opts.format = "blah2";
    opts.receiver = "Cr8";
    opts.channels = 8;
    opts.sampleRate = kFs;
    opts.frequency = static_cast<uint32_t>(kFc);
    blah2::RecordingReader reader(tempFile, opts);
    REQUIRE(reader.metadata().channels == 8);
    REQUIRE(reader.metadata().samples == kSamples);
    REQUIRE(reader.read(replayed));
    REQUIRE(replayed.size() == 8);
    REQUIRE(replayed[0].size() == kSamples);
  }
  std::filesystem::remove(tempFile);
  REQUIRE(replayed.size() == 8);

  // Feed CH0 (ref) + CH1..CH7 (7 surv) through producer FIFOs -> contiguous CPI buffers
  // -> CPU WienerHopf -> Ambiguity -> CoherentBeamBank!
  IqData refFifo(kSamples), refCpi(kSamples);
  refFifo.enable_ring_capture();
  refFifo.push_back_batch(replayed[0].data(), kSamples);
  refFifo.drain_front_into(kSamples, refCpi);

  WienerHopf::PreparedReference preparedRef(0, 3, kSamples, 1e-6);
  REQUIRE(preparedRef.prepare(refCpi));

  std::vector<std::unique_ptr<IqData>> survBufs;
  std::vector<std::unique_ptr<Ambiguity>> ambig;
  std::vector<Map<std::complex<double>>*> survMaps;
  for (std::size_t s = 0; s < 7; ++s) {
    IqData fifo(kSamples);
    fifo.enable_ring_capture();
    fifo.push_back_batch(replayed[s + 1].data(), kSamples);
    auto buf = std::make_unique<IqData>(kSamples);
    fifo.drain_front_into(kSamples, *buf);

    WienerHopf clutter(0, 3, kSamples, WienerHopf::Workspace::SharedReference, 1e-6);
    REQUIRE(clutter.process(preparedRef, buf.get()));

    auto caf = std::make_unique<Ambiguity>(0, static_cast<int32_t>(kDelayBins), -400, 400, kFs, kSamples, false);
    auto* map = caf->process(refCpi.sample_view(), buf.get(), true);
    REQUIRE(map != nullptr);
    survMaps.push_back(map);
    survBufs.push_back(std::move(buf));
    ambig.push_back(std::move(caf));
  }

  CoherentBeamBank::Config beamCfg;
  beamCfg.frequencyHz = kFc;
  beamCfg.beams = 24;
  beamCfg.positionsM = uca7;
  beamCfg.directPathAzimuthRad = 0.0;
  beamCfg.directPathNullDb = 0.0;
  CoherentBeamBank bank(beamCfg);

  auto fused = bank.process(survMaps);
  REQUIRE(fused != nullptr);
  REQUIRE_FALSE(fused->data.empty());
  REQUIRE_FALSE(fused->data.front().empty());

  // Confirm strong target peak appears at the injected delay bin after 7-channel coherent fusion.
  double maxVal = 0.0;
  std::size_t bestCol = 0;
  for (std::size_t r = 0; r < fused->data.size(); ++r) {
    for (std::size_t c = 0; c < fused->data[r].size(); ++c) {
      const double v = std::abs(fused->data[r][c]);
      if (v > maxVal) {
        maxVal = v;
        bestCol = c;
      }
    }
  }
  REQUIRE(maxVal > 0.0);
  REQUIRE(bestCol == static_cast<std::size_t>(kTargetDelay));
}

TEST_CASE("Cr8 stop() has no lost wakeup under tight start/stop race") {
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  for (int iter = 0; iter < 50; ++iter) {
    MockDlcrState state;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-stop-race", &saveIq, 2, settings, api);
    cr8.start();

    std::vector<std::unique_ptr<IqData>> owned;
    std::vector<IqData*> buffers;
    for (std::size_t ch = 0; ch < 2; ++ch) {
      owned.push_back(std::make_unique<IqData>(4096));
      buffers.push_back(owned.back().get());
    }

    std::atomic<bool> done{false};
    std::thread consumer([&] {
      cr8.process(buffers);
      done.store(true, std::memory_order_release);
    });
    // Exercise both immediate stop (before consumer enters wait) and slightly staggered stop.
    if (iter % 2 == 1) std::this_thread::yield();
    cr8.stop();

    REQUIRE(wait_until([&] { return done.load(std::memory_order_acquire); },
      std::chrono::milliseconds(2000)));
    consumer.join();
  }
}

TEST_CASE("Cr8 callback exception forces explicit epoch break with zero silent splicing") {
  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-exc", &saveIq, 8, settings, api);
  cr8.start();

  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    auto buf = std::make_unique<IqData>(8192);
    buf->enable_float_capture(1024, 2);
    buffers.push_back(buf.get());
    owned.push_back(std::move(buf));
  }

  std::thread consumer([&] { cr8.process(buffers); });
  const uint64_t epoch0 = cr8.processing_epoch();

  // Emit pre-fault samples and verify they are buffered.
  auto preFault = make_distinct_channel_planes(1024, 0.4f, 1);
  emit_mock_block(state, preFault, 1024, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == 1024;
  }));

  // Inject an exception inside handle_samples -> MUST bump epoch and clear pre-fault IQ.
  blah2::Cr8TestAccess::inject_next_callback_exception(cr8);
  auto lostBlock = make_distinct_channel_planes(1024, 0.7f, 2);
  emit_mock_block(state, lostBlock, 1024, 0);

  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == epoch0 + 1 &&
      cr8.sample_time_position().epoch == 1;
  }));

  // Pre-fault samples must have been cleared (never spliced with post-fault IQ).
  buffers[0]->lock();
  REQUIRE(buffers[0]->get_length() == 0);
  buffers[0]->unlock();

  auto postFault = make_distinct_channel_planes(1024, 0.9f, 5);
  emit_mock_block(state, postFault, 1024, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == 1024;
  }));

  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(1024, drained);
    buffers[ch]->unlock();
    REQUIRE(drained[0].real() == Catch::Approx(postFault[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(postFault[ch][0].im).margin(1e-6f));
  }

  const auto stats = cr8.telemetry();
  REQUIRE(stats.callbackExceptions == 1);
  REQUIRE(stats.discontinuities >= 1);

  cr8.stop();
  consumer.join();
}

TEST_CASE("Cr8 bounds and coalesces discontinuity markers within ringBlocks cap") {
  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-markers", &saveIq, 8, settings, api);
  cr8.start();

  // Do NOT start process() yet: hammer queue with 200 discontinuity events (resets + malformed callbacks).
  auto badNan = make_distinct_channel_planes(64, 1.0f, 0);
  badNan[0][0].re = std::numeric_limits<float>::quiet_NaN();
  for (int i = 0; i < 100; ++i) {
    cr8.request_reset("storm-reset-" + std::to_string(i));
    emit_mock_block(state, badNan, 64, 0);
    REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) <= settings.ringBlocks);
  }
  // Consecutive markers coalesce to a single entry, strictly bounded <= ringBlocks.
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 1);

  // Starting process() still executes the coalesced epoch break cleanly.
  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    owned.push_back(std::make_unique<IqData>(4096));
    buffers.push_back(owned.back().get());
  }
  const uint64_t epochBefore = cr8.processing_epoch();
  std::thread consumer([&] { cr8.process(buffers); });
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == epochBefore + 1 &&
      cr8.sample_time_position().epoch == 1;
  }));

  cr8.stop();
  consumer.join();
}

TEST_CASE("Cr8 retune() enforces in-flight callback barrier so zero pre-retune IQ lands after retune") {
  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-retune-barrier", &saveIq, 8, settings, api);
  cr8.start();

  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    auto buf = std::make_unique<IqData>(8192);
    buf->enable_float_capture(1024, 2);
    buffers.push_back(buf.get());
    owned.push_back(std::move(buf));
  }
  std::thread consumer([&] { cr8.process(buffers); });
  const uint64_t epoch0 = cr8.processing_epoch();

  // Synchronize an in-flight pre-retune callback mid-execution right before enqueue.
  struct BarrierSync {
    std::mutex mtx;
    std::condition_variable cv;
    bool callbackInside = false;
    bool releaseCallback = false;
  } sync;

  blah2::Cr8TestAccess::set_copy_hook(cr8, [](void* raw) {
    auto* s = static_cast<BarrierSync*>(raw);
    std::unique_lock<std::mutex> lock(s->mtx);
    s->callbackInside = true;
    s->cv.notify_all();
    s->cv.wait(lock, [&] { return s->releaseCallback; });
  }, &sync);

  auto preRetune = make_distinct_channel_planes(1024, 0.25f, 11);
  std::thread cbThread([&] {
    emit_mock_block(state, preRetune, 1024, 0);
  });

  // Wait until the pre-retune callback is actively in flight inside handle_samples().
  {
    std::unique_lock<std::mutex> lock(sync.mtx);
    REQUIRE(sync.cv.wait_for(lock, std::chrono::seconds(2), [&] { return sync.callbackInside; }));
  }

  // Launch retune() on another thread: it MUST block at the in-flight barrier until cbThread exits!
  std::atomic<bool> retuneFinished{false};
  std::thread retuneThread([&] {
    cr8.retune(611000000);
    retuneFinished.store(true, std::memory_order_release);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  REQUIRE_FALSE(retuneFinished.load(std::memory_order_acquire));

  // Release the in-flight pre-retune callback; it must observe the bumped generation and drop stale IQ!
  {
    std::lock_guard<std::mutex> lock(sync.mtx);
    sync.releaseCallback = true;
  }
  sync.cv.notify_all();

  cbThread.join();
  retuneThread.join();
  REQUIRE(retuneFinished.load(std::memory_order_acquire));

  // Clear test hook and verify retune epoch break + zero pre-retune samples leaked!
  blah2::Cr8TestAccess::set_copy_hook(cr8, nullptr, nullptr);
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == epoch0 + 1 &&
      cr8.sample_time_position().epoch == 1;
  }));

  buffers[0]->lock();
  REQUIRE(buffers[0]->get_length() == 0);
  buffers[0]->unlock();

  // Emit post-retune samples and verify ONLY post-retune samples are delivered in epoch 1.
  auto postRetune = make_distinct_channel_planes(1024, 0.85f, 23);
  emit_mock_block(state, postRetune, 1024, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == 1024;
  }));

  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == 1024);
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(1024, drained);
    buffers[ch]->unlock();
    REQUIRE(drained[0].real() == Catch::Approx(postRetune[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(postRetune[ch][0].im).margin(1e-6f));
  }

  const auto stats = cr8.telemetry();
  REQUIRE(stats.retuneStaleDropped >= 1);
  REQUIRE(stats.retunes == 1);

  cr8.stop();
  consumer.join();
}

TEST_CASE("Cr8 failed retune invalidates old epoch when callbacks arrive in the retune gap") {
  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-failed-retune", &saveIq, 8, settings, api);
  cr8.start();

  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    auto buf = std::make_unique<IqData>(8192);
    buf->enable_float_capture(1024, 2);
    buffers.push_back(buf.get());
    owned.push_back(std::move(buf));
  }
  std::thread consumer([&] { cr8.process(buffers); });
  const uint64_t epoch0 = cr8.processing_epoch();

  // Buffer pre-retune samples in epoch 0.
  auto preBlock = make_distinct_channel_planes(1024, 0.3f, 2);
  emit_mock_block(state, preBlock, 1024, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == 1024;
  }));

  // Configure next dlcr_set_freq() to fail AFTER firing a callback during the retune gap.
  struct GapCtx {
    MockDlcrState* state;
    std::array<std::vector<dlcr_complex_t>, DLCR_CHANNEL_COUNT>* gapBlock;
  };
  auto gapBlock = make_distinct_channel_planes(1024, 0.6f, 9);
  GapCtx gapCtx{&state, &gapBlock};
  {
    std::lock_guard<std::mutex> lock(state.mtx);
    state.setFreqReturn = -5;
    state.setFreqHook = [](void* raw) {
      auto* ctx = static_cast<GapCtx*>(raw);
      emit_mock_block(*ctx->state, *ctx->gapBlock, 1024, 0);
    };
    state.setFreqHookCtx = &gapCtx;
  }

  REQUIRE_THROWS_AS(cr8.retune(611000000), std::runtime_error);
  {
    std::lock_guard<std::mutex> lock(state.mtx);
    state.setFreqHook = nullptr;
    state.setFreqHookCtx = nullptr;
    state.setFreqReturn = 0;
  }

  // Old epoch MUST be invalidated and pre-retune buffered IQ MUST be cleared!
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == epoch0 + 1 &&
      cr8.sample_time_position().epoch == 1;
  }));
  buffers[0]->lock();
  REQUIRE(buffers[0]->get_length() == 0);
  buffers[0]->unlock();

  // Post-failure samples land cleanly in epoch 1 (zero splicing with epoch 0 or dropped gap block).
  auto postBlock = make_distinct_channel_planes(1024, 0.9f, 17);
  emit_mock_block(state, postBlock, 1024, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == 1024;
  }));
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == 1024);
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(1024, drained);
    buffers[ch]->unlock();
    REQUIRE(drained[0].real() == Catch::Approx(postBlock[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(postBlock[ch][0].im).margin(1e-6f));
  }

  const auto stats = cr8.telemetry();
  REQUIRE(stats.retuneStaleDropped >= 1);
  REQUIRE(stats.discontinuities >= 1);

  cr8.stop();
  consumer.join();
}

TEST_CASE("Cr8 serializes deterministic overlapping start() and stop() transitions") {
  struct BarrierSync {
    std::mutex mtx;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
  };
  auto pauseHook = [](void* raw) {
    auto* s = static_cast<BarrierSync*>(raw);
    std::unique_lock<std::mutex> lock(s->mtx);
    s->entered = true;
    s->cv.notify_all();
    s->cv.wait(lock, [&] { return s->release; });
  };

  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = 1024;
  settings.ringBlocks = 4;

  // Case 1A: Thread B calls start() while Thread A is inside stop() before hardware close completes.
  {
    MockDlcrState state;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-overlap-stop-close", &saveIq, 8, settings, api);
    cr8.start();
    REQUIRE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE(blah2::Cr8TestAccess::is_streaming(cr8));

    BarrierSync closeBarrier;
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.closeHook = pauseHook;
      state.closeHookCtx = &closeBarrier;
    }

    std::atomic<bool> stopFinished{false};
    std::thread stopThread([&] {
      cr8.stop();
      stopFinished.store(true, std::memory_order_release);
    });

    {
      std::unique_lock<std::mutex> lock(closeBarrier.mtx);
      REQUIRE(closeBarrier.cv.wait_for(lock, std::chrono::seconds(2),
        [&] { return closeBarrier.entered; }));
    }

    // stop() has entered and stopped streaming, but close() has not completed yet.
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.opened == true);
      REQUIRE(state.started == false);
      REQUIRE(state.closeCalls == 0);
    }

    // Concurrent start() MUST block on controlMutex_ until stop() finishes closing hardware.
    std::atomic<bool> startEntered{false};
    std::atomic<bool> startFinished{false};
    std::thread startThread([&] {
      startEntered.store(true, std::memory_order_release);
      cr8.start();
      startFinished.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] { return startEntered.load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE_FALSE(startFinished.load(std::memory_order_acquire));
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.openCalls == 1);
      REQUIRE(state.startCalls == 1);
    }

    // Release close() barrier and let both serialized transitions complete.
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.closeHook = nullptr;
      state.closeHookCtx = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(closeBarrier.mtx);
      closeBarrier.release = true;
    }
    closeBarrier.cv.notify_all();

    stopThread.join();
    startThread.join();
    REQUIRE(stopFinished.load(std::memory_order_acquire));
    REQUIRE(startFinished.load(std::memory_order_acquire));

    // Final state MUST be 100% consistent: start() serialized cleanly AFTER stop().
    REQUIRE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE(blah2::Cr8TestAccess::is_streaming(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_queue_stopped(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.openCalls == 2);
      REQUIRE(state.startCalls == 2);
      REQUIRE(state.stopCalls == 1);
      REQUIRE(state.closeCalls == 1);
      REQUIRE(state.opened == true);
      REQUIRE(state.started == true);
      REQUIRE(state.callback != nullptr);
    }

    // Subsequent streaming and clean shutdown work without error.
    std::vector<std::unique_ptr<IqData>> owned;
    std::vector<IqData*> buffers;
    for (std::size_t ch = 0; ch < 8; ++ch) {
      auto buf = std::make_unique<IqData>(8192);
      buf->enable_float_capture(1024, 2);
      buffers.push_back(buf.get());
      owned.push_back(std::move(buf));
    }
    std::thread consumer([&] { cr8.process(buffers); });
    auto postBlock = make_distinct_channel_planes(1024, 0.8f, 12);
    emit_mock_block(state, postBlock, 1024, 0);
    REQUIRE(wait_until([&] {
      buffers[0]->lock();
      const auto len = buffers[0]->get_length();
      buffers[0]->unlock();
      return len == 1024;
    }));
    REQUIRE(cr8.sample_time_position().epoch == 1);
    REQUIRE(cr8.sample_time_position().nextSample == 1024);

    cr8.stop();
    consumer.join();
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_streaming(cr8));
    REQUIRE(blah2::Cr8TestAccess::is_queue_stopped(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.opened == false);
      REQUIRE(state.started == false);
      REQUIRE(state.closeCalls == 2);
    }
  }

  // Case 1B: Thread B calls start() while Thread A is inside stop()'s api_.stop() call.
  {
    MockDlcrState state;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-overlap-stop-hw", &saveIq, 8, settings, api);
    cr8.start();

    BarrierSync stopBarrier;
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.stopHook = pauseHook;
      state.stopHookCtx = &stopBarrier;
    }

    std::thread stopThread([&] { cr8.stop(); });
    {
      std::unique_lock<std::mutex> lock(stopBarrier.mtx);
      REQUIRE(stopBarrier.cv.wait_for(lock, std::chrono::seconds(2),
        [&] { return stopBarrier.entered; }));
    }

    std::atomic<bool> startEntered{false};
    std::atomic<bool> startFinished{false};
    std::thread startThread([&] {
      startEntered.store(true, std::memory_order_release);
      cr8.start();
      startFinished.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] { return startEntered.load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    REQUIRE_FALSE(startFinished.load(std::memory_order_acquire));
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));

    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.stopHook = nullptr;
      state.stopHookCtx = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(stopBarrier.mtx);
      stopBarrier.release = true;
    }
    stopBarrier.cv.notify_all();

    stopThread.join();
    startThread.join();

    REQUIRE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE(blah2::Cr8TestAccess::is_streaming(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.opened == true);
      REQUIRE(state.started == true);
      REQUIRE(state.openCalls == 2);
      REQUIRE(state.closeCalls == 1);
    }

    cr8.stop();
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE(state.opened == false);
    REQUIRE(state.started == false);
  }

  // Case 1C: Reverse overlap — Thread B calls stop() while Thread A is inside start()
  // (tested both inside api_.open() before admission opens and inside api_.start() after running_=true).
  for (int phase = 0; phase < 2; ++phase) {
    MockDlcrState state;
    auto api = make_mock_api(state);
    Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-overlap-reverse", &saveIq, 8, settings, api);

    BarrierSync startBarrier;
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      if (phase == 0) {
        state.openHook = pauseHook;
        state.openHookCtx = &startBarrier;
      } else {
        state.startHook = pauseHook;
        state.startHookCtx = &startBarrier;
      }
    }

    std::atomic<bool> startFinished{false};
    std::thread startThread([&] {
      cr8.start();
      startFinished.store(true, std::memory_order_release);
    });

    {
      std::unique_lock<std::mutex> lock(startBarrier.mtx);
      REQUIRE(startBarrier.cv.wait_for(lock, std::chrono::seconds(2),
        [&] { return startBarrier.entered; }));
    }

    std::atomic<bool> stopEntered{false};
    std::atomic<bool> stopFinished{false};
    std::thread stopThread([&] {
      stopEntered.store(true, std::memory_order_release);
      cr8.stop();
      stopFinished.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] { return stopEntered.load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    // stop() MUST NOT flip running_ or close hardware before acquiring controlMutex_!
    REQUIRE_FALSE(stopFinished.load(std::memory_order_acquire));
    if (phase == 1) {
      REQUIRE(blah2::Cr8TestAccess::is_running(cr8));
    }
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.stopCalls == 0);
      REQUIRE(state.closeCalls == 0);
    }

    {
      std::lock_guard<std::mutex> lock(state.mtx);
      state.openHook = nullptr;
      state.openHookCtx = nullptr;
      state.startHook = nullptr;
      state.startHookCtx = nullptr;
    }
    {
      std::lock_guard<std::mutex> lock(startBarrier.mtx);
      startBarrier.release = true;
    }
    startBarrier.cv.notify_all();

    startThread.join();
    stopThread.join();
    REQUIRE(startFinished.load(std::memory_order_acquire));
    REQUIRE(stopFinished.load(std::memory_order_acquire));

    // Final state MUST be 100% consistent: NEVER running_==true with a closed device,
    // NEVER orphaned open device when running_==false!
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::has_open_device(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_streaming(cr8));
    REQUIRE(blah2::Cr8TestAccess::is_queue_stopped(cr8));
    {
      std::lock_guard<std::mutex> lock(state.mtx);
      REQUIRE(state.openCalls == 1);
      REQUIRE(state.startCalls == 1);
      REQUIRE(state.stopCalls == 1);
      REQUIRE(state.closeCalls == 1);
      REQUIRE(state.opened == false);
      REQUIRE(state.started == false);
      REQUIRE(state.callback == nullptr);
    }

    // Subsequent restart -> stream -> shutdown works cleanly.
    cr8.start();
    REQUIRE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE(blah2::Cr8TestAccess::has_open_device(cr8));
    std::vector<std::unique_ptr<IqData>> owned;
    std::vector<IqData*> buffers;
    for (std::size_t ch = 0; ch < 8; ++ch) {
      auto buf = std::make_unique<IqData>(8192);
      buf->enable_float_capture(1024, 2);
      buffers.push_back(buf.get());
      owned.push_back(std::move(buf));
    }
    std::thread consumer([&] { cr8.process(buffers); });
    auto block = make_distinct_channel_planes(1024, 0.7f, 33 + static_cast<uint32_t>(phase));
    emit_mock_block(state, block, 1024, 0);
    REQUIRE(wait_until([&] {
      buffers[0]->lock();
      const auto len = buffers[0]->get_length();
      buffers[0]->unlock();
      return len == 1024;
    }));
    cr8.stop();
    consumer.join();
    REQUIRE_FALSE(blah2::Cr8TestAccess::is_running(cr8));
    REQUIRE_FALSE(blah2::Cr8TestAccess::has_open_device(cr8));
  }
}

TEST_CASE("Cr8 sequential restart discards stale queued IQ and emits one explicit restart discontinuity with fresh epoch") {
  constexpr std::size_t kRealDlcrBlockSamples = (1024u * 2040u) / 24u;
  REQUIRE(kRealDlcrBlockSamples == 87040u);

  MockDlcrState state;
  auto api = make_mock_api(state);
  bool saveIq = false;
  Cr8::Settings settings;
  settings.callbackBufferSamples = kRealDlcrBlockSamples;
  settings.ringBlocks = 8;

  Cr8 cr8("Cr8", 527000000, 12500000, "/tmp/cr8-restart-lineage", &saveIq, 8, settings, api);
  cr8.start();

  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    auto buf = std::make_unique<IqData>(static_cast<uint32_t>(kRealDlcrBlockSamples * 4));
    buf->enable_float_capture(static_cast<uint32_t>(kRealDlcrBlockSamples), 2);
    buffers.push_back(buf.get());
    owned.push_back(std::move(buf));
  }

  std::thread consumer1([&] { cr8.process(buffers); });
  const uint64_t initialProcEpoch = cr8.processing_epoch();

  // Run 1: publish two real 87,040-sample blocks and record their (epoch, sampleStart..sampleEnd) lineage.
  struct PublishedSpan {
    uint64_t epoch;
    uint64_t startSample;
    uint64_t endSample;
  };
  std::vector<PublishedSpan> preStopSpans;

  auto run1Block0 = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.35f, 1);
  emit_mock_block(state, run1Block0, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));
  {
    const auto pos = cr8.sample_time_position();
    REQUIRE(pos.available == true);
    REQUIRE(pos.epoch == 0);
    REQUIRE(pos.nextSample == kRealDlcrBlockSamples);
    preStopSpans.push_back({pos.epoch, 0, pos.nextSample});
  }
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained.size() == kRealDlcrBlockSamples);
    REQUIRE(drained[0].real() == Catch::Approx(run1Block0[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(run1Block0[ch][0].im).margin(1e-6f));
  }

  auto run1Block1 = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.50f, 2);
  emit_mock_block(state, run1Block1, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));
  {
    const auto pos = cr8.sample_time_position();
    REQUIRE(pos.available == true);
    REQUIRE(pos.epoch == 0);
    REQUIRE(pos.nextSample == 2 * kRealDlcrBlockSamples);
    preStopSpans.push_back({pos.epoch, kRealDlcrBlockSamples, pos.nextSample});
  }
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained.size() == kRealDlcrBlockSamples);
  }

  // Push one in-flight block that consumer1 dequeues and holds at buffers[0]->lock()
  // (precisely between Cr8.cpp:727 dequeue and :780 publish/record), plus one unread stale
  // block in queue_, then execute BOTH stop() AND sequential restart start() while
  // consumer1 is STILL holding that dequeued old block!
  auto inFlightBlock = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.60f, 3);
  auto staleQueuedBlock = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.12f, 99);
  buffers[0]->lock();
  emit_mock_block(state, inFlightBlock, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] { return blah2::Cr8TestAccess::queue_size(cr8) == 0; }));
  emit_mock_block(state, staleQueuedBlock, kRealDlcrBlockSamples, 0);
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 1);

  // Stop while staleQueuedBlock is unread AND consumer1 still holds dequeued inFlightBlock.
  cr8.stop();
  const auto preRestartStats = cr8.telemetry();
  const auto preRestartPos = cr8.sample_time_position();
  const uint64_t oldEpoch = preRestartPos.epoch;
  REQUIRE(oldEpoch == 0);
  REQUIRE(preRestartPos.nextSample == 2 * kRealDlcrBlockSamples);
  REQUIRE(preRestartStats.samplesPublishedPerChannel == 2 * kRealDlcrBlockSamples);
  REQUIRE(preRestartStats.discontinuities == 0);
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 0);

  // Run 2: Sequential restart WHILE consumer1 STILL holds the dequeued Run-1 inFlightBlock!
  // Restart advances sampleEpoch monotonically (0 -> 1), resets nextEpochSample to 0,
  // and enqueues EXACTLY ONE explicit restart discontinuity marker.
  cr8.start();
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 1);
  REQUIRE(blah2::Cr8TestAccess::front_is_discontinuity(cr8) == true);
  REQUIRE(blah2::Cr8TestAccess::front_discontinuity_epoch(cr8) == oldEpoch + 1);
  REQUIRE(blah2::Cr8TestAccess::front_discontinuity_reason(cr8).find("restarted") != std::string::npos);

  const auto justRestartedPos = cr8.sample_time_position();
  const uint64_t newEpoch = justRestartedPos.epoch;
  REQUIRE(newEpoch > oldEpoch);
  REQUIRE(newEpoch == oldEpoch + 1);
  REQUIRE(justRestartedPos.nextSample == 0);
  REQUIRE(justRestartedPos.available == false);

  // Now release buffers[0] so the old consumer1 resumes AFTER restart has already bumped
  // sampleEpoch and reset nextEpochSample=0. Generation-fenced publication/recording MUST
  // discard inFlightBlock without appending to buffers, incrementing samplesPublished,
  // calling record_block, or mutating sampleEpoch/nextEpochSample, and consumer1 must exit.
  buffers[0]->unlock();
  consumer1.join();

  REQUIRE(cr8.telemetry().samplesPublishedPerChannel == 2 * kRealDlcrBlockSamples);
  REQUIRE(cr8.telemetry().discontinuities == 0);
  REQUIRE(cr8.sample_time_position().epoch == newEpoch);
  REQUIRE(cr8.sample_time_position().nextSample == 0);
  REQUIRE(cr8.sample_time_position().available == false);
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 1);
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == 0);
    buffers[ch]->unlock();
  }

  std::thread consumer2([&] { cr8.process(buffers); });

  // Wait for consumer2 to consume the single restart discontinuity marker.
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 1 &&
      cr8.telemetry().discontinuities == preRestartStats.discontinuities + 1;
  }));
  REQUIRE(cr8.sample_time_position().epoch == newEpoch);
  REQUIRE(cr8.sample_time_position().nextSample == 0);
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == 0);
    buffers[ch]->unlock();
  }

  // Push fresh post-restart 87,040-sample IQ blocks and verify exact lineage & payload.
  auto run2Block0 = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.95f, 42);
  emit_mock_block(state, run2Block0, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));

  const auto postRestartPos0 = cr8.sample_time_position();
  const auto postRestartStats0 = cr8.telemetry();
  REQUIRE(postRestartPos0.available == true);
  REQUIRE(postRestartPos0.epoch == newEpoch);
  REQUIRE(postRestartPos0.nextSample == kRealDlcrBlockSamples);
  REQUIRE(postRestartStats0.discontinuities == preRestartStats.discontinuities + 1);
  REQUIRE(postRestartStats0.samplesPublishedPerChannel == 3 * kRealDlcrBlockSamples);

  // Verify ZERO duplicate (sampleEpoch, sampleIndex) lineage vs every pre-stop published span!
  const PublishedSpan postSpan0{postRestartPos0.epoch, 0, postRestartPos0.nextSample};
  for (const auto& prev : preStopSpans) {
    const bool sameEpoch = (prev.epoch == postSpan0.epoch);
    const bool overlapsSamples = (prev.startSample < postSpan0.endSample) &&
      (postSpan0.startSample < prev.endSample);
    REQUIRE_FALSE((sameEpoch && overlapsSamples));
  }

  // Verify delivered IQ matches run2Block0 across all 8 channels (NOT staleQueuedBlock or inFlightBlock!).
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    REQUIRE(buffers[ch]->get_length() == kRealDlcrBlockSamples);
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained.size() == kRealDlcrBlockSamples);
    for (std::size_t idx : {std::size_t{0}, std::size_t{19}, std::size_t{43520}, kRealDlcrBlockSamples - 1}) {
      REQUIRE(drained[idx].real() == Catch::Approx(run2Block0[ch][idx].re).margin(1e-6f));
      REQUIRE(drained[idx].imag() == Catch::Approx(run2Block0[ch][idx].im).margin(1e-6f));
    }
  }

  // Emit a second post-restart block and confirm contiguous progression within newEpoch.
  auto run2Block1 = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.80f, 55);
  emit_mock_block(state, run2Block1, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));
  REQUIRE(cr8.sample_time_position().epoch == newEpoch);
  REQUIRE(cr8.sample_time_position().nextSample == 2 * kRealDlcrBlockSamples);
  REQUIRE(cr8.telemetry().discontinuities == preRestartStats.discontinuities + 1);

  cr8.stop();
  consumer2.join();

  // Run 3: Verify stop() with unread queued IQ when no consumer is running ALSO discards stale IQ
  // and emits one explicit restart discontinuity with epoch == newEpoch + 1.
  cr8.start();
  auto unconsumedStale = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.15f, 77);
  emit_mock_block(state, unconsumedStale, kRealDlcrBlockSamples, 0);
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 2);  // restart marker + unconsumed block
  cr8.stop();
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 0);

  cr8.start();
  REQUIRE(blah2::Cr8TestAccess::queue_size(cr8) == 1);
  REQUIRE(blah2::Cr8TestAccess::front_is_discontinuity(cr8) == true);
  const uint64_t epoch3 = cr8.sample_time_position().epoch;
  REQUIRE(epoch3 > newEpoch);
  REQUIRE(cr8.sample_time_position().nextSample == 0);

  std::thread consumer3([&] { cr8.process(buffers); });
  REQUIRE(wait_until([&] {
    return cr8.processing_epoch() == initialProcEpoch + 2 &&
      cr8.telemetry().discontinuities == preRestartStats.discontinuities + 2;
  }));
  auto run3Block = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.90f, 88);
  emit_mock_block(state, run3Block, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    buffers[0]->lock();
    const auto len = buffers[0]->get_length();
    buffers[0]->unlock();
    return len == kRealDlcrBlockSamples;
  }));
  REQUIRE(cr8.sample_time_position().epoch == epoch3);
  REQUIRE(cr8.sample_time_position().nextSample == kRealDlcrBlockSamples);
  REQUIRE(cr8.telemetry().discontinuities == preRestartStats.discontinuities + 2);
  for (std::size_t ch = 0; ch < 8; ++ch) {
    buffers[ch]->lock();
    std::vector<std::complex<float>> drained;
    buffers[ch]->drain_front_float_into(static_cast<uint32_t>(kRealDlcrBlockSamples), drained);
    buffers[ch]->unlock();
    REQUIRE(drained[0].real() == Catch::Approx(run3Block[ch][0].re).margin(1e-6f));
    REQUIRE(drained[0].imag() == Catch::Approx(run3Block[ch][0].im).margin(1e-6f));
  }

  cr8.stop();
  consumer3.join();
}

TEST_CASE("Cr8 recording-enabled first-block-vs-stop contention has no lock cycle and preserves metadata and restart integrity") {
  struct ProvenanceHookCr8 final : public Cr8 {
    using Cr8::Cr8;
    mutable std::mutex hookMtx;
    mutable std::condition_variable hookCv;
    mutable std::atomic<bool> oneShotArmed{false};
    mutable bool entered{false};
    mutable bool released{false};
    mutable int provenanceCalls{0};

    void arm_one_shot() {
      std::lock_guard<std::mutex> lock(hookMtx);
      entered = false;
      released = false;
      oneShotArmed.store(true, std::memory_order_release);
    }

    bool wait_entered(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000)) {
      std::unique_lock<std::mutex> lock(hookMtx);
      return hookCv.wait_for(lock, timeout, [&] { return entered; });
    }

    void release() {
      {
        std::lock_guard<std::mutex> lock(hookMtx);
        released = true;
      }
      hookCv.notify_all();
    }

    std::string recording_provenance_json() const override {
      if (oneShotArmed.exchange(false, std::memory_order_acq_rel)) {
        std::unique_lock<std::mutex> lock(hookMtx);
        ++provenanceCalls;
        entered = true;
        hookCv.notify_all();
        hookCv.wait_for(lock, std::chrono::milliseconds(5000), [&] { return released; });
      }
      return Cr8::recording_provenance_json();
    }
  };

  const auto tempDir = std::filesystem::temp_directory_path() / "vectorwarp-cr8-rec-contention";
  std::error_code ec;
  std::filesystem::remove_all(tempDir, ec);
  std::filesystem::create_directories(tempDir, ec);

  constexpr std::size_t kRealDlcrBlockSamples = 87040;
  MockDlcrState state;
  state.deviceSerial = "CR8-REC-0042";
  auto api = make_mock_api(state);
  bool saveIq = true;
  Cr8::Settings settings;
  settings.ringBlocks = 8;
  settings.clockSource = "internal";
  settings.requireCoherent = true;

  const std::string recPrefix = tempDir.string();
  ProvenanceHookCr8 cr8("Cr8", 539000000u, 12500000u, recPrefix, &saveIq, 8, settings, api);

  std::vector<std::unique_ptr<IqData>> owned;
  std::vector<IqData*> buffers;
  for (std::size_t ch = 0; ch < 8; ++ch) {
    owned.push_back(std::make_unique<IqData>(static_cast<uint32_t>(kRealDlcrBlockSamples * 4)));
    owned.back()->enable_ring_capture();
    buffers.push_back(owned.back().get());
  }

  auto blockA = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.70f, 11);
  auto blockB = make_distinct_channel_planes(kRealDlcrBlockSamples, 0.85f, 22);

  // 1) Deterministic first-recorded-block-vs-stop contention (4 rounds, zero sleep-offset reliance):
  //    One-shot recording_provenance_json() override signals entry while Source::record_block
  //    holds publishMutex_, gates while Cr8::stop() acquires controlMutex_ and waits on
  //    publishMutex_, then invokes real Cr8::recording_provenance_json(). Under the old
  //    controlMutex_ cycle this deadlocks 100% deterministically on round 0; with leaf
  //    provenanceMutex_ every round completes boundedly and stores actual CR-8 metadata.
  for (int round = 0; round < 4; ++round) {
    const uint64_t discBefore = cr8.telemetry().discontinuities;
    cr8.start();
    std::atomic<bool> consumerDone{false};
    std::thread consumer([&] {
      cr8.process(buffers);
      consumerDone.store(true, std::memory_order_release);
    });
    if (round > 0) {
      REQUIRE(wait_until([&] {
        return cr8.telemetry().discontinuities == discBefore + 1;
      }, std::chrono::milliseconds(5000)));
    }
    const std::string recFile = cr8.open_file();
    REQUIRE(!recFile.empty());

    // Arm one-shot hook AFTER open_file(), then emit the first block of the epoch.
    cr8.arm_one_shot();
    emit_mock_block(state, blockA, kRealDlcrBlockSamples, 0);
    REQUIRE(cr8.wait_entered(std::chrono::milliseconds(5000)));

    // Launch concurrent stop() while consumer is deterministically parked inside
    // Source::record_block -> recording_block_metadata -> recording_provenance_json()
    // holding publishMutex_.
    std::atomic<bool> stopEntered{false};
    std::atomic<bool> stopDone{false};
    std::thread stopper([&] {
      stopEntered.store(true, std::memory_order_release);
      cr8.stop();
      stopDone.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] {
      return stopEntered.load(std::memory_order_acquire);
    }, std::chrono::milliseconds(5000)));
    // Give stopper a brief moment to enter controlMutex_ and block on publishMutex_,
    // then release the one-shot gate so real Cr8::recording_provenance_json() runs!
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    cr8.release();

    REQUIRE(wait_until([&] {
      return stopDone.load(std::memory_order_acquire) &&
        consumerDone.load(std::memory_order_acquire);
    }, std::chrono::milliseconds(5000)));
    stopper.join();
    consumer.join();

    REQUIRE(cr8.recording_status().samples == kRealDlcrBlockSamples);
    cr8.close_file();
    {
      const std::string sidecarPath = recFile + ".provenance.json";
      std::ifstream sidecar(sidecarPath);
      REQUIRE(sidecar.good());
      std::string sidecarJson((std::istreambuf_iterator<char>(sidecar)),
        std::istreambuf_iterator<char>());
      REQUIRE(sidecarJson.find("vectorwarp-cr8-recording-details-v1") != std::string::npos);
      REQUIRE(sidecarJson.find("CR8-REC-0042") != std::string::npos);
      REQUIRE(sidecarJson.find("\"devInfoAvailable\":true") != std::string::npos);
    }
    for (auto* b : buffers) {
      b->lock();
      b->clear();
      b->unlock();
    }
  }
  REQUIRE(cr8.provenanceCalls == 4);

  // 2) Active recording metadata + retune startup receipt + held-block sequential restart
  //    integrity under active recording + deterministic overflow-discontinuity-vs-stop test.
  const uint64_t discBeforeRun1 = cr8.telemetry().discontinuities;
  cr8.start();
  std::thread consumerRun1([&] { cr8.process(buffers); });
  REQUIRE(wait_until([&] {
    return cr8.telemetry().discontinuities == discBeforeRun1 + 1;
  }, std::chrono::milliseconds(5000)));

  const std::string verifiedFile = cr8.open_file();
  REQUIRE(!verifiedFile.empty());

  emit_mock_block(state, blockA, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    return cr8.recording_status().samples >= kRealDlcrBlockSamples;
  }, std::chrono::milliseconds(5000)));
  const auto recordedAfterBlock1 = cr8.recording_status().samples;
  REQUIRE(recordedAfterBlock1 == kRealDlcrBlockSamples);

  // Verify actual recorded metadata JSON contains real CR-8 provenance snapshot fields.
  const std::string provText = cr8.recording_provenance_json();
  REQUIRE(provText.find("\"vectorwarp-cr8-recording-details-v1\"") != std::string::npos);
  REQUIRE(provText.find("\"CR8-REC-0042\"") != std::string::npos);
  REQUIRE(provText.find("\"devInfoAvailable\":true") != std::string::npos);
  REQUIRE(provText.find("\"experimental\":true") != std::string::npos);
  REQUIRE(provText.find("\"hardwareQualified\":false") != std::string::npos);

  // Verify sidecar provenance file written alongside recording carries real CR-8 metadata.
  cr8.close_file();
  {
    const std::string sidecarPath = verifiedFile + ".provenance.json";
    std::ifstream sidecar(sidecarPath);
    REQUIRE(sidecar.good());
    std::string sidecarJson((std::istreambuf_iterator<char>(sidecar)),
      std::istreambuf_iterator<char>());
    REQUIRE(sidecarJson.find("vectorwarp-cr8-recording-details-v1") != std::string::npos);
    REQUIRE(sidecarJson.find("CR8-REC-0042") != std::string::npos);
  }

  // Verify startup_receipt_json() reflects updated frequency after retune() (not stale).
  cr8.retune(551000000u);
  REQUIRE(cr8.startup_receipt_json().find("551000000") != std::string::npos);
  REQUIRE(wait_until([&] {
    return cr8.telemetry().discontinuities == discBeforeRun1 + 2;
  }, std::chrono::milliseconds(5000)));

  // Re-open recording, hold consumerRun1 on a dequeued Run-1 block across BOTH stop() and
  // restart start(), then release consumerRun1 and verify zero stale IQ recorded or published!
  const std::string preRestartRecFile = cr8.open_file();
  REQUIRE(!preRestartRecFile.empty());
  for (auto* b : buffers) {
    b->lock();
    b->clear();
    b->unlock();
  }
  const auto samplesBeforeHold = cr8.telemetry().samplesPublishedPerChannel;
  buffers[0]->lock();
  emit_mock_block(state, blockA, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] { return blah2::Cr8TestAccess::queue_size(cr8) == 0; },
    std::chrono::milliseconds(5000)));

  // Stop + restart while consumerRun1 still holds dequeued blockA AND recording is active!
  cr8.stop();
  const uint64_t epochBeforeRestart = cr8.sample_time_position().epoch;
  cr8.start();
  const uint64_t epochAfterRestart = cr8.sample_time_position().epoch;
  REQUIRE(epochAfterRestart == epochBeforeRestart + 1);

  buffers[0]->unlock();
  consumerRun1.join();

  // Stale held block MUST NOT have been published OR recorded!
  REQUIRE(cr8.telemetry().samplesPublishedPerChannel == samplesBeforeHold);
  REQUIRE(cr8.recording_status().samples == 0);
  REQUIRE(cr8.sample_time_position().epoch == epochAfterRestart);
  REQUIRE(cr8.sample_time_position().nextSample == 0);
  try { cr8.close_file(); } catch (const std::exception&) {}

  // Now run consumerRun2, process restart discontinuity, open Run-2 recording, and record blockB.
  const uint64_t discBeforeRun2 = cr8.telemetry().discontinuities;
  std::thread consumerRun2([&] { cr8.process(buffers); });
  REQUIRE(wait_until([&] {
    return cr8.telemetry().discontinuities == discBeforeRun2 + 1;
  }, std::chrono::milliseconds(5000)));
  const std::string restartRecFile = cr8.open_file();
  REQUIRE(!restartRecFile.empty());
  emit_mock_block(state, blockB, kRealDlcrBlockSamples, 0);
  REQUIRE(wait_until([&] {
    return cr8.telemetry().samplesPublishedPerChannel == samplesBeforeHold + kRealDlcrBlockSamples &&
      cr8.recording_status().samples == kRealDlcrBlockSamples;
  }, std::chrono::milliseconds(5000)));
  REQUIRE(cr8.sample_time_position().epoch == epochAfterRestart);
  REQUIRE(cr8.sample_time_position().nextSample == kRealDlcrBlockSamples);

  // Deterministic FIFO overflow discontinuity recording path vs concurrent stop() (no deadlock).
  {
    std::vector<std::unique_ptr<IqData>> tinyOwned;
    std::vector<IqData*> tinyBufs;
    for (std::size_t ch = 0; ch < 8; ++ch) {
      tinyOwned.push_back(std::make_unique<IqData>(static_cast<uint32_t>(kRealDlcrBlockSamples / 2)));
      tinyOwned.back()->enable_ring_capture();
      tinyBufs.push_back(tinyOwned.back().get());
    }
    cr8.stop();
    consumerRun2.join();
    cr8.close_file();

    const uint64_t discBeforeOvf = cr8.telemetry().discontinuities;
    cr8.start();
    std::atomic<bool> ovfConsumerDone{false};
    std::thread ovfConsumer([&] {
      cr8.process(tinyBufs);
      ovfConsumerDone.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] {
      return cr8.telemetry().discontinuities == discBeforeOvf + 1;
    }, std::chrono::milliseconds(5000)));
    const std::string ovfFile = cr8.open_file();
    REQUIRE(!ovfFile.empty());
    // Arm one-shot hook so overflow's recording_epoch_discontinuity -> recording_failed ->
    // recording_provenance_json() under publishMutex_ deterministically overlaps stop()!
    cr8.arm_one_shot();
    emit_mock_block(state, blockB, kRealDlcrBlockSamples, 0);
    REQUIRE(cr8.wait_entered(std::chrono::milliseconds(5000)));
    std::atomic<bool> ovfStopEntered{false};
    std::atomic<bool> ovfStopDone{false};
    std::thread ovfStopper([&] {
      ovfStopEntered.store(true, std::memory_order_release);
      cr8.stop();
      ovfStopDone.store(true, std::memory_order_release);
    });
    REQUIRE(wait_until([&] {
      return ovfStopEntered.load(std::memory_order_acquire);
    }, std::chrono::milliseconds(5000)));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    cr8.release();
    REQUIRE(wait_until([&] {
      return ovfStopDone.load(std::memory_order_acquire) &&
        ovfConsumerDone.load(std::memory_order_acquire);
    }, std::chrono::milliseconds(5000)));
    ovfStopper.join();
    ovfConsumer.join();
    try { cr8.close_file(); } catch (const std::exception&) {}
    REQUIRE(cr8.provenanceCalls == 5);
  }

  // Confirm recorded Run-2 file reads back exact Run-2 payload (never stale Run-1 blockA).
  {
    blah2::ReplayOptions opts;
    opts.format = "blah2";
    opts.receiver = "Cr8";
    opts.channels = 8;
    opts.sampleRate = 12500000u;
    opts.frequency = 551000000u;
    blah2::RecordingReader reader(restartRecFile, opts);
    REQUIRE(reader.metadata().channels == 8);
    REQUIRE(reader.metadata().samples == kRealDlcrBlockSamples);
    blah2::IqBlock recorded;
    REQUIRE(reader.read(recorded));
    REQUIRE(recorded.size() == 8);
    REQUIRE(recorded[0].size() == kRealDlcrBlockSamples);
    for (std::size_t ch = 0; ch < 8; ++ch) {
      REQUIRE(recorded[ch][0].real() == Catch::Approx(blockB[ch][0].re).margin(1e-6f));
      REQUIRE(recorded[ch][0].imag() == Catch::Approx(blockB[ch][0].im).margin(1e-6f));
    }
  }

  std::filesystem::remove_all(tempDir, ec);
}
