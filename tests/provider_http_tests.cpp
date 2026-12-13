// google_drive.cpp, s3_provider.cpp/r2_provider.cpp and cloud_provider_base.cpp
// against a fake HTTP transport (the CreateHttpTransport/CreateTokenStore
// factories are the test's own; the real curl/keyring implementations are not
// linked). Drive tests run against a small stateful fake of the Drive v3 API;
// S3 tests use scripted responses keyed by method/URL.
#include "cloud_provider_base.h"
#include "google_drive_provider.h"
#include "s3_provider.h"
#include "r2_provider.h"
#include "http_util.h"
#include "json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace Log {
void Write(const char*, ...) {}
}
extern "C" void CR_SetCrashContext(const char*, const char*, unsigned int) {}

namespace {

using HttpUtil::HttpResp;

struct RecordedRequest {
    std::string method;
    std::string host;     // Request(): host; RequestUrl(): empty
    std::string path;     // Request(): path; RequestUrl(): full URL
    std::string body;
    std::vector<std::string> headers;

    std::string Url() const {
        if (!host.empty()) return "https://" + host + path;
        return path;
    }
    bool HeaderStartsWith(const char* prefix) const {
        for (const auto& h : headers)
            if (h.compare(0, std::strlen(prefix), prefix) == 0) return true;
        return false;
    }
    std::string HeaderValue(const char* prefix) const {
        for (const auto& h : headers)
            if (h.compare(0, std::strlen(prefix), prefix) == 0) return h;
        return {};
    }
};

struct TransportState {
    std::mutex mu;
    std::vector<RecordedRequest> requests;
    std::function<HttpResp(const RecordedRequest&)> handler;

    HttpResp Dispatch(const RecordedRequest& req) {
        std::lock_guard<std::mutex> lk(mu);
        requests.push_back(req);
        if (handler) return handler(req);
        return HttpResp{404, {}, "", {}};
    }
    void Reset() {
        std::lock_guard<std::mutex> lk(mu);
        requests.clear();
        handler = nullptr;
    }
    int Count(const std::function<bool(const RecordedRequest&)>& pred) {
        std::lock_guard<std::mutex> lk(mu);
        int n = 0;
        for (const auto& r : requests) if (pred(r)) ++n;
        return n;
    }
    std::vector<RecordedRequest> All() {
        std::lock_guard<std::mutex> lk(mu);
        return requests;
    }
};

TransportState g_transport;

class FakeTransport : public IHttpTransport {
public:
    bool Init() override { return true; }
    void Shutdown() override {}
    bool IsReady() const override { return true; }
    HttpResp Request(const char* method, const char* host, const std::string& path,
                     const std::string& body,
                     const std::vector<std::string>& headers) override {
        return g_transport.Dispatch(RecordedRequest{method, host, path, body, headers});
    }
    HttpResp RequestUrl(const char* method, const std::string& fullUrl,
                        const std::string& body,
                        const std::vector<std::string>& headers) override {
        return g_transport.Dispatch(RecordedRequest{method, {}, fullUrl, body, headers});
    }
    HttpResp AuthenticatedGetWithRedirect(const std::string& host, const std::string& path,
                                          const std::string&) override {
        return g_transport.Dispatch(RecordedRequest{"GET", host, path, {}, {}});
    }
};

struct TokenStoreState {
    std::mutex mu;
    std::unordered_map<std::string, std::string> files;
};

TokenStoreState g_tokens;

class FakeTokenStore : public ITokenStore {
public:
    std::string Read(const std::string& path) override {
        std::lock_guard<std::mutex> lk(g_tokens.mu);
        auto it = g_tokens.files.find(path);
        return it == g_tokens.files.end() ? std::string{} : it->second;
    }
    bool Write(const std::string& path, const std::string& json) override {
        std::lock_guard<std::mutex> lk(g_tokens.mu);
        g_tokens.files[path] = json;
        return true;
    }
    bool IsEncryptionAvailable() const override { return false; }
};

void PlantTokens(const std::string& path, const std::string& json) {
    std::lock_guard<std::mutex> lk(g_tokens.mu);
    g_tokens.files[path] = json;
}
std::string StoredTokens(const std::string& path) {
    std::lock_guard<std::mutex> lk(g_tokens.mu);
    auto it = g_tokens.files.find(path);
    return it == g_tokens.files.end() ? std::string{} : it->second;
}
void ResetStores() {
    g_transport.Reset();
    std::lock_guard<std::mutex> lk(g_tokens.mu);
    g_tokens.files.clear();
}

std::string QueryParam(const std::string& url, const char* key) {
    std::string needle = std::string(key) + "=";
    size_t p = url.find("?" + needle);
    if (p == std::string::npos) p = url.find("&" + needle);
    if (p == std::string::npos) return {};
    size_t start = p + needle.size() + 1;
    size_t end = url.find('&', start);
    return HttpUtil::UrlDecode(url.substr(start, end - start));
}

// ---------------------------------------------------------------------------
// Minimal stateful fake of the Google Drive v3 API (only the subset the
// provider uses: files.list q= queries, files.get, create, patch move/rename,
// delete, multipart + resumable upload).
// ---------------------------------------------------------------------------
struct FakeDrive {
    struct Node {
        std::string id;
        std::string name;
        std::string parentId; // "root" or folder id
        bool isFolder = false;
        std::string content;
        int64_t modifiedTime = 0;
        int64_t createdSeq = 0;
    };
    std::unordered_map<std::string, Node> nodes;
    std::unordered_map<std::string, std::string> sessions; // url -> node id
    int64_t nextId = 1;
    int64_t nextSeq = 1;
    int pageCap = 0;                    // 0 = single page
    int failTokenTimes = 0;             // token endpoint failures to inject
    std::string failUploadForName;      // uploads for this file name fail (500)
    bool rotateRefresh = false;         // token endpoint returns a new refresh_token
    int rateLimitListTimes = 0;         // first N files.list calls get 429

    std::string NewId() { return "id" + std::to_string(nextId++); }

    Node* FindChild(const std::string& parentId, const std::string& name, bool folder) {
        for (auto& [id, n] : nodes)
            if (n.parentId == parentId && n.name == name && n.isFolder == folder) return &n;
        return nullptr;
    }

