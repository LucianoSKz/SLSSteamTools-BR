#include "cloud_rpc_utils.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

#define CHECK_U64(actual, expected)                                       \
    do {                                                                 \
        const uint64_t a_ = (actual), e_ = (expected);                    \
        if (a_ != e_) {                                                   \
            std::printf("FAIL %s:%d: %llu != %llu\n", __FILE__, __LINE__, \
                        (unsigned long long)a_, (unsigned long long)e_);  \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

namespace {

std::vector<PB::Field> Fields(std::initializer_list<PB::Field> list) {
    return std::vector<PB::Field>(list);
}

PB::Field Varint(uint32_t num, uint64_t value) {
    PB::Field f;
    f.fieldNum = num;
    f.wireType = PB::Varint;
    f.varintVal = value;
    return f;
}

// appId lives in a different field per RPC; a wrong mapping drives the wrong
// app id into every handler.
void TestExtractAppIdPerMethod() {
    auto body = Fields({Varint(1, 111), Varint(2, 222), Varint(3, 333)});

    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.ClientCommitFileUpload#1", body), 222);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.CompleteAppUploadBatchBlocking#1", body), 111);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.SignalAppLaunchIntent#1", body), 111);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.SuspendAppSession#1", body), 111);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.ResumeAppSession#1", body), 111);

    // Unknown method falls back to field 1.
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.SomethingElse#1", body), 111);
}

void TestExtractAppIdMissingAndInvalid() {
    CHECK_U64(CloudRpcUtils::ExtractAppId(nullptr, {}), 0);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.ClientCommitFileUpload#1", {}), 0);
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.ClientCommitFileUpload#1",
                                          Fields({Varint(1, 7)})), 0);

    // Field 1 carrying a filename must not be read as a number.
    PB::Field str;
    str.fieldNum = 1;
    str.wireType = PB::LengthDelimited;
    str.data = reinterpret_cast<const uint8_t*>("game.sav");
    str.dataLen = 8;
    str.varintVal = 999;  // stale numeric value must not leak through
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.SignalAppLaunchIntent#1",
                                          Fields({str})), 0);

    // appId wider than 32 bits is truncated, not rejected.
    CHECK_U64(CloudRpcUtils::ExtractAppId("Cloud.SignalAppLaunchIntent#1",
                                          Fields({Varint(1, 0x100000007ull)})), 7);
}

void TestBeginBatchResponse() {
    PB::Writer w = CloudRpcUtils::BuildBeginBatchResponseBody(0x100000001ull, 42);
    auto parsed = PB::Parse(w.Data().data(), w.Size());

    auto* batch = PB::FindField(parsed, 1);
    auto* cn = PB::FindField(parsed, 4);
    CHECK(batch != nullptr);
    CHECK(cn != nullptr);
    if (batch) CHECK_U64(batch->varintVal, 0x100000001ull);
    if (cn) CHECK_U64(cn->varintVal, 42);
    CHECK(PB::FindField(parsed, 2) == nullptr);
}

void TestParseCompleteBatch() {
    auto info = CloudRpcUtils::ParseCompleteBatchRequest(
        Fields({Varint(1, 9), Varint(2, 0xABCDEF0123ull), Varint(3, 1)}));
    CHECK_U64(info.batchId, 0xABCDEF0123ull);
    CHECK(info.hasResult);
    CHECK_U64(info.result, 1);

    // A batch reported as failed keeps the failure.
    auto failed = CloudRpcUtils::ParseCompleteBatchRequest(
        Fields({Varint(2, 5), Varint(3, 2)}));
    CHECK(failed.hasResult);
    CHECK_U64(failed.result, 2);

    // Absent result field: caller must be able to tell it was not reported.
    auto missing = CloudRpcUtils::ParseCompleteBatchRequest(Fields({Varint(2, 5)}));
    CHECK_U64(missing.batchId, 5);
    CHECK(!missing.hasResult);
    CHECK_U64(missing.result, 1);

    // Wrong wire type is ignored rather than parsed as a number.
    PB::Field bytesField;
    bytesField.fieldNum = 2;
    bytesField.wireType = PB::LengthDelimited;
    bytesField.dataLen = 0;
    auto wrong = CloudRpcUtils::ParseCompleteBatchRequest(Fields({bytesField}));
    CHECK_U64(wrong.batchId, 0);
}

// Encoder and decoder must agree on multi-byte varints.
void TestVarintRoundTrip() {
    PB::Writer w;
    w.WriteVarint(1, 300);
    w.WriteVarint(2, 0xFFFFFFFFFFFFFFFFull);
    auto parsed = PB::Parse(w.Data().data(), w.Size());
    CHECK(parsed.size() == 2);
    if (parsed.size() == 2) {
        CHECK(parsed[0].fieldNum == 1 && parsed[0].varintVal == 300);
        CHECK(parsed[1].fieldNum == 2 && parsed[1].varintVal == 0xFFFFFFFFFFFFFFFFull);
    }

    // Truncated input must not read past the buffer.
    auto cut = PB::Parse(w.Data().data(), 1);
    CHECK(cut.empty());
}

} // namespace

int main() {
    TestExtractAppIdPerMethod();
    TestExtractAppIdMissingAndInvalid();
    TestBeginBatchResponse();
    TestParseCompleteBatch();
    TestVarintRoundTrip();

    if (g_failures == 0) {
        std::printf("cloud_rpc_utils_tests: all tests passed\n");
        return 0;
    }
    std::printf("cloud_rpc_utils_tests: %d failure(s)\n", g_failures);
    return 1;
}
