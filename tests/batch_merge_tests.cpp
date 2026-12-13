#include "batch_merge.h"
#include "cloud_metadata_paths.h"

#include <cstdio>
#include <string>

static int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

namespace {

using CloudIntercept::BatchFileMeta;
using CloudIntercept::BatchMergeInputs;
using CloudIntercept::MergeBatchIntoPublishState;
using Files = std::unordered_map<std::string, CloudStorage::FileEntry>;

BatchFileMeta Meta(uint8_t seed, uint64_t timestamp, uint64_t size) {
    BatchFileMeta m;
    m.sha.assign(20, seed);
    m.timestamp = timestamp;
    m.size = size;
    return m;
}

CloudStorage::FileEntry Entry(uint8_t seed) {
    CloudStorage::FileEntry fe;
    fe.sha.assign(20, seed);
    fe.timestamp = 1000;
    fe.size = 10;
    return fe;
}

// An upload must land with the metadata recorded at commit time, since that is
// what the manifest publishes to every other machine.
void TestUploadAddsEntry() {
    Files cloud;
    BatchMergeInputs in;
    in.uploads = {"save.dat"};
    in.uploadMeta["save.dat"] = Meta(0xAB, 5555, 4096);

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.size() == 1);
    auto it = out.find("save.dat");
    CHECK(it != out.end());
    if (it != out.end()) {
        CHECK(it->second.sha == std::vector<uint8_t>(20, 0xAB));
        CHECK(it->second.timestamp == 5555);
        CHECK(it->second.size == 4096);
        CHECK(it->second.platformsToSync == 0xFFFFFFFFu);
    }
}

void TestUploadPlatformMask() {
    Files cloud;
    BatchMergeInputs in;
    in.uploads = {"save.dat"};
    in.uploadMeta["save.dat"] = Meta(1, 1, 1);
    in.filePlatforms["save.dat"] = 3;

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.at("save.dat").platformsToSync == 3);
}

void TestDeleteRemovesEntry() {
    Files cloud{{"old.dat", Entry(9)}};
    BatchMergeInputs in;
    in.deletes = {"old.dat"};

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.empty());
}

// A batch that deletes and re-adds the same name must end with the file present.
void TestDeleteThenUploadKeepsFile() {
    Files cloud{{"save.dat", Entry(9)}};
    BatchMergeInputs in;
    in.deletes = {"save.dat"};
    in.uploads = {"save.dat"};
    in.uploadMeta["save.dat"] = Meta(7, 42, 8);

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.size() == 1);
    CHECK(out.at("save.dat").sha == std::vector<uint8_t>(20, 7));
}

// Reserved metadata blobs are ours, never the game's: they must not be published.
void TestReservedUploadIgnored() {
    Files cloud;
    BatchMergeInputs in;
    in.uploads = {CloudIntercept::kCNFilename, CloudIntercept::kRootTokenFilename,
                  ".cloudredirect/x.bin", "save.dat"};
    for (const auto& name : in.uploads) in.uploadMeta[name] = Meta(2, 2, 2);

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.size() == 1);
    CHECK(out.count("save.dat") == 1);
    CHECK(out.count(CloudIntercept::kCNFilename) == 0);
    CHECK(out.count(CloudIntercept::kRootTokenFilename) == 0);
    CHECK(out.count(".cloudredirect/x.bin") == 0);
}

// Local newer than cloud: local-only files are preserved, cloud versions win on
// collisions, so a fresh local save never overwrites cloud metadata here.
void TestLocalAheadKeepsLocalOnly() {
    Files cloud{{"both.dat", Entry(5)}};
    BatchMergeInputs in;
    in.cloudCn = 10;
    in.localCn = 11;
    in.localManifest["both.dat"] = Meta(6, 600, 60);
    in.localManifest["localonly.dat"] = Meta(7, 700, 70);

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.size() == 2);
    CHECK(out.at("both.dat").sha == std::vector<uint8_t>(20, 5));
    CHECK(out.at("localonly.dat").sha == std::vector<uint8_t>(20, 7));
}

void TestCloudAheadIgnoresLocalOnly() {
    Files cloud;
    BatchMergeInputs in;
    in.cloudCn = 12;
    in.localCn = 11;
    in.localManifest["localonly.dat"] = Meta(7, 700, 70);

    auto out = MergeBatchIntoPublishState(cloud, in);
    CHECK(out.empty());
}

} // namespace

int main() {
    TestUploadAddsEntry();
    TestUploadPlatformMask();
    TestDeleteRemovesEntry();
    TestDeleteThenUploadKeepsFile();
    TestReservedUploadIgnored();
    TestLocalAheadKeepsLocalOnly();
    TestCloudAheadIgnoresLocalOnly();

    if (g_failures == 0) {
        std::printf("batch_merge_tests: all tests passed\n");
        return 0;
    }
    std::printf("batch_merge_tests: %d failure(s)\n", g_failures);
    return 1;
}