    // Directly plant a file (creating folder chain by names) for fixtures.
    std::string PlantFile(const std::vector<std::string>& folderPath, const std::string& name,
                          const std::string& content, int64_t modifiedTime) {
        std::string parent = "root";
        for (const auto& seg : folderPath) {
            Node* f = FindChild(parent, seg, true);
            if (!f) {
                Node nf;
                nf.id = NewId(); nf.name = seg; nf.parentId = parent; nf.isFolder = true;
                nf.createdSeq = nextSeq++;
                std::string id = nf.id;
                nodes[id] = std::move(nf);
                parent = id;
            } else {
                parent = f->id;
            }
        }
        Node nf;
        nf.id = NewId(); nf.name = name; nf.parentId = parent; nf.isFolder = false;
        nf.content = content; nf.modifiedTime = modifiedTime; nf.createdSeq = nextSeq++;
        std::string id = nf.id;
        nodes[id] = std::move(nf);
        return id;
    }

    bool HasFile(const std::vector<std::string>& folderPath, const std::string& name) {
        std::string parent = "root";
        for (const auto& seg : folderPath) {
            Node* f = FindChild(parent, seg, true);
            if (!f) return false;
            parent = f->id;
        }
        return FindChild(parent, name, false) != nullptr;
    }

    void EraseSubtree(const std::string& id) {
        std::vector<std::string> stack{id};
        while (!stack.empty()) {
            std::string cur = stack.back(); stack.pop_back();
            for (const auto& [nid, n] : nodes)
                if (n.parentId == cur) stack.push_back(nid);
            nodes.erase(cur);
        }
    }

    static Json::Value NodeJson(const Node& n) {
        auto o = Json::Object();
        o.objVal["id"] = Json::String(n.id);
        o.objVal["name"] = Json::String(n.name);
        o.objVal["mimeType"] = Json::String(n.isFolder ? "application/vnd.google-apps.folder"
                                                       : "application/octet-stream");
        o.objVal["modifiedTime"] = Json::String(HttpUtil::UnixToIso8601(n.modifiedTime));
        o.objVal["createdTime"] = Json::String(HttpUtil::UnixToIso8601(1700000000 + n.createdSeq));
        if (!n.isFolder) o.objVal["size"] = Json::String(std::to_string(n.content.size()));
        auto parents = Json::Array();
        parents.arrVal.push_back(Json::String(n.parentId));
        o.objVal["parents"] = std::move(parents);
        return o;
    }

    // Extract the token between quotes starting at pos (pos points at '\''), honoring \' escapes.
    static std::string QuotedAt(const std::string& s, size_t pos) {
        if (pos >= s.size() || s[pos] != '\'') return {};
        std::string out;
        for (size_t i = pos + 1; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) { out.push_back(s[++i]); continue; }
            if (s[i] == '\'') return out;
            out.push_back(s[i]);
        }
        return out;
    }

    HttpResp HandleList(const std::string& url) {
        std::string q = QueryParam(url, "q");
        // parent filter (absent = any parent, e.g. SearchByName)
        bool hasParentFilter = q.find("' in parents") != std::string::npos;
        std::string parent;
        if (hasParentFilter) {
            size_t pp = q.rfind("' in parents");
            size_t open = q.rfind('\'', pp - 1);
            if (open != std::string::npos) parent = QuotedAt(q, open);
            if (parent.empty()) parent = "root";
        }
        // name filter
        std::string name;
        size_t np = q.find("name=");
        if (np != std::string::npos) name = QuotedAt(q, q.find('\'', np));
        bool foldersOnly = q.find("mimeType='application/vnd.google-apps.folder'") != std::string::npos;
        bool filesOnly = q.find("mimeType!='application/vnd.google-apps.folder'") != std::string::npos;

        std::vector<Node*> hits;
        for (auto& [id, n] : nodes) {
            if (hasParentFilter && n.parentId != parent) continue;
            if (!name.empty() && n.name != name) continue;
            if (foldersOnly && !n.isFolder) continue;
            if (filesOnly && n.isFolder) continue;
            hits.push_back(&n);
        }
        if (QueryParam(url, "orderBy") == "modifiedTime desc") {
            std::sort(hits.begin(), hits.end(),
                      [](Node* a, Node* b) { return a->modifiedTime > b->modifiedTime; });
        } else {
            std::sort(hits.begin(), hits.end(),
                      [](Node* a, Node* b) { return a->createdSeq < b->createdSeq; });
        }

        size_t pageSize = hits.size();
        size_t offset = 0;
        std::string pageToken = QueryParam(url, "pageToken");
        if (!pageToken.empty()) offset = (size_t)std::strtoull(pageToken.c_str(), nullptr, 10);
        if (pageCap > 0) pageSize = std::min<size_t>((size_t)pageCap, hits.size());

        auto files = Json::Array();
        for (size_t i = offset; i < hits.size() && i < offset + pageSize; ++i)
            files.arrVal.push_back(NodeJson(*hits[i]));
        auto root = Json::Object();
        root.objVal["files"] = std::move(files);
        if (offset + pageSize < hits.size())
            root.objVal["nextPageToken"] = Json::String(std::to_string(offset + pageSize));
        return HttpResp{200, Json::Stringify(root), "", {}};
    }

