#include "IqData.h"
#include <algorithm>
#include <iostream>
#include <cstdlib>
#include <cstring>
#include <chrono>

#include "rapidjson/document.h"
#include "rapidjson/writer.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/filewritestream.h"

// constructor
IqData::IqData(uint32_t _n)
{
  n = _n;
  min = 0;
  max = 0;
  mean = 0;
  data = new std::deque<std::complex<double>>;
}

IqData::~IqData()
{
  delete data;
}

uint32_t IqData::get_n()
{
  return n;
}

void IqData::set_capacity_unlocked(uint32_t capacity)
{
  if (capacity < get_length())
    throw std::runtime_error("IQ FIFO capacity is shorter than queued data");
  if (ringCapture && capacity != ringData.size()) {
    std::vector<std::complex<double>> resized(capacity);
    if (ringCount) {
      const std::size_t cap = ringData.size();
      const std::size_t first = std::min(ringCount, cap - ringHead);
      std::memcpy(resized.data(), ringData.data() + ringHead, first * sizeof(std::complex<double>));
      if (ringCount > first)
        std::memcpy(resized.data() + first, ringData.data(), (ringCount - first) * sizeof(std::complex<double>));
    }
    ringData.swap(resized);
    ringHead = 0;
  }
  n = capacity;
}

uint32_t IqData::get_length()
{
  return floatCapture ? floatCaptureData->size() :
    ringCapture ? static_cast<uint32_t>(ringCount) :
    contiguousActive ? contiguousCount : data->size();
}

IqSampleView IqData::sample_view() const
{
  if (floatCapture)
    throw std::logic_error("Native float capture storage has no FP64 view");
  return contiguousActive ? IqSampleView(contiguousData.data(), contiguousCount) : IqSampleView(*data);
}

void IqData::materialize_deque() const
{
  if (!contiguousActive) return;
  const auto started = std::chrono::steady_clock::now();
  data->assign(contiguousData.begin(), contiguousData.begin() + contiguousCount);
  contiguousActive = false;
  ++storageMetrics.materializations;
  storageMetrics.materializedSamples += contiguousCount;
  storageMetrics.materializationMs += std::chrono::duration<double, std::milli>(
    std::chrono::steady_clock::now() - started).count();
}

std::vector<std::complex<double>>& IqData::resize_contiguous_for_write(uint32_t count)
{
  if (floatCapture || count > n)
    throw std::invalid_argument("Invalid contiguous FP64 IQ block");
  const auto capacity = contiguousData.capacity();
  if (!contiguousActive) {
    // Allocate before releasing the authoritative FIFO on exceptional paths.
    contiguousData.assign(data->begin(), data->end());
    contiguousData.resize(count);
    data->clear();
    contiguousActive = true;
  } else contiguousData.resize(count);
  contiguousCount = count;
  if (contiguousData.capacity() != capacity) ++storageMetrics.allocations;
  return contiguousData;
}

IqData::StorageMetrics IqData::take_storage_metrics()
{
  const auto result = storageMetrics;
  storageMetrics = {};
  return result;
}

uint64_t IqData::get_dropped_samples() const { return droppedSamples; }

void IqData::lock()
{
  mutex_lock.lock();
}

void IqData::unlock()
{
  mutex_lock.unlock();
}

std::deque<std::complex<double>> IqData::get_data()
{
  if (floatCapture)
    return floatCaptureData->copy(floatCaptureData->size());
  if (ringCapture) {
    std::deque<std::complex<double>> result;
    if (ringCount) {
      const std::size_t cap = ringData.size();
      const std::size_t first = std::min(ringCount, cap - ringHead);
      result.insert(result.end(), ringData.begin() + ringHead, ringData.begin() + ringHead + first);
      if (ringCount > first)
        result.insert(result.end(), ringData.begin(), ringData.begin() + (ringCount - first));
    }
    return result;
  }
  if (contiguousActive) {
    const auto started = std::chrono::steady_clock::now();
    std::deque<std::complex<double>> result(contiguousData.begin(), contiguousData.begin() + contiguousCount);
    ++storageMetrics.materializations;
    storageMetrics.materializedSamples += contiguousCount;
    storageMetrics.materializationMs += std::chrono::duration<double, std::milli>(
      std::chrono::steady_clock::now() - started).count();
    return result;
  }
  return *data;
}

const std::deque<std::complex<double>>& IqData::view_data() const
{
  if (floatCapture)
    throw std::logic_error("Native float capture storage has no FP64 borrowed view");
  materialize_deque();
  return *data;
}

