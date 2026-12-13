// rpc_handlers.cpp tested against in-memory fakes for its storage / HTTP /
// KV / journal edges. BatchTracker, protobuf and batch_merge are the REAL
// implementations; only the leaf dependencies are faked.
#include "rpc_handlers.h"
#include "cloud_storage.h"
#include "local_storage.h"
#include "pending_ops_journal.h"
#include "batch_tracker.h"
#include "http_server.h"
#include "http_util.h"
#include "steam_kv_injector.h"
#include "autocloud_scan.h"
#include "log.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

constexpr uint32_t kAcct = 4242;
constexpr uint32_t kApp = 777;
constexpr uint16_t kPort = 54321;

struct FakeState {
  FakeState() = default;
  FakeState(const FakeState&) = delete;
  FakeState& operator=(const FakeState&) = delete;
  uint32_t account = 0; // guarded by mu where threads race; direct in tests
  std::string steamPath;
  bool cloudActive = false;
  bool shuttingDown = false;
  bool inflightEntered = true;

  std::unordered_map<uint64_t, CloudStorage::StateFetchResult> fetchState;
  std::unordered_map<uint64_t, CloudStorage::StateFetchResult> fetchServe;
  std::unordered_map<uint64_t, CloudStorage::StateFetchResult> fetchServeImm;
  std::unordered_map<uint64_t, uint64_t> fetchCN;
  std::unordered_map<uint64_t, CloudStorage::ManifestDelta> manifestDelta;
  std::unordered_map<uint64_t, CloudStorage::Manifest> localManifest;
  std::unordered_map<uint64_t, uint64_t> localCN;
  std::unordered_map<uint64_t, std::vector<LocalStorage::FileEntry>> localFiles;
  std::unordered_map<uint64_t, std::unordered_set<std::string>> cloudRootTokens;
  std::unordered_map<uint64_t, std::unordered_map<std::string,std::string>> cloudFileTokens;
  std::unordered_map<uint64_t, std::unordered_set<std::string>> localRootTokens;
  std::unordered_map<uint64_t, std::unordered_map<std::string,std::string>> localFileTokens;

  std::vector<std::pair<uint64_t, CloudStorage::CloudAppState>> published;
  int publishCalls = 0;
  bool publishResult = true;
  bool storeStagedResult = true, deleteResult = true, deleteStagedResult = true;
  bool promoteResult = true;
  int promoteCalls = 0;
  std::vector<std::string> promoteUploads, promoteDeletes;
  std::vector<std::string> storedStaged, deletedStagedOk, manifestUpdates, manifestRemovals;
  std::unordered_map<uint64_t, CloudStorage::Manifest> manifestLocalSaves; // key -> last save
  std::vector<uint64_t> manifestSnapshots;
  int gcCalls = 0;
  std::vector<uint64_t> notedClients;
  int waitPublishCalls = 0;
  int retrieveCalls = 0;

  std::map<std::pair<uint64_t,std::string>, std::vector<uint8_t>> httpBlobs;
  std::vector<std::string> httpDeleted;

  bool kvReady = false;
  bool kvHasQuota = false;
  uint64_t kvQuotaBytes = 0;
  uint32_t kvMaxFiles = 0;
  int kvInjectQuotaCalls = 0;
  std::vector<std::pair<uint32_t,std::pair<uint64_t,uint32_t>>> kvInjected;
  int kvSaveFilesCalls = 0;

  AutoCloudScan::ScanResult scanResult;
  std::vector<AutoCloudUtil::AutoCloudRuleNative> rules;
  std::vector<AutoCloudUtil::AutoCloudRootOverrideNative> overrides;
  std::unordered_map<std::string,std::string> tokenDirs;

  std::vector<PendingOpsJournal::Entry> launchPendingOps;
  std::vector<std::string> journalEvents;
  PendingOpsJournal::Entry lastSuspend, lastLaunch;
  bool lastSuspendUploads = false;
  uint64_t lastResumeClient = 0;

  std::mutex mu;
};

FakeState F;
std::mutex g_syncMutex;
// Local copy of the production key formula (batch_tracker.h): calling the
// inline MakeAppAccountKey here generates an out-of-line reference at -O3.
uint64_t Key(uint32_t a, uint32_t app) { return (static_cast<uint64_t>(a) << 32) | app; }

