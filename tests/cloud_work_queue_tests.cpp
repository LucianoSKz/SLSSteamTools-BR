// cloud_work_queue.cpp against an in-memory fake provider, 1 worker, no backoff.
#include "cloud_work_queue.h"
#include "cloud_provider.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace Log { void Write(const char*, ...) {} }
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned) {}

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

struct FakeProvider : ICloudProvider {
    const char* fakeName = "fake";
    mutable std::mutex mu;
    std::unordered_map<std::string, std::vector<uint8_t>> store;
    std::atomic<int> uploads{0};
    std::atomic<int> removes{0};
    std::atomic<int> existsChecks{0};
    std::atomic<int> uploadFailsLeft{0};
    std::atomic<int> removeFailsLeft{0};
    std::atomic<int> existsErrorsLeft{0};
    bool existsAlways = false;
    // Deterministic gate: when armed, Upload blocks until released (lets tests
    // enqueue more work while the single worker is busy).
    std::condition_variable gateCv;
    bool gateArmed = false;
    bool gateOpen = false;
    int gateEntered = 0;

    const char* Name() const override { return fakeName; }
    bool Init(const std::string&) override { return true; }
    void Shutdown() override {}
    bool IsAuthenticated() const override { return true; }
    bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
        ++uploads;
        {
            std::unique_lock<std::mutex> lk(mu);
            if (gateArmed) {
                ++gateEntered;
                gateCv.notify_all();
                gateCv.wait(lk, [&] { return gateOpen; });
            }
        }
        if (uploadFailsLeft.load() > 0) { --uploadFailsLeft; return false; }
        std::lock_guard<std::mutex> lk(mu);
        store[path] = std::vector<uint8_t>(data, data + len);
        return true;
    }
    bool Download(const std::string&, std::vector<uint8_t>&) override { return false; }
    bool Remove(const std::string& path) override {
        ++removes;
        if (removeFailsLeft.load() > 0) { --removeFailsLeft; return false; }
        std::lock_guard<std::mutex> lk(mu);
        store.erase(path);
        return true;
    }
    ExistsStatus CheckExists(const std::string& path) override {
        ++existsChecks;
        if (existsErrorsLeft.load() > 0) { --existsErrorsLeft; return ExistsStatus::Error; }
        if (existsAlways) return ExistsStatus::Exists;
        std::lock_guard<std::mutex> lk(mu);
        return store.count(path) ? ExistsStatus::Exists : ExistsStatus::Missing;
    }
    std::vector<FileInfo> List(const std::string&) override { return {}; }
    bool Has(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu);
        return store.count(path) != 0;
    }
    std::vector<uint8_t> Get(const std::string& path) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = store.find(path);
        return it == store.end() ? std::vector<uint8_t>{} : it->second;
    }
};

FakeProvider g_provider;
std::vector<std::string> g_reports;

void InitQueue() {
    CloudWorkQueue::Shutdown();
    CloudWorkQueue::SetWorkerThreadCount(1);
    CloudWorkQueue::SetRetryBackoffUnitMs(0);
    CloudWorkQueue::Init(&g_provider,
        [](const std::string& msg) { g_reports.push_back(msg); });
}

CloudWorkQueue::WorkItem Upload(const std::string& path, const std::string& data) {
    CloudWorkQueue::WorkItem item;
    item.type = CloudWorkQueue::WorkItem::Upload;
    item.cloudPath = path;
    item.data.assign(data.begin(), data.end());
    return item;
}

CloudWorkQueue::WorkItem Delete(const std::string& path) {
    CloudWorkQueue::WorkItem item;
    item.type = CloudWorkQueue::WorkItem::Delete;
    item.cloudPath = path;
    return item;
}

// Poll until the queue drains (or timeout). DrainQueue() has a 30s timeout;
// polling HasPendingWorkForPrefix keeps failing cases fast.
bool WaitDrained(const std::string& prefix, int timeoutMs = 8000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!CloudWorkQueue::HasPendingWorkForPrefix(prefix)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return !CloudWorkQueue::HasPendingWorkForPrefix(prefix);
}

