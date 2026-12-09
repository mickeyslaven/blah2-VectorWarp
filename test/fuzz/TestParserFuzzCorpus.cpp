#include "capture/Recording.h"
#include "capture/kraken/HeimdallFrame.h"
#include "process/conditioning/AtscPilotReceipt.h"

#include <catch2/catch_test_macros.hpp>
#include <rapidjson/document.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void write_be_u32(std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE>& out,
                  size_t offset, uint32_t value) {
  for (size_t i = 0; i < 4; ++i) {
    out[offset + i] = static_cast<uint8_t>(value >> (8 * (3 - i)));
  }
}

struct TempDir {
  std::filesystem::path path;
  TempDir() {
    std::string tmpl = (std::filesystem::temp_directory_path() / "vw-fuzz-corpus-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char* created = mkdtemp(buf.data());
    REQUIRE(created != nullptr);
    path = created;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
};

} // namespace

TEST_CASE("HeimdallFrame parser resists deterministic fuzz and overflow mutations", "[fuzz][heimdall]") {
  std::mt19937_64 rng(0xF0122026ULL);

  // Explicit adversarial headers: integer overflows, 0 channels, max channels, bad magic.
  const std::vector<std::array<uint32_t, 4>> edgeHeaders = {
    {0, 0, 0, 0},
    {HeimdallFrame::MAGIC, 0, 100, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, 1, 100, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, 9, 100, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, UINT32_MAX, UINT32_MAX, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, 5, 0, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, 5, UINT32_MAX, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC, 5, 0x40000000U, HeimdallFrame::CALIBRATED},
    {HeimdallFrame::MAGIC ^ 1U, 5, 16, HeimdallFrame::CALIBRATED},
  };

  for (const auto& fields : edgeHeaders) {
    std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> raw{};
    for (size_t i = 0; i < 4; ++i) write_be_u32(raw, i * 4, fields[i]);
    try {
      auto hdr = HeimdallFrame::decode_header(raw);
      const size_t metaSz = HeimdallFrame::metadata_size(hdr);
      const size_t paySz = HeimdallFrame::payload_size(hdr);
      if (metaSz <= 4096 && paySz <= 65536) {
        std::vector<uint8_t> shortMeta(metaSz > 0 ? metaSz - 1 : 0, 0xFF);
        try { HeimdallFrame::decode_metadata(hdr, shortMeta); } catch (const std::exception&) {}
        std::vector<uint8_t> shortPay(paySz > 0 ? paySz - 1 : 0, 0xAA);
        try { (void)HeimdallFrame::decode_payload(hdr, shortPay); } catch (const std::exception&) {}
      }
    } catch (const std::exception&) {
      // Expected clean rejection.
    }
  }

  // 2,000 random mutations covering header, metadata (including NaN/Inf floats), and payload.
  for (int iter = 0; iter < 2000; ++iter) {
    std::array<uint8_t, HeimdallFrame::FIXED_HEADER_SIZE> raw{};
    for (auto& b : raw) b = static_cast<uint8_t>(rng() & 0xFFU);
    if (iter % 2 == 0) write_be_u32(raw, 0, HeimdallFrame::MAGIC);
    if (iter % 4 == 0) {
      write_be_u32(raw, 4, static_cast<uint32_t>(2 + (rng() % 7)));
      write_be_u32(raw, 8, static_cast<uint32_t>(1 + (rng() % 64)));
    }
    try {
      auto hdr = HeimdallFrame::decode_header(raw);
      const size_t metaSz = HeimdallFrame::metadata_size(hdr);
      const size_t paySz = HeimdallFrame::payload_size(hdr);
      if (metaSz <= 4096) {
        std::vector<uint8_t> meta(iter % 7 == 0 ? (metaSz / 2) : metaSz);
        for (auto& b : meta) b = static_cast<uint8_t>(rng() & 0xFFU);
        HeimdallFrame::decode_metadata(hdr, meta);
        if (paySz <= 65536) {
          std::vector<uint8_t> pay(iter % 5 == 0 ? (paySz / 2) : paySz);
          for (auto& b : pay) b = static_cast<uint8_t>(rng() & 0xFFU);
          const auto decoded = HeimdallFrame::decode_payload(hdr, pay);
          for (const auto& ch : decoded) {
            for (const auto& sample : ch) {
              REQUIRE(std::isfinite(sample.real()));
              REQUIRE(std::isfinite(sample.imag()));
            }
          }
        }
      }
    } catch (const std::exception&) {
      // Clean rejection is valid; crash or UB is not.
    }
  }
}

TEST_CASE("AtscPilotReceipt decode resists deterministic fuzz and NaN/Inf bit patterns", "[fuzz][atsc-receipt]") {
  std::mt19937_64 rng(0xA75C2026ULL);

  for (int iter = 0; iter < 2000; ++iter) {
    blah2::conditioning::AtscPilotReceipt::Words words{};
    for (auto& w : words) w = static_cast<uint32_t>(rng());
    if (iter % 3 == 0) {
      // Bias toward structurally near-valid status flags so scalar validation paths are deeply exercised.
      words[0] = static_cast<uint32_t>(rng() % 2);
      words[1] = words[0] ? static_cast<uint32_t>(rng() % 2) : 0;
      words[2] = static_cast<uint32_t>(rng() % 10);
      words[3] = static_cast<uint32_t>(rng() % 4);
      words[4] = static_cast<uint32_t>(rng() % 2);
      words[5] = static_cast<uint32_t>(rng() % 12);
      words[6] = static_cast<uint32_t>(words[5] == 10 ? 1 : 0);
      words[7] = static_cast<uint32_t>(rng() % 2);
    }
    const uint32_t n = static_cast<uint32_t>(rng() % 1000000);
    const uint32_t rate = static_cast<uint32_t>(rng() % 20000000);
    try {
      auto receipt = blah2::conditioning::AtscPilotReceipt::decode(words, n, rate);
      REQUIRE(std::isfinite(receipt.quality.cfoHz));
      REQUIRE(std::isfinite(receipt.quality.coherence));
      REQUIRE(std::isfinite(receipt.projection.heldoutSuppressionDb));
      REQUIRE(std::isfinite(receipt.projection.removedPowerFraction));
      try {
        receipt.stampQuality(rng(), static_cast<uint32_t>(rng() % 16),
                             static_cast<double>(static_cast<int64_t>(rng() % 100) - 10));
      } catch (const std::invalid_argument&) {}
    } catch (const std::invalid_argument&) {
      // Expected clean rejection.
    }
  }

  // Verify explicit ATSC full-remodulation reject/accept reasons round-trip cleanly.
  const std::vector<std::string> rejectReasons = {
      "mer_below_threshold", "remod_correlation_below_threshold",
      "field_sync_not_locked", "field_sync_corr_below_threshold",
      "channel_estimation_failed", "cfo_estimation_failed", "zero_input_energy"};
  for (const auto& r : rejectReasons) {
    blah2::conditioning::AtscPilotReceipt::Words w{};
    w[4] = 1u;
    w[5] = blah2::conditioning::AtscPilotReceipt::encodeReason(r);
    w[6] = 0u;
    w[7] = 1u;
    const double coh = 0.96, mer = 13.01;
    std::memcpy(&w[14], &coh, sizeof(double));
    std::memcpy(&w[16], &mer, sizeof(double));
    std::memcpy(&w[20], &mer, sizeof(double));
    const auto dec = blah2::conditioning::AtscPilotReceipt::decode(w, 3072000u, 6144000u);
    REQUIRE_FALSE(dec.projection.applied);
    REQUIRE(dec.projection.reason == r);
    REQUIRE(dec.quality.pilotCandidate);
    REQUIRE(std::abs(dec.quality.coherence - coh) < 1e-12);
    REQUIRE(std::abs(dec.quality.pilotToResidualDb - mer) < 1e-12);
  }
  {
    blah2::conditioning::AtscPilotReceipt::Words w{};
    w[0] = 1u; w[1] = 1u; w[2] = 3u; w[4] = 1u;
    w[5] = blah2::conditioning::AtscPilotReceipt::kQualifiedRemodReason;
    w[6] = 1u; w[7] = 1u;
    const double coh = 0.996, mer = 21.16, rpf = 0.069;
    std::memcpy(&w[14], &coh, sizeof(double));
    std::memcpy(&w[16], &mer, sizeof(double));
    std::memcpy(&w[18], &rpf, sizeof(double));
    std::memcpy(&w[20], &mer, sizeof(double));
    const auto dec = blah2::conditioning::AtscPilotReceipt::decode(w, 3072000u, 6144000u);
    REQUIRE(dec.projection.applied);
    REQUIRE(dec.projection.reason == "qualified_atsc_full_remodulation");
  }
}

TEST_CASE("RecordingReader resists truncated, corrupted, and malformed sidecar files", "[fuzz][recording]") {
  TempDir dir;
  std::mt19937_64 rng(0x5EC02026ULL);

  // First produce a valid tiny recording, then mutate copies of it and its sidecar.
  const auto validPath = (dir.path / "valid.blah2iq").string();
  {
    blah2::RecordingMetadata meta;
    meta.channels = 2;
    meta.sampleRate = 2000000;
    meta.frequency = 527000000;
    blah2::RecordingWriter writer(validPath, meta);
    blah2::IqBlock blk(2, std::vector<std::complex<float>>(16, {0.25f, -0.5f}));
    writer.append(blk);
    writer.close();
  }

  std::ifstream in(validPath, std::ios::binary);
  const std::vector<uint8_t> validBytes((std::istreambuf_iterator<char>(in)),
                                        std::istreambuf_iterator<char>());
  REQUIRE(!validBytes.empty());

  blah2::ReplayOptions opts;
  opts.receiver = "Usrp";
  opts.channels = 2;
  opts.sampleRate = 2000000;
  opts.frequency = 527000000;

  // 1. Every prefix truncation of a valid recording.
  for (size_t cut = 0; cut < validBytes.size(); cut += std::max<size_t>(1, validBytes.size() / 24)) {
    const auto p = (dir.path / ("trunc_" + std::to_string(cut) + ".blah2iq")).string();
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(validBytes.data()), static_cast<std::streamsize>(cut));
    out.close();
    try {
      blah2::RecordingReader reader(p, opts);
      blah2::IqBlock blk;
      while (reader.read(blk)) {}
    } catch (const std::exception&) {}
  }