void IqData::enable_ring_capture()
{
  if (floatCapture)
    throw std::logic_error("Ring capture cannot be combined with float capture");
  if (get_length() != 0)
    throw std::logic_error("Ring capture storage must be enabled on an empty FIFO");
  contiguousActive = false;
  contiguousCount = 0;
  ringData.assign(n, std::complex<double>{});
  ringHead = 0;
  ringCount = 0;
  ringCapture = true;
}

void IqData::push_back_batch(const std::complex<double>* samples, std::size_t count)
{
  if (!count) return;
  if (!samples) throw std::invalid_argument("Null IQ sample batch");
  if (!ringCapture) {
    for (std::size_t i = 0; i < count; ++i) push_back(samples[i]);
    return;
  }
  const std::size_t cap = ringData.size();
  if (!cap) { droppedSamples += count; return; }
  if (count >= cap) {
    droppedSamples += ringCount + count - cap;
    std::memcpy(ringData.data(), samples + (count - cap), cap * sizeof(std::complex<double>));
    ringHead = 0;
    ringCount = cap;
    return;
  }
  if (ringCount + count > cap) {
    const std::size_t retired = ringCount + count - cap;
    ringHead = (ringHead + retired) % cap;
    ringCount -= retired;
    droppedSamples += retired;
  }
  const std::size_t tail = (ringHead + ringCount) % cap;
  const std::size_t first = std::min(count, cap - tail);
  std::memcpy(ringData.data() + tail, samples, first * sizeof(std::complex<double>));
  if (count > first)
    std::memcpy(ringData.data(), samples + first, (count - first) * sizeof(std::complex<double>));
  ringCount += count;
}

void IqData::push_back_batch(const std::complex<float>* samples, std::size_t count)
{
  if (!count) return;
  if (!samples) throw std::invalid_argument("Null IQ sample batch");
  if (floatCapture) {
    append_unlocked(samples, count);
    return;
  }
  if (!ringCapture) {
    for (std::size_t i = 0; i < count; ++i) push_back(std::complex<double>(samples[i]));
    return;
  }
  const std::size_t cap = ringData.size();
  if (!cap) { droppedSamples += count; return; }
  if (count >= cap) {
    droppedSamples += ringCount + count - cap;
    const auto* src = samples + (count - cap);
    for (std::size_t i = 0; i < cap; ++i) ringData[i] = std::complex<double>(src[i]);
    ringHead = 0;
    ringCount = cap;
    return;
  }
  if (ringCount + count > cap) {
    const std::size_t retired = ringCount + count - cap;
    ringHead = (ringHead + retired) % cap;
    ringCount -= retired;
    droppedSamples += retired;
  }
  const std::size_t tail = (ringHead + ringCount) % cap;
  const std::size_t first = std::min(count, cap - tail);
  for (std::size_t i = 0; i < first; ++i) ringData[tail + i] = std::complex<double>(samples[i]);
  for (std::size_t i = first; i < count; ++i) ringData[i - first] = std::complex<double>(samples[i]);
  ringCount += count;
}

void IqData::drain_front_into(uint32_t count, IqData& destination)
{
  auto& dst = destination.resize_contiguous_for_write(count);
  if (ringCapture) {
    if (count > ringCount)
      throw std::runtime_error("Attempting to drain past the end of ring buffer");
    if (count) {
      const std::size_t cap = ringData.size();
      const std::size_t first = std::min<std::size_t>(count, cap - ringHead);
      std::memcpy(dst.data(), ringData.data() + ringHead, first * sizeof(std::complex<double>));
      if (count > first)
        std::memcpy(dst.data() + first, ringData.data(), (count - first) * sizeof(std::complex<double>));
      ringHead = (ringHead + count) % cap;
      ringCount -= count;
    }
    return;
  }
  if (floatCapture) {
    auto samples = floatCaptureData->copy(count);
    floatCaptureData->discard(count);
    std::copy(samples.begin(), samples.end(), dst.begin());
    return;
  }
  materialize_deque();
  if (count > data->size())
    throw std::runtime_error("Attempting to drain past the end of a deque");
  auto end = data->begin() + count;
  std::copy(data->begin(), end, dst.begin());
  data->erase(data->begin(), end);
}

bool IqData::front_float_is_intact(uint32_t count) const
{
  return floatCapture && floatCaptureData && floatCaptureData->front_is_intact_block(count);
}

