#include "process/detection/PostClutterBootstrap.h"
#include "process/detection/EmpiricalNullCalibrator.h"
#include "process/detection/DetectorIntegration.h"
#include "process/integration/CoherentPathEvidence.h"
#include "process/integration/TemporalEvidence.h"
#include "process/tracker/NormalizedInnovationGate.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include "rapidjson/document.h"

#include <algorithm>
#include <complex>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <thread>
#include <vector>

namespace
{

Map<std::complex<double>> map(uint32_t rows, uint32_t columns)
{
  Map<std::complex<double>> result(rows, columns);
  result.delay.resize(columns);
  result.doppler.resize(rows);
  for (uint32_t column = 0; column < columns; ++column)
    result.delay[column] = int(column) - 1;
  for (uint32_t row = 0; row < rows; ++row) {
    result.doppler[row] = double(row) - double(rows) / 2;
    for (uint32_t column = 0; column < columns; ++column)
      result.data[row][column] = {};
  }
  return result;
}

void constantMatchedTraining(blah2::detection::CoherentIntegrationMetrics& metrics,
    size_t index, int guard, int train, double power = 1) {
  const auto& bank = metrics.banks[index];
  const int columns = int(bank.map->cols());
  metrics.matchedTraining[index].resize(bank.valid.size()); metrics.matchedValid[index] = bank.valid;
  for (size_t cell = 0; cell < bank.valid.size(); ++cell) {
    const int column = int(cell % columns);
    const uint32_t count = uint32_t(std::max(0, column - guard) - std::max(0, column - guard - train) +
      std::min(columns, column + guard + train + 1) - std::min(columns, column + guard + 1));
    metrics.matchedTraining[index][cell] = {power * count, count};
  }
}

TEST_CASE("retained sparse power priors preserve dense motion and exact support", "[temporal][causal-gpu-prior]")
{
  using Engine = blah2::integration::TemporalEvidence;
  for (bool gated : {false, true}) for (double drift : {0., -.2}) {
    Engine::Config config{8, 1, 2, drift, gated ? 4u : 0u, gated ? 0u : UINT32_MAX};
    config.sourceDomain = {true, 2, 1.};
    Engine dense(config), sparse(config);
    auto input = map(9, 25);
    std::vector<uint32_t> beams(225);
    std::array<uint64_t, 3> nonzeroMotion{}, driftedPaths{}, unsupported{};
    // Keep a stable physical-beam region alongside incompatible histories so
    // fractional depth8 has both supported and refused paths under the gate.
    const auto beamAt = [](uint64_t sequence, uint64_t row, uint64_t column) {
      return column >= 12 ? 1u : 1u + uint32_t((sequence + row + column) % 4);
    };
    for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
      for (uint32_t row = 0; row < 9; ++row) for (uint32_t column = 0; column < 25; ++column) {
        input.data[row][column] = {double((sequence * 13 + row * 7 + column * 3) % 17), .25};
        beams[row * 25 + column] = beamAt(sequence, row, column);
      }
      const auto full = dense.process(input, 7, sequence, nullptr, gated ? &beams : nullptr);
      sparse.retain(input, 7, sequence, nullptr, gated ? &beams : nullptr);
      const auto prior = sparse.priorGuide();
      REQUIRE(prior.rows == 9); REQUIRE(prior.columns == 25);
      REQUIRE(prior.availableCpis == full.availableCpis);
      REQUIRE(prior.delay == input.delay); REQUIRE(prior.doppler == input.doppler);
      for (size_t index = 0; index < prior.windows.size(); ++index) {
        const auto& bank = full.banks[index + 1];
        REQUIRE(bool(prior.windows[index].depth) == bank.ready);
        if (!bank.ready) continue;
        REQUIRE(prior.windows[index].sequences == bank.window.sequences);
        for (uint64_t cell = 0; cell < 225; ++cell) {
          const auto selected = sparse.supportedMotion(cell, prior.windows[index], [](const auto&) { return true; });
          REQUIRE(bool(selected) == bool(bank.lineageAt(cell).depth));
          if (selected) {
            REQUIRE(selected->delay == bank.motion[cell].delay);
            REQUIRE(selected->doppler == bank.motion[cell].doppler);
            nonzeroMotion[index] += selected->delay != 0 || selected->doppler != 0;
            const auto path = sparse.auditPath(cell, bank.depth, selected->doppler, selected->delay, false);
            REQUIRE(path.valid);
            for (uint32_t age = 0; age < bank.depth; ++age) {
              const auto source = path.cells[age];
              REQUIRE(config.sourceDomain.contains(input.delay[source % 25], input.doppler[source / 25]));
              if (gated) REQUIRE(beams[cell] == beamAt(sequence - age, source / 25, source % 25));
              driftedPaths[index] += int(source % 25) != int(cell % 25) - selected->delay * int(age);
            }
          } else ++unsupported[index];
        }
      }
    }
    for (size_t index = 0; index < nonzeroMotion.size(); ++index) {
      CAPTURE(gated, drift, index);
      REQUIRE(nonzeroMotion[index] > 0);
      REQUIRE(unsupported[index] > 0);
      if (drift != 0) REQUIRE(driftedPaths[index] > 0);
    }
    auto stale = sparse.priorGuide().windows[2];
    ++stale.sequences[7];
    REQUIRE_THROWS_AS(sparse.supportedMotion(100, stale, [](const auto&) { return true; }), std::invalid_argument);
    sparse.reset(); REQUIRE(sparse.priorGuide().availableCpis == 0);
    sparse.retain(input, 8, 1, nullptr, gated ? &beams : nullptr);
    REQUIRE(sparse.priorGuide().windows[0].depth == 0);
    REQUIRE_THROWS_AS(sparse.retain(input, 8, 3, nullptr, gated ? &beams : nullptr), std::invalid_argument);
  }
}

TEST_CASE("unavailable coherent execution preserves the complete power family", "[temporal][coherent][fallback]")
{
  blah2::detection::CoherentIntegrationMetrics coherent;
  coherent.banks[0].ready = true;
  coherent.banks[0].map = std::make_unique<Map<std::complex<double>>>(1, 1);
  coherent.banks[0].valid = {0};
  REQUIRE_FALSE(blah2::detection::coherentFamilyAvailable(&coherent));
  coherent.banks[0].valid[0] = 1;
  REQUIRE_FALSE(blah2::detection::coherentFamilyAvailable(&coherent));
  coherent.matchedValid[0] = {1}; coherent.matchedTraining[0] = {{1, 1}};
  REQUIRE(blah2::detection::coherentFamilyAvailable(&coherent));
}

TEST_CASE("offline fixed coherent publication recovers phase support with a reserved PFA",
    "[temporal][coherent][publication]")
{
  using namespace blah2::detection;
  CoherentIntegrationConfig config; config.enabled = true;
  config.policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
  DetectorIntegration candidate(8, 0, 0, 0, UINT32_MAX, config), baseline(8, 0);
  config.enabled = false;
  DetectorIntegration disabled(8, 0, 0, 0, UINT32_MAX, config);
  CfarDetector1D detector(.001, 1, 6, 0, 0, 8);
  Centroid centroid(1, 1, 1); Interpolate interpolate(true, true);
  IntegrationMetrics metrics;
  std::unique_ptr<Map<std::complex<double>>> frame;
  std::unique_ptr<Detection> detected;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    auto complex = map(1, 65); complex.doppler = {0};
    for (auto& value : complex.data[0])
      value = .2 + std::polar(1., 2 * std::acos(-1.) * double(sequence) / 8);
    complex.data[0][32] = {1.2, 0}; complex.set_metrics();
    frame = std::make_unique<Map<std::complex<double>>>(complex);
    auto power = std::make_unique<Map<std::complex<double>>>(complex);
    auto dormant = std::make_unique<Map<std::complex<double>>>(complex);
    const auto expected = baseline.process(power, 29, (sequence - 1) * 100, sequence * 100, true);
    auto inactive = disabled.process(dormant, 29, (sequence - 1) * 100, sequence * 100, true);
    metrics = candidate.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
    CoherentIntegrationInput input;
    input.complex = &complex; input.pilot = std::complex<double>{1, 0}; input.captureSampleRateHz = 100;
    candidate.qualifyCoherent(metrics, &input, (sequence - 1) * 100, *frame, &detector);
    disabled.qualifyCoherent(inactive, &input,
      (sequence - 1) * 100, *dormant, &detector);
    REQUIRE_FALSE(inactive.coherent);
    const auto reference = detectProducts(*power, detector, centroid, interpolate, expected);
    const auto unchanged = detectProducts(*dormant, detector, centroid, interpolate, inactive);
    REQUIRE(unchanged->primary_sha256() == reference->primary_sha256());
    detected = detectProducts(*frame, detector, centroid, interpolate, metrics);
    REQUIRE(metrics.coherent->publication);
    const auto& fixed = *metrics.coherent->publication;
    REQUIRE(fixed.declaredTrials == 28);
    REQUIRE(fixed.familyPfa == .0005);
    REQUIRE(fixed.hypothesisPfa == .0005 / 28);
    if (sequence == 8) {
      REQUIRE(reference->get_nDetections() == 0);
      REQUIRE(fixed.available);
      REQUIRE(detected->get_nDetections() == 1);
      const auto& lineage = detected->get_evidence().front();
      REQUIRE(lineage.bank >= 5); REQUIRE(lineage.bank <= 7);
      REQUIRE(Detection::valid_evidence(lineage));
      REQUIRE(lineage.newestSequence == 8);
      REQUIRE(metrics.coherent->publishedDetections[lineage.bank - 5] == 1);
    }
  }
  rapidjson::Document receipt; receipt.Parse(annotateIntegration("{}", metrics).c_str());
  REQUIRE_FALSE(receipt.HasParseError());
  const auto& qualification = receipt["detector_integration"]["coherent_qualification"];
  REQUIRE_FALSE(qualification["production_qualified"].GetBool());
  REQUIRE(qualification["power_family_pfa"].GetDouble() + qualification["coherent_family_pfa"].GetDouble() == .001);
  REQUIRE(qualification["fixed_union"]["declared_hypotheses"].GetUint64() == 28);
  // Refusal clears only phase history; power keeps the same reserved PFA.
  candidate.qualifyCoherent(metrics, nullptr, 700, *frame, &detector);
  REQUIRE_FALSE(coherentFamilyAvailable(metrics.coherent.get()));
  auto reserved = detector.forIntegration(8, 2);
  auto powerOnly = metrics; powerOnly.coherent.reset();
  const double currentTrials = track_before_detect::passTrials(8, 0, 0,
    track_before_detect::detectorPassCount(8) - 1);
  auto fullCurrent = detector.forIntegration(1, currentTrials);
  auto halfCurrent = detector.forIntegration(1, 2 * currentTrials);
  const CfarDetector1D::Training noise{12 * 1.44, 12};
  const double splitPower = (fullCurrent->matchedThreshold(noise) + halfCurrent->matchedThreshold(noise)) / 2;
  for (double amplitude : {std::sqrt(splitPower), 100.}) {
    metrics.evidence->currentMap->data[0][48] = {amplitude, 0};
    metrics.evidence->currentMap->set_metrics();
    const auto fallback = detectProducts(*frame, detector, centroid, interpolate, metrics);
    const auto expected = detectProducts(*frame, *reserved, centroid, interpolate, powerOnly);
    const auto unsplit = detectProducts(*frame, detector, centroid, interpolate, powerOnly);
    REQUIRE(fallback->primary_sha256() == expected->primary_sha256());
    REQUIRE(unsplit->get_nDetections() == 1);
    REQUIRE(fallback->get_nDetections() == uint64_t(amplitude == 100.));
  }
}

TEST_CASE("fixed coherent publication preserves canonical fractional range walk",
    "[temporal][coherent][fractional-publication]")
{
  using namespace blah2::detection;
  using Engine = blah2::integration::CoherentPathEvidence;
  using Complex = std::complex<double>;
  constexpr uint32_t columns = 65, rate = 1000, hop = 100, cut = 32;
  constexpr double drift = -.0125, frequency = 20, center = 137;
  const double tau = 2 * std::acos(-1.);
  for (bool fractional : {false, true}) for (bool spatial : {false, true})
      for (uint32_t captureRatio : {1u, 2u}) {
    CoherentIntegrationConfig config; config.enabled = true;
    config.policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
    const auto motion = track_before_detect::encodeMotionBins(0, 0, fractional);
    DetectorIntegration publication(8, motion, drift, spatial ? 1 : 0,
      UINT32_MAX, config, {}, {}, center, rate);
    Engine::Config canonical; canonical.minimumCoherence = 0;
    canonical.delayMotionBins = canonical.dopplerMotionBins = 0;
    canonical.refineDopplerPhase = true; canonical.interpolateDelay = fractional;
    canonical.delayDriftPerHz = fractional ? drift : 0;
    canonical.heterodyneCenterHz = center; canonical.delaySampleRateHz = rate;
    canonical.beamCount = spatial ? 1 : 0;
    Engine reference(canonical);
    auto roundedConfig = canonical; roundedConfig.interpolateDelay = false;
    Engine rounded(roundedConfig);
    std::vector<uint32_t> beams(columns, 1);
    std::vector<Complex> weights{{1, 0}};
    for (uint64_t cpi = 0; cpi < 8; ++cpi) {
      auto source = std::make_shared<Map<Complex>>(map(1, columns));
      source->doppler = {frequency};
      for (uint32_t column = 0; column < columns; ++column)
        source->data[0][column] = std::polar(1., tau *
          (.125 * (column - drift * frequency * cpi) + center * column / rate + frequency * .1 * cpi));
      source->set_metrics();
      auto power = std::make_unique<Map<Complex>>(*source);
      const uint64_t first = cpi * hop * captureRatio, end = first + hop * captureRatio;
      auto metrics = publication.process(power, 41, first, end, true);
      CoherentIntegrationInput input;
      input.complex = source.get(); input.pilot = Complex{1, 0};
      input.captureSampleRateHz = rate * captureRatio;
      std::vector<std::shared_ptr<Map<Complex>>> channels{source};
      Engine::SpatialInput projection{{source.get()}, channels, weights, 1};
      if (spatial) {
        input.beams = &beams; input.channelMaps = &channels; input.spatialWeights = &weights;
        input.spatialBeams = input.spatialChannels = 1;
      }
      publication.qualifyCoherent(metrics, &input, first, *power);
      const auto expected = reference.process(*source, metrics.window.epoch,
        metrics.window.newestSequence, first, input.captureSampleRateHz,
        input.beams, end, nullptr, nullptr, spatial ? &projection : nullptr, metrics.evidence.get());
      const auto integer = rounded.process(*source, metrics.window.epoch,
        metrics.window.newestSequence, first, input.captureSampleRateHz,
        input.beams, end, nullptr, nullptr, spatial ? &projection : nullptr, metrics.evidence.get());
      REQUIRE(metrics.coherent);
      for (uint32_t index = 0; index < expected.size(); ++index) {
        const auto& actual = metrics.coherent->banks[index];
        REQUIRE(actual.ready == expected[index].ready);
        if (!actual.ready) continue;
        REQUIRE(actual.valid == expected[index].valid);
        REQUIRE(actual.map->data == expected[index].map->data);
        REQUIRE(actual.phaseTrial == expected[index].phaseTrial);
        REQUIRE(actual.whiteRangeNoiseGain == expected[index].whiteRangeNoiseGain);
        REQUIRE(actual.firstSamples == expected[index].firstSamples);
        if (fractional && cpi == 7) {
          REQUIRE(actual.coherence[cut] > .9999);
          REQUIRE(std::abs(actual.map->data[0][cut] -
            std::sqrt(double(actual.depth)) * source->data[0][cut]) < .005);
          REQUIRE(actual.map->data[0][cut] != integer[index].map->data[0][cut]);
          REQUIRE_FALSE(actual.valid[0]);
          REQUIRE_FALSE(actual.valid[columns - 1]);
        }
      }
    }
  }
}