void Reset() {
  // Detached workers from the previous test (prefetch, async publish) may still
  // be inside the fakes; wait for them to drain before tearing F down.
  for (int i = 0; i < 200 && F.inflightEntered == false; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  // FakeState holds an atomic + mutex; rebuild it in place instead of assigning.
  F.~FakeState();
  new (&F) FakeState();
  F.account = kAcct;
  F.steamPath = "/steam/";
  CloudIntercept::ShutdownRpcHandlers();
  // The real BatchTracker is process-global; clear any batch a previous test left.
  uint64_t active = CloudIntercept::BatchTracker_ActiveId(kAcct, kApp);
  if (active != 0) CloudIntercept::BatchTracker_Clear(kAcct, kApp, active);
}

CloudStorage::FileEntry CloudFE(uint8_t seed, uint64_t size=100, uint64_t ts=1000, uint32_t persist=0, uint32_t plat=0xFFFFFFFFu) {
  CloudStorage::FileEntry fe; fe.sha.assign(20, seed); fe.size=size; fe.timestamp=ts; fe.persistState=persist; fe.platformsToSync=plat; return fe;
}
CloudStorage::ManifestEntry ManE(uint8_t seed, uint64_t size=100, uint64_t ts=1000) {
  CloudStorage::ManifestEntry me; me.sha.assign(20, seed); me.size=size; me.timestamp=ts; return me;
}
LocalStorage::FileEntry LocalFE(std::string name, uint8_t seed=1, uint64_t size=100, uint64_t ts=1000) {
  LocalStorage::FileEntry fe; fe.filename=std::move(name); fe.sha.assign(20, seed); fe.rawSize=size; fe.timestamp=ts; return fe;
}
std::vector<uint8_t> ShaBytes(uint8_t seed) { return std::vector<uint8_t>(20, seed); }

CloudStorage::StateFetchResult FetchRes(CloudStorage::StateFetchStatus st, CloudStorage::CloudAppState s={}) {
  CloudStorage::StateFetchResult r; r.status=st; r.state=std::move(s); return r;
}
CloudStorage::StateFetchResult FetchRes(CloudStorage::StateFetchStatus st, uint64_t cn,
                                        std::unordered_map<std::string, CloudStorage::FileEntry> files,
                                        uint64_t buildId=0) {
  CloudStorage::CloudAppState s; s.cn=cn; s.appBuildId=buildId; s.files=std::move(files);
  return FetchRes(st, std::move(s));
}

void SetFetchServeImm(CloudStorage::StateFetchStatus st, uint64_t cn,
                      std::unordered_map<std::string, CloudStorage::FileEntry> files={}, uint64_t buildId=0) {
  F.fetchServeImm[Key(kAcct,kApp)] = FetchRes(st, cn, std::move(files), buildId);
}
void SetFetchServe(CloudStorage::StateFetchStatus st, uint64_t cn,
                   std::unordered_map<std::string, CloudStorage::FileEntry> files={}) {
  F.fetchServe[Key(kAcct,kApp)] = FetchRes(st, cn, std::move(files));
}
void SetFetchState(CloudStorage::StateFetchStatus st, uint64_t cn,
                   std::unordered_map<std::string, CloudStorage::FileEntry> files={}) {
  F.fetchState[Key(kAcct,kApp)] = FetchRes(st, cn, std::move(files));
}

// Request builders: real protobuf through PB::Writer + PB::Parse.
// PB::Field.data points INTO the parsed buffer, so keep every request's bytes
// alive here (deque: element addresses stay stable across push_back).
std::vector<PB::Field> Fields(const PB::Writer& w) {
  static thread_local std::deque<std::vector<uint8_t>> keepAlive;
  keepAlive.push_back(w.Data());
  const auto& buf = keepAlive.back();
  return PB::Parse(buf.data(), buf.size());
}
std::vector<PB::Field> VarReq(std::initializer_list<std::pair<uint32_t,uint64_t>> kv) {
  PB::Writer w; for (auto& p : kv) w.WriteVarint(p.first, p.second); return Fields(w);
}
std::vector<PB::Field> StrReq(std::initializer_list<std::pair<uint32_t,std::string>> kv) {
  PB::Writer w; for (auto& p : kv) w.WriteString(p.first, p.second); return Fields(w);
}

// Response readers.
std::vector<PB::Field> RespFields(const CloudIntercept::RpcResult& r) { return PB::Parse(r.body.Data().data(), r.body.Data().size()); }
uint64_t GetVar(const std::vector<PB::Field>& f, uint32_t n, uint64_t dflt=0) {
  auto* x = PB::FindField(f, n); return x ? x->varintVal : dflt;
}
std::string GetStr(const std::vector<PB::Field>& f, uint32_t n) {
  auto* x = PB::FindField(f, n);
  if (!x || x->wireType != PB::LengthDelimited) return {};
  return std::string(reinterpret_cast<const char*>(x->data), x->dataLen);
}
std::vector<std::vector<PB::Field>> SubMsgs(const std::vector<PB::Field>& f, uint32_t n) {
  std::vector<std::vector<PB::Field>> out;
  for (auto& x : f) if (x.fieldNum == n && x.wireType == PB::LengthDelimited) out.push_back(PB::Parse(x.data, x.dataLen));
  return out;
}
std::vector<std::string> StrFields(const std::vector<PB::Field>& f, uint32_t n) {
  std::vector<std::string> out;
  for (auto& x : f) if (x.fieldNum == n && x.wireType == PB::LengthDelimited) out.emplace_back(reinterpret_cast<const char*>(x.data), x.dataLen);
  return out;
}
bool WaitFor(const std::function<bool()>& pred, int ms=8000) {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (std::chrono::steady_clock::now() < end) { if (pred()) return true; std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
  return pred();
}
size_t JournalCount(const char* ev) { std::lock_guard<std::mutex> lk(F.mu); return (size_t)std::count(F.journalEvents.begin(), F.journalEvents.end(), ev); }
bool PublishedHas(const std::string& name) { std::lock_guard<std::mutex> lk(F.mu); return !F.published.empty() && F.published.back().second.files.count(name) > 0; }
bool PublishedLacks(const std::string& name) { std::lock_guard<std::mutex> lk(F.mu); return !F.published.empty() && F.published.back().second.files.count(name) == 0; }
uint64_t PublishedCN() { std::lock_guard<std::mutex> lk(F.mu); return F.published.empty() ? 0 : F.published.back().second.cn; }

void NoteJournal(const char* ev) { std::lock_guard<std::mutex> lk(F.mu); F.journalEvents.emplace_back(ev); }

// ---------------------------------------------------------------------------
// Conflict-resolution state (pure in-process, no deps).
// ---------------------------------------------------------------------------
void TestConflictResolutionState() {
  Reset();
  CloudIntercept::RecordConflictResolution(kApp, true);
  CHECK0(CloudIntercept::ConsumeConflictLocalChoice(kApp)); // first consume takes it
  CHECK0(!CloudIntercept::ConsumeConflictLocalChoice(kApp)); // second consume: gone
  CloudIntercept::RecordConflictResolution(kApp, true);
  CloudIntercept::RecordConflictResolution(kApp, false); // keep-cloud clears
  CHECK0(!CloudIntercept::ConsumeConflictLocalChoice(kApp));
  CloudIntercept::RecordConflictResolution(kApp + 1, true);
  CHECK0(!CloudIntercept::ConsumeConflictLocalChoice(kApp)); // per-app isolation
  CHECK0(CloudIntercept::ConsumeConflictLocalChoice(kApp + 1));
}

// Without an account id the changelist must answer a *delta* asking Steam to
// keep its local files (is_only_delta=1) at CN 0 -- never authoritative-empty.
void TestChangelistNoAccountIsSafeDelta() {
  Reset();
  F.account = 0;
  auto r = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 5}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 0);
  CHECK0(GetVar(f, 3) == 1);
  CHECK0(GetVar(f, 6) == 0);
  CHECK0(!GetStr(f, 5).empty());
  CHECK0(SubMsgs(f, 2).empty());
}

// Cloud unreachable (FetchFailed): serve local files as a delta at
// max(clientCN, cloudCN) so Steam never reads this as "cloud empty" and
// uploads local state over a newer cloud save (the rollback bug).
void TestChangelistInconclusiveFetchServesLocalDelta() {
  Reset();
  F.cloudActive = true;
  SetFetchServeImm(CloudStorage::StateFetchStatus::FetchFailed, 0);
  F.localFiles[Key(kAcct,kApp)] = { LocalFE("slot/a.sav", 3, 42, 900), LocalFE("cn.cloudredirect", 9, 1, 1) };
  auto r = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 7}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 7); // max(clientCN=7, cloudCN=0), never rewound
  CHECK0(GetVar(f, 3) == 1); // delta
  auto files = SubMsgs(f, 2);
  CHECK(files.size() == 1, "files=%zu expected 1 (reserved filtered)", files.size());
  if (!files.empty()) {
    CHECK0(GetStr(files[0], 1) == "a.sav");
    CHECK0(GetVar(files[0], 4) == 42);
  }
}

// New app, cloud authoritatively empty at CN 0: authoritative empty answer so
// Steam scans disk and uploads (is_only_delta=0).
void TestChangelistNewAppAuthoritativeEmpty() {
  Reset();
  F.cloudActive = true;
  SetFetchServeImm(CloudStorage::StateFetchStatus::NotFound, 0);
  F.localManifest[Key(kAcct,kApp)] = {};
  auto r = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 0}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 0);
  CHECK0(GetVar(f, 3) == 0);
  CHECK0(SubMsgs(f, 2).empty());
}

