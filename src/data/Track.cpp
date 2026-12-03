#include "Track.h"
#include "capture/Sha256.h"
#include <iostream>
#include <sstream>
#include <iomanip>
#include <cstdlib>
#include <stdexcept>
#include <algorithm>
#include <utility>

#include "rapidjson/document.h"
#include "rapidjson/writer.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/filewritestream.h"

const uint64_t Track::MAX_INDEX = 65535;
const std::string Track::STATE_ACTIVE = "ACTIVE";
const std::string Track::STATE_TENTATIVE = "TENTATIVE";
const std::string Track::STATE_COASTING = "COASTING";
const std::string Track::STATE_ASSOCIATED = "ASSOCIATED";

std::string Track::primary_sha256() const {
  blah2::Sha256 hash;
  const auto scalar = [&](const auto& value) { hash.update(&value, sizeof(value)); };
  const auto text = [&](const std::string& value) {
    scalar(uint64_t(value.size())); hash.update(value.data(), value.size());
  };
  scalar(iNext); scalar(uint64_t(id.size()));
  for (size_t i = 0; i < id.size(); ++i) {
    text(id[i]); text(current[i].primary_sha256()); scalar(currentSource[i]);
    scalar(acceleration[i]); scalar(bool(accelerationEstimated[i]));
    scalar(nAssociated[i]); scalar(nInactive[i]); scalar(missedSeconds[i]); scalar(totalUpdates[i]);
    scalar(uint64_t(state[i].size())); for (const auto& value : state[i]) text(value);
    scalar(uint64_t(associated[i].size()));
    for (const auto& value : associated[i]) text(value.primary_sha256());
    scalar(uint64_t(associatedState[i].size())); for (const auto& value : associatedState[i]) text(value);
    scalar(uint64_t(associatedUpdates[i].size())); for (const auto value : associatedUpdates[i]) scalar(value);
  }
  return hash.finish();
}

// constructor
Track::Track()
{
  iNext = 0;
}

Track::~Track()
{
}

std::string Track::uint2hex(uint64_t number)
{
    std::ostringstream oss;
    oss << std::setw(4) << std::setfill('0') << std::uppercase << std::hex << number;
    return oss.str();
}

void Track::set_state(uint64_t index, std::string _state)
{
  state.at(index).push_back(_state);
  ++totalUpdates.at(index);
  if (state.at(index).size() > MAX_STATE_HISTORY)
    state.at(index).erase(state.at(index).begin());
}

void Track::set_current(uint64_t index, Detection smoothed)
{
  current.at(index) = smoothed;
  currentSource.at(index) = uint8_t(Source::detector);
  associated.at(index).push_back(smoothed);
  associatedState.at(index).push_back(get_state(index));
  associatedUpdates.at(index).push_back(totalUpdates.at(index));
  ++nAssociated.at(index);
  if (associated.at(index).size() > MAX_STATE_HISTORY)
    associated.at(index).erase(associated.at(index).begin());
  if (associatedState.at(index).size() > MAX_STATE_HISTORY)
    associatedState.at(index).erase(associatedState.at(index).begin());
  if (associatedUpdates.at(index).size() > MAX_STATE_HISTORY)
    associatedUpdates.at(index).erase(associatedUpdates.at(index).begin());
}

void Track::set_predicted_current(uint64_t index, Detection predicted, Source source)
{
  if(source!=Source::prediction)
    throw std::invalid_argument("Predicted track position cannot be labelled measured");
  predicted.set_evidence({});
  current.at(index) = std::move(predicted);
  currentSource.at(index) = uint8_t(source);
}

void Track::set_acceleration(uint64_t index, double _acceleration)
{
  acceleration.at(index) = _acceleration;
}

void Track::set_acceleration_estimated(uint64_t index, bool estimated)
{
  accelerationEstimated.at(index) = estimated;
}

void Track::set_nInactive(uint64_t index, uint64_t n)
{
  nInactive.at(index) = n;
}

uint64_t Track::get_nState(std::string _state)
{
  uint64_t n = 0;
  for (size_t i = 0; i < id.size(); i++)
  {
    if (get_state(i) == _state)
    {
      n++;
    }
  }
  return n;
}

uint64_t Track::get_n()
{
  return id.size();
}