  // 2. Random bit-flips in header/body + garbage sidecar JSON.
  for (int iter = 0; iter < 40; ++iter) {
    auto mutated = validBytes;
    const size_t flips = 1 + (rng() % 8);
    for (size_t f = 0; f < flips; ++f) {
      mutated[rng() % mutated.size()] ^= static_cast<uint8_t>(1U << (rng() % 8));
    }
    const auto p = (dir.path / ("mut_" + std::to_string(iter) + ".blah2iq")).string();
    {
      std::ofstream out(p, std::ios::binary);
      out.write(reinterpret_cast<const char*>(mutated.data()),
                static_cast<std::streamsize>(mutated.size()));
    }
    if (iter % 2 == 0) {
      std::ofstream sidecar(p + ".provenance.json", std::ios::binary);
      if (iter % 4 == 0) {
        sidecar << "{truncated json\0\xff[";
      } else {
        sidecar << R"({"schema":"vectorwarp-recording-provenance-v2","recording":{"complete":true},"timing":{"epoch":"not-a-number"}})";
      }
    }
    try {
      blah2::RecordingReader reader(p, opts);
      blah2::IqBlock blk;
      for (int reads = 0; reads < 8 && reader.read(blk); ++reads) {}
    } catch (const std::exception&) {}
  }