// First call with cloud data: full authoritative manifest carrying cloud
// sha/size/timestamp, persist_state/platforms from the cloud entry, and the
// path prefix table. A second call at the same CN must degrade to a delta
// that only re-serves files missing locally.
void TestChangelistFullManifestThenMissingOnly() {
  Reset();
  F.cloudActive = true;
  F.fetchCN[Key(kAcct,kApp)] = 9;
  std::unordered_map<std::string, CloudStorage::FileEntry> cloudFiles{
    {"slot/present.sav", CloudFE(1, 100, 1000, 0, 0xFFFFFFFFu)},
    {"slot/missing.sav", CloudFE(2, 200, 2000, 1, 3)},
    {"cn.cloudredirect", CloudFE(9, 1, 1)},
  };
  SetFetchServeImm(CloudStorage::StateFetchStatus::Ok, 9, cloudFiles, 55);
  F.localFiles[Key(kAcct,kApp)] = { LocalFE("slot/present.sav", 1, 100, 1000) };
  // No per-CN delta -> first call serves the full manifest.
  CloudStorage::ManifestDelta emptyDelta; emptyDelta.serverCN = 9;
  F.manifestDelta[Key(kAcct,kApp)] = emptyDelta;

  auto r1 = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 0}}));
  auto f1 = RespFields(r1);
  CHECK0(GetVar(f1, 1) == 9);
  CHECK0(GetVar(f1, 3) == 0); // not a delta: full inventory
  CHECK0(GetVar(f1, 6) == 55);
  auto files1 = SubMsgs(f1, 2);
  CHECK(files1.size() == 2, "files=%zu expected 2 (reserved excluded)", files1.size());
  const auto prefixes = StrFields(f1, 4);
  CHECK(prefixes.size() == 1, "prefixes=%zu expected 1", prefixes.size());
  for (auto& ff : files1) {
    const std::string leaf = GetStr(ff, 1);
    if (leaf == "present.sav") {
      CHECK0(GetVar(ff, 4) == 100);
      CHECK0(GetVar(ff, 3) == 1000);
      CHECK0(GetVar(ff, 5) == 0);
      CHECK0(GetVar(ff, 6) == 0xFFFFFFFFu);
    } else if (leaf == "missing.sav") {
      CHECK0(GetVar(ff, 4) == 200);
      CHECK0(GetVar(ff, 3) == 2000);
      CHECK0(GetVar(ff, 5) == 1); // persist_state from cloud entry
      CHECK0(GetVar(ff, 6) == 3);  // platforms from cloud entry
    } else {
      CHECK0(false);
    }
  }
  if (!prefixes.empty()) CHECK0(prefixes[0].size() >= 5 && prefixes[0].substr(prefixes[0].size() - 5) == "slot/");

  // Second call, same cloud CN: only the locally-missing file is re-served.
  auto r2 = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 0}}));
  auto f2 = RespFields(r2);
  CHECK0(GetVar(f2, 3) == 1); // delta now
  auto files2 = SubMsgs(f2, 2);
  CHECK(files2.size() == 1, "second call files=%zu expected 1 (missing only)", files2.size());
  if (!files2.empty()) CHECK0(GetStr(files2[0], 1) == "missing.sav");
}

// Client ahead of cloud (failed prior batch): serve a delta restoring only
// cloud files missing locally; never overwrite local files with older cloud
// versions.
void TestChangelistClientAheadRestoresMissingOnly() {
  Reset();
  F.cloudActive = true;
  F.fetchCN[Key(kAcct,kApp)] = 9;
  SetFetchServeImm(CloudStorage::StateFetchStatus::Ok, 9,
                   {{"slot/both.sav", CloudFE(5, 50, 500)}, {"slot/gone.sav", CloudFE(6, 60, 600)}});
  F.localFiles[Key(kAcct,kApp)] = { LocalFE("slot/both.sav", 5, 50, 500) };
  CloudStorage::ManifestDelta emptyDelta; emptyDelta.serverCN = 9;
  F.manifestDelta[Key(kAcct,kApp)] = emptyDelta;

  auto r = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 20}})); // clientCN > cloudCN
  auto f = RespFields(r);
  CHECK0(GetVar(f, 3) == 1);
  auto files = SubMsgs(f, 2);
  CHECK(files.size() == 1, "files=%zu expected 1 (only missing)", files.size());
  if (!files.empty()) CHECK0(GetStr(files[0], 1) == "gone.sav");
}

