// Independent oracle for all three device weight outputs and the pilot history
// receipt.
namespace beam_calibration_fixture {
using namespace blah2;
using Z = std::complex<double>;
using F = std::complex<float>;
using Stamp = integration::matched_cfar::FrameStamp;
struct FixtureConfig {
  uint32_t inputChannels = 4;
  struct {
    uint32_t channels = 4;
  } geometry;
  struct {
    double diagonalLoading = .02;
  } reference;
  struct {
    uint32_t beams = 135, mode = 1;
    double frequencyHz = 100e6, directPathNullDb = 12, radiusM = .5,
           element0Rad = .13, elementStepRad = 1.5707963267948966,
           directPathAzimuthRad = .45;
    std::vector<F> manifoldResponses, directResponse;
  } fusion;
  struct {
    uint32_t bearingReferenceAnchor = 0;
    std::vector<uint32_t> bearingChannelMapping;
    std::vector<F> bearingManifoldResponses;
  } postprocess;
};
void compareCalibration(Context &ctx, bool measured, bool whiten,
                        uint32_t fixed) {
  FixtureConfig config;
  auto &f = config.fusion;
  f.mode = whiten ? 2 : 1;
  CoherentBeamBank::Config b;
  b.frequencyHz = f.frequencyHz;
  b.directPathAzimuthRad = f.directPathAzimuthRad;
  b.directPathNullDb = f.directPathNullDb;
  b.beams = f.beams;
  for (uint32_t c = 0; c < 4; ++c) {
    auto angle = f.element0Rad + c * f.elementStepRad;
    b.positionsM.push_back(
        {f.radiusM * std::cos(angle), f.radiusM * std::sin(angle), 0});
  }
  if (measured) {
    for (uint32_t i = 0; i < 4 * f.beams; ++i)
      f.manifoldResponses.emplace_back(.2 + .006 * (i % 7), .3 - .01 * (i % 9));
    for (uint32_t c = 0; c < 4; ++c)
      f.directResponse.emplace_back(.3 - .017 * c, .1 + .03 * c);
    b.measuredResponses.assign(f.manifoldResponses.begin(),
                               f.manifoldResponses.end());
    b.measuredDirectResponse.assign(f.directResponse.begin(),
                                    f.directResponse.end());
  }
  CoherentBeamBank cpu(b);
  std::vector<Z> w{{.13, .31}, {-.44, .1}, {.32, -.16}, {.06, .51}};
  cpu.calibrate(w);
  constexpr uint32_t bearing = 7;
  config.postprocess.bearingReferenceAnchor = fixed;
  config.postprocess.bearingChannelMapping = {2, 0, 3, 1};
  if (measured && fixed != 2)
    for (uint32_t i = 0; i < 4 * bearing; ++i)
      config.postprocess.bearingManifoldResponses.emplace_back(
          .3 + .009 * i, .22 - .013 * (i % 5));
  const std::array<uint32_t, 8> K{0, 11, 0, 15, 0, 0, 0, 17};
  ResidentBeamCalibration owner(ctx, config, &cpu, bearing, 0, .5, K);
  auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
  const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  Buffer ref(ctx, 465 * 4, local), refInput(ctx, 465 * 4, host),
      ordinary(ctx, 4 * f.beams * 8, local),
      refine(ctx, 4 * bearing * 8, local),
      ordinaryResult(ctx, ordinary.bytes, host),
      refineResult(ctx, refine.bytes, host),
      result(ctx, 4 * f.beams * 16 + 48 * 4, host);
  auto *m = static_cast<uint32_t *>(refInput.mapped);
  std::fill_n(m, 465, 0);
  m[452] = 0x504c5431u;
  m[453] = 3;
  m[455] = m[16] = 512;
  m[132] = 4;
  m[464] = whiten;
  auto wr = [&](uint32_t o, Z value) { std::memcpy(m + o, &value, 16); };
  std::array<Z, 64> cov{};
  for (uint32_t c = 0; c < 4; ++c) {
    wr(136 + 4 * c, w[c]);
    cov[c * 4 + c] = .2 + c * .17;
  }
  for (uint32_t c = 0; c < 16; ++c)
    wr(192 + 4 * c, cov[c]);
  const auto scales = resident_fusion::whiteningScales(
      cov.data(), w.data(), 4, config.reference.diagonalLoading, whiten);
  const Z gauge = w[0] / std::abs(w[0]);
  wr(460, gauge);
  struct Age {
    uint64_t base;
    Stamp stamp;
  };
  std::array<Age, 1> a;
  for (uint32_t frame = 1; frame <= 10; ++frame) {
    Stamp st{7, frame, 10 * frame, 10 * frame + 10, frame, 19, 2, 1, 0};
    uint32_t slot = (frame - 1) % 9;
    Z pilot = frame == 2 ? Z(.1, 0) : std::polar(.83, .13 * frame);
    wr(456, pilot);
    refInput.flush(0, refInput.bytes);
    a[0] = {slot, st};
    submitMatchedCommand(ctx, [&](VkCommandBuffer cb) {
      VkBufferCopy input{0, 0, ref.bytes};
      vkCmdCopyBuffer(cb, refInput.handle, ref.handle, 1, &input);
      barrier(cb);
      owner.record(cb, ref, &ordinary, &refine, st, slot);
      auto lease = owner.lease(a, 1, 1);
      VkBufferCopy output{uint64_t(lease.offsets[0]) * 16, 0, 4 * f.beams * 16},
          receipt{0, 4 * f.beams * 16, 48 * 4};
      vkCmdCopyBuffer(cb, lease.buffer->handle, result.handle, 1, &output);
      vkCmdCopyBuffer(cb, lease.eligibility->handle, result.handle, 1,
                      &receipt);
      VkBufferCopy full{0, 0, ordinary.bytes}, fine{0, 0, refine.bytes};
      vkCmdCopyBuffer(cb, ordinary.handle, ordinaryResult.handle, 1, &full);
      vkCmdCopyBuffer(cb, refine.handle, refineResult.handle, 1, &fine);
      VkMemoryBarrier read{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      read.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &read, 0, nullptr,
                           0, nullptr);
    });
    result.invalidate(0, result.bytes);
    ordinaryResult.invalidate(0, ordinaryResult.bytes);
    refineResult.invalidate(0, refineResult.bytes);
    auto *x = (Z *)result.mapped;
    auto *status = (uint32_t *)(x + 4 * f.beams);
    uint32_t streak = frame == 1 ? 1 : frame - 2;
    uint32_t mask =
        (streak >= 2 ? 1 : 0) | (streak >= 4 ? 2 : 0) | (streak >= 8 ? 4 : 0);
    if (status[0] != mask || status[1] != (frame != 2) || status[2] != streak ||
        status[3] || status[20] != K[mask] ||
        memcmp(status + 4, &st, sizeof(st)))
      throw std::runtime_error("eligibility/stamp");
    Z correction = frame == 2 ? Z(1) : std::conj(pilot) / std::abs(pilot),
      g = frame == 2 ? Z(1) : gauge;
    auto *ordinaryOut = static_cast<const F *>(ordinaryResult.mapped);
    for (uint32_t beam = 0; beam < f.beams; ++beam) {
      auto refWeights = cpu.calibratedWeights()[beam];
      std::array<Z, 8> exp{}, steering{};
      if (measured)
        exp = resident_fusion::measuredWeights(
            f.manifoldResponses, f.directResponse, f.beams, 4, beam, w.data(),
            scales.data(), 1 - pow(10., -f.directPathNullDb / 20), whiten);
      else {
        for (uint32_t c = 0; c < 4; ++c) {
          double theta = f.element0Rad + c * f.elementStepRad;
          double relative =
              6.283185307179586476925286766559 * f.frequencyHz / 299792458.0 *
              f.radiusM *
              (cos(theta - 6.283185307179586476925286766559 * beam / f.beams) -
               cos(theta - f.directPathAzimuthRad));
          steering[c] = w[c] * std::polar(1., -relative);
        }
        exp = resident_fusion::calibratedWeights(
            steering, 4, w.data(), scales.data(),
            1 - pow(10., -f.directPathNullDb / 20), whiten);
      }
      for (uint32_t c = 0; c < 4; ++c) {
        if (std::abs(x[beam * 4 + c] - (refWeights[c] * g) * correction) >
            2e-12)
          throw std::runtime_error("coherent numeric");
        if (ordinaryOut[4 * beam + c] != F(std::conj(exp[c])))
          throw std::runtime_error("ordinary numeric");
      }
    }
    constexpr double tau = 6.283185307179586476925286766559;
    const auto &bman = config.postprocess.bearingManifoldResponses;
    const uint32_t db =
        uint32_t(std::llround(f.directPathAzimuthRad * bearing / tau)) %
        bearing;
    for (uint32_t beam = 0; beam < bearing; ++beam) {
      std::array<Z, 8> anchor{}, steer{};
      for (uint32_t c = 0; c < 4; ++c) {
        double theta =
            f.element0Rad +
            config.postprocess.bearingChannelMapping[c] * f.elementStepRad;
        double wave = tau * f.frequencyHz / 299792458.0;
        if (!fixed)
          anchor[c] = w[c];
        else if (!bman.empty())
          anchor[c] = bman[db * 4 + c];
        else
          anchor[c] = std::polar(1., -wave * f.radiusM *
                                         cos(theta - f.directPathAzimuthRad));
        if (!bman.empty())
          steer[c] = fixed ? Z(bman[beam * 4 + c])
                           : w[c] * Z(bman[beam * 4 + c] / bman[db * 4 + c]);
        else
          steer[c] = std::conj(bearing_steering::mapCoefficient(
              anchor[c], wave * f.radiusM *
                             (cos(theta - tau * beam / bearing) -
                              cos(theta - f.directPathAzimuthRad))));
      }
      const bool valid = fixed != 2 || bearing_steering::normalizeModel(
                                           steer.data(), 4, w.data(), true);
      std::array<Z, 8> coeff{};
      if (valid)
        coeff = resident_fusion::calibratedWeights(
            steer, 4, anchor.data(), scales.data(),
            1 - pow(10., -f.directPathNullDb / 20), whiten);
      auto *bout = static_cast<const F *>(refineResult.mapped);
      for (uint32_t c = 0; c < 4; ++c)
        if (bout[4 * beam + c] != F(std::conj(coeff[c])))
          throw std::runtime_error("bearing numeric");
    }
  }
}

inline void run(blah2::Context &context) {
  for (bool measured : {false, true})
    for (bool whiten : {false, true})
      for (uint32_t referenceAnchor : {0u, 1u, 2u})
        compareCalibration(context, measured, whiten, referenceAnchor);
}
} // namespace beam_calibration_fixture
