#include "capture/usrp/UsrpReadback.h"
#include "capture/usrp/UsrpCoherence.h"
#include "capture/usrp/UsrpDeviceTime.h"
#include "capture/usrp/UsrpSettings.h"
#include "capture/usrp/UsrpStream.h"
#include "capture/usrp/UsrpInputQuality.h"
#include "data/meta/EventTime.h"
#include <array>
#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>
#if defined(OVERFLOW)
#undef OVERFLOW
#endif
struct Spec { std::string value = "A:A A:B"; std::string to_string() const { return value; } };
struct RxInfo {
  std::array<std::pair<std::string, std::string>, 5> values;
  bool has_key(const std::string& key) const {
    for (const auto& item : values) if (item.first == key) return true;
    return false;
  }
  std::string get(const std::string& key) const {
    for (const auto& item : values) if (item.first == key) return item.second;
    throw std::out_of_range(key);
  }
};
struct Receiver {
  size_t count = 2;
  size_t boards = 1;
  Spec spec;
  std::string motherboard = "B210", clockSource = "internal", timeSource = "internal";
  std::array<double, 2> rate{2000000, 2000000}, bandwidth{2000000, 2000000}, frequency{100000000, 100000000}, gain{10, 20};
  std::array<std::string, 2> antenna{"RX2", "RX2"};
  std::vector<std::string> calls;
  int coerceChannel = -1;
  bool mismatchedIdentity = false;
  bool unavailableIdentity = false;
  bool rejectClockSource = false;
  void set_clock_source(const std::string& source, size_t board = 0) { assert(board == 0); if (!rejectClockSource) clockSource = source; calls.push_back("clock:" + source); }
  void set_time_source(const std::string& source, size_t board = 0) { assert(board == 0); if (!rejectClockSource) timeSource = source; calls.push_back("time:" + source); }
  void set_rx_subdev_spec(Spec value, size_t board) { assert(board == 0); spec = value; calls.push_back("subdev"); }
  void set_rx_rate(double value, size_t channel) {
    rate[channel] = value + (coerceChannel == static_cast<int>(channel) ? 1 : 0);
    calls.push_back("rate" + std::to_string(channel));
  }
  void set_rx_bandwidth(double value, size_t channel) { bandwidth[channel] = value; calls.push_back("bw" + std::to_string(channel)); }
  void set_rx_freq(double value, size_t channel) { frequency[channel] = value; calls.push_back("freq" + std::to_string(channel)); }
  void set_rx_gain(double value, size_t channel) { gain[channel] = value; calls.push_back("gain" + std::to_string(channel)); }
  void set_rx_antenna(std::string value, size_t channel) { antenna[channel] = value; calls.push_back("antenna" + std::to_string(channel)); }
  size_t get_rx_num_channels() { return count; }
  Spec get_rx_subdev_spec(size_t) { return spec; }
  double get_rx_rate(size_t channel) { return rate[channel]; }
  double get_rx_freq(size_t channel) { return frequency[channel]; }
  double get_rx_gain(size_t channel) { return gain[channel]; }
  std::string get_rx_antenna(size_t channel) { return antenna[channel]; }
  size_t get_num_mboards() { return boards; }
  std::string get_mboard_name(size_t) { return motherboard; }
  std::string get_clock_source(size_t) { return clockSource; }
  std::string get_time_source(size_t) { return timeSource; }
  RxInfo get_usrp_rx_info(size_t channel) {
    if (unavailableIdentity) throw std::runtime_error("identity unavailable");
    RxInfo info;
    info.values = {{{"mboard_id", "B210"}, {"mboard_serial",
      channel && mismatchedIdentity ? "other-board" : "31ABC42"},
      {"rx_id", "B210 RX"}, {"rx_serial", "31ABC42"},
      {"rx_subdev_name", channel ? "B" : "A"}}};
    return info;
  }
};
void verify(Receiver& value) { verify_usrp_readback(value, 100000000, 2000000, {10, 20}, {"RX2", "RX2"}, "A:A A:B"); }
void rejects(Receiver value) {
  bool rejected = false;
  try { verify(value); } catch (const std::exception&) { rejected = true; }
  assert(rejected);
}
int main() {
  {
    UsrpInputQuality quality;
    quality.reset({41.0, 38.0});
    std::array<std::complex<float>, 4096> first, second;
    for (std::size_t index = 0; index < first.size(); ++index) {
      first[index] = {.25f, -.5f};
      second[index] = {index % 1024 == 0 ? -1.0f : .125f, .25f};
    }
    for (unsigned block = 0; block < 512; ++block)
      quality.observe(first.data(), second.data(), first.size());
    const auto input = quality.snapshot();
    assert(input.available);
    assert(input.channels[0].gainDb == 41.0 && input.channels[1].gainDb == 38.0);
    assert(input.channels[0].sampledComponents >= 131072);
    assert(input.channels[0].railFraction == 0.0 && input.channels[1].railFraction > 0.0);
    assert(std::abs(input.channels[0].p999Fraction - .5) < .002);
    assert(std::abs(input.channels[0].rmsFraction - std::sqrt(.15625)) < .001);
  }
  {
    const auto event = blah2::usrp_cpi_midpoint_time(3, 40000000, 7, 14,
      2000000, "internal", "internal", "B210", "A:A A:B");
    assert(event.deviceTimeAvailable && !event.estimateAvailable);
    assert(event.epoch == 3);
    assert(blah2::event_time_milliseconds(event, 1234) == 1234);
    rapidjson::Document document(rapidjson::kObjectType);
    document.AddMember("eventTime",
      blah2::event_time_json(event, document.GetAllocator()),
      document.GetAllocator());
    const auto& encoded = document["eventTime"];
    assert(!encoded["exact"].GetBool() && !encoded["uncertaintyBounded"].GetBool());
    assert(encoded["estimateNs"].IsNull() && encoded["deviceTimeAvailable"].GetBool());
    assert(std::string(encoded["epoch"].GetString()) == "3");
    assert(std::string(encoded["deviceTimeMidpointTickNumerator"].GetString()) == "80000021");
    assert(encoded["deviceTimeMidpointTickDenominator"].GetInt() == 2);
    // Fallback host-clock timestamps must target the CPI midpoint (plus live
    // sample-clock queue age) without inventing USB latency or promoting UTC.
    // Replay keeps its wall-clock fallback untouched (liveStream == false).
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, 0ULL, 30720000U, true) == 1800000000250ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, 7680000ULL, 30720000U, true) == 1800000000000ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, 0ULL, 30720000U, false) == 1800000000500ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, 7680000ULL, 30720000U, false) == 1800000000500ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 1000000ULL, 500000ULL, 2000000U, true) == 1800000000000ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 1000000ULL, 0ULL, 0U, true) == 1800000000500ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(100000ULL, 15360000ULL, 0ULL, 30720000U, true) == 0ULL);
    assert(blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, std::numeric_limits<uint64_t>::max(), 30720000U, true) == 0ULL);
    assert(blah2::event_time_milliseconds(event,
      blah2::fallback_cpi_midpoint_milliseconds(1800000000500000ULL, 15360000ULL, 0ULL, 30720000U, true)) == 1800000000250ULL);
    const auto krakenMidpoint = blah2::kraken_cpi_midpoint_time(1800000000000000000LL, 1, 0, 1200000, 2400000);
    assert(blah2::event_time_milliseconds(krakenMidpoint, 999ULL) == 1800000000250ULL);
  }
  struct Time {
    int64_t tick = 0;
    int64_t to_ticks(double) const { return tick; }
    double get_real_secs() const { return double(tick) / 2000000.0; }
    int64_t get_full_secs() const { return tick / 2000000; }
    double get_frac_secs() const {
      return double(tick % 2000000) / 2000000.0;
    }
  };
  struct TimedMetadata {
    bool has_time_spec = true;
    Time time_spec;
  };
  {
    UsrpDeviceTime deviceTime(2000000);
    auto first = deviceTime.validate(TimedMetadata{true, {40000000}}, 7);
    deviceTime.commit(first);
    auto second = deviceTime.validate(TimedMetadata{true, {40000007}}, 7);
    deviceTime.commit(second);
    const auto snapshot = deviceTime.snapshot();
    assert(snapshot.available && snapshot.epoch == 0 && snapshot.epochTick == 40000000);
    assert(snapshot.nextTick == 40000014 && snapshot.samples == 14 && snapshot.blocks == 2);
    for (const auto invalid : {TimedMetadata{false, {40000014}},
                               TimedMetadata{true, {40000013}},
                               TimedMetadata{true, {40000015}}}) {
      bool rejected = false;
      try { deviceTime.validate(invalid, 7); } catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
    assert(deviceTime.snapshot().samples == 14);
    deviceTime.discontinuity();
    assert(!deviceTime.snapshot().available && deviceTime.snapshot().epoch == 1);
    const auto candidate = deviceTime.validate(TimedMetadata{true, {50000000}}, 7);
    const auto continuation = deviceTime.validate_after(
      TimedMetadata{true, {50000007}}, 7, candidate);
    deviceTime.commit(candidate); deviceTime.commit(continuation);
    assert(deviceTime.snapshot().available && deviceTime.snapshot().epoch == 1 &&
      deviceTime.snapshot().samples == 14);
  }
  {
    struct FractionalTime {
      double seconds = 0;
      int64_t to_ticks(double rate) const {
        return std::llround(seconds * rate);
      }
      double get_real_secs() const { return seconds; }
      int64_t get_full_secs() const {
        return static_cast<int64_t>(std::floor(seconds));
      }
      double get_frac_secs() const { return seconds - std::floor(seconds); }
    };
    struct FractionalMetadata {
      bool has_time_spec = true;
      FractionalTime time_spec;
    };
    constexpr double requestedRate = 24576000.0;
    constexpr double appliedRate = 24576000.13882506;
    constexpr uint64_t blockSamples = 4092;
    UsrpDeviceTime requestedClock(requestedRate);
    for (uint64_t block = 0; block < 30000; ++block) {
      const FractionalMetadata metadata{true,
        {static_cast<double>(block * blockSamples) / requestedRate}};
      const auto requested = requestedClock.validate(metadata, blockSamples);
      requestedClock.commit(requested);
    }
    assert(requestedClock.snapshot().samples == 30000 * blockSamples);
    // Relative continuity must retain sub-sample precision at epoch-sized UHD
    // times; converting the absolute timestamp to double first does not.
    struct SplitTime {
      int64_t whole = 0;
      double fractional = 0;
      int64_t to_ticks(double rate) const {
        return std::llround(static_cast<long double>(whole) * rate +
          static_cast<long double>(fractional) * rate);
      }
      double get_real_secs() const { return whole + fractional; }
      int64_t get_full_secs() const { return whole; }
      double get_frac_secs() const { return fractional; }
    };
    struct SplitMetadata { bool has_time_spec = true; SplitTime time_spec; };
    UsrpDeviceTime epochClock(requestedRate);
    constexpr int64_t epoch = 1700000000;
    for (const int64_t offset : {1, 3, 5}) {
      UsrpDeviceTime offsetClock(requestedRate);
      const auto first = offsetClock.validate(SplitMetadata{true,
        {epoch, static_cast<double>(offset) / requestedRate}}, blockSamples);
      assert(first.firstTick == epoch * int64_t(requestedRate) + offset);
    }
    for (uint64_t block = 0; block < 30000; ++block) {
      const long double offset = static_cast<long double>(block * blockSamples) /
        requestedRate;
      const auto whole = static_cast<int64_t>(std::floor(offset));
      const SplitMetadata metadata{true,
        {epoch + whole, static_cast<double>(offset - whole)}};
      const auto observed = epochClock.validate(metadata, blockSamples);
      epochClock.commit(observed);
    }
    assert(epochClock.snapshot().samples == 30000 * blockSamples);
    // Once an epoch is established, continuity uses only split relative time;
    // an opaque absolute conversion must never be invoked again.
    struct NoAbsoluteTime {
      int64_t whole = 0;
      double fractional = 0;
      int64_t to_ticks(double) const { throw std::runtime_error("unexpected absolute conversion"); }
      int64_t get_full_secs() const { return whole; }
      double get_frac_secs() const { return fractional; }
    };
    struct NoAbsoluteMetadata { bool has_time_spec = true; NoAbsoluteTime time_spec; };
    const auto continued = epochClock.validate(NoAbsoluteMetadata{true,
      {epoch + 4, static_cast<double>(30000 * blockSamples) / requestedRate - 4}},
      blockSamples);
    assert(continued.firstTick == epochClock.snapshot().nextTick);
    for (const auto fractional : {std::numeric_limits<double>::quiet_NaN(), -0.1, 1.0}) {
      bool rejected = false;
      try { epochClock.validate(NoAbsoluteMetadata{true, {epoch, fractional}}, blockSamples); }
      catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
    UsrpDeviceTime overflowClock(1.0);
    bool overflowRejected = false;
    try { overflowClock.validate(NoAbsoluteMetadata{true,
      {std::numeric_limits<int64_t>::max(), .75}}, 1); }
    catch (const std::exception&) { overflowRejected = true; }
    assert(overflowRejected);
    // A sub-hertz readback residue must not accumulate into false gaps.
    UsrpDeviceTime residueClock(requestedRate);
    residueClock.configure_sample_rate(appliedRate);
    for (uint64_t block = 0; block < 30000; ++block) {
      const FractionalMetadata metadata{true,
        {static_cast<double>(block * blockSamples) / requestedRate}};
      const auto observation = residueClock.validate(metadata, blockSamples);
      residueClock.commit(observation);
    }
    assert(residueClock.snapshot().samples == 30000 * blockSamples);
  }
  struct Metadata {
    enum Error { ERROR_CODE_NONE, TIMEOUT, OVERFLOW, BROKEN_CHAIN, BAD_PACKET };
    Error error_code = ERROR_CODE_NONE;
    bool out_of_sequence = false;
    std::string strerror() const { return "mock receive error"; }
  } metadata;
  verify_usrp_receive_capacity(4096);
  verify_usrp_receive(metadata, 4096, 4096);
  for (auto error : {Metadata::TIMEOUT, Metadata::OVERFLOW, Metadata::BROKEN_CHAIN, Metadata::BAD_PACKET}) {
    metadata.error_code = error;
    bool rejected = false;
    try { verify_usrp_receive(metadata, 100, 4096); }
    catch (const std::exception& failure) { rejected = true; assert(std::string(failure.what()).find("automatic requalification") != std::string::npos); }
    assert(rejected);
  }
  metadata.error_code = Metadata::ERROR_CODE_NONE;
  metadata.out_of_sequence = true;
  try { verify_usrp_receive(metadata, 100, 4096); assert(false); } catch (const std::exception&) {}
  metadata.out_of_sequence = false;
  try { verify_usrp_receive(metadata, 4097, 4096); assert(false); } catch (const std::exception&) {}
  for (std::size_t capacity : {0u, (1u << 20) + 1}) {
    try { verify_usrp_receive_capacity(capacity); assert(false); } catch (const std::exception&) {}
  }
  for (double rate : {2000000.0, 6000000.0, 20000000.0}) {
    Receiver applied;
    apply_usrp_settings(applied, Spec{"A:B A:A"}, 527000000, rate, {11.5, 22.5}, {"RX2", "TX/RX"});
    assert(applied.calls == std::vector<std::string>({"clock:internal", "time:internal", "subdev", "antenna0", "rate0", "bw0", "freq0", "gain0", "antenna1", "rate1", "bw1", "freq1", "gain1"}));
    Receiver gpsdo;
    apply_usrp_settings(gpsdo, Spec{"A:A A:B"}, 527000000, rate, {11.5, 22.5}, {"RX2", "RX2"}, "gpsdo");
    assert(gpsdo.clockSource == "gpsdo" && gpsdo.timeSource == "gpsdo");
    {
      Receiver refused; refused.rejectClockSource = true;
      bool rejected = false;
      try { apply_usrp_settings(refused, Spec{"A:A A:B"}, 527000000, rate, {10, 20}, {"RX2", "RX2"}, "gpsdo"); }
      catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
    {
      Receiver badTiming;
      bool rejected = false;
      try { apply_usrp_settings(badTiming, Spec{"A:A A:B"}, 527000000, rate, {10, 20}, {"RX2", "RX2"}, "external"); }
      catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
    assert(applied.rate[0] == rate && applied.rate[1] == rate);
    assert(applied.frequency[0] == 527000000 && applied.frequency[1] == 527000000);
    assert(applied.gain[0] == 11.5 && applied.gain[1] == 22.5);
    assert(applied.antenna[0] == "RX2" && applied.antenna[1] == "TX/RX");
    for (int channel : {0, 1}) {
      Receiver coerced; coerced.coerceChannel = channel;
      bool rejected = false;
      try { apply_usrp_settings(coerced, Spec{}, 527000000, rate, {10, 20}, {"RX2", "RX2"}); }
      catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
    Receiver duplicate;
    duplicate.spec.value = "A:A A:A";
    bool duplicateRejected = false;
    try { attest_usrp_coherence(duplicate, "A:A A:A"); }
    catch (const std::exception&) { duplicateRejected = true; }
    assert(duplicateRejected);
  }
  Receiver matched; verify(matched);
  {
    const auto attestation = attest_usrp_coherence(matched, "A:A A:B");
    assert(attestation.motherboards == 1 && attestation.channels == 2);
    assert(attestation.motherboard == "B210" && attestation.clockSource == "internal");
    assert(attestation.timeSource == "internal" && attestation.subdevices == "A:A A:B");
    assert(attestation.policy == "single-motherboard-b210-v1");
    assert(attestation.identityComplete && attestation.motherboardId == "B210" &&
      attestation.motherboardSerial == "31ABC42" &&
      attestation.rxSubdeviceNames[0] == "A" && attestation.rxSubdeviceNames[1] == "B");
    Receiver unavailable;
    unavailable.unavailableIdentity = true;
    const auto provisional = attest_usrp_coherence(unavailable, "A:A A:B");
    assert(!provisional.identityComplete && provisional.motherboardSerial.empty());
    for (int fault = 0; fault < 9; ++fault) {
      Receiver invalid;
      if (fault == 0) invalid.boards = 2;
      if (fault == 1) invalid.count = 1;
      if (fault == 2) invalid.motherboard.clear();
      if (fault == 3) invalid.clockSource.clear();
      if (fault == 4) invalid.timeSource.clear();
      if (fault == 5) invalid.spec.value = "A:B A:A";
      if (fault == 6) invalid.motherboard = "X310";
      if (fault == 7) invalid.spec.value = "A:A A:A";
      if (fault == 8) invalid.mismatchedIdentity = true;
      bool rejected = false;
      try { attest_usrp_coherence(invalid, "A:A A:B"); }
      catch (const std::exception&) { rejected = true; }
      assert(rejected);
    }
  }
  for (size_t channel = 0; channel < 2; ++channel) {
    for (double invalid : {0.0, -1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
      Receiver sampleRate; sampleRate.rate[channel] = invalid; rejects(sampleRate);
      Receiver frequency; frequency.frequency[channel] = invalid; rejects(frequency);
      Receiver gain; gain.gain[channel] = invalid; rejects(gain);
    }
    Receiver coercedRate; coercedRate.rate[channel] += 1; rejects(coercedRate);
    Receiver coercedFrequency; coercedFrequency.frequency[channel] += 2; rejects(coercedFrequency);
    Receiver coercedGain; coercedGain.gain[channel] += 1; rejects(coercedGain);
    Receiver antenna; antenna.antenna[channel] = "TX/RX"; rejects(antenna);
  }
  Receiver count; count.count = 1; rejects(count);
  Receiver mapping; mapping.spec.value = "A:B A:A"; rejects(mapping);
  std::cout << "UHD mocked input-quality, setter/readback, topology attestation and device-time continuity passed. No hardware opened.\n";
}