TEST_CASE("offline fixed coherent candidates use canonical publication and tracker lineage",
    "[temporal][coherent][publication][lineage]")
{
  using namespace blah2::detection;
  DetectorIntegration integration(8, 0);
  CfarDetector1D detector(.001, 1, 6, 0, 0, 8);
  Centroid centroid(1, 1, 1); Interpolate interpolate(true, true);
  std::unique_ptr<Map<std::complex<double>>> frame;
  IntegrationMetrics metrics;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    frame = std::make_unique<Map<std::complex<double>>>(map(1, 65));
    for (auto& value : frame->data[0]) value = {1, 0};
    frame->set_metrics();
    metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
  }
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->policy = CoherentResearchPolicy::fixedHypothesisPublicationV1;
  metrics.coherent->publication.emplace();
  auto& fixed = *metrics.coherent->publication; fixed.available = true;
  fixed.windows[2] = metrics.evidence->banks[3].window;
  metrics.coherent->banks[2].map = std::make_unique<Map<std::complex<double>>>(*frame);
  CoherentCfarUnion::Candidate accepted;
  accepted.delay = 31; accepted.doppler = -.5; accepted.snr = 20; accepted.ratio = 3;
  accepted.fixed.depth = 8; accepted.fixed.beam = 2; accepted.fixed.motion = {1, -1};
  fixed.candidates.push_back(accepted);
  auto detected = detectProducts(*frame, detector, centroid, interpolate, metrics,
    nullptr, [](uint32_t, uint32_t) { return 1u; });
  REQUIRE(detected->get_nDetections() == 1);
  REQUIRE(detected->get_spatial().front() == 2);
  const auto& source = detected->get_evidence().front();
  REQUIRE(source.bank == 7); REQUIRE(source.depth == 8);
  REQUIRE(source.delayMotion == 1); REQUIRE(source.dopplerMotion == -1);
  REQUIRE(source.sequences == fixed.windows[2].sequences);
  Tracker tracker(4, 25, 20, 1, 0, 100, 2, -100);
  tracker.configureSpatialAssociation(4, 1, 4);
  tracker.configureMaximumEvidenceDepth(8);
  REQUIRE(trackProducts(*detected, tracker, 8000, metrics)->get_n() == 1);
  REQUIRE(tracker.frame_diagnostics().independentCredits == 1);
  metrics.historyReset = false;
  trackProducts(*detected, tracker, 8001, metrics);
  REQUIRE(tracker.frame_diagnostics().independentCredits == 0);
}

TEST_CASE("bounded coherent candidate receipts retain exact per-cell diagnostics", "[temporal][coherent][receipt]")
{
  using namespace blah2::detection;
  IntegrationMetrics metrics; metrics.cpis = 8;
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->policy = CoherentResearchPolicy::fractionalObservationV1;
  metrics.coherent->declaredCoherentTrials = 28;
  auto& bank = metrics.coherent->banks[2]; bank.ready = true; bank.depth = 8;
  bank.map = std::make_unique<Map<std::complex<double>>>(map(1, 2));
  for (auto& value : bank.map->data[0]) value = {1, 0};
  bank.map->set_metrics(); bank.valid = {1, 1}; bank.motion.resize(2);
  bank.coherence = {.25, .9}; bank.whiteRangeNoiseGain = {1.125};
  bank.sampleRateHz = 24576000;
  bank.window.epoch = 9007199254741001ULL; bank.window.newestSequence = 9007199254741010ULL;
  bank.window.depth = 8;
  for (uint32_t age = 0; age < 8; ++age) {
    bank.window.sequences[age] = bank.window.newestSequence - age;
    bank.window.firstSamples[age] = 9007199254741100ULL - age * 10;
    bank.window.endSamples[age] = bank.window.firstSamples[age] + 10;
  }
  CoherentIntegrationMetrics::CandidateFate candidate;
  candidate.column = 0; metrics.coherent->candidateFates[2].push_back(candidate);
  candidate.column = 1; metrics.coherent->candidateFates[2].push_back(candidate);
  rapidjson::Document receipt; receipt.Parse(annotateIntegration("{}", metrics).c_str());
  REQUIRE_FALSE(receipt.HasParseError());
  const auto& qualification = receipt["detector_integration"]["coherent_qualification"];
  REQUIRE(std::string(qualification["research_policy"].GetString()) == coherentResearchPolicyName(metrics.coherent->policy));
  REQUIRE_FALSE(qualification["production_qualified"].GetBool());
  const auto& candidates = qualification["banks"][2]["candidate_fates"];
  REQUIRE(candidates.Size() == 2); REQUIRE(candidates[0]["coherence"].GetDouble() == .25);
  REQUIRE(candidates[1]["coherence"].GetDouble() == .9);
  REQUIRE(candidates[0]["white_range_noise_gain"].GetDouble() == 1.125);
  REQUIRE(candidates[1]["white_range_noise_gain"].IsNull());
  const auto& lineage = candidates[0]["lineage"];
  REQUIRE(std::string(lineage["history_epoch_exact"].GetString()) == "9007199254741001");
  REQUIRE(std::string(lineage["newest_sequence_exact"].GetString()) == "9007199254741010");
  REQUIRE(lineage["sample_rate_hz"].GetUint() == bank.sampleRateHz);
  for (uint32_t age = 0; age < 8; ++age) {
    REQUIRE(std::string(lineage["support_sequences_exact"][age].GetString()) == std::to_string(bank.window.sequences[age]));
    REQUIRE(std::string(lineage["support_first_samples_exact"][age].GetString()) == std::to_string(bank.window.firstSamples[age]));
    REQUIRE(std::string(lineage["support_end_samples_exact"][age].GetString()) == std::to_string(bank.window.endSamples[age]));
  }
  REQUIRE(metrics.coherent->candidateFates[2].size() == 2);
  REQUIRE(metrics.coherent->declaredCoherentTrials == 28);
}

TEST_CASE("qualified coherent observations cannot replace or publish primary evidence",
    "[temporal][coherent][fallback][lineage]")
{
  using namespace blah2::detection;
  constexpr uint32_t rows = 3, columns = 33;
  constexpr int32_t minimumDelay = 0;
  constexpr double minimumAbsDoppler = 0;
  DetectorIntegration integration(8, 0);
  CfarDetector1D detector(1e-6, 1, 4, minimumDelay, minimumAbsDoppler, 8);
  Centroid centroid(1, 1, 10); Interpolate interpolate(true, true);
  std::unique_ptr<Map<std::complex<double>>> frame;
  IntegrationMetrics metrics;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    frame = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
    for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
    // Only the accumulated power history contains this target on CPI eight.
    if (sequence < 8) frame->data[1][16] = {1000, 0};
    frame->set_metrics();
    metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
  }
  CfarDetector1D::Trials powerTrials;
  const auto fallback = detectProducts(*frame, detector, centroid, interpolate,
    metrics, nullptr, {}, &powerTrials);
  REQUIRE(fallback->get_nDetections() == 1);
  REQUIRE(fallback->get_evidence().front().depth > 1);
  REQUIRE(fallback->get_evidence().front().bank < 5);

  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->declaredCoherentTrials = 28;
  metrics.coherent->reason = "observation_only_scores";
  auto& bank = metrics.coherent->banks[2];
  bank.ready = true; bank.depth = 8;
  bank.map = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
  for (auto& row : bank.map->data) for (auto& value : row) value = {1, 0};
  bank.valid.assign(rows * columns, 1); bank.motion.resize(rows * columns);
  bank.window = metrics.evidence->banks[3].window;
  constantMatchedTraining(*metrics.coherent, 2, 1, 4);
  CfarDetector1D::Trials coherentTrials;
  auto selected = detectProducts(*frame, detector, centroid, interpolate,
    metrics, nullptr, {}, &coherentTrials);
  REQUIRE(selected->get_nDetections() == 1);
  REQUIRE(selected->get_evidence().front().bank < 5);
  REQUIRE(metrics.coherent->acceptedCells[2] == 0);
  // The fixture includes delay -1, outside this detector's admitted domain.
  const uint64_t admittedCells = uint64_t(std::count_if(frame->delay.begin(), frame->delay.end(),
    [](double delay) { return delay >= minimumDelay; })) *
    uint64_t(std::count_if(frame->doppler.begin(), frame->doppler.end(),
      [](double doppler) { return std::abs(doppler) >= minimumAbsDoppler; }));
  REQUIRE(admittedCells > 0);
  REQUIRE(admittedCells < rows * columns);
  REQUIRE(metrics.coherent->evaluatedCells[2] == admittedCells);
  REQUIRE(coherentTrials.evaluated == powerTrials.evaluated);
  REQUIRE(coherentTrials.accepted == powerTrials.accepted);

  bank.map->data[1][16] = {1000, 0}; bank.map->set_metrics();
  selected = detectProducts(*frame, detector, centroid, interpolate, metrics);
  REQUIRE(selected->get_nDetections() == 1);
  REQUIRE(selected->to_json(800) == fallback->to_json(800));
  REQUIRE(metrics.coherent->acceptedCells[2] == 1);
  REQUIRE(metrics.coherent->publishedDetections[2] == 0);
  REQUIRE(metrics.coherent->reinforcedCurrentDetections[2] == 0);
  REQUIRE(annotateIntegration("{}", metrics).find("\"temporal_statistic\":\"temporal_power\"") != std::string::npos);
  const auto fate = std::find_if(metrics.coherent->candidateFates[2].begin(),
    metrics.coherent->candidateFates[2].end(), [](const auto& value) { return value.row == 1 && value.column == 16; });
  REQUIRE(fate != metrics.coherent->candidateFates[2].end());
  REQUIRE(std::string(fate->fate) == "observation_no_current_primary");
  REQUIRE(fate->overlap); REQUIRE(fate->competingBank < 5);

  // Changing the winning statistic for the same aperture is not new evidence.
  Tracker tracker(4, 25, 20, 1, 0, 100, 2, -100);
  tracker.configureMaximumEvidenceDepth(8);
  const auto tracks = tracker.process(fallback.get(), 8000);
  REQUIRE(tracks->get_n() == 1);
  tracker.process(selected.get(), 8001);
  REQUIRE(tracker.frame_diagnostics().creditedCpis == 0);

  // A coherent-only location cannot become a standalone detection or birth.
  bank.map->data[1][16] = {1, 0}; bank.map->data[1][25] = {1000, 0}; bank.map->set_metrics();
  selected = detectProducts(*frame, detector, centroid, interpolate, metrics);
  REQUIRE(metrics.coherent->acceptedCells[2] == 1);
  REQUIRE(selected->to_json(800) == fallback->to_json(800));
  REQUIRE(metrics.coherent->publishedDetections[2] == 0);
  const auto standalone = std::find_if(metrics.coherent->candidateFates[2].begin(),
    metrics.coherent->candidateFates[2].end(), [](const auto& value) { return value.row == 1 && value.column == 25; });
  REQUIRE(standalone != metrics.coherent->candidateFates[2].end());
  REQUIRE_FALSE(standalone->overlap);
  REQUIRE(std::string(standalone->fate) == "observation_no_current_primary");

  const auto epoch = bank.window.epoch;
  ++bank.window.epoch;
  selected = detectProducts(*frame, detector, centroid, interpolate, metrics);
  REQUIRE(selected->to_json(800) == fallback->to_json(800));
  REQUIRE(metrics.coherent->acceptedCells[2] == 0);
  bank.window.epoch = epoch;

  bank.valid.assign(rows * columns, 0); // Backend refusal leaves the complete power fallback.
  coherentTrials = {};
  selected = detectProducts(*frame, detector, centroid, interpolate,
    metrics, nullptr, {}, &coherentTrials);
  REQUIRE(selected->to_json(800) == fallback->to_json(800));
  REQUIRE(coherentTrials.evaluated == powerTrials.evaluated);
  REQUIRE(annotateIntegration("{}", metrics).find("\"temporal_statistic\":\"temporal_power\"") != std::string::npos);
}

TEST_CASE("coherent observation retains support only at the surviving current-CPI key", "[temporal][coherent][reinforcement]")
{
  using namespace blah2::detection;
  constexpr uint32_t rows = 3, columns = 33;
  for (const uint32_t separation : {0u, 1u, 5u}) for (const bool sameBeam : {false, true}) {
    CAPTURE(separation, sameBeam);
    DetectorIntegration integration(8, 0);
    CfarDetector1D detector(1e-6, 1, 4, 0, 0, 8);
    Centroid centroid(2, 1, 10); Interpolate interpolate(true, true);
    IntegrationMetrics metrics; std::unique_ptr<Map<std::complex<double>>> frame;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
      frame = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
      for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
      frame->data[1][16] = {1000, 0}; frame->set_metrics();
      metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
    }
    const auto spatial = [&](uint32_t, uint32_t column) { return sameBeam || column == 16 ? 1u : 2u; };
    CfarDetector1D::Trials baselineTrials;
    const auto baseline = detectProducts(*frame, detector, centroid, interpolate, metrics,
      nullptr, spatial, &baselineTrials, 7);
    metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
    metrics.coherent->declaredCoherentTrials = 28;
    for (size_t index = 0; index < 3; ++index) {
      auto& bank = metrics.coherent->banks[index]; bank.ready = true; bank.depth = 2u << index;
      bank.map = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
      for (auto& row : bank.map->data) for (auto& value : row) value = {1, 0};
      bank.map->data[1][16 + separation] = {1000, 0}; bank.map->set_metrics();
      bank.valid.assign(rows * columns, 1); bank.motion.resize(rows * columns);
      bank.phaseTrials = 1; bank.phaseTrial.assign(rows * columns, 0);
      bank.window = metrics.evidence->banks[index + 1].window;
      constantMatchedTraining(*metrics.coherent, index, 1, 4);
    }
    CfarDetector1D::Trials observedTrials;
    auto selected = detectProducts(*frame, detector, centroid, interpolate, metrics, nullptr, spatial, &observedTrials, 7);
    REQUIRE(selected->get_delay() == baseline->get_delay());
    REQUIRE(selected->get_doppler() == baseline->get_doppler());
    REQUIRE(selected->get_snr() == baseline->get_snr());
    REQUIRE(selected->get_spatial() == baseline->get_spatial());
    auto primaryOnly = *selected; auto sources = primaryOnly.get_evidence();
    for (auto& source : sources) source.coherentReinforcement.reset();
    primaryOnly.set_evidence(std::move(sources));
    REQUIRE(primaryOnly.to_json(800) == baseline->to_json(800));
    REQUIRE(observedTrials.evaluated == baselineTrials.evaluated);
    REQUIRE(observedTrials.accepted == baselineTrials.accepted);
    REQUIRE(observedTrials.maximumCutToThreshold == baselineTrials.maximumCutToThreshold);
    const auto current = std::find_if(selected->get_evidence().begin(), selected->get_evidence().end(),
      [](const auto& value) { return value.bank == 0; });
    REQUIRE(current != selected->get_evidence().end()); REQUIRE(current->depth == 1);
    const bool expected = separation == 0;
    REQUIRE(Detection::valid_coherent_reinforcement(*current) == expected);
    for (size_t index = 0; index < 3; ++index) {
      REQUIRE(metrics.coherent->reinforcedCurrentDetections[index] == uint64_t(expected));
      REQUIRE(metrics.coherent->publishedDetections[index] == 0);
      REQUIRE(metrics.coherent->acceptedCells[index] == 1);
      if (expected) {
        const auto& support = current->coherentReinforcement->families[index];
        REQUIRE(support.lineage.bank == 5 + index); REQUIRE(support.lineage.depth == (2u << index));
        REQUIRE(support.lineage.sequences == metrics.coherent->banks[index].window.sequences);
        REQUIRE(support.cutToThreshold > 1); REQUIRE(support.column == 16 + separation);
      }
    }
    // Missing phase identity cannot manufacture support; primary publication
    // and its confidence/coordinates remain unchanged.
    const auto delay = selected->get_delay(), doppler = selected->get_doppler(), snr = selected->get_snr();
    for (auto& bank : metrics.coherent->banks) bank.phaseTrial.clear();
    const auto unannotated = detectProducts(*frame, detector, centroid, interpolate, metrics, nullptr, spatial, nullptr, 7);
    REQUIRE(unannotated->get_delay() == delay); REQUIRE(unannotated->get_doppler() == doppler);
    REQUIRE(unannotated->get_snr() == snr);
    for (const auto& source : unannotated->get_evidence()) REQUIRE_FALSE(source.coherentReinforcement);
  }
}

