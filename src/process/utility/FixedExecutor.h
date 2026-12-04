#ifndef FIXED_EXECUTOR_H
#define FIXED_EXECUTOR_H

#include <cstddef>
#include <functional>
#include <future>
#include <memory>

namespace blah2::utility
{

// Persistent bounded workers for short, repeated DSP batches. Calls are
// synchronous and exception-safe; no batch work survives parallel_for().
// Batch completion includes restoration of each owned worker's idle state.
class FixedExecutor
{
public:
  explicit FixedExecutor(std::size_t workers);
  ~FixedExecutor();
  FixedExecutor(const FixedExecutor&) = delete;
  FixedExecutor& operator=(const FixedExecutor&) = delete;

  void parallel_for(std::size_t count,
    const std::function<void(std::size_t)>& work);
  // Borrow only currently idle workers, behind ordinary queued work. check()
  // bounds admission and cancels unstarted items; all admitted work is joined
  // before returning or throwing. Retirement waits only for this batch's
  // items, never unrelated jobs. admittedWorkers reports admission width,
  // which is distinct from pool size. Never call from this executor's worker.
  void borrow(std::size_t count, const std::function<void(std::size_t)>& work,
    const std::function<void()>& check, std::size_t* admittedWorkers = nullptr);
  std::future<void> submit(std::function<void()> work);
  std::size_t size() const;

private:
  struct State;
  std::unique_ptr<State> state_;
};

} // namespace blah2::utility

#endif
