#pragma once

#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace blah2::integration {

// Prior-only alpha reservation. Tokens share this immutable object; neither
// unavailable depths nor later cancellation can shrink its planned family.
struct CausalContinuationCohort {
  static constexpr double continuationFraction = .25, ordinaryFraction = .75;
  static constexpr const char* jointPolicy = "ordinary-three-quarters-causal-endpoint-quarter-measured-credit-v2";
  static constexpr uint32_t maximumIdentities = 32, endpointModels = 2;
  static constexpr std::array<uint32_t, 3> depths{2, 4, 8};
  uint64_t epoch = 0, frozenSequence = 0, spanSamples = 0, hopSamples = 0;
  std::vector<std::string> plannedTrackIds;
  uint32_t reservedTrials = 0;
  double familyPfa = 0, testPfa = 0;
  std::array<uint64_t, 3> dueSequences{};

  void reserve() {
    reservedTrials = uint32_t(plannedTrackIds.size()) * depths.size() * endpointModels;
    testPfa = reservedTrials ? familyPfa / reservedTrials : 0;
    dueSequences = {};
    if (!spanSamples || !hopSamples) return;
    const uint64_t fresh = spanSamples / hopSamples + bool(spanSamples % hopSamples);
    if (fresh > UINT64_MAX - frozenSequence ||
        fresh + frozenSequence > UINT64_MAX - (depths.back() - 1)) return;
    for (size_t index = 0; index < depths.size(); ++index)
      dueSequences[index] = frozenSequence + fresh + depths[index] - 1;
  }
  bool valid() const {
    if (!epoch || !frozenSequence || plannedTrackIds.size() > maximumIdentities ||
        reservedTrials != plannedTrackIds.size() * depths.size() * endpointModels ||
        !std::isfinite(familyPfa) || familyPfa <= 0 || familyPfa >= 1 ||
        !std::isfinite(testPfa) || (reservedTrials && testPfa <= 0) ||
        testPfa != (reservedTrials ? familyPfa / reservedTrials : 0)) return false;
    for (size_t index = 0; index < plannedTrackIds.size(); ++index) {
      if (plannedTrackIds[index].empty()) return false;
      for (size_t older = 0; older < index; ++older)
        if (plannedTrackIds[index] == plannedTrackIds[older]) return false;
    }
    if (!spanSamples || !hopSamples)
      return !spanSamples && !hopSamples && dueSequences == std::array<uint64_t, 3>{};
    const uint64_t fresh = spanSamples / hopSamples + bool(spanSamples % hopSamples);
    if (fresh > UINT64_MAX - frozenSequence ||
        fresh + frozenSequence > UINT64_MAX - (depths.back() - 1)) return false;
    for (size_t index = 0; index < depths.size(); ++index)
      if (dueSequences[index] != frozenSequence + fresh + depths[index] - 1) return false;
    return true;
  }
  bool permitsToken(const std::string& id, uint64_t tokenEpoch, uint64_t tokenFrozen,
      uint64_t tokenDue, uint32_t depth, uint32_t model, double currentFamilyPfa) const {
    if (!valid() || !reservedTrials || !spanSamples || !hopSamples ||
        epoch != tokenEpoch || frozenSequence != tokenFrozen ||
        model >= endpointModels || familyPfa != currentFamilyPfa) return false;
    bool planned = false;
    for (const auto& candidate : plannedTrackIds) if (candidate == id) planned = true;
    if (!planned) return false;
    for (size_t index = 0; index < depths.size(); ++index)
      if (depths[index] == depth) return tokenDue == dueSequences[index];
    return false;
  }
  // One bounded bit per planned identity/endpoint. Repeated tokens cannot
  // expand the immutable family, even when the same cohort pointer is reused.
  static const char* admitEndpoint(std::array<const CausalContinuationCohort*,3>& cohorts,
      std::array<uint64_t,3>& masks,const CausalContinuationCohort* cohort,
      uint32_t depth,const std::string& id,uint32_t model) {
    const auto at=std::find(depths.begin(),depths.end(),depth);
    if(at==depths.end()||!cohort||cohort->plannedTrackIds.size()>maximumIdentities||model>=endpointModels)
      return "causal_endpoint_family_invalid";
    const size_t index=size_t(at-depths.begin());
    if(cohorts[index]&&cohorts[index]!=cohort)return "causal_co_maturing_cohort_collision";
    const auto& ids=cohort->plannedTrackIds;
    const auto found=std::find(ids.begin(),ids.end(),id);
    if(found==ids.end())return "causal_endpoint_family_invalid";
    const uint64_t bit=uint64_t(1)<<(endpointModels*size_t(found-ids.begin())+model);
    if(masks[index]&bit)return "causal_duplicate_endpoint_token";
    cohorts[index]=cohort;masks[index]|=bit;return nullptr;
  }
  // Every depth charges all planned identities and both endpoints, including
  // omitted tests. One immutable cohort per depth can mature at this endpoint.
  // The permanent cap is not refunded to ordinary power when no token is due.
  static bool endpointCharge(const std::array<const CausalContinuationCohort*,3>& cohorts,
      uint64_t epoch,uint64_t sequence,double family,double& charge,uint64_t& trials) {
    charge=0;trials=0;uint32_t depthsPresent=0;
    if(!epoch||!sequence||!std::isfinite(family)||family<=0||family>=1)return false;
    for(size_t i=0;i<cohorts.size();++i)if(const auto* cohort=cohorts[i]) {
      if(!cohort->valid()||!cohort->reservedTrials||!cohort->spanSamples||!cohort->hopSamples||cohort->epoch!=epoch||
          cohort->dueSequences[i]!=sequence||cohort->familyPfa!=family)return false;
      ++depthsPresent;trials+=cohort->plannedTrackIds.size()*endpointModels;
    }
    // valid() binds testPfa=family/(3*2*N). Avoid summation-rounding drift:
    // each full planned depth spends exactly one third of that same family.
    charge=family*(double(depthsPresent)/depths.size());
    return charge<=family;
  }
};

} // namespace blah2::integration