TEST_CASE("observation-only coherence preserves a depth-two hit lost by threshold splitting",
  "[temporal][coherent][reinforcement][threshold-split]")
{
  using namespace blah2::detection;
  constexpr uint32_t rows = 3, columns = 33;
  constexpr double pfa = 1e-6;
  DetectorIntegration integration(8, 0); CfarDetector1D detector(pfa, 1, 4, 0, 0, 8);
  Centroid centroid(1, 1, 10); Interpolate interpolate(true, true);
  IntegrationMetrics metrics; std::unique_ptr<Map<std::complex<double>>> frame;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    frame = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
    for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
    frame->set_metrics();
    metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
  }
  auto& aperture = metrics.evidence->banks[0];
  const double original = integrated_cfar::alpha(pfa / 4, 8, 2);
  const double split = integrated_cfar::alpha(pfa / 8, 8, 2);
  REQUIRE(split > original);
  const double cut = (original + split) / 2;
  aperture.detectorPower.assign(rows * columns, 1);
  aperture.validCells.assign(rows * columns, 1);
  aperture.detectorPower[columns + 16] = cut;
  for (auto& row : aperture.map->data) for (auto& value : row) value = {1, 0};
  aperture.map->data[1][16] = {std::sqrt(cut), 0}; aperture.map->set_metrics();
  const auto oldOriginal = detector.forIntegration(2, 4)->process(aperture.map.get(),
    aperture.validCells, nullptr, nullptr, SIZE_MAX, nullptr, nullptr, &aperture.detectorPower);
  const auto oldSplit = detector.forIntegration(2, 8)->process(aperture.map.get(),
    aperture.validCells, nullptr, nullptr, SIZE_MAX, nullptr, nullptr, &aperture.detectorPower);
  REQUIRE(oldOriginal->get_nDetections() == 1); REQUIRE(oldSplit->get_nDetections() == 0);
  CfarDetector1D::Trials baselineTrials, observedTrials;
  const auto baseline = detectProducts(*frame, detector, centroid, interpolate, metrics, nullptr, {}, &baselineTrials);
  REQUIRE(baseline->get_nDetections() == 1); REQUIRE(baseline->get_evidence().front().depth == 2);
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->declaredCoherentTrials = 28;
  auto& coherent = metrics.coherent->banks[0]; coherent.ready = true; coherent.depth = 2;
  coherent.map = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
  for (auto& row : coherent.map->data) for (auto& value : row) value = {1, 0};
  coherent.map->set_metrics(); coherent.valid.assign(rows * columns, 1);
  coherent.motion.resize(rows * columns); coherent.window = metrics.evidence->banks[1].window;
  constantMatchedTraining(*metrics.coherent, 0, 1, 4);
  REQUIRE(coherentFamilyAvailable(metrics.coherent.get()));
  const auto observed = detectProducts(*frame, detector, centroid, interpolate, metrics, nullptr, {}, &observedTrials);
  REQUIRE(metrics.coherent->acceptedCells[0] == 0);
  REQUIRE(observed->to_json(800) == baseline->to_json(800));
  REQUIRE(observed->get_delay() == baseline->get_delay()); REQUIRE(observed->get_snr() == baseline->get_snr());
  REQUIRE(observedTrials.evaluated == baselineTrials.evaluated);
  REQUIRE(observedTrials.accepted == baselineTrials.accepted);
  REQUIRE(observedTrials.maximumCutToThreshold == baselineTrials.maximumCutToThreshold);
  Tracker baseTracker(4, 25, 20, 1, 0, 100, 2, -100), observedTracker(4, 25, 20, 1, 0, 100, 2, -100);
  baseTracker.configureMaximumEvidenceDepth(8); observedTracker.configureMaximumEvidenceDepth(8);
  for (const uint64_t timestamp : {8000u, 9000u}) {
    const auto baseTracks = baseTracker.process(baseline.get(), timestamp);
    const auto observedTracks = observedTracker.process(observed.get(), timestamp);
    REQUIRE(baseTracks->to_json(timestamp) == observedTracks->to_json(timestamp));
    REQUIRE(baseTracker.frame_diagnostics().creditedCpis == observedTracker.frame_diagnostics().creditedCpis);
    REQUIRE(baseTracker.frame_diagnostics().independentCredits == observedTracker.frame_diagnostics().independentCredits);
  }
}

TEST_CASE("deep integration preserves per-CPI detection and independent confirmation",
  "[temporal][lineage][single-cpi]")
{
  constexpr uint32_t rows = 3, columns = 33;
  for (const uint32_t maximum : {4u, 8u}) for (const uint32_t positiveCpis : {1u, 4u}) {
    blah2::detection::DetectorIntegration integration(maximum, 0);
    CfarDetector1D detector(1e-6, 1, 4, 0, 0, maximum);
    Centroid centroid(2, 1, 10); Interpolate interpolate(true, true);
    Tracker tracker(4, 25, 20, 1, 0, 100, 2, -100);
    tracker.configureMaximumEvidenceDepth(maximum);
    uint64_t credits = 0;
    for (uint64_t sequence = 1; sequence <= positiveCpis + maximum; ++sequence) {
      CAPTURE(maximum, positiveCpis, sequence);
      auto frame = std::make_unique<Map<std::complex<double>>>(rows, columns);
      frame->doppler = {-10, 0, 10};
      for (uint32_t column = 0; column < columns; ++column) frame->delay.push_back(column);
      for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
      if (sequence <= positiveCpis) frame->data[1][16] = {sequence == 1 ? 1000.0 : 100.0, 0};
      frame->set_metrics();
      const auto metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
      REQUIRE(metrics.ready);
      CfarDetector1D::Trials trials;
      auto detections = blah2::detection::detectProducts(*frame, detector, centroid,
        interpolate, metrics, nullptr, {}, &trials, 7);
      const uint64_t readyPasses = 1 + (sequence >= 2 ? 2 : 0) +
        (sequence >= 4 ? 1 : 0) + (maximum == 8 && sequence >= 8 ? 1 : 0);
      REQUIRE(trials.evaluated == rows * columns * readyPasses);
      if (sequence <= positiveCpis) {
        REQUIRE(detections->get_nDetections() == 1);
        const auto& source = detections->get_evidence().front();
        REQUIRE(source.depth == 1);
        REQUIRE(source.bank == 0);
        REQUIRE(source.newestSequence == sequence);
        REQUIRE(source.sequences[0] == sequence);
        REQUIRE(source.sequences[1] == 0);
        REQUIRE(source.delayMotion == 0);
        REQUIRE(source.dopplerMotion == 0);
      } else for (const auto& source : detections->get_evidence()) REQUIRE(source.depth > 1);
      auto tracks = tracker.process(detections.get(), sequence * 1000);
      credits += tracker.frame_diagnostics().independentCredits;
      REQUIRE(credits == std::min<uint64_t>(sequence, positiveCpis));
      REQUIRE(tracker.frame_diagnostics().creditedCpis == (sequence <= positiveCpis ? 1 : 0));
      REQUIRE(tracks->get_n() == 1);
      if (sequence <= positiveCpis) {
        REQUIRE(tracks->get_current_source(0) == Track::Source::detector);
        REQUIRE(tracks->get_current(0).get_evidence().front().depth == 1);
        REQUIRE(tracks->get_state(0) == (sequence >= 4 ? "ACTIVE" : sequence == 1 ? "TENTATIVE" : "ASSOCIATED"));
      }
      if (positiveCpis == 1) REQUIRE(tracks->get_state(0) != "ACTIVE");
      if (sequence == positiveCpis + maximum) {
        REQUIRE(detections->get_nDetections() == 0);
        REQUIRE(tracks->get_current_source(0) == Track::Source::prediction);
        rapidjson::Document published; published.Parse(tracks->to_json(sequence * 1000).c_str());
        REQUIRE_FALSE(published.HasParseError());
        REQUIRE(published.HasMember("data")); REQUIRE(published["data"].IsArray());
        if (positiveCpis == 1) REQUIRE(published["data"].Empty()); // Tentative tracks are not published.
        else {
          REQUIRE(published["data"].Size() == 1);
          REQUIRE_FALSE(published["data"][0]["measured"].GetBool());
          REQUIRE_FALSE(published["data"][0].HasMember("measurement_evidence"));
        }
      }
    }
  }
}

TEST_CASE("coherent observation keeps the full declared trial allocation at every depth",
    "[temporal][coherent][pfa]")
{
  using namespace blah2::detection;
  constexpr uint32_t rows = 3, columns = 33;
  constexpr double familyPfa = .01;
  DetectorIntegration integration(8, 0);
  CfarDetector1D detector(familyPfa, 0, 2, 0, 0, 8);
  Centroid centroid(1, 1, 10); Interpolate interpolate(true, true);
  std::unique_ptr<Map<std::complex<double>>> frame;
  IntegrationMetrics metrics;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    frame = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
    for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
    frame->set_metrics();
    metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
  }
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->declaredCoherentTrials = 4 + 8 + 16;
  const double threshold = integrated_cfar::alpha(
    familyPfa / (4 * metrics.coherent->declaredCoherentTrials), 4, 1);
  for (uint8_t index = 0; index < 3; ++index) {
    auto& bank = metrics.coherent->banks[index];
    bank.depth = 2u << index;
    bank.map = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
    bank.valid.assign(rows * columns, 1); bank.motion.resize(rows * columns);
    bank.window = metrics.evidence->banks[index + 1].window;
    constantMatchedTraining(*metrics.coherent, index, 0, 2);
  }
  // Readiness or missing cells must not recycle the budget of declared but
  // unavailable trials. Each observed coherent depth uses the same cutoff,
  // independently of the unchanged primary detector publication.
  for (uint8_t active = 0; active < 3; ++active) for (bool allReady : {false, true}) {
    for (uint8_t index = 0; index < 3; ++index) {
      auto& bank = metrics.coherent->banks[index];
      bank.ready = allReady || index == active;
      for (auto& row : bank.map->data) for (auto& value : row) value = {1, 0};
    }
    auto& bank = metrics.coherent->banks[active];
    for (double factor : {.99, 1.01}) {
      bank.map->data[1][16] = {std::sqrt(threshold * factor), 0};
      bank.map->set_metrics();
      const auto detected = detectProducts(*frame, detector, centroid, interpolate, metrics);
      CAPTURE(active, allReady, factor);
      REQUIRE(detected->get_nDetections() == 0);
      REQUIRE(metrics.coherent->acceptedCells[active] == (factor > 1 ? 1 : 0));
      REQUIRE(metrics.coherent->publishedDetections[active] == 0);
      REQUIRE(metrics.coherent->maximumCutToThreshold[active] == Catch::Approx(factor));
    }
  }
}

TEST_CASE("coherent observation requires exact fixed-hypothesis training", "[temporal][coherent][pfa]")
{
  using namespace blah2::detection;
  DetectorIntegration integration(8, 0);
  CfarDetector1D detector(.01, 0, 2, 0, 0, 8);
  Centroid centroid(1, 1, 10); Interpolate interpolate(true, true);
  std::unique_ptr<Map<std::complex<double>>> frame;
  IntegrationMetrics metrics;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
    frame = std::make_unique<Map<std::complex<double>>>(map(3, 33));
    for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
    frame->set_metrics();
    metrics = integration.process(frame, 29, (sequence - 1) * 100, sequence * 100, true);
  }
  metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
  metrics.coherent->declaredCoherentTrials = 28;
  auto& bank = metrics.coherent->banks[2];
  bank.depth = 8; bank.ready = true;
  bank.map = std::make_unique<Map<std::complex<double>>>(map(3, 33));
  bank.valid.assign(99, 1); bank.motion.resize(99);
  bank.window = metrics.evidence->banks[3].window;
  constantMatchedTraining(*metrics.coherent, 2, 0, 2);
  for (auto& row : bank.map->data) for (auto& value : row) value = {2, 0};
  const double threshold = integrated_cfar::alpha(.01 / (4 * 28), 4, 1);
  bank.map->data[1][16] = {std::sqrt(threshold * 1.1), 0};
  bank.map->set_metrics();
  // A phase-max background would reject this CUT. Fixed-hypothesis training recovers it
  // with the same exponential coefficient and the full declared trial charge.
  const auto oldPass = detector.forIntegration(1, 4 * 28);
  REQUIRE(oldPass->process(bank.map.get(), bank.valid)->get_nDetections() == 0);
  const auto selected = detectProducts(*frame, detector, centroid, interpolate, metrics);
  REQUIRE(selected->get_nDetections() == 0);
  REQUIRE(metrics.coherent->acceptedCells[2] == 1);
  REQUIRE(metrics.coherent->publishedDetections[2] == 0);
  REQUIRE(bank.lineageAt(49).sequences == bank.window.sequences);
  REQUIRE(metrics.coherent->maximumCutToThreshold[2] == Catch::Approx(1.1));
  metrics.coherent->matchedTraining[2].clear(); metrics.coherent->matchedValid[2].clear();
  REQUIRE(detectProducts(*frame, detector, centroid, interpolate, metrics)->get_nDetections() == 0);

  // A quiet current CPI cannot replace the actual fixed-hypothesis noise scale.
  constantMatchedTraining(*metrics.coherent, 2, 0, 2, 100);
  REQUIRE(detectProducts(*frame, detector, centroid, interpolate, metrics)->get_nDetections() == 0);
  REQUIRE(metrics.coherent->acceptedCells[2] == 0);
}

TEST_CASE("coherent SNR excludes unavailable path storage", "[temporal][coherent][lineage]")
{
  using Engine = blah2::integration::CoherentPathEvidence;
  Engine::Config config;
  config.maximumCpis = 2; config.delayMotionBins = config.dopplerMotionBins = 0;
  config.minimumCoherence = 0; config.beamCount = 2;
  Engine engine(config);
  auto input = map(3, 5);
  for (auto& hz : input.doppler) hz = 0;
  for (auto& row : input.data) for (auto& value : row) value = {1, 0};
  std::vector<uint32_t> beams(15, 1);
  engine.process(input, 1, 1, 0, 100, &beams);
  beams[7] = 2;
  const auto result = engine.process(input, 1, 2, 10, 100, &beams);
  const auto& bank = result[0];
  REQUIRE(bank.ready);
  REQUIRE(bank.valid[7] == 0);
  REQUIRE(std::count(bank.valid.begin(), bank.valid.end(), uint8_t(1)) == 14);
  REQUIRE(bank.map->noisePower == Catch::Approx(10 * std::log10(std::sqrt(2.0))));
  REQUIRE(bank.map->maxPower == Catch::Approx(0).margin(1e-12));
}

