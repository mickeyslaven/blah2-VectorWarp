#pragma once
// Private spawn contract, independent of the numerical/module and frame ABIs.
// PID 1 may be the live radar parent inside a container. Bind the spawning
// process explicitly instead of inferring orphanhood from a numeric PID.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <string>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __APPLE__
#include <sys/event.h>
#else
#include <sys/prctl.h>
#endif

namespace blah2::gpu_worker_lifetime {
inline constexpr char parentVariable[] = "VECTORWARP_GPU_PARENT_PID";
// A killed worker stuck in a kernel driver may still own its reservation.
// Replacement backends must not allocate a second allowance until it exits.
inline std::atomic<unsigned>& pendingReaps() {
  static std::atomic<unsigned> count{0};
  return count;
}
inline bool replacementAvailable() noexcept { return pendingReaps().load() == 0; }

inline void bindParent(std::vector<std::string>& environment) {
  const std::string prefix = std::string(parentVariable) + '=';
  environment.erase(std::remove_if(environment.begin(), environment.end(),
    [&](const std::string& entry) { return entry.rfind(prefix, 0) == 0; }),
    environment.end());
  environment.push_back(prefix + std::to_string(getpid()));
}

inline pid_t expectedParent() noexcept {
  const char* value = std::getenv(parentVariable);
  if (!value || !*value) return 0;
  unsigned long long result = 0;
  const auto maximum = static_cast<unsigned long long>(std::numeric_limits<pid_t>::max());
  for (; *value; ++value) {
    if (*value < '0' || *value > '9') return 0;
    const unsigned digit = unsigned(*value - '0');
    if (result > (maximum - digit) / 10) return 0;
    result = result * 10 + digit;
  }
  return static_cast<pid_t>(result);
}

inline bool protectWorker() {
  const pid_t parent = expectedParent();
  // This also rejects a worker whose original parent died before it could
  // install the guard, even if a namespace init/subreaper has adopted it.
  if (parent <= 0 || getppid() != parent) return false;
#ifdef __APPLE__
  const int watcher = kqueue();
  if (watcher < 0) return false;
  struct kevent change;
  EV_SET(&change, parent, EVFILT_PROC, EV_ADD | EV_ENABLE | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
  if (fcntl(watcher, F_SETFD, FD_CLOEXEC) ||
      kevent(watcher, &change, 1, nullptr, 0, nullptr) < 0 || getppid() != parent) {
    close(watcher);
    return false;
  }
  try {
    std::thread([watcher] {
      struct kevent event;
      int result;
      do { result = kevent(watcher, nullptr, 0, &event, 1, nullptr); }
      while (result < 0 && errno == EINTR);
      // Parent exit and failure of the lifetime guard both fail closed,
      // independently of a driver blocked in initialization or execution.
      _exit(1);
    }).detach();
  } catch (...) { close(watcher); return false; }
#else
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent) return false;
  prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
#endif
  const rlimit noCore{0, 0};
  setrlimit(RLIMIT_CORE, &noCore);
  return true;
}

/// Persistent worker-spawning thread so Linux PR_SET_PDEATHSIG binds to a
/// thread outliving transient caller threads (and dies with the process).
class Spawner {
  struct Task {
    pid_t* pid = nullptr;
    const char* path = nullptr;
    const posix_spawn_file_actions_t* actions = nullptr;
    const posix_spawnattr_t* attributes = nullptr;
    char* const* argv = nullptr;
    char* const* envp = nullptr;
    int result = 0;
    bool done = false;
  };
  struct State {
    std::mutex mutex;
    std::condition_variable queueCv, doneCv;
    std::deque<Task*> queue;
    bool stop = false;
    std::unique_ptr<std::thread> thread;
  };
  pid_t ownerPid_ = getpid();
  std::unique_ptr<State> state_;

  void loop() {
    auto* state = state_.get();
    for (;;) {
      Task* task = nullptr;
      {
        std::unique_lock<std::mutex> lock(state->mutex);
        state->queueCv.wait(lock, [&] { return state->stop || !state->queue.empty(); });
        if (state->queue.empty()) break;
        task = state->queue.front();
        state->queue.pop_front();
      }
      task->result = posix_spawn(task->pid, task->path, task->actions,
        task->attributes, task->argv, task->envp);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        task->done = true;
      }
      state->doneCv.notify_all();
    }
  }