  // 3. Random arbitrary blobs with zero valid structure.
  for (int iter = 0; iter < 20; ++iter) {
    const auto p = (dir.path / ("rand_" + std::to_string(iter) + ".blah2iq")).string();
    const size_t len = rng() % 512;
    std::vector<uint8_t> blob(len);
    for (auto& b : blob) b = static_cast<uint8_t>(rng() & 0xFFU);
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    out.close();
    try {
      blah2::RecordingReader reader(p, opts);
      blah2::IqBlock blk;
      (void)reader.read(blk);
    } catch (const std::exception&) {}
  }
}

TEST_CASE("RapidJSON parser resists truncated, NUL-embedded, and deeply nested payloads", "[fuzz][json]") {
  std::mt19937_64 rng(0x95042026ULL);
  const std::vector<std::string> adversarial = {
    "",
    "{",
    std::string("{\"a\":\"b\0c\"}", 11),
    std::string(2000, '[') + std::string(2000, ']'),
    R"({"x":1e9999999999999999999999999999999})",
    R"({"x":-1e9999999999999999999999999999999})",
    R"({"unicode":"\uD800\uD800"})",
  };
  for (const auto& payload : adversarial) {
    rapidjson::Document doc;
    doc.Parse(payload.data(), payload.size());
    (void)doc.HasParseError();
  }
  for (int iter = 0; iter < 500; ++iter) {
    const size_t len = rng() % 256;
    std::string raw(len, '\0');
    for (auto& ch : raw) ch = static_cast<char>(rng() & 0xFFU);
    rapidjson::Document doc;
    doc.Parse(raw.data(), raw.size());
    (void)doc.HasParseError();
  }
}