FloatCaptureBlockBatch::Transfer IqData::drain_front_float_into(uint32_t count,
  std::vector<std::complex<float>>& destination)
{
  if (!floatCapture)
    throw std::logic_error("Native float capture is not enabled for this queue");
  return floatCaptureData->take(count, destination);
}

FloatCaptureBlockBatch::Transfer IqData::drain_front_float_into(uint32_t count,
  std::complex<float>* destination)
{
  if (!floatCapture)
    throw std::logic_error("Native float capture is not enabled for this queue");
  return floatCaptureData->take_into(count, destination);
}

std::deque<std::complex<double>> IqData::drain_front(uint32_t count)
{
  if (floatCapture)
  {
    auto samples = floatCaptureData->copy(count);
    floatCaptureData->discard(count);
    return samples;
  }
  if (ringCapture) {
    if (count > ringCount)
      throw std::runtime_error("Attempting to drain past the end of ring buffer");
    std::deque<std::complex<double>> samples;
    if (count) {
      const std::size_t cap = ringData.size();
      const std::size_t first = std::min<std::size_t>(count, cap - ringHead);
      samples.insert(samples.end(), ringData.begin() + ringHead, ringData.begin() + ringHead + first);
      if (count > first)
        samples.insert(samples.end(), ringData.begin(), ringData.begin() + (count - first));
      ringHead = (ringHead + count) % cap;
      ringCount -= count;
    }
    return samples;
  }
  materialize_deque();
  if (count > data->size())
  {
    throw std::runtime_error("Attempting to drain past the end of a deque");
  }
  if (count == data->size())
  {
    std::deque<std::complex<double>> samples;
    samples.swap(*data);
    return samples;
  }
  auto end = data->begin() + count;
  if (count > data->size() - count)
  {
    // Capture commonly has a CPI plus a few new USB samples. Copy the short
    // retained tail, not the entire CPI, while the receive thread waits for us.
    // Allocate before mutation so allocation failure leaves the queue intact.
    std::deque<std::complex<double>> tail(end, data->end());
    data->erase(end, data->end());
    tail.swap(*data);
    return tail; // Owns the original prefix; its sample storage was not copied.
  }
  std::deque<std::complex<double>> samples(data->begin(), end);
  data->erase(data->begin(), end);
  return samples;
}

std::deque<std::complex<double>> IqData::take_all()
{
  if (floatCapture)
  {
    auto samples = floatCaptureData->copy(floatCaptureData->size());
    floatCaptureData->clear();
    return samples;
  }
  if (ringCapture)
    return drain_front(static_cast<uint32_t>(ringCount));
  materialize_deque();
  std::deque<std::complex<double>> samples;
  samples.swap(*data);
  return samples;
}

void IqData::enable_float_capture(uint32_t blockSamples, uint32_t warmBlocks)
{
  materialize_deque();
  if (!data->empty() || (floatCaptureData && !floatCaptureData->empty()))
    throw std::logic_error("Float capture storage must be enabled on an empty FIFO");
  floatCaptureData = std::make_unique<FloatCaptureStorage>(
    blockSamples ? blockSamples : std::max(uint32_t(1), n), n, warmBlocks);
  floatCapture = true;
}

std::deque<std::complex<float>> IqData::take_all_float()
{
  if (!floatCapture)
    throw std::logic_error("Native float capture storage is not enabled");
  auto samples = floatCaptureData->copy<std::complex<float>>(
    floatCaptureData->size());
  floatCaptureData->clear();
  return samples;
}

FloatCaptureBlockBatch IqData::take_float_blocks(std::size_t minimumSamples)
{
  if (!floatCapture)
    throw std::logic_error("Native float capture storage is not enabled");
  return floatCaptureData->take_complete(minimumSamples);
}

FloatCaptureBlockPool::Stats IqData::float_capture_pool_stats() const
{
  if (!floatCapture)
    throw std::logic_error("Native float capture storage is not enabled");
  return floatCaptureData->stats();
}

void IqData::prepare_float_capture_reserve()
{
  if (!floatCapture) throw std::logic_error("Native float capture storage is not enabled");
  floatCaptureData->prepare_reserve();
}

FloatCaptureBlockPool::ReserveStats IqData::float_capture_reserve_stats() const
{
  if (!floatCapture) throw std::logic_error("Native float capture storage is not enabled");
  return floatCaptureData->reserve_stats();
}