// A non-empty manifest delta is served verbatim (minus reserved names),
// including tombstones for deletes.
void TestChangelistServesManifestDelta() {
  Reset();
  F.cloudActive = true;
  SetFetchServeImm(CloudStorage::StateFetchStatus::Ok, 9, {{"a.sav", CloudFE(1)}});
  CloudStorage::ManifestDelta d; d.serverCN = 9;
  CloudStorage::ManifestDelta::FileChange fc1; fc1.filename="old.sav"; fc1.sha=ShaBytes(7); fc1.timestamp=70; fc1.size=70;
  CloudStorage::ManifestDelta::FileChange fc2; fc2.filename="gone.sav"; fc2.deleted=true; fc2.timestamp=71;
  CloudStorage::ManifestDelta::FileChange fc3; fc3.filename="cn.cloudredirect"; fc3.deleted=true;
  d.files = {fc1, fc2, fc3};
  F.manifestDelta[Key(kAcct,kApp)] = d;

  auto r = CloudIntercept::HandleGetChangelist(kApp, VarReq({{2, 3}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 9);
  CHECK0(GetVar(f, 3) == 1);
  auto files = SubMsgs(f, 2);
  CHECK(files.size() == 2, "files=%zu expected 2 (reserved delta entry filtered)", files.size());
  bool sawOld=false, sawGone=false;
  for (auto& ff : files) {
    if (GetStr(ff,1)=="old.sav") { sawOld=true; CHECK0(GetVar(ff,5)==0); }
    if (GetStr(ff,1)=="gone.sav") { sawGone=true; CHECK0(GetVar(ff,5)==2); } // deleted -> persist_state 2
  }
  CHECK0(sawOld && sawGone);
}

// Sizes above uint32 must clamp to UINT32_MAX on the wire (Steam fields are
// uint32) instead of wrapping to a small size.
void TestFileDownloadClampsOversize() {
  Reset();
  F.cloudActive = true;
  SetFetchServe(CloudStorage::StateFetchStatus::Ok, 9, {{"big.sav", CloudFE(4, 0x100000001ULL, 1234)}});
  auto r = CloudIntercept::HandleFileDownload(kApp, StrReq({{2, "big.sav"}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == kApp);
  CHECK0(GetVar(f, 2) == 0xFFFFFFFFu);
  CHECK0(GetVar(f, 3) == 0xFFFFFFFFu);
  CHECK0(GetVar(f, 5) == 1234);
  CHECK0(GetStr(f, 7) == "127.0.0.1:54321");
  CHECK0(GetStr(f, 8) == "/download/4242/777/big.sav");
}

// Download metadata priority: cloud state wins over the local manifest cache
// (the local cache is stale on a device that never downloaded the newer
// version; serving its SHA would point at a blob that does not exist).
void TestFileDownloadPrefersCloudSha() {
  Reset();
  F.cloudActive = true;
  SetFetchServe(CloudStorage::StateFetchStatus::Ok, 9, {{"s.sav", CloudFE(0xAA, 111, 1111)}});
  F.localManifest[Key(kAcct,kApp)] = {{"s.sav", ManE(0xBB, 222, 2222)}};
  auto r = CloudIntercept::HandleFileDownload(kApp, StrReq({{2, "s.sav"}}));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 2) == 111);
  CHECK0(GetVar(f, 5) == 1111);
  auto* sha = PB::FindField(f, 4);
  CHECK0(sha && sha->dataLen == 20 && sha->data[0] == 0xAA);
  // No account -> empty body (safe no-op).
  F.account = 0;
  auto r2 = CloudIntercept::HandleFileDownload(kApp, StrReq({{2, "s.sav"}}));
  CHECK0(r2.body.Size() == 0);
}

// Empty / root-token-only names are rejected before any storage access.
void TestFileDownloadRejectsTokenOnlyName() {
  Reset();
  auto r = CloudIntercept::HandleFileDownload(kApp, StrReq({{2, ""}}));
  CHECK0(r.body.Size() == 0);
}

// Quota usage counts the local manifest (reserved names excluded) and reports
// the KV-injected PICS quota when available, else the 1GiB/10000 fallback.
void TestQuotaUsageCountsManifestAndPrefersKv() {
  Reset();
  F.localManifest[Key(kAcct,kApp)] = {{"a.sav", ManE(1, 100)}, {"b.sav", ManE(2, 250)}, {"cn.cloudredirect", ManE(3, 10)}};
  auto r = CloudIntercept::HandleQuotaUsage(kApp, {});
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 2);
  CHECK0(GetVar(f, 2) == 350);
  CHECK0(GetVar(f, 3) == 10000);
  CHECK0(GetVar(f, 4) == 1073741824ULL);

  F.kvReady = true; F.kvHasQuota = true; F.kvQuotaBytes = 5000; F.kvMaxFiles = 7;
  auto r2 = CloudIntercept::HandleQuotaUsage(kApp, {});
  auto f2 = RespFields(r2);
  CHECK0(GetVar(f2, 3) == 7);
  CHECK0(GetVar(f2, 4) == 5000);

  // No account -> fallback quota, zero usage.
  F.account = 0;
  auto f3 = RespFields(CloudIntercept::HandleQuotaUsage(kApp, {}));
  CHECK0(GetVar(f3, 1) == 0);
  CHECK0(GetVar(f3, 4) == 1073741824ULL);
}

// Launch intent with a foreign active session must surface EResult=108
// (Disabled) so Steam shows its conflict UI, and must NOT steal the session.
void TestLaunchIntentForeignSessionConflicts() {
  Reset();
  F.cloudActive = true;
  CloudStorage::CloudAppState s; s.cn = 3;
  s.session.clientId = 999; s.session.machineName = "other-pc"; s.session.operation = "active"; s.session.timeLastUpdated = 100;
  SetFetchState(CloudStorage::StateFetchStatus::Ok, 3, {});
  F.fetchState[Key(kAcct,kApp)].state = s;
  F.launchPendingOps = {};

  PB::Writer w; w.WriteVarint(2, 111); w.WriteString(3, "this-pc"); w.WriteVarint(4, 0);
  auto r = CloudIntercept::HandleLaunchIntent(kApp, Fields(w));
  CHECK(r.eresult == CloudIntercept::kEResultDisabled, "eresult=%d expected 108", r.eresult);
  auto ops = SubMsgs(RespFields(r), 1);
  CHECK(ops.size() == 1, "pending ops=%zu expected 1 (foreign session notice)", ops.size());
  if (!ops.empty()) {
    CHECK0(GetVar(ops[0], 1) == 1);
    CHECK0(GetStr(ops[0], 2) == "other-pc");
    CHECK0(GetVar(ops[0], 3) == 999);
  }
  CHECK0(F.publishCalls == 0); // session not stolen
  CHECK0(JournalCount("ClearUploadPending") == 1);
}

// Clean launch (no foreign session): our session is published lock-only and
// pending journal ops are echoed back.
void TestLaunchIntentAcquiresSessionAndEchoesPending() {
  Reset();
  F.cloudActive = true;
  SetFetchState(CloudStorage::StateFetchStatus::Ok, 3, {});
  PendingOpsJournal::Entry pend; pend.operation = PendingOpsJournal::Operation::UploadPending;
  pend.machineName = "prev-pc"; pend.clientId = 555; pend.timeLastUpdated = 42; pend.osType = 3; pend.deviceType = 2;
  F.launchPendingOps = {pend};

  PB::Writer w; w.WriteVarint(2, 111); w.WriteString(3, "this-pc"); w.WriteVarint(4, 0);
  auto r = CloudIntercept::HandleLaunchIntent(kApp, Fields(w));
  CHECK0(r.eresult == CloudIntercept::kEResultOK);
  CHECK(F.publishCalls == 1, "publishCalls=%d expected 1 (session acquire)", F.publishCalls);
  {
    std::lock_guard<std::mutex> lk(F.mu);
    if (!F.published.empty()) {
      CHECK0(F.published.back().second.session.clientId == 111);
      CHECK0(F.published.back().second.session.operation == "active");
    }
  }
  auto ops = SubMsgs(RespFields(r), 1);
  CHECK(ops.size() == 1, "pending ops=%zu expected 1 echoed", ops.size());
  if (!ops.empty()) {
    CHECK0(GetVar(ops[0], 1) == (uint64_t)PendingOpsJournal::Operation::UploadPending);
    CHECK0(GetStr(ops[0], 2) == "prev-pc");
    CHECK0(GetVar(ops[0], 3) == 555);
    CHECK0(GetVar(ops[0], 5) == 3);
    CHECK0(GetVar(ops[0], 6) == 2);
  }
  CHECK0(std::find(F.notedClients.begin(), F.notedClients.end(), 111) != F.notedClients.end());
}

// Suspend/resume record the session into the journal with the wire fields.
void TestSuspendResumeRecordJournal() {
  Reset();
  PB::Writer w; w.WriteVarint(2, 222); w.WriteString(3, "rig"); w.WriteVarint(4, 1);
  auto r = CloudIntercept::HandleSuspendSession(kApp, Fields(w));
  CHECK0(r.body.Size() == 0);
  {
    std::lock_guard<std::mutex> lk(F.mu);
    CHECK0(F.lastSuspend.clientId == 222);
    CHECK0(F.lastSuspend.machineName == "rig");
    CHECK0(F.lastSuspendUploads);
  }
  auto r2 = CloudIntercept::HandleResumeSession(kApp, VarReq({{2, 222}}));
  CHECK0(r2.body.Size() == 0);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(F.lastResumeClient == 222); }
}

