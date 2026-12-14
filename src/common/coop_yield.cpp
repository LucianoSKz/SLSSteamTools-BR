#include "coop_yield.h"

#include <chrono>
#include <thread>

namespace CoopYield {

void PollUntil(const std::function<bool()>& done) {
    while (!done())
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

std::unique_lock<std::mutex> LockPolling(std::mutex& mtx) {
    std::unique_lock<std::mutex> lock(mtx, std::defer_lock);
    while (!lock.try_lock())
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return lock;
}

} // namespace CoopYield