void IqData::discard_front(uint32_t count)
{
  if (floatCapture)
  {
    floatCaptureData->discard(count);
    return;
  }
  if (ringCapture) {
    if (count > ringCount) throw std::runtime_error("Attempting to discard past the end of ring buffer");
    ringHead = (ringHead + count) % ringData.size();
    ringCount -= count;
    return;
  }
  if (contiguousActive) {
    if (count > contiguousCount) throw std::runtime_error("Attempting to discard past the end of IQ");
    if (count && count < contiguousCount)
      std::move(contiguousData.begin() + count, contiguousData.begin() + contiguousCount, contiguousData.begin());
    contiguousCount -= count; // Retain initialized scratch; the next CPI overwrites it.
    return;
  }
  if (count > data->size())
    throw std::runtime_error("Attempting to discard past the end of a deque");
  data->erase(data->begin(), data->begin() + count);
}

void IqData::subtract_clutter(const std::complex<float>* estimate, uint32_t count)
{
  if ((!estimate && count) || count > sample_view().size())
    throw std::runtime_error("Clutter estimate does not match the IQ block");
  if (contiguousActive) {
    for (uint32_t i = 0; i < count; ++i) contiguousData[i] -= std::complex<double>(estimate[i]);
    contiguousCount = count;
    return;
  }
  auto sample = data->begin();
  for (uint32_t i = 0; i < count; ++i, ++sample)
    *sample -= std::complex<double>(estimate[i]);
  // Match the filter's existing contract: publish only the conditioned CPI.
  data->erase(sample, data->end());
}

void IqData::subtract_clutter(const std::complex<double>* estimate, uint32_t count,
                              uint32_t divisor)
{
  if ((!estimate && count) || !divisor || count > sample_view().size())
    throw std::runtime_error("Clutter estimate does not match the IQ block");
  if (contiguousActive) {
    for (uint32_t i = 0; i < count; ++i)
      contiguousData[i] = contiguousData[i] - (estimate[i] / double(divisor));
    contiguousCount = count;
    return;
  }
  auto sample = data->begin();
  for (uint32_t i = 0; i < count; ++i, ++sample)
    *sample = *sample - (estimate[i] / double(divisor));
  // Match the filter's existing contract: publish only the conditioned CPI.
  data->erase(sample, data->end());
}

void IqData::replace(std::deque<std::complex<double>>&& samples)
{
  if (floatCapture)
  {
    if (samples.size() > n)
      samples.erase(samples.begin(), samples.end() - n);
    const std::vector<std::complex<float>> converted(samples.begin(), samples.end());
    floatCaptureData->clear();
    floatCaptureData->append(converted.data(), converted.size());
    return;
  }
  if (samples.size() > n)
  {
    samples.erase(samples.begin(), samples.end() - n);
  }
  if (contiguousActive) {
    const auto capacity = contiguousData.capacity();
    contiguousData.assign(samples.begin(), samples.end());
    contiguousCount = samples.size();
    if (contiguousData.capacity() != capacity) ++storageMetrics.allocations;
    return;
  }
  *data = std::move(samples);
}

std::deque<std::complex<double>>& IqData::resize_for_write(uint32_t count)
{
  if (floatCapture)
    throw std::logic_error("Native float capture storage has no FP64 writable view");
  if (count > n)
    throw std::runtime_error("Writable IQ block exceeds FIFO capacity");
  materialize_deque();
  if (count != data->size())
    data->resize(count);
  return *data;
}

void IqData::push_back(std::complex<double> sample)
{
  if (floatCapture)
  {
    const std::complex<float> value(sample);
    append_unlocked(&value, 1);
    return;
  }
  if (ringCapture) {
    push_back_batch(&sample, 1);
    return;
  }
  materialize_deque();
  if (!n) { ++droppedSamples; return; }
  if (data->size() < n)
  {
    data->push_back(sample);
  }
  else
  {
    data->pop_front();
    ++droppedSamples;
    data->push_back(sample);
  }
}

void IqData::append_unlocked(
  const std::vector<std::complex<float>>& samples)
{
  append_unlocked(samples.data(), samples.size());
}

