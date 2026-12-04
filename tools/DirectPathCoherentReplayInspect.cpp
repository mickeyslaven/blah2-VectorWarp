#include "process/integration/DirectPathCoherentExperiment.h"
#include "process/integration/CoherentFamilySelector.h"
#include "process/integration/RecordedCpiAdmission.h"
#include "capture/Recording.h"
#include "process/pipeline/CanonicalRadar.h"
#include "process/ambiguity/GpuDeviceSelection.h"
#include "process/ambiguity/GpuProcess.h"
#include "process/conditioning/FrontendPlan.h"
#include "process/conditioning/IlluminatorChannelizerBank.h"
#include "../core/TrackBeforeDetect.private.h"
#if defined(VECTORWARP_COHERENT_REDUCTION_BACKEND)
#include "process/integration/CoherentReductionBackend.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <filesystem>
#include <map>
#include <limits>
#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>
#if defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace integration = blah2::integration;

namespace {
std::vector<uint32_t> channels(const std::string& text) {
  std::vector<uint32_t> result; std::stringstream input(text); std::string item;
  while (std::getline(input,item,',')) {
    if (item.empty() || item.find_first_not_of("0123456789") != std::string::npos)
      throw std::invalid_argument("Invalid channel list");
    result.push_back(uint32_t(std::stoul(item)));
  }
  if (result.empty() || result.size()>8) throw std::invalid_argument("Invalid channel count");
  return result;
}
uint32_t number(const char* text,const char* label) {
  const std::string value=text;
  if(value.empty()||value.find_first_not_of("0123456789")!=std::string::npos)
    throw std::invalid_argument(std::string("Invalid ")+label);
  return uint32_t(std::stoul(value));
}

using Selector = integration::CoherentFamilySelector;
using Value = rapidjson::Value;
using Clock = std::chrono::steady_clock;
void require(bool valid, const char* reason) { if (!valid) throw std::invalid_argument(reason); }
std::string digest(const std::string& bytes) {
  blah2::Sha256 hash; hash.update(bytes.data(), bytes.size()); return hash.finish();
}
std::string read(const std::filesystem::path& path, uint64_t maximum) {
  require(std::filesystem::is_regular_file(path) && std::filesystem::file_size(path) <= maximum,
    "Calibration input absent or exceeds its byte bound");
  std::ifstream file(path, std::ios::binary);
  require(bool(file), "Calibration input cannot be opened");
  const auto size = std::filesystem::file_size(path);
  require(size <= maximum, "Calibration input grew beyond its byte bound");
  std::string bytes(size, '\0'); file.read(bytes.data(), std::streamsize(size));
  require(uint64_t(file.gcount()) == size && file.peek() == std::char_traits<char>::eof() && !file.bad(),
    "Calibration input changed size or could not be read"); return bytes;
}
const Value& member(const Value& value, const char* key) {
  require(value.IsObject() && value.HasMember(key), "Calibration manifest field missing"); return value[key];
}
std::string string(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsString(), "Calibration text field invalid");
  return {field.GetString(), field.GetStringLength()};
}
uint32_t integer(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsUint(), "Calibration integer field invalid");
  return field.GetUint();
}
double real(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsNumber() && std::isfinite(field.GetDouble()),
    "Calibration real field invalid"); return field.GetDouble();
}
uint64_t integer64(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsUint64(), "Calibration uint64 field invalid");
  return field.GetUint64();
}
int32_t signedInteger(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsInt(), "Calibration signed integer field invalid");
  return field.GetInt();
}
bool boolean(const Value& value, const char* key) {
  const auto& field = member(value, key); require(field.IsBool(), "Calibration boolean field invalid");
  return field.GetBool();
}
blah2::resident_replay::Hash hashBytes(const std::string& hex) {
  require(hex.size() == 64 && hex.find_first_not_of("0123456789abcdef") == std::string::npos,
    "Calibration SHA256 encoding invalid");
  blah2::resident_replay::Hash result{};
  for (size_t i = 0; i < result.size(); ++i) result[i] = uint8_t(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
  return result;
}
void uniqueFields(const Value& value, unsigned depth = 0) {
  require(depth <= 16, "Calibration manifest nesting exceeds bound");
  if (value.IsArray()) { for (const auto& item : value.GetArray()) uniqueFields(item, depth + 1); }
  else if (value.IsObject()) {
    std::set<std::string> keys;
    for (const auto& item : value.GetObject()) {
      require(keys.emplace(item.name.GetString(), item.name.GetStringLength()).second,
        "Calibration manifest contains duplicate fields"); uniqueFields(item.value, depth + 1);
    }
  }
}
// Same sealed snapshot decoder as ordinary replay; pin the exact sidecar bytes
// as well so selection cannot be rebound between freezing and final readout.
auto auditSnapshot(const std::filesystem::path& path) {
  namespace replay = integration::coherent_replay;
  const auto snapshot = read(path, blah2::resident_replay::byteLimit);
  const auto sidecar = read(replay::sidecarPath(path), replay::retainedSidecarBytes);
  return std::make_pair(replay::decodeValidatedSnapshot(
    reinterpret_cast<const uint8_t*>(snapshot.data()), snapshot.size(),
    reinterpret_cast<const uint8_t*>(sidecar.data()), sidecar.size()), digest(sidecar));
}
// One selected cell owns every reported peak attribute. The legacy frame
// summary's amplitude maximum and coherence maximum may be different cells.
void peakReceipt(const integration::coherent_replay::ExperimentReader::RateResult& rate,
    const std::array<uint64_t, 3>& selected, uint64_t frame) {
  const auto& result = rate.result;
  rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  const auto exact = [&](const char* key, uint64_t value) {
    w.Key(key); w.String(std::to_string(value).c_str());
  };
  w.StartObject(); w.Key("schema"); w.String("vectorwarp-coherent-paired-peak-v2");
  w.Key("scope"); w.String("per_rate_per_depth_valid_cells; diagnostic_only; no_target_association");
  w.Key("selection"); w.String("maximum_complex_amplitude; ties_lowest_native_cell");
  w.Key("comparison"); w.String("same_native_cell; independently_selected_motion_paths; uncalibrated_no_winner_claim");
  w.Key("score_units"); w.String("coherent_power=norm(complex_amplitude); noncoherent_power=mean_input_power; uncalibrated");
  w.Key("frame"); w.Uint64(frame); w.Key("rate_index"); w.Uint(rate.rateIndex);
  w.Key("migration_rate_bins_per_second"); w.Double(rate.delayRateBinsPerSecond);
  w.Key("snapshot_sha256"); w.String(integration::DirectPathCoherentExperiment::planSha256(rate.source.snapshotHash).c_str());
  w.Key("configuration_sha256"); w.String(result.producer().configurationSha256.c_str());
  w.Key("null_calibrated"); w.Bool(result.nullCalibrated);
  w.Key("banks"); w.StartArray();
  for (size_t index = 0; index < result.banks.size(); ++index) {
    const auto& bank = result.banks[index]; const uint64_t storage = selected[index];
    w.StartObject(); w.Key("depth"); w.Uint(bank.depth); w.Key("ready"); w.Bool(bank.ready);
    w.Key("peak");
    if (storage == UINT64_MAX) { w.Null(); w.EndObject(); continue; }
    const uint64_t cell = bank.terminalCells.empty() ? storage : bank.terminalCells.at(storage);
    const auto lineage = bank.lineageAt(cell);
    const auto& axes = *rate.fallback; const uint32_t columns = axes.cols();
    const auto value = bank.map->data[storage / bank.map->cols()][storage % bank.map->cols()];
    w.StartObject(); w.Key("cell"); w.Uint64(cell); w.Key("row"); w.Uint64(cell / columns);
    w.Key("column"); w.Uint64(cell % columns); w.Key("delay_bins"); w.Int(axes.delay.at(cell % columns));
    w.Key("doppler_hz"); w.Double(axes.doppler.at(cell / columns));
    w.Key("amplitude"); w.Double(std::abs(value)); w.Key("power"); w.Double(std::norm(value));
    w.Key("complex_amplitude"); w.StartArray(); w.Double(value.real()); w.Double(value.imag()); w.EndArray();
    w.Key("coherence"); w.Double(bank.coherence.at(storage));
    w.Key("delay_motion"); w.Int(lineage.delayMotion); w.Key("doppler_motion"); w.Int(lineage.dopplerMotion);
    w.Key("phase_trial"); w.Uint(bank.phaseTrial.at(storage));
    w.Key("phase_offset_hz"); w.Double(bank.dopplerOffsetHz.at(storage));
    exact("epoch", lineage.epoch); exact("newest_sequence", lineage.newestSequence);
    w.Key("sample_rate_hz"); w.Uint(bank.sampleRateHz); w.Key("support"); w.StartArray();
    for (uint32_t age = 0; age < lineage.depth; ++age) {
      w.StartObject(); exact("sequence", lineage.sequences[age]); exact("first_sample", lineage.firstSamples[age]);
      exact("end_sample", lineage.endSamples[age]); w.EndObject();
    }
    w.EndArray();
    const auto noncoherent = result.noncoherentAt(index, cell);
    require(noncoherent.valid && noncoherent.lineage.depth == bank.depth,
      "Selected coherent cell lacks its exact noncoherent depth peer");
    w.Key("same_cell_noncoherent"); w.StartObject();
    w.Key("valid"); w.Bool(true); w.Key("depth"); w.Uint(noncoherent.lineage.depth);
    w.Key("cell"); w.Uint64(cell); w.Key("amplitude"); w.Double(std::abs(noncoherent.amplitude));
    w.Key("power"); w.Double(noncoherent.power); w.Key("complex_amplitude"); w.StartArray();
    w.Double(noncoherent.amplitude.real()); w.Double(noncoherent.amplitude.imag()); w.EndArray();
    w.Key("delay_motion"); w.Int(noncoherent.lineage.delayMotion);
    w.Key("doppler_motion"); w.Int(noncoherent.lineage.dopplerMotion);
    exact("epoch", noncoherent.lineage.epoch); exact("newest_sequence", noncoherent.lineage.newestSequence);
    w.Key("support"); w.StartArray();
    for (uint32_t age = 0; age < noncoherent.lineage.depth; ++age) {
      w.StartObject(); exact("sequence", noncoherent.lineage.sequences[age]);
      exact("first_sample", noncoherent.lineage.firstSamples[age]);
      exact("end_sample", noncoherent.lineage.endSamples[age]); w.EndObject();
    }
    w.EndArray(); w.EndObject(); w.EndObject(); w.EndObject();
  }
  w.EndArray(); w.EndObject(); const std::string payload = buffer.GetString();
  std::cout << "peak_result {\"receipt_sha256\":\"" << digest(payload) << "\",\"receipt\":" << payload << "}\n";
}
void auditReceipt(const integration::DirectPathCoherentExperiment::Config& config,
    const integration::coherent_replay::ExperimentReader::RateResult& rate, const std::string& executableHash,
    bool prespecifiedEvaluationCells) {
  const auto& audit = *rate.result.fixedHypothesisAudit;
  const auto& curvatureRates = config.fixedHypothesisAudit->curvatureRates;
  rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartObject(); w.Key("schema"); w.String("vectorwarp-coherent-native-cell-audit-v1");
  w.Key("scope"); w.String(prespecifiedEvaluationCells ?
    "one_final_sealed_snapshot_window; prespecified_evaluation_cells; diagnostic_only; never_inference_or_publication" :
    "one_final_sealed_snapshot_window; diagnostic_only; no_truth_input");
  w.Key("selection_coverage"); w.String(prespecifiedEvaluationCells ?
    "caller_prespecified_cells; evaluation_only; not_radar_candidate_selection" :
    "bounded_incomplete_current_nc2_nc4_nc8_stratified_power; not_complete_efficacy_audit");
  w.Key("selection_snapshot_sha256"); w.String(config.fixedHypothesisAudit->snapshotSha256.c_str());
  w.Key("input_sha256"); w.String(config.fixedHypothesisAudit->inputSha256.c_str());
  w.Key("policy_sha256"); w.String(rate.result.producer().configurationSha256.c_str());
  w.Key("available"); w.Bool(audit.available); w.Key("complete"); w.Bool(audit.complete);
  w.Key("reason"); w.String(audit.reason.c_str());
  w.Key("declared_trials"); w.Uint64(audit.declaredTrials); w.Key("ready_trials"); w.Uint64(audit.readyTrials);
  w.Key("family_pfa"); w.Double(config.fixedHypothesisCfar->pfa * config.fixedHypothesisCfar->familyPfaFraction);
  w.Key("hypothesis_pfa"); w.Double(audit.hypothesisPfa);
  w.Key("work_bound"); w.Uint64(audit.workBound); w.Key("byte_bound"); w.Uint64(audit.byteBound);
  w.Key("milliseconds"); w.Double(audit.milliseconds);
  if (!curvatureRates.empty()) {
    w.Key("curvature_policy"); w.String("same_fixed_hypothesis_cut_and_ordered_training; residual_phase_only; depth2_zero_only; full_declared_rate_charge_v1");
    w.Key("residual_doppler_rates_hz_per_second"); w.StartArray();
    for (double value : curvatureRates) w.Double(value);
    w.EndArray();
    w.Key("zero_rate_declared_trials"); w.Uint64(audit.zeroRateDeclaredTrials);
    w.Key("supported_rate_trials"); w.Uint64(audit.evaluatedRateTrials);
    w.Key("zero_baseline_pfa_policy"); w.String("same_full_rate_expanded_hypothesis_pfa_as_best");
    w.Key("coherence_definition"); w.String("abs(sum(z_age))^2/(depth*sum(abs(z_age)^2)); exact_fixed_path; null_if_zero_energy");
    w.Key("executable_sha256"); w.String(executableHash.c_str());
    w.Key("source_sha256"); w.String(integration::DirectPathCoherentExperiment::planSha256(rate.source.sourceHash).c_str());
    w.Key("rf_sha256"); w.String(integration::DirectPathCoherentExperiment::planSha256(rate.source.rfHash).c_str());
  }
  w.Key("cells"); w.StartArray();
  for (const auto& cell : audit.cells) {
    w.StartObject(); w.Key("cell"); w.Uint64(cell.cell); w.Key("depth"); w.Uint(cell.depth);
    // Sparse coherent maxima are compact 1 x N readouts and intentionally do
    // not carry physical axes. The canonical native fallback retains the
    // immutable delay/Doppler geometry used by every fixed projection.
    const auto& map = *rate.fallback;
    w.Key("delay"); w.Int(map.delay[cell.cell % map.cols()]);
    w.Key("doppler_hz"); w.Double(map.doppler[cell.cell / map.cols()]);
    w.Key("examined"); w.Uint64(cell.examined); w.Key("supported"); w.Uint64(cell.supported);
    w.Key("accepted"); w.Uint64(cell.accepted); w.Key("epoch"); w.Uint64(cell.window.epoch);
    w.Key("newest_sequence"); w.Uint64(cell.window.newestSequence);
    w.Key("support"); w.StartArray();
    for (uint32_t i = 0; i < cell.depth; ++i) {
      w.StartArray(); w.Uint64(cell.window.sequences[i]);
      w.Uint64(cell.window.firstSamples[i]); w.Uint64(cell.window.endSamples[i]); w.EndArray();
    }
    w.EndArray();
    const auto projection = [&](const char* name, const auto& value) {
      w.Key(name);
      if (value.hypothesis == UINT64_MAX) { w.Null(); return; }
      w.StartObject(); w.Key("hypothesis"); w.Uint64(value.hypothesis);
      w.Key("beam"); w.Uint(value.fixed.beam); w.Key("phase"); w.Uint(value.fixed.phase);
      w.Key("delay_motion"); w.Int(value.fixed.motion.delay);
      w.Key("doppler_motion"); w.Int(value.fixed.motion.doppler);
      w.Key("power"); w.Double(value.power); w.Key("training_sum"); w.Double(value.trainingSum);
      w.Key("training_cells"); w.Uint(value.trainingCells); w.Key("threshold"); w.Double(value.threshold);
      w.Key("ratio"); w.Double(value.ratio); w.Key("accepted"); w.Bool(value.accepted); w.EndObject();
    };
    projection("maximum_ratio", cell.maximumRatio); projection("maximum_power", cell.maximumPower);
    projection("guided_winner", cell.guidedWinner); projection("guided_maximum_ratio", cell.guidedMaximumRatio);
    if (!curvatureRates.empty()) {
      const auto& paired = audit.curvature.at(size_t(&cell - audit.cells.data()));
      w.Key("curvature"); w.StartObject();
      projection("paired_zero_rate", paired.zero); projection("best_rate_projection", paired.best);
      w.Key("best_rate_hz_per_second"); w.Double(paired.bestRate);
      w.Key("aperture_seconds"); w.Double(paired.apertureSeconds);
      const auto coherence = [&](const char* name, double value) {
        w.Key(name); if (std::isfinite(value)) w.Double(value); else w.Null();
      };
      coherence("zero_rate_coherence", paired.zeroCoherence); coherence("best_rate_coherence", paired.bestCoherence);
      w.Key("training_native_cells"); w.StartArray();
      for (auto training : paired.trainingNativeCells) w.Uint64(training);
      w.EndArray(); w.EndObject();
    }
    w.EndObject();
  }
  w.EndArray(); w.Key("production_qualified"); w.Bool(false); w.EndObject();
  const std::string payload(buffer.GetString(), buffer.GetSize());
  std::cout << "audit_result {\"receipt_sha256\":\"" << digest(payload) << "\",\"receipt\":" << payload << "}\n";
}
void dyadicReceipt(const integration::coherent_replay::ExperimentReader& reader,
    const integration::DirectPathCoherentExperiment::Config& config,
    const integration::coherent_replay::ExperimentReader::RateResult& rate,
    const std::vector<integration::EvidenceLineage>& frozenLineages,
    const std::vector<double>& frozenNoncoherentPowers, uint64_t frame,
    bool retainUnsupported, bool phaseFamily = false) {
  const auto& audit = *config.fixedHypothesisAudit;
  require(frozenLineages.size() == audit.cells.size() && frozenNoncoherentPowers.size() == audit.cells.size() &&
      audit.dyadicHypotheses.size() == audit.cells.size(),
    "Dyadic audit frozen hypothesis count differs");
  require(!phaseFamily || (audit.dyadicPhaseFamily && config.temporal.refineDopplerPhase),
    "Dyadic phase family was not declared before replay");
  const uint32_t phases = phaseFamily ? 16 : 1;
  std::vector<integration::CoherentPathEvidence::DyadicResult> results(audit.cells.size() * phases);
  // The optional family is an offline bounded parallel ablation. Results own
  // disjoint storage and serialize in cell/phase order, independent of scheduling.
  std::unique_ptr<blah2::utility::FixedExecutor> executor;
  if (phaseFamily) executor = std::make_unique<blah2::utility::FixedExecutor>(4);
  integration::EvidenceWorkBudget budget{phaseFamily ? Clock::now() + std::chrono::seconds(5) :
    Clock::time_point::max(), nullptr, executor.get()};
  budget.forEach(results.size(), [&](size_t index) {
    auto hypothesis = audit.dyadicHypotheses[index / phases];
    hypothesis.phase = uint32_t(index % phases);
    results[index] = reader.dyadicCoherenceExpiry(rate, hypothesis, audit.cells[index / phases], &budget);
  });
  budget.check();
  uint32_t supported = 0;
  for (size_t index = 0; index < results.size(); ++index) {
    const auto& result = results[index];
    const auto& frozen = frozenLineages[index / phases];
    if (!result.valid && !retainUnsupported)
      throw std::invalid_argument("Dyadic audit trajectory is unsupported at frozen cell " +
        std::to_string(audit.cells[index / phases]) + " (delay motion " +
        std::to_string(result.hypothesis.motion.delay) + ", Doppler motion " +
        std::to_string(result.hypothesis.motion.doppler) + ")");
    if (result.valid) require(result.lineage.epoch == frozen.epoch &&
      result.lineage.newestSequence == frozen.newestSequence && result.lineage.depth == frozen.depth &&
      result.lineage.sequences == frozen.sequences && result.lineage.firstSamples == frozen.firstSamples &&
      result.lineage.endSamples == frozen.endSamples,
      "Dyadic audit trajectory source lineage changed");
    supported += result.valid;
  }
  require(supported, "Dyadic audit has no common coherent/noncoherent support");
  rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  const auto exact = [&](const char* key, uint64_t value) {
    w.Key(key); w.String(std::to_string(value).c_str());
  };
  const auto lineage = [&](const integration::EvidenceLineage& source) {
    w.StartObject(); exact("epoch", source.epoch); exact("newest_sequence", source.newestSequence);
    w.Key("depth"); w.Uint(source.depth);
    w.Key("delay_motion"); w.Int(source.delayMotion); w.Key("doppler_motion"); w.Int(source.dopplerMotion);
    w.Key("support"); w.StartArray();
    for (uint32_t age = 0; age < source.depth; ++age) {
      w.StartObject(); exact("sequence", source.sequences[age]);
      exact("first_sample", source.firstSamples[age]); exact("end_sample", source.endSamples[age]); w.EndObject();
    }
    w.EndArray(); w.EndObject();
  };
  w.StartObject(); w.Key("schema"); w.String(phaseFamily ?
    "vectorwarp-coherent-dyadic-phase-family-audit-v1" : "vectorwarp-coherent-dyadic-expiry-audit-v1");
  w.Key("scope"); w.String("one_frozen_final_window_per_rate; diagnostic_only; never_inference_or_publication");
  w.Key("selection_policy"); w.String(integration::DirectPathCoherentExperiment::dyadicAuditSelectionPolicy);
  w.Key("support_policy"); w.String("retain-frozen-selection-exclude-unsupported-fractional-path-v1");
  w.Key("selected_hypotheses"); w.Uint(uint32_t(results.size()));
  w.Key("supported_hypotheses"); w.Uint(supported);
  if (phaseFamily) {
    w.Key("phase_policy"); w.String(integration::DirectPathCoherentExperiment::dyadicPhaseFamilyPolicy);
    w.Key("selected_cells"); w.Uint(uint32_t(audit.cells.size()));
    w.Key("phase_trials_per_cell"); w.Uint(phases);
    w.Key("declared_phase_trials"); w.Uint(uint32_t(results.size()));
    w.Key("maximum_projected_samples"); w.Uint(uint32_t(results.size()) * 8);
    w.Key("maximum_segment_checks"); w.Uint(uint32_t(results.size()) * 15);
    w.Key("dyadic_partition_shapes_per_phase"); w.Uint(26);
    w.Key("phase_partition_combinations_per_cell"); w.Uint(phases * 26);
    w.Key("null_calibration_scope"); w.String("joint_nc_selection_phase_family_adaptive_partition; no_independence_discount");
    w.Key("readout_deadline_ms"); w.Uint(5000);
  }
  w.Key("partition_policy"); w.String(integration::CoherentPathEvidence::dyadicPartitionPolicy);
  w.Key("minimum_coherence"); w.Double(*config.temporal.dyadicMinimumCoherence);
  w.Key("score_definition"); w.String("(1/8)*sum_g(abs(sum_{i_in_g}(z_i))^2)");
  w.Key("frame"); w.Uint64(frame); w.Key("rate_index"); w.Uint(rate.rateIndex);
  w.Key("delay_rate_bins_per_second"); w.Double(rate.delayRateBinsPerSecond);
  w.Key("depth"); w.Uint(8); exact("sequence", rate.source.identity.logicalFrame);
  w.Key("sample_rate_hz"); w.Uint(rate.source.sampleRateHz);
  w.Key("snapshot_sha256"); w.String(audit.snapshotSha256.c_str());
  w.Key("input_sha256"); w.String(audit.inputSha256.c_str());
  w.Key("configuration_sha256"); w.String(rate.result.producer().configurationSha256.c_str());
  w.Key("hypotheses"); w.StartArray();
  for (size_t resultIndex = 0; resultIndex < results.size(); ++resultIndex) {
    const auto& result = results[resultIndex];
    w.StartObject(); w.Key("cell"); w.Uint64(result.cell); w.Key("beam"); w.Uint(result.hypothesis.beam);
    w.Key("phase"); w.Uint(result.hypothesis.phase); w.Key("supported"); w.Bool(result.valid);
    w.Key("canonical_noncoherent_power");
    if (result.canonicalNcComparable) w.Double(frozenNoncoherentPowers[resultIndex / phases]); else w.Null();
    if (!result.valid) {
      w.Key("reason"); w.String("fractional_coherent_path_outside_retained_source_support");
      w.EndObject(); continue;
    }
    w.Key("score"); w.Double(result.score);
    if (phaseFamily) {
      w.Key("full_window_coherence"); w.Double(result.fullWindowCoherence);
      const int phaseIndex = !result.hypothesis.phase ? 0 : result.hypothesis.phase <= 8 ?
        int(result.hypothesis.phase) - 9 : int(result.hypothesis.phase) - 8;
      w.Key("residual_cycles_per_hop"); w.Double(phaseIndex / 16.);
    }
    w.Key("matched_noncoherent_power"); w.Double(result.matchedNoncoherentScore);
    w.Key("coherent_to_matched_noncoherent_ratio");
    if (result.matchedNoncoherentScore > 0)
      w.Double(result.score / result.matchedNoncoherentScore);
    else w.Null();
    w.Key("coherent_gain_over_matched_noncoherent_db");
    if (result.score > 0 && result.matchedNoncoherentScore > 0)
      w.Double(10 * std::log10(result.score / result.matchedNoncoherentScore));
    else w.Null();
    w.Key("canonical_nc_comparable"); w.Bool(result.canonicalNcComparable);
    w.Key("segment_count"); w.Uint(result.segmentCount); w.Key("examined_segments"); w.Uint(result.examinedSegments);
    w.Key("lineage"); lineage(result.lineage); w.Key("segments"); w.StartArray();
    for (uint32_t index = 0; index < result.segmentCount; ++index) {
      const auto& segment = result.segments[index];
      w.StartObject(); w.Key("first_age"); w.Uint(segment.firstAge); w.Key("length"); w.Uint(segment.length);
      w.Key("power"); w.Double(segment.power); w.Key("coherence"); w.Double(segment.coherence);
      if (segment.length == 1) {
        w.Key("native_cell");
        if (result.sourceCells[segment.firstAge] == UINT64_MAX) w.Null();
        else w.Uint64(result.sourceCells[segment.firstAge]);
      }
      w.Key("lineage"); lineage(segment.lineage); w.EndObject();
    }
    w.EndArray(); w.EndObject();
  }
  w.EndArray(); w.Key("null_calibrated"); w.Bool(false); w.Key("detector_mutation"); w.Bool(false);
  w.Key("production_qualified"); w.Bool(false); w.EndObject();
  const std::string payload(buffer.GetString(), buffer.GetSize());
  std::cout << (phaseFamily ? "dyadic_phase_family_result " : "dyadic_result ") <<
    "{\"receipt_sha256\":\"" << digest(payload) << "\",\"receipt\":" << payload << "}\n";
}
void trajectoryReceipt(const integration::coherent_replay::ExperimentReader& reader,
    const integration::DirectPathCoherentExperiment::Config& config,
    const integration::coherent_replay::ExperimentReader::RateResult& rate,
    const std::string& executableHash) {
  using Owner = integration::CoherentPathEvidence;
  blah2::utility::FixedExecutor executor(4);
  const integration::EvidenceWorkBudget budget{
    Clock::now() + std::chrono::milliseconds(Owner::trajectoryDeadlineMilliseconds), nullptr, &executor};
  const auto result = reader.trajectoryAudit(rate, budget);
  const auto& audit = *config.fixedHypothesisAudit;
  rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
  w.StartObject(); w.Key("schema"); w.String("vectorwarp-coherent-trajectory-audit-v1");
  w.Key("policy"); w.String(Owner::trajectoryPolicy);
  w.Key("scope"); w.String("same_data_diagnostic; frozen_nc8_motion; explicit_grid; no_refit_or_winner");
  w.Key("trial_policy"); w.String("all_cells_x_explicit_grid_x_depths_248; depth2_zero_curvature_only; unsupported_trials_stay_charged");
  w.Key("null_calibration_scope"); w.String("joint_native_selection_and_full_trajectory_family; no_independence_discount");
  w.Key("input_sha256"); w.String(audit.inputSha256.c_str());
  w.Key("snapshot_sha256"); w.String(audit.snapshotSha256.c_str());
  w.Key("configuration_sha256"); w.String(rate.result.producer().configurationSha256.c_str());
  w.Key("executable_sha256"); w.String(executableHash.c_str());
  w.Key("sequence"); w.String(std::to_string(audit.sequence).c_str());
  w.Key("declared_trials"); w.Uint64(result.declaredTrials);
  w.Key("projection_work_bound"); w.Uint64(result.projectionWorkBound);
  w.Key("maximum_projection_work"); w.Uint64(Owner::trajectoryMaximumWork);
  w.Key("readout_deadline_ms"); w.Uint(Owner::trajectoryDeadlineMilliseconds);
  w.Key("supported_trials"); w.Uint64(uint64_t(std::count_if(result.results.begin(), result.results.end(),
    [](const auto& item) { return item.valid; })));
  w.Key("hypotheses"); w.StartArray();
  for (const auto& item : result.results) {
    w.StartObject(); w.Key("cell"); w.Uint64(item.cell); w.Key("depth"); w.Uint(item.hypothesis.depth);
    w.Key("delay_motion"); w.Int(item.hypothesis.motion.delay);
    w.Key("doppler_motion"); w.Int(item.hypothesis.motion.doppler);
    w.Key("frequency_cycles_per_hop"); w.Double(item.trial.frequencyCyclesPerHop);
    w.Key("curvature_cycles_per_hop_squared"); w.Double(item.trial.curvatureCyclesPerHopSquared);
    w.Key("delay_bins_per_hop"); w.Double(item.trial.delayBinsPerHop);
    w.Key("endpoint_doppler_hz"); w.Double(item.endpointDopplerHz);
    w.Key("doppler_rate_hz_per_second"); w.Double(item.rateHzPerSecond);
    w.Key("supported"); w.Bool(item.valid);
    w.Key("projection_work_bound"); w.Uint64(item.projectionWorkBound);
    w.Key("epoch"); w.String(std::to_string(item.lineage.epoch).c_str());
    w.Key("source_intervals"); w.StartArray();
    for (uint32_t age = 0; age < item.hypothesis.depth; ++age) {
      w.StartObject(); w.Key("sequence"); w.String(std::to_string(item.lineage.sequences[age]).c_str());
      w.Key("first_sample"); w.String(std::to_string(item.lineage.firstSamples[age]).c_str());
      w.Key("end_sample"); w.String(std::to_string(item.lineage.endSamples[age]).c_str()); w.EndObject();
    }
    w.EndArray();
    if (item.valid) {
      w.Key("complex_amplitude"); w.StartArray(); w.Double(item.amplitude.real()); w.Double(item.amplitude.imag()); w.EndArray();
      w.Key("coherence"); w.Double(item.coherence);
      w.Key("power"); w.Double(std::norm(item.amplitude));
      w.Key("matched_noncoherent_power"); w.Double(item.matchedNoncoherentPower);
      w.Key("samples"); w.StartArray();
      for (uint32_t age = 0; age < item.hypothesis.depth; ++age) {
        w.StartObject(); w.Key("row"); w.Double(item.sourceRows[age]);
        w.Key("column"); w.Double(item.sourceColumns[age]);
        w.Key("first_column"); w.Int(item.firstColumns[age]);
        w.Key("last_column"); w.Int(item.lastColumns[age]);
        w.Key("power"); w.Double(item.samplePower[age]);
        w.Key("corrected_complex"); w.StartArray(); w.Double(item.correctedSamples[age].real());
        w.Double(item.correctedSamples[age].imag()); w.EndArray(); w.EndObject();
      }
      w.EndArray();
    } else { w.Key("reason"); w.String("trajectory_outside_retained_source_support"); }
    w.EndObject();
  }
  w.EndArray(); w.Key("null_calibrated"); w.Bool(false); w.Key("detector_mutation"); w.Bool(false);
  w.Key("production_qualified"); w.Bool(false); w.EndObject();
  const std::string payload(buffer.GetString(), buffer.GetSize());
  std::cout << "trajectory_result {\"receipt_sha256\":\"" << digest(payload) << "\",\"receipt\":" << payload << "}\n";
}
// Runtime capabilities are separately reported and manifest-pinned. They do
// not change the immutable numerical selector identity or any live preset.
struct Execution {
  struct Reduction : integration::CoherentReduction::Backend {
    std::shared_ptr<Backend> backend; uint64_t calls = 0, completed = 0, rejected = 0; double milliseconds = 0;
    using Capability = integration::CoherentReduction;
    bool exactFloat64Available() const noexcept override { return backend && backend->exactFloat64Available(); }
    Capability::Statistics statistics() const override { return backend ? backend->statistics() : Capability::Statistics{}; }
    std::vector<Capability::Result> executeBatch(const Capability::Batch& requests) override {
      ++calls; const auto started = Clock::now(); std::vector<Capability::Result> results(requests.size());
      try { results = backend->executeBatch(requests); } catch (const std::exception&) {}
      milliseconds += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      for (const auto& result : results) {
        completed += result.status == Capability::Status::completed;
        rejected += result.status != Capability::Status::completed;
      }
      return results;
    }
    integration::CoherentReduction::Status execute(const integration::CoherentReduction::Request& request,
        std::vector<integration::CoherentReduction::Cell>& output) override {
      ++calls; const auto started = Clock::now();
      auto status = integration::CoherentReduction::Status::unavailable;
      try { status = backend->execute(request, output); } catch (const std::exception&) {}
      milliseconds += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      completed += status == integration::CoherentReduction::Status::completed;
      rejected += status != integration::CoherentReduction::Status::completed;
      return status;
    }
  };
  struct Migration : integration::RangeMigrationReplay::Backend {
    std::shared_ptr<Backend> backend; uint64_t calls = 0, completed = 0, rejected = 0; double milliseconds = 0;
    bool exactFloat64Available() const noexcept override { return backend && backend->exactFloat64Available(); }
    bool execute(const integration::RangeMigrationReplay::Request& request,
        std::vector<std::vector<std::complex<double>>>& output) override {
      ++calls; const auto started = Clock::now(); bool accepted = false;
      try { accepted = backend->execute(request, output); } catch (const std::exception&) {}
      milliseconds += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      completed += accepted; rejected += !accepted; return accepted;
    }
  };
  std::string canonical = "cpu", canonicalDevice = "auto", reductionMode = "cpu", migrationMode = "cpu";
  uint32_t deadlineMs = 1000;
  double initializationMilliseconds = 0;
  std::shared_ptr<Reduction> reduction;
  std::shared_ptr<Migration> migration;
  explicit Execution(const Value& manifest) {
    if (!manifest.HasMember("execution")) return;
    const auto started = Clock::now();
    const auto& value = member(manifest, "execution");
    canonical = string(value, "canonical_acceleration");
    if (value.HasMember("canonical_device")) canonicalDevice = string(value, "canonical_device");
    reductionMode = string(value, "coherent_reduction"); migrationMode = string(value, "range_migration");
    deadlineMs = integer(value, "worker_deadline_ms");
    require((canonical == "cpu" || canonical == "gpu" || canonical == "gpu-resident" || canonical == "auto") &&
      (reductionMode == "cpu" || reductionMode == "vulkan-fp64-v1") &&
      (migrationMode == "cpu" || migrationMode == "vulkan-fp64-v1") &&
      !canonicalDevice.empty() && canonicalDevice.size() < 96 &&
      canonicalDevice.find('\0') == std::string::npos && deadlineMs && deadlineMs <= 30000,
      "Offline execution capability policy invalid");
    if (reductionMode != "cpu") {
#if defined(VECTORWARP_COHERENT_REDUCTION_BACKEND)
      reduction = std::make_shared<Reduction>();
      reduction->backend = integration::makeCoherentReductionBackend(std::chrono::milliseconds(deadlineMs));
#else
      throw std::invalid_argument("Coherent reduction capability is not built");
#endif
    }
    if (migrationMode != "cpu") {
      throw std::invalid_argument("Range migration capability is not built");
    }
    initializationMilliseconds = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
  }
};
Selector::Contract searchContract(const Value& manifest) {
  require(string(manifest, "schema") == "vectorwarp-coherent-search-manifest-v1", "Unknown search manifest");
  const auto& value = member(manifest, "contract"); Selector::Contract c;
  c.search = Selector::Search::fullDomain;
  c.alpha = real(value, "alpha"); c.sampleRateHz = integer(value, "sample_rate_hz");
  c.cpiSamples = integer(value, "cpi_samples"); c.hopSamples = integer(value, "hop_samples");
  c.fitWindows = integer(value, "fit_windows"); c.jointWindows = integer(value, "joint_windows");
  c.evaluationWindows = integer(value, "evaluation_windows");
  c.planSha256 = string(value, "radar_plan_sha256"); c.generatorSha256 = string(value, "population_sha256");
  c.fitSplitSha256 = string(value, "fit_split_sha256"); c.jointSplitSha256 = string(value, "joint_split_sha256");
  auto& e = c.experiment; auto& t = e.temporal;
  e.selectedBeamProjection = value.HasMember("spatial_policy") &&
    string(value, "spatial_policy") == "canonical-selected-beam-integer-v1";
  require(!value.HasMember("spatial_policy") || e.selectedBeamProjection ||
    string(value, "spatial_policy") == "fixed-projection-v1", "Unknown spatial search policy");
  e.declaredSpatialTrials = integer(value, "spatial_projection_count");
  require(e.selectedBeamProjection || e.declaredSpatialTrials == 1,
    "Fixed projection requires one frozen spatial trial");
  e.upstreamPlanSha256 = c.planSha256; e.anchorChannelId = integer(value, "anchor_channel");
  e.maximumCells = integer(value, "maximum_cells");
  const bool acceleratedCapacity = manifest.HasMember("execution") &&
    (e.selectedBeamProjection || string(member(manifest, "execution"), "range_migration") == "vulkan-fp64-v1") &&
    string(member(manifest, "execution"), "coherent_reduction") == "vulkan-fp64-v1";
  require(e.maximumCells && e.maximumCells <= (acceleratedCapacity ? 1048576u : 65536u),
    "Dense offline search exceeds declared execution-capacity admission");
  e.minimumPilotCoherence = real(value, "minimum_pilot_coherence");
  t.maximumCpis = 8; t.delayMotionBins = t.dopplerMotionBins = 1;
  if (e.selectedBeamProjection) {
    t.delayMotionBins = integer(value, "delay_motion_bins");
    t.dopplerMotionBins = integer(value, "doppler_motion_bins");
    t.beamCount = e.fallbackBeamCount = e.declaredSpatialTrials; e.fallbackBeamTolerance = 0;
  }
  t.refineDopplerPhase = true; t.measureTiming = true;
  t.minimumCoherence = real(value, "minimum_coherence");
  t.delayDriftPerHz = real(value, "delay_drift_per_hz");
  t.interpolateDelay = t.delayDriftPerHz != 0;
  // The retained producer binds these independently of the capture clock.
  // A cropped Doppler axis cannot reconstruct the original local DFT origin.
  t.delaySampleRateHz = integer(value, "delay_sample_rate_hz");
  t.localDftPhaseOriginTwiceSamples = integer64(value, "local_dft_phase_origin_twice_samples");
  require(t.delaySampleRateHz && t.localDftPhaseOriginTwiceSamples,
    "Search requires the processed rate and local DFT phase-origin identity");
  t.cpiHopSeconds = double(c.hopSamples) / c.sampleRateHz;
  t.sourceDomain.enabled = true;
  const auto& minimumDelay = member(value, "minimum_delay");
  require(minimumDelay.IsInt(), "Search minimum delay invalid");
  t.sourceDomain.minimumDelay = minimumDelay.GetInt();
  t.sourceDomain.minimumAbsDopplerHz = real(value, "minimum_abs_doppler_hz");
  const auto& ids = member(value, "channels"); const auto& weights = member(value, "spatial_coefficients");
  const auto& delay = member(value, "delay_axis"); const auto& doppler = member(value, "doppler_axis");
  const auto& rates = member(value, "migration_rates");
  require(ids.IsArray() && weights.IsArray() && delay.IsArray() && doppler.IsArray() &&
    rates.IsArray() && rates.Size() == (e.selectedBeamProjection ? 1u : 3u), "Search axes/projection invalid");
  for (const auto& id : ids.GetArray()) { require(id.IsUint(), "Search channel invalid"); e.channelIds.push_back(id.GetUint()); }
  for (const auto& weight : weights.GetArray()) {
    require(weight.IsArray() && weight.Size() == 2 && weight[0].IsNumber() && weight[1].IsNumber(),
      "Search spatial coefficient invalid"); e.spatialCoefficients.emplace_back(weight[0].GetDouble(), weight[1].GetDouble());
  }
  for (const auto& d : delay.GetArray()) { require(d.IsInt(), "Search delay axis invalid"); c.delay.push_back(d.GetInt()); }
  for (const auto& d : doppler.GetArray()) { require(d.IsNumber(), "Search Doppler axis invalid"); c.doppler.push_back(d.GetDouble()); }
  if (e.selectedBeamProjection) c.rates = {0, 0, 0};
  for (uint32_t i = 0; i < rates.Size(); ++i) { require(rates[i].IsNumber(), "Search migration rate invalid"); c.rates[i] = rates[i].GetDouble(); }
  const auto selectedDelay = std::find_if(c.delay.begin(), c.delay.end(), [&](int d) { return d >= t.sourceDomain.minimumDelay; });
  const auto selectedDoppler = std::find_if(c.doppler.begin(), c.doppler.end(), [&](double d) { return t.sourceDomain.allowsDoppler(d); });
  require(selectedDelay != c.delay.end() && selectedDoppler != c.doppler.end(), "Empty search domain");
  c.column = uint32_t(selectedDelay - c.delay.begin()); c.row = uint32_t(selectedDoppler - c.doppler.begin());
  return c;
}
uint64_t peakResidentBytes() {
#if defined(__unix__) || defined(__APPLE__)
  rusage usage{}; if (getrusage(RUSAGE_SELF, &usage)) throw std::runtime_error("Peak RSS unavailable");
#if defined(__APPLE__)
  return uint64_t(usage.ru_maxrss);
#else
  return uint64_t(usage.ru_maxrss) * 1024;
#endif
#else
  return 0; // Receipt explicitly reports measurement unavailable.
#endif
}
uint64_t availableHostMemoryBytes() {
#if defined(_SC_AVPHYS_PAGES) && defined(_SC_PAGESIZE)
  const long pages = sysconf(_SC_AVPHYS_PAGES), pageSize = sysconf(_SC_PAGESIZE);
  if (pages <= 0 || pageSize <= 0 || uint64_t(pages) > UINT64_MAX / uint64_t(pageSize))
    throw std::invalid_argument("Recorded CPI host-memory capability is unavailable");
  return uint64_t(pages) * uint64_t(pageSize);
#else
  throw std::invalid_argument("Recorded CPI host-memory capability is unavailable");
#endif
}
uint64_t addressSpaceLimitBytes() {
#if defined(__unix__) || defined(__APPLE__)
  rlimit limit{};
  if (getrlimit(RLIMIT_AS, &limit))
    throw std::invalid_argument("Recorded CPI address-space capability is unavailable");
  return limit.rlim_cur == RLIM_INFINITY ? UINT64_MAX : uint64_t(limit.rlim_cur);
#else
  return UINT64_MAX;
#endif
}
struct SearchRun {
  std::vector<integration::coherent_replay::ExperimentReader::RateResult> results;
  uint64_t epoch = 0, first = 0, end = 0, canonicalFirst = 0, canonicalEnd = 0;
  uint64_t frames = 0, sourceBytes = 0, missedCpiDeadlines = 0;
  uint64_t gpuCoherentBanks = 0, cpuCoherentBanks = 0;
  double processingMs = 0, maximumFrameMs = 0, preparationMs = 0, reductionMs = 0;
  double admissionMs = 0, commitMs = 0;
  uint64_t admissionPathChecks = 0, admissionIndexedPaths = 0;
  double observerDecodeMs = 0, observerWorkMs = 0, observerJoinMs = 0, observerDrainMs = 0;
  double noncoherentMs = 0, coherentMs = 0;
  uint64_t maximumPendingExperiments = 0, evidenceDeadlineMisses = 0;
  std::vector<double> frameMilliseconds;
  std::vector<double> evidenceMilliseconds;
  std::vector<blah2::pipeline::RadarFrame::InputProcessingMetrics> canonicalTiming;
  std::string rawWindowHash;
  std::set<std::string> canonicalBackends;
  void measured(Clock::time_point started, const Selector::Contract& contract) {
    const double elapsed = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    processingMs += elapsed; maximumFrameMs = std::max(maximumFrameMs, elapsed); ++frames;
    frameMilliseconds.push_back(elapsed);
    missedCpiDeadlines += elapsed > 1000. * contract.hopSamples / contract.sampleRateHz;
  }
  void accept(std::vector<integration::coherent_replay::ExperimentReader::RateResult> completed) {
    results = std::move(completed);
    for (const auto& rate : results) {
      noncoherentMs += rate.result.noncoherentMilliseconds; coherentMs += rate.result.coherentMilliseconds;
      for (const auto& bank : rate.result.banks) {
        preparationMs += bank.preparationMilliseconds; reductionMs += bank.reductionMilliseconds;
        admissionMs += bank.admissionMilliseconds; commitMs += bank.commitMilliseconds;
        admissionPathChecks += bank.admissionPathChecks; admissionIndexedPaths += bank.admissionIndexedPaths;
        gpuCoherentBanks += bank.ready && bank.gpuReductionExecuted;
        cpuCoherentBanks += bank.ready && !bank.gpuReductionExecuted;
      }
    }
  }
};
// This is a replay configuration adapter only. Geometry/site authority remains
// RecordingReader's externally authenticated acquisition context; all fusion
// and temporal mathematics remain in RadarBank and the existing owners.
void bindSelectedBeamReplay(const Value& input, const std::filesystem::path& root,
    const blah2::RecordingProvenance& provenance, const Selector::Contract& contract,
    blah2::pipeline::RadarConfig& config, blah2::iq::SignalDefinition& definition,
    uint32_t captureRate, uint32_t captureChannels, uint64_t captureFrequency) {
  const auto& pin = member(input, "replay_profile");
  const auto bytes = read(root / string(pin, "path"), 1u << 20);
  require(digest(bytes) == string(pin, "sha256"), "Recorded processing profile SHA256 differs");
  rapidjson::Document profile;
  profile.Parse<rapidjson::kParseFullPrecisionFlag | rapidjson::kParseIterativeFlag>(bytes.data(), bytes.size());
  require(!profile.HasParseError() && profile.IsObject(), "Recorded processing profile invalid"); uniqueFields(profile);
  require(string(profile, "schema") == "vectorwarp-replay-profile-v2" && boolean(profile, "configuration_complete"),
    "Selected-beam replay requires a complete frozen processing profile");
  const auto& capture = member(profile, "capture"); const auto& process = member(profile, "process");
  const auto& roles = provenance.acquisitionContext;
  require(integer(capture, "sample_rate_hz") == captureRate && integer(capture, "channel_count") == captureChannels &&
    integer64(capture, "frequency_hz") == captureFrequency && roles.coherent && roles.geometryConfirmed &&
    provenance.geographicSitesAvailable && roles.manifoldSha256.empty(),
    "Selected-beam profile requires authenticated coherent geometry/sites and no undeclared measured manifold");
  const auto& ambiguity = member(process, "ambiguity"); const auto& clutter = member(process, "clutter");
  require(real(member(process, "data"), "cpi") == config.cpiSeconds &&
    signedInteger(ambiguity, "delayMin") == config.delayMin && signedInteger(ambiguity, "delayMax") == config.delayMax &&
    signedInteger(ambiguity, "dopplerMin") == config.dopplerMin && signedInteger(ambiguity, "dopplerMax") == config.dopplerMax &&
    boolean(clutter, "enable") == config.stages.clutter && signedInteger(clutter, "delayMin") == config.clutterDelayMin &&
    signedInteger(clutter, "delayMax") == config.clutterDelayMax,
    "Selected-beam replay requires the entire frozen CAF/clutter domain without cropping");
  const auto& reference = member(process, "reference_synthesis");
  const auto& referenceIds = member(reference, "channels"); const auto& surveillanceIds = member(capture, "surveillance_channels");
  require(string(reference, "mode") == roles.referenceMode && referenceIds.IsArray() && surveillanceIds.IsArray() &&
    referenceIds.Size() == roles.referenceChannels.size() && surveillanceIds.Size() == roles.surveillanceChannels.size(),
    "Selected-beam reference/channel topology differs from acquisition");
  for (size_t i = 0; i < roles.referenceChannels.size(); ++i)
    require(referenceIds[rapidjson::SizeType(i)].IsUint() && referenceIds[rapidjson::SizeType(i)].GetUint() == roles.referenceChannels[i],
      "Selected-beam reference mapping differs");
  for (size_t i = 0; i < roles.surveillanceChannels.size(); ++i)
    require(surveillanceIds[rapidjson::SizeType(i)].IsUint() && surveillanceIds[rapidjson::SizeType(i)].GetUint() == roles.surveillanceChannels[i],
      "Selected-beam surveillance mapping differs");
  require(integer(reference, "analysis_samples") == config.reference.analysisSamples &&
    integer(reference, "analysis_interval") == config.reference.analysisInterval &&
    integer(reference, "power_iterations") == config.reference.powerIterations &&
    real(reference, "covariance_smoothing") == config.reference.covarianceSmoothing &&
    real(reference, "diagonal_loading") == config.reference.diagonalLoading &&
    !boolean(reference, "target_protection_enabled"), "Selected-beam reference processing differs");
  const auto& fusion = member(process, "surveillance_fusion");
  config.advanced.surveillanceFusionMode = string(fusion, "mode");
  require(config.advanced.surveillanceFusionMode == "coherent_beam_bank" ||
    config.advanced.surveillanceFusionMode == "noise_whitened_beam_bank", "Profile does not select coherent beam fusion");
  const uint32_t beams = integer(fusion, "beams");
  require(beams == contract.experiment.declaredSpatialTrials && real(fusion, "effective_beam_trials") >= 1 &&
    real(fusion, "effective_beam_trials") <= beams, "Selected-beam spatial search exposure differs");
  rapidjson::Document geometry, sites;
  geometry.Parse<rapidjson::kParseFullPrecisionFlag>(roles.geometryJson.c_str());
  sites.Parse<rapidjson::kParseFullPrecisionFlag>(roles.geographicSitesJson.c_str());
  require(!geometry.HasParseError() && !sites.HasParseError() && string(geometry, "units") == "m" &&
    string(geometry, "coordinate_frame") == "array_xy_right_handed", "Authenticated array geometry cannot be represented");
  CoherentBeamBank::Config spatial; spatial.frequencyHz = definition.frequencyHz; spatial.beams = beams;
  spatial.directPathNullDb = real(fusion, "direct_path_null_db");
  const auto& elements = member(geometry, "elements"); require(elements.IsArray(), "Recorded array elements invalid");
  std::map<uint32_t, std::array<double, 3>> positions;
  for (const auto& element : elements.GetArray()) {
    const auto& coordinates = member(element, "position");
    require(coordinates.IsArray() && coordinates.Size() == 3, "Recorded array position invalid");
    std::array<double, 3> position{};
    for (uint32_t axis = 0; axis < 3; ++axis) {
      require(coordinates[axis].IsNumber() && std::isfinite(coordinates[axis].GetDouble()), "Recorded position is not finite");
      position[axis] = coordinates[axis].GetDouble();
    }
    require(positions.emplace(integer(element, "daq_channel"), position).second, "Recorded array channel duplicates");
  }
  for (uint32_t channel : roles.surveillanceChannels) {
    require(positions.count(channel), "Recorded array channel position absent"); spatial.positionsM.push_back(positions.at(channel));
  }
  const auto site = [&](const Value& value) { return std::array<double, 3>{real(value, "latitude"), real(value, "longitude"), real(value, "altitude")}; };
  config.manifoldIdentity.receiverLocation = site(member(sites, "rx"));
  const auto& illuminators = member(sites, "illuminators");
  if (illuminators.HasMember(definition.id.c_str())) {
    const auto& lane = illuminators[definition.id.c_str()];
    require(integer64(lane, "frequencyHz") == definition.frequencyHz, "Recorded transmitter frequency differs");
    definition.transmitterLocation = site(member(lane, "transmitter"));
  } else definition.transmitterLocation = site(member(sites, "tx"));
  config.manifoldIdentity.xAxisBearingDeg = real(geometry, "x_axis_bearing_deg_true");
  config.manifoldIdentity.channelMapping = roles.surveillanceChannels;
  config.manifoldIdentity.positionsM = spatial.positionsM;
  const auto& requestedGains = provenance.requested_gains_for_manifold();
  for (uint32_t channel : roles.surveillanceChannels) {
    require(channel < requestedGains.size(), "Recorded requested channel gain absent");
    config.manifoldIdentity.requestedGainDb.push_back(requestedGains[channel]);
  }
  config.coherentFusion = std::move(spatial);
  require(config.accelerationMode == "gpu-resident" && string(geometry, "shape") == "regular_polygon",
    "Selected-beam recorded replay requires explicit resident execution and representable geometry");
  config.residentProductTemplate.emplace();
  config.residentProductTemplate->fusion = blah2::pipeline::resolveResidentFusion(*config.coherentFusion,
    config.advanced.surveillanceFusionMode == "noise_whitened_beam_bank" ?
      blah2::resident::FusionMode::noiseWhitenedRegularPolygon : blah2::resident::FusionMode::coherentRegularPolygon);
  const auto& detection = member(process, "detection"); const auto& tbd = member(detection, "track_before_detect");
  const auto& temporal = contract.experiment.temporal;
  require(boolean(tbd, "enable") && integer(tbd, "max_cpis") == 8 &&
    integer(tbd, "delay_motion_bins") == temporal.delayMotionBins && integer(tbd, "doppler_motion_bins") == temporal.dopplerMotionBins &&
    signedInteger(detection, "minDelay") == temporal.sourceDomain.minimumDelay &&
    real(detection, "minDoppler") == temporal.sourceDomain.minimumAbsDopplerHz,
    "Selected-beam temporal search differs from frozen profile");
  // The sole declared candidate difference: integer-only motion after beam
  // maximum. Never silently inherit the profile's fractional-delay setting.
  require(string(member(input, "replay_profile"), "motion_policy") == "integer-only-after-cellwise-beam-max-v1",
    "Selected-beam replay requires explicit integer-only candidate admission");
  require(contract.experiment.migrationRates.empty() &&
    contract.experiment.spatialCoefficients.empty(),
    "Selected-beam projection-only replay forbids migration and spatial coefficients");
  // The selected projection adapter has no normal map consumer.  Avoid
  // allocating or publishing the optional reference-spectrum diagnostic just
  // because the recorded production preset had it enabled.
  config.referenceSpectrumBandwidthHz.reset();
  config.nativeCafSelectedProjectionOnly = true;
  config.advanced.trackBeforeDetect = true; config.advanced.detectorIntegrationCpis = 8;
  config.advanced.detectorIntegrationMotionBins = track_before_detect::encodeMotionBins(
    temporal.delayMotionBins, temporal.dopplerMotionBins, false);
  config.minimumDelay = temporal.sourceDomain.minimumDelay; config.minimumDopplerHz = temporal.sourceDomain.minimumAbsDopplerHz;
}
// RecordingReader owns format/provenance; RadarBank owns all frontend/reference/
// clutter/CAF math. The observer is pre-temporal and never runs a second tracker.
SearchRun recordingWindow(const Value& manifest, const Value& entry, const Selector::Contract& contract,
    const std::filesystem::path& root, std::set<std::string>& rawHashes,
    Clock::time_point began, double maximumSeconds, const Execution& execution,
    bool describe = false, bool reportProgress = false) {
  namespace replay = integration::coherent_replay;
  const auto& input = member(entry, "recording"); const auto& p = member(manifest, "native_pipeline");
  const auto path = root / string(input, "path");
  blah2::ReplayOptions options;
  options.channels = integer(p, "capture_channels");
  options.sampleRate = integer(p, "capture_sample_rate_hz");
  options.frequency = integer(p, "capture_frequency_hz");
  options.expectedRecordingSha256 = string(input, "sha256");
  options.expectedAcquisitionSha256 = string(input, "acquisition_sha256");
  hashBytes(options.expectedRecordingSha256); hashBytes(options.expectedAcquisitionSha256);
  blah2::RecordingReader recording(path, options);
  const auto& metadata = recording.metadata(); const auto& provenance = recording.provenance();
  require(provenance.acquisitionIntegrityValid && provenance.acquisitionHashTrusted &&
    provenance.sourceSampleAvailable && provenance.epoch && metadata.channels && metadata.channels <= 8 &&
    metadata.sampleRate && contract.sampleRateHz && metadata.sampleRate % contract.sampleRateHz == 0 &&
    contract.hopSamples == contract.cpiSamples, "Recording lacks authenticated continuous nonoverlapping sample support");
  const auto& roles = provenance.acquisitionContext;
  require((roles.referenceMode == "dedicated" || roles.referenceMode == "array_eigenbeam") &&
    !roles.referenceChannels.empty() && roles.surveillanceChannels == contract.experiment.channelIds,
    "Recorded channel topology differs from search contract");
  const uint32_t ratio = metadata.sampleRate / contract.sampleRateHz;
  const uint64_t width = uint64_t(contract.cpiSamples) * ratio, offset = integer64(input, "first_sample_offset");
  const auto memory = integration::recorded_cpi::admit(metadata.channels, metadata.sampleRate,
    contract.sampleRateHz, contract.cpiSamples, integer64(p, "raw_cpi_memory_budget_bytes"),
    availableHostMemoryBytes(), addressSpaceLimitBytes());
  require(width && memory.rawBytes == width * metadata.channels * sizeof(std::complex<float>) &&
    offset <= metadata.samples && width <= (metadata.samples - offset) / (describe ? 1 : 9) &&
    provenance.sourceFirstSample <= UINT64_MAX - offset &&
    provenance.sourceFirstSample + offset <= UINT64_MAX - 9 * width,
    "Recording search range exceeds its support or memory bound");
  const bool channelized = boolean(p, "channelized");
  blah2::iq::SignalDefinition definition{string(p, "illuminator_id"), integer64(p, "frequency_hz"),
    integer(p, "occupied_bandwidth_hz"), contract.sampleRateHz, integer(p, "taps_per_phase")};
  definition.standard = string(p, "standard"); definition.atscReferenceMode = string(p, "atsc_reference_mode");
  definition.frontendPlan = std::make_shared<const blah2::iq::FrontendPlan>(metadata.frequency,
    metadata.sampleRate, metadata.channels, definition, channelized, roles.referenceChannels, roles.surveillanceChannels);
  blah2::pipeline::RadarConfig config;
  config.offlineReplay = true; config.accelerationMode = execution.canonical; config.workers = config.laneWorkers = 1;
  if (config.accelerationMode == "gpu-resident")
    config.accelerationDevice = blah2::selectResidentGpuDevice(
      blah2::queryGpuDriverStatus(), execution.canonicalDevice);
  config.stages = {boolean(p, "clutter_enabled"), false, false};
  config.cpiSeconds = double(contract.cpiSamples) / contract.sampleRateHz;
  config.delayMin = signedInteger(p, "delay_min"); config.delayMax = signedInteger(p, "delay_max");
  config.dopplerMin = signedInteger(p, "doppler_min_hz"); config.dopplerMax = signedInteger(p, "doppler_max_hz");
  config.clutterDelayMin = signedInteger(p, "clutter_delay_min"); config.clutterDelayMax = signedInteger(p, "clutter_delay_max");
  config.arrayReference = roles.referenceMode == "array_eigenbeam";
  config.referenceChannels = roles.referenceChannels; config.referenceChannel = roles.referenceChannels.front();
  config.surveillanceChannels = roles.surveillanceChannels;
  config.referenceSpectrumBandwidthHz = real(p, "reference_spectrum_bandwidth_hz");
  const auto& reference = member(p, "reference");
  config.reference.analysisSamples = integer(reference, "analysis_samples");
  config.reference.analysisInterval = integer(reference, "analysis_interval");
  config.reference.powerIterations = integer(reference, "power_iterations");
  config.reference.covarianceSmoothing = real(reference, "covariance_smoothing");
  config.reference.diagonalLoading = real(reference, "diagonal_loading");
  if (contract.experiment.selectedBeamProjection)
    bindSelectedBeamReplay(input, root, provenance, contract, config, definition,
      metadata.sampleRate, metadata.channels, metadata.frequency);
  std::vector<blah2::iq::SignalDefinition> definitions{definition};
  blah2::pipeline::RadarBank bank(metadata.sampleRate, metadata.channels, definitions, config);
  std::unique_ptr<blah2::channelizer::IlluminatorChannelizerBank> channelizer;
  if (channelized) channelizer = std::make_unique<blah2::channelizer::IlluminatorChannelizerBank>(
    metadata.frequency, metadata.sampleRate, metadata.channels, definitions);
  auto request = contract.experiment;
  if (!request.selectedBeamProjection) request.migrationRates.assign(contract.rates.begin(), contract.rates.end());
  replay::ExperimentReader experiment(request, execution.reduction, execution.migration); SearchRun run; run.epoch = provenance.epoch;
  run.first = provenance.sourceFirstSample + offset; run.end = run.first + (describe ? 1 : 9) * width;
  std::unique_ptr<replay::OrderedRecordingExperiment> ordered;
  if (!describe) ordered = std::make_unique<replay::OrderedRecordingExperiment>(experiment,
    [&](std::vector<replay::ExperimentReader::RateResult> completed, const replay::OrderedRecordingExperiment::Timing& timing) {
      run.accept(std::move(completed));
      run.observerDecodeMs += timing.decodeMilliseconds; run.observerWorkMs += timing.workMilliseconds;
      run.evidenceMilliseconds.push_back(timing.evidenceLatencyMilliseconds);
      run.evidenceDeadlineMisses += timing.evidenceLatencyMilliseconds > 1000. * contract.hopSamples / contract.sampleRateHz;
    });
  Clock::time_point cpiStarted;
  uint32_t observed = 0;
  bank.setNativeCafObserver([&](const blah2::pipeline::NativeCafView& view) {
    ++observed;
    require(!contract.experiment.selectedBeamProjection ||
      view.processingBackendIdentity.rfind("canonical-caf-v1:vulkan-resident:", 0) == 0,
      "Selected-beam recorded replay refuses a nonresident fallback");
    run.canonicalBackends.insert(view.processingBackendIdentity);
    const auto lineage = replay::canonicalRetainedLineage(view, provenance, replay::RetainedLineage::Representation::complexFloat64);
    if (describe) {
      rapidjson::StringBuffer b; rapidjson::Writer<rapidjson::StringBuffer> writer(b);
      writer.StartObject(); writer.Key("radar_plan_sha256"); writer.String(digest(view.resolvedProductPlan).c_str());
      writer.Key("radar_plan"); writer.String(view.resolvedProductPlan.c_str());
      writer.Key("frontend_plan_sha256"); writer.String(digest(view.resolvedFrontendPlan).c_str());
      writer.Key("delay_drift_per_hz"); writer.Double(0); // Integration motion=0 in this explicit offline plan.
      writer.Key("delay_axis"); writer.StartArray();
      const auto& delay = view.fused->delay;
      uint32_t firstColumn = 0, columns = uint32_t(delay.size()); uint64_t migrationWork = 0;
      if (!contract.experiment.selectedBeamProjection) {
        const auto geometry = integration::RangeMigrationReplay::process(*view.maps.front(), view.sampleRateHz,
          view.correlationSamples, std::vector<double>(contract.rates.begin(), contract.rates.end()), execution.migration);
        firstColumn = geometry.firstColumn; columns = geometry.columns; migrationWork = geometry.complexMacBound * view.maps.size();
      }
      for (size_t i = firstColumn; i < firstColumn + columns; ++i) writer.Int(delay[i]);
      writer.EndArray(); writer.Key("doppler_axis"); writer.StartArray();
      for (double d : view.fused->doppler) writer.Double(d);
      writer.EndArray(); writer.Key("migration_complex_mac_bound_per_cpi"); writer.Uint64(migrationWork);
      writer.Key("selected_complex_available"); writer.Bool(bool(view.selectedComplex));
      writer.Key("pilot_available"); writer.Bool(bool(view.directPathPilot));
      writer.Key("synchronized_channels"); writer.Bool(lineage.synchronizedChannels);
      writer.EndObject(); std::cout << b.GetString() << '\n'; return;
    }
    replay::Sidecar source; source.captureEpoch = provenance.epoch; source.gainCalibrationEpoch = provenance.epoch;
    source.firstSample = view.captureFirstSample; source.endSample = view.captureEndSample;
    source.sampleRateHz = metadata.sampleRate; source.tuningHz = metadata.frequency;
    source.actualGainDb = provenance.perChannelGainDb;
    source.sourceHash = hashBytes(provenance.recordingSha256); source.rfHash = hashBytes(provenance.acquisitionSha256);
    source.identity.logicalFrame = source.identity.generation = source.identity.consumedSequence = view.publicationSequence;
    // No resident snapshot/config/backend identity is manufactured for IQ files.
    ordered->admit(view, std::move(source), provenance, cpiStarted);
    if (observed == 2) run.canonicalFirst = lineage.canonicalFirstSample;
    run.canonicalEnd = lineage.canonicalEndSample;
  });
  // Replay enters the same privately qualified, reset pipeline as live IQ.
  // Installing the observer first also proves startup cannot leak synthetic CAFs.
  bank.prepareStartup();
  require(observed == 0, "Private startup leaked a CAF into recorded evidence");
  recording.seek(offset); blah2::IqBlock pending; size_t consumed = 0; blah2::Sha256 rawWindowHash;
  for (uint32_t frame = 0; frame < (describe ? 1u : 9u); ++frame) {
    require(std::chrono::duration<double>(Clock::now() - began).count() < maximumSeconds,
      "Offline search exceeded its declared runtime budget");
    blah2::IqBlock raw(metadata.channels, std::vector<std::complex<float>>(width)); size_t filled = 0;
    while (filled < width) {
      if (pending.empty() || consumed == pending.front().size()) {
        require(recording.read(pending) && pending.size() == metadata.channels && !pending.front().empty(),
          "Recording ended before the frozen search window"); consumed = 0;
      }
      const auto count = std::min<size_t>(width - filled, pending.front().size() - consumed);
      for (size_t channel = 0; channel < raw.size(); ++channel) {
        require(pending[channel].size() == pending.front().size(), "Recording channel support differs");
        std::copy_n(pending[channel].begin() + consumed, count, raw[channel].begin() + filled);
      }
      consumed += count; filled += count;
    }
    blah2::Sha256 frameHash;
    for (const auto& channel : raw) frameHash.update(channel.data(), channel.size() * sizeof(channel.front()));
    const auto rawHash = frameHash.finish(); require(rawHashes.insert(rawHash).second, "Search reuses normalized retained IQ bytes");
    rawWindowHash.update(rawHash.data(), rawHash.size()); run.sourceBytes += width * metadata.channels * sizeof(std::complex<float>);
    const auto started = cpiStarted = Clock::now(); const uint64_t first = run.first + frame * width;
    std::vector<blah2::iq::SignalBlock> signals;
    if (channelizer) signals = channelizer->process(raw, first);
    else signals.push_back({definition.id, definition.frequencyHz, {std::move(raw), first, true, 1, 0}, definition.frontendPlan});
    const auto output = bank.process(std::move(signals), blah2::pipeline::LiveTemporalIdentity{
      0, provenance.epoch, true, provenance.perChannelGainDb, frame + 1u, 0,
      std::array<uint64_t, 2>{first, first + width}});
    require(output.size() == 1, "Recording CPI canonical publication count differs");
    run.canonicalTiming.push_back(output.front().inputProcessing);
    require(observed == frame + 1, "Recording CPI did not produce exactly one canonical CAF");
    run.measured(started, contract);
    if (reportProgress)
      std::cerr << "full-search-cpi=" << frame + 1 << " processing_ms=" << run.frameMilliseconds.back()
        << " cumulative_ms=" << run.processingMs << " phase_preparation_ms=" << run.preparationMs
        << " phase_reduction_ms=" << run.reductionMs
        << " resident_worker_ms=" << output.front().inputProcessing.resident.workerEnvelopeMs
        << " native_observer_ms=" << output.front().inputProcessing.nativeObserverMs
        << " pilot_ms=" << output.front().inputProcessing.resident.pilotMs
        << " prepared_wait_ms=" << output.front().inputProcessing.resident.preparedWaitMs
        << " peak_rss_bytes=" << peakResidentBytes() << '\n';
  }
  if (ordered) {
    const auto beganDrain = Clock::now(); ordered->finish();
    run.observerDrainMs = std::chrono::duration<double, std::milli>(Clock::now() - beganDrain).count();
    run.processingMs += run.observerDrainMs;
    run.observerJoinMs = ordered->statistics().joinMilliseconds;
    run.maximumPendingExperiments = ordered->statistics().maximumPending;
    require(ordered->statistics().admitted == run.frames && ordered->statistics().completed == run.frames,
      "Offline experiment window was not completely drained");
  }
  run.rawWindowHash = rawWindowHash.finish(); return run;
}
// One bounded offline transaction. All labels are read ONLY after selection;
// neither canonical replay nor the selector receives target/truth coordinates.
int calibrateSearch(const char* manifestPath, const char* expectedHash, const char* receiptPath, const char* executable,
    bool benchmark = false) {
  namespace replay = integration::coherent_replay;
  require(!std::filesystem::exists(receiptPath), "Search receipt already exists");
  const auto bytes = read(manifestPath, 32u << 20);
  require(digest(bytes) == expectedHash, "Search manifest SHA256 differs");
  rapidjson::Document manifest; manifest.Parse<rapidjson::kParseFullPrecisionFlag | rapidjson::kParseIterativeFlag>(bytes.data(), bytes.size());
  require(!manifest.HasParseError() && manifest.IsObject(), "Search manifest JSON invalid"); uniqueFields(manifest);
  const auto contract = searchContract(manifest); Selector selector(contract); Execution execution(manifest);
  const auto& windows = member(manifest, "windows");
  require(windows.IsArray() && windows.Size() <= 2048 && (benchmark ? windows.Size() > 0 && windows.Size() <= 2 : windows.Size() ==
    uint64_t(contract.fitWindows) + contract.jointWindows + contract.evaluationWindows),
    "Search manifest window count invalid");
  const auto splitHash = [&](const char* split) {
    rapidjson::StringBuffer b; rapidjson::Writer<rapidjson::StringBuffer> writer(b); writer.StartArray();
    for (const auto& entry : windows.GetArray()) if (string(entry, "split") == split) entry.Accept(writer);
    writer.EndArray(); return digest({b.GetString(), b.GetSize()});
  };
  require(benchmark || (splitHash("fit") == contract.fitSplitSha256 && splitHash("joint") == contract.jointSplitSha256),
    "Search split content differs from its declared hash");
  std::set<std::string> reservedGroups, usedGroups;
  if (!benchmark) {
    const auto& reserved = member(manifest, "reserved_independence_groups");
    require(reserved.IsArray(), "Reserved holdout group list invalid");
    for (const auto& group : reserved.GetArray()) {
      require(group.IsString(), "Reserved holdout group invalid");
      hashBytes(group.GetString()); require(reservedGroups.insert(group.GetString()).second, "Duplicate reserved holdout group");
    }
    rapidjson::StringBuffer population; rapidjson::Writer<rapidjson::StringBuffer> writer(population);
    windows.Accept(writer);
    require(digest({population.GetString(), population.GetSize()}) == contract.generatorSha256,
      "Frozen window population hash differs");
    // Validate every split before touching IQ. Group identities are an explicit
    // pre-frozen pass/event ledger, never inputs to radar inference.
    for (const auto& entry : windows.GetArray()) {
      const auto& groups = member(entry, "independence_groups");
      require(groups.IsArray() && !groups.Empty(), "Independent pass/event groups missing");
      for (const auto& group : groups.GetArray()) {
        require(group.IsString(), "Independent pass/event group invalid"); hashBytes(group.GetString());
        require(!reservedGroups.count(group.GetString()) && usedGroups.insert(group.GetString()).second,
          "Search reuses a pass/event group or overlaps the reserved holdout");
      }
    }
  }
  const double maximumSeconds = real(manifest, "maximum_seconds");
  require(maximumSeconds > 0 && maximumSeconds <= 1800, "Search runtime bound invalid");
  const auto began = Clock::now(); const auto root = std::filesystem::absolute(manifestPath).parent_path();
  std::map<uint64_t, std::map<uint64_t, uint64_t>> rawWindows;
  std::set<std::string> rawHashes;
  uint32_t nullCount = 0, weakCount = 0, candidateFalse = 0, ncFalse = 0,
    candidateRecovered = 0, ncRecovered = 0, candidateOnly = 0, ncOnly = 0;
  double processingMs = 0, maximumFrameMs = 0, preparationMs = 0, reductionMs = 0;
  double admissionMs = 0, commitMs = 0;
  uint64_t admissionPathChecks = 0, admissionIndexedPaths = 0;
  double observerDecodeMs = 0, observerWorkMs = 0, observerJoinMs = 0, observerDrainMs = 0;
  double noncoherentMs = 0, coherentMs = 0;
  uint64_t maximumPendingExperiments = 0, evidenceDeadlineMisses = 0;
  std::vector<double> frameMilliseconds;
  std::vector<double> evidenceMilliseconds;
  std::vector<blah2::pipeline::RadarFrame::InputProcessingMetrics> canonicalTiming;
  uint64_t frames = 0, missedCpiDeadlines = 0, sourceBytes = 0, gpuCoherentBanks = 0, cpuCoherentBanks = 0;
  rapidjson::StringBuffer body; rapidjson::Writer<rapidjson::StringBuffer> w(body);
  const auto text = [&](const char* key, const std::string& value) { w.Key(key); w.String(value.c_str()); };
  w.StartObject(); text("schema", "vectorwarp-coherent-full-search-evaluation-v1");
  w.Key("performance_only"); w.Bool(benchmark);
  text("manifest_sha256", expectedHash); text("selector_contract_sha256", selector.contractSha256());
  text("executable_sha256", digest(read(std::filesystem::absolute(executable), 128u << 20)));
  text("scope", "offline-retained-IQ full-domain maximum; no tracker or production qualification");
  text("search_policy", contract.experiment.selectedBeamProjection ?
    "canonical selected complex beam; charge all upstream beams; known identical beam on integer paths; all source-domain cells x paths x residual phases x depths; row-major ties" :
    "one fixed spatial projection; all source-domain cells; rates x paths x residual phases x depths; row-major ties");
  text("matched_nc_definition", contract.experiment.selectedBeamProjection ?
    "same canonical selected beam, exact beam-consistency, integer 2/4/8 motion banks, source cells and IQ windows; fractional migration refused" :
    "same frozen spatial projection, migration, 2/4/8 motion banks, cells and IQ windows; not the live multibeam baseline");
  w.Key("upstream_spatial_trials"); w.Uint(contract.experiment.declaredSpatialTrials);
  w.Key("complex_projections_reduced_per_rate"); w.Uint(1);
  w.Key("motion_paths_per_depth"); w.Uint64(selector.motionTrials());
  w.Key("search_cells"); w.Uint64(selector.searchCells());
  w.Key("declared_selector_trials_per_window"); w.Uint64(selector.declaredTrials());
  w.Key("declared_nc_trials_per_window"); w.Uint64(selector.declaredNcTrials());
  w.Key("coherent_phase_path_sample_upper_bound_per_window");
  w.Uint64(uint64_t(contract.delay.size()) * contract.doppler.size() * selector.activeRates() * selector.motionTrials() *
    (8 * 2 * 4 + 6 * 4 * 8 + 2 * 8 * 16)); // Nine input CPIs, including bootstrap.
  w.Key("alpha"); w.Double(contract.alpha); w.Key("windows"); w.StartArray();
  for (uint32_t index = 0; index < windows.Size(); ++index) {
    const auto& entry = windows[index]; const auto split = string(entry, "split");
    require(benchmark ? split == "benchmark" : index < contract.fitWindows ? split == "fit" :
      index < contract.fitWindows + contract.jointWindows ? split == "joint" : split == "null" || split == "weak",
      "Search split ordering differs from frozen contract");
    require(entry.HasMember("recording") != entry.HasMember("frames"), "Search window requires exactly one ingress");
    SearchRun run;
    if (entry.HasMember("recording"))
      run = recordingWindow(manifest, entry, contract, root, rawHashes, began, maximumSeconds, execution, false, benchmark);
    else {
    const auto& paths = member(entry, "frames");
    require(paths.IsArray() && paths.Size() == 9, "Each search window requires one bootstrap and eight CPIs");
    require(!contract.experiment.selectedBeamProjection, "Selected beam requires canonical recording ingress, not a resident snapshot");
    auto request = contract.experiment; request.migrationRates.assign(contract.rates.begin(), contract.rates.end());
    replay::ExperimentReader reader(request, execution.reduction, execution.migration);
    uint64_t epoch = 0, first = 0, previous = 0, end = 0, previousSequence = 0;
    blah2::Sha256 rawWindowHash;
    for (uint32_t frame = 0; frame < 9; ++frame) {
      require(std::chrono::duration<double>(Clock::now() - began).count() < maximumSeconds,
        "Offline search exceeded its declared runtime budget");
      const auto path = root / string(paths[frame], "path");
      const auto snapshot = read(path, 128u << 20);
      const auto sidecar = read(replay::sidecarPath(path), replay::retainedSidecarBytes);
      require(digest(snapshot) == string(paths[frame], "sha256") &&
        digest(sidecar) == string(paths[frame], "sidecar_sha256"), "Retained search snapshot/sidecar SHA256 differs");
      const auto input = replay::decodeValidatedSnapshot(
        reinterpret_cast<const uint8_t*>(snapshot.data()), snapshot.size(),
        reinterpret_cast<const uint8_t*>(sidecar.data()), sidecar.size());
      const auto& identity = input.sidecar;
      require(identity.sampleRateHz == contract.sampleRateHz && identity.endSample > identity.firstSample &&
        identity.endSample - identity.firstSample == contract.cpiSamples &&
        (frame == 0 || (identity.captureEpoch == epoch && identity.firstSample == previous + contract.hopSamples &&
          identity.identity.logicalFrame == previousSequence + 1)), "Retained search window lineage changed");
      if (!frame) { epoch = identity.captureEpoch; first = identity.firstSample; }
      previous = identity.firstSample; end = identity.endSample; previousSequence = identity.identity.logicalFrame;
      require(rawHashes.insert(integration::DirectPathCoherentExperiment::planSha256(identity.identity.rawIqHash)).second,
        "Calibration/evaluation reuses retained raw IQ bytes");
      rawWindowHash.update(identity.identity.rawIqHash.data(), identity.identity.rawIqHash.size());
      run.sourceBytes += snapshot.size() + sidecar.size();
      const auto started = Clock::now(); run.accept(reader.appendAll(input)); run.measured(started, contract);
    }
    run.epoch = epoch; run.first = first; run.end = end;
    run.canonicalFirst = first + contract.hopSamples; run.canonicalEnd = end;
    run.rawWindowHash = rawWindowHash.finish();
    }
    processingMs += run.processingMs; maximumFrameMs = std::max(maximumFrameMs, run.maximumFrameMs);
    frames += run.frames; missedCpiDeadlines += run.missedCpiDeadlines; sourceBytes += run.sourceBytes;
    gpuCoherentBanks += run.gpuCoherentBanks; cpuCoherentBanks += run.cpuCoherentBanks;
    preparationMs += run.preparationMs; reductionMs += run.reductionMs;
    admissionMs += run.admissionMs; commitMs += run.commitMs;
    admissionPathChecks += run.admissionPathChecks; admissionIndexedPaths += run.admissionIndexedPaths;
    observerDecodeMs += run.observerDecodeMs; observerWorkMs += run.observerWorkMs;
    noncoherentMs += run.noncoherentMs; coherentMs += run.coherentMs;
    observerJoinMs += run.observerJoinMs; observerDrainMs += run.observerDrainMs;
    maximumPendingExperiments = std::max(maximumPendingExperiments, run.maximumPendingExperiments);
    evidenceDeadlineMisses += run.evidenceDeadlineMisses;
    evidenceMilliseconds.insert(evidenceMilliseconds.end(), run.evidenceMilliseconds.begin(), run.evidenceMilliseconds.end());
    frameMilliseconds.insert(frameMilliseconds.end(), run.frameMilliseconds.begin(), run.frameMilliseconds.end());
    canonicalTiming.insert(canonicalTiming.end(), run.canonicalTiming.begin(), run.canonicalTiming.end());
    auto& intervals = rawWindows[run.epoch]; const auto next = intervals.lower_bound(run.first);
    require((next == intervals.end() || next->first >= run.end) &&
      (next == intervals.begin() || std::prev(next)->second <= run.first),
      "Search windows overlap including bootstrap IQ"); intervals.emplace(run.first, run.end);
    const auto& results = run.results;
    require(results.size() == selector.activeRates(), "Declared search rate family missing");
    const std::array<const integration::DirectPathCoherentExperiment::Result*, 3> views{
      &results[0].result, selector.activeRates() > 1 ? &results[1].result : nullptr,
      selector.activeRates() > 1 ? &results[2].result : nullptr};
    const auto observation = selector.readout(views, {run.epoch, run.canonicalFirst, run.canonicalEnd}, selector.contractSha256());
    w.StartObject(); w.Key("index"); w.Uint(index); text("split", split); text("raw_iq_window_sha256", run.rawWindowHash);
    if (contract.experiment.selectedBeamProjection) {
      const auto& profile = member(member(entry, "recording"), "replay_profile");
      text("replay_profile_sha256", string(profile, "sha256"));
      text("candidate_motion_policy", string(profile, "motion_policy"));
    }
    text("iq_digest_encoding", entry.HasMember("recording") ? "channel-major native complex-float32 bytes; ASCII per-CPI digest concatenation" : "resident raw-IQ block hash concatenation");
    text("capture_epoch", std::to_string(run.epoch)); text("first_sample_including_bootstrap", std::to_string(run.first));
    text("end_sample", std::to_string(run.end));
    w.Key("canonical_backend_identities"); w.StartArray();
    for (const auto& identity : run.canonicalBackends) w.String(identity.c_str());
    w.EndArray();
    if (benchmark) {
      w.Key("available_families"); w.Uint(uint32_t(std::count_if(observation.families.begin(), observation.families.end(),
        [](const auto& family) { return family.available; })));
      w.Key("valid_cells_per_family"); w.StartArray();
      for (const auto& family : observation.families) w.Uint64(family.validCells);
      w.EndArray();
    }
    else if (split == "fit") { selector.addFit(observation); if (index + 1 == contract.fitWindows) selector.freezeFit(); }
    else if (split == "joint") { selector.addJoint(observation);
      if (index + 1 == contract.fitWindows + contract.jointWindows) selector.freezeJoint(); }
    else {
      const auto decision = selector.evaluate(observation);
      w.Key("candidate_p"); w.Double(decision.candidateP); w.Key("nc_p"); w.Double(decision.noncoherentP);
      w.Key("candidate_detected"); w.Bool(decision.candidateDetected); w.Key("nc_detected"); w.Bool(decision.noncoherentDetected);
      w.Key("available_trial_upper_bound"); w.Uint64(decision.availableBankTrialUpperBound);
      bool candidateHit = false, ncHit = false;
      if (split == "null") { ++nullCount; candidateFalse += decision.candidateDetected; ncFalse += decision.noncoherentDetected; }
      else {
        ++weakCount; const auto& label = member(entry, "evaluation_target");
        const double delay = real(label, "delay_samples"), doppler = real(label, "doppler_hz"),
          delayTolerance = real(label, "delay_tolerance"), dopplerTolerance = real(label, "doppler_tolerance_hz");
        require(delayTolerance >= 0 && dopplerTolerance >= 0, "Evaluation target tolerance invalid");
        const auto hit = [&](const Selector::Winner& winner) { return winner.available &&
          std::abs(winner.family.delay - delay) <= delayTolerance &&
          std::abs(winner.family.dopplerHz + winner.family.phaseOffsetHz - doppler) <= dopplerTolerance; };
        candidateHit = decision.candidateDetected && hit(decision.candidate);
        ncHit = decision.noncoherentDetected && hit(decision.noncoherent);
        candidateRecovered += candidateHit; ncRecovered += ncHit;
        candidateOnly += candidateHit && !ncHit; ncOnly += ncHit && !candidateHit;
      }
      w.Key("candidate_target_recovered"); w.Bool(candidateHit); w.Key("nc_target_recovered"); w.Bool(ncHit);
      for (const auto& named : {std::make_pair("candidate", &decision.candidate), std::make_pair("nc", &decision.noncoherent)}) {
        const auto& f = named.second->family; w.Key(named.first); w.StartObject();
        w.Key("coherent"); w.Bool(f.raw.coherent); w.Key("depth"); w.Uint(f.raw.lineage.depth);
        w.Key("rate_index"); w.Uint(f.rateIndex); w.Key("row"); w.Uint(f.row); w.Key("column"); w.Uint(f.column);
        w.Key("delay_samples"); w.Int(f.delay); w.Key("doppler_hz"); w.Double(f.dopplerHz);
        w.Key("phase_offset_hz"); w.Double(f.phaseOffsetHz); w.Key("raw_power"); w.Double(f.raw.power);
        w.Key("delay_motion"); w.Int(f.raw.lineage.delayMotion); w.Key("doppler_motion"); w.Int(f.raw.lineage.dopplerMotion);
        w.Key("row_median"); w.Double(f.rowMedian); w.Key("ratio"); w.Double(f.ratio);
        w.Key("valid_cells"); w.Uint64(f.validCells); w.Key("support_sequences"); w.StartArray();
        for (auto sequence : f.raw.lineage.supportSequences()) w.Uint64(sequence);
        w.EndArray(); w.Key("support_first_samples"); w.StartArray();
        for (uint32_t age = 0; age < f.raw.lineage.depth; ++age) w.Uint64(f.raw.lineage.firstSamples[age]);
        w.EndArray(); w.Key("support_end_samples"); w.StartArray();
        for (uint32_t age = 0; age < f.raw.lineage.depth; ++age) w.Uint64(f.raw.lineage.endSamples[age]);
        w.EndArray(); w.EndObject();
      }
    }
    w.EndObject();
  }
  require(benchmark || (nullCount && weakCount), "Search evaluation requires disjoint negative and weak-target windows");
  w.EndArray(); text("fit_sha256", selector.fitSha256()); text("calibration_sha256", selector.calibrationSha256());
  w.Key("calibration_complete"); w.Bool(!benchmark);
  w.Key("null_windows"); w.Uint(nullCount); w.Key("candidate_false_alarms"); w.Uint(candidateFalse);
  w.Key("nc_false_alarms"); w.Uint(ncFalse); w.Key("weak_windows"); w.Uint(weakCount);
  w.Key("candidate_weak_recovered"); w.Uint(candidateRecovered); w.Key("nc_weak_recovered"); w.Uint(ncRecovered);
  w.Key("candidate_only_recovered"); w.Uint(candidateOnly); w.Key("nc_only_recovered"); w.Uint(ncOnly);
  const auto confidence = [&](const char* key, uint32_t successes, uint32_t count) {
    if (!count) { w.Key(key); w.Null(); return; }
    constexpr double z = 1.959963984540054; const double p = double(successes) / count;
    const double divisor = 1 + z * z / count, center = (p + z * z / (2 * count)) / divisor;
    const double half = z * std::sqrt(p * (1 - p) / count + z * z / (4 * double(count) * count)) / divisor;
    w.Key(key); w.StartArray(); w.Double(std::max(0., center - half)); w.Double(std::min(1., center + half)); w.EndArray();
  };
  confidence("candidate_false_alarm_wilson95", candidateFalse, nullCount);
  confidence("nc_false_alarm_wilson95", ncFalse, nullCount);
  confidence("candidate_weak_recovery_wilson95", candidateRecovered, weakCount);
  confidence("nc_weak_recovery_wilson95", ncRecovered, weakCount);
  w.Key("processed_frames"); w.Uint64(frames); w.Key("source_bytes"); w.Uint64(sourceBytes);
  w.Key("replay_processing_ms"); w.Double(processingMs); w.Key("maximum_frame_ms"); w.Double(maximumFrameMs);
  std::sort(frameMilliseconds.begin(), frameMilliseconds.end());
  for (const auto& percentile : {std::make_pair("frame_p50_ms", .5), std::make_pair("frame_p95_ms", .95), std::make_pair("frame_p99_ms", .99)}) {
    w.Key(percentile.first); w.Double(frameMilliseconds.at(size_t(std::ceil(percentile.second * frameMilliseconds.size())) - 1));
  }
  w.Key("cpi_deadline_ms"); w.Double(1000. * contract.hopSamples / contract.sampleRateHz);
  w.Key("cpi_deadline_misses"); w.Uint64(missedCpiDeadlines);
  w.Key("coherent_path_preparation_ms"); w.Double(preparationMs);
  w.Key("coherent_path_reduction_ms"); w.Double(reductionMs);
  w.Key("coherent_path_admission_ms"); w.Double(admissionMs);
  w.Key("coherent_path_commit_ms"); w.Double(commitMs);
  w.Key("coherent_admission_path_checks"); w.Uint64(admissionPathChecks);
  w.Key("coherent_admission_indexed_paths"); w.Uint64(admissionIndexedPaths);
  w.Key("offline_observer_pipeline"); w.StartObject();
  text("scope", "recorded IQ only; one owned frame; ordered join before next CAF admission; final drain included in replay_processing_ms");
  text("admission_timing", "frame_ms includes canonical processing, owned CAF preparation and predecessor backpressure; excludes current deferred evidence");
  text("evidence_latency_timing", "CPI canonical processing start to completed deferred evidence, including predecessor backpressure");
  w.Key("maximum_pending_frames"); w.Uint64(maximumPendingExperiments);
  w.Key("decode_ms"); w.Double(observerDecodeMs); w.Key("deferred_work_ms"); w.Double(observerWorkMs);
  w.Key("noncoherent_ms"); w.Double(noncoherentMs); w.Key("coherent_inclusive_ms"); w.Double(coherentMs);
  w.Key("join_wait_ms"); w.Double(observerJoinMs); w.Key("final_drain_ms"); w.Double(observerDrainMs);
  w.Key("evidence_deadline_misses"); w.Uint64(evidenceDeadlineMisses);
  w.Key("evidence_latency_ms"); w.StartArray(); for (double ms : evidenceMilliseconds) w.Double(ms); w.EndArray();
  w.EndObject();
  // These are the same per-CPI diagnostic boundaries published by live radar.
  // Nested worker host intervals and device timestamps are different clocks;
  // never add them to one another or mistake observer time for resident DSP.
  w.Key("canonical_frame_timing"); w.StartArray();
  for (const auto& value : canonicalTiming) value.writeJson(w);
  w.EndArray();
  w.Key("execution"); w.StartObject();
  text("canonical_acceleration_requested", execution.canonical);
  text("canonical_device_requested", execution.canonicalDevice);
  text("coherent_reduction_requested", execution.reductionMode); text("range_migration_requested", execution.migrationMode);
  w.Key("worker_deadline_ms"); w.Uint(execution.deadlineMs);
  w.Key("capability_initialization_ms"); w.Double(execution.initializationMilliseconds);
  text("capability_initialization_scope", "worker startup and coherent kernel compilation; no synthetic evidence; request geometry allocation remains in worker_pack_ms");
  w.Key("accepted_gpu_coherent_banks"); w.Uint64(gpuCoherentBanks);
  w.Key("cpu_coherent_banks"); w.Uint64(cpuCoherentBanks);
  const auto capability = [&](const char* key, const auto& backend) {
    w.Key(key); w.StartObject(); w.Key("fp64_available"); w.Bool(backend && backend->exactFloat64Available());
    w.Key("calls"); w.Uint64(backend ? backend->calls : 0); w.Key("backend_completed"); w.Uint64(backend ? backend->completed : 0);
    w.Key("rejected"); w.Uint64(backend ? backend->rejected : 0); w.Key("execution_ms"); w.Double(backend ? backend->milliseconds : 0);
    w.EndObject();
  };
  capability("coherent_reduction", execution.reduction); capability("range_migration", execution.migration);
  const auto reductionStats = execution.reduction ? execution.reduction->statistics() : integration::CoherentReduction::Statistics{};
  w.Key("coherent_batch"); w.StartObject();
  w.Key("worker_exchanges"); w.Uint64(reductionStats.exchanges);
  w.Key("gpu_submissions"); w.Uint64(reductionStats.submissions);
  w.Key("gpu_fences"); w.Uint64(reductionStats.fences);
  w.Key("dispatched_banks"); w.Uint64(reductionStats.banks);
  w.Key("ipc_pack_ms"); w.Double(reductionStats.packingMilliseconds);
  w.Key("worker_pack_ms"); w.Double(reductionStats.workerPackingMilliseconds);
  w.Key("submit_to_fence_ms"); w.Double(reductionStats.gpuMilliseconds);
  w.Key("worker_readback_ms"); w.Double(reductionStats.workerReadbackMilliseconds);
  w.Key("ipc_readback_ms"); w.Double(reductionStats.readbackMilliseconds);
  w.Key("ipc_input_bytes"); w.Uint64(reductionStats.ipcInputBytes);
  w.Key("worker_decoded_input_bytes"); w.Uint64(reductionStats.workerDecodedInputBytes);
  w.Key("device_upload_bytes"); w.Uint64(reductionStats.deviceUploadBytes);
  w.Key("device_readback_bytes"); w.Uint64(reductionStats.deviceReadbackBytes);
  w.Key("worker_encoded_output_bytes"); w.Uint64(reductionStats.workerEncodedOutputBytes);
  w.Key("ipc_output_bytes"); w.Uint64(reductionStats.ipcOutputBytes); w.EndObject();
  w.EndObject();
  w.Key("wall_ms"); w.Double(std::chrono::duration<double, std::milli>(Clock::now() - began).count());
  w.Key("peak_process_rss_bytes"); const auto rss = peakResidentBytes(); if (rss) w.Uint64(rss); else w.Null();
  text("gpu_kernel_boundary", "CoherentPathEvidence::rowPaths + phaseRotations + accumulate: immutable FP64 complex histories to per-cell 2/4/8 phase/path maximum, coherence, valid mask, motion and phase offset; preserve stable ties and exact source lineage");
  w.Key("production_qualified"); w.Bool(false); w.EndObject();
  const std::string payload(body.GetString(), body.GetSize()); const auto receiptHash = digest(payload);
  const std::string sealed = "{\"receipt_sha256\":\"" + receiptHash + "\",\"receipt\":" + payload + "}\n";
  std::FILE* output = std::fopen(receiptPath, "wx"); require(output != nullptr, "Cannot exclusively create search receipt");
  const bool complete = std::fwrite(sealed.data(), 1, sealed.size(), output) == sealed.size();
  const int closed = std::fclose(output); require(complete && closed == 0, "Search receipt write incomplete");
  std::cout << "receipt=" << receiptPath << " sha256=" << receiptHash << " production_qualified=0\n";
  return 0;
}
}

