#pragma once

// Only successful synchronous guided transactions may return these role-specific
// buffers. Exact buffer sizes preserve the original Vulkan descriptor ranges and
// per-heap footprint. Scrubbing occurs through the normal complete writes/fills.
class CafScratchWorkspace {
public:
  enum Role : size_t { hostWeights, deviceWeights, guidedSamples, scatterRows,
                       scatterStatus, statusReadback, roleCount };
  using Sizes=std::array<uint64_t,roleCount>;
private:
  using Buffers=std::array<std::unique_ptr<Buffer>,roleCount>;
  Buffers idle_{};
  uint64_t epoch_=0,sequence_=0,generation_=0;
  std::array<uint64_t,roleCount> hits_{},misses_{};
  bool leased_=false;
public:
  void clearIdle() noexcept { for(auto& buffer:idle_)buffer.reset(); }
  uint64_t idleBytes() const noexcept {
    uint64_t total=0;for(const auto& buffer:idle_)if(buffer)total+=buffer->allocationBytes;return total;
  }
  const auto& hits() const {return hits_;}
  const auto& misses() const {return misses_;}

  class Loan {
    CafScratchWorkspace& owner_;
    Context& context_;
    Sizes sizes_;
    Buffers owned_{};
    std::array<bool,roleCount> bound_{};
    bool enabled_;
  public:
    Loan(CafScratchWorkspace& owner,Context& context,const Sizes& sizes,
         uint64_t epoch,uint64_t sequence,uint64_t generation,bool enabled)
        :owner_(owner),context_(context),sizes_(sizes),enabled_(enabled) {
      if(owner_.leased_)throw std::logic_error("Overlapping CAF scratch transactions");
      owner_.leased_=true;
      if(enabled_ && owner_.epoch_==epoch && owner_.sequence_==sequence && owner_.generation_==generation) {
        for(size_t i=0;i<roleCount;++i)
          if(owner_.idle_[i] && &owner_.idle_[i]->context==&context &&
             owner_.idle_[i]->bytes==sizes_[i])
            owned_[i]=std::move(owner_.idle_[i]);
      }
      // Release every displaced allocation before a new role can allocate.
      owner_.clearIdle();
      owner_.epoch_=epoch;owner_.sequence_=sequence;owner_.generation_=generation;
    }
    Loan(const Loan&)=delete;
    ~Loan(){
      for(auto& buffer:owned_)buffer.reset();
      owner_.leased_=false;
    }
    bool enabled() const {return enabled_;}
    Buffer& get(Role role,uint64_t bytes,VkMemoryPropertyFlags required,VkMemoryPropertyFlags preferred) {
      if(!enabled_ || size_t(role)>=roleCount || bound_[role] || bytes!=sizes_[role] || !bytes)
        throw std::logic_error("CAF scratch role extent differs");
      bound_[role]=true;
      auto& buffer=owned_[role];
      if(buffer)++owner_.hits_[role];
      else {
        buffer=std::make_unique<Buffer>(context_,bytes,required,preferred);
        ++owner_.misses_[role];
      }
      return *buffer;
    }
    void finish(bool keep) noexcept {
      if(enabled_ && keep)owner_.idle_.swap(owned_);
    }
  };
};

// Disabled mode owns an in-place transient buffer. Reuse mode borrows from the
// tile's exclusive loan, which outlives bindings and the completed GPU fence.
class CafScratchBinding {
  std::optional<Buffer> transient_;
  Buffer* buffer_=nullptr;
public:
  void bind(CafScratchWorkspace::Loan* loan,CafScratchWorkspace::Role role,Context& context,
            uint64_t bytes,VkMemoryPropertyFlags required,VkMemoryPropertyFlags preferred=0) {
    if(buffer_)throw std::logic_error("CAF scratch binding assigned twice");
    if(loan && loan->enabled())buffer_=&loan->get(role,bytes,required,preferred);
    else buffer_=&transient_.emplace(context,bytes,required,preferred);
  }
  CafScratchBinding()=default;
  CafScratchBinding(const CafScratchBinding&)=delete;
  Buffer* get() const {return buffer_;}
  Buffer* operator->()const{return buffer_;}
};