void TestUploadAndDelete() {
    InitQueue();
    const std::string p = "4242/777/saves/a.sav";
    CloudWorkQueue::EnqueueWork(Upload(p, "hello"));
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(g_provider.Has(p));
    CHECK0(g_provider.Get(p) == std::vector<uint8_t>({'h','e','l','l','o'}));
    CloudWorkQueue::EnqueueWork(Delete(p));
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(!g_provider.Has(p));
    CHECK0(g_provider.uploads.load() >= 1);
    CHECK0(g_provider.removes.load() >= 1);
}

void TestSkipIfExists() {
    InitQueue();
    const std::string p = "4242/777/saves/b.sav";
    auto item = Upload(p, "first");
    item.skipIfExists = true;
    CloudWorkQueue::EnqueueWork(item);
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(g_provider.Get(p) == std::vector<uint8_t>({'f','i','r','s','t'}));
    int uploadsBefore = g_provider.uploads.load();
    CloudWorkQueue::EnqueueWork(Upload(p, "second"));
    // Non-skip upload always writes.
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(g_provider.uploads.load() > uploadsBefore);
    // skipIfExists with exists present must not call Upload.
    auto skip = Upload(p, "third");
    skip.skipIfExists = true;
    uploadsBefore = g_provider.uploads.load();
    CloudWorkQueue::EnqueueWork(skip);
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(g_provider.uploads.load() == uploadsBefore);
    CHECK0(g_provider.Get(p) == std::vector<uint8_t>({'s','e','c','o','n','d'}));
}

void TestUploadRetrySucceeds() {
    InitQueue();
    g_provider.uploadFailsLeft = 2;
    const std::string p = "4242/777/saves/c.sav";
    CloudWorkQueue::EnqueueWork(Upload(p, "data"));
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(g_provider.Has(p));
    CHECK0(g_provider.uploads.load() >= 3);  // 2 failures + success
}

void TestUploadExhaustsRetries() {
    InitQueue();
    g_provider.uploadFailsLeft = 100;
    const std::string p = "4242/777/saves/d.sav";
    int uploadsBefore = g_provider.uploads.load();
    CloudWorkQueue::EnqueueWork(Upload(p, "data"));
    // Retries: initial + 3 transfer retries, then the item lands in failed set.
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(!g_provider.Has(p));
    CHECK0(g_provider.uploads.load() - uploadsBefore == 4);
    // DrainQueueForApp reports failure for this app but succeeds for another.
    CHECK0(!CloudWorkQueue::DrainQueueForApp(4242, 777));
    CHECK0(CloudWorkQueue::DrainQueueForApp(4242, 999));
    // ClearFailedWorkForPrefix clears only the path set; the stored failed
    // item is requeued by the next drain and fails again while provider is down.
    CloudWorkQueue::ClearFailedWorkForPrefix("4242/777/");
    CHECK0(!CloudWorkQueue::DrainQueueForApp(4242, 777));
    // Once the provider recovers, the requeued item drains successfully.
    g_provider.uploadFailsLeft = 0;
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(CloudWorkQueue::DrainQueueForApp(4242, 777));
}

void TestDeleteRetrySucceeds() {
    InitQueue();
    const std::string p = "4242/777/saves/e.sav";
    { std::lock_guard<std::mutex> lk(g_provider.mu); g_provider.store[p] = {'x'}; }
    g_provider.removeFailsLeft = 1;
    CloudWorkQueue::EnqueueWork(Delete(p));
    CHECK0(WaitDrained("4242/777/"));
    CHECK0(!g_provider.Has(p));
}

