#pragma once

// Included with the resident Buffer definition. Only an explicit diagnostic
// scope on the thread performing a guided transaction reads the clock.
namespace caf_scratch_clock {
using Clock = std::chrono::steady_clock;
struct Counts {
  uint64_t creates=0, frees=0, createNs=0, freeNs=0, alignedCreated=0, alignedFreed=0;
};
inline thread_local Counts counts{};
inline thread_local bool recording=false;
class Scope {
  Counts saved_;
  bool wasRecording_;
  bool active_;
  const char* event_;
  uint64_t sequence_;
  uint32_t row_;
public:
  Scope(bool enabled,const char* event,uint64_t sequence,uint32_t row)
      : wasRecording_(recording), active_(enabled), event_(event), sequence_(sequence), row_(row) {
    if(active_) {
      saved_=counts;
      counts={};
      recording=true;
    }
  }
  Scope(const Scope&)=delete;
  ~Scope() {
    if(!active_)return;
    const auto data=counts;
    counts=saved_;
    recording=wasRecording_;
    if(!data.creates && !data.frees)return;
    char line[384];
    const int length=std::snprintf(line,sizeof(line),
      "caf_scratch_alloc event=%s seq=%llu first=%u creates=%llu frees=%llu "
      "create_ns=%llu free_ns=%llu aligned_created=%llu aligned_freed=%llu\n",
      event_,(unsigned long long)sequence_,row_,(unsigned long long)data.creates,
      (unsigned long long)data.frees,(unsigned long long)data.createNs,
      (unsigned long long)data.freeNs,(unsigned long long)data.alignedCreated,
      (unsigned long long)data.alignedFreed);
    if(length>0 && size_t(length)<sizeof(line))std::fwrite(line,1,size_t(length),stderr);
  }
};
class Event {
  Counts* counts_;
  bool create_;
  const uint64_t& allocation_;
  Clock::time_point start_{};
public:
  Event(bool create,const uint64_t& allocation)
      : counts_(recording?&counts:nullptr), create_(create), allocation_(allocation) {
    if(counts_)start_=Clock::now();
  }
  ~Event() {
    if(!counts_)return;
    const auto ns=std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start_).count();
    if(create_) {
      ++counts_->creates;counts_->createNs+=ns;counts_->alignedCreated+=allocation_;
    } else {
      ++counts_->frees;counts_->freeNs+=ns;counts_->alignedFreed+=allocation_;
    }
  }
};
} // namespace caf_scratch_clock