// Begin batch without an account fails fast with EResult=Fail so Steam skips
// CompleteBatch and no orphaned local blobs are left behind.
void TestBeginBatchNoAccountFails() {
  Reset();
  F.account = 0;
  auto r = CloudIntercept::HandleBeginBatch(kApp, {});
  CHECK0(r.eresult == CloudIntercept::kEResultFail);
  CHECK0(r.body.Size() == 0);
}

// Begin batch assigns max(localCN, cloudCN)+1 -- strictly above the cloud CN,
// or Steam re-downloads what it just uploaded. When the cloud CN cannot be
// verified (fetch error), the batch fails instead of risking a regression.
void TestBeginBatchAssignsMaxPlusOneAndFailsOnUnverifiable() {
  Reset();
  F.cloudActive = true;
  F.localCN[Key(kAcct,kApp)] = 10;
  SetFetchServe(CloudStorage::StateFetchStatus::Ok, 12, {});
  auto r = CloudIntercept::HandleBeginBatch(kApp, VarReq({{6, 77}}));
  auto f = RespFields(r);
  CHECK0(r.eresult == CloudIntercept::kEResultOK);
  CHECK0(GetVar(f, 4) == 13); // max(10,12)+1
  CHECK0(GetVar(f, 1) > 0);
  CHECK0(CloudIntercept::BatchTracker_ActiveId(kAcct, kApp) == GetVar(f, 1));
  CHECK0(JournalCount("RecordUploadBatchStart") == 1);

  // Unverifiable cloud CN -> fail, no batch started.
  Reset();
  F.cloudActive = true;
  F.localCN[Key(kAcct,kApp)] = 10;
  SetFetchServe(CloudStorage::StateFetchStatus::FetchFailed, 0);
  auto r2 = CloudIntercept::HandleBeginBatch(kApp, {});
  CHECK0(r2.eresult == CloudIntercept::kEResultFail);
  CHECK0(CloudIntercept::BatchTracker_ActiveId(kAcct, kApp) == 0);
}

// Begin file upload requires an active batch; the response points Steam at
// the local HTTP PUT endpoint with the root token stripped and encoded.
void TestBeginFileUploadRequiresBatchAndBuildsLocalUrl() {
  Reset();
  PB::Writer w; w.WriteVarint(2, 1234); w.WriteVarint(3, 1234); w.WriteString(6, "%GameInstall%slot/my file.sav"); w.WriteVarint(7, 3);
  auto req = Fields(w);
  auto r0 = CloudIntercept::HandleBeginFileUpload(kApp, req);
  CHECK0(r0.eresult == CloudIntercept::kEResultFail); // no active batch

  auto rb = CloudIntercept::HandleBeginBatch(kApp, {});
  CHECK0(rb.eresult == CloudIntercept::kEResultOK);
  auto r = CloudIntercept::HandleBeginFileUpload(kApp, req);
  CHECK0(r.eresult == CloudIntercept::kEResultOK);
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 0); // encrypt_file = false
  auto blocks = SubMsgs(f, 2);
  CHECK(blocks.size() == 1, "blocks=%zu expected 1", blocks.size());
  if (!blocks.empty()) {
    CHECK0(GetStr(blocks[0], 1) == "127.0.0.1:54321");
    CHECK0(GetStr(blocks[0], 2) == "/upload/4242/777/slot/my%20file.sav");
    CHECK0(GetVar(blocks[0], 4) == 4); // PUT
    CHECK0(GetVar(blocks[0], 7) == 1234);
  }
  auto batch = CloudIntercept::BatchTracker_Get(kAcct, kApp, 0);
  CHECK0(batch.filePlatforms.count("slot/my file.sav") && batch.filePlatforms.at("slot/my file.sav") == 3);
}

// Commit publishes the SHA of the exact uploaded bytes (never a disk re-stat,
// which races a concurrent write and publishes a mismatched SHA) and records
// the file in the active batch.
void TestCommitFileUploadRecordsExactBytes() {
  Reset();
  CloudIntercept::HandleBeginBatch(kApp, {});
  F.httpBlobs[{Key(kAcct,kApp), "slot/a.sav"}] = {'h','i'};
  PB::Writer w; w.WriteVarint(1, 1); w.WriteString(4, "%GameInstall%slot/a.sav");
  auto r = CloudIntercept::HandleCommitFileUpload(kApp, Fields(w));
  auto f = RespFields(r);
  CHECK0(GetVar(f, 1) == 1);
  // SHA1("hi") known vector.
  const uint8_t expect[20] = {0xc2,0x2b,0x5f,0x91,0x78,0x34,0x26,0x09,0x42,0x8d,0x6f,0x51,0xb2,0xc5,0xaf,0x4c,0x0b,0xde,0x6a,0x42};
  auto batch = CloudIntercept::BatchTracker_Get(kAcct, kApp, 0);
  CHECK0(batch.uploads.count("slot/a.sav") == 1);
  auto mit = batch.uploadMeta.find("slot/a.sav");
  CHECK(mit != batch.uploadMeta.end(), "uploadMeta missing slot/a.sav");
  if (mit != batch.uploadMeta.end()) {
    CHECK0(mit->second.size == 2);
    CHECK0(mit->second.sha.size() == 20 && std::memcmp(mit->second.sha.data(), expect, 20) == 0);
  }
  // Staged store was used (active batch).
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(std::find(F.storedStaged.begin(), F.storedStaged.end(), "slot/a.sav") != F.storedStaged.end()); }

  // Failed transfer: not committed, blob left alone for batch-end cleanup.
  PB::Writer w2; w2.WriteVarint(1, 0); w2.WriteString(4, "slot/b.sav");
  auto r2 = CloudIntercept::HandleCommitFileUpload(kApp, Fields(w2));
  CHECK0(GetVar(RespFields(r2), 1) == 0);

  // Reserved names are rejected and the staged blob is deleted.
  F.httpBlobs[{Key(kAcct,kApp), "cn.cloudredirect"}] = {'x'};
  PB::Writer w3; w3.WriteVarint(1, 1); w3.WriteString(4, "cn.cloudredirect");
  auto r3 = CloudIntercept::HandleCommitFileUpload(kApp, Fields(w3));
  CHECK0(GetVar(RespFields(r3), 1) == 0);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(std::find(F.httpDeleted.begin(), F.httpDeleted.end(), "cn.cloudredirect") != F.httpDeleted.end()); }
}