void TestDedupIdenticalUpload() {
    InitQueue();
    const std::string p = "4242/777/saves/f.sav";
    CloudWorkQueue::EnqueueWork(Upload(p, "same"));
    CloudWorkQueue::DrainQueue();  // waits for activeWorkers==0 too
    int uploadsBefore = g_provider.uploads.load();
    CloudWorkQueue::EnqueueWork(Upload(p, "same"));
    CHECK0(WaitDrained("4242/777/"));
    // Recent identical upload is deduped at enqueue time.
    CHECK0(g_provider.uploads.load() == uploadsBefore);
}


void TestQueuedUploadReplacedByNewer() {
    InitQueue();
    const std::string blocker = "4242/777/saves/blocker.sav";
    const std::string p = "4242/777/saves/repl.sav";
    // Occupy the single worker with a gated upload.
    {
        std::lock_guard<std::mutex> lk(g_provider.mu);
        g_provider.gateArmed = true; g_provider.gateOpen = false; g_provider.gateEntered = 0;
    }
    CloudWorkQueue::EnqueueWork(Upload(blocker, "b"));
    {   // wait until the worker is inside Upload
        std::unique_lock<std::mutex> lk(g_provider.mu);
        bool entered = g_provider.gateCv.wait_for(lk, std::chrono::seconds(5),
            [&] { return g_provider.gateEntered >= 1; });
        CHECK0(entered);
    }
    int uploadsBefore = g_provider.uploads.load();
    CloudWorkQueue::EnqueueWork(Upload(p, "v1"));
    CloudWorkQueue::EnqueueWork(Upload(p, "v22"));  // replaces queued v1
    { std::lock_guard<std::mutex> lk(g_provider.mu); g_provider.gateOpen = true; g_provider.gateCv.notify_all(); }
    CHECK0(WaitDrained("4242/777/"));
    CloudWorkQueue::DrainQueue();
    // Only the newer payload reached the provider; exactly one upload for p.
    CHECK0(g_provider.Get(p) == std::vector<uint8_t>({'v','2','2'}));
    CHECK0(g_provider.uploads.load() - uploadsBefore == 1);
    { std::lock_guard<std::mutex> lk(g_provider.mu); g_provider.gateArmed = false; }
}

void TestDeleteBarrierPreventsIdenticalDedup() {
    InitQueue();
    const std::string p = "4242/777/saves/barrier.sav";
    CloudWorkQueue::EnqueueWork(Upload(p, "same"));
    CloudWorkQueue::DrainQueue();
    int uploadsBefore = g_provider.uploads.load();
    // Delete clears the recent fingerprint, so the identical re-upload is
    // NOT deduped even though the bytes match the last upload.
    CloudWorkQueue::EnqueueWork(Delete(p));
    CloudWorkQueue::EnqueueWork(Upload(p, "same"));
    CHECK0(WaitDrained("4242/777/"));
    CloudWorkQueue::DrainQueue();
    CHECK0(g_provider.uploads.load() - uploadsBefore == 1);
    CHECK0(g_provider.Get(p) == std::vector<uint8_t>({'s','a','m','e'}));
}

void TestBestEffortDoesNotBlockAppDrain() {
    InitQueue();
    const std::string p = "4242/777/saves/besteffort.sav";
    g_provider.uploadFailsLeft = 100;
    auto item = Upload(p, "x");
    item.bestEffort = true;
    CloudWorkQueue::EnqueueWork(item);
    CHECK0(WaitDrained("4242/777/"));
    // bestEffort failure does not poison the app's drain result.
    CHECK0(CloudWorkQueue::DrainQueueForApp(4242, 777));
    g_provider.uploadFailsLeft = 0;
}

// Re-Init retires the old generation without losing or duplicating work, and
// leaves no worker behind between cycles.
void TestReinitRetiresOldGeneration() {
    for (int cycle = 0; cycle < 10; ++cycle) {
        InitQueue();
        const std::string p = "4242/777/saves/cycle" + std::to_string(cycle) + ".sav";
        const int before = g_provider.uploads.load();
        CloudWorkQueue::EnqueueWork(Upload(p, "payload"));
        CHECK0(CloudWorkQueue::DrainQueueForApp(4242, 777));
        CHECK0(g_provider.Has(p));
        CHECK0(g_provider.uploads.load() - before == 1);
        CHECK0(!CloudWorkQueue::HasActiveWorkers());
    }
}

