#include "Replay.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace blah2 {
namespace {
using Clock = std::chrono::steady_clock;
class Locks {
  const std::vector<IqData*>& buffers_;
public:
  explicit Locks(const std::vector<IqData*>& buffers):buffers_(buffers) { for(auto* b:buffers_) b->lock(); }
  ~Locks() { for(auto it=buffers_.rbegin();it!=buffers_.rend();++it) (*it)->unlock(); }
};
void rest() { std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
}

void ReplayPlayer::run(const std::string& file,const ReplayOptions& options,
    const std::vector<IqData*>& buffers,uint32_t frameSamples,bool loop,
    const std::atomic<bool>& stopped,const Progress& publish,
    const std::function<bool()>& consumerBusy,const Control& control,
    bool awaitControlsAtEof,const QueuePosition& queuePosition,
    std::unique_ptr<RecordingReader> preopened) {
  if(!frameSamples || buffers.size()!=options.channels) throw std::invalid_argument("Invalid playback channel/frame configuration");
  for(auto* buffer:buffers) if(!buffer || buffer->get_n()<frameSamples)
    throw std::invalid_argument("Playback buffer must hold at least one radar frame");
  ReplayProgress progress; publish(progress);
  std::unique_ptr<RecordingReader> ownedReader;
  if(preopened) {
    preopened->validateReplayOptions(options);
    preopened->rewind();
    ownedReader = std::move(preopened);
  } else {
    ownedReader = std::make_unique<RecordingReader>(file,options);
  }
  RecordingReader& reader = *ownedReader;
  progress.total=reader.metadata().samples; progress.sampleRate=reader.metadata().sampleRate;
  progress.provenance=reader.provenance(); publish(progress);
  if(progress.total<frameSamples) throw std::runtime_error("Recording is shorter than one processing frame; reduce the frame interval");
  // Consumed revisions belong to the player, not one pass through the file.
  // Otherwise a seek would be reapplied after every automatic rewind.
  uint64_t controlRevision=0;
  auto start=Clock::now(); IqBlock block;
  progress.controlsAvailable=true;
  progress.state="playing"; publish(progress);
  auto lastProgressPublish=Clock::now();
  uint64_t publishedSamples=progress.samples;
  const auto publishNow=[&]{
    publish(progress);
    lastProgressPublish=Clock::now();
    publishedSamples=progress.samples;
  };
  const auto applyCommand = [&](const ReplayCommand& command) {
    controlRevision=command.revision;
    reader.seek(std::min(command.seekSample,progress.total));
    { Locks locks(buffers); for(auto* buffer:buffers)buffer->clear(); }
    // Let the already claimed old-generation CPI finish before publishing the
    // new epoch. Queues are empty, so no new old-generation CPI can start.
    while(consumerBusy() && !stopped.load()) rest();
    progress.samples=std::min(command.seekSample,progress.total);
    queuePosition(progress.samples);
    progress.trailingSamples=0;
    ++progress.generation; progress.state=command.paused?"paused":"playing";publishNow();
    start=Clock::now()-std::chrono::duration_cast<Clock::duration>(
      std::chrono::duration<double>(double(progress.samples)/progress.sampleRate));
  };
  do {
    while(!stopped.load() && reader.read(block)) {
      size_t offset=0;
      while(offset<block.front().size() && !stopped.load()) {
        auto command=control();
        if(command.revision!=controlRevision) {
          applyCommand(command);
          block.clear(); break;
        }
        if(command.paused) {
          if(progress.state!="paused"){progress.state="paused";publishNow();}
          rest(); start=Clock::now()-std::chrono::duration_cast<Clock::duration>(
            std::chrono::duration<double>(double(progress.samples)/progress.sampleRate));
          continue;
        } else if(progress.state=="paused") { progress.state="playing";publishNow(); }
        const size_t chunkLimit=std::max<size_t>(4096,std::min<size_t>(frameSamples,65536));
        size_t count=std::min<size_t>(block.front().size()-offset, chunkLimit);
        if(!options.unpaced) {
          const double elapsed=std::chrono::duration<double>(Clock::now()-start).count();
          const uint64_t permitted=uint64_t(elapsed*progress.sampleRate)+1;
          if(progress.samples>=permitted) { rest(); continue; }
          // Do not turn a large on-disk block into an instantaneous burst.  A
          // small quantum also gives cancellation and the consumer timely turns.
          count=std::min<uint64_t>(count, permitted-progress.samples);
        }
        {
          Locks locks(buffers);
          for(auto* buffer:buffers) count=std::min<size_t>(count,buffer->get_n()-buffer->get_length());
          // The live IqData queue normally drops its oldest sample when full.
          // File playback must not: consume only the space available on EVERY channel.
          for(size_t ch=0;ch<buffers.size();++ch)
            buffers[ch]->push_back_batch(&block[ch][offset], count);
          if(count) {
            offset+=count; progress.samples+=count;
            // This callback is intentionally atomic-only. Publish the source
            // position while the queue is locked, before these samples become
            // visible to a consumer; the general progress callback may inspect
            // queues and therefore remains outside the lock.
            queuePosition(progress.samples);
          }
        }
        if(!count) {
          if(publishedSamples!=progress.samples) publishNow();
          rest(); continue;
        }
        const auto now=Clock::now();
        if(now-lastProgressPublish>=std::chrono::milliseconds(20) ||
            progress.samples-publishedSamples>=frameSamples ||
            progress.samples==progress.total) {
          publish(progress);
          lastProgressPublish=now;
          publishedSamples=progress.samples;
        }
      }
    }
    if(stopped.load()) break;
    progress.state="draining"; publish(progress);
    bool drained=false;
    while(!stopped.load() && !drained) {
      {
        Locks locks(buffers);
        drained=!consumerBusy();
        for(auto* buffer:buffers) drained=drained && buffer->get_length()<frameSamples;
        if(drained) {
          progress.trailingSamples=buffers.front()->get_length();
          for(auto* buffer:buffers) buffer->clear();
        }
      }
      if(!drained) rest();
    }
    if(stopped.load()) break;
    if(!loop) {
      // Production remains an idle, cancellable player at EOF, so accepted
      // seek/restart commands always have a consumer. Standalone bounded
      // callers may return, and explicitly advertise unavailable controls.
      progress.controlsAvailable=awaitControlsAtEof;
      progress.state="complete"; publish(progress);
      if(!awaitControlsAtEof) return;
      while(!stopped.load()) {
        const auto command=control();
        if(command.revision!=controlRevision) { applyCommand(command); break; }
        rest();
      }
    } else {
      ++progress.loops; ++progress.generation; reader.rewind();
      progress.samples=0; progress.trailingSamples=0;
      queuePosition(0);
      progress.state="playing"; start=Clock::now(); publishNow();
    }
  } while(!stopped.load());
  progress.controlsAvailable=false;
  progress.state="stopped"; publish(progress);
}
}