    HttpResp Handle(const RecordedRequest& req) {
        const std::string& url = req.path;
        if (req.host == "oauth2.googleapis.com") {
            if (failTokenTimes > 0) {
                --failTokenTimes;
                return HttpResp{400, "{\"error\":\"invalid_grant\"}", "", {}};
            }
            auto o = Json::Object();
            o.objVal["access_token"] = Json::String("ya29.fake");
            o.objVal["expires_in"] = Json::Number(3600);
            if (rotateRefresh) o.objVal["refresh_token"] = Json::String("rt-2");
            return HttpResp{200, Json::Stringify(o), "", {}};
        }

        if (req.method == "PUT" && url.rfind("https://upload.fake/session/", 0) == 0) {
            auto it = sessions.find(url);
            if (it == sessions.end()) return HttpResp{404, "{}", "", {}};
            Node& n = nodes[it->second];
            n.content = req.body;
            auto o = Json::Object();
            o.objVal["id"] = Json::String(n.id);
            return HttpResp{200, Json::Stringify(o), "", {}};
        }

        // list
        if (req.method == "GET" && url.rfind("/drive/v3/files?", 0) == 0) {
            if (rateLimitListTimes > 0) {
                --rateLimitListTimes;
                return HttpResp{429, "{\"error\":{\"errors\":[{\"reason\":\"rateLimitExceeded\"}]}}", "", {}};
            }
            return HandleList(url);
        }
        // create folder/file metadata
        if (req.method == "POST" && url.rfind("/drive/v3/files?", 0) == 0) {
            auto j = Json::Parse(req.body);
            Node n;
            n.id = NewId();
            n.name = j["name"].str();
            n.isFolder = j["mimeType"].str() == "application/vnd.google-apps.folder";
            auto& parents = j["parents"];
            n.parentId = parents.size() > 0 ? parents[(size_t)0].str() : "root";
            n.createdSeq = nextSeq++;
            n.modifiedTime = (int64_t)time(nullptr);
            std::string id = n.id;
            nodes[id] = std::move(n);
            auto o = Json::Object();
            o.objVal["id"] = Json::String(id);
            return HttpResp{200, Json::Stringify(o), "", {}};
        }
        // upload endpoints
        if (url.rfind("/upload/drive/v3/files", 0) == 0) {
            bool resumable = url.find("uploadType=resumable") != std::string::npos;
            bool isUpdate = req.method == "PATCH";
            std::string existingId;
            if (isUpdate) {
                size_t s = url.find("/upload/drive/v3/files/");
                size_t qm = url.find('?', s);
                existingId = url.substr(s + std::strlen("/upload/drive/v3/files/"),
                                        qm - s - std::strlen("/upload/drive/v3/files/"));
            }
            if (resumable) {
                auto j = Json::Parse(req.body);
                std::string name = isUpdate ? std::string{} : j["name"].str();
                std::string nodeId;
                if (isUpdate) {
                    auto it = nodes.find(existingId);
                    if (it == nodes.end()) return HttpResp{404, "{}", "", {}};
                    nodeId = existingId;
                } else {
                    if (!failUploadForName.empty() && name == failUploadForName)
                        return HttpResp{500, "{}", "", {}};
                    Node n;
                    n.id = NewId();
                    n.name = name;
                    n.isFolder = false;
                    auto& parents = j["parents"];
                    n.parentId = parents.size() > 0 ? parents[(size_t)0].str() : "root";
                    n.createdSeq = nextSeq++;
                    n.modifiedTime = (int64_t)time(nullptr);
                    nodeId = n.id;
                    nodes[nodeId] = std::move(n);
                }
                std::string sessionUrl = "https://upload.fake/session/" + nodeId;
                sessions[sessionUrl] = nodeId;
                return HttpResp{200, "{}", sessionUrl, {}};
            }
            // multipart: split parts; first JSON part is metadata, the rest is media.
            std::string metaJson, media;
            std::string ct = req.HeaderValue("Content-Type:");
            size_t bp = ct.find("boundary=");
            if (bp != std::string::npos) {
                std::string boundary = "--" + ct.substr(bp + 9);
                size_t pos = 0;
                while (true) {
                    size_t b = req.body.find(boundary, pos);
                    if (b == std::string::npos) break;
                    size_t hdrEnd = req.body.find("\r\n\r\n", b);
                    if (hdrEnd == std::string::npos) break;
                    size_t dataStart = hdrEnd + 4;
                    size_t nextB = req.body.find(boundary, dataStart);
                    if (nextB == std::string::npos) break;
                    std::string part = req.body.substr(dataStart, nextB - dataStart - 2);
                    std::string partHdr = req.body.substr(b, hdrEnd - b);
                    if (partHdr.find("application/json") != std::string::npos) metaJson = part;
                    else if (!part.empty()) media = part;
                    pos = nextB;
                }
            }
            auto j = Json::Parse(metaJson);
            std::string name = j["name"].str();
            if (!failUploadForName.empty() && name == failUploadForName)
                return HttpResp{500, "{}", "", {}};
            std::string nodeId;
            if (isUpdate) {
                auto it = nodes.find(existingId);
                if (it == nodes.end()) return HttpResp{404, "{}", "", {}};
                it->second.content = media;
                nodeId = existingId;
            } else {
                Node n;
                n.id = NewId();
                n.name = name;
                n.isFolder = false;
                n.content = media;
                auto& parents = j["parents"];
                n.parentId = parents.size() > 0 ? parents[(size_t)0].str() : "root";
                n.createdSeq = nextSeq++;
                auto mt = j["modifiedTime"].str();
                n.modifiedTime = mt.empty() ? (int64_t)time(nullptr) : HttpUtil::Iso8601ToUnix(mt);
                nodeId = n.id;
                nodes[nodeId] = std::move(n);
            }
            auto o = Json::Object();
            o.objVal["id"] = Json::String(nodeId);
            return HttpResp{200, Json::Stringify(o), "", {}};
        }
        // single-file endpoints
        if (url.rfind("/drive/v3/files/", 0) == 0) {
            size_t s = std::strlen("/drive/v3/files/");
            size_t qm = url.find('?', s);
            std::string id = url.substr(s, (qm == std::string::npos ? url.size() : qm) - s);
            auto it = nodes.find(id);
            if (req.method == "DELETE") {
                if (it == nodes.end()) return HttpResp{404, "{}", "", {}};
                EraseSubtree(id);
                return HttpResp{204, "", "", {}};
            }
            if (it == nodes.end()) return HttpResp{404, "{}", "", {}};
            if (req.method == "GET") {
                if (url.find("alt=media") != std::string::npos)
                    return HttpResp{200, it->second.content, "", {}};
                return HttpResp{200, Json::Stringify(NodeJson(it->second)), "", {}};
            }
            if (req.method == "PATCH") {
                if (url.find("addParents=") != std::string::npos) {
                    it->second.parentId = QueryParam(url, "addParents");
                } else {
                    auto nm = Json::Parse(req.body)["name"].str();
                    if (!nm.empty()) it->second.name = nm;
                }
                auto o = Json::Object();
                o.objVal["id"] = Json::String(id);
                return HttpResp{200, Json::Stringify(o), "", {}};
            }
        }
        return HttpResp{404, "{}", "", {}};
    }
};

std::string TokenJson(const std::string& access, const std::string& refresh, int64_t expiresAt) {
    auto o = Json::Object();
    o.objVal["access_token"] = Json::String(access);
    o.objVal["refresh_token"] = Json::String(refresh);
    o.objVal["expires_at"] = Json::Number((double)expiresAt);
    return Json::Stringify(o);
}

std::string g_tmp;

std::unique_ptr<GoogleDriveProvider> InitGDriveProvider(
        FakeDrive& drive, const std::string& tokenPath, int64_t expiresAt,
        std::vector<std::string>* authFailures = nullptr) {
    ResetStores();
    g_transport.handler = [&drive](const RecordedRequest& r) { return drive.Handle(r); };
    PlantTokens(tokenPath, TokenJson("ya29.old", "rt-1", expiresAt));
    auto prov = std::make_unique<GoogleDriveProvider>();
    if (authFailures)
        prov->SetAuthFailureCallback([authFailures](const std::string& n) { authFailures->push_back(n); });
    CHECK0(prov->Init(tokenPath));
    return prov;
}