// A worker dequeues under one provider; a re-Init in the middle of that item's
// I/O must keep the item on its original provider and let the retired worker
// drop out without doing more work (no retry upload into the new provider).
void TestGenerationSwapDuringInflight() {
    struct GateProvider : FakeProvider {
        bool Upload(const std::string& path, const uint8_t* data, size_t len) override {
            ++uploads;
            std::unique_lock<std::mutex> lk(mu);
            ++gateEntered;
            gateCv.notify_all();
            gateCv.wait(lk, [&] { return gateOpen; });
            store[path] = std::vector<uint8_t>(data, data + len);
            return true;
        }
    };

    // FakeProvider::Upload only parks on the gate when it is armed.
    FakeProvider oldP;
    oldP.gateArmed = true;
    oldP.fakeName = "old";
    GateProvider newP;
    newP.fakeName = "new";
    newP.gateOpen = true; // the new provider must never block

    CloudWorkQueue::Shutdown();
    CloudWorkQueue::SetWorkerThreadCount(1);
    CloudWorkQueue::SetRetryBackoffUnitMs(0);
    CloudWorkQueue::Init(&oldP);

    const std::string p = "4242/777/saves/inflight.sav";
    CloudWorkQueue::EnqueueWork(Upload(p, "payload"));

    // Wait until the worker is inside the old provider's Upload.
    {
        std::unique_lock<std::mutex> lk(oldP.mu);
        bool entered = oldP.gateCv.wait_for(lk, std::chrono::seconds(5),
            [&] { return oldP.gateEntered > 0; });
        CHECK0(entered);
    }

    // Re-Init under a new provider while the old upload is in flight. Init
    // retires the generation and waits up to 5s for the worker; the gate
    // holds it there, so release it from a helper thread.
    std::thread releaser([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        {
            std::lock_guard<std::mutex> lk(oldP.mu);
            oldP.gateOpen = true;
        }
        oldP.gateCv.notify_all();
    });
    CloudWorkQueue::Init(&newP);
    releaser.join();

    CHECK0(oldP.uploads.load() == 1);
    CHECK0(oldP.Has(p));
    CHECK0(newP.uploads.load() == 0);
    CHECK0(!newP.Has(p));

    CloudWorkQueue::Shutdown();
    CloudWorkQueue::Init(&g_provider);
}

} // namespace

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
    if (run("TestUploadAndDelete")) TestUploadAndDelete();
    if (run("TestSkipIfExists")) TestSkipIfExists();
    if (run("TestUploadRetrySucceeds")) TestUploadRetrySucceeds();
    if (run("TestUploadExhaustsRetries")) TestUploadExhaustsRetries();
    if (run("TestDeleteRetrySucceeds")) TestDeleteRetrySucceeds();
    if (run("TestDedupIdenticalUpload")) TestDedupIdenticalUpload();
    if (run("TestQueuedUploadReplacedByNewer")) TestQueuedUploadReplacedByNewer();
    if (run("TestDeleteBarrierPreventsIdenticalDedup")) TestDeleteBarrierPreventsIdenticalDedup();
    if (run("TestBestEffortDoesNotBlockAppDrain")) TestBestEffortDoesNotBlockAppDrain();
    if (run("TestReinitRetiresOldGeneration")) TestReinitRetiresOldGeneration();
    if (run("TestGenerationSwapDuringInflight")) TestGenerationSwapDuringInflight();
    CloudWorkQueue::Shutdown();
    if (g_failures == 0) { std::printf("cloud_work_queue_tests: all tests passed\n"); return 0; }
    std::printf("cloud_work_queue_tests: %d failure(s)\n", g_failures);
    return 1;
}