// Evaluation-only spatial audit. Sealed native maps/weights enter the same
// fixed-hypothesis owner as production; explicit CUTs never publish decisions.
int spatialFixedAudit(int argc, char** argv) {
  using Engine = integration::CoherentPathEvidence;
  using Union = blah2::detection::CoherentCfarUnion;
  using Complex = std::complex<double>;
  using ComplexMap = Map<Complex>;
  namespace replay = integration::coherent_replay;
  using blah2::resident::wire::Reader;
  require(argc >= 5 && argc <= 132, "Spatial audit needs a bounded manifest and sealed snapshots");
  const auto manifestBytes = read(argv[2], 1u << 20);
  rapidjson::Document manifest; manifest.Parse(manifestBytes.data(), manifestBytes.size());
  require(!manifest.HasParseError() && manifest.IsObject(), "Spatial audit manifest is invalid"); uniqueFields(manifest);
  require(string(manifest, "schema") == "vectorwarp-sealed-spatial-audit-v1", "Spatial audit schema differs");
  const auto expectedSource = hashBytes(string(manifest, "source_sha256"));
  const auto expectedProfile = hashBytes(string(manifest, "rf_profile_sha256"));
  std::map<uint64_t, std::vector<uint64_t>> requested;
  std::set<uint64_t> terminalSet;
  const auto& frameList = member(manifest, "frames");
  require(frameList.IsArray() && !frameList.Empty() && frameList.Size() <= 32,
    "Spatial audit frame list must be a bounded array");
  for (const auto& frame : frameList.GetArray()) {
    const auto sequence = integer64(frame, "sequence");
    require(!requested.count(sequence), "Duplicate spatial audit sequence");
    auto& cells = requested[sequence];
    const auto& cellList = member(frame, "cells");
    require(cellList.IsArray() && !cellList.Empty() && cellList.Size() <= 64,
      "Spatial audit CUT list must be a bounded array");
    for (const auto& cell : cellList.GetArray()) {
      require(cell.IsUint64(), "Spatial audit cell must be unsigned"); cells.push_back(cell.GetUint64());
      terminalSet.insert(cell.GetUint64());
    }
    require(!cells.empty() && cells.size() <= 64 && std::is_sorted(cells.begin(), cells.end()) &&
      std::adjacent_find(cells.begin(), cells.end()) == cells.end(), "Spatial audit cells must be 1..64 sorted unique");
  }
  require(!requested.empty() && requested.size() <= 32 && terminalSet.size() <= 256,
    "Spatial audit manifest exceeds bounded windows/cells");
  const std::vector<uint64_t> terminals(terminalSet.begin(), terminalSet.end());
  std::unique_ptr<Engine> spatialEngine, directEngine;
  std::unique_ptr<integration::TemporalEvidence> powerEngine;
  Engine::Config phase;
  Union::Config cfar;
  uint64_t priorFirst = 0, priorSequence = 0;
  std::string configHash, inputIdentity = digest(manifestBytes);
  uint32_t completed = 0;
  for (int argument = 3; argument < argc; ++argument) {
    auto frozen = auditSnapshot(argv[argument]); const auto& snapshot = frozen.first;
    const auto& c = snapshot.config; const auto& s = snapshot.sidecar;
    require(s.sourceHash == expectedSource && s.rfHash == expectedProfile,
      "Spatial audit source or RF profile differs from the frozen manifest");
    const auto currentHash = integration::DirectPathCoherentExperiment::planSha256(s.identity.configHash);
    require(configHash.empty() || configHash == currentHash, "Spatial audit native plan changed"); configHash = currentHash;
    require(replay::ExperimentReader::admission(snapshot).coherent && s.retainedLineage,
      "Spatial audit lacks authenticated coherent native input");
    require(c.fusion.beams && c.geometry.channels && c.detector.integrationCpis == 8,
      "Spatial audit requires the sealed array and 2/4/8 plan");
    require(!priorSequence || (s.identity.logicalFrame == priorSequence + 1 && s.firstSample > priorFirst),
      "Spatial audit native history is discontinuous");
    const auto sequence = s.identity.logicalFrame;
    inputIdentity += integration::DirectPathCoherentExperiment::planSha256(s.snapshotHash) + frozen.second;
    auto maps = replay::channelMaps(snapshot);
    const auto& geometry = maps.front();
    require(uint64_t(geometry.rows()) * geometry.cols() <= integration::CoherentReduction::maximumCells,
      "Spatial audit exceeds the canonical native map capacity");
    integration::validateEvidenceTerminals(&terminals, uint64_t(geometry.rows()) * geometry.cols());
    const auto block = [&](blah2::resident_replay::BlockKind kind) -> const auto& {
      return snapshot.snapshot.blocks.at(uint32_t(kind) - 1).bytes;
    };
    const auto& raw = block(blah2::resident_replay::BlockKind::rawIq);
    const auto& reference = block(blah2::resident_replay::BlockKind::referenceIq);
    const auto anchor = std::find(c.surveillanceChannels.begin(), c.surveillanceChannels.end(),
      s.retainedLineage->referenceGaugeChannelId);
    require(anchor != c.surveillanceChannels.end(), "Spatial audit pilot channel absent");
    const size_t anchorIndex = size_t(anchor - c.surveillanceChannels.begin());
    const uint32_t samples = c.geometry.clutterSamples;
    const Reader rawReader{{raw.data(), raw.size()}}, referenceReader{{reference.data(), reference.size()}};
    std::vector<Complex> pilotReference(samples), pilotAnchor(samples);
    for (uint32_t sample = 0; sample < samples; ++sample) {
      const size_t offset = (anchorIndex * samples + sample) * 16;
      pilotReference[sample] = {referenceReader.f64(size_t(sample) * 16), referenceReader.f64(size_t(sample) * 16 + 8)};
      pilotAnchor[sample] = {rawReader.f64(offset), rawReader.f64(offset + 8)};
    }
    const integration::DirectPathCoherentExperiment::Frame identity{s.captureEpoch, sequence, s.firstSample,
      s.endSample, s.tuningHz, s.gainCalibrationEpoch, s.sampleRateHz, true, true};
    const auto pilot = integration::DirectPathCoherentExperiment::estimatePilot(pilotReference.data(),
      pilotAnchor.data(), samples, identity, *anchor);
    const auto correction = pilot ? Engine::pilotCorrection(pilot->normalizedCorrelation, .25) : std::nullopt;
    require(bool(correction), "Spatial audit pilot failed canonical qualification");
    const auto& weightsBytes = block(blah2::resident_replay::BlockKind::fusionWeights);
    require(weightsBytes.size() == uint64_t(c.fusion.beams) * c.geometry.channels * 8,
      "Spatial audit recorded fusion weight shape differs");
    const Reader weightsReader{{weightsBytes.data(), weightsBytes.size()}};
    Engine::SpatialInput spatial; spatial.beams = c.fusion.beams;
    spatial.weights.resize(uint64_t(spatial.beams) * maps.size());
    for (size_t index = 0; index < spatial.weights.size(); ++index)
      spatial.weights[index] = Complex(weightsReader.f32(index * 8), weightsReader.f32(index * 8 + 4)) * *correction;
    for (const auto& map : maps) spatial.channels.push_back(&map);
    const auto& powerBytes = block(blah2::resident_replay::BlockKind::currentPower);
    const auto& fusedBytes = block(blah2::resident_replay::BlockKind::fused);
    const Reader powerReader{{powerBytes.data(), powerBytes.size()}}, fusedReader{{fusedBytes.data(), fusedBytes.size()}};
    ComplexMap power(geometry.rows(), geometry.cols()), direct(geometry.rows(), geometry.cols());
    power.delay = direct.delay = geometry.delay; power.doppler = direct.doppler = geometry.doppler;
    std::vector<uint32_t> beams(uint64_t(geometry.rows()) * geometry.cols());
    std::vector<double> currentPower(beams.size());
    for (uint32_t row = 0; row < geometry.rows(); ++row) for (uint32_t column = 0; column < geometry.cols(); ++column) {
      const uint64_t cell = uint64_t(row) * geometry.cols() + column;
      power.data[row][column] = {powerReader.f64(cell * 8), 0};
      currentPower[cell] = power.data[row][column].real();
      beams[cell] = uint32_t(fusedReader.f64(cell * 16 + 8)) + 1;
      direct.data[row][column] = {};
      for (size_t channel = 0; channel < maps.size(); ++channel)
        direct.data[row][column] += spatial.weights[channel] * maps[channel].data[row][column];
    }
    if (!spatialEngine) {
      require(argument + 1 < argc, "Spatial audit needs two frames to bind the sample hop");
      auto next = auditSnapshot(argv[argument + 1]);
      require(next.first.sidecar.firstSample > s.firstSample, "Spatial audit sample hop invalid");
      const uint64_t hop = next.first.sidecar.firstSample - s.firstSample;
      require(hop <= UINT32_MAX, "Spatial audit sample hop overflows");
      const auto motion = track_before_detect::decodeMotionBins(c.detector.integrationMotionBins);
      phase.maximumCpis = 8; phase.delayMotionBins = motion.delay; phase.dopplerMotionBins = motion.doppler;
      phase.beamCount = spatial.beams; phase.minimumCoherence = 0; phase.refineDopplerPhase = true;
      phase.cpiHopSeconds = double(hop) / s.sampleRateHz; phase.offlineCpuWorkers = 4;
      phase.interpolateDelay = motion.fractionalDelay;
      phase.delayDriftPerHz = motion.fractionalDelay ? track_before_detect::delayDriftPerHz(uint32_t(hop), c.temporalCarrierHz()) : 0;
      phase.delaySampleRateHz = s.sampleRateHz; phase.heterodyneCenterHz = c.middle;
      phase.localDftPhaseOriginTwiceSamples = uint64_t(geometry.rows() - 1) * c.correlation;
      std::shared_ptr<integration::CoherentReduction::Backend> reduction;
#if defined(VECTORWARP_COHERENT_REDUCTION_BACKEND)
      reduction = integration::makeCoherentReductionBackend(std::chrono::milliseconds(10000));
#endif
      require(reduction && reduction->exactFloat64Available(),
        "Spatial audit requires the canonical FP64 spatial reduction backend");
      auto spatialConfig = phase; spatialConfig.requireGpuReduction = true;
      spatialEngine = std::make_unique<Engine>(spatialConfig, std::move(reduction));
      auto directConfig = phase; directConfig.beamCount = 0; directEngine = std::make_unique<Engine>(directConfig);
      powerEngine = std::make_unique<integration::TemporalEvidence>(integration::TemporalEvidence::Config{
        8, motion.delay, motion.doppler, phase.delayDriftPerHz, spatial.beams, c.detector.integrationBeamTolerance});
      cfar.pfa = c.replay.configuredPfa; cfar.familyPfaFraction = .5; cfar.spatialTrials = spatial.beams;
      cfar.guard = c.detector.guard; cfar.training = c.detector.train; cfar.minimumDelay = c.detector.minDelay;
      cfar.minimumAbsDopplerHz = c.detector.minDoppler; cfar.workers = 4;
      cfar.selectedCandidateLimit = 4096; cfar.maximumWork = uint64_t(1) << 31;
    }
    auto powerGuide = powerEngine->process(power, s.captureEpoch, sequence, nullptr, &beams,
      integration::TemporalEvidence::Input::realPower);
    // Spatial reduction owns a dense beam/motion guide. Only the post-hoc
    // audit and independent direct-projection parity use sparse terminals.
    auto maxima = spatialEngine->process(geometry, s.captureEpoch, sequence, s.firstSample, s.sampleRateHz,
      &beams, s.endSample, nullptr, nullptr, &spatial, &powerGuide);
    (void)directEngine->process(direct, s.captureEpoch, sequence, s.firstSample, s.sampleRateHz,
      nullptr, s.endSample, nullptr, &terminals);
    priorFirst = s.firstSample; priorSequence = sequence;
    const auto wanted = requested.find(sequence); if (wanted == requested.end()) continue;
    struct PowerRatio { double full = 0, half = 0; uint32_t depth = 0; };
    std::map<uint64_t, PowerRatio> powerRatios;
    CfarDetector1D powerDetector(c.detector.pfa, int8_t(c.detector.guard), int8_t(c.detector.train),
      c.detector.minDelay, c.detector.minDoppler);
    const std::vector<uint8_t> validCurrent;
    std::vector<uint8_t> observed(beams.size(), 0);
    for (auto cell : wanted->second) observed[cell] = 1;
    const uint32_t passes = track_before_detect::detectorPassCount(8);
    for (uint32_t index = 0; index < passes; ++index) {
      const bool current = index + 1 == passes;
      const auto* bank = current ? nullptr : &powerGuide.banks[index];
      if (bank && !bank->ready) continue;
      auto* source = current ? &power : bank->map.get();
      const uint32_t depth = track_before_detect::passDepth(8, index);
      const double trials = track_before_detect::passTrials(8, phase.delayMotionBins, phase.dopplerMotionBins, index);
      for (bool half : {false, true}) {
        auto detector = powerDetector.forIntegration(depth, trials * (half ? 2. : 1.));
        CfarDetector1D::Trials seen; seen.maximumObservations = uint32_t(wanted->second.size());
        seen.observationCells = &observed;
        detector->process(source, current ? validCurrent : bank->validCells, nullptr, nullptr, 1,
          nullptr, &seen, current ? &currentPower : &bank->detectorPower);
        for (const auto& value : seen.strongest) {
          auto& recorded = powerRatios[uint64_t(value.row) * geometry.cols() + value.column];
          if (half) recorded.half = std::max(recorded.half, value.ratio);
          else if (value.ratio > recorded.full) { recorded.full = value.ratio; recorded.depth = depth; }
        }
      }
    }
    double parityError = 0;
    uint32_t parityDepth = 0, parityRow = 0, parityColumn = 0;
    Complex paritySpatial{}, parityDirect{};
    for (uint32_t depth : {2u, 4u, 8u}) {
      Engine::FixedHypothesis hypothesis{depth, 1, 0, {0, 0}};
      const auto a = spatialEngine->fixedHypothesisPatch(spatialEngine->fixedHypothesisIndex(hypothesis), terminals.front(), 8);
      hypothesis.beam = 0;
      const auto b = directEngine->fixedHypothesisPatch(directEngine->fixedHypothesisIndex(hypothesis), terminals.front(), 8);
      require(a.valid == b.valid && a.map->delay == b.map->delay && a.map->doppler == b.map->doppler,
        "Spatial fixed-projection support differs from direct CPU contract");
      require(std::count(a.valid.begin(), a.valid.end(), uint8_t(1)) > 0,
        "Spatial fixed-projection parity has no valid support");
      for (uint32_t row = 0; row < a.map->rows(); ++row) for (uint32_t column = 0; column < a.map->cols(); ++column) {
        const double error = std::abs(a.map->data[row][column] - b.map->data[row][column]) /
          std::max(1., std::abs(b.map->data[row][column]));
        if (error > parityError) {
          parityError = error; parityDepth = depth; parityRow = row; parityColumn = column;
          paritySpatial = a.map->data[row][column]; parityDirect = b.map->data[row][column];
        }
      }
    }
    if (parityError > 1e-10) {
      std::ostringstream detail;
      detail << std::setprecision(17) << "Spatial fixed projection failed CPU numerical parity: relative="
        << parityError << " limit=1e-10 depth=" << parityDepth << " row=" << parityRow
        << " column=" << parityColumn << " spatial=" << paritySpatial << " direct=" << parityDirect;
      throw std::invalid_argument(detail.str());
    }
    Union audit(cfar);
    // One-CUT batches bound full-family work independently of gate width.
    for (uint64_t cell : wanted->second) {
      const auto result = audit.auditCells(*spatialEngine, maxima, {cell});
      require(result.available && result.complete, result.reason.c_str());
      rapidjson::StringBuffer buffer; rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
      w.StartObject(); w.Key("schema"); w.String("vectorwarp-sealed-spatial-audit-result-v1");
      w.Key("sequence"); w.Uint64(sequence); w.Key("cell"); w.Uint64(cell);
      w.Key("input_sha256"); w.String(digest(inputIdentity).c_str());
      w.Key("snapshot_sha256"); w.String(integration::DirectPathCoherentExperiment::planSha256(s.snapshotHash).c_str());
      w.Key("delay"); w.Int(geometry.delay[cell % geometry.cols()]);
      w.Key("doppler_hz"); w.Double(geometry.doppler[cell / geometry.cols()]);
      w.Key("cpu_projection_relative_error"); w.Double(parityError);
      w.Key("power_full_budget_ratio"); w.Double(powerRatios[cell].full);
      w.Key("power_half_budget_ratio"); w.Double(powerRatios[cell].half);
      w.Key("power_best_depth"); w.Uint(powerRatios[cell].depth);
      w.Key("declared_trials"); w.Uint64(result.declaredTrials); w.Key("hypothesis_pfa"); w.Double(result.hypothesisPfa);
      w.Key("milliseconds"); w.Double(result.milliseconds); w.Key("work_bound"); w.Uint64(result.workBound);
      w.Key("families"); w.StartArray();
      CfarDetector1D uncharged(cfar.pfa * cfar.familyPfaFraction, int8_t(cfar.guard),
        int8_t(cfar.training), cfar.minimumDelay, cfar.minimumAbsDopplerHz);
      for (const auto& family : result.cells) {
        w.StartObject(); w.Key("depth"); w.Uint(family.depth);
        const auto projection = [&](const char* name, const auto& value) {
          w.Key(name); if (value.hypothesis == UINT64_MAX) { w.Null(); return; }
          w.StartObject(); w.Key("hypothesis"); w.Uint64(value.hypothesis);
          w.Key("beam"); w.Uint(value.fixed.beam); w.Key("phase"); w.Uint(value.fixed.phase);
          w.Key("delay_motion"); w.Int(value.fixed.motion.delay); w.Key("doppler_motion"); w.Int(value.fixed.motion.doppler);
          w.Key("power"); w.Double(value.power); w.Key("training_sum"); w.Double(value.trainingSum);
          w.Key("training_cells"); w.Uint(value.trainingCells); w.Key("ratio"); w.Double(value.ratio);
          const double threshold = uncharged.matchedThreshold({value.trainingSum, value.trainingCells});
          w.Key("ratio_without_hypothesis_charge"); if (threshold > 0) w.Double(value.power / threshold); else w.Null();
          const auto paired = spatialEngine->fixedHypothesisCurvaturePatch(value.hypothesis, cell,
            cfar.guard + cfar.training, 0);
          w.Key("coherence"); if (std::isfinite(paired.coherence)) w.Double(paired.coherence); else w.Null();
          w.Key("coherent_to_same_path_power_gain_db");
          if (paired.coherence > 0 && std::isfinite(paired.coherence)) {
            w.Double(10 * std::log10(family.depth * paired.coherence));
          } else {
            w.Null();
          }
          w.EndObject();
        };
        projection("best", family.maximumRatio); projection("guided", family.guidedMaximumRatio); w.EndObject();
      }
      w.EndArray(); w.Key("production_qualified"); w.Bool(false); w.EndObject();
      std::cout << buffer.GetString() << std::endl;
    }
    ++completed;
  }
  require(completed == requested.size(), "Spatial audit omitted requested frames"); return 0;
}

