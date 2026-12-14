#pragma once
// Polling waits for Steam-owned threads. There is no cooperative yield hook on
// Linux (the only registration site was the removed Windows tree), so these
// are plain sleep-polls: they wait without spinning, nothing more.
// MUST be called holding no CR mutex.

#include <functional>
#include <mutex>

namespace CoopYield {

// Sleep-poll until done() returns true.
void PollUntil(const std::function<bool()>& done);

// Acquire mtx by polling try_lock with 2ms sleeps.
std::unique_lock<std::mutex> LockPolling(std::mutex& mtx);

} // namespace CoopYield