TEST_CASE("mixed temporal suppression preserves strong fresh evidence and weak deep births",
    "[temporal][lineage][single-cpi]")
{
  struct Case { double current, deep, minimum; bool fresh; };
  for (const auto test : {Case{6,6,7,false}, Case{6,8,7,false}, Case{8,10,7,true},
      Case{8,10,9,false}, Case{9.1000002,10,9.1,true}, Case{8,10,0,false}})
    for (double separation : {0.0, 1.0}) for (uint32_t maximum : {4u, 8u}) {
      Detection candidates({16,16+separation}, {0,0}, {test.deep,test.current});
      candidates.set_evidence({{29,8,4,3,0,0,{8,7,6,5}}, {29,8,1,0,0,0,{8}}});
      Centroid centroid(2,1,1);
      const auto selected = centroid.process(&candidates, test.minimum);
      REQUIRE(selected->get_nDetections() == 1);
      REQUIRE(selected->get_evidence().front().depth == (test.fresh ? 1 : 4));
      // Same-key consolidation and the final neighborhood use one ordering.
      REQUIRE(blah2::detection::integrated_cfar::temporalCandidateBetter(true,test.current,
        false,test.deep,test.minimum,false) == test.fresh);
      if (!test.minimum) continue; // Detector-only mode has no birth guarantee.
      Tracker tracker(2,9,20,1,0,100,2,test.minimum == 7 ? 5 : test.minimum);
      tracker.configureMaximumEvidenceDepth(maximum);
      const auto tracks = tracker.process(selected.get(), 8000);
      REQUIRE(tracks->get_n() == 1);
      REQUIRE(tracks->get_current(0).get_evidence().front().depth == (test.fresh ? 1 : 4));
    }
  Detection weak(16, 0, 6); weak.set_evidence({{29,8,1,0,0,0,{8}}});
  Tracker tracker(2,9,20,1,0,100,2,5); tracker.configureMaximumEvidenceDepth(4);
  REQUIRE(tracker.process(&weak,8000)->get_n() == 0); // Gate is not relaxed.
}

TEST_CASE("two-CPI production bank retains only adjacent mean-power evidence")
{
  for (const uint32_t motion : {0u, 1u}) {
    blah2::integration::TemporalEvidence engine({2, motion, motion});
    auto previous = map(5, 5);
    previous.data[1][1] = {4, 0};
    auto first = engine.process(previous, 4, 10);
    REQUIRE(first.availableCpis == 1);
    for (const auto& bank : first.banks) REQUIRE_FALSE(bank.ready);
    auto current = map(5, 5);
    current.data[2][2] = {2, 0};
    auto second = engine.process(current, 4, 11);
    auto& bank = second.banks[motion ? 1 : 0];
    REQUIRE(bank.ready);
    REQUIRE(std::norm(bank.map->data[2][2]) == Catch::Approx(motion ? 10 : 2));
    REQUIRE(bank.lineageAt(12).supportSequences() == std::vector<uint64_t>{11, 10});
    REQUIRE(bank.lineageAt(12).delayMotion == int(motion));
    REQUIRE(bank.lineageAt(12).dopplerMotion == int(motion));
    REQUIRE_FALSE(second.banks[2].ready);
    REQUIRE_FALSE(second.banks[3].ready);
    REQUIRE_THROWS(engine.process(current, 4, 11));
    REQUIRE_THROWS(engine.process(current, 5, 12));
    auto background = map(5, 5);
    auto third = engine.process(background, 4, 12);
    REQUIRE(third.availableCpis == 2);
    REQUIRE(std::norm(third.banks[motion ? 1 : 0].map->data[2][2]) ==
      Catch::Approx(2));
    REQUIRE(third.banks[0].window.supportSequences() == std::vector<uint64_t>{12, 11});
    engine.reset();
    const auto fresh = engine.process(current, 5, 1);
    REQUIRE(fresh.availableCpis == 1);
    REQUIRE_FALSE(fresh.banks[0].ready);
  }
}

TEST_CASE("two-CPI nextafter motion ties retain the first complete mean-power path")
{
  for(uint32_t maximum:{2u,4u,8u}) {
    blah2::integration::TemporalEvidence engine({maximum,1,1});
    auto previous=map(3,3);
    previous.data[2][2]={1,0}; // First path: dr=-1, dc=-1.
    previous.data[2][1]={std::nextafter(1.0,2.0),0}; // Larger old power, same rounded mean.
    engine.process(previous,7,1);
    auto current=map(3,3);current.data[1][1]={2,0};
    const auto result=engine.process(current,7,2);
    const auto& bank=result.banks[1];
    REQUIRE(bank.map->data[1][1].real()==std::sqrt(2.5));
    const auto lineage=bank.lineageAt(4);
    REQUIRE(lineage.depth==2);
    REQUIRE(lineage.delayMotion==-1);
    REQUIRE(lineage.dopplerMotion==-1);
    REQUIRE(lineage.supportSequences()==std::vector<uint64_t>{2,1});
  }
}

TEST_CASE("borrowed temporal rows preserve exact banks metrics masks and lineage",
  "[temporal-parallel]")
{
  blah2::utility::FixedExecutor executor(3);
  std::atomic<uint64_t> generation{7};
  const blah2::integration::EvidenceWorkBudget budget{
    std::chrono::steady_clock::time_point::max(), nullptr, &executor, &generation, 7};
  for (const uint32_t depth : {2u, 4u, 8u})
    for (const bool gated : {false, true}) {
      if (depth == 2 && gated) continue;
      const double drift = depth == 2 ? 0 : -.566;
      const blah2::integration::TemporalEvidence::Config config{
        depth, 1, 2, drift, gated ? 8u : 0u, gated ? 0u : UINT32_MAX};
      blah2::integration::TemporalEvidence serial(config), parallel(config);
      // Cross multiple bounded tiles and create invalid fractional/beam paths.
      auto frame = map(73, 257);
      std::vector<uint32_t> beams(73 * 257);
      for (uint64_t sequence = 1; sequence <= depth + 2; ++sequence) {
        for (uint32_t row = 0; row < 73; ++row)
          for (uint32_t column = 0; column < 257; ++column) {
            const auto cell = row * 257 + column;
            frame.data[row][column] = {sequence == 1 ? 1. :
              std::ldexp(1 + double((cell * 7 + sequence * 13) % 23) / 23,
                int(cell % 11) - 5), column % 2 ? -.25 : .25};
            beams[cell] = (cell + sequence) % 9;
          }
        const auto expected = serial.process(frame, 19, sequence, nullptr,
          gated ? &beams : nullptr);
        const auto actual = parallel.process(frame, 19, sequence, &budget, gated ? &beams : nullptr);
        REQUIRE(actual.availableCpis == expected.availableCpis);
        REQUIRE(actual.map->data == expected.map->data);
        REQUIRE(actual.map->noisePower == expected.map->noisePower);
        REQUIRE(actual.map->maxPower == expected.map->maxPower);
        REQUIRE(actual.selectedBank == expected.selectedBank);
        for (std::size_t index = 0; index < actual.banks.size(); ++index) {
          const auto& a = actual.banks[index]; const auto& e = expected.banks[index];
          REQUIRE(a.ready == e.ready);
          if (!a.ready) continue;
          REQUIRE(a.detectorPower == e.detectorPower);
          REQUIRE(a.map->data == e.map->data);
          REQUIRE(a.map->noisePower == e.map->noisePower);
          REQUIRE(a.map->maxPower == e.map->maxPower);
          REQUIRE(a.validCells == e.validCells);
          REQUIRE(a.window.supportSequences() == e.window.supportSequences());
          for (std::size_t cell = 0; cell < a.motion.size(); ++cell) {
            REQUIRE(a.motion[cell].delay == e.motion[cell].delay);
            REQUIRE(a.motion[cell].doppler == e.motion[cell].doppler);
          }
        }
      }
      parallel.reset(); serial.reset();
      REQUIRE(parallel.process(frame, 20, 1, &budget, gated ? &beams : nullptr).availableCpis == 1);
      REQUIRE_THROWS(parallel.process(frame, 20, 3, &budget, gated ? &beams : nullptr));
    }
  auto frame = map(73, 257);
  blah2::integration::TemporalEvidence cancelled;
  generation = 8;
  REQUIRE_THROWS(cancelled.process(frame, 1, 1, &budget));
  generation = 7;
  REQUIRE(cancelled.process(frame, 1, 1, &budget).availableCpis == 1);
  // A wide accepted map cannot acquire a new scratch-size refusal merely
  // because a worker pool is available. One row falls back to ordered work.
  auto wide = map(1, 30000);
  blah2::integration::TemporalEvidence wideSerial({2, 1, 0}), wideParallel({2, 1, 0});
  for (uint64_t sequence = 1; sequence <= 2; ++sequence) {
    const auto a = wideParallel.process(wide, 1, sequence, &budget);
    const auto e = wideSerial.process(wide, 1, sequence);
    REQUIRE(a.map->data == e.map->data);
    REQUIRE(a.map->noisePower == e.map->noisePower);
    REQUIRE(a.banks[0].validCells == e.banks[0].validCells);
  }
}

TEST_CASE("contiguous beam-gated temporal paths match the independent scalar audit",
  "[temporal-parallel][temporal-beam]")
{
  using Engine = blah2::integration::TemporalEvidence;
  constexpr uint32_t rows = 17, columns = 43;
  blah2::utility::FixedExecutor executor(3);
  const blah2::integration::EvidenceWorkBudget budget{
    std::chrono::steady_clock::time_point::max(), nullptr, &executor};
  for (const uint32_t tolerance : {0u, 1u, 4u})
    for (const bool domain : {false, true}) {
      const Engine::Config config{8, 2, 2, -.566, 8, tolerance, {domain, 3, 2}};
      Engine engine(config);
      auto frame = map(rows, columns);
      std::vector<uint32_t> beams(rows * columns);
      for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
        for (uint32_t row = 0; row < rows; ++row)
          for (uint32_t column = 0; column < columns; ++column) {
            const auto cell = row * columns + column;
            frame.data[row][column] = {sequence <= 2 ? 1. : std::ldexp(
              1 + double((cell * 7 + sequence * 13) % 23) / 23, int(cell % 11) - 5), 0};
            // Unknown labels, wraparound neighbors, and holes that disappear
            // at later ages must obey the same whole-path beam contract.
            beams[cell] = (cell + sequence * 7) % 9;
          }
        const auto result = engine.process(frame, 29, sequence, &budget, &beams,
          Engine::Input::realPower);
        for (std::size_t bankIndex = 0; bankIndex < result.banks.size(); ++bankIndex) {
          const auto& bank = result.banks[bankIndex];
          if (!bank.ready) continue;
          Map<std::complex<double>>::MetricAccumulator metrics;
          for (uint64_t cell = 0; cell < rows * columns; ++cell) {
            double best = -1;
            int delay = 0, doppler = 0;
            const bool baseline = bankIndex == 0;
            for (int dr = baseline ? 0 : -2; dr <= (baseline ? 0 : 2); ++dr)
              for (int dc = baseline ? 0 : -2; dc <= (baseline ? 0 : 2); ++dc) {
                const auto path = engine.auditPath(cell, bank.depth, dr, dc, baseline);
                if (path.valid && path.mean > best) {
                  best = path.mean; delay = dc; doppler = dr;
                }
              }
            REQUIRE(bank.detectorPower[cell] == std::max(0., best));
            REQUIRE((bank.validCells.empty() || bank.validCells[cell]) == (best >= 0));
            const auto lineage = bank.lineageAt(cell);
            REQUIRE(lineage.depth == (best >= 0 ? bank.depth : 0));
            if (best < 0) continue;
            REQUIRE(lineage.delayMotion == delay);
            REQUIRE(lineage.dopplerMotion == doppler);
            REQUIRE(lineage.supportSequences() == bank.window.supportSequences());
            const auto value = bank.map->data[cell / columns][cell % columns];
            REQUIRE(value == std::complex<double>{std::sqrt(best), 0});
            metrics.add(value);
          }
          auto expected = map(rows, columns);
          metrics.apply(expected);
          REQUIRE(bank.map->noisePower == expected.noisePower);
          REQUIRE(bank.map->maxPower == expected.maxPower);
        }
      }
    }
}

TEST_CASE("temporal binary-depth means retain scalar division at floating-point boundaries",
  "[temporal-parallel][temporal-reciprocal]")
{
  using Engine = blah2::integration::TemporalEvidence;
  constexpr uint32_t rows = 5, columns = 19;
  const double tiny = std::numeric_limits<double>::denorm_min();
  const double normal = std::numeric_limits<double>::min();
  const double large = std::ldexp(1., 1018);
  const std::array<std::array<double, 7>, 4> powers{{
    {0., -0., tiny, 2 * tiny, 3 * tiny, 5 * tiny, 7 * tiny},
    {0., normal - tiny, normal, normal + tiny, normal + 2 * tiny,
      normal - 2 * tiny, normal / 2},
    {0., std::nextafter(1., 0.), 1., std::nextafter(1., 2.),
      std::nextafter(2., 1.), 2., std::nextafter(2., 3.)},
    {0., std::nextafter(large, 0.), large, std::nextafter(large, 2 * large),
      large / 2, large / 4, large / 8}
  }};
  blah2::utility::FixedExecutor executor(3);
  const blah2::integration::EvidenceWorkBudget budget{
    std::chrono::steady_clock::time_point::max(), nullptr, &executor};
  for (const auto& samples : powers)
    for (const bool gated : {false, true})
      for (const bool parallel : {false, true}) {
        Engine engine({8, 2, 2, -.566, gated ? 8u : 0u, gated ? 1u : UINT32_MAX});
        auto frame = map(rows, columns);
        std::vector<uint32_t> beams(rows * columns);
        for (uint64_t sequence = 1; sequence <= 8; ++sequence) {
          for (uint32_t cell = 0; cell < rows * columns; ++cell) {
            frame.data[cell / columns][cell % columns] = {
              samples[(cell * 3 + sequence * 5) % samples.size()], 0};
            beams[cell] = (cell + sequence) % 9;
          }
          const auto result = engine.process(frame, 31, sequence,
            parallel ? &budget : nullptr, gated ? &beams : nullptr, Engine::Input::realPower);
          for (uint64_t cell = 0; cell < rows * columns; ++cell) {
            double selected = frame.data[cell / columns][cell % columns].real();
            uint8_t selectedBank = 0;
            for (std::size_t index = 0; index < result.banks.size(); ++index) {
              const auto& bank = result.banks[index];
              if (!bank.ready) continue;
              const bool baseline = index == 0;
              double best = -1;
              int delay = 0, doppler = 0;
              for (int dr = baseline ? 0 : -2; dr <= (baseline ? 0 : 2); ++dr)
                for (int dc = baseline ? 0 : -2; dc <= (baseline ? 0 : 2); ++dc) {
                  // auditPath retains newest-first addition followed by scalar
                  // division; it does not use the optimized row winner loop.
                  const auto path = engine.auditPath(cell, bank.depth, dr, dc, baseline);
                  if (path.valid && path.mean > best) {
                    best = path.mean; delay = dc; doppler = dr;
                  }
                }
              const double power = std::max(0., best);
              REQUIRE(bank.detectorPower[cell] == power);
              REQUIRE(std::signbit(bank.detectorPower[cell]) == std::signbit(power));
              REQUIRE(bank.map->data[cell / columns][cell % columns] ==
                std::complex<double>{std::sqrt(power), 0});
              REQUIRE((bank.validCells.empty() || bank.validCells[cell]) == (best >= 0));
              const auto lineage = bank.lineageAt(cell);
              REQUIRE(lineage.depth == (best >= 0 ? bank.depth : 0));
              if (best >= 0) {
                REQUIRE(lineage.delayMotion == delay);
                REQUIRE(lineage.dopplerMotion == doppler);
                REQUIRE(lineage.supportSequences() == bank.window.supportSequences());
              }
              if (baseline || power > selected) {
                selected = power; selectedBank = uint8_t(index + 1);
              }
            }
            REQUIRE(result.selectedBank[cell] == selectedBank);
            REQUIRE(result.map->data[cell / columns][cell % columns] ==
              std::complex<double>{std::sqrt(std::max(0., selected)), 0});
          }
        }
      }
}