int main(int argc,char** argv)try {
  if (argc >= 5 && std::string(argv[1]) == "--spatial-fixed-audit") return spatialFixedAudit(argc, argv);
  if (argc == 5 && std::string(argv[1]) == "--describe-recording" && std::string(argv[3]) == "--sha256") {
    const auto bytes = read(argv[2], 32u << 20); require(digest(bytes) == argv[4], "Search manifest SHA256 differs");
    rapidjson::Document manifest; manifest.Parse<rapidjson::kParseFullPrecisionFlag | rapidjson::kParseIterativeFlag>(bytes.data(), bytes.size());
    require(!manifest.HasParseError() && manifest.IsObject(), "Search manifest JSON invalid"); uniqueFields(manifest);
    const auto contract = searchContract(manifest); const auto& windows = member(manifest, "windows");
    require(windows.IsArray() && !windows.Empty(), "No recording window to describe");
    std::set<std::string> hashes;
    const Execution execution(manifest);
    recordingWindow(manifest, windows[0], contract, std::filesystem::absolute(argv[2]).parent_path(), hashes, Clock::now(), 120, execution, true);
    return 0;
  }
  if (argc == 7 && std::string(argv[1]) == "--search-manifest" &&
      std::string(argv[3]) == "--sha256" && std::string(argv[5]) == "--receipt")
    return calibrateSearch(argv[2], argv[4], argv[6], argv[0]);
  if (argc == 7 && std::string(argv[1]) == "--benchmark-search" &&
      std::string(argv[3]) == "--sha256" && std::string(argv[5]) == "--receipt")
    return calibrateSearch(argv[2], argv[4], argv[6], argv[0], true);
  if(argc<12||std::string(argv[1])!="--channels"||std::string(argv[3])!="--anchor"||
    std::string(argv[5])!="--max-cpis"||std::string(argv[7])!="--delay-motion"||
    std::string(argv[9])!="--doppler-motion") {
    std::cerr<<"Usage: directPathCoherentReplayInspect --channels 0,1,... --anchor N "
      "--max-cpis 2|4|8 --delay-motion N --doppler-motion N [--migration-rates 0,RATE,...] [--refine-phase] "
      "[--offline-cpu-workers 1..16] [--coherent-reduction cpu|vulkan-fp64-v1] "
      "[--cfar-union PFA,GUARD,TRAIN,MIN_DELAY,MIN_DOPPLER] [--cfar-audit-native 1..64] "
      "[--cfar-audit-cells CELL,...] "
      "[--cfar-audit-curvature-rates 0,RATE,...] [--dyadic-minimum-coherence THRESHOLD] "
      "[--dyadic-phase-family] [--trajectory-audit FREQ:CURVATURE:DELAY,...] FRAME.vwrps...\n";
    return 2;
  }
  integration::DirectPathCoherentExperiment::Config config;
  config.channelIds=channels(argv[2]); config.anchorChannelId=number(argv[4],"anchor");
  config.temporal.maximumCpis=number(argv[6],"maximum CPI count");
  config.temporal.delayMotionBins=number(argv[8],"delay motion");
  config.temporal.dopplerMotionBins=number(argv[10],"Doppler motion");
  int firstFrame = 11;
  bool migrationSeen=false,phaseSeen=false,dyadicPhaseFamily=false;
  bool reductionSeen=false;
  std::string reductionMode="cpu";
  uint32_t auditMaximum=0;
  std::vector<uint64_t> explicitAuditCells;
  std::vector<double> auditCurvatureRates;
  std::vector<integration::CoherentPathEvidence::TrajectoryTrial> trajectoryTrials;
  while(firstFrame<argc && (std::string(argv[firstFrame])=="--migration-rates" ||
      std::string(argv[firstFrame])=="--refine-phase" || std::string(argv[firstFrame])=="--cfar-union" ||
      std::string(argv[firstFrame])=="--offline-cpu-workers" ||
      std::string(argv[firstFrame])=="--coherent-reduction" ||
      std::string(argv[firstFrame])=="--cfar-audit-native" ||
      std::string(argv[firstFrame])=="--cfar-audit-cells" ||
      std::string(argv[firstFrame])=="--dyadic-minimum-coherence" ||
      std::string(argv[firstFrame])=="--dyadic-phase-family" ||
      std::string(argv[firstFrame])=="--trajectory-audit" ||
      std::string(argv[firstFrame])=="--cfar-audit-curvature-rates")) {
    if(std::string(argv[firstFrame])=="--trajectory-audit") {
      require(trajectoryTrials.empty() && firstFrame+2<argc,
        "Trajectory audit requires one explicit tuple list and snapshots");
      const std::string list=argv[firstFrame+1];
      require(!list.empty() && list.size()<=32768 && list.back()!=',', "Invalid trajectory tuple list");
      std::stringstream input(list); std::string tuple;
      while(std::getline(input,tuple,',')) {
        std::stringstream fields(tuple); std::string field; std::vector<double> values;
        while(std::getline(fields,field,':')) {
          size_t used=0; const double value=std::stod(field,&used);
          require(used==field.size(), "Invalid trajectory coordinate"); values.push_back(value);
        }
        require(values.size()==3 && tuple.back()!=':', "Trajectory tuple must be FREQ:CURVATURE:DELAY");
        trajectoryTrials.push_back({values[0],values[1],values[2]});
      }
      integration::CoherentPathEvidence::validateTrajectoryTrials(trajectoryTrials);
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--dyadic-phase-family") {
      require(!dyadicPhaseFamily, "Dyadic phase family may be declared only once");
      dyadicPhaseFamily=true; ++firstFrame; continue;
    }
    if(std::string(argv[firstFrame])=="--dyadic-minimum-coherence") {
      require(!config.temporal.dyadicMinimumCoherence && firstFrame+2<argc,
        "Dyadic expiry requires one coherence threshold and snapshots");
      const std::string text=argv[firstFrame+1]; size_t used=0;
      const double threshold=std::stod(text,&used);
      require(used==text.size() && text.find_first_of(" \t\r\n")==std::string::npos &&
        std::isfinite(threshold) && threshold>0 && threshold<=1,
        "Dyadic minimum coherence must be finite and in (0,1]");
      config.temporal.dyadicMinimumCoherence=threshold; firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--offline-cpu-workers") {
      require(!config.temporal.offlineCpuWorkers && firstFrame+2<argc,
        "Offline CPU workers requires one count and snapshots");
      const std::string count=argv[firstFrame+1];
      require(!count.empty() && count.size()<=2 && count.find_first_not_of("0123456789")==std::string::npos,
        "Offline CPU worker count must be 1..16");
      config.temporal.offlineCpuWorkers=number(count.c_str(),"offline CPU worker count");
      require(config.temporal.offlineCpuWorkers && config.temporal.offlineCpuWorkers<=16,
        "Offline CPU worker count must be 1..16");
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--coherent-reduction") {
      require(!reductionSeen && firstFrame+2<argc, "Coherent reduction requires one capability and snapshots");
      reductionSeen=true;reductionMode=argv[firstFrame+1];
      require(reductionMode=="cpu" || reductionMode=="vulkan-fp64-v1", "Unknown coherent reduction capability");
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--cfar-audit-cells") {
      require(!auditMaximum && explicitAuditCells.empty() && firstFrame+2<argc,
        "Explicit cell audit requires one cell list and snapshots");
      const std::string list=argv[firstFrame+1];
      require(!list.empty() && list.size()<=1024 && list.back()!=',', "Invalid audit cell list");
      std::stringstream input(list); std::string item;
      while(std::getline(input,item,',')) {
        require(!item.empty() && item.find_first_not_of("0123456789")==std::string::npos,
          "Invalid audit cell value");
        size_t used=0;const auto value=std::stoull(item,&used);
        require(used==item.size(), "Invalid audit cell value");explicitAuditCells.push_back(value);
      }
      require(explicitAuditCells.size()<=64, "Explicit cell audit requires 1..64 cells");
      std::sort(explicitAuditCells.begin(),explicitAuditCells.end());
      require(std::adjacent_find(explicitAuditCells.begin(),explicitAuditCells.end())==explicitAuditCells.end(),
        "Explicit audit cells must be unique");
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--cfar-audit-curvature-rates") {
      require(auditCurvatureRates.empty() && firstFrame+2<argc,
        "Curvature audit requires one explicit rate list and snapshots");
      const std::string list=argv[firstFrame+1];
      require(!list.empty() && list.size()<=256 && list.back()!=',', "Invalid curvature rate list");
      std::stringstream input(list); std::string item;
      while(std::getline(input,item,',')) {
        size_t used=0;const double value=std::stod(item,&used);
        require(used==item.size(), "Invalid curvature rate value");auditCurvatureRates.push_back(value);
      }
      blah2::detection::CoherentCfarUnion::validateCurvatureRates(auditCurvatureRates);
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--cfar-audit-native") {
      require(!auditMaximum && firstFrame+2<argc, "Native cell audit requires one count and snapshots");
      const std::string count=argv[firstFrame+1];
      require(!count.empty() && count.size()<=2 && count.find_first_not_of("0123456789")==std::string::npos,
        "Native cell audit count must be 1..64");
      auditMaximum=number(count.c_str(),"audit cell count");
      require(auditMaximum && auditMaximum<=64, "Native cell audit count must be 1..64");
      firstFrame+=2;continue;
    }
    if(std::string(argv[firstFrame])=="--refine-phase") {
      if(phaseSeen)throw std::invalid_argument("Duplicate phase option");
      phaseSeen=true;config.temporal.refineDopplerPhase=true;++firstFrame;continue;
    }
    if(std::string(argv[firstFrame])=="--cfar-union") {
      if(config.fixedHypothesisCfar || firstFrame+2>=argc)
        throw std::invalid_argument("CFAR union requires one explicit parameter tuple and snapshots");
      std::stringstream input(argv[firstFrame+1]); std::string item; std::vector<double> values;
      while(std::getline(input,item,',')) {
        size_t used=0; const double value=std::stod(item,&used);
        if(used!=item.size() || !std::isfinite(value)) throw std::invalid_argument("Invalid CFAR union parameter");
        values.push_back(value);
      }
      if(values.size()!=5 || std::string(argv[firstFrame+1]).back()==',' ||
          values[1]<0 || values[1]>127 || values[1]!=std::floor(values[1]) ||
          values[2]<1 || values[2]>127 || values[2]!=std::floor(values[2]) ||
          values[3]<INT32_MIN || values[3]>INT32_MAX || values[3]!=std::floor(values[3]))
        throw std::invalid_argument("CFAR union tuple must be PFA,GUARD,TRAIN,MIN_DELAY,MIN_DOPPLER");
      blah2::detection::CoherentCfarUnion::Config cfar;
      cfar.pfa=values[0];cfar.guard=uint32_t(values[1]);cfar.training=uint32_t(values[2]);
      cfar.minimumDelay=int32_t(values[3]);cfar.minimumAbsDopplerHz=values[4];
      config.fixedHypothesisCfar=cfar;firstFrame+=2;continue;
    }
    if(firstFrame+2>=argc) throw std::invalid_argument("Trial option needs a list and snapshot");
    if(migrationSeen)throw std::invalid_argument("Duplicate trial option");
    migrationSeen=true;
    auto& values=config.migrationRates;
    values.clear();const std::string list=argv[firstFrame+1];
    std::stringstream input(list); std::string item;
    while (std::getline(input, item, ',')) {
      size_t used = 0; const double rate = std::stod(item, &used);
      if (used != item.size()) throw std::invalid_argument("Invalid trial value");
      values.push_back(rate);
    }
    if (list.empty() || list.back() == ',') throw std::invalid_argument("Invalid trial list");
    firstFrame+=2;
  }
  if(firstFrame>=argc || argc-firstFrame>int(blah2::resident_replay::frameLimit))
    throw std::invalid_argument("Replay experiment exceeds the snapshot frame bound");
  if(config.fixedHypothesisCfar && migrationSeen)
    throw std::invalid_argument("CFAR union does not admit a migration-rate search");
  const bool auditEnabled=auditMaximum || !explicitAuditCells.empty();
  require(!auditEnabled || config.fixedHypothesisCfar, "Cell audit requires --cfar-union parameters");
  require(auditCurvatureRates.empty() || auditEnabled, "Curvature rates require a cell audit");
  require(!config.temporal.dyadicMinimumCoherence || (auditEnabled && config.temporal.maximumCpis==8),
    "Dyadic expiry requires max-cpis=8 and a frozen native or explicit-cell audit");
  require(!dyadicPhaseFamily || (config.temporal.dyadicMinimumCoherence && config.temporal.refineDopplerPhase),
    "Dyadic phase family requires --dyadic-minimum-coherence and --refine-phase");
  require(trajectoryTrials.empty() || config.temporal.dyadicMinimumCoherence,
    "Trajectory audit requires --dyadic-minimum-coherence and frozen NC8 selection");
  const auto executableHash = auditCurvatureRates.empty() && trajectoryTrials.empty() ? std::string{} :
    digest(read(std::filesystem::absolute(argv[0]), 128u << 20));
  config.temporal.minimumCoherence=config.fixedHypothesisCfar?0:.6; config.minimumPilotCoherence=.25;
  config.maximumCells=1u<<20;
  // The simple snapshot CLI audits temporal coherence on one authenticated
  // physical channel.  Summing array channels with equal phase is not a
  // calibrated beam and can erase the echo before temporal integration.
  config.spatialCoefficients.assign(config.channelIds.size(), {});
  const auto anchor = std::find(config.channelIds.begin(), config.channelIds.end(),
    config.anchorChannelId);
  require(anchor != config.channelIds.end(), "Anchor channel is not in the retained channel list");
  config.spatialCoefficients[size_t(anchor - config.channelIds.begin())] = {1, 0};
  config.matchedProjectionPower = true;
  std::shared_ptr<integration::CoherentReduction::Backend> reduction;
  if(reductionMode!="cpu") {
#if defined(VECTORWARP_COHERENT_REDUCTION_BACKEND)
    reduction=integration::makeCoherentReductionBackend(std::chrono::milliseconds(1000));
#else
    throw std::invalid_argument("Coherent reduction capability is not built");
#endif
    // A requested GPU can fall back only through the separately declared,
    // bounded offline CPU policy. The worker still enforces artifact binding.
    config.temporal.requireGpuReduction=!config.temporal.offlineCpuWorkers;
  }
  std::vector<std::pair<std::string,std::string>> auditPins;
  std::vector<integration::EvidenceLineage> dyadicLineages;
  std::vector<double> dyadicNoncoherentPowers;
  if(auditEnabled) {
    // Reuse canonical reader/history owners for selection. Pass 1 consumes
    // only current and NC power: its coherent outputs are never read and no
    // union/audit runs. Every input is pinned again before pass 2 consumes it.
    auto selectionConfig=config;selectionConfig.fixedHypothesisCfar.reset();
    integration::coherent_replay::ExperimentReader selection(selectionConfig,reduction);
    std::vector<integration::coherent_replay::ExperimentReader::RateResult> selected;
    std::string inputIdentity="native-audit-input-v1\n";
    for(int argument=firstFrame;argument<argc;++argument) {
      auto frozen=auditSnapshot(argv[argument]);
      const auto hash=integration::DirectPathCoherentExperiment::planSha256(frozen.first.sidecar.snapshotHash);
      auditPins.emplace_back(hash,frozen.second);inputIdentity+=hash+" "+frozen.second+"\n";
      selected=selection.appendAll(frozen.first);
    }
    require(selected.size()==1, "Native audit selection requires one final unmigrated window");
    const auto& final=selected.front();const auto& source=final.source;const auto& cfar=*config.fixedHypothesisCfar;
    const auto cells=explicitAuditCells.empty() ?
      integration::DirectPathCoherentExperiment::selectNativeAuditCells(final.result,
        {true,cfar.minimumDelay,cfar.minimumAbsDopplerHz},auditMaximum) : explicitAuditCells;
    config.fixedHypothesisAudit=integration::DirectPathCoherentExperiment::Config::FixedAudit{
      cells,source.identity.logicalFrame,
      auditPins.back().first,digest(inputIdentity),auditCurvatureRates};
    config.fixedHypothesisAudit->dyadicPhaseFamily=dyadicPhaseFamily;
    config.fixedHypothesisAudit->trajectoryTrials=trajectoryTrials;
    if(config.temporal.dyadicMinimumCoherence) for(const auto cell:cells) {
      const auto native=final.result.noncoherentAt(2,cell);
      require(native.valid && native.lineage.depth==8 && native.lineage.newestSequence==source.identity.logicalFrame,
        "Dyadic audit requires a valid frozen native NC8 hypothesis at every selected cell");
      config.fixedHypothesisAudit->dyadicHypotheses.push_back({8,0,0,
        {native.lineage.delayMotion,native.lineage.dopplerMotion}});
      dyadicLineages.push_back(native.lineage);
      dyadicNoncoherentPowers.push_back(native.power);
    }
    rapidjson::StringBuffer buffer;rapidjson::Writer<rapidjson::StringBuffer> w(buffer);
    w.StartObject();w.Key("policy");w.String(explicitAuditCells.empty() ?
      "final-native-current-nc248-power-descending-cell-ascending-round-robin-dedup-v1" :
      "caller-prespecified-native-cells-sorted-unique-v1");
    w.Key("scope");w.String(explicitAuditCells.empty() ?
      "one_final_sealed_snapshot_window; frozen_before_audit_history; no_truth_input" :
      "one_final_sealed_snapshot_window; prespecified_evaluation_cells; never_inference_or_publication");
    w.Key("selection_coverage");w.String("bounded_incomplete; not_complete_efficacy_audit");
    w.Key("selection_coherent_outputs_consumed");w.Bool(false);
    w.Key("input_sha256");w.String(config.fixedHypothesisAudit->inputSha256.c_str());
    w.Key("inputs");w.StartArray();
    for(size_t index=0;index<auditPins.size();++index) {
      w.StartObject();w.Key("snapshot");w.String(argv[firstFrame+int(index)]);
      w.Key("snapshot_sha256");w.String(auditPins[index].first.c_str());
      w.Key("sidecar_sha256");w.String(auditPins[index].second.c_str());w.EndObject();
    }
    w.EndArray();w.Key("strata");w.StartArray();w.Uint(1);
    for(size_t bank=1;bank<4;++bank)if(final.result.noncoherent.banks[bank].ready)w.Uint(1u<<bank);
    w.EndArray();
    w.Key("snapshot");w.String(argv[argc-1]);w.Key("snapshot_sha256");w.String(config.fixedHypothesisAudit->snapshotSha256.c_str());
    w.Key("sidecar_sha256");w.String(auditPins.back().second.c_str());
    w.Key("source_sha256");w.String(integration::DirectPathCoherentExperiment::planSha256(source.sourceHash).c_str());
    w.Key("rf_sha256");w.String(integration::DirectPathCoherentExperiment::planSha256(source.rfHash).c_str());
    w.Key("sequence");w.Uint64(config.fixedHypothesisAudit->sequence);w.Key("requested_cells");w.Uint64(cells.size());
    w.Key("cells");w.StartArray();for(auto cell:config.fixedHypothesisAudit->cells)w.Uint64(cell);w.EndArray();
    if(config.temporal.dyadicMinimumCoherence) {
      w.Key("dyadic_selection_policy");w.String(integration::DirectPathCoherentExperiment::dyadicAuditSelectionPolicy);
      w.Key("dyadic_hypotheses");w.StartArray();
      for(size_t index=0;index<cells.size();++index) {
        const auto& h=config.fixedHypothesisAudit->dyadicHypotheses[index];
        w.StartObject();w.Key("cell");w.Uint64(cells[index]);w.Key("depth");w.Uint(h.depth);
        w.Key("beam");w.Uint(h.beam);w.Key("phase");w.Uint(h.phase);
        w.Key("delay_motion");w.Int(h.motion.delay);w.Key("doppler_motion");w.Int(h.motion.doppler);w.EndObject();
      }
      w.EndArray();
    }
    w.EndObject();
    std::cout<<"audit_selection "<<buffer.GetString()<<'\n';
  }
  integration::coherent_replay::ExperimentReader reader(config,reduction);
  uint64_t ready=0,valid=0,auditWindows=0; double peak=0,coherence=0;
  bool gpuExecuted=false;
  for(int argument=firstFrame;argument<argc;++argument) {
    const auto rates=[&] {
      if(!auditEnabled) return reader.appendAll(argv[argument]);
      auto final=auditSnapshot(argv[argument]);
      const auto& pinned=auditPins.at(size_t(argument-firstFrame));
      require(final.second==pinned.second && integration::DirectPathCoherentExperiment::planSha256(
        final.first.sidecar.snapshotHash)==pinned.first,
        "Native audit snapshot or sidecar changed after selection");
      return reader.appendAll(final.first);
    }();
    for (const auto& rate : rates) {
    const auto& result=rate.result;
    std::array<uint64_t,3> selectedPeaks{UINT64_MAX,UINT64_MAX,UINT64_MAX};
    std::cout<<"frame="<<(argument-firstFrame+1)<<" rate_index="<<rate.rateIndex
      <<" migration_rate_bins_per_second="<<rate.delayRateBinsPerSecond
      <<" rate_corrected_fallback="<<rate.rateCorrectedFallback
      <<" per_rate_trials="<<rate.declaredPerCellTrials
      <<" combined_trials="<<rate.combinedPerCellTrials
      <<" refined_phase="<<config.temporal.refineDopplerPhase
      <<" pilot_coherence="<<(rate.measuredPilot?rate.measuredPilot->coherence:0)
      <<" interpolation_white_noise_gain="<<rate.whiteNoiseGain<<" reason="<<result.reason;
    for(size_t index=0;index<result.banks.size();++index) {
      const auto& bank=result.banks[index];
      gpuExecuted|=bank.gpuReductionExecuted;
      uint64_t bankValid=0,hybridCoherent=0,hybridFallback=0;
      double bankPeak=0,bankCoherence=0;
      if(bank.ready) {
        ++ready;
        bankValid=std::count(bank.valid.begin(),bank.valid.end(),uint8_t(1));
        for(size_t cell=0;cell<bank.valid.size();++cell)if(bank.valid[cell]) {
          const auto columns=bank.map->get_nCols();
          const double amplitude=std::abs(bank.map->data[cell/columns][cell%columns]);
          if(selectedPeaks[index]==UINT64_MAX || amplitude>bankPeak) {
            bankPeak=amplitude; selectedPeaks[index]=cell;
          }
          bankCoherence=std::max(bankCoherence,bank.coherence[cell]);
        }
        valid+=bankValid;peak=std::max(peak,bankPeak);coherence=std::max(coherence,bankCoherence);
      }
      for(size_t cell=0;cell<result.noncoherent.banks[index+1].motion.size();++cell) {
        const auto selected=result.hybridAt(index,cell);
        if(selected.valid) {
          if(selected.coherent) ++hybridCoherent; else ++hybridFallback;
        }
      }
      std::cout<<" depth"<<bank.depth<<"_ready="<<bank.ready
        <<" depth"<<bank.depth<<"_valid="<<bankValid
        <<" depth"<<bank.depth<<"_peak="<<bankPeak
        <<" depth"<<bank.depth<<"_max_coherence="<<bankCoherence
        <<" depth"<<bank.depth<<"_cpu_workers="<<bank.directCpuWorkers
        <<" depth"<<bank.depth<<"_gpu="<<bank.gpuReductionExecuted
        <<" depth"<<(2u<<index)<<"_hybrid_coherent="<<hybridCoherent
        <<" depth"<<(2u<<index)<<"_hybrid_fallback="<<hybridFallback;
    }
    if(result.fixedHypothesisCfar) {
      const auto& cfar=*result.fixedHypothesisCfar;
      std::cout<<" union_available="<<cfar.available<<" union_declared_trials="<<cfar.declaredTrials
        <<" union_family_pfa="<<cfar.familyPfa<<" union_hypothesis_pfa="<<cfar.hypothesisPfa
        <<" union_declared_search_trials="<<cfar.declaredSearchTrials<<" union_evaluated="<<cfar.evaluated
        <<" union_accepted_events="<<cfar.acceptedEvents<<" union_candidates="<<cfar.candidates.size()
        <<" union_depth2_cells="<<cfar.acceptedCells[0]<<" union_depth4_cells="<<cfar.acceptedCells[1]
        <<" union_depth8_cells="<<cfar.acceptedCells[2]<<" union_work_bound="<<cfar.workBound
        <<" union_byte_bound="<<cfar.byteBound<<" union_repairs="<<cfar.repairs<<" union_ms="<<cfar.milliseconds
        <<" union_candidate_capacity="<<cfar.candidateCapacity
        <<" union_policy_sha256="<<result.producer().configurationSha256
        <<" union_reason="<<std::quoted(cfar.reason);
    }
    std::cout<<" null_calibrated="<<result.nullCalibrated<<'\n';
    peakReceipt(rate,selectedPeaks,uint64_t(argument-firstFrame+1));
    if(result.fixedHypothesisAudit) {
      require(argument==argc-1 && ++auditWindows==1, "Native audit emitted outside its frozen final window");
      auditReceipt(config,rate,executableHash,!explicitAuditCells.empty());
      require(result.fixedHypothesisAudit->available && result.fixedHypothesisAudit->complete,
        "Cell audit refused its declared hypotheses or resource/support contract; inspect audit_result");
      if(config.temporal.dyadicMinimumCoherence)
        dyadicReceipt(reader,config,rate,dyadicLineages,dyadicNoncoherentPowers,
          uint64_t(argument-firstFrame+1),
          explicitAuditCells.empty());
      if(dyadicPhaseFamily)
        dyadicReceipt(reader,config,rate,dyadicLineages,dyadicNoncoherentPowers,
          uint64_t(argument-firstFrame+1), explicitAuditCells.empty(), true);
      if(!trajectoryTrials.empty()) trajectoryReceipt(reader,config,rate,executableHash);
    }
    if(result.fixedHypothesisCfar) for(const auto& candidate:result.fixedHypothesisCfar->candidates) {
      const uint32_t bank=candidate.fixed.depth==2?0:candidate.fixed.depth==4?1:2;
      const auto& window=result.fixedHypothesisCfar->windows[bank];
      std::cout<<"union_candidate frame="<<(argument-firstFrame+1)<<" cell="<<candidate.cell
        <<" hypothesis="<<candidate.hypothesis<<" depth="<<candidate.fixed.depth<<" beam="<<candidate.fixed.beam
        <<" delay_motion="<<int(candidate.fixed.motion.delay)<<" doppler_motion="<<int(candidate.fixed.motion.doppler)
        <<" phase="<<candidate.fixed.phase<<" delay="<<candidate.delay<<" doppler="<<candidate.doppler
        <<" snr="<<candidate.snr<<" ratio="<<candidate.ratio<<" epoch="<<window.epoch
        <<" newest_sequence="<<window.newestSequence<<'\n';
    }
    }
  }
  require(!auditEnabled || auditWindows==1, "Frozen native audit window was not evaluated");
  std::cout<<"COMPLETE frames="<<(argc-firstFrame)<<" ready_banks="<<ready
    <<" valid_cells="<<valid<<" peak="<<peak<<" max_coherence="<<coherence
    <<" null_calibrated=0 detector_mutation=0 gpu_execution="<<gpuExecuted
    <<" coherent_reduction="<<reductionMode<<" offline_cpu_workers="<<config.temporal.offlineCpuWorkers<<'\n';
  return 0;
}catch(const std::exception& error){std::cerr<<"FAIL coherent-replay-inspect: "<<error.what()<<'\n';return 1;}