Detection Track::get_current(uint64_t index)
{
  return current.at(index);
}

double Track::get_acceleration(uint64_t index)
{
  return acceleration.at(index);
}

bool Track::get_acceleration_estimated(uint64_t index)
{
  return accelerationEstimated.at(index);
}

std::string Track::get_state(uint64_t index)
{
  return state.at(index).at(state.at(index).size()-1);
}

uint64_t Track::get_nInactive(uint64_t index)
{
  return nInactive.at(index);
}

uint64_t Track::get_nAssociated(uint64_t index)
{
  return nAssociated.at(index);
}

uint64_t Track::get_nUpdates(uint64_t index) const
{
  return state.at(index).size();
}

uint64_t Track::add(Detection initial)
{
  id.push_back(uint2hex(iNext));
  std::vector<std::string> _state;
  _state.push_back(STATE_TENTATIVE);
  state.push_back(_state);
  current.push_back(initial);
  currentSource.push_back(uint8_t(Source::detector));
  acceleration.push_back(0);
  accelerationEstimated.push_back(false);
  std::vector<Detection> _associated;
  _associated.push_back(initial);
  associated.push_back(_associated);
  associatedState.push_back({STATE_TENTATIVE});
  associatedUpdates.push_back({1});
  totalUpdates.push_back(1);
  nAssociated.push_back(1);
  nInactive.push_back(0);
  missedSeconds.push_back(0);
  iNext++;
  if (iNext >= MAX_INDEX)
  {
    iNext = 0;
  }
  return id.size()-1;
}

void Track::promote(uint64_t index, uint32_t m, uint32_t n)
{
  if (n == 0 || n > MAX_STATE_HISTORY || m == 0 || m > n)
    throw std::invalid_argument("Track promotion requires 1 <= M <= N <= 255");
  if (state.at(index).size() >= m)
  {
    uint32_t _m = 0;
    const size_t historySize = state.at(index).size();
    const size_t first = historySize > n ? historySize - n : 0;
    for (size_t i = first; i < historySize; i++)
    {
      if (state.at(index).at(i) == STATE_ACTIVE || 
        state.at(index).at(i) == STATE_ASSOCIATED ||
        // The first state is the measured seed despite its unpublished state.
        // Tentative tracks expire within N<=255 updates, before it can roll
        // out of the retained history; later TENTATIVE entries are misses.
        i == 0)
      {
        _m++;
      }
    }

    // promote track to ACTIVE if passes threshold
    if (_m >= m)
    {
      state.at(index).at(state.at(index).size()-1) = STATE_ACTIVE;
      if (!associatedState.at(index).empty() &&
          associatedUpdates.at(index).back() == totalUpdates.at(index))
        associatedState.at(index).back() = STATE_ACTIVE;
    }
  }
}