void IqData::append_unlocked(const std::complex<float>* samples, std::size_t count)
{
  if (!count) return;
  if (!samples) throw std::invalid_argument("Null IQ sample block");
  if (!n) { droppedSamples += count; return; }
  materialize_deque();
  if (floatCapture)
  {
    if (count >= n)
    {
      droppedSamples += floatCaptureData->size() + count - n;
      floatCaptureData->clear();
      floatCaptureData->append(samples + (count - n), n);
      return;
    }
    const std::size_t required = floatCaptureData->size() + count;
    if (required > n)
    {
      const std::size_t retired = required - n;
      floatCaptureData->discard(retired);
      droppedSamples += retired;
    }
    floatCaptureData->append(samples, count);
    return;
  }
  if (count >= n)
  {
    droppedSamples += data->size() + count - n;
    data->clear();
    data->insert(data->end(), samples + (count - n), samples + count);
    return;
  }
  const std::size_t required = data->size() + count;
  if (required > n)
  {
    const std::size_t retired = required - n;
    data->erase(data->begin(), data->begin() + retired);
    droppedSamples += retired;
  }
  data->insert(data->end(), samples, samples + count);
}

void IqData::assign_paired_i16(const int16_t* samples, uint32_t count, IqData& other)
{
  if (this == &other || count > n || count > other.n || (count && !samples))
    throw std::invalid_argument("Invalid paired IQ sample replacement");
  materialize_deque();
  other.materialize_deque();
  data->resize(count);
  other.data->resize(count);
  auto first = data->begin();
  auto second = other.data->begin();
  for (uint32_t i = 0; i < count; ++i, ++first, ++second, samples += 4) {
    *first = {double(samples[0]), double(samples[1])};
    *second = {double(samples[2]), double(samples[3])};
  }
}

void IqData::assign_complex(const std::complex<double>* samples, uint32_t count)
{
  if (count > n || (count && !samples))
    throw std::invalid_argument("Invalid complex IQ sample replacement");
  if (contiguousActive) {
    // A borrowed clutter tail may alias this block. Copy before resizing so
    // no iterator/pointer is invalidated before the overlap is consumed.
    const auto capacity = contiguousData.capacity();
    if (count > contiguousData.size()) contiguousData.resize(count);
    if (count && samples != contiguousData.data()) std::copy_n(samples, count, contiguousData.begin());
    contiguousCount = count;
    if (contiguousData.capacity() != capacity) ++storageMetrics.allocations;
    return;
  }
  data->resize(count);
  std::copy_n(samples, count, data->begin());
}

std::complex<double> IqData::pop_front()
{
  if (floatCapture)
  {
    const auto sample = floatCaptureData->copy(1).front();
    floatCaptureData->discard(1);
    return sample;
  }
  if (ringCapture) {
    if (!ringCount) throw std::runtime_error("Attempting to pop from an empty ring buffer");
    const auto sample = ringData[ringHead];
    ringHead = (ringHead + 1) % ringData.size();
    --ringCount;
    return sample;
  }
  materialize_deque();
  if (data->empty()) {
    throw std::runtime_error("Attempting to pop from an empty deque");
  }
  std::complex<double> sample = data->front();
  data->pop_front();
  return sample;
}
void IqData::print()
{
  materialize_deque();
  int n = data->size();
  std::cout << data->size() << std::endl;
  for (int i = 0; i < n; i++)
  {
    std::cout << data->front() << std::endl;
    data->pop_front();
  }
}

void IqData::clear()
{
  data->clear();
  contiguousCount = 0;
  ringHead = 0;
  ringCount = 0;
  if (floatCaptureData) floatCaptureData->clear();
}

void IqData::update_spectrum(std::vector<std::complex<double>> _spectrum)
{
  spectrum = _spectrum;
}

void IqData::update_frequency(std::vector<double> _frequency)
{
  frequency = _frequency;
}

std::string IqData::to_json(uint64_t timestamp)
{
  rapidjson::StringBuffer strbuf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(strbuf);
  writer.SetMaxDecimalPlaces(2);
  writer.StartObject();
  writer.Key("timestamp"); writer.Uint64(timestamp);
  writer.Key("min"); writer.Double(min);
  writer.Key("max"); writer.Double(max);
  writer.Key("mean"); writer.Double(mean);
  writer.Key("frequency"); writer.StartArray();
  for (size_t i = 0; i < frequency.size(); i++) writer.Double(frequency[i]);
  writer.EndArray();
  writer.Key("spectrum"); writer.StartArray();
  for (size_t i = 0; i < spectrum.size(); i++)
  {
    // FFT values are amplitudes: 20 log10(amplitude), not 10 log10.
    // Bound the display floor so zero samples still produce valid JSON.
    writer.Double(20 * std::log10(std::max(1e-15, std::abs(spectrum[i]))));
  }
  writer.EndArray();
  writer.EndObject();
  return std::string(strbuf.GetString(), strbuf.GetSize());
}