TEST_CASE("production detector integration borrows its bounded executor",
  "[temporal-parallel]")
{
  blah2::utility::FixedExecutor executor(2);
  const auto motion = track_before_detect::encodeMotionBins(1, 2, true);
  blah2::detection::DetectorIntegration serial(8, motion, -.566), parallel(8, motion, -.566);
  for (uint64_t frame = 0; frame < 10; ++frame) {
    auto expected = std::make_unique<Map<std::complex<double>>>(map(17, 65));
    for (uint32_t row = 0; row < 17; ++row)
      for (uint32_t column = 0; column < 65; ++column)
        expected->data[row][column] = {double(1 + (frame + row * 7 + column * 13) % 23), 0};
    auto actual = std::make_unique<Map<std::complex<double>>>(*expected);
    const auto a = parallel.process(actual, 1, frame * 100, (frame + 1) * 100, true, nullptr, &executor);
    const auto e = serial.process(expected, 1, frame * 100, (frame + 1) * 100, true);
    REQUIRE(a.availableCpis == e.availableCpis);
    REQUIRE(a.ready == e.ready);
    REQUIRE(actual->data == expected->data);
    REQUIRE(actual->noisePower == expected->noisePower);
    REQUIRE(a.evidence->selectedBank == e.evidence->selectedBank);
  }
}

void requireSameTrials(const CfarDetector1D::Trials& actual, const CfarDetector1D::Trials& expected)
{
  REQUIRE(actual.evaluated == expected.evaluated);
  REQUIRE(actual.accepted == expected.accepted);
  REQUIRE(actual.nonfinite == expected.nonfinite);
  REQUIRE(std::memcmp(&actual.maximumCutToThreshold, &expected.maximumCutToThreshold, sizeof(double)) == 0);
  REQUIRE(actual.maximumObservations == expected.maximumObservations);
  REQUIRE(actual.observationCells == expected.observationCells);
  REQUIRE(actual.strongest.size() == expected.strongest.size());
  for (size_t index = 0; index < actual.strongest.size(); ++index) {
    const auto& a = actual.strongest[index]; const auto& e = expected.strongest[index];
    REQUIRE(a.row == e.row); REQUIRE(a.column == e.column);
    const std::array<double, 3> av{a.power, a.threshold, a.ratio}, ev{e.power, e.threshold, e.ratio};
    REQUIRE(std::memcmp(av.data(), ev.data(), sizeof(av)) == 0);
  }
}

TEST_CASE("borrowed temporal CFAR passes preserve serial bytes trials callbacks and tie order",
  "[temporal-parallel][temporal-cfar-parallel]")
{
  using namespace blah2::detection;
  constexpr uint32_t rows = 13, columns = 65;
  blah2::utility::FixedExecutor executor(3), singleWorker(1);
  std::vector<uint8_t> observationCells(rows * columns);
  for (size_t cell = 0; cell < observationCells.size(); ++cell) observationCells[cell] = cell % 3 != 0;
  std::vector<std::vector<double>> background(rows, std::vector<double>(columns, .125));
  for (uint32_t maximum : {4u, 8u}) {
    DetectorIntegration integration(maximum, 0);
    CfarDetector1D detector(.001, 1, 4, 0, .5, maximum);
    for (uint64_t sequence = 1; sequence <= maximum; ++sequence) {
      auto frame = std::make_unique<Map<std::complex<double>>>(map(rows, columns));
      for (auto& row : frame->data) for (auto& value : row) value = {1, 0};
      frame->data[3][16] = frame->data[9][48] = {32, 0};
      frame->set_metrics();
      auto metrics = integration.process(frame, 19, (sequence - 1) * 100, sequence * 100, true);
      // Exercise incomplete banks, sparse masks, nonfinite trials, reserved PFA,
      // both interpolation settings, current preference and exact cross-bank ties.
      if (sequence % 2 == 0) for (auto& bank : metrics.evidence->banks) if (bank.ready) {
        bank.validCells.assign(rows * columns, 1);
        for (size_t cell = 0; cell < bank.validCells.size(); cell += 17) bank.validCells[cell] = 0;
      }
      if (sequence == 3) {
        auto& bank = metrics.evidence->banks[0];
        bank.validCells.assign(rows * columns, 1); bank.validCells[columns + 8] = 0;
        bank.detectorPower[columns + 8] = std::numeric_limits<double>::infinity();
        metrics.evidence->currentMap->data[1][32] = {std::numeric_limits<double>::quiet_NaN(), 0};
      }
      if (sequence % 3 != 0) {
        metrics.coherent = std::make_shared<CoherentIntegrationMetrics>();
        metrics.coherent->policy = sequence % 3 == 1 ? CoherentResearchPolicy::causalContinuationV2 :
          CoherentResearchPolicy::fixedHypothesisPublicationV1;
      }
      const auto* subtract = sequence % 4 == 0 ? &background : nullptr;
      const double preference = sequence % 2 ? 0 : 7;
      Centroid centroid(2, 2, 1); Interpolate interpolate(sequence % 2 != 0, sequence % 2 != 0);
      CfarDetector1D::Trials initial;
      initial.evaluated = 11; initial.accepted = 13; initial.nonfinite = 17;
      initial.maximumCutToThreshold = 1.25;
      initial.maximumObservations = sequence % 2 ? 7 : 0;
      initial.observationCells = &observationCells;
      initial.strongest = {{99, 98, 97, 96, 95}};
      auto oracle = initial;
      const auto count = track_before_detect::detectorPassCount(maximum);
      uint64_t expectedPasses = 0;
      const std::vector<uint8_t> validCurrent;
      for (uint32_t index = 0; index < count; ++index) {
        const bool current = index + 1 == count;
        const auto* bank = current ? nullptr : &metrics.evidence->banks[index];
        if (bank && !bank->ready) continue;
        ++expectedPasses;
        auto pass = detector.forIntegration(track_before_detect::passDepth(maximum, index),
          track_before_detect::passTrials(maximum, 0, 0, index) *
            (metrics.coherent && metrics.coherent->policy == CoherentResearchPolicy::fixedHypothesisPublicationV1 ? 2 : 1));
        pass->process(current ? metrics.evidence->currentMap.get() : bank->map.get(),
          current ? validCurrent : bank->validCells, subtract, nullptr, SIZE_MAX, nullptr, &oracle,
          current ? nullptr : &bank->detectorPower);
      }
      const auto caller = std::this_thread::get_id();
      std::vector<std::pair<uint32_t, uint32_t>> callbacks;
      const auto spatial = [&](uint32_t row, uint32_t column) {
        REQUIRE(std::this_thread::get_id() == caller);
        callbacks.emplace_back(row, column); return 1u + (row + column) % 8;
      };
      auto serialTrials = initial; uint64_t serialPasses = 99;
      const auto expected = detectProducts(*frame, detector, centroid, interpolate, metrics,
        subtract, spatial, &serialTrials, preference, &serialPasses);
      requireSameTrials(serialTrials, oracle);
      REQUIRE(serialPasses == expectedPasses);
      REQUIRE(expected->get_nDetections() > 0);
      if (sequence == 5) for (const auto& lineage : expected->get_evidence()) REQUIRE(lineage.bank == 1);
      const auto serialCallbacks = callbacks;
      for (auto* workers : {&executor, &singleWorker}) {
        callbacks.clear(); auto actualTrials = initial; uint64_t actualPasses = 99;
        const auto actual = detectProducts(*frame, detector, centroid, interpolate, metrics,
          subtract, spatial, &actualTrials, preference, &actualPasses, workers);
        REQUIRE(actual->primary_sha256() == expected->primary_sha256());
        REQUIRE(actual->to_calibration_evidence_json(800) == expected->to_calibration_evidence_json(800));
        REQUIRE(callbacks == serialCallbacks);
        REQUIRE(actualPasses == serialPasses);
        requireSameTrials(actualTrials, serialTrials);
      }
      // A failed batch joins all workers and preserves first-pass refusal order.
      if (sequence == maximum) {
        metrics.evidence->banks[0].validCells = {1};
        REQUIRE_THROWS_AS(detectProducts(*frame, detector, centroid, interpolate, metrics,
          nullptr, {}, nullptr, 0, nullptr, &executor), std::logic_error);
        metrics.evidence->banks[0].validCells.clear();
        REQUIRE(detectProducts(*frame, detector, centroid, interpolate, metrics,
          nullptr, {}, nullptr, 0, nullptr, &executor)->get_nDetections() > 0);
      }
    }
  }
}

TEST_CASE("bounded temporal CFAR passes outperform the serial native grid",
  "[.performance][temporal-cfar-performance]")
{
  using namespace blah2::detection;
  // Five passes over about 3.55M cells, without temporal-history construction
  // or allocation in the timed interval. Sparse peaks keep centroid work fixed.
  constexpr uint32_t rows = 1024, columns = 3469;
  IntegrationMetrics metrics; metrics.cpis = 8; metrics.ready = true;
  metrics.evidence = std::make_shared<blah2::integration::TemporalEvidence::Result>();
  auto& evidence = *metrics.evidence; evidence.epoch = 19; evidence.sequence = 8;
  evidence.currentMap = std::make_shared<Map<std::complex<double>>>(map(rows, columns));
  for (auto& row : evidence.currentMap->data) for (auto& value : row) value = {1, 0};
  evidence.currentMap->data[rows / 3][columns / 2] = {32, 0};
  evidence.currentMap->set_metrics();
  for (uint32_t index = 0; index < evidence.banks.size(); ++index) {
    auto& bank = evidence.banks[index]; bank.ready = true;
    bank.depth = track_before_detect::passDepth(8, index);
    bank.map = std::make_unique<Map<std::complex<double>>>(*evidence.currentMap);
    bank.detectorPower.assign(uint64_t(rows) * columns, 1);
    bank.detectorPower[uint64_t(rows / 3) * columns + columns / 2] = 1024;
    bank.motion.resize(uint64_t(rows) * columns);
    bank.window = {19, 8, uint8_t(bank.depth)};
    for (uint32_t age = 0; age < bank.depth; ++age) bank.window.sequences[age] = 8 - age;
  }
  blah2::utility::FixedExecutor executor(3);
  CfarDetector1D detector(.001, 2, 16, 0, 0, 8);
  Centroid centroid(2, 2, 1); Interpolate interpolate(true, true);
  std::string reference;
  const auto run = [&](blah2::utility::FixedExecutor* workers) {
    CfarDetector1D::Trials trials; uint64_t passes = 0;
    const auto started = std::chrono::steady_clock::now();
    const auto result = detectProducts(*evidence.currentMap, detector, centroid, interpolate,
      metrics, nullptr, {}, &trials, 0, &passes, workers);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    REQUIRE(passes == 5);
    REQUIRE(trials.evaluated == uint64_t(rows) * (columns - 1) * 5);
    REQUIRE(result->get_nDetections() == 1);
    const auto hash = result->primary_sha256();
    if (reference.empty()) reference = hash;
    REQUIRE(hash == reference);
    return ms;
  };
  run(nullptr); run(&executor);
  std::array<double, 5> serial{}, parallel{};
  for (size_t iteration = 0; iteration < serial.size(); ++iteration) {
    if (iteration % 2) { parallel[iteration] = run(&executor); serial[iteration] = run(nullptr); }
    else { serial[iteration] = run(nullptr); parallel[iteration] = run(&executor); }
  }
  std::sort(serial.begin(), serial.end()); std::sort(parallel.begin(), parallel.end());
  std::cout << "temporal CFAR serial_ms=" << serial[2] << " parallel_ms=" << parallel[2] << '\n';
  // A no-op/serial executor substitution must fail this performance regression.
  REQUIRE(parallel[2] < serial[2] * .95);
}

TEST_CASE("two-CPI detector uses the integrated null at the decision threshold")
{
  constexpr double pfa = 1e-4;
  const double threshold = blah2::detection::integrated_cfar::alpha(pfa, 4, 2);
  auto frame = map(1, 5);
  frame.delay = {0, 1, 2, 3, 4}; frame.doppler = {10};
  frame.data[0] = {{1, 0}, {1, 0},
    {std::sqrt(threshold * (1 + 1e-8)), 0}, {1, 0}, {1, 0}};
  frame.set_metrics();
  blah2::integration::TemporalEvidence engine({2, 0, 0});
  engine.process(frame, 1, 1);
  auto result = engine.process(frame, 1, 2);
  CfarDetector1D single(pfa, 0, 2, 0, 0, 1);
  CfarDetector1D integrated(pfa, 0, 2, 0, 0, 2);
  REQUIRE(single.process(result.banks[0].map.get())->get_nDetections() == 0);
  REQUIRE(integrated.process(result.banks[0].map.get())->get_nDetections() == 1);
}

TEST_CASE("temporal evidence follows weak motion paths")
{
  blah2::integration::TemporalEvidence engine;
  blah2::integration::TemporalEvidence::Result result;
  for (uint64_t sequence = 10; sequence < 18; ++sequence)
  {
    auto frame = map(17, 17);
    frame.data[4 + sequence - 10][5 + sequence - 10] = {2, 0};
    result = engine.process(frame, 7, sequence);
  }
  const auto cell = uint64_t(11) * 17 + 12;
  REQUIRE(result.availableCpis == 8);
  REQUIRE(result.map->data[11][12].real() == 2);
  const auto lineage = result.banks[3].lineageAt(cell);
  REQUIRE(lineage.depth == 8);
  REQUIRE(lineage.epoch == 7);
  REQUIRE(lineage.supportSequences() ==
    std::vector<uint64_t>{17, 16, 15, 14, 13, 12, 11, 10});
  REQUIRE(lineage.delayMotion == 1);
  REQUIRE(lineage.dopplerMotion == 1);
}

TEST_CASE("coherent temporal evidence retains accumulated phase")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4;
  config.delayMotionBins = config.dopplerMotionBins = 0;
  config.cpiHopSeconds = .5;
  config.minimumCoherence = .99;
  blah2::integration::CoherentPathEvidence engine(config);
  std::array<blah2::integration::CoherentPathEvidence::Bank, 3> result;
  for (uint64_t sequence = 1; sequence <= 4; ++sequence) {
    auto frame = map(1, 1);
    frame.doppler = {0};
    frame.data[0][0] = std::polar(2.0, .61);
    result = engine.process(frame, 3, sequence);
  }
  REQUIRE(result[1].ready);
  REQUIRE(result[1].valid[0]);
  REQUIRE(std::norm(result[1].map->data[0][0]) == Catch::Approx(16).epsilon(1e-12));
  REQUIRE(std::arg(result[1].map->data[0][0]) == Catch::Approx(.61).margin(1e-12));
  REQUIRE(result[1].coherence[0] == Catch::Approx(1).margin(1e-12));
}

TEST_CASE("overlapping windows cannot repeatedly confirm one impulse")
{
  blah2::integration::TemporalEvidence engine;
  blah2::integration::ConfirmationLedger ledger;
  bool credited = false;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
  {
    auto frame = map(9, 9);
    if (sequence == 1) frame.data[4][4] = {8, 0};
    const auto result = engine.process(frame, 1, sequence);
    const double power = std::norm(result.map->data[4][4]);
    // Only scores still carrying the impulse are confirmation candidates.
    if (power > 1)
    {
      credited = ledger.credit("one", result.lineageAt(4 * 9 + 4));
      if (sequence > 1) REQUIRE_FALSE(credited);
    }
  }
}