void InitS3(const std::string& configJson, const std::string& path = "/fake/s3.json") {
    ResetStores();
    PlantTokens(path, configJson);
}

std::string S3Config(const std::string& extra = "") {
    return "{\"access_key_id\":\"AKIDEXAMPLE\",\"secret_access_key\":\"secret\","
           "\"bucket\":\"mybucket\",\"endpoint\":\"https://s3.example.com\"" + extra + "}";
}

// ---------------------------------------------------------------------------
// CloudProviderBase::ParsePath (pure)
// ---------------------------------------------------------------------------
void TestParsePath() {
    uint32_t acct = 0, app = 0;
    std::string rel;
    CHECK0(CloudProviderBase::ParsePath("4242/777/a/b.sav", acct, app, rel));
    CHECK0(acct == 4242 && app == 777 && rel == "a/b.sav");
    CHECK0(CloudProviderBase::ParsePath("4242", acct, app, rel));
    CHECK0(app == CloudProviderBase::kNoAppId && rel.empty());
    CHECK0(CloudProviderBase::ParsePath("4242/", acct, app, rel));
    CHECK0(app == CloudProviderBase::kNoAppId);
    CHECK0(!CloudProviderBase::ParsePath("x/7/f", acct, app, rel));
    CHECK0(!CloudProviderBase::ParsePath("4242/x/f", acct, app, rel));
    CHECK0(!CloudProviderBase::ParsePath("4242/4294967295/f", acct, app, rel)); // sentinel
    CHECK0(!CloudProviderBase::ParsePath("", acct, app, rel));
}

// ---------------------------------------------------------------------------
// Google Drive: token lifecycle
// ---------------------------------------------------------------------------
void TestGDriveTokenRefreshOnExpiry() {
    FakeDrive drive;
    const std::string tokPath = "/fake/gdrive_tokens.json";
    auto prov = InitGDriveProvider(drive, tokPath, (int64_t)time(nullptr) - 100);

    CHECK0(prov->IsAuthenticated());
    CHECK0(prov->CheckExists("4242/777/blobs/a.sav") == ICloudProvider::ExistsStatus::Missing);

    // Exactly one refresh, then the new bearer token is used everywhere.
    CHECK0(g_transport.Count([](const RecordedRequest& r) {
        return r.host == "oauth2.googleapis.com" && r.method == "POST";
    }) == 1);
    bool sawNewBearer = false;
    for (const auto& r : g_transport.All())
        if (r.HeaderValue("Authorization:") == "Authorization: Bearer ya29.fake") sawNewBearer = true;
    CHECK0(sawNewBearer);
    // Refreshed tokens were persisted through the token store.
    auto stored = Json::Parse(StoredTokens(tokPath));
    CHECK0(stored["access_token"].str() == "ya29.fake");
    CHECK0(stored["refresh_token"].str() == "rt-1"); // unchanged without rotation
}

void TestGDriveTokenRotationPersisted() {
    FakeDrive drive;
    drive.rotateRefresh = true;
    const std::string tokPath = "/fake/gdrive_tokens.json";
    auto prov = InitGDriveProvider(drive, tokPath, (int64_t)time(nullptr) - 100);
    CHECK0(prov->CheckExists("4242/777/x.sav") == ICloudProvider::ExistsStatus::Missing);
    CHECK0(Json::Parse(StoredTokens(tokPath))["refresh_token"].str() == "rt-2");
}

void TestGDriveValidTokenSkipsRefresh() {
    FakeDrive drive;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    CHECK0(prov->CheckExists("4242/777/x.sav") == ICloudProvider::ExistsStatus::Missing);
    CHECK0(g_transport.Count([](const RecordedRequest& r) {
        return r.host == "oauth2.googleapis.com";
    }) == 0);
    bool sawOldBearer = false;
    for (const auto& r : g_transport.All())
        if (r.HeaderValue("Authorization:") == "Authorization: Bearer ya29.old") sawOldBearer = true;
    CHECK0(sawOldBearer);
}

void TestGDriveRefreshFailureBackoff() {
    FakeDrive drive;
    drive.failTokenTimes = 100;
    std::vector<std::string> failures;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) - 100, &failures);

    CHECK0(prov->CheckExists("4242/777/x.sav") == ICloudProvider::ExistsStatus::Error);
    CHECK0(failures.size() == 1 && failures[0] == "Google Drive");
    // Within the 30s backoff window a second call must not re-hit the endpoint.
    CHECK0(prov->CheckExists("4242/777/y.sav") == ICloudProvider::ExistsStatus::Error);
    CHECK0(g_transport.Count([](const RecordedRequest& r) {
        return r.host == "oauth2.googleapis.com";
    }) == 1);
    CHECK0(failures.size() == 1);
}

void TestGDriveBadPathsNoHttp() {
    FakeDrive drive;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    const uint8_t byte = 0;
    CHECK0(!prov->Upload("nonsense", &byte, 1));
    CHECK0(!prov->Upload("4242/777/", &byte, 1));
    std::vector<uint8_t> out;
    CHECK0(!prov->Download("4242/4294967295/f.sav", out));
    CHECK0(prov->CheckExists("x") == ICloudProvider::ExistsStatus::Error);
    CHECK0(!prov->Remove(""));
    CHECK0(g_transport.All().empty());
}

// ---------------------------------------------------------------------------
// Google Drive: CRUD against the fake API
// ---------------------------------------------------------------------------
void TestGDriveUploadDownloadRoundTrip() {
    FakeDrive drive;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    const std::string content = "hello-save-bytes";
    CHECK0(prov->Upload("4242/777/blobs/a.sav",
                         reinterpret_cast<const uint8_t*>(content.data()), content.size()));
    CHECK0(drive.HasFile({"CloudRedirect", "4242", "777", "blobs"}, "a.sav"));
    CHECK0(prov->CheckExists("4242/777/blobs/a.sav") == ICloudProvider::ExistsStatus::Exists);

    std::vector<uint8_t> out;
    CHECK0(prov->Download("4242/777/blobs/a.sav", out));
    CHECK0(std::string(out.begin(), out.end()) == content);

    // Overwrite via the update (PATCH multipart) path.
    const std::string content2 = "v2";
    CHECK0(prov->Upload("4242/777/blobs/a.sav",
                         reinterpret_cast<const uint8_t*>(content2.data()), content2.size()));
    CHECK0(prov->Download("4242/777/blobs/a.sav", out));
    CHECK0(std::string(out.begin(), out.end()) == content2);

    CHECK0(prov->Remove("4242/777/blobs/a.sav"));
    CHECK0(prov->CheckExists("4242/777/blobs/a.sav") == ICloudProvider::ExistsStatus::Missing);
    CHECK0(!prov->Download("4242/777/blobs/a.sav", out));
    // Removing again is a no-op success (nothing on Drive).
    CHECK0(prov->Remove("4242/777/blobs/a.sav"));
}

