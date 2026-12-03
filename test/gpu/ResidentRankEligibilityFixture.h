// Device capacity is applied to the ratio-ranked list before selected CUTs
// are sorted into the deterministic family publication order.
inline void residentRankEligibilityParity(blah2::Context &context) {
  namespace cf = blah2::integration::matched_cfar;
  constexpr uint32_t columns = 19, maxKeep = 8;
  const cf::FrameStamp stamp{41, 9, 20, 30, 19, 91, 2, 1, 0};
  cf::RankRequest request;
  request.frame = stamp;
  request.shape = {1, columns, 0, 5, 0, 1, 16, maxKeep, 0, maxKeep, 0};
  for (uint32_t c = 0; c < columns; ++c)
    request.axes.push_back(c);
  request.axes.insert(request.axes.end(), {0, 0, 1, 1});
  std::array<uint32_t, columns * 5> words{};
  for (uint32_t c = 0; c < columns; ++c) {
    const std::complex<double> z(c == 3    ? 10
                                 : c == 9  ? 30
                                 : c == 15 ? 20
                                           : 1,
                                 0);
    std::memcpy(words.data() + c * 5, &z, sizeof(z));
    words[c * 5 + 4] = 1;
  }
  const auto local = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
  blah2::Buffer maxima(context, sizeof(words), local),
      source(context, sizeof(stamp), local), control(context, 21 * 4, local),
      out(context, 12 + maxKeep * sizeof(cf::Peak),
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
  blah2::MatchedPeakRankVulkan rank(context, true);
  for (uint32_t k : {2u, 0u, 8u}) {
    std::array<uint32_t, 21> state{};
    state[20] = k;
    std::memcpy(state.data() + 4, &stamp, sizeof(stamp));
    if (k == 8)
      state[4] ^= 1u;
    if (!rank.prepare(request, &maxima, &source, &control))
      throw std::runtime_error("GPU rank eligibility binding refused");
    blah2::submitMatchedCommand(
        context,
        [&](VkCommandBuffer cb) {
          vkCmdUpdateBuffer(cb, maxima.handle, 0, sizeof(words), words.data());
          vkCmdUpdateBuffer(cb, source.handle, 0, sizeof(stamp), &stamp);
          vkCmdUpdateBuffer(cb, control.handle, 0, sizeof(state), state.data());
          rank.record(cb);
          VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
          barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
          barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
          vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &barrier,
                               0, nullptr, 0, nullptr);
          const VkBufferCopy counts{0, 0, 12},
              peaks{0, 12, maxKeep * sizeof(cf::Peak)};
          vkCmdCopyBuffer(cb, rank.statusBuffer().handle, out.handle, 1,
                          &counts);
          vkCmdCopyBuffer(cb, rank.selectedByCellBuffer().handle, out.handle, 1,
                          &peaks);
          barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
          barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
          vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0,
                               nullptr, 0, nullptr);
        },
        [&] {
          if (!rank.retireAfterFence())
            throw std::runtime_error("GPU rank eligibility fence failed");
        });
    out.invalidate(0, out.bytes);
    const auto *counts = static_cast<const uint32_t *>(out.mapped);
    if (k == 8) {
      if (!counts[1])
        throw std::runtime_error("GPU rank accepted stale eligibility");
      continue;
    }
    if (counts[1] || counts[2] != k)
      throw std::runtime_error("GPU rank reported incorrect eligible prefix");
    std::array<cf::Peak, maxKeep> peaks{};
    for (size_t i = 0; i < peaks.size(); ++i) {
      const auto* record = counts + 3 + 4 * i;
      std::memcpy(&peaks[i].ratio, record, sizeof(double));
      peaks[i].cell = record[2];
      peaks[i].valid = record[3];
    }
    if (k == 2 && (!peaks[0].valid || !peaks[1].valid || peaks[0].cell != 9 ||
                   peaks[1].cell != 15))
      throw std::runtime_error(
          "GPU rank selected cells before strength ordering");
    for (uint32_t i = k; i < maxKeep; ++i)
      if (peaks[i].valid)
        throw std::runtime_error("GPU rank retained a masked CUT");
  }
}