TEST_CASE("confirmation ledger rejects replayed and malformed lineage")
{
  REQUIRE_THROWS(blah2::integration::ConfirmationLedger(10, 1));
  blah2::integration::ConfirmationLedger ledger;
  blah2::integration::EvidenceLineage first;
  first.epoch = 1; first.newestSequence = 10; first.depth = 2;
  first.sequences[0] = 10; first.sequences[1] = 9;
  REQUIRE(ledger.credit("track", first));
  auto later = first;
  later.newestSequence = 300;
  later.sequences[0] = 300; later.sequences[1] = 299;
  REQUIRE(ledger.credit("track", later));
  REQUIRE_FALSE(ledger.credit("track", first));
  auto nextEpoch = first;
  nextEpoch.epoch = 2;
  REQUIRE(ledger.credit("track", nextEpoch));
  REQUIRE_FALSE(ledger.credit("track", first));
  auto malformed = nextEpoch;
  malformed.newestSequence = 20;
  malformed.sequences[0] = 19;
  REQUIRE_FALSE(ledger.credit("other", malformed));
  malformed.sequences[0] = 20;
  malformed.sequences[1] = 17;
  REQUIRE_FALSE(ledger.credit("other", malformed));
}

TEST_CASE("confirmation ledger rejects overlapping raw sample lineage")
{
  blah2::integration::ConfirmationLedger ledger;
  blah2::integration::EvidenceLineage first;
  first.epoch = 1; first.newestSequence = 2; first.depth = 2;
  first.sequences[0] = 2; first.sequences[1] = 1;
  first.firstSamples[0] = 80; first.endSamples[0] = 160;
  first.firstSamples[1] = 0; first.endSamples[1] = 80;
  REQUIRE(ledger.credit("track", first));
  auto overlapping = first;
  overlapping.newestSequence = 4; overlapping.sequences[0] = 4; overlapping.sequences[1] = 3;
  overlapping.firstSamples[0] = 200; overlapping.endSamples[0] = 280;
  overlapping.firstSamples[1] = 140; overlapping.endSamples[1] = 220;
  REQUIRE_FALSE(ledger.credit("track", overlapping));
  overlapping.firstSamples[1] = 160; overlapping.endSamples[1] = 200;
  REQUIRE(ledger.credit("track", overlapping));
}

TEST_CASE("temporal evidence matches mature GPU bank selection")
{
  blah2::integration::TemporalEvidence engine;
  blah2::integration::TemporalEvidence::Result result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
  {
    auto frame = map(1, 1);
    frame.data[0][0] = {sequence == 8 ? 3.0 : 1.0, 0};
    result = engine.process(frame, 4, sequence);
  }
  REQUIRE(std::norm(result.map->data[0][0]) == Catch::Approx(5));
  REQUIRE(std::norm(result.banks[0].map->data[0][0]) == Catch::Approx(5));
  REQUIRE(std::norm(result.banks[1].map->data[0][0]) == Catch::Approx(5));
  REQUIRE(std::norm(result.banks[2].map->data[0][0]) == Catch::Approx(3));
  REQUIRE(std::norm(result.banks[3].map->data[0][0]) == Catch::Approx(2));
}

TEST_CASE("temporal evidence matches the unconditioned GPU reference contract")
{
  constexpr uint32_t rows = 5, columns = 6;
  const auto checkMetrics = [](auto& output, const std::vector<uint8_t>& valid) {
    double noise = 0, peak = -std::numeric_limits<double>::infinity();
    uint64_t count = 0, cell = 0;
    for (const auto& row : output.data)
      for (const auto value : row) {
        const bool measured = valid.empty() || valid[cell]; ++cell;
        if (!measured) continue;
        const double level = 10 * std::log10(std::max(1e-30, std::abs(value)));
        noise += level; peak = std::max(peak, level); ++count;
      }
    REQUIRE(output.noisePower == (count ? noise / count : 0));
    REQUIRE(output.maxPower == (count ? peak - noise / count : 0));
  };
  for (const auto config : {blah2::integration::TemporalEvidence::Config{8, 0, 0},
       blah2::integration::TemporalEvidence::Config{8, 2, 4},
       blah2::integration::TemporalEvidence::Config{8, 1, 2, -.4}}) {
  blah2::integration::TemporalEvidence engine(config);
  std::vector<std::vector<double>> history;
  const auto reference = [&](uint32_t row, uint32_t column, uint32_t depth) {
    double best = -1; int bestDelay = 0, bestDoppler = 0;
    for (int dr = -int(config.dopplerMotionBins); dr <= int(config.dopplerMotionBins); ++dr)
      for (int dc = -int(config.delayMotionBins); dc <= int(config.delayMotionBins); ++dc)
      {
        double sum = 0; bool valid = true;
        for (uint32_t age = 0; age < depth; ++age)
        {
          const int rr = int(row) - dr * int(age);
          if (rr < 0 || rr >= int(rows)) { valid = false; break; }
          const int cc = track_before_detect::delayPathColumn(int(column), dc, age,
            config.delayDriftPerHz, double(row) - double(rows) / 2,
            double(rr) - double(rows) / 2);
          if (rr < 0 || cc < 0 || rr >= int(rows) || cc >= int(columns))
          { valid = false; break; }
          sum += history[history.size() - 1 - age][uint64_t(rr) * columns + cc];
        }
        const double mean = valid ? sum / depth : -1;
        if (mean > best) { best = mean; bestDelay = dc; bestDoppler = dr; }
      }
    return std::tuple{best, bestDelay, bestDoppler};
  };
  for (uint64_t sequence = 1; sequence <= 16; ++sequence)
  {
    auto frame = map(rows, columns);
    history.emplace_back(uint64_t(rows) * columns);
    for (uint32_t row = 0; row < rows; ++row)
      for (uint32_t column = 0; column < columns; ++column)
      {
        const double amplitude = std::ldexp(1 + double(
          (sequence * 17 + row * 7 + column * 3) % 101) / 101,
          int((sequence * 13 + row * 5 + column) % 25) - 12);
        frame.data[row][column] = {amplitude, amplitude / 3};
        history.back()[uint64_t(row) * columns + column] =
          std::norm(frame.data[row][column]);
      }
    const auto result = engine.process(frame, 11, sequence);
    REQUIRE(result.banks[0].ready == (sequence >= 2));
    REQUIRE(result.banks[1].ready == (sequence >= 2));
    REQUIRE(result.banks[2].ready == (sequence >= 4));
    REQUIRE(result.banks[3].ready == (sequence >= 8));
    if (result.banks[0].ready) checkMetrics(*result.banks[0].map, {});
    for (std::size_t bank = 1; bank < result.banks.size(); ++bank)
    {
      const auto& output = result.banks[bank];
      if (!output.ready) continue;
      for (uint32_t row = 0; row < rows; ++row)
        for (uint32_t column = 0; column < columns; ++column)
        {
          const auto [power, delay, doppler] = reference(row, column, output.depth);
          const uint64_t cell = uint64_t(row) * columns + column;
          REQUIRE(output.map->data[row][column] ==
            std::complex<double>{std::sqrt(std::max(0.0, power)), 0});
          const auto lineage = output.lineageAt(cell);
          if (power < 0) {
            REQUIRE(lineage.depth == 0);
            REQUIRE(output.validCells[cell] == 0);
            continue;
          }
          REQUIRE(lineage.delayMotion == delay);
          REQUIRE(lineage.dopplerMotion == doppler);
          REQUIRE(lineage.newestSequence == sequence);
        }
      checkMetrics(*output.map, output.validCells);
    }
    for (uint32_t row = 0; row < rows; ++row)
      for (uint32_t column = 0; column < columns; ++column) {
        const uint64_t cell = uint64_t(row) * columns + column;
        double selected = history.back()[cell]; uint8_t selectedBank = 0;
        if (result.banks[0].ready) {
          selected = .5 * (history.back()[cell] + history[history.size() - 2][cell]);
          selectedBank = 1;
        }
        for (std::size_t bank = 1; bank < result.banks.size(); ++bank)
          if (result.banks[bank].ready) {
            const auto [power, delay, doppler] = reference(row, column,
              result.banks[bank].depth);
            (void)delay; (void)doppler;
            if (power > selected) { selected = power; selectedBank = bank + 1; }
          }
        REQUIRE(result.selectedBank[cell] == selectedBank);
        REQUIRE(result.map->data[row][column] ==
          std::complex<double>{std::sqrt(std::max(0.0, selected)), 0});
      }
    checkMetrics(*result.map, {});
  }
  }
}

TEST_CASE("row-local temporal offsets preserve exact scalar powers and lineage")
{
  constexpr uint32_t rows = 9, columns = 43;
  const std::vector<double> axes{-600, -450, -300, -150, 0, 150, 300, 450, 600};
  // Three live-carrier geometries plus a half-bin rounding boundary. The
  // scalar oracle still calculates coordinates independently for every cell.
  for (const auto maximum : {4u, 8u})
    for (const double drift : {-3072000. / 539000000., -3072000. / 551000000.,
         -3072000. / 557000000., -.01}) {
      blah2::integration::TemporalEvidence engine({maximum, 1, 2, drift});
      for (uint64_t epoch : {11u, 12u}) {
        engine.reset();
        std::vector<std::vector<double>> history;
        for (uint64_t sequence = 1; sequence <= 10; ++sequence) {
          auto frame = map(rows, columns);
          frame.doppler.assign(axes.begin(), axes.end());
          history.insert(history.begin(), std::vector<double>(rows * columns));
          for (uint32_t row = 0; row < rows; ++row)
            for (uint32_t column = 0; column < columns; ++column) {
              const double amplitude = std::ldexp(1 + double(
                (sequence * 17 + row * 7 + column * 3) % 101) / 101,
                int((sequence * 13 + row * 5 + column) % 25) - 12);
              frame.data[row][column] = {amplitude, amplitude / 3};
              history[0][row * columns + column] = std::norm(frame.data[row][column]);
            }
          const auto result = engine.process(frame, epoch, sequence);
          for (const auto& bank : result.banks) {
            if (!bank.ready || bank.name == "baseline2") continue;
            for (uint32_t row = 0; row < rows; ++row)
              for (uint32_t column = 0; column < columns; ++column) {
                double best = -1; int bestDelay = 0, bestDoppler = 0;
                for (int dr = -2; dr <= 2; ++dr)
                  for (int dc = -1; dc <= 1; ++dc) {
                    const double power = track_before_detect::pathMean(history,
                      columns, axes, row, column, bank.depth, dr, dc, drift);
                    if (power > best) { best = power; bestDelay = dc; bestDoppler = dr; }
                  }
                const uint64_t cell = row * columns + column;
                REQUIRE(bank.detectorPower[cell] == std::max(0., best));
                const auto lineage = bank.lineageAt(cell);
                REQUIRE(lineage.depth == (best < 0 ? 0 : bank.depth));
                if (best < 0) continue;
                REQUIRE(lineage.epoch == epoch);
                REQUIRE(lineage.newestSequence == sequence);
                REQUIRE(lineage.delayMotion == bestDelay);
                REQUIRE(lineage.dopplerMotion == bestDoppler);
              }
          }
        }
      }
    }
}

TEST_CASE("temporal motion validity excludes partial and empty rows from CFAR",
  "[temporal-validity]")
{
  constexpr uint32_t columns = 411;
  Map<std::complex<double>> frame(5, columns);
  frame.delay.resize(columns);
  std::iota(frame.delay.begin(), frame.delay.end(), 0);
  frame.doppler = {-620, -600, 0, 600, 620};
  blah2::integration::TemporalEvidence engine({8, 2, 0, -.1});
  blah2::integration::TemporalEvidence::Result result;
  for (uint64_t sequence = 1; sequence <= 8; ++sequence)
    result = engine.process(frame, 31, sequence);
  // A 60-bin/CPI drift leaves five complete paths at one edge. At 62
  // bins/CPI the entire depth-eight row is unavailable, in either direction.
  const std::array<uint32_t, 5> validCounts{0, 5, columns, 5, 0};
  const auto& mature = result.banks[3];
  REQUIRE(mature.validCells.size() == 5 * columns);
  for (uint32_t row = 0; row < 5; ++row) {
    uint32_t count = 0;
    for (uint32_t column = 0; column < columns; ++column) {
      const uint64_t cell = uint64_t(row) * columns + column;
      const bool valid = mature.validCells[cell] != 0;
      count += valid;
      REQUIRE(std::norm(mature.map->data[row][column]) == (valid ? 1 : 0));
      const auto lineage = mature.lineageAt(cell);
      REQUIRE(lineage.depth == (valid ? 8 : 0));
      REQUIRE(lineage.supportSequences().size() == (valid ? 8 : 0));
    }
    REQUIRE(count == validCounts[row]);
  }
  for (auto& bank : result.banks) {
    REQUIRE(bank.ready);
    REQUIRE(bank.map->noisePower == 0);
    REQUIRE(bank.map->maxPower == 0);
    CfarDetector1D detector(1e-6 / 30, 2, 32, 0, 0, bank.depth);
    REQUIRE(detector.process(bank.map.get(), bank.validCells)->get_nDetections() == 0);
  }

  std::optional<blah2::detection::IntegrationMetrics> integration(std::in_place);
  integration->ready = true;
  integration->cpis = 8;
  integration->delayMotionBins = 2;
  integration->evidence = std::make_shared<blah2::integration::TemporalEvidence::Result>(
    std::move(result));
  integration->evidence->currentMap = std::make_unique<Map<std::complex<double>>>(frame);
  CfarDetector1D detector(1e-6, 2, 32, 0, 0);
  Centroid centroid(1, 1, 1);
  Interpolate interpolate(true, true);
  REQUIRE(blah2::detection::detectProducts(*integration->evidence->map,
    detector, centroid, interpolate, integration)->get_nDetections() == 0);
}

TEST_CASE("masked CFAR recalibrates the valid training count and retains targets",
  "[temporal-validity]")
{
  Map<std::complex<double>> frame(1, 7);
  frame.delay = {0, 1, 2, 3, 4, 5, 6}; frame.doppler = {10};
  const std::vector<uint8_t> valid{0, 0, 1, 1, 1, 1, 1};
  const std::vector<std::vector<double>> background(1, std::vector<double>(7, 0));
  for (const uint32_t depth : {1u, 2u, 4u, 8u}) {
    constexpr double pfa = 1e-5;
    const double alpha = depth == 1 ? 3 * (std::pow(pfa, -1.0 / 3) - 1) :
      blah2::detection::integrated_cfar::alpha(pfa, 3, depth);
    CfarDetector1D detector(pfa, 0, 2, 0, 0, depth);
    for (const bool above : {false, true}) {
      // Invalid cells include very large placeholders: neither CUT nor
      // training may use them. The target has exactly three valid neighbours.
      frame.data[0] = {{1e10, 0}, {1e10, 0}, {1, 0},
        {std::sqrt(alpha * (above ? 1 + 1e-8 : 1 - 1e-8)), 0},
        {1, 0}, {1, 0}, {1, 0}};
      frame.set_metrics(valid);
      for (const bool subtractBackground : {false, true}) {
        const auto detections = detector.process(&frame, valid,
          subtractBackground ? &background : nullptr);
        REQUIRE(detections->get_nDetections() == (above ? 1 : 0));
        if (above) REQUIRE(detections->get_delay().front() == 3);
      }
    }
    std::vector<uint8_t> unavailable(7, 0);
    frame.set_metrics(unavailable);
    REQUIRE(frame.noisePower == 0);
    REQUIRE(frame.maxPower == 0);
    REQUIRE(detector.process(&frame, unavailable)->get_nDetections() == 0);
    unavailable[3] = 1;
    REQUIRE(detector.process(&frame, unavailable)->get_nDetections() == 0);
    REQUIRE_THROWS_AS(detector.process(&frame, std::vector<uint8_t>(6, 1)),
      std::invalid_argument);
    REQUIRE_THROWS_AS(frame.set_metrics(std::vector<uint8_t>(6, 1)),
      std::invalid_argument);
  }
}