void Track::remove(uint64_t index)
{
  // Check if the index is within bounds for each vector
  if (index < id.size()) {
    id.erase(id.begin() + index);
  } else {
    // Throw an exception if the index is out of bounds
    throw std::out_of_range("Index out of bounds for 'id' vector");
  }

  if (index < state.size()) {
    state.erase(state.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'state' vector");
  }

  if (index < current.size()) {
    current.erase(current.begin() + index);
    currentSource.erase(currentSource.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'current' vector");
  }

  if (index < acceleration.size()) {
    acceleration.erase(acceleration.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'acceleration' vector");
  }
  if (index < accelerationEstimated.size()) {
    accelerationEstimated.erase(accelerationEstimated.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'accelerationEstimated' vector");
  }

  if (index < associated.size()) {
    associated.erase(associated.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'associated' vector");
  }
  if (index < associatedState.size()) {
    associatedState.erase(associatedState.begin() + index);
  } else {
    throw std::out_of_range("Index out of bounds for 'associatedState' vector");
  }
  nInactive.erase(nInactive.begin() + index);
  missedSeconds.erase(missedSeconds.begin() + index);
  nAssociated.erase(nAssociated.begin() + index);
  associatedUpdates.erase(associatedUpdates.begin() + index);
  totalUpdates.erase(totalUpdates.begin() + index);
}

std::string Track::to_json(uint64_t timestamp)
{
  rapidjson::Document document;
  document.SetObject();
  rapidjson::Document::AllocatorType &allocator = document.GetAllocator();

  // store track data
  rapidjson::Value dataArray(rapidjson::kArrayType);
  for (uint64_t i = 0; i < get_n(); i++)
  {
    if (get_state(i) != STATE_TENTATIVE)
    {
      rapidjson::Value object1(rapidjson::kObjectType);
      object1.AddMember("id", rapidjson::Value(id.at(i).c_str(), 
        document.GetAllocator()).Move(), document.GetAllocator());
      object1.AddMember("state", rapidjson::Value(
        state.at(i).at(state.at(i).size()-1).c_str(), 
        document.GetAllocator()).Move(), document.GetAllocator());
      object1.AddMember("delay", 
        current.at(i).get_delay().at(0),
        document.GetAllocator());
      object1.AddMember("doppler", 
        current.at(i).get_doppler().at(0), 
        document.GetAllocator());
      object1.AddMember("acceleration", 
        acceleration.at(i), document.GetAllocator());
      object1.AddMember("n", nAssociated.at(i),
        document.GetAllocator());
      object1.AddMember("measured",currentSource.at(i)==uint8_t(Source::detector),allocator);
      object1.AddMember("source",rapidjson::Value(currentSource.at(i)==uint8_t(Source::detector)?
        "detector":"prediction",allocator),allocator);
      if (currentSource.at(i)==uint8_t(Source::detector)) {
        const auto& evidence=current.at(i).get_evidence();
        object1.AddMember("measurement_evidence", evidence.size()==1 ?
          Detection::evidence_json(evidence.front(),allocator,evidence.front().bank < 5) : rapidjson::Value(),allocator);
      }
      rapidjson::Value associatedDelay(rapidjson::kArrayType);
      rapidjson::Value associatedDoppler(rapidjson::kArrayType);
      rapidjson::Value associatedState(rapidjson::kArrayType);
      rapidjson::Value associatedMeasured(rapidjson::kArrayType);
      const size_t count = std::min({MAX_DISPLAY_HISTORY,
        associated.at(i).size(), this->associatedState.at(i).size()});
      for (size_t offset = 0; offset < count; ++offset)
      {
        const size_t j = associated.at(i).size() - count + offset;
        if (totalUpdates.at(i) - associatedUpdates.at(i).at(j) >= MAX_DISPLAY_HISTORY)
          continue;
        const size_t stateIndex = this->associatedState.at(i).size() - count + offset;
        associatedDelay.PushBack(associated.at(i).at(j).get_delay().at(0), 
          document.GetAllocator());
        associatedDoppler.PushBack(associated.at(i).at(j).get_doppler().at(0), 
          document.GetAllocator());
        associatedState.PushBack(rapidjson::Value(
          this->associatedState.at(i).at(stateIndex).c_str(),
          document.GetAllocator()).Move(), document.GetAllocator());
        // Only add()/set_current() append this history. Predicted
        // updates intentionally retain it without adding unmeasured points.
        associatedMeasured.PushBack(true,allocator);
      }
      object1.AddMember("associated_delay", 
        associatedDelay, document.GetAllocator());
      object1.AddMember("associated_doppler", 
        associatedDoppler, document.GetAllocator());
      object1.AddMember("associated_state", 
        associatedState, document.GetAllocator());
      object1.AddMember("associated_measured",associatedMeasured,allocator);
      dataArray.PushBack(object1, document.GetAllocator());
    }
  }

  document.AddMember("timestamp", timestamp, allocator);
  document.AddMember("n", get_n(), allocator);
  document.AddMember("nTentative", get_nState(STATE_TENTATIVE), allocator);
  document.AddMember("nAssociated", get_nState(STATE_ASSOCIATED), allocator);
  document.AddMember("nActive", get_nState(STATE_ACTIVE), allocator);
  document.AddMember("nCoasting", get_nState(STATE_COASTING), allocator);
  document.AddMember("data", dataArray, document.GetAllocator());
  
  rapidjson::StringBuffer strbuf;
  rapidjson::Writer<rapidjson::StringBuffer> writer(strbuf);
  writer.SetMaxDecimalPlaces(2);
  document.Accept(writer);

  return strbuf.GetString();
}
