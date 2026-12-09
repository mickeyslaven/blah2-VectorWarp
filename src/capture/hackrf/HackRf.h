/// @file HackRf.h
/// @class HackRf
/// @brief A class to capture data on the HackRF.
/// @author sdn-ninja
/// @author 30hours

#ifndef HACKRF_H
#define HACKRF_H

#include "capture/Source.h"
#include "data/IqData.h"

#include <stdint.h>
#include <array>
#include <atomic>
#include <complex>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>
#include <libhackrf/hackrf.h>

class HackRf : public Source
{
  friend struct HackRfTestAccess;
private:

  /// @brief Vector of serial numbers.
  /// @details Full serial or a unique, case-sensitive suffix from hackrf_info.
  std::vector<std::string> serial;
  std::array<std::string,2> resolvedSerial;

  /// @brief RX LNA (IF) gain, 0-40dB, 8dB steps.
  std::vector<uint32_t> gainLna;

  /// @brief RX VGA (baseband) gain, 0-62dB, 2dB steps.
  std::vector<uint32_t> gainVga;

  /// @brief Enable extra amplifier U13 on receive.
  std::vector<bool> ampEnable;

  /// @brief Check status of HackRF API returns.
  /// @param status Return code of API call.
  /// @param message Message if API call error.
  void check_status(int status, std::string message);

protected:
  /// @brief Array of pointers to HackRF devices.
  hackrf_device* dev[2]{};
  bool apiStarted = false;
  struct ChannelContext {
    HackRf* source = nullptr;
    IqData* buffer = nullptr;
    unsigned channel = 0;
  } channels[2];

  struct PairingState {
    std::array<std::vector<std::complex<float>>, 2> pending;
    std::array<std::vector<std::complex<float>>, 2> candidate;
    std::array<uint64_t, 2> callbacks{}, samples{}, discarded{}, initialDrops{};
    std::array<bool, 2> drainSeen{};
    uint64_t pairedCallbacks = 0, pairedSamples = 0, discontinuities = 0,
      requalifications = 0, consecutiveDiscontinuities = 0,
      qualificationObserved = 0, epochSamples = 0, epoch = 0;
    bool accepting = false, qualified = false, monitoring = false;
    bool drainRequired = false;
    std::string state = "unavailable";
    std::string reason = "not started";
  } pairing;
  static constexpr uint64_t REQUALIFICATION_PAIRS = 2;
  static constexpr uint64_t MAX_CONSECUTIVE_DISCONTINUITIES = 8;
  mutable std::mutex pairingMutex;
  std::mutex deviceMutex;
  std::condition_variable processCv;
  bool stopRequested = false;
  std::string terminalError;
  std::atomic<bool> qualified{false};
  std::atomic<uint64_t> epoch{0}, nextSample{0};
  std::atomic<bool> startupAccepted{false};
  std::atomic<int64_t> lastCallbackSteadyNs[2]{{0}, {0}};
  int64_t monitorPollMs = 2000;
  int64_t callbackStallTimeoutMs = 10000;

  void reset_pairing(IqData* first, IqData* second);
  bool invalidate_pair_locked(const std::string& reason);

  /// @brief Callback function for HackRF samples.
  /// @param transfer HackRF transfer object.
  /// @return Void.
  static int rx_callback(hackrf_transfer* transfer);

public:

  /// @brief Constructor.
  /// @param fc Center frequency (Hz).
  /// @param path Path to save IQ data.
  /// @return The object.
  HackRf(std::string type, uint32_t fc, uint32_t fs, std::string path, 
    bool *saveIq, std::vector<std::string> serial, 
    std::vector<uint32_t> gainLna, std::vector<uint32_t> gainVga, 
    std::vector<bool> ampEnable);

  /// @brief Implement capture function on HackRF.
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

  /// @brief Implement replay function on HackRF.
  /// @param buffer1 Pointer to reference buffer.
  /// @param buffer2 Pointer to surveillance buffer.
  /// @param file Path to file to replay data from.
  /// @param loop True if samples should loop at EOF.
  /// @return Void.

};

#endif