TEST_CASE("fully valid temporal banks preserve metrics and detector results exactly",
  "[temporal-validity]")
{
  Map<std::complex<double>> frame(3, 41);
  frame.delay.resize(41); std::iota(frame.delay.begin(), frame.delay.end(), 0);
  frame.doppler = {-2, 0, 2};
  for (uint32_t row = 0; row < 3; ++row) {
    for (uint32_t column = 0; column < 41; ++column)
      frame.data[row][column] = {double(1 + (row + column) % 3), 0};
    frame.data[row][20] = {100, 0};
  }
  frame.set_metrics();
  const std::vector<uint8_t> allValid(3 * 41, 1);
  auto maskedMetrics = frame;
  maskedMetrics.set_metrics(allValid);
  REQUIRE(maskedMetrics.noisePower == frame.noisePower);
  REQUIRE(maskedMetrics.maxPower == frame.maxPower);
  for (const double drift : {0., -.001}) {
    // The fractional displacement rounds to zero at every history age.
    blah2::integration::TemporalEvidence engine({8, 0, 0, drift});
    blah2::integration::TemporalEvidence::Result result;
    for (uint64_t sequence = 1; sequence <= 8; ++sequence)
      result = engine.process(frame, 8, sequence);
    for (auto& bank : result.banks) {
      REQUIRE(bank.validCells.empty());
      REQUIRE(bank.map->data == frame.data);
      REQUIRE(bank.map->noisePower == frame.noisePower);
      REQUIRE(bank.map->maxPower == frame.maxPower);
      CfarDetector1D detector(1e-5, 1, 4, 0, 0, bank.depth);
      const auto original = detector.process(&frame);
      REQUIRE(original->get_nDetections() > 0);
      for (const auto* mask : std::array<const std::vector<uint8_t>*, 2>{
          &bank.validCells, &allValid}) {
        const auto actual = detector.process(bank.map.get(), *mask);
        REQUIRE(actual->get_delay() == original->get_delay());
        REQUIRE(actual->get_doppler() == original->get_doppler());
        REQUIRE(actual->get_snr() == original->get_snr());
      }
    }
  }
}

TEST_CASE("real-valued map magnitude fast path preserves exact metrics")
{
  Map<std::complex<double>> frame(5, 257);
  for (uint32_t row = 0; row < 5; ++row)
    for (uint32_t column = 0; column < 257; ++column) {
      const double value = std::ldexp(1 + double(column) / 257,
        int((column * 23 + row * 7) % 2051) - 1050);
      frame.data[row][column] = {column % 2 ? -value : value,
        row % 2 ? -0.0 : 0.0};
    }
  frame.data[0][0] = {std::numeric_limits<double>::max(), 0};
  frame.data[0][1] = {0, -0.0};
  frame.data[0][2] = {3, 4}; // General complex magnitude remains unchanged.
  for (const bool masked : {false, true}) {
    std::vector<uint8_t> valid(masked ? 5 * 257 : 0, 1);
    if (masked) valid[17] = valid[258] = 0;
    double noise = 0, peak = -std::numeric_limits<double>::infinity();
    uint64_t count = 0;
    for (uint32_t row = 0; row < 5; ++row)
      for (uint32_t column = 0; column < 257; ++column) {
        if (masked && !valid[row * 257 + column]) continue;
        const double level = 10 * std::log10(std::max(1e-30,
          std::abs(frame.data[row][column])));
        noise += level; peak = std::max(peak, level); ++count;
      }
    frame.set_metrics(valid);
    REQUIRE(frame.noisePower == noise / count);
    REQUIRE(frame.maxPower == peak - noise / count);
  }
  frame.data[0][0] = {std::numeric_limits<double>::infinity(), 0};
  REQUIRE_THROWS(frame.set_metrics());
  frame.data[0][0] = {std::numeric_limits<double>::quiet_NaN(), -0.0};
  REQUIRE_THROWS(frame.set_metrics());
}

TEST_CASE("stationary temporal path retains finite coordinate validation")
{
  auto frame = map(1, 1);
  frame.doppler[0] = std::numeric_limits<double>::infinity();
  blah2::integration::TemporalEvidence engine({8, 0, 0});
  REQUIRE_NOTHROW(engine.process(frame, 19, 1));
  REQUIRE_THROWS(engine.process(frame, 19, 2));
}

TEST_CASE("temporal evidence rejects gaps and changed axes")
{
  blah2::integration::TemporalEvidence engine;
  auto first = map(3, 3);
  engine.process(first, 9, 10);
  auto gap = map(3, 3);
  REQUIRE_THROWS(engine.process(gap, 9, 12));
  auto changed = map(3, 3);
  changed.delay = {0, 2};
  REQUIRE_THROWS(engine.process(changed, 9, 11));
  engine.reset();
  REQUIRE_NOTHROW(engine.process(changed, 10, 1));
}

TEST_CASE("post-clutter bootstrap normalizes unequal channel scales")
{
  auto first = map(3, 31), second = map(3, 31);
  for (uint32_t column = 0; column < 31; ++column)
  {
    first.data[1][column] = {1, 0};
    second.data[1][column] = {10, 0};
  }
  first.data[1][15] = {3, 0};
  second.data[1][15] = {30, 0};
  std::vector<Map<std::complex<double>>*> channels{&first, &second};
  blah2::detection::PostClutterBootstrap bootstrap;
  const auto result = bootstrap.process(channels);
  REQUIRE(result.trainedCells == 31);
  REQUIRE(result.fallbackCells == 0);
  REQUIRE(result.invalidCells == 62);
  REQUIRE(std::norm(result.map->data[1][15]) >
    5 * std::norm(result.map->data[1][14]));

  auto shrinkageConfig = blah2::detection::PostClutterBootstrap::Config{};
  shrinkageConfig.covariance =
    blah2::detection::PostClutterBootstrap::Covariance::shrinkage;
  const blah2::detection::PostClutterBootstrap shrinkage(shrinkageConfig);
  const auto shrunk = shrinkage.process(channels);
  REQUIRE(shrunk.covariance == "shrinkage");
  REQUIRE(shrunk.trainedCells == 31);
  REQUIRE(std::norm(shrunk.map->data[1][15]) >
    5 * std::norm(shrunk.map->data[1][14]));

  for (uint32_t column = 0; column < 31; ++column)
  {
    first.data[1][column] *= 1e-8;
    second.data[1][column] *= 1e-8;
  }
  const auto scaled = bootstrap.process(channels);
  REQUIRE(scaled.statisticFamily[31 + 15] == 1);
  REQUIRE(std::norm(scaled.map->data[1][15]) ==
    Catch::Approx(std::norm(result.map->data[1][15])).epsilon(1e-10));
}

TEST_CASE("post-clutter bootstrap falls back when no training exists")
{
  auto only = map(1, 1);
  only.data[0][0] = {2, 0};
  std::vector<Map<std::complex<double>>*> channels{&only};
  blah2::detection::PostClutterBootstrap bootstrap;
  const auto result = bootstrap.process(channels);
  REQUIRE(result.invalidCells == 1);
  REQUIRE(result.statisticFamily[0] == 0);
  REQUIRE(std::norm(result.map->data[0][0]) == 0);
}

TEST_CASE("empirical null calibration preserves statistic strata and resolution")
{
  blah2::detection::EmpiricalNullCalibrator calibration(100, 4);
  for (double score : {1., 2., 3., 4.}) calibration.add("diagonal/beam12/depth2", score);
  for (double score : {10., 20., 30., 40.}) calibration.add("shrinkage/beam12/depth2", score);
  calibration.freeze();
  REQUIRE(calibration.upperTailP("diagonal/beam12/depth2", 4.5) == Catch::Approx(.2));
  REQUIRE(calibration.upperTailP("diagonal/beam12/depth2", 3) == Catch::Approx(.6));
  REQUIRE(calibration.upperTailP("shrinkage/beam12/depth2", 3) == Catch::Approx(1));
  REQUIRE(calibration.minimumResolvableP("diagonal/beam12/depth2") == Catch::Approx(.2));
  REQUIRE_THROWS(calibration.add("diagonal/beam12/depth2", 5));
  REQUIRE_THROWS(calibration.upperTailP("unseen", 1));
}

TEST_CASE("coherent temporal evidence recovers phase-stable energy only")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4; config.delayMotionBins = 0; config.dopplerMotionBins = 0;
  config.cpiHopSeconds = .1; config.minimumCoherence = .8;
  blah2::integration::CoherentPathEvidence engine(config);
  std::array<blah2::integration::CoherentPathEvidence::Bank, 3> result;
  constexpr double pi = 3.14159265358979323846;
  for (uint64_t sequence = 1; sequence <= 4; ++sequence)
  {
    auto frame = map(3, 1); frame.doppler = {-5, 5};
    frame.data[2][0] = std::polar(1.0, 2 * pi * 5 * .1 * double(sequence));
    result = engine.process(frame, 2, sequence);
  }
  REQUIRE(result[1].ready);
  const auto cell = uint64_t(2);
  REQUIRE(result[1].valid[cell] == 1);
  REQUIRE(result[1].coherence[cell] == Catch::Approx(1).epsilon(1e-12));
  REQUIRE(std::norm(result[1].map->data[2][0]) == Catch::Approx(4).epsilon(1e-12));
  REQUIRE(result[1].lineageAt(cell).supportSequences() ==
    std::vector<uint64_t>{4, 3, 2, 1});

  engine.reset();
  const std::array<double, 4> phases{0, 0, 0, pi};
  for (uint64_t sequence = 1; sequence <= 4; ++sequence)
  {
    auto frame = map(1, 1); frame.doppler = {0, 0};
    frame.data[0][0] = std::polar(1.0, phases[sequence - 1]);
    result = engine.process(frame, 3, sequence);
  }
  REQUIRE(result[1].valid[0] == 0);
  REQUIRE(std::norm(result[1].map->data[0][0]) == 0);
}

TEST_CASE("coherent selected-beam paths require one known spatial identity")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 2; config.delayMotionBins = config.dopplerMotionBins = 0;
  config.beamCount = 4;
  blah2::integration::CoherentPathEvidence engine(config);
  auto frame = map(1, 1); frame.doppler = {0}; frame.data[0][0] = {1, 0};
  REQUIRE_THROWS_AS(engine.process(frame, 7, 1, 0, 80), std::invalid_argument);
  std::vector<uint32_t> beams{5};
  REQUIRE_THROWS_AS(engine.process(frame, 7, 1, 0, 80, &beams), std::invalid_argument);
  beams[0] = 1; engine.process(frame, 7, 1, 0, 80, &beams);
  beams[0] = 2;
  auto changed = engine.process(frame, 7, 2, 8, 80, &beams);
  REQUIRE(changed[0].ready); REQUIRE_FALSE(changed[0].valid[0]);
  auto stable = engine.process(frame, 7, 3, 16, 80, &beams);
  REQUIRE(stable[0].valid[0]);
  REQUIRE(std::norm(stable[0].map->data[0][0]) == Catch::Approx(2));
  beams[0] = 0;
  REQUIRE_FALSE(engine.process(frame, 7, 4, 24, 80, &beams)[0].valid[0]);
}

TEST_CASE("coherent phase preservation avoids intermediate overflow and rejects malformed inputs")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 2; config.delayMotionBins = config.dopplerMotionBins = 0;
  blah2::integration::CoherentPathEvidence engine(config);
  auto frame = map(1, 1); frame.doppler = {0}; frame.data[0][0] = {1e308, 0};
  engine.process(frame, 1, 1, 0, 80);
  const auto result = engine.process(frame, 1, 2, 8, 80);
  REQUIRE(result[0].valid[0]);
  REQUIRE(result[0].map->data[0][0].real() == Catch::Approx(std::sqrt(2.0) * 1e308));
  REQUIRE(result[0].map->data[0][0].imag() == 0);
  REQUIRE_THROWS_AS(engine.process(frame, 1, 2, 8, 80), std::invalid_argument);
  engine.reset();
  frame.data[0].clear();
  REQUIRE_THROWS_AS(engine.process(frame, 1, 1, 0, 80), std::invalid_argument);
  frame.data[0] = {{1, 0}};
  frame.doppler[0] = std::numeric_limits<double>::infinity();
  REQUIRE_THROWS_AS(engine.process(frame, 1, 1, 0, 80), std::invalid_argument);
}

TEST_CASE("temporal replay power admission avoids an amplitude round trip")
{
  using Engine = blah2::integration::TemporalEvidence;
  auto frame = map(1, 1); frame.doppler = {0};
  Engine engine({2, 0, 0});
  const double exact = std::nextafter(1.0, 2.0);
  REQUIRE(std::norm(std::complex<double>{std::sqrt(exact), 0}) != exact);
  frame.data[0][0] = {exact, 0};
  engine.process(frame, 0, 1, nullptr, nullptr, Engine::Input::realPower);
  const auto result = engine.process(frame, 0, 2, nullptr, nullptr, Engine::Input::realPower);
  REQUIRE(result.banks[0].detectorPower[0] == exact);
  REQUIRE(result.banks[1].detectorPower[0] == exact);
  for (const auto bad : {std::complex<double>{-1, 0}, {1, 1},
      {std::numeric_limits<double>::infinity(), 0}}) {
    frame.data[0][0] = bad;
    REQUIRE_THROWS_AS(engine.process(frame, 0, 3, nullptr, nullptr, Engine::Input::realPower),
      std::invalid_argument);
  }
  frame.data[0][0] = 2;
  REQUIRE_NOTHROW(engine.process(frame, 0, 3, nullptr, nullptr, Engine::Input::realPower));
}

TEST_CASE("coherent temporal evidence locks its hop to capture lineage")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4; config.delayMotionBins = 0;
  config.dopplerMotionBins = 0; config.cpiHopSeconds = 0;
  config.minimumCoherence = .8;
  blah2::integration::CoherentPathEvidence engine(config);
  constexpr double pi = 3.14159265358979323846;
  std::array<blah2::integration::CoherentPathEvidence::Bank, 3> result;
  for (uint64_t sequence = 1; sequence <= 4; ++sequence)
  {
    auto frame = map(1, 1); frame.doppler = {5, 5};
    const double time = .05 * double(sequence - 1);
    frame.data[0][0] = std::polar(1.0, 2 * pi * 5 * time);
    result = engine.process(frame, 8, sequence, (sequence - 1) * 1000, 20000);
  }
  REQUIRE(result[1].ready);
  REQUIRE(result[1].valid[0] == 1);
  REQUIRE(std::norm(result[1].map->data[0][0]) ==
    Catch::Approx(4).epsilon(1e-12));
  auto gap = map(1, 1); gap.doppler = {5, 5};
  REQUIRE_THROWS(engine.process(gap, 8, 5, 5000, 20000));
}

