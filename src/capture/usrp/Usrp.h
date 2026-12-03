/// @file Usrp.h
/// @class Usrp
/// @brief A class to capture data on the Ettus Research USRP.
/// @details Uses the UHD C API to extract samples into the processing chain.
/// 
/// Should work on all USRP models.
/// Networked models require an IP address in the config file.
/// Requires a USB 3.0 cable for higher data rates.
///
/// @author 30hours
/// @todo Add replay to Usrp.
/// @todo Fix single overflow per CPI.
/// @todo Fix occasional timeout ERROR_CODE_TIMEOUT.

#ifndef USRP_H
#define USRP_H

#include "capture/Source.h"
#include "data/IqData.h"
#include "UsrpCoherence.h"
#include "UsrpDeviceTime.h"
#include "UsrpReadback.h"
#include "UsrpInputQuality.h"

#include <stdint.h>
#include <atomic>
#include <mutex>
#include <string>

class Usrp : public Source
{
private:

  /// @brief Address of USRP device.
  /// @details "localhost" if USB, else IP address.
  std::string address;

  /// @brief Subdevice string for USRP.
  /// @details See docs.
  std::string subdev;

  /// @brief Clock and time reference source ("internal" or "gpsdo").
  std::string timingSource = "internal";

  /// @brief Antenna string for each channel.
  std::vector<std::string> antenna;

  /// @brief USRP gain for each channel.
  std::vector<double> gain;

  UsrpDeviceTime deviceTime;
  mutable std::mutex provenanceMutex;
  bool coherenceAvailable = false;
  UsrpCoherenceAttestation coherence;
  bool appliedSettingsAvailable = false;
  UsrpAppliedSettings appliedSettings;
  std::atomic<bool> monitoring{false};
  UsrpInputQuality inputQuality;
  static constexpr uint64_t REQUALIFICATION_BLOCKS = 2;
  static constexpr uint64_t MAX_CONSECUTIVE_DISCONTINUITIES = 8;
  std::string timingState = "unavailable";
  std::string lastDiscontinuity;
  uint64_t qualificationObserved = 0;
  uint64_t discontinuities = 0;
  uint64_t requalifications = 0;
  uint64_t consecutiveDiscontinuities = 0;
  uint64_t discardedBlocks = 0;
  uint64_t discardedSamples = 0;

public:

  /// @brief Constructor.
  /// @param fc Center frequency (Hz).
  /// @param path Path to save IQ data.
  /// @return The object.
  Usrp(std::string type, uint32_t fc, uint32_t fs, std::string path, 
    bool *saveIq, std::string address, std::string subdev, 
    std::vector<std::string> antenna, std::vector<double> gain,
    std::string timingSource = "internal");

  /// @brief Implement capture function on USRP.
  /// @param buffer1 Pointer to reference buffer.
  /// @param buffer2 Pointer to surveillance buffer.
  /// @return Void.
  void process(IqData *buffer1, IqData *buffer2) override;

  /// @brief Call methods to start capture.
  /// @return Void.
  void start() override;

  /// @brief Call methods to gracefully stop capture.
  /// @return Void.
  void stop() override;

  SampleTimePosition sample_time_position() const override;
  std::string startup_receipt_json() const;
  std::string health_json() const;
  std::string recording_provenance_json() const override;
  std::vector<double> recording_applied_gain_db() const override;


};

#endif
