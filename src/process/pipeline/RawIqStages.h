#pragma once

#include "process/ambiguity/Ambiguity.h"
#include "process/clutter/WienerHopf.h"
#include "process/conditioning/ArrayReferenceSynthesizer.h"
#include "process/utility/FixedExecutor.h"
#include <cstddef>
#include <functional>
#include <memory>
#include <vector>

namespace blah2::pipeline {

// The CPU stages used by the live processor and its resident startup oracle.
// Callers retain capture ownership, acceleration selection, and publication.
// This object retains the reference learner and FFT workspaces across CPIs;
// Resetting rebuilds every adaptive/reference-dependent CPU stage so an input
// epoch boundary cannot reuse a previous covariance or Wiener workspace.
class RawIqStages {
public:
  struct Config {
    int32_t clutterDelayMin = 0, clutterDelayMax = 0;
    uint32_t samples = 0;
    size_t paths = 0, workers = 1;
    bool borrowed = false;
    ArrayReferenceSynthesizer::Config reference;
    bool eagerPlanning = false;
    // Shares the existing pool after frontend work has joined. This capacity
    // is allocated from the canonical signal-bank CPU budget, not path count.
    size_t temporalWorkers = 1;
    // A RadarBank supplies an immutable total share per lane, split across
    // its surveillance paths. A smaller share also bounds active path callers.
    // Zero retains the single-pipeline environment/default behavior.
    size_t clutterWorkerSlots = 0;
  };

  explicit RawIqStages(Config config);
  ArrayReferenceSynthesizer& reference() { return reference_; }
  const ArrayReferenceSynthesizer& reference() const { return reference_; }
  utility::FixedExecutor& executor() { return *executor_; }
  void resetReference();
  // Switch only between CPIs. Preserve the adaptive reference learner while
  // replacing CPU clutter workspaces after hardware qualification/fallback.
  void setBorrowed(bool borrowed);
  bool clutter(IqData& reference, const std::vector<IqData*>& surveillance);
  struct ReferenceClutterTiming {
    double clutterMs = 0, referenceMs = 0, waitMs = 0, overlapMs = 0;
    bool available = false, concurrent = false;
  };
  // The optional preparation may read immutable input and write only its own
  // reference workspace. It is joined before return, including either failure.
  bool clutter_float(const std::complex<float>* reference,
    const std::vector<const std::complex<float>*>& surveillance,
    uint32_t samples, const std::function<void()>& prepareReference = {},
    ReferenceClutterTiming* timing = nullptr);
  void ambiguity(const IqData& reference,
    const std::vector<IqData*>& surveillance,
    const std::vector<Ambiguity*>& processors, bool preserveSurveillance);
  void ambiguity_borrowed(const std::vector<Ambiguity*>& processors);
  void ambiguity_borrowed_reference(const IqData& reference,
    const std::vector<Ambiguity*>& processors);
  void ambiguity_borrowed_reference(const std::complex<double>* reference,
    uint32_t samples, const std::vector<Ambiguity*>& processors);
  std::vector<WienerHopf::FilteredView> borrowed_views() const;
  // Actual transform slots per path (including each path's caller), and the
  // maximum number of those callers that clutter dispatch may run together.
  std::vector<size_t> clutter_worker_slots() const;
  size_t clutter_path_workers() const;

private:
  Config config_;
  ArrayReferenceSynthesizer reference_;
  std::vector<std::unique_ptr<WienerHopf>> filters_;
  std::unique_ptr<WienerHopf::PreparedReference> prepared_;
  std::unique_ptr<blah2::utility::FixedExecutor> executor_;
  void initializeShared();
  uint32_t clutterWorkerSlots(size_t path) const;
};
}