TEST_CASE("coherent temporal evidence does not lock timing from rejected input")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4; config.delayMotionBins = 0;
  config.dopplerMotionBins = 0;
  blah2::integration::CoherentPathEvidence engine(config);
  auto frame = map(1, 1); frame.doppler = {0}; frame.data[0][0] = {1, 0};
  engine.process(frame, 8, 1, 0, 20000);
  frame.data[0][0] = {std::numeric_limits<double>::quiet_NaN(), 0};
  REQUIRE_THROWS_AS(engine.process(frame, 8, 2, 1000, 20000), std::invalid_argument);
  frame.data[0][0] = {1, 0};
  // The first accepted hop is 500 samples; the invalid frame cannot fix 1000.
  REQUIRE_NOTHROW(engine.process(frame, 8, 2, 500, 20000));
  REQUIRE_NOTHROW(engine.process(frame, 8, 3, 1000, 20000));
  REQUIRE_THROWS_AS(engine.process(frame, 8, 4, 2000, 20000), std::invalid_argument);
}

TEST_CASE("coherent temporal evidence integrates a linear Doppler trajectory")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4; config.delayMotionBins = 0;
  config.dopplerMotionBins = 1; config.minimumCoherence = .99;
  blah2::integration::CoherentPathEvidence engine(config);
  constexpr double pi = 3.14159265358979323846;
  std::array<blah2::integration::CoherentPathEvidence::Bank, 3> result;
  for (uint64_t sequence = 1; sequence <= 4; ++sequence)
  {
    auto frame = map(4, 1); frame.doppler = {0, 1, 2, 3};
    const double time = .1 * double(sequence - 1);
    frame.data[sequence - 1][0] = std::polar(1.0, pi * 10 * time * time);
    result = engine.process(frame, 8, sequence, 2000 * (sequence - 1), 20000);
  }
  REQUIRE(result[1].valid[3] == 1);
  REQUIRE(result[1].coherence[3] == Catch::Approx(1).epsilon(1e-12));
  REQUIRE(std::norm(result[1].map->data[3][0]) == Catch::Approx(4).epsilon(1e-12));
  REQUIRE(result[1].lineageAt(3).dopplerMotion == 1);
}

TEST_CASE("coherent temporal evidence integrates every nonuniform Doppler segment")
{
  blah2::integration::CoherentPathEvidence::Config config;
  config.maximumCpis = 4; config.delayMotionBins = 0;
  config.dopplerMotionBins = 1; config.minimumCoherence = .99;
  blah2::integration::CoherentPathEvidence engine(config);
  constexpr double pi = 3.14159265358979323846;
  // Frequencies 0,1,4,9 Hz at 0,.1,.2,.3 s have piecewise-linear integrated
  // phase cycles 0,.05,.30,.95. A single endpoint trapezoid is incorrect.
  const std::array<double, 4> phaseCycles{0, .05, .30, .95};
  std::array<blah2::integration::CoherentPathEvidence::Bank, 3> result;
  for (uint64_t sequence = 1; sequence <= 4; ++sequence)
  {
    auto frame = map(4, 1); frame.doppler = {0, 1, 4, 9};
    frame.data[sequence - 1][0] = std::polar(1.0, 2 * pi * phaseCycles[sequence - 1]);
    result = engine.process(frame, 8, sequence, 2000 * (sequence - 1), 20000);
  }
  REQUIRE(result[1].valid[3] == 1);
  REQUIRE(result[1].coherence[3] == Catch::Approx(1).epsilon(1e-12));
  REQUIRE(std::norm(result[1].map->data[3][0]) == Catch::Approx(4).epsilon(1e-12));
}

TEST_CASE("empirical null calibration cannot resolve unsupported or unfrozen tails")
{
  using blah2::detection::EmpiricalNullCalibrator;
  REQUIRE_THROWS_AS(EmpiricalNullCalibrator(3, 4), std::invalid_argument);
  EmpiricalNullCalibrator calibration(4, 4);
  REQUIRE_THROWS_AS(calibration.freeze(), std::logic_error);
  REQUIRE_THROWS_AS(calibration.add("x", std::numeric_limits<double>::quiet_NaN()),
    std::invalid_argument);
  for (double score : {1., 2., 2.}) calibration.add("x", score);
  REQUIRE_THROWS_AS(calibration.freeze(), std::logic_error);
  REQUIRE_FALSE(calibration.frozen());
  REQUIRE_THROWS_AS(calibration.upperTailP("x", 100), std::logic_error);
  calibration.add("x", 2.);
  REQUIRE_THROWS_AS(calibration.add("x", 3.), std::length_error);
  calibration.freeze();
  REQUIRE(calibration.upperTailP("x", 2) == Catch::Approx(.8));
  REQUIRE(calibration.upperTailP("x", 1e100) == Catch::Approx(.2));
}

TEST_CASE("normalized innovation gate controls probability and gate volume")
{
  blah2::tracker::NormalizedInnovationGate gate({9.21, 100, 1e-9});
  const auto accepted = gate.evaluate({1, 1}, {1, 0, 0, 1}, {1, 0, 0, 1});
  REQUIRE(accepted.valid); REQUIRE(accepted.accepted); REQUIRE(accepted.nis == Catch::Approx(1));
  const auto distant = gate.evaluate({10, 10}, {1, 0, 0, 1}, {1, 0, 0, 1});
  REQUIRE(distant.valid); REQUIRE_FALSE(distant.accepted);
  const auto diffuse = gate.evaluate({0, 0}, {100, 0, 0, 100}, {1, 0, 0, 1});
  REQUIRE(diffuse.valid); REQUIRE_FALSE(diffuse.accepted);
  REQUIRE(diffuse.area > 100);
  const auto singular = gate.evaluate({0, 0}, {1, 2, 2, 1}, {0, 0, 0, 0});
  REQUIRE_FALSE(singular.valid); REQUIRE_FALSE(singular.accepted);
}

TEST_CASE("temporal evidence host optimization preserves bitwise-identical banks, amplitudes, motion, and lineage",
    "[temporal][bitwise]")
{
  using Engine = blah2::integration::TemporalEvidence;
  using Metrics = Map<std::complex<double>>::MetricAccumulator;
  const auto sameBits = [](double a, double b) {
    return std::memcmp(&a, &b, sizeof(double)) == 0;
  };
  const auto sameComplexBits = [&](std::complex<double> a, std::complex<double> b) {
    return sameBits(a.real(), b.real()) && sameBits(a.imag(), b.imag());
  };

  blah2::utility::FixedExecutor executor(4);
  const blah2::integration::EvidenceWorkBudget parallelBudget{
    std::chrono::steady_clock::time_point::max(), nullptr, &executor};

  uint64_t verifiedCells = 0;
  for (uint32_t maxCpis : {2u, 4u, 8u})
  for (bool beamGated : {false, true})
  for (double drift : {0.0, -0.15})
  for (bool domainEnabled : {false, true})
  for (bool realPower : {false, true})
  {
    Engine::Config cfg;
    cfg.maximumCpis = maxCpis;
    cfg.delayMotionBins = 2;
    cfg.dopplerMotionBins = 3;
    cfg.delayDriftPerHz = drift;
    if (beamGated) { cfg.beamCount = 6; cfg.beamTolerance = 1; }
    if (domainEnabled) { cfg.sourceDomain = {true, 2, 1.5}; }

    Engine serialEngine(cfg), parallelEngine(cfg);
    constexpr uint32_t rows = 11, cols = 21;
    std::mt19937_64 rng(9001ULL + maxCpis * 101ULL + (beamGated ? 17 : 0) +
      (drift != 0 ? 31 : 0) + (domainEnabled ? 53 : 0) + (realPower ? 71 : 0));
    std::normal_distribution<double> nd(0.0, 1.0);

    for (uint64_t seq = 1; seq <= maxCpis + 1; ++seq)
    {
      auto frame = map(rows, cols);
      std::vector<uint32_t> beams(uint64_t(rows) * cols, 0);
      for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c) {
          if (realPower) {
            double p = 0.0;
            if ((r + c + seq) % 19 == 0) p = -0.0;
            else if ((r + c + seq) % 23 == 0) p = 1e-315;
            else if ((r + c + seq) % 29 == 0) p = 1.0; // create ties across paths
            else { const double x = nd(rng); p = x * x; }
            frame.data[r][c] = {p, 0.0};
          } else {
            if ((r + c + seq) % 29 == 0) frame.data[r][c] = {1.0, 0.0};
            else frame.data[r][c] = {nd(rng), nd(rng)};
          }
          // Include 0 (unknown) and wrap-around beams 1..6.
          beams[uint64_t(r) * cols + c] = uint32_t((seq + r * 2 + c) % 7);
        }

      const auto inputMode = realPower ? Engine::Input::realPower : Engine::Input::complexAmplitude;
      const auto actual = serialEngine.process(frame, 42, seq, nullptr,
        beamGated ? &beams : nullptr, inputMode);
      const auto parActual = parallelEngine.process(frame, 42, seq, &parallelBudget,
        beamGated ? &beams : nullptr, inputMode);

      // Parallel and serial must be 100% bitwise identical.
      REQUIRE(sameBits(actual.map->noisePower, parActual.map->noisePower));
      REQUIRE(sameBits(actual.map->maxPower, parActual.map->maxPower));
      REQUIRE(actual.selectedBank == parActual.selectedBank);
      for (uint32_t r = 0; r < rows; ++r)
        for (uint32_t c = 0; c < cols; ++c)
          REQUIRE(sameComplexBits(actual.map->data[r][c], parActual.map->data[r][c]));

      // Independently compute the scalar oracle via auditPath for every cell & bank.
      Metrics expectedSelectedMetrics;
      std::array<Metrics, 4> expectedBankMetrics{};
      for (uint32_t r = 0; r < rows; ++r)
      {
        for (uint32_t c = 0; c < cols; ++c)
        {
          const uint64_t cell = uint64_t(r) * cols + c;
          const double curPower = realPower ? frame.data[r][c].real() : std::norm(frame.data[r][c]);
          double expectedSelected = curPower;
          uint8_t expectedBank = 0;
          std::array<double, 4> bankLevels{};

          // Bank 0: baseline2
          if (actual.banks[0].ready)
          {
            const auto& b0 = actual.banks[0];
            const auto& pb0 = parActual.banks[0];
            const auto audit = serialEngine.auditPath(cell, 2, 0, 0, true);
            // Note: baseline2 checks compatible(cell, 1, cell) — age 0 is not domain-gated in baseline2
            // when sourceDomain checks older cell (which is also cell), so audit matches exactly.
            const bool expectedValid = audit.valid;
            const double expectedPower = expectedValid ?
              0.5 * (audit.samples[0] + audit.samples[1]) : 0.0;
            const std::complex<double> expectedAmp{std::sqrt(std::max(0.0, expectedPower)), 0.0};
            const bool actualValid = b0.validCells.empty() || b0.validCells[cell] != 0;
            REQUIRE(actualValid == expectedValid);
            REQUIRE(sameBits(b0.detectorPower[cell], expectedPower));
            REQUIRE(sameComplexBits(b0.map->data[r][c], expectedAmp));
            REQUIRE(b0.motion[cell].delay == 0);
            REQUIRE(b0.motion[cell].doppler == 0);
            REQUIRE(sameBits(pb0.detectorPower[cell], expectedPower));
            REQUIRE(sameComplexBits(pb0.map->data[r][c], expectedAmp));
            bankLevels[0] = Metrics::level(expectedAmp);
            if (expectedValid) expectedBankMetrics[0].addLevel(bankLevels[0]);
            expectedSelected = std::max(0.0, expectedPower);
            expectedBank = 1;
          }

          // Banks 1..3: motion2, motion4, motion8
          for (size_t bIdx = 1; bIdx < actual.banks.size(); ++bIdx)
          {
            const auto& bank = actual.banks[bIdx];
            const auto& pbank = parActual.banks[bIdx];
            REQUIRE(bank.ready == pbank.ready);
            if (!bank.ready) continue;
            double bestMean = -1.0;
            blah2::integration::EvidenceMotion bestMotion{};
            for (int dr = -int(cfg.dopplerMotionBins); dr <= int(cfg.dopplerMotionBins); ++dr)
              for (int dc = -int(cfg.delayMotionBins); dc <= int(cfg.delayMotionBins); ++dc) {
                const auto audit = serialEngine.auditPath(cell, bank.depth, dr, dc, false);
                if (audit.valid && track_before_detect::temporalPathBetter(audit.mean, bestMean, false)) {
                  bestMean = audit.mean;
                  bestMotion = {int8_t(dc), int8_t(dr)};
                }
              }
            const bool expectedValid = bestMean >= 0.0;
            const double expectedPower = expectedValid ? bestMean : 0.0;
            const std::complex<double> expectedAmp{std::sqrt(std::max(0.0, expectedPower)), 0.0};
            const bool actualValid = bank.validCells.empty() || bank.validCells[cell] != 0;
            REQUIRE(actualValid == expectedValid);
            REQUIRE(sameBits(bank.detectorPower[cell], expectedPower));
            REQUIRE(sameComplexBits(bank.map->data[r][c], expectedAmp));
            REQUIRE(bank.motion[cell].delay == bestMotion.delay);
            REQUIRE(bank.motion[cell].doppler == bestMotion.doppler);
            REQUIRE(sameBits(pbank.detectorPower[cell], expectedPower));
            REQUIRE(sameComplexBits(pbank.map->data[r][c], expectedAmp));
            REQUIRE(pbank.motion[cell].delay == bestMotion.delay);
            REQUIRE(pbank.motion[cell].doppler == bestMotion.doppler);
            const auto lin = bank.lineageAt(cell);
            if (expectedValid) {
              REQUIRE(lin.epoch == 42);
              REQUIRE(lin.newestSequence == seq);
              REQUIRE(lin.depth == bank.depth);
              REQUIRE(lin.delayMotion == bestMotion.delay);
              REQUIRE(lin.dopplerMotion == bestMotion.doppler);
              for (uint32_t age = 0; age < bank.depth; ++age)
                REQUIRE(lin.sequences[age] == seq - age);
              bankLevels[bIdx] = Metrics::level(expectedAmp);
              expectedBankMetrics[bIdx].addLevel(bankLevels[bIdx]);
            } else {
              REQUIRE(lin.depth == 0);
            }
            if (expectedPower > expectedSelected) {
              expectedSelected = expectedPower;
              expectedBank = uint8_t(bIdx + 1);
            }
          }

          const std::complex<double> expectedSelectedAmp{
            std::sqrt(std::max(0.0, expectedSelected)), 0.0};
          REQUIRE(actual.selectedBank[cell] == expectedBank);
          REQUIRE(sameComplexBits(actual.map->data[r][c], expectedSelectedAmp));
          const double selLevel = expectedBank ? bankLevels[expectedBank - 1] :
            Metrics::level(expectedSelectedAmp);
          expectedSelectedMetrics.addLevel(selLevel);
          ++verifiedCells;
        }
      }

      Map<std::complex<double>> metricScratch(1, 1);
      expectedSelectedMetrics.apply(metricScratch);
      REQUIRE(sameBits(actual.map->noisePower, metricScratch.noisePower));
      REQUIRE(sameBits(actual.map->maxPower, metricScratch.maxPower));
      for (size_t bIdx = 0; bIdx < actual.banks.size(); ++bIdx) {
        if (!actual.banks[bIdx].ready) continue;
        expectedBankMetrics[bIdx].apply(metricScratch);
        REQUIRE(sameBits(actual.banks[bIdx].map->noisePower, metricScratch.noisePower));
        REQUIRE(sameBits(actual.banks[bIdx].map->maxPower, metricScratch.maxPower));
        REQUIRE(sameBits(parActual.banks[bIdx].map->noisePower, metricScratch.noisePower));
        REQUIRE(sameBits(parActual.banks[bIdx].map->maxPower, metricScratch.maxPower));
      }
    }
  }
  REQUIRE(verifiedCells > 40000);
}

} // namespace
