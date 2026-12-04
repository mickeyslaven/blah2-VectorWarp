/// @file Track.h
/// @class Track
/// @brief A class to store track data.
/// @details The ID is 4 digit hexadecimal with 16^4 = 65536 combinations.
/// @details The state can be TENTATIVE, ASSOCIATED, ACTIVE or COASTING.
/// @details - TENTATIVE when a track is initialised.
/// @details - TENTATIVE when an ASSOCIATED track fails to associate.
/// @details - ASSOCIATED when a TENTATIVE track has an associated detection.
/// @details - ACTIVE when track passes the promotion threshold.
/// @details - COASTING when an ACTIVE track fails to associate.
/// @details Current track is used for smoothing output.
/// @author 30hours
/// @todo I feel promote() should be implemented in the tracker.

#ifndef TRACK_H
#define TRACK_H

#include "data/Detection.h"

#include <stdint.h>
#include <vector>
#include <string>
#include <memory>

class Track
{
private:
  /// @brief Track ID (4 digit alpha-numeric).
  std::vector<std::string> id;

  /// @brief State history for each track.
  std::vector<std::vector<std::string>> state;

  /// @brief Curent track position.
  std::vector<Detection> current;
  // Set by the detector update or prediction, never inferred from ACTIVE or
  // COASTING. Only detector updates carry a measured position.
  std::vector<uint8_t> currentSource;

  /// @brief Current acceleration (Hz/s).
  std::vector<double> acceleration;

  /// @brief Whether a real second observation has estimated acceleration.
  std::vector<bool> accelerationEstimated;

  /// @brief Associated detections in track.
  std::vector<std::vector<Detection>> associated;

  /// State assigned to each measured association; predictions are excluded.
  std::vector<std::vector<std::string>> associatedState;
  // Measured trail entries retain their update ordinal. The public trail is
  // measurements from the last 100 updates, not the last 100 measurements.
  std::vector<std::vector<uint64_t>> associatedUpdates;
  std::vector<uint64_t> totalUpdates;

  // Retain the entire supported M-of-N window, but send only the last 100
  // points to the browser. Lifetime counts do not shrink with the history.
  static constexpr size_t MAX_STATE_HISTORY = 255;
  static constexpr size_t MAX_DISPLAY_HISTORY = 100;
  std::vector<uint64_t> nAssociated;

  /// @brief Number of updates the track has been tentative/coasting.
  /// @details Forms criteria for track deletion.
  std::vector<uint64_t> nInactive;

  /// Actual elapsed seconds in missed updates since the last measurement.
  std::vector<double> missedSeconds;

  /// @brief Next valid track index.
  uint64_t iNext;

  /// @brief Maximum integer index to wrap around.
  static const uint64_t MAX_INDEX;

  /// @brief String for state ACTIVE.
  static const std::string STATE_ACTIVE;

  /// @brief String for state TENTATIVE.
  static const std::string STATE_TENTATIVE;

  /// @brief String for state COASTING.
  static const std::string STATE_COASTING;

  /// @brief String for state ASSOCIATED.
  static const std::string STATE_ASSOCIATED;

public:
  enum class Source : uint8_t { prediction=0, detector=1 };
  Source get_current_source(uint64_t index) const {return Source(currentSource.at(index));}
  /// @brief Constructor.
  /// @return The object.
  Track();

  /// @brief Destructor.
  /// @return Void.
  ~Track();

  /// @brief Convert an unsigned int to hexadecimal.
  /// @details Max number is 16^4 = 65536 before wrap around.
  /// @param number Number to convert to hexadecimal.
  /// @return hex Hexadecimal number.
  std::string uint2hex(uint64_t number);

  /// @brief Set the state of the latest tracklet.
  /// @param index Index of track to change.
  /// @param state Updated state.
  /// @return Void.
  void set_state(uint64_t index, std::string state);

  /// @brief Set the current track position.
  /// @details Use to update smoothed current position.
  /// @param index Index of track to change.
  /// @param smoothed Updated state.
  /// @return Void.
  void set_current(uint64_t index, Detection smoothed);

  /// @brief Advance current state with a kinematic prediction only.
  /// @details Does not append measured history or increment association count.
  void set_predicted_current(uint64_t index, Detection predicted,
    Source source=Source::prediction);

  /// @brief Set the current acceleration.
  /// @param index Index of track to change.
  /// @param acceleration Updated acceleration.
  /// @return Void.
  void set_acceleration(uint64_t index, double acceleration);

  void set_acceleration_estimated(uint64_t index, bool estimated);

  /// @brief Set the current inactivity.
  /// @param index Index of track to change.
  /// @param n Updated inactivity index.
  /// @return Void.
  void set_nInactive(uint64_t index, uint64_t n);

  /// @brief Get number of tracks with specified state.
  /// @param state State to check.
  /// @return Number of tracks with specified state.
  uint64_t get_nState(std::string state);

  /// @brief Get number of total tracks.
  /// @return Number of total tracks.
  uint64_t get_n();

  /// @brief Stable identity for one live track.
  const std::string& get_id(uint64_t index) const { return id.at(index); }

  /// @brief Get current track position for track index.
  /// @return Current detection.
  Detection get_current(uint64_t index);

  /// @brief Get current acceleration for track index.
  /// @return Current acceleration (Hz/s).
  double get_acceleration(uint64_t index);

  bool get_acceleration_estimated(uint64_t index);

  /// @brief Get current state for track index.
  /// @return Current state.
  std::string get_state(uint64_t index);

  /// @brief Get number of updates track has been tentative/coasting.
  /// @return Number of updates track has been tentative/coasting.
  uint64_t get_nInactive(uint64_t index);

  double get_missed_seconds(uint64_t index) const { return missedSeconds.at(index); }
  void set_missed_seconds(uint64_t index, double value) { missedSeconds.at(index) = value; }

  uint64_t get_nAssociated(uint64_t index);

  /// @brief Number of tracker update states retained for M-of-N lifetime.
  uint64_t get_nUpdates(uint64_t index) const;

  /// @brief Add track to the track set.
  /// @param initial Initial Detection.
  /// @details ID is incremented automatically. 
  /// @details Initial state is always TENTATIVE.
  /// @return Index of last track.
  uint64_t add(Detection initial);

  /// @brief Promote track to state ACTIVE if applicable.
  /// @details Uses M of N rule for ACTIVE tracks.
  /// @param index Index of track to change.
  /// @return Void.
  void promote(uint64_t index, uint32_t m, uint32_t n);

  /// @brief Remove track based on index.
  /// @param index Index of track to remove.
  /// @return Void.
  void remove(uint64_t index);

  /// @brief Generate JSON of the map and metadata.
  /// @param timestamp Current time (POSIX ms).
  /// @return JSON string.
  std::string to_json(uint64_t timestamp);
  // Exact state and retained history for replay parity, excluding observers.
  std::string primary_sha256() const;

};

#endif
