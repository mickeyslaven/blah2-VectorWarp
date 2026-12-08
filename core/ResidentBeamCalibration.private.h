#pragma once
#include "ResidentBeamCalibrationShader.h"
// Source numerical preparation uses only the current device reference and an
// immutable coefficient table. A single submission owns both the age slot and
// its endpoint receipt before any fusion or temporal work may consume it.
class ResidentBeamCalibration {
  using Complex = std::complex<double>;
  using Stamp = integration::matched_cfar::FrameStamp;
  struct Push {
    uint32_t count = 0, mode = 0, channels = 0, beams = 0, slot = 0,
             targets = 0, anchors = 0, measured = 0, fixedSite = 0,
             projected = 0, whiten = 0, restart = 0, anchorChannel = 0;
  };
  Context &ctx_;
  std::unique_ptr<Buffer> constants_, initialConstants_, history_, receipt_,
      endpoint_, dummy_;
  std::unique_ptr<Kernel> kernel_;
  std::array<Push, 4> operations_{};
  std::array<Stamp, 9> sources_{};
  Stamp last_{};
  uint32_t weights_ = 0;
  uint64_t boundMetaId_ = 0, boundFusionId_ = 0, boundBearingId_ = 0;
  template <class Config>
  void ordinary(const Config &config, uint32_t beams, bool refinement,
                std::vector<Complex> &table) {
    if (!beams)
      return;
    const auto &f = config.fusion;
    const auto &post = config.postprocess;
    const uint32_t n = config.geometry.channels, mode = refinement ? 3 : 2;
    auto &op = operations_[mode];
    op.count = op.beams = beams;
    op.channels = n;
    op.mode = mode;
    op.fixedSite = refinement && post.bearingReferenceAnchor != 0;
    op.projected = refinement && post.bearingReferenceAnchor == 2;
    const bool measuredFusion = !refinement && !f.manifoldResponses.empty();
    const bool measuredBearing =
        refinement && !post.bearingManifoldResponses.empty();
    op.measured = measuredFusion || measuredBearing;
    constexpr double tau = 6.283185307179586476925286766559;
    const double wave = tau * f.frequencyHz / 299792458.0;
    const double directAngle =
        std::fmod(std::fmod(f.directPathAzimuthRad, tau) + tau, tau);
    const uint32_t directBeam =
        uint32_t(std::llround(directAngle * beams / tau)) % beams;
    const auto element = [&](uint32_t channel) {
      const uint32_t physical = refinement
                                    ? blah2::bearing_steering::physicalElement(
                                          channel, post.bearingChannelMapping)
                                    : channel;
      return f.element0Rad + physical * f.elementStepRad;
    };
    op.anchors = uint32_t(table.size());
    for (uint32_t c = 0; c < n; ++c) {
      const auto fixed =
          measuredBearing
              ? Complex(
                    post.bearingManifoldResponses[uint64_t(directBeam) * n + c])
              : std::polar(1.0,
                           -wave * f.radiusM *
                               std::cos(element(c) - f.directPathAzimuthRad));
      table.push_back(fixed);
    }
    op.targets = uint32_t(table.size());
    for (uint32_t b = 0; b < beams; ++b)
      for (uint32_t c = 0; c < n; ++c) {
        const uint64_t at = uint64_t(b) * n + c;
        if (measuredFusion)
          table.push_back(Complex(f.manifoldResponses[at]) /
                          Complex(f.directResponse[c]));
        else if (measuredBearing) {
          const auto numerator = post.bearingManifoldResponses[at];
          table.push_back(
              op.fixedSite
                  ? Complex(numerator)
                  : Complex(
                        numerator /
                        post.bearingManifoldResponses[uint64_t(directBeam) * n +
                                                      c]));
        } else {
          const double relative =
              wave * f.radiusM *
              (std::cos(element(c) - tau * double(b) / beams) -
               std::cos(element(c) - f.directPathAzimuthRad));
          table.push_back(std::polar(1.0, -relative));
        }
      }
  }

public:
  template <class Config>
  ResidentBeamCalibration(Context &ctx, const Config &config,
                          const CoherentBeamBank *beam, uint32_t refinements,
                          uint32_t anchor, double minimumPilot,
                          const std::array<uint32_t, 8> &budgets)
      : ctx_(ctx) {
    const uint32_t n = config.geometry.channels,
                   b = beam ? uint32_t(beam->calibratedWeights().size()) : 0;
    if (!n || n > 8 || b > 360 || refinements > 36000 ||
        !(minimumPilot > 0 && minimumPilot <= 1) ||
        anchor >= config.inputChannels || budgets[0] ||
        std::any_of(budgets.begin(), budgets.end(),
                    [](auto k) { return k > 4096; }))
      throw std::invalid_argument("Resident GPU calibration geometry invalid");
    const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    std::vector<Complex> table{
        {minimumPilot, config.reference.diagonalLoading},
        {1.0 - std::pow(10.0, -config.fusion.directPathNullDb / 20.0), 0}};
    for (uint32_t k : budgets)
      table.emplace_back(k, 0);
    operations_[0].count = 1;
    operations_[0].channels = n;
    operations_[0].beams = b;
    operations_[0].anchorChannel = anchor;
    operations_[0].whiten = config.fusion.mode == 2;
    if (beam) {
      const auto recipe = beam->calibrationRecipe();
      auto &op = operations_[1];
      if (recipe.channels != n || recipe.beams != b)
        throw std::invalid_argument(
            "Resident coherent calibration source differs");
      op = {b, 1, n, b};
      op.measured = !recipe.direct.empty();
      op.anchors = uint32_t(table.size());
      if (op.measured) {
        table.insert(table.end(), recipe.direct.begin(), recipe.direct.end());
        for (auto z : recipe.direct)
          table.emplace_back(
              std::scalbn(1., -std::ilogb(std::max(std::abs(z.real()),
                                                   std::abs(z.imag())))),
              0);
      } else {
        table.insert(table.end(), recipe.idealDirect.begin(),
                     recipe.idealDirect.end());
      }
      op.targets = uint32_t(table.size());
      table.insert(table.end(), recipe.target.begin(), recipe.target.end());
      ordinary(config, config.fusion.beams, false, table);
      ordinary(config, refinements, true, table);
    }
    weights_ = n * b;
    constants_ = std::make_unique<Buffer>(ctx, table.size() * 16, local);
    initialConstants_ = std::make_unique<Buffer>(
        ctx, table.size() * 16, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    std::memcpy(initialConstants_->mapped, table.data(), table.size() * 16);
    initialConstants_->flush(0, table.size() * 16);
    history_ = std::make_unique<Buffer>(
        ctx, std::max<uint64_t>(16, uint64_t(weights_) * 16 * 9), local);
    receipt_ = std::make_unique<Buffer>(ctx, 48 * 4, local);
    endpoint_ = std::make_unique<Buffer>(ctx, sizeof(Stamp), local);
    dummy_ = std::make_unique<Buffer>(ctx, 16, local);
    kernel_ = std::make_unique<Kernel>(ctx, resident_beam_calibration::shader,
                                       std::vector<Buffer *>(7, dummy_.get()),
                                       sizeof(Push));
  }
  void record(VkCommandBuffer cb, Buffer &metadata, Buffer *fusion,
              Buffer *bearing, const Stamp &stamp, uint32_t slot) {
    if (slot >= 9 || !stamp.valid() || stamp.batch ||
        &metadata.context != &ctx_ ||
        (!(metadata.properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) ||
        metadata.bytes < 465u * 4u)
      throw std::invalid_argument(
          "Resident calibration source receipt invalid");
    if (last_.valid() &&
        (last_.epoch != stamp.epoch || last_.plan != stamp.plan ||
         last_.lane != stamp.lane || stamp.sequence != last_.sequence + 1 ||
         stamp.sourceGeneration <= last_.sourceGeneration))
      throw std::invalid_argument("Resident calibration source discontinuity");
    const auto fits = [&](const Push &op, Buffer *v) {
      return !op.count ||
             (v && &v->context == &ctx_ &&
              (v->properties & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
              v->bytes >= uint64_t(op.channels) * op.beams * 8);
    };
    if (!fits(operations_[2], fusion) || !fits(operations_[3], bearing))
      throw std::invalid_argument("Resident fusion output extent differs");
    if (metadata.id != boundMetaId_ ||
        (fusion ? fusion->id : 0u) != boundFusionId_ ||
        (bearing ? bearing->id : 0u) != boundBearingId_) {
      kernel_->bindBuffers({&metadata, constants_.get(), history_.get(),
                            fusion ? fusion : dummy_.get(),
                            bearing ? bearing : dummy_.get(), receipt_.get(),
                            endpoint_.get()});
      boundMetaId_ = metadata.id;
      boundFusionId_ = fusion ? fusion->id : 0u;
      boundBearingId_ = bearing ? bearing->id : 0u;
    }
    if (!last_.valid()) {
      const VkBufferCopy config{0, 0, constants_->bytes};
      vkCmdCopyBuffer(cb, initialConstants_->handle, constants_->handle, 1,
                      &config);
    }
    vkCmdUpdateBuffer(cb, endpoint_->handle, 0, sizeof(stamp), &stamp);
    barrier(cb);
    // Mode 0 updates receipt/constants; modes 1/2/3 write disjoint outputs (history/fusion/bearing) and run in parallel!
    if (operations_[0].count) {
      auto op = operations_[0];
      op.slot = slot;
      op.restart = !last_.valid();
      kernel_->appendWide(cb, op, op.count);
      computeBarrier(cb);
    }
    bool ranOutputs = false;
    for (size_t idx = 1; idx < operations_.size(); ++idx) {
      if (operations_[idx].count) {
        auto op = operations_[idx];
        op.slot = slot;
        op.restart = !last_.valid();
        kernel_->appendWide(cb, op, op.count);
        ranOutputs = true;
      }
    }
    if (ranOutputs) computeBarrier(cb);
    last_ = stamp;
    sources_[slot] = stamp;
  }
  void reset() {
    sources_ = {};
    last_ = {};
  }
  Buffer &eligibilityBuffer() const { return *receipt_; }
  template <class Ages>
  MatchedDescriptorVulkan::NativeWeights lease(const Ages &ages, uint32_t depth,
                                               uint64_t frameElements) const {
    MatchedDescriptorVulkan::NativeWeights result;
    result.buffer = history_.get();
    result.eligibility = receipt_.get();
    if (!frameElements || depth > 8 || !last_.valid())
      throw std::invalid_argument("Resident calibration lease unavailable");
    for (uint32_t age = 0; age < depth; ++age) {
      const auto &a = ages[age];
      const uint64_t slot = a.base / frameElements;
      if (slot >= 9 || a.base % frameElements ||
          std::memcmp(&sources_[slot], &a.stamp, sizeof(Stamp)))
        throw std::invalid_argument(
            "Resident calibrated weights and CAF slot differ");
      result.stamps[age] = a.stamp;
      result.offsets[age] = uint32_t(slot) * weights_;
    }
    return result;
  }
};