  struct Registry {
    std::mutex mutex;
    std::weak_ptr<Spawner> current;
  };
  static Registry& registry() {
    static Registry state;
    return state;
  }
  static void atForkPrepare() { registry().mutex.lock(); }
  static void atForkParent() { registry().mutex.unlock(); }
  static void atForkChild() {
    registry().current.reset();
    registry().mutex.unlock();
  }

public:
  Spawner() : state_(std::make_unique<State>()) {
    state_->thread = std::make_unique<std::thread>(&Spawner::loop, this);
  }
  Spawner(const Spawner&) = delete;
  Spawner& operator=(const Spawner&) = delete;
  ~Spawner() {
    if (ownerPid_ != getpid()) {
      // Do not destroy mutex/condition_variable/thread inherited across fork().
      state_.release();
      return;
    }
    if (!state_) return;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->stop = true;
    }
    state_->queueCv.notify_all();
    if (state_->thread && state_->thread->joinable()) state_->thread->join();
  }

  pid_t ownerPid() const noexcept { return ownerPid_; }

  int spawn(pid_t* pid, const char* path,
      const posix_spawn_file_actions_t* actions,
      const posix_spawnattr_t* attributes,
      char* const argv[], char* const envp[]) {
    if (ownerPid_ != getpid())
      throw std::runtime_error("Cannot use pre-fork GPU worker spawner after fork");
    Task task{pid, path, actions, attributes, argv, envp, 0, false};
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      state_->queue.push_back(&task);
    }
    state_->queueCv.notify_one();
    std::unique_lock<std::mutex> lock(state_->mutex);
    state_->doneCv.wait(lock, [&] { return task.done; });
    return task.result;
  }

  static std::shared_ptr<Spawner> acquire() {
    static std::once_flag atForkOnce;
    std::call_once(atForkOnce, [] {
      pthread_atfork(&Spawner::atForkPrepare, &Spawner::atForkParent,
        &Spawner::atForkChild);
    });
    std::lock_guard<std::mutex> lock(registry().mutex);
    auto instance = registry().current.lock();
    if (!instance || instance->ownerPid_ != getpid()) {
      instance = std::make_shared<Spawner>();
      registry().current = instance;
    }
    return instance;
  }
};

inline std::shared_ptr<Spawner> spawner() { return Spawner::acquire(); }
}

// Per-spawn diagnostics require an explicitly authorized offline caller.
namespace blah2::gpu_offline_diagnostics {
inline constexpr char profileVariable[]="BLAH2_GPU_CLUTTER_PROFILE_FRAMES";
inline constexpr char recipeVariable[]="VECTORWARP_GPU_OFFLINE_DIAGNOSTICS";
inline unsigned parseLimit(const char* value) noexcept {
  if(!value||!*value)return 0;
  unsigned count=0;
  for(;*value;++value){
    if(*value<'0'||*value>'9'||count>6)return 0;
    count=count*10+unsigned(*value-'0');
  }
  return count<=64?count:0;
}
inline void appendEnvironment(std::vector<std::string>& environment,bool offline) {
  const std::string profile=std::string(profileVariable)+'=',recipe=std::string(recipeVariable)+'=';
  environment.erase(std::remove_if(environment.begin(),environment.end(),[&](const auto& item){
    return item.rfind(profile,0)==0||item.rfind(recipe,0)==0;
  }),environment.end());
  const unsigned count=offline?parseLimit(std::getenv(profileVariable)):0;
  if(count)environment.push_back(recipe+std::to_string(getpid())+' '+std::to_string(count));
}
inline unsigned frameLimit() noexcept {
  try {
    const char* recipe=std::getenv(recipeVariable);
    if(!recipe)return 0;
    uint64_t parent=0;std::string count,extra;std::istringstream input(recipe);
    if(!(input>>parent>>count)||(input>>extra)||parent!=uint64_t(getppid())||
        gpu_worker_lifetime::expectedParent()!=getppid())return 0;
    return parseLimit(count.c_str());
  }catch(...){return 0;}
}
}

namespace blah2::gpu_receive_deadline {
using Clock=std::chrono::steady_clock;
struct WaitResult {
  enum class Kind { ready, timed_out, poll_error, socket_error };
  Kind kind=Kind::ready;
  int pollResult=0;
  short revents=0;
  int err=0;
  Clock::time_point at{};
};
// A host thread may resume after the worker has completed. Always inspect the
// queue, even at/after expiry; an empty queue receives no renewed allowance.
inline WaitResult waitReadableDetailed(int descriptor,Clock::time_point deadline){
  for(;;){
    const auto remaining=deadline-Clock::now();
    const auto milliseconds=std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
    const auto rounded=milliseconds.count()+(remaining>milliseconds?1:0);
    pollfd socket{descriptor,POLLIN,0};
    errno=0;
    const int ready=poll(&socket,1,int(std::max<int64_t>(0,std::min<int64_t>(rounded,INT_MAX))));
    const int err=errno;
    const auto now=Clock::now();
    if(ready<0&&err==EINTR)continue; // Recompute the same absolute deadline.
    if(ready<0)return {WaitResult::Kind::poll_error,ready,socket.revents,err,now};
    if(ready>0){
      if(socket.revents&(POLLIN|POLLHUP))
        return {WaitResult::Kind::ready,ready,socket.revents,0,now};
      return {WaitResult::Kind::socket_error,ready,socket.revents,err,now};
    }
    if(now>=deadline)return {WaitResult::Kind::timed_out,0,socket.revents,0,now};
  }
}
inline void waitReadable(int descriptor,Clock::time_point deadline,const char* failure){
  const auto result=waitReadableDetailed(descriptor,deadline);
  if(result.kind!=WaitResult::Kind::ready)throw std::runtime_error(failure);
}
}
