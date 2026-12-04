#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "CoherentReductionBackend.h"
#include "CoherentReductionWire.h"
#include "MatchedFamilyCfar.h"
#include "MatchedPeakRank.h"
#include "process/ambiguity/GpuArtifactBinding.h"
#include "process/ambiguity/GpuWorkerLifetime.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/random.h>
#endif

extern char** environ;
#include "process/ambiguity/GpuWorkerTransport.private.h"

namespace blah2::integration {
namespace coherent_gpu {
namespace {
using Reduction = CoherentReduction;
using Clock = std::chrono::steady_clock;
struct Message {
  uint32_t tag = protocol, op = 0, status = uint32_t(Reduction::Status::unavailable), available = 0;
  uint64_t nonce = 0, sequence = 0, count = 0;
};
void sendMessage(int fd, const Message& message) {
  const auto* data = reinterpret_cast<const uint8_t*>(&message);
  size_t sent = 0;
  while (sent < sizeof(message)) {
    const auto n = send(fd, data + sent, sizeof(message) - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) throw std::runtime_error("Coherent GPU worker send failed");
#ifndef __APPLE__
    if (size_t(n) != sizeof(message)) throw std::runtime_error("Coherent GPU worker short packet");
#endif
    sent += size_t(n);
  }
}
Message receiveMessage(int fd, Clock::time_point deadline) {
  Message message{}; size_t received = 0;
  while (received < sizeof(message)) {
    gpu_receive_deadline::waitReadable(fd, deadline, "Coherent GPU worker deadline exceeded");
#ifdef __APPLE__
    const auto n = recv(fd, reinterpret_cast<uint8_t*>(&message) + received, sizeof(message) - received, MSG_DONTWAIT);
#else
    const auto n = recv(fd, &message, sizeof(message), MSG_DONTWAIT | MSG_TRUNC);
#endif
    if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
    if (n <= 0) throw std::runtime_error("Coherent GPU worker stopped");
#ifndef __APPLE__
    if (size_t(n) != sizeof(message)) throw std::runtime_error("Coherent GPU worker packet size differs");
#endif
    received += size_t(n);
  }
  if (message.tag != protocol || message.status > uint32_t(Reduction::Status::unavailable) || !validCapabilities(message.available))
    throw std::runtime_error("Coherent GPU worker response invalid");
  return message;
}
// Layout is fixed by the negotiated CHR7 operation. Descriptors are copied
// before validation on receipt; all sizes are bounded before pointer math.
struct MatchedLayout {
  uint64_t descriptor, families, profiles, pool, output;
  explicit MatchedLayout(const matched_cfar::Counts& n) {
    if (!n.valid() || n.sourceSamples) throw std::invalid_argument("Matched CFAR wire shape invalid");
    descriptor=(sizeof(Header)+15u)&~UINT64_C(15);
    families=(descriptor+sizeof(n)+15u)&~UINT64_C(15);
    profiles=families+n.families*sizeof(matched_cfar::Family);
    pool=profiles+n.profiles*sizeof(matched_cfar::Profile);
    output=pool+uint64_t(n.pool)*16;
    if (output+uint64_t(n.outputs)*sizeof(matched_cfar::Phase)>mappingBytes)
      throw std::invalid_argument("Matched CFAR mapping capacity exceeded");
  }
};
struct RankLayout {
  uint64_t axes, maxima, result;
  explicit RankLayout(const matched_cfar::RankShape& s) {
    if(!s.valid() || s.base) throw std::invalid_argument("Matched peak IPC geometry invalid");
    axes=(sizeof(Header)+sizeof(s)+15u)&~UINT64_C(15);
    maxima=axes+(uint64_t(s.rows)+s.columns+2*s.training+1)*8;
    result=(maxima+uint64_t(s.cells())*s.words*4+15u)&~UINT64_C(15);
    if(result+16+s.keep*sizeof(matched_cfar::Peak)>mappingBytes)
      throw std::invalid_argument("Matched peak IPC extent invalid");
  }
};
class Process final : public Reduction::Backend, public Reduction::DirectBackend,
    public matched_cfar::Backend, public matched_cfar::PeakBackend {
  GpuProcessOptions options_;
  std::unique_ptr<gpu_worker_transport::Child> child_;
  uint64_t nonce_ = 0, sequence_ = 0;
  std::atomic<bool> available_{false}, projectionAvailable_{false};
  mutable std::mutex mutex_;
  Reduction::Statistics statistics_;
  Reduction::DirectFirStatistics directStatistics_;
  bool directAvailable_ = false, matchedAvailable_ = false, rankAvailable_ = false;
  Message exchange(uint32_t op, unsigned timeout) {
    if (!child_ || sequence_ == UINT64_MAX) throw std::runtime_error("Coherent GPU worker unavailable");
    Message request; request.op = op; request.nonce = nonce_; request.sequence = ++sequence_;
    sendMessage(child_->fd(), request);
    const auto response = receiveMessage(child_->fd(), Clock::now() + std::chrono::milliseconds(timeout));
    if (response.op != op || response.nonce != nonce_ || response.sequence != sequence_)
      throw std::runtime_error("Coherent GPU response identity differs");
    return response;
  }
public:
  Process(const std::string& device, GpuProcessOptions options) : options_(std::move(options)) {
    if (device.empty() || device.size() >= sizeof(Header::device) ||
        (!options_.argument.empty() && options_.argument != "--coherent-v1") ||
        !options_.startupMs || !options_.frameMs)
      throw std::invalid_argument("Coherent GPU process options invalid");
    options_.argument = "--coherent-v1";
    // The wire/request bounds one canonical slab. A specifically selected
    // device may keep one additional device-local copy of its projection
    // bindings. The physical backend confirms the name, heap and actual sizes.
    const char* localDevice = std::getenv("BLAH2_GPU_COHERENT_PROJECTION_STAGED_DEVICE");
    const uint64_t storageCeiling = localDevice && *localDevice ? 2 * Reduction::maximumBytes : Reduction::maximumBytes;
    options_.allocationLimitBytes = options_.allocationLimitBytes ?
      std::min(options_.allocationLimitBytes, storageCeiling) : storageCeiling;
    if (getentropy(&nonce_, sizeof(nonce_)) || !nonce_) throw std::runtime_error("Coherent GPU nonce unavailable");
    // Reserve virtual space once, touching only the current request. No full
    // mapping memset: the largest source bank is bounded by Request::validate.
    const gpu_worker_transport::Policy policy{"portable", "blah2-coherent-reduction", "; using CPU coherent reduction", false};
    child_ = std::make_unique<gpu_worker_transport::Child>(policy, mappingBytes, options_,
      [&](uint8_t* data, uint64_t bytes) {
        Header header; header.nonce = nonce_; header.bytes = bytes;
        std::memcpy(header.device, device.c_str(), device.size());
        std::memcpy(data, &header, sizeof(header));
      }, device);
    const auto response = exchange(1, options_.startupMs);
    available_ = (response.available & 1u) && response.status == uint32_t(Reduction::Status::completed);
    projectionAvailable_ = available_ && (response.available & 2u);
    rankAvailable_ = available_ && (response.count & matched_cfar::rankCapability);
    matchedAvailable_ = available_ && (response.count & matched_cfar::capability);
    directAvailable_ = available_ && (response.count & directFirCapability);
    if (!available_) child_.reset();
  }
  ~Process() override {
    if (child_) try { exchange(3, std::min(100u, options_.frameMs)); } catch (...) {}
  }
  bool exactFloat64Available() const noexcept override { return available_.load(); }
  bool spatialProjectionAvailable() const noexcept override { return available_.load() && projectionAvailable_.load(); }
  ProjectionSourceAcknowledgements projectionAcknowledged_;
  Reduction::ProjectionResult projectSpatial(const Reduction::ProjectionRequest& request) override {
    std::lock_guard<std::mutex> lock(mutex_); Reduction::ProjectionResult result;
    if (!available_ || !projectionAvailable_) return result;
    ProjectionWire wire; ProjectionLayout l;
    try {
      request.validate();
      if (request.sourceSliceCount && request.sourcePayloadMask != ((1u << request.sourceSliceCount) - 1u))
        throw std::invalid_argument("Parent projection requires complete repair source");
      wire = descriptor(request); l = projectionLayout(wire);
    }
    catch (const std::invalid_argument&) { return result; }
    try {
      auto* data = child_->data();
      const auto source = request.sourceValues(); const auto weights = request.weightValues();
      const auto profiles = request.profileValues(); const auto points = request.pointValues();
      const uint32_t allSources = (1u << wire.sourceSliceCount) - 1u;
      try { wire.sourcePayloadMask = wire.sourceSliceCount ? projectionAcknowledged_.payloadMask(request, &result.sourceParentVerificationBytes) : 0; }
      catch (const std::invalid_argument&) {
        result.status = Reduction::Status::numericalRejection; return result;
      }
      const auto deadline = Clock::now() + std::chrono::milliseconds(options_.frameMs);
      // Omitted bytes remain unspecified: only a matching acknowledged GPU
      // suffix may satisfy them. Eviction gets one full-payload retry, never a
      // worker-side CPU calculation using stale shared-memory contents.
      for (unsigned attempt = 0; attempt != 2; ++attempt) {
        std::memcpy(data + l.request, &wire, sizeof(wire));
        if (!wire.sourceSliceCount) {
          if (!source.empty()) std::memcpy(data + l.sources, source.data(), source.size() * 16);
          result.sourceIpcBytes += source.size() * 16;
        } else for (uint32_t i = 0; i < wire.sourceSliceCount; ++i) if (wire.sourcePayloadMask & (1u << i)) {
          const auto& slice = wire.sourceSlices[i];
          std::memcpy(data + l.sources + slice.sourceOffset * 16, source.data() + slice.sourceOffset, slice.samples * 16);
          result.sourceIpcBytes += slice.samples * 16;
        }
        if (!weights.empty()) std::memcpy(data + l.weights, weights.data(), weights.size() * 16);
        if (!profiles.empty()) std::memcpy(data + l.profiles, profiles.data(), profiles.size() * sizeof(Reduction::ProjectionProfile));
        if (!points.empty()) std::memcpy(data + l.points, points.data(), points.size() * sizeof(Reduction::ProjectionPoint));
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (remaining <= 0) throw std::runtime_error("Coherent projection retry deadline expired");
        const auto reply = exchange(4, uint32_t(std::min<int64_t>(remaining, options_.frameMs)));
        if (reply.status > uint32_t(Reduction::Status::unavailable) || reply.count != points.size() ||
            std::memcmp(data + l.request, &wire, sizeof(wire)))
          throw std::runtime_error("Coherent projection response identity differs");
        available_ = (reply.available & 1u) != 0;
        projectionAvailable_ = available_ && (reply.available & 2u);
        result.status = Reduction::Status(reply.status);
        ProjectionReceipt receipt; std::memcpy(&receipt, data + l.receipt, sizeof(receipt));
        if (receipt.reserved || receipt.cacheMiss > 1) throw std::runtime_error("Coherent projection cache receipt invalid");
        if (result.status == Reduction::Status::unsupported && attempt == 0 &&
            wire.sourcePayloadMask != allSources && projectionAvailable_ && receipt.cacheMiss) {
          projectionAcknowledged_.clear(); wire.sourcePayloadMask = allSources; ++result.sourceRetries; continue;
        }
        if (result.status != Reduction::Status::completed) { projectionAcknowledged_.clear(); return result; }
        if (receipt.accountingAvailable > 1 || (receipt.retainedSourceMask & ~((1u << std::min(wire.sourceSliceCount, Reduction::maximumProjectionRetainedSources)) - 1u)) ||
            receipt.sourceResidentBytes > Reduction::maximumBytes ||
            receipt.sourceUploadBytes > source.size() * 16 || receipt.sourceReuseBytes > source.size() * 16 ||
            (receipt.accountingAvailable && receipt.sourceUploadBytes + receipt.sourceReuseBytes != source.size() * 16))
          throw std::runtime_error("Coherent projection source receipt invalid");
        result.retainedSourceMask = receipt.retainedSourceMask; result.sourceAccountingAvailable = receipt.accountingAvailable;
        result.sourceUploadBytes = receipt.sourceUploadBytes; result.sourceReuseBytes = receipt.sourceReuseBytes;
        result.sourceResidentBytes = receipt.sourceResidentBytes;
        result.sourceVerificationBytes = receipt.sourceVerificationBytes;
        result.cells.resize(points.size());
        if (!result.cells.empty()) std::memcpy(result.cells.data(), data + l.cells, result.cells.size() * sizeof(Reduction::ProjectionCell));
        for (const auto& cell : result.cells) if (!validProjectionCell(cell))
          throw std::runtime_error("Coherent projection output invalid");
        if (wire.sourceSliceCount) result.sourceSnapshotCopiedBytes = projectionAcknowledged_.remember(request, receipt.retainedSourceMask);
        else if (receipt.accountingAvailable && receipt.sourceResidentBytes == 0) projectionAcknowledged_.clear();
        result.sourceSnapshotBytes = projectionAcknowledged_.bytes();
        return result;
      }
      return result;
    } catch (...) {
      available_ = false; projectionAvailable_ = false; child_.reset(); projectionAcknowledged_.clear();
      result.status = Reduction::Status::unavailable; result.cells.clear(); return result;
    }
  }

  Reduction::Statistics statistics() const override { std::lock_guard<std::mutex> lock(mutex_); return statistics_; }
  Reduction::Status execute(const Reduction::Request& request, std::vector<Reduction::Cell>& cells) override {
    auto results = executeBatch({&request});
    if (results[0].status == Reduction::Status::completed) cells.swap(results[0].cells);
    return results[0].status;
  }
  bool matchedPeakRankAvailable() const noexcept override {return available_.load() && rankAvailable_;}
  bool rankMatchedPeaks(const matched_cfar::RankRequest& in,matched_cfar::Ranked& out) override {
    std::lock_guard<std::mutex> lock(mutex_); out={};
    if(!matchedPeakRankAvailable() || !in.validHost()) return false;
    try {
      const RankLayout l(in.shape); auto* data=child_->data();
      std::memcpy(data+sizeof(Header),&in.shape,sizeof(in.shape));
      std::memcpy(data+l.axes,in.axes.data(),in.axes.size()*8); std::memcpy(data+l.maxima,in.maxima,in.words*4);
      const auto reply=exchange(matched_cfar::rankOperation,options_.frameMs);
      if(reply.status!=uint32_t(Reduction::Status::completed)) return false;
      if(reply.count>in.shape.cells() || std::memcmp(data+sizeof(Header),&in.shape,sizeof(in.shape)))
        throw std::runtime_error("Matched peak reply invalid");
      out.total=uint32_t(reply.count); out.peaks.resize(std::min(out.total,in.shape.keep));
      if(!out.peaks.empty()) std::memcpy(out.peaks.data(),data+l.result,out.peaks.size()*sizeof(out.peaks[0]));
      if(matched_cfar::validRanked(in.shape,out)) return true;
    } catch(...) {available_=false; child_.reset();}
    out={}; return false;
  }
  bool matchedFamilyAvailable() const noexcept override { return available_.load() && matchedAvailable_; }
  bool evaluateMatchedFamily(const matched_cfar::View& input, std::vector<matched_cfar::Phase>& out) override {
    std::lock_guard<std::mutex> lock(mutex_); out.clear();
    if (!matchedFamilyAvailable() || input.counts.sourceSamples || !input.valid()) return false;
    try {
      const auto n=input.counts; const MatchedLayout l(n); auto* data=child_->data();
      std::memcpy(data+l.descriptor,&n,sizeof(n));
      std::memcpy(data+l.families,input.families,n.families*sizeof(matched_cfar::Family));
      if(n.profiles) std::memcpy(data+l.profiles,input.profiles,n.profiles*sizeof(matched_cfar::Profile));
      std::memcpy(data+l.pool,input.pool,uint64_t(n.pool)*16);
      const auto response=exchange(matched_cfar::operation,options_.frameMs);
      if(response.count!=n.outputs || std::memcmp(data+l.descriptor,&n,sizeof(n)))
        throw std::runtime_error("Matched CFAR response identity differs");
      if(response.status!=uint32_t(Reduction::Status::completed)) return false;
      out.resize(n.outputs); std::memcpy(out.data(),data+l.output,out.size()*sizeof(out[0]));
      if(input.validResults(out.data())) return true;
    } catch(...) { available_=false; child_.reset(); }
    out.clear(); return false;
  }
  bool directFirAvailable() const noexcept override { return available_.load() && directAvailable_; }
  Reduction::DirectFirStatistics directFirStatistics() const override {
    std::lock_guard<std::mutex> lock(mutex_); return directStatistics_;
  }
  std::vector<Reduction::Result> executeDirectBatch(const Reduction::Batch& requests,
      const Reduction::DirectFirInput& direct, Reduction::DirectFirStatistics& receipt) override {
    receipt = {}; return executeBatchImpl(requests, &direct, &receipt);
  }
  std::vector<Reduction::Result> executeBatch(const Reduction::Batch& requests) override {
    return executeBatchImpl(requests, nullptr, nullptr);
  }
private:
  std::vector<Reduction::Result> executeBatchImpl(const Reduction::Batch& requests,
      const Reduction::DirectFirInput* direct, Reduction::DirectFirStatistics* receipt) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Reduction::Result> results(requests.size());
    if (!available_) { for (auto& result : results) result.status = Reduction::Status::unavailable; return results; }
    std::vector<Layout> layouts;
    if (direct && !directAvailable_) return results;
    try { layouts = batchLayout(requests, direct); } catch (const std::invalid_argument&) { return results; }
    try {
      const auto started = Clock::now(); auto* data = child_->data(); BatchWire batch; batch.count = uint32_t(requests.size());
      if (direct) {
        const auto w = directDescriptor(*direct); const auto l = directLayout(w);
        std::memcpy(data + batchData, &w, sizeof(w));
        std::memcpy(data + l.spans, direct->spans.data(), w.spans * sizeof(Reduction::DirectFirSpan));
        std::memcpy(data + l.sources, direct->sources.data(), w.sources * sizeof(std::complex<double>));
        if (w.coefficients) std::memcpy(data + l.coefficients, direct->coefficients.data(),
          w.coefficients * sizeof(std::complex<double>));
        statistics_.ipcInputBytes += direct->bytes();
      }
      for (size_t index = 0; index < requests.size(); ++index) {
        const auto& request = *requests[index]; const auto wire = descriptor(request); const auto& l = layouts[index];
        const auto paths = request.pathValues(); const auto samples = request.sampleValues(); const auto beams = request.beamValues();
        const auto guide = request.guideValues(); const auto active = request.activeValues();
        batch.request[index] = l.request; std::memcpy(data + l.request, &wire, sizeof(wire));
        if (!paths.empty()) std::memcpy(data + l.paths, paths.data(), paths.size() * sizeof(Reduction::Path));
        if (!samples.empty()) std::memcpy(data + l.samples, samples.data(), samples.size() * sizeof(std::complex<double>));
        if (!beams.empty()) std::memcpy(data + l.beams, beams.data(), beams.size() * sizeof(uint32_t));
        if (!guide.empty()) std::memcpy(data + l.guidedMotion, guide.data(), guide.size() * sizeof(uint32_t));
        if (!active.empty()) std::memcpy(data + l.activeCells, active.data(), active.size() * sizeof(uint32_t));
        statistics_.ipcInputBytes += paths.size() * sizeof(Reduction::Path) + samples.size() * sizeof(std::complex<double>) +
          (beams.size() + guide.size() + active.size()) * sizeof(uint32_t);
      }
      std::memcpy(data + sizeof(Header), &batch, sizeof(batch));
      statistics_.packingMilliseconds += std::chrono::duration<double, std::milli>(Clock::now() - started).count();
      ++statistics_.exchanges;
      const auto reply = exchange(direct ? directFirOperation : 2u, options_.frameMs);
      if (reply.status != uint32_t(Reduction::Status::completed) || reply.count != requests.size())
        throw std::runtime_error("Coherent GPU batch response differs");
      BatchWire response; std::memcpy(&response, data + sizeof(Header), sizeof(response));
      if (response.count != batch.count || response.request != batch.request || response.reserved)
        throw std::runtime_error("Coherent GPU batch identity differs");
      if (direct) {
        DirectWire w; std::memcpy(&w, data + batchData, sizeof(w));
        uint64_t prepared = 0, maxReadback = 0;
        for (const auto& span : direct->spans) prepared += span.count;
        for (const auto* bank : requests) maxReadback += bank->outputCellsCount() * sizeof(Reduction::Cell);
        const bool ran = w.statistics.batches == 1;
        if (w.generation != direct->generation || w.spans != direct->spans.size() ||
            w.sources != direct->sources.size() || w.coefficients != direct->coefficients.size() ||
            w.prefixes != direct->samplePrefixes || w.statistics.batches > 1 ||
            w.statistics.banks != (ran ? requests.size() : 0u) ||
            w.statistics.preparedSamples != (ran ? prepared : 0u) ||
            w.statistics.inputBytes != (ran ? direct->bytes() : 0u) ||
            w.statistics.reducedReadbackBytes > (ran ? maxReadback : 0u))
          throw std::runtime_error("Coherent FIR source identity or accounting differs");
        *receipt = w.statistics; directStatistics_.add(*receipt);
      }
      if (response.statistics.submissions < statistics_.submissions || response.statistics.fences < statistics_.fences ||
          response.statistics.fences > response.statistics.submissions ||
          response.statistics.banks < statistics_.banks || !std::isfinite(response.statistics.gpuMilliseconds) ||
          response.statistics.gpuMilliseconds < statistics_.gpuMilliseconds ||
          !std::isfinite(response.statistics.packingMilliseconds) ||
          response.statistics.packingMilliseconds < statistics_.workerPackingMilliseconds ||
          !std::isfinite(response.statistics.readbackMilliseconds) ||
          response.statistics.readbackMilliseconds < statistics_.workerReadbackMilliseconds ||
          response.statistics.workerDecodedInputBytes < statistics_.workerDecodedInputBytes ||
          response.statistics.workerEncodedOutputBytes < statistics_.workerEncodedOutputBytes ||
          response.statistics.deviceUploadBytes < statistics_.deviceUploadBytes ||
          response.statistics.deviceReadbackBytes < statistics_.deviceReadbackBytes)
        throw std::runtime_error("Coherent GPU batch accounting invalid");
      statistics_.submissions = response.statistics.submissions; statistics_.fences = response.statistics.fences;
      statistics_.banks = response.statistics.banks; statistics_.gpuMilliseconds = response.statistics.gpuMilliseconds;
      statistics_.workerPackingMilliseconds = response.statistics.packingMilliseconds;
      statistics_.workerReadbackMilliseconds = response.statistics.readbackMilliseconds;
      statistics_.workerDecodedInputBytes = response.statistics.workerDecodedInputBytes;
      statistics_.workerEncodedOutputBytes = response.statistics.workerEncodedOutputBytes;
      statistics_.deviceUploadBytes = response.statistics.deviceUploadBytes;
      statistics_.deviceReadbackBytes = response.statistics.deviceReadbackBytes;
      const auto readback = Clock::now();
      for (size_t index = 0; index < requests.size(); ++index) {
        if (response.status[index] > uint32_t(Reduction::Status::unavailable))
          throw std::runtime_error("Coherent GPU batch status invalid");
        auto& result = results[index]; result.status = Reduction::Status(response.status[index]);
        if (result.status != Reduction::Status::completed) continue;
        const auto& request = *requests[index]; result.cells.resize(request.outputCellsCount());
        const auto bytes = result.cells.size() * sizeof(CellWire);
        std::memcpy(result.cells.data(), data + layouts[index].cells, bytes); statistics_.ipcOutputBytes += bytes;
        for (const auto& cell : result.cells) {
          if (!validCell(cell, request)) { result.status = Reduction::Status::numericalRejection; result.cells.clear(); break; }
        }
      }
      statistics_.readbackMilliseconds += std::chrono::duration<double, std::milli>(Clock::now() - readback).count();
      if (std::any_of(results.begin(), results.end(), [](const auto& result) { return result.status == Reduction::Status::unavailable; })) {
        available_ = false; child_.reset();
      }
      return results;
    } catch (...) { available_ = false; child_.reset();
      for (auto& result : results) { result.status = Reduction::Status::unavailable; result.cells.clear(); } return results; }
  }
};
class Unavailable final : public Reduction::Backend {
public:
  bool exactFloat64Available() const noexcept override { return false; }
  Reduction::Status execute(const Reduction::Request&, std::vector<Reduction::Cell>&) override {
    return Reduction::Status::unavailable;
  }
};
} // namespace

int runWorker(const Factory& factory) {
  if (!factory || !gpu_worker_lifetime::protectWorker()) return 2;
  void* address = MAP_FAILED; std::unique_ptr<Reduction::Backend> backend;
  try {
    gpu_artifact_binding::workerStart(); struct stat info{};
    uint64_t backingBytes = mappingBytes;
#ifdef __APPLE__
    // Darwin POSIX shared-memory objects report their page-rounded size.
    // Wire bounds, mmap extent, and the handshake keep the original logical size.
    const long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) throw std::runtime_error("Coherent GPU mapping page size invalid");
    backingBytes = (mappingBytes + uint64_t(page) - 1) / uint64_t(page) * uint64_t(page);
#endif
    if (fstat(4, &info) || info.st_size != int64_t(backingBytes)) throw std::runtime_error("Coherent GPU mapping size invalid");
#ifndef __APPLE__
    const int seals = fcntl(4, F_GET_SEALS), required = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (seals < 0 || (seals & required) != required) throw std::runtime_error("Coherent GPU mapping is not size sealed");
#endif
    address = mmap(nullptr, mappingBytes, PROT_READ | PROT_WRITE, MAP_SHARED, 4, 0);
    if (address == MAP_FAILED) throw std::runtime_error("Coherent GPU mapping failed");
    close(4); auto* data = static_cast<uint8_t*>(address); Header header;
    std::memcpy(&header, data, sizeof(header));
    if (header.tag != protocol || header.abi != moduleAbi || header.bytes != mappingBytes || !header.nonce ||
        !header.device[0] || !std::memchr(header.device, 0, sizeof(header.device)))
      throw std::runtime_error("Coherent GPU session identity invalid");
    uint64_t last = 0, encodedOutputBytes = 0; bool initialized = false;
    for (;;) {
      auto request = receiveMessage(3, Clock::now() + std::chrono::hours(24));
      if (request.nonce != header.nonce || request.sequence != last + 1 || std::memcmp(&header, data, sizeof(header)))
        throw std::runtime_error("Coherent GPU request identity differs");
      last = request.sequence;
      if (!initialized) {
        if (request.op != 1) throw std::runtime_error("Coherent GPU initialization required");
        try { backend = factory(header.device); } catch (const std::exception&) {}
        request.available = backend && backend->exactFloat64Available() ?
          (1u | (backend->spatialProjectionAvailable() ? 2u : 0u)) : 0u;
        request.status = uint32_t(request.available ? Reduction::Status::completed : Reduction::Status::unsupported);
        auto* directBackend = dynamic_cast<Reduction::DirectBackend*>(backend.get());
        request.count = directBackend && directBackend->directFirAvailable() ? directFirCapability : 0u;
        auto* matched=dynamic_cast<matched_cfar::Backend*>(backend.get());
        if(matched && matched->matchedFamilyAvailable()) request.count |= matched_cfar::capability;
        auto* rank=dynamic_cast<matched_cfar::PeakBackend*>(backend.get());
        if(rank && rank->matchedPeakRankAvailable()) request.count |= matched_cfar::rankCapability;
        initialized = true;
      } else if ((request.op == 2 || request.op == directFirOperation) && backend && backend->exactFloat64Available()) {
        BatchWire batch; std::memcpy(&batch, data + sizeof(Header), sizeof(batch));
        if (!batch.count || batch.count > 3 || batch.reserved) throw std::runtime_error("Coherent worker batch invalid");
        std::vector<Reduction::Request> inputs(batch.count); std::vector<Layout> layouts;
        Reduction::Batch pointers; uint64_t expected = batchData;
        Reduction::DirectFirInput direct;
        DirectWire directWire;
        auto* directBackend = dynamic_cast<Reduction::DirectBackend*>(backend.get());
        if (request.op == directFirOperation) {
          if (!directBackend || !directBackend->directFirAvailable())
            throw std::runtime_error("Coherent FIR worker capability unavailable");
          std::memcpy(&directWire, data + batchData, sizeof(directWire));
          const auto l = directLayout(directWire);
          direct.generation = directWire.generation; direct.samplePrefixes = directWire.prefixes;
          direct.spans = {reinterpret_cast<const Reduction::DirectFirSpan*>(data + l.spans), size_t(directWire.spans)};
          direct.sources = {reinterpret_cast<const std::complex<double>*>(data + l.sources), size_t(directWire.sources)};
          direct.coefficients = {reinterpret_cast<const std::complex<double>*>(data + l.coefficients), size_t(directWire.coefficients)};
          expected = l.end;
        }
        for (uint32_t index = 0; index < batch.count; ++index) {
        if (batch.request[index] != expected || expected > mappingBytes - sizeof(RequestWire))
          throw std::runtime_error("Coherent worker batch span invalid");
        RequestWire wire; std::memcpy(&wire, data + expected, sizeof(wire)); const auto l = layout(wire, expected);
        layouts.push_back(l); expected = (l.bytes + 15) & ~UINT64_C(15);
        auto& input = inputs[index]; input.abi = wire.abi; input.rows = wire.rows; input.columns = wire.columns;
        input.depth = wire.depth; input.phaseTrials = wire.trials; input.minimumCoherence = wire.minimumCoherence;
        input.rootDepth = wire.rootDepth; input.offsetsHz = wire.offsets; input.residualPhase = wire.residual;
        input.beamCount = wire.beamCount;
        // layout() established bounded, aligned, disjoint spans before views
        // exist. The shared mapping stays owned here through executeBatch's
        // fence and final validation; no borrowed pointer crosses the process.
        input.borrowedPaths = {reinterpret_cast<const Reduction::Path*>(data + l.paths), size_t(wire.paths)};
        input.borrowedSamples = wire.samples ? Reduction::View<std::complex<double>>{reinterpret_cast<const std::complex<double>*>(data + l.samples), size_t(wire.samples)} : Reduction::View<std::complex<double>>{};
        input.borrowedBeams = {reinterpret_cast<const uint32_t*>(data + l.beams), size_t(wire.beams)};
        input.borrowedGuidedMotion = {reinterpret_cast<const uint32_t*>(data + l.guidedMotion), size_t(wire.guidedMotion)};
        input.borrowedActiveCells = {reinterpret_cast<const uint32_t*>(data + l.activeCells), size_t(wire.activeCells)};
        input.outputCells = reinterpret_cast<Reduction::Cell*>(data + l.cells);
        input.outputCount = input.outputCellsCount();
        pointers.push_back(&input);
        }
        std::vector<Reduction::Result> results;
        if (request.op == directFirOperation) {
          Reduction::validateDirectBatch(pointers, direct);
          results = directBackend->executeDirectBatch(pointers, direct, directWire.statistics);
          std::memcpy(data + batchData, &directWire, sizeof(directWire));
        } else {
          Reduction::validateBatch(pointers); results = backend->executeBatch(pointers);
        }
        if (results.size() != batch.count) throw std::runtime_error("Coherent worker result count invalid");
        for (uint32_t index = 0; index < batch.count; ++index) {
        const auto& input = inputs[index]; const auto& l = layouts[index];
        const auto output = results[index].values(); auto status = results[index].status;
        if (status == Reduction::Status::completed) {
          output.validate();
          if (output.size() != input.outputCellsCount()) status = Reduction::Status::numericalRejection;
          else for (const auto& cell : output) {
            if (!validCell(cell, input)) { status = Reduction::Status::numericalRejection; break; }
          }
          if (status == Reduction::Status::completed && output.data() != input.outputCells) {
            const auto bytes = output.size() * sizeof(CellWire);
            std::memcpy(data + l.cells, output.data(), bytes); encodedOutputBytes += bytes;
          }
        }
        batch.status[index] = uint32_t(status);
        }
        batch.statistics = backend->statistics(); batch.statistics.workerEncodedOutputBytes = encodedOutputBytes;
        std::memcpy(data + sizeof(Header), &batch, sizeof(batch));
        request.status = uint32_t(Reduction::Status::completed); request.count = batch.count;
      } else if(request.op==matched_cfar::rankOperation && backend) {
        matched_cfar::RankRequest input; std::memcpy(&input.shape,data+sizeof(Header),sizeof(input.shape));
        const RankLayout l(input.shape);
        input.axes.resize(uint64_t(input.shape.rows)+input.shape.columns+2*input.shape.training+1);
        std::memcpy(input.axes.data(),data+l.axes,input.axes.size()*8);
        input.maxima=reinterpret_cast<const uint32_t*>(data+l.maxima); input.words=uint64_t(input.shape.cells())*input.shape.words;
        auto* rank=dynamic_cast<matched_cfar::PeakBackend*>(backend.get()); matched_cfar::Ranked out;
        const bool ok=input.validHost() && rank && rank->rankMatchedPeaks(input,out) && matched_cfar::validRanked(input.shape,out);
        if(ok && !out.peaks.empty()) std::memcpy(data+l.result,out.peaks.data(),out.peaks.size()*sizeof(out.peaks[0]));
        request.status=uint32_t(ok ? Reduction::Status::completed : Reduction::Status::unsupported);
        request.count=ok ? out.total : 0;
      } else if (request.op == matched_cfar::operation && backend) {
        matched_cfar::Counts n;
        std::memcpy(&n,data+((sizeof(Header)+15u)&~UINT64_C(15)),sizeof(n)); const MatchedLayout l(n);
        matched_cfar::View input{n,reinterpret_cast<const matched_cfar::Family*>(data+l.families),
          reinterpret_cast<const matched_cfar::Profile*>(data+l.profiles),
          reinterpret_cast<const std::complex<double>*>(data+l.pool)};
        auto* matched=dynamic_cast<matched_cfar::Backend*>(backend.get()); std::vector<matched_cfar::Phase> output;
        const bool ok=input.valid() && matched && matched->matchedFamilyAvailable() &&
          matched->evaluateMatchedFamily(input,output) && output.size()==n.outputs && input.validResults(output.data());
        if(ok) std::memcpy(data+l.output,output.data(),output.size()*sizeof(output[0]));
        request.status=uint32_t(ok ? Reduction::Status::completed : Reduction::Status::unsupported);
        request.count=n.outputs;
      } else if (request.op == 4 && backend) {
        ProjectionWire wire; std::memcpy(&wire, data + sizeof(Header), sizeof(wire));
        const auto l = projectionLayout(wire); Reduction::ProjectionRequest input;
        input.channels = wire.channels; input.epoch = wire.epoch; input.sequence = wire.sequence;
        input.firstSamples = wire.firstSamples; input.endSamples = wire.endSamples;
        input.sourceSlices = wire.sourceSlices; input.sourceSliceCount = wire.sourceSliceCount;
        input.sourcePayloadMask = wire.sourcePayloadMask;
        input.borrowedSource = {reinterpret_cast<const std::complex<double>*>(data + l.sources), size_t(wire.sources)};
        input.borrowedWeights = {reinterpret_cast<const std::complex<double>*>(data + l.weights), size_t(wire.weights)};
        input.borrowedProfiles = {reinterpret_cast<const Reduction::ProjectionProfile*>(data + l.profiles), size_t(wire.profiles)};
        input.borrowedPoints = {reinterpret_cast<const Reduction::ProjectionPoint*>(data + l.points), size_t(wire.points)};
        input.validate(); auto result = backend->spatialProjectionAvailable() ? backend->projectSpatial(input) : Reduction::ProjectionResult{};
        request.available = (backend->exactFloat64Available() ? 1u : 0u) |
          (backend->spatialProjectionAvailable() ? 2u : 0u);
        if (result.status == Reduction::Status::completed) {
          if (result.cells.size() != input.pointValues().size()) result.status = Reduction::Status::numericalRejection;
          else for (const auto& cell : result.cells)
            if (!validProjectionCell(cell)) { result.status = Reduction::Status::numericalRejection; break; }
          if (result.status == Reduction::Status::completed && !result.cells.empty())
            std::memcpy(data + l.cells, result.cells.data(), result.cells.size() * sizeof(Reduction::ProjectionCell));
        }
        ProjectionReceipt receipt;
        receipt.sourceUploadBytes = result.sourceUploadBytes;
        receipt.sourceReuseBytes = result.sourceReuseBytes;
        receipt.sourceResidentBytes = result.sourceResidentBytes; receipt.sourceVerificationBytes = result.sourceVerificationBytes;
        receipt.retainedSourceMask = result.retainedSourceMask;
        receipt.accountingAvailable = result.sourceAccountingAvailable; receipt.cacheMiss = result.sourceCacheMiss;
        std::memcpy(data + l.receipt, &receipt, sizeof(receipt));
        request.status = uint32_t(result.status); request.count = wire.points;
      } else if (request.op == 3) { backend.reset(); request.status = uint32_t(Reduction::Status::completed); }
      else throw std::runtime_error("Coherent GPU operation out of order");
      sendMessage(3, request); if (request.op == 3 || !backend) break;
    }
    backend.reset(); munmap(address, mappingBytes); close(3); return 0;
  } catch (...) {
    backend.reset(); if (address != MAP_FAILED) munmap(address, mappingBytes); close(3); close(4); return 1;
  }
}
} // namespace coherent_gpu

std::shared_ptr<CoherentReduction::Backend> makeCoherentReductionBackend(const std::string& device,
    const GpuProcessOptions& options) {
  try { return std::make_shared<coherent_gpu::Process>(device, options); }
  catch (const std::exception&) { return std::make_shared<coherent_gpu::Unavailable>(); }
}
std::shared_ptr<CoherentReduction::Backend> makeCoherentReductionBackend(std::chrono::milliseconds timeout) {
  if (timeout.count() <= 0 || uint64_t(timeout.count()) > UINT_MAX)
    return std::make_shared<coherent_gpu::Unavailable>();
  GpuProcessOptions options; options.frameMs = unsigned(timeout.count());
  options.startupMs = unsigned(timeout.count());
  return makeCoherentReductionBackend("auto", options);
}
} // namespace blah2::integration