void TestGDriveNestedSubfolderAndList() {
    FakeDrive drive;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    const std::string c = "deep";
    CHECK0(prov->Upload("4242/777/blobs/sub/deep.sav",
                         reinterpret_cast<const uint8_t*>(c.data()), c.size()));
    std::vector<uint8_t> out;
    CHECK0(prov->Download("4242/777/blobs/sub/deep.sav", out));
    CHECK0(std::string(out.begin(), out.end()) == c);

    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    CHECK0(prov->ListChecked("4242/777/blobs/", files, &complete));
    CHECK0(complete);
    CHECK0(files.size() == 1);
    if (!files.empty()) {
        CHECK0(files[0].path == "4242/777/blobs/sub/deep.sav");
        CHECK0(files[0].size == c.size());
    }
    // Absent app = complete empty listing.
    files.clear();
    CHECK0(prov->ListChecked("4242/999/blobs/", files, &complete));
    CHECK0(complete && files.empty());
}

void TestGDriveListPagination() {
    FakeDrive drive;
    drive.pageCap = 2;
    drive.PlantFile({"CloudRedirect", "4242", "777", "blobs"}, "a.sav", "1", 1700000100);
    drive.PlantFile({"CloudRedirect", "4242", "777", "blobs"}, "b.sav", "22", 1700000200);
    drive.PlantFile({"CloudRedirect", "4242", "777", "blobs"}, "c.sav", "333", 1700000300);
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);

    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    CHECK0(prov->ListChecked("4242/777/blobs/", files, &complete));
    CHECK0(complete && files.size() == 3);
}

void TestGDriveResumableUpload() {
    FakeDrive drive;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    std::vector<uint8_t> big(5 * 1024 * 1024 + 7, 0xAB);
    CHECK0(prov->Upload("4242/777/blobs/big.bin", big.data(), big.size()));
    CHECK0(drive.HasFile({"CloudRedirect", "4242", "777", "blobs"}, "big.bin"));
    std::vector<uint8_t> out;
    CHECK0(prov->Download("4242/777/blobs/big.bin", out));
    CHECK0(out == big);
    // Session initiation went through the resumable endpoint.
    CHECK0(g_transport.Count([](const RecordedRequest& r) {
        return r.path.find("uploadType=resumable") != std::string::npos;
    }) == 1);
}

void TestGDriveSearchByName() {
    FakeDrive drive;
    drive.PlantFile({"CloudRedirect", "88", "43"}, "stats.json", "{\"hp\":10}", 1700000100);
    drive.PlantFile({"CloudRedirect", "77", "42"}, "stats.json", "{\"mp\":3}", 1700000200);
    drive.PlantFile({"CloudRedirect", "misc"}, "stats.json", "{}", 1700000300); // non-numeric: ignored
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);

    bool supported = false;
    auto hits = prov->SearchByName("stats.json", &supported);
    CHECK0(supported);
    CHECK0(hits.size() == 2);
    bool saw88 = false, saw77 = false;
    for (const auto& h : hits) {
        if (h.path == "88/43/stats.json") { saw88 = true; CHECK0(std::string(h.content.begin(), h.content.end()) == "{\"hp\":10}"); }
        if (h.path == "77/42/stats.json") saw77 = true;
    }
    CHECK0(saw88 && saw77);
}

void TestGDriveDuplicateFileCleanup() {
    FakeDrive drive;
    // Two copies of same name; the newer modifiedTime must win and the older deleted.
    drive.PlantFile({"CloudRedirect", "4242", "777", "blobs"}, "dup.sav", "old", 1700000100);
    drive.PlantFile({"CloudRedirect", "4242", "777", "blobs"}, "dup.sav", "newer", 1700000200);
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);

    std::vector<uint8_t> out;
    CHECK0(prov->Download("4242/777/blobs/dup.sav", out));
    CHECK0(std::string(out.begin(), out.end()) == "newer");
    int remaining = 0;
    for (const auto& [id, n] : drive.nodes)
        if (!n.isFolder && n.name == "dup.sav") ++remaining;
    CHECK0(remaining == 1);
}

void TestGDriveRateLimitRetry() {
    FakeDrive drive;
    drive.rateLimitListTimes = 1;
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    uint64_t before = g_rateLimitHits.load();
    CHECK0(prov->CheckExists("4242/777/x.sav") == ICloudProvider::ExistsStatus::Missing);
    CHECK0(g_rateLimitHits.load() > before);
}

void TestGDriveUploadBatchRollback() {
    FakeDrive drive;
    drive.failUploadForName = "bad.sav";
    auto prov = InitGDriveProvider(drive, "/fake/t.json", (int64_t)time(nullptr) + 3600);
    std::vector<ICloudProvider::UploadItem> items;
    const std::string good = "good", bad = "bad";
    { ICloudProvider::UploadItem it; it.path = "4242/777/blobs/good.sav";
      it.data.assign(good.begin(), good.end()); items.push_back(std::move(it)); }
    { ICloudProvider::UploadItem it; it.path = "4242/777/blobs/bad.sav";
      it.data.assign(bad.begin(), bad.end()); items.push_back(std::move(it)); }

    CHECK0(!prov->UploadBatch(items));
    // The good blob was rolled back (removed again).
    CHECK0(!drive.HasFile({"CloudRedirect", "4242", "777", "blobs"}, "good.sav"));
}

// ---------------------------------------------------------------------------
// S3: config / init
// ---------------------------------------------------------------------------
void TestS3InitFailures() {
    S3Provider p;
    InitS3("");
    CHECK0(!p.Init("/fake/s3.json")); // no credentials at all
    InitS3("{\"access_key_id\":\"AK\",\"secret_access_key\":\"SK\"}");
    CHECK0(!p.Init("/fake/s3.json")); // bucket missing
    InitS3(S3Config());
    auto p2 = std::make_unique<S3Provider>();
    CHECK0(p2->Init("/fake/s3.json"));
    CHECK0(p2->IsAuthenticated());
}

