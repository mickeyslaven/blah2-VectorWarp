/// @file Detection.h
/// @class Detection
/// @brief A class to store detection data.
/// @author 30hours

#ifndef DETECTION_H
#define DETECTION_H

#include <stdint.h>
#include <vector>
#include <complex>
#include <array>
#include <memory>
#include <stdexcept>
#include <utility>
#include <rapidjson/document.h>

class Detection
{
public:
  struct CoherentReinforcement;
  // Radar-only, exact CPI support. Empty metadata means support unavailable;
  // it must never be expanded into an inferred temporal history.
  struct Evidence {
    uint64_t epoch = 0, newestSequence = 0;
    uint8_t depth = 0, bank = 0;
    int8_t delayMotion = 0, dopplerMotion = 0;
    std::array<uint64_t, 8> sequences{};
    // Supporting statistics share the current measurement's source samples.
    // They are never separate measurements, birth support, or M-of-N votes.
    std::shared_ptr<const CoherentReinforcement> coherentReinforcement;
  };
  struct CoherentReinforcement {
    struct Family {
      Evidence lineage;
      double cutToThreshold = 0;
      uint32_t row = 0, column = 0, beam = 0, phaseTrial = 0;
    };
    std::array<Family, 3> families{}; // At most one accepted statistic per depth.
  };
  static bool valid_evidence(const Evidence& value);
  static bool valid_coherent_reinforcement(const Evidence& primary);
  static bool reinforce_current(Evidence& primary, const Evidence& coherent,
    double cutToThreshold, uint32_t row, uint32_t column, uint32_t beam,
    uint32_t phaseTrial);
  static rapidjson::Value evidence_json(const Evidence& value,
    rapidjson::Document::AllocatorType& allocator, bool compact = false);
  static rapidjson::Value identity_json(uint64_t epoch, uint64_t sequence,
    rapidjson::Document::AllocatorType& allocator);
  void set_evidence_identity(uint64_t epoch, uint64_t sequence) {
    evidenceEpoch = epoch; evidenceSequence = sequence;
  }
private:
  std::vector<Evidence> evidence;
  uint64_t evidenceEpoch = 0, evidenceSequence = 0;
  // Radar-only spatial evidence: coarse code 1..B, zero unknown, or the
  // resident packed three-fine-peak word. Kept out of public detection JSON.
  std::vector<uint32_t> spatial;
  /// @brief Detections in delay (bins).
  std::vector<double> delay;

  /// @brief Detections in Doppler (Hz).
  std::vector<double> doppler;

  /// @brief Detections in SNR.
  std::vector<double> snr;

public:
  const std::vector<uint32_t>& get_spatial() const { return spatial; }
  void set_spatial(std::vector<uint32_t> value) {
    if (!value.empty() && value.size() != delay.size())
      throw std::invalid_argument("Detection spatial dimensions differ");
    spatial = std::move(value);
  }
  const std::vector<Evidence>& get_evidence() const { return evidence; }
  void set_evidence(std::vector<Evidence> value) {
    if (!value.empty() && value.size() != delay.size())
      throw std::invalid_argument("Detection evidence dimensions differ");
    evidence = std::move(value);
  }
  /// @brief Constructor.
  /// @param delay Detections in delay (bins).
  /// @param doppler Detections in Doppler (Hz).
  /// @return The object.
  Detection(std::vector<double> delay, std::vector<double> doppler, std::vector<double> snr);

  /// @brief Constructor for single detection.
  /// @param delay Detection in delay (bins).
  /// @param doppler Detection in Doppler (Hz).
  /// @return The object.
  Detection(double delay, double doppler, double snr);

  /// @brief Get detections in delay.
  /// @return Detections in delay (bins).
  std::vector<double> get_delay();

  /// @brief Get detections in Doppler.
  /// @return Detections in Doppler (Hz).
  std::vector<double> get_doppler();

  /// @brief Detections in SNR.
  /// @return Detections in SNR.
  std::vector<double> get_snr();

  /// @brief Get number of detections.
  /// @return Number of detections
  size_t get_nDetections();

  /// @brief Generate JSON of the detections and metadata.
  /// @param timestamp Current time (POSIX ms).
  /// @return JSON string.
  std::string to_json(uint64_t timestamp);

  /// @brief Generate display JSON directly with delay in kilometres.
  /// @param fs Sampling frequency (Hz), nonzero.
  std::string to_json_km(uint64_t timestamp, uint32_t fs);

  /// Canonical replay-only calibration evidence.  Unlike presentation JSON,
  /// this preserves IEEE double candidate coordinates and scores and carries
  /// the detector-selected temporal family and exact support lineage.
  /// It is deliberately a separate serializer so display payloads stay compact.
  std::string to_calibration_evidence_json(uint64_t timestamp) const;
  // Replay parity of exact native primary state; observer annotations excluded.
  std::string primary_sha256() const;

  /// @brief Update JSON to convert delay bins to km.
  /// @param json Input JSON string with delay field.
  /// @param fs Sampling frequency (Hz).
  /// @return JSON string.
  std::string delay_bin_to_km(std::string json, uint32_t fs);

  /// @brief Append the detections to a save file.
  /// @param json JSON string of detections and metadata.
  /// @param path Path of file to save.
  /// @return True is save is successful.
  bool save(std::string json, std::string path);
};

#endif
