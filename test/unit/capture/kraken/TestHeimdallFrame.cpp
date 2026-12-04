#include "capture/kraken/HeimdallFrame.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cstring>
#include <limits>

namespace
{
void write_be_u32(
  std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE>& data,
  std::size_t offset, uint32_t value)
{
  for (std::size_t byte = 0; byte < 4; byte++)
    data[offset + byte] = static_cast<uint8_t>(value >> (8 * (3 - byte)));
}

void append_le_float(std::vector<uint8_t>& data, float value)
{
  uint32_t bits;
  std::memcpy(&bits, &value, sizeof(bits));
  for (std::size_t byte = 0; byte < 4; byte++)
    data.push_back(static_cast<uint8_t>(bits >> (8 * byte)));
}

std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> valid_header()
{
  std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> bytes{};
  write_be_u32(bytes, 0, HeimdallFrame::MAGIC);
  write_be_u32(bytes, 4, 5);
  write_be_u32(bytes, 8, 2);
  write_be_u32(bytes, 12, HeimdallFrame::CALIBRATED);
  return bytes;
}
}

TEST_CASE("Heimdall V2 five-channel frames decode")
{
  const auto bytes = valid_header();
  auto header = HeimdallFrame::decode_header(bytes);
  REQUIRE(header.numChannels == 5);
  REQUIRE(header.samplesPerChannel == 2);
  REQUIRE(HeimdallFrame::is_synchronized_data(header));
  REQUIRE(HeimdallFrame::metadata_size(header) == 40);
  REQUIRE(HeimdallFrame::payload_size(header) == 20);

  std::vector<uint8_t> metadata;
  for (uint32_t channel = 0; channel < 5; channel++)
  {
    append_le_float(metadata, 527000000.0F);
    append_le_float(metadata, 15.0F);
  }
  HeimdallFrame::decode_metadata(header, metadata);
  REQUIRE(header.frequencies[4] == 527000000.0F);
  REQUIRE(header.gains[4] == 15.0F);

  std::vector<uint8_t> payload;
  for (uint32_t channel = 0; channel < 5; channel++)
  {
    payload.push_back(0);
    payload.push_back(64);
    payload.push_back(255);
    payload.push_back(192);
  }
  const auto channels = HeimdallFrame::decode_payload(header, payload);
  REQUIRE(channels.size() == 5);
  REQUIRE(channels[4][0].real() == -1.0F);
  REQUIRE(channels[4][1].real() == 1.0F);
  REQUIRE(channels[4][0].imag() == Catch::Approx(-64.0 / 127.5));
  REQUIRE(channels[4][1].imag() == Catch::Approx(64.0 / 127.5));
}

TEST_CASE("Heimdall V2 removes deterministic per-channel gain bias")
{
  auto bytes = valid_header();
  write_be_u32(bytes, 4, 2);
  write_be_u32(bytes, 8, 4);
  auto header = HeimdallFrame::decode_header(bytes);
  std::vector<uint8_t> metadata;
  for (const float gain : {0.0F, 6.0205999F})
  {
    append_le_float(metadata, 527000000.0F);
    append_le_float(metadata, gain);
  }
  HeimdallFrame::decode_metadata(header, metadata);

  // The second ADC sees twice the voltage solely because its tuner has 6.02 dB
  // more gain.  The decoded antenna-referred waveforms must be identical.
  const std::vector<uint8_t> payload = {
    108, 118, 148, 138, 108, 118, 148, 138,
     88, 108, 168, 148,  88, 108, 168, 148};
  const auto channels = HeimdallFrame::decode_payload(header, payload);
  REQUIRE(channels.size() == 2);
  for (std::size_t sample = 0; sample < 4; ++sample)
  {
    REQUIRE(channels[1][sample].real() ==
      Catch::Approx(channels[0][sample].real()).margin(1e-5));
    REQUIRE(channels[1][sample].imag() ==
      Catch::Approx(channels[0][sample].imag()).margin(1e-5));
  }
}

TEST_CASE("Heimdall V2 accepts supported channel counts")
{
  for (const uint32_t channelCount : {2U, 3U, 4U, 5U, 6U, 7U, 8U})
  {
    auto bytes = valid_header();
    write_be_u32(bytes, 4, channelCount);
    auto header = HeimdallFrame::decode_header(bytes);
    REQUIRE(header.numChannels == channelCount);
    REQUIRE(HeimdallFrame::metadata_size(header) == channelCount * 8);
    REQUIRE(HeimdallFrame::payload_size(header) == channelCount * 4);
  }
}