void TestS3VersioningProbeAtInit() {
    InitS3(S3Config());
    g_transport.handler = [](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos)
            return HttpResp{200, "<VersioningConfiguration><Status>Enabled</Status></VersioningConfiguration>", "", {}};
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    CHECK0(p.SupportsVersioning());

    InitS3(S3Config());
    g_transport.handler = [](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos)
            return HttpResp{403, "", "", {}};
        return HttpResp{404, "", "", {}};
    };
    S3Provider p2;
    CHECK0(p2.Init("/fake/s3.json")); // probe failure does not fail Init
    CHECK0(!p2.SupportsVersioning());
}

// ---------------------------------------------------------------------------
// S3: single-object ops
// ---------------------------------------------------------------------------
void TestS3UploadDownloadExistsRemove() {
    std::string lastMethod, lastUrl;
    InitS3(S3Config());
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        lastMethod = r.method;
        lastUrl = r.path;
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "PUT") return HttpResp{200, "", "", {{"x-amz-version-id", "v123"}}};
        if (r.method == "GET") return HttpResp{200, "payload", "", {}};
        if (r.method == "HEAD") return HttpResp{200, "", "", {}};
        if (r.method == "DELETE") return HttpResp{204, "", "", {}};
        return HttpResp{500, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));

    const std::string data = "hello-s3";
    CHECK0(p.Upload("4242/777/blobs/a.sav", reinterpret_cast<const uint8_t*>(data.data()), data.size()));
    CHECK0(lastMethod == "PUT");
    CHECK0(lastUrl == "https://s3.example.com/mybucket/4242/777/blobs/a.sav");
    CHECK0(p.LastUploadVersionId() == "v123");

    std::vector<uint8_t> out;
    CHECK0(p.Download("4242/777/blobs/a.sav", out));
    CHECK0(std::string(out.begin(), out.end()) == "payload");
    CHECK0(p.CheckExists("4242/777/blobs/a.sav") == ICloudProvider::ExistsStatus::Exists);
    CHECK0(p.Remove("4242/777/blobs/a.sav"));
}

void TestS3StatusMapping() {
    int headStatus = 404, delStatus = 404, getStatus = 404, putStatus = 403;
    InitS3(S3Config());
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "HEAD") return HttpResp{headStatus, "", "", {}};
        if (r.method == "DELETE") return HttpResp{delStatus, "", "", {}};
        if (r.method == "GET") return HttpResp{getStatus, "", "", {}};
        if (r.method == "PUT") return HttpResp{putStatus, "", "", {}};
        return HttpResp{500, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    const uint8_t b = 1;
    std::vector<uint8_t> out;

    CHECK0(p.CheckExists("x") == ICloudProvider::ExistsStatus::Missing);
    headStatus = 403;
    CHECK0(p.CheckExists("x") == ICloudProvider::ExistsStatus::Error);
    CHECK0(p.Remove("x")); // 404 delete is success
    delStatus = 403;
    CHECK0(!p.Remove("x"));
    CHECK0(!p.Download("x", out));
    CHECK0(!p.Upload("x", &b, 1)); // 403 PUT fails (not retried)
}

void TestS3SigningHeaders() {
    std::vector<std::string> putHeaders;
    std::string putUrl;
    InitS3(S3Config());
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "PUT") { putHeaders = r.headers; putUrl = r.path; return HttpResp{200, "", "", {}}; }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    const std::string data = "abc";
    CHECK0(p.Upload("k/a.sav", reinterpret_cast<const uint8_t*>(data.data()), data.size()));

    auto hasPrefix = [&](const char* prefix) {
        for (const auto& h : putHeaders)
            if (h.compare(0, std::strlen(prefix), prefix) == 0) return true;
        return false;
    };
    CHECK0(hasPrefix("Authorization: AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/"));
    bool regionOk = false;
    for (const auto& h : putHeaders)
        if (h.find("Credential=AKIDEXAMPLE/") != std::string::npos &&
            h.find("/us-east-1/s3/aws4_request") != std::string::npos) regionOk = true;
    CHECK0(regionOk);
    CHECK0(hasPrefix("x-amz-content-sha256: UNSIGNED-PAYLOAD")); // sign_payload defaults off
    CHECK0(hasPrefix("x-amz-checksum-sha256: "));                // checksum on by default
    CHECK0(hasPrefix("x-amz-date: "));
}

void TestS3SignedPayloadAndKeyPrefix() {
    InitS3(S3Config(",\"sign_payload\":true,\"key_prefix\":\"/pre\",\"checksum_integrity\":false"));
    std::vector<std::string> putHeaders;
    std::string putUrl;
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "PUT") { putHeaders = r.headers; putUrl = r.path; return HttpResp{200, "", "", {}}; }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    const std::string data = "abc";
    CHECK0(p.Upload("k/a.sav", reinterpret_cast<const uint8_t*>(data.data()), data.size()));
    CHECK0(putUrl == "https://s3.example.com/mybucket/pre/k/a.sav"); // prefix normalized + applied
    bool unsignedSeen = false, checksumSeen = false, signedHash = false;
    for (const auto& h : putHeaders) {
        if (h.find("UNSIGNED-PAYLOAD") != std::string::npos) unsignedSeen = true;
        if (h.compare(0, 23, "x-amz-checksum-sha256:") == 0) checksumSeen = true;
        if (h.compare(0, 22, "x-amz-content-sha256: ") == 0 && h.size() == 22 + 64) signedHash = true;
    }
    CHECK0(!unsignedSeen && signedHash);
    CHECK0(!checksumSeen);
}

void TestS3RetryThenSuccess() {
    int puts = 0;
    InitS3(S3Config());
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "PUT") {
            ++puts;
            return HttpResp{puts == 1 ? 503 : 200, "", "", {}};
        }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    const uint8_t b = 7;
    CHECK0(p.Upload("k/x", &b, 1));
    CHECK0(puts == 2);
}

// ---------------------------------------------------------------------------
// S3: listing
// ---------------------------------------------------------------------------
const char* kListPage1 =
    "<ListBucketResult><IsTruncated>true</IsTruncated>"
    "<NextContinuationToken>tok2</NextContinuationToken>"
    "<Contents><Key>pre/4242/777/blobs/a.sav</Key><Size>11</Size>"
    "<LastModified>2024-01-02T03:04:05.000Z</LastModified></Contents></ListBucketResult>";
const char* kListPage2 =
    "<ListBucketResult><IsTruncated>false</IsTruncated>"
    "<Contents><Key>pre/4242/777/blobs/b&amp;c.sav</Key><Size>22</Size>"
    "<LastModified>2024-01-03T03:04:05.000Z</LastModified></Contents></ListBucketResult>";