// Delete outside a batch removes the blob + manifest entry immediately;
// delete inside a batch is staged (manifest untouched until CompleteBatch)
// and recorded in the batch.
void TestDeleteFileLiveVsStaged() {
  Reset();
  F.deleteResult = true;
  auto r = CloudIntercept::HandleDeleteFile(kApp, StrReq({{2, "%GameInstall%old.sav"}}));
  CHECK0(r.body.Size() == 0);
  { std::lock_guard<std::mutex> lk(F.mu);
    CHECK0(std::find(F.manifestRemovals.begin(), F.manifestRemovals.end(), "old.sav") != F.manifestRemovals.end());
    CHECK0(F.httpDeleted.size() == 1 && F.httpDeleted[0] == "old.sav"); }

  Reset();
  CloudIntercept::HandleBeginBatch(kApp, {});
  auto r2 = CloudIntercept::HandleDeleteFile(kApp, StrReq({{2, "old.sav"}}));
  CHECK0(r2.body.Size() == 0);
  auto batch = CloudIntercept::BatchTracker_Get(kAcct, kApp, 0);
  CHECK0(batch.deletes.count("old.sav") == 1);
  { std::lock_guard<std::mutex> lk(F.mu);
    CHECK0(std::find(F.deletedStagedOk.begin(), F.deletedStagedOk.end(), "old.sav") != F.deletedStagedOk.end());
    CHECK0(F.manifestRemovals.empty()); }

  // Reserved name: complete no-op.
  Reset();
  auto r3 = CloudIntercept::HandleDeleteFile(kApp, StrReq({{2, "cn.cloudredirect"}}));
  CHECK0(r3.body.Size() == 0);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(F.httpDeleted.empty() && F.manifestRemovals.empty()); }
}

// Complete batch with a Steam-reported failure result: batch is cleared, the
// interruption is journaled, and nothing is promoted or published.
void TestCompleteBatchSteamFailureClearsWithoutPublish() {
  Reset();
  auto rb = CloudIntercept::HandleBeginBatch(kApp, {});
  const uint64_t batchId = GetVar(RespFields(rb), 1);
  auto r = CloudIntercept::HandleCompleteBatch(kApp, VarReq({{2, batchId}, {3, 2}}));
  CHECK0(r.body.Size() == 0);
  CHECK0(CloudIntercept::BatchTracker_ActiveId(kAcct, kApp) == 0);
  CHECK0(JournalCount("RecordUploadBatchInterrupted") == 1);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(F.promoteCalls == 0 && F.publishCalls == 0); }
}

// Unknown batch id: same safe-abort path.
void TestCompleteBatchUnknownIdAborts() {
  Reset();
  auto r = CloudIntercept::HandleCompleteBatch(kApp, VarReq({{2, 99999}, {3, 1}}));
  CHECK0(r.body.Size() == 0);
  CHECK0(JournalCount("RecordUploadBatchInterrupted") == 1);
}

// Happy path: promote staged blobs, advance local CN+manifest synchronously,
// and asynchronously publish the merged cloud state (upload applied, delete
// applied, CN = assigned CN).
void TestCompleteBatchPromotesAdvancesAndPublishes() {
  Reset();
  F.cloudActive = true;
  F.localCN[Key(kAcct,kApp)] = 10;
  SetFetchServe(CloudStorage::StateFetchStatus::Ok, 10, {});
  auto rb = CloudIntercept::HandleBeginBatch(kApp, {});
  const uint64_t batchId = GetVar(RespFields(rb), 1);
  const uint64_t assignedCN = GetVar(RespFields(rb), 4);
  CHECK0(assignedCN == 11);

  // One upload via the real begin/commit path, one staged delete.
  PB::Writer w; w.WriteVarint(2, 2); w.WriteVarint(3, 2); w.WriteString(6, "new.sav");
  CloudIntercept::HandleBeginFileUpload(kApp, Fields(w));
  F.httpBlobs[{Key(kAcct,kApp), "new.sav"}] = {'o','k'};
  PB::Writer wc; wc.WriteVarint(1, 1); wc.WriteString(4, "new.sav");
  CloudIntercept::HandleCommitFileUpload(kApp, Fields(wc));
  CloudIntercept::HandleDeleteFile(kApp, StrReq({{2, "dead.sav"}}));

  // Cloud base for the async publish: has dead.sav, CN below assigned.
  SetFetchState(CloudStorage::StateFetchStatus::Ok, 10,
                {{"dead.sav", CloudFE(8, 5, 500)}, {"keep.sav", CloudFE(9, 6, 600)}});
  F.localManifest[Key(kAcct,kApp)] = {{"dead.sav", ManE(8, 5, 500)}, {"keep.sav", ManE(9, 6, 600)}};

  auto r = CloudIntercept::HandleCompleteBatch(kApp, VarReq({{2, batchId}, {3, 1}}));
  CHECK0(r.body.Size() == 0);
  CHECK0(CloudIntercept::BatchTracker_ActiveId(kAcct, kApp) == 0);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(F.promoteCalls == 1); }
  CHECK0(F.localCN[Key(kAcct,kApp)] == assignedCN);
  CHECK(WaitFor([] { std::lock_guard<std::mutex> lk(F.mu); return F.publishCalls >= 1; }), "async publish never happened");
  CHECK0(PublishedCN() == assignedCN);
  CHECK0(PublishedHas("new.sav"));
  CHECK0(PublishedHas("keep.sav"));
  CHECK0(PublishedLacks("dead.sav"));
  CHECK0(JournalCount("RecordUploadBatchEnd") >= 1);
}

// If staged promotion fails, the local CN must NOT advance (Steam re-uploads
// next sync) and nothing is published.
void TestCompleteBatchPromoteFailureKeepsCN() {
  Reset();
  F.cloudActive = true;
  F.localCN[Key(kAcct,kApp)] = 10;
  SetFetchServe(CloudStorage::StateFetchStatus::Ok, 10, {});
  auto rb = CloudIntercept::HandleBeginBatch(kApp, {});
  const uint64_t batchId = GetVar(RespFields(rb), 1);
  F.promoteResult = false;

  CloudIntercept::HandleCompleteBatch(kApp, VarReq({{2, batchId}, {3, 1}}));
  CHECK0(F.localCN[Key(kAcct,kApp)] == 10);
  CHECK0(CloudIntercept::BatchTracker_ActiveId(kAcct, kApp) == 0);
  CHECK0(JournalCount("RecordUploadBatchInterrupted") == 1);
  { std::lock_guard<std::mutex> lk(F.mu); CHECK0(F.publishCalls == 0); }
}

} // namespace

// ---------------------------------------------------------------------------
// Fakes (leaf dependencies of rpc_handlers.cpp).
// ---------------------------------------------------------------------------
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}
namespace Log { void Write(const char*, ...) {} }

namespace CloudIntercept {
std::string GetSteamPath() { return F.steamPath; }
uint32_t GetAccountId() { return F.account; }
} // namespace CloudIntercept