TEST_CASE("Heimdall V2 rejects calibration and retune frames")
{
  auto bytes = valid_header();
  write_be_u32(bytes, 12, 5);
  REQUIRE_FALSE(HeimdallFrame::is_synchronized_data(
    HeimdallFrame::decode_header(bytes)));

  bytes = valid_header();
  write_be_u32(bytes, 16, 1);
  REQUIRE_FALSE(HeimdallFrame::is_synchronized_data(
    HeimdallFrame::decode_header(bytes)));

  bytes = valid_header();
  write_be_u32(bytes, 28, 1);
  REQUIRE_FALSE(HeimdallFrame::is_synchronized_data(
    HeimdallFrame::decode_header(bytes)));

  bytes = valid_header();
  write_be_u32(bytes, 12, HeimdallFrame::MANUAL_CALIBRATION | HeimdallFrame::CALIBRATED);
  REQUIRE(HeimdallFrame::is_synchronized_data(
    HeimdallFrame::decode_header(bytes)));

  write_be_u32(bytes, 12, HeimdallFrame::STALE_CALIBRATION | HeimdallFrame::CALIBRATED);
  REQUIRE_FALSE(HeimdallFrame::is_synchronized_data(
    HeimdallFrame::decode_header(bytes)));

  // Suite main f648514 marks streams with no coherent phase compensation as
  // wideband (0x400) or independent tuner (0x800).  Neither may reach the
  // passive-radar pipeline merely because their low-byte state is CALIBRATED.
  for (const uint32_t flag : {HeimdallFrame::WIDEBAND_MODE,
      HeimdallFrame::INDEPENDENT_MODE, HeimdallFrame::GENERIC_RTLSDR_MODE,
      HeimdallFrame::SWEEP_MODE, uint32_t{0x4000}})
  {
    write_be_u32(bytes, 12, flag | HeimdallFrame::CALIBRATED);
    REQUIRE_FALSE(HeimdallFrame::is_synchronized_data(
      HeimdallFrame::decode_header(bytes)));
  }
}

TEST_CASE("Heimdall V2 validates frame dimensions")
{
  auto bytes = valid_header();
  write_be_u32(bytes, 4, 9);
  REQUIRE_THROWS(HeimdallFrame::decode_header(bytes));

  bytes = valid_header();
  write_be_u32(bytes, 8, 0);
  REQUIRE_THROWS(HeimdallFrame::decode_header(bytes));

  auto header = HeimdallFrame::decode_header(valid_header());
  REQUIRE_THROWS(HeimdallFrame::decode_metadata(header, {}));
  REQUIRE_THROWS(HeimdallFrame::decode_payload(header, {}));
}

TEST_CASE("Heimdall V2 rejects non-finite channel metadata")
{
  const auto nonFinite = std::array<float, 3>{
    std::numeric_limits<float>::quiet_NaN(),
    std::numeric_limits<float>::infinity(),
    -std::numeric_limits<float>::infinity()};
  for (const float value : nonFinite)
  {
    {
      auto header = HeimdallFrame::decode_header(valid_header());
      std::vector<uint8_t> metadata;
      for (uint32_t channel = 0; channel < header.numChannels; channel++)
      {
        append_le_float(metadata, channel == 2 ? value : 527000000.0F);
        append_le_float(metadata, 15.0F);
      }
      REQUIRE_THROWS_WITH(HeimdallFrame::decode_metadata(header, metadata),
        "Invalid Heimdall V2 RF frequency metadata");
    }
    {
      auto header = HeimdallFrame::decode_header(valid_header());
      std::vector<uint8_t> metadata;
      for (uint32_t channel = 0; channel < header.numChannels; channel++)
      {
        append_le_float(metadata, 527000000.0F);
        append_le_float(metadata, channel == 2 ? value : 15.0F);
      }
      REQUIRE_THROWS_WITH(HeimdallFrame::decode_metadata(header, metadata),
        "Invalid Heimdall V2 gain metadata");
    }
  }
}