void TestS3ListPagination() {
    InitS3(S3Config(",\"key_prefix\":\"pre\""));
    std::vector<std::string> listUrls;
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.path.find("list-type=2") != std::string::npos) {
            listUrls.push_back(r.path);
            if (r.path.find("continuation-token=tok2") != std::string::npos)
                return HttpResp{200, kListPage2, "", {}};
            return HttpResp{200, kListPage1, "", {}};
        }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));

    std::vector<ICloudProvider::FileInfo> files;
    bool complete = false;
    CHECK0(p.ListChecked("4242/777/blobs/", files, &complete));
    CHECK0(complete);
    CHECK0(files.size() == 2);
    CHECK0(listUrls.size() == 2);
    if (files.size() == 2) {
        CHECK0(files[0].path == "4242/777/blobs/a.sav"); // key_prefix stripped
        CHECK0(files[0].size == 11);
        CHECK0(files[0].modifiedTime == (uint64_t)HttpUtil::Iso8601ToUnix("2024-01-02T03:04:05.000Z"));
        CHECK0(files[1].path == "4242/777/blobs/b&c.sav"); // XML entity unescaped
        CHECK0(files[1].size == 22);
    }
}

void TestS3ListTruncatedWithoutToken() {
    InitS3(S3Config());
    g_transport.handler = [](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.path.find("list-type=2") != std::string::npos)
            return HttpResp{200, "<ListBucketResult><IsTruncated>true</IsTruncated></ListBucketResult>", "", {}};
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = true;
    CHECK0(!p.ListChecked("4242/", files, &complete)); // truncated but no token: unsafe
    CHECK0(!complete);
}