namespace CloudStorage {
bool CloudAppState::hasActiveSession() const { return session.clientId != 0 && !session.operation.empty(); }
InflightSyncScope::InflightSyncScope() { entered = F.inflightEntered; }
InflightSyncScope::~InflightSyncScope() = default;

bool IsCloudActive() { return F.cloudActive; }
bool IsShuttingDown() { return F.shuttingDown; }
std::shared_ptr<std::mutex> AcquireAppSyncMutex(uint32_t, uint32_t) { return std::shared_ptr<std::mutex>(&g_syncMutex, [](std::mutex*) {}); }
void WaitForPendingPublish(uint32_t, uint32_t) { ++F.waitPublishCalls; }
void SetPendingPublish(uint32_t, uint32_t, std::shared_future<void>) {}
void NoteOwnClientId(uint64_t id) { std::lock_guard<std::mutex> lk(F.mu); F.notedClients.push_back(id); }

StateFetchResult FetchCloudState(uint32_t a, uint32_t app) { auto it = F.fetchState.find(Key(a,app)); return it != F.fetchState.end() ? it->second : FetchRes(StateFetchStatus::FetchFailed); }
StateFetchResult FetchCloudStateForServe(uint32_t a, uint32_t app) { auto it = F.fetchServe.find(Key(a,app)); return it != F.fetchServe.end() ? it->second : FetchRes(StateFetchStatus::FetchFailed); }
StateFetchResult FetchCloudStateServeImmediate(uint32_t a, uint32_t app) { auto it = F.fetchServeImm.find(Key(a,app)); return it != F.fetchServeImm.end() ? it->second : FetchRes(StateFetchStatus::FetchFailed); }
uint64_t FetchCloudCN(uint32_t a, uint32_t app) { auto it = F.fetchCN.find(Key(a,app)); return it != F.fetchCN.end() ? it->second : 0; }
bool PublishCloudState(uint32_t, uint32_t, const CloudAppState& st, bool) {
  std::lock_guard<std::mutex> lk(F.mu); ++F.publishCalls; if (F.publishResult) F.published.emplace_back(0, st); return F.publishResult;
}
ManifestDelta ComputeManifestDelta(uint32_t a, uint32_t app, uint64_t, uint64_t serverCN, const Manifest&) {
  auto it = F.manifestDelta.find(Key(a,app));
  if (it != F.manifestDelta.end()) return it->second;
  ManifestDelta d; d.serverCN = serverCN; return d;
}
Manifest LoadLocalManifest(uint32_t a, uint32_t app) { auto it = F.localManifest.find(Key(a,app)); return it != F.localManifest.end() ? it->second : Manifest{}; }
bool SaveManifestLocal(uint32_t a, uint32_t app, const Manifest& m) { std::lock_guard<std::mutex> lk(F.mu); F.manifestLocalSaves[Key(a,app)] = m; if (F.localManifest.count(Key(a,app))) F.localManifest[Key(a,app)] = m; return true; }
void SaveManifestSnapshot(uint32_t, uint32_t, uint64_t cn) { std::lock_guard<std::mutex> lk(F.mu); F.manifestSnapshots.push_back(cn); }
bool UpdateManifestEntry(uint32_t, uint32_t, const std::string& f, const std::vector<uint8_t>& sha, uint64_t ts, uint64_t sz) {
  std::lock_guard<std::mutex> lk(F.mu); F.manifestUpdates.push_back(f);
  (void)sha; (void)ts; (void)sz; return true;
}
bool RemoveManifestEntry(uint32_t, uint32_t, const std::string& f) { std::lock_guard<std::mutex> lk(F.mu); F.manifestRemovals.push_back(f); return true; }
bool StoreBlob(uint32_t, uint32_t, const std::string&, const uint8_t*, size_t) { return F.storeStagedResult; }
bool StoreBlobStaged(uint32_t, uint32_t, uint64_t, const std::string& f, const uint8_t*, size_t) {
  std::lock_guard<std::mutex> lk(F.mu); F.storedStaged.push_back(f); return F.storeStagedResult;
}
bool DeleteBlob(uint32_t, uint32_t, const std::string&) { return F.deleteResult; }
bool DeleteBlobStaged(uint32_t, uint32_t, const std::string& f) {
  std::lock_guard<std::mutex> lk(F.mu); if (F.deleteStagedResult) F.deletedStagedOk.push_back(f); return F.deleteStagedResult;
}
bool PromoteStagedBatchForCommit(uint32_t, uint32_t, uint64_t, const std::vector<std::string>& up, const std::vector<std::string>& del) {
  std::lock_guard<std::mutex> lk(F.mu); ++F.promoteCalls; F.promoteUploads = up; F.promoteDeletes = del; return F.promoteResult;
}
std::vector<uint8_t> RetrieveBlob(uint32_t, uint32_t, const std::string&, bool* found, const std::string&, bool) {
  ++F.retrieveCalls; if (found) *found = false; return {};
}
int GarbageCollectBlobs(uint32_t, uint32_t) { std::lock_guard<std::mutex> lk(F.mu); ++F.gcCalls; return 0; }
std::unordered_set<std::string> LoadRootTokens(uint32_t a, uint32_t app) { auto it = F.cloudRootTokens.find(Key(a,app)); return it != F.cloudRootTokens.end() ? it->second : std::unordered_set<std::string>{}; }
bool SaveRootTokens(uint32_t a, uint32_t app, const std::unordered_set<std::string>& t) { F.localRootTokens[Key(a,app)] = t; return true; }
std::unordered_map<std::string,std::string> LoadFileTokens(uint32_t a, uint32_t app) { auto it = F.cloudFileTokens.find(Key(a,app)); return it != F.cloudFileTokens.end() ? it->second : std::unordered_map<std::string,std::string>{}; }
bool SaveFileTokens(uint32_t a, uint32_t app, const std::unordered_map<std::string,std::string>& t) { F.localFileTokens[Key(a,app)] = t; return true; }
} // namespace CloudStorage

namespace LocalStorage {
uint64_t GetChangeNumber(uint32_t a, uint32_t app) { auto it = F.localCN.find(Key(a,app)); return it != F.localCN.end() ? it->second : 0; }
void SetChangeNumber(uint32_t a, uint32_t app, uint64_t cn) { F.localCN[Key(a,app)] = cn; }
std::vector<FileEntry> GetFileList(uint32_t a, uint32_t app) { auto it = F.localFiles.find(Key(a,app)); return it != F.localFiles.end() ? it->second : std::vector<FileEntry>{}; }
std::optional<FileEntry> GetFileEntry(uint32_t a, uint32_t app, const std::string& f) {
  auto it = F.localFiles.find(Key(a,app)); if (it == F.localFiles.end()) return std::nullopt;
  for (auto& e : it->second) if (e.filename == f) return e;
  auto m = F.localManifest.find(Key(a,app));
  if (m != F.localManifest.end()) { auto mi = m->second.find(f); if (mi != m->second.end()) { FileEntry e; e.filename = f; e.sha = mi->second.sha; e.timestamp = mi->second.timestamp; e.rawSize = mi->second.size; return e; } }
  return std::nullopt;
}
} // namespace LocalStorage

namespace LocalMetadataStore {
std::unordered_set<std::string> LoadRootTokens(uint32_t a, uint32_t app) { auto it = F.localRootTokens.find(Key(a,app)); return it != F.localRootTokens.end() ? it->second : std::unordered_set<std::string>{}; }
std::unordered_map<std::string,std::string> LoadFileTokens(uint32_t a, uint32_t app, const std::unordered_set<std::string>&) { auto it = F.localFileTokens.find(Key(a,app)); return it != F.localFileTokens.end() ? it->second : std::unordered_map<std::string,std::string>{}; }
} // namespace LocalMetadataStore

namespace HttpServer {
uint16_t GetPort() { return kPort; }
bool HasBlob(uint32_t a, uint32_t app, const std::string& f) { return F.httpBlobs.count({Key(a,app), f}) > 0; }
std::vector<uint8_t> ReadBlob(uint32_t a, uint32_t app, const std::string& f) { auto it = F.httpBlobs.find({Key(a,app), f}); return it != F.httpBlobs.end() ? it->second : std::vector<uint8_t>{}; }
uint64_t GetBlobSize(uint32_t a, uint32_t app, const std::string& f) { auto it = F.httpBlobs.find({Key(a,app), f}); return it != F.httpBlobs.end() ? it->second.size() : 0; }
bool DeleteBlob(uint32_t a, uint32_t app, const std::string& f) {
  std::lock_guard<std::mutex> lk(F.mu); F.httpDeleted.push_back(f); return F.httpBlobs.erase({Key(a,app), f}) > 0;
}
} // namespace HttpServer

namespace SteamKvInjector {
bool IsReady() { return F.kvReady; }
bool ReadAppQuota(uint32_t, uint64_t& bytes, uint32_t& files) { if (!F.kvHasQuota) return false; bytes = F.kvQuotaBytes; files = F.kvMaxFiles; return true; }
bool InjectAppQuota(uint32_t app, uint64_t bytes, uint32_t files) { std::lock_guard<std::mutex> lk(F.mu); ++F.kvInjectQuotaCalls; F.kvInjected.emplace_back(app, std::make_pair(bytes, files)); return true; }
bool EnsureMaxNumFilesFloor(uint32_t, uint32_t, uint64_t) { return true; }
bool InjectSaveFiles(uint32_t, const std::vector<SaveFileRule>&) { std::lock_guard<std::mutex> lk(F.mu); ++F.kvSaveFilesCalls; return true; }
} // namespace SteamKvInjector

namespace AutoCloudScan {
ScanResult GetFileList(const std::string&, uint32_t, uint32_t) { return F.scanResult; }
std::vector<AutoCloudUtil::AutoCloudRuleNative> GetRules(const std::string&, uint32_t, uint32_t) { return F.rules; }
std::vector<AutoCloudUtil::AutoCloudRootOverrideNative> GetRootOverrides(const std::string&, uint32_t) { return F.overrides; }
std::unordered_map<std::string,std::string> GetRootTokenDirectories(const std::string&, uint32_t, uint32_t) { return F.tokenDirs; }
} // namespace AutoCloudScan

namespace PendingOpsJournal {
void RecordUploadBatchStart(uint32_t, uint32_t) { NoteJournal("RecordUploadBatchStart"); }
void RecordUploadBatchInterrupted(uint32_t, uint32_t) { NoteJournal("RecordUploadBatchInterrupted"); }
void RecordUploadBatchEnd(uint32_t, uint32_t) { NoteJournal("RecordUploadBatchEnd"); }
void RecordSuspendState(uint32_t, uint32_t, const Entry& e, bool up) { std::lock_guard<std::mutex> lk(F.mu); F.lastSuspend = e; F.lastSuspendUploads = up; F.journalEvents.emplace_back("RecordSuspendState"); }
void RecordResumeState(uint32_t, uint32_t, uint64_t id) { std::lock_guard<std::mutex> lk(F.mu); F.lastResumeClient = id; F.journalEvents.emplace_back("RecordResumeState"); }
std::vector<Entry> RecordLaunchIntent(uint32_t, uint32_t, const Entry& e, bool) { std::lock_guard<std::mutex> lk(F.mu); F.lastLaunch = e; F.journalEvents.emplace_back("RecordLaunchIntent"); return F.launchPendingOps; }
void ClearUploadPending(uint32_t, uint32_t) { NoteJournal("ClearUploadPending"); }
} // namespace PendingOpsJournal

int main(int argc, char** argv) {
  std::setvbuf(stderr, nullptr, _IONBF, 0);
  const char* filter = argc > 1 ? argv[1] : nullptr;
  auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
  if (run("TestConflictResolutionState")) { TestConflictResolutionState(); }
  if (run("TestChangelistNoAccountIsSafeDelta")) { TestChangelistNoAccountIsSafeDelta(); }
  if (run("TestChangelistInconclusiveFetchServesLocalDelta")) { TestChangelistInconclusiveFetchServesLocalDelta(); }
  if (run("TestChangelistNewAppAuthoritativeEmpty")) { TestChangelistNewAppAuthoritativeEmpty(); }
  if (run("TestChangelistFullManifestThenMissingOnly")) { TestChangelistFullManifestThenMissingOnly(); }
  if (run("TestChangelistClientAheadRestoresMissingOnly")) { TestChangelistClientAheadRestoresMissingOnly(); }
  if (run("TestChangelistServesManifestDelta")) { TestChangelistServesManifestDelta(); }
  if (run("TestFileDownloadClampsOversize")) { TestFileDownloadClampsOversize(); }
  if (run("TestFileDownloadPrefersCloudSha")) { TestFileDownloadPrefersCloudSha(); }
  if (run("TestFileDownloadRejectsTokenOnlyName")) { TestFileDownloadRejectsTokenOnlyName(); }
  if (run("TestQuotaUsageCountsManifestAndPrefersKv")) { TestQuotaUsageCountsManifestAndPrefersKv(); }
  if (run("TestLaunchIntentForeignSessionConflicts")) { TestLaunchIntentForeignSessionConflicts(); }
  if (run("TestLaunchIntentAcquiresSessionAndEchoesPending")) { TestLaunchIntentAcquiresSessionAndEchoesPending(); }
  if (run("TestSuspendResumeRecordJournal")) { TestSuspendResumeRecordJournal(); }
  if (run("TestBeginBatchNoAccountFails")) { TestBeginBatchNoAccountFails(); }
  if (run("TestBeginBatchAssignsMaxPlusOneAndFailsOnUnverifiable")) { TestBeginBatchAssignsMaxPlusOneAndFailsOnUnverifiable(); }
  if (run("TestBeginFileUploadRequiresBatchAndBuildsLocalUrl")) { TestBeginFileUploadRequiresBatchAndBuildsLocalUrl(); }
  if (run("TestCommitFileUploadRecordsExactBytes")) { TestCommitFileUploadRecordsExactBytes(); }
  if (run("TestDeleteFileLiveVsStaged")) { TestDeleteFileLiveVsStaged(); }
  if (run("TestCompleteBatchSteamFailureClearsWithoutPublish")) { TestCompleteBatchSteamFailureClearsWithoutPublish(); }
  if (run("TestCompleteBatchUnknownIdAborts")) { TestCompleteBatchUnknownIdAborts(); }
  if (run("TestCompleteBatchPromotesAdvancesAndPublishes")) { TestCompleteBatchPromotesAdvancesAndPublishes(); }
  if (run("TestCompleteBatchPromoteFailureKeepsCN")) { TestCompleteBatchPromoteFailureKeepsCN(); }
  if (g_failures == 0) { std::printf("rpc_handlers_tests: all tests passed\n"); return 0; }
  std::printf("rpc_handlers_tests: %d failure(s)\n", g_failures);
  return 1;
}