void TestS3ListHttpError() {
    InitS3(S3Config());
    g_transport.handler = [](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        return HttpResp{403, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    std::vector<ICloudProvider::FileInfo> files;
    bool complete = true;
    CHECK0(!p.ListChecked("4242/", files, &complete));
    CHECK0(!complete);
}

// ---------------------------------------------------------------------------
// S3: multipart + versions
// ---------------------------------------------------------------------------
void TestS3MultipartUpload() {
    InitS3(S3Config(",\"multipart_threshold\":\"4\",\"part_size\":\"5242880\""));
    std::vector<std::string> methods;
    std::string completeBody;
    int partPuts = 0;
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        methods.push_back(r.method + " " + r.path);
        if (r.method == "POST" && r.path.find("uploads=") != std::string::npos)
            return HttpResp{200, "<InitiateMultipartUploadResult><UploadId>up-123</UploadId></InitiateMultipartUploadResult>", "", {}};
        if (r.method == "PUT" && r.path.find("partNumber=") != std::string::npos) {
            ++partPuts;
            return HttpResp{200, "", "", {{"etag", "\"etag" + std::to_string(partPuts) + "\""}}};
        }
        if (r.method == "POST" && r.path.find("uploadId=up-123") != std::string::npos) {
            completeBody = r.body;
            return HttpResp{200, "<CompleteMultipartUploadResult/>", "", {{"x-amz-version-id", "mv1"}}};
        }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    std::vector<uint8_t> big(5 * 1024 * 1024 + 3, 0x5A); // > 5MB part size => 2 parts
    CHECK0(p.Upload("4242/777/blobs/big.bin", big.data(), big.size()));
    CHECK0(partPuts == 2);
    CHECK0(completeBody.find("<ETag>\"etag1\"</ETag>") != std::string::npos);
    CHECK0(completeBody.find("<ETag>\"etag2\"</ETag>") != std::string::npos);
    CHECK0(p.LastUploadVersionId() == "mv1");
}

void TestS3MultipartAbortOnPartFailure() {
    InitS3(S3Config(",\"multipart_threshold\":\"4\""));
    bool aborted = false;
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos) return HttpResp{403, "", "", {}};
        if (r.method == "POST" && r.path.find("uploads=") != std::string::npos)
            return HttpResp{200, "<InitiateMultipartUploadResult><UploadId>up-9</UploadId></InitiateMultipartUploadResult>", "", {}};
        if (r.method == "PUT") return HttpResp{403, "", "", {}};
        if (r.method == "DELETE" && r.path.find("uploadId=up-9") != std::string::npos) {
            aborted = true;
            return HttpResp{204, "", "", {}};
        }
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    std::vector<uint8_t> big(5 * 1024 * 1024 + 1, 0x11);
    CHECK0(!p.Upload("k/big.bin", big.data(), big.size()));
    CHECK0(aborted);
}

void TestS3Versions() {
    InitS3(S3Config());
    g_transport.handler = [](const RecordedRequest& r) -> HttpResp {
        if (r.path.find("versioning=") != std::string::npos)
            return HttpResp{200, "<VersioningConfiguration><Status>Enabled</Status></VersioningConfiguration>", "", {}};
        if (r.path.find("versions=") != std::string::npos)
            return HttpResp{200,
                "<ListVersionsResult><IsTruncated>false</IsTruncated>"
                "<Version><Key>4242/777/blobs/a.sav</Key><VersionId>v2</VersionId>"
                "<IsLatest>true</IsLatest><LastModified>2024-02-01T00:00:00.000Z</LastModified><Size>9</Size></Version>"
                "<Version><Key>4242/777/blobs/a.sav</Key><VersionId>v1</VersionId>"
                "<IsLatest>false</IsLatest><LastModified>2024-01-01T00:00:00.000Z</LastModified><Size>5</Size></Version>"
                "<DeleteMarker><Key>4242/777/blobs/a.sav</Key><VersionId>v3</VersionId>"
                "<IsLatest>false</IsLatest><LastModified>2024-03-01T00:00:00.000Z</LastModified></DeleteMarker>"
                "</ListVersionsResult>", "", {}};
        if (r.method == "GET" && r.path.find("versionId=v1") != std::string::npos)
            return HttpResp{200, "old-bytes", "", {}};
        if (r.method == "GET") return HttpResp{200, "current", "", {}};
        if (r.method == "DELETE") return HttpResp{204, "", "", {}};
        return HttpResp{404, "", "", {}};
    };
    S3Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    CHECK0(p.SupportsVersioning());

    std::vector<ICloudProvider::FileInfo> versions;
    CHECK0(p.ListVersions("4242/777/blobs/a.sav", versions));
    CHECK0(versions.size() == 3);
    if (versions.size() == 3) {
        CHECK0(versions[0].versionId == "v2" && versions[0].isLatest && !versions[0].isDeleteMarker);
        CHECK0(versions[0].size == 9);
        CHECK0(versions[1].versionId == "v1" && !versions[1].isLatest);
        CHECK0(versions[2].isDeleteMarker && versions[2].versionId == "v3");
    }

    std::vector<uint8_t> out;
    CHECK0(p.DownloadVersion("4242/777/blobs/a.sav", "v1", out));
    CHECK0(std::string(out.begin(), out.end()) == "old-bytes");
    // Empty version id = plain download of the current object.
    CHECK0(p.DownloadVersion("4242/777/blobs/a.sav", "", out));
    CHECK0(std::string(out.begin(), out.end()) == "current");
    CHECK0(p.RemoveVersion("4242/777/blobs/a.sav", "v1"));
    CHECK0(!p.RemoveVersion("4242/777/blobs/a.sav", ""));
}

// ---------------------------------------------------------------------------
// R2: account-derived endpoint, no versioning probe, unsigned payload forced
// ---------------------------------------------------------------------------
void TestR2InitFromAccountId() {
    InitS3("{\"access_key_id\":\"AK\",\"secret_access_key\":\"SK\",\"bucket\":\"b\","
           "\"account_id\":\"acc123\",\"sign_payload\":true}");
    std::string putUrl;
    std::vector<std::string> putHeaders;
    g_transport.handler = [&](const RecordedRequest& r) -> HttpResp {
        if (r.method == "PUT") { putUrl = r.path; putHeaders = r.headers; return HttpResp{200, "", "", {}}; }
        return HttpResp{404, "", "", {}};
    };
    R2Provider p;
    CHECK0(p.Init("/fake/s3.json"));
    CHECK0(p.IsAuthenticated());
    CHECK0(!p.SupportsVersioning());
    // Init must not probe versioning (R2 has none).
    CHECK0(g_transport.Count([](const RecordedRequest& r) {
        return r.path.find("versioning=") != std::string::npos;
    }) == 0);

    const uint8_t b = 3;
    CHECK0(p.Upload("4242/777/a.sav", &b, 1));
    CHECK0(putUrl == "https://acc123.r2.cloudflarestorage.com/b/4242/777/a.sav");
    // ForceUnsignedPayload: UNSIGNED even though sign_payload:true.
    bool unsignedSeen = false, regionAuto = false;
    for (const auto& h : putHeaders) {
        if (h.find("UNSIGNED-PAYLOAD") != std::string::npos) unsignedSeen = true;
        if (h.find("/auto/s3/aws4_request") != std::string::npos) regionAuto = true;
    }
    CHECK0(unsignedSeen);
    CHECK0(regionAuto);

    std::vector<ICloudProvider::FileInfo> versions;
    CHECK0(!p.ListVersions("x", versions)); // gated off without any request
}

void TestR2MissingAccountId() {
    InitS3("{\"access_key_id\":\"AK\",\"secret_access_key\":\"SK\",\"bucket\":\"b\"}");
    R2Provider p;
    CHECK0(!p.Init("/fake/s3.json")); // no endpoint and no account_id
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };

    std::filesystem::path base = std::filesystem::temp_directory_path() / "provhttpXXXXXX";
    std::string tmplStr = base.string();
    std::vector<char> tmpl(tmplStr.begin(), tmplStr.end());
    tmpl.push_back('\0');
    if (!mkdtemp(tmpl.data())) { std::printf("mkdtemp failed\n"); return 2; }
    g_tmp = std::string(tmpl.data());

    if (run("TestParsePath")) TestParsePath();
    if (run("TestGDriveTokenRefreshOnExpiry")) TestGDriveTokenRefreshOnExpiry();
    if (run("TestGDriveTokenRotationPersisted")) TestGDriveTokenRotationPersisted();
    if (run("TestGDriveValidTokenSkipsRefresh")) TestGDriveValidTokenSkipsRefresh();
    if (run("TestGDriveRefreshFailureBackoff")) TestGDriveRefreshFailureBackoff();
    if (run("TestGDriveBadPathsNoHttp")) TestGDriveBadPathsNoHttp();
    if (run("TestGDriveUploadDownloadRoundTrip")) TestGDriveUploadDownloadRoundTrip();
    if (run("TestGDriveNestedSubfolderAndList")) TestGDriveNestedSubfolderAndList();
    if (run("TestGDriveListPagination")) TestGDriveListPagination();
    if (run("TestGDriveResumableUpload")) TestGDriveResumableUpload();
    if (run("TestGDriveSearchByName")) TestGDriveSearchByName();
    if (run("TestGDriveDuplicateFileCleanup")) TestGDriveDuplicateFileCleanup();
    if (run("TestGDriveRateLimitRetry")) TestGDriveRateLimitRetry();
    if (run("TestGDriveUploadBatchRollback")) TestGDriveUploadBatchRollback();
    if (run("TestS3InitFailures")) TestS3InitFailures();
    if (run("TestS3VersioningProbeAtInit")) TestS3VersioningProbeAtInit();
    if (run("TestS3UploadDownloadExistsRemove")) TestS3UploadDownloadExistsRemove();
    if (run("TestS3StatusMapping")) TestS3StatusMapping();
    if (run("TestS3SigningHeaders")) TestS3SigningHeaders();
    if (run("TestS3SignedPayloadAndKeyPrefix")) TestS3SignedPayloadAndKeyPrefix();
    if (run("TestS3RetryThenSuccess")) TestS3RetryThenSuccess();
    if (run("TestS3ListPagination")) TestS3ListPagination();
    if (run("TestS3ListTruncatedWithoutToken")) TestS3ListTruncatedWithoutToken();
    if (run("TestS3ListHttpError")) TestS3ListHttpError();
    if (run("TestS3MultipartUpload")) TestS3MultipartUpload();
    if (run("TestS3MultipartAbortOnPartFailure")) TestS3MultipartAbortOnPartFailure();
    if (run("TestS3Versions")) TestS3Versions();
    if (run("TestR2InitFromAccountId")) TestR2InitFromAccountId();
    if (run("TestR2MissingAccountId")) TestR2MissingAccountId();

    std::error_code ec;
    std::filesystem::remove_all(g_tmp, ec);

    if (g_failures == 0) { std::printf("provider_http_tests: all tests passed\n"); return 0; }
    std::printf("provider_http_tests: %d failure(s)\n", g_failures);
    return 1;
}

std::unique_ptr<IHttpTransport> CreateHttpTransport(const char*) {
    return std::make_unique<FakeTransport>();
}

std::unique_ptr<ITokenStore> CreateTokenStore() {
    return std::make_unique<FakeTokenStore>();
}