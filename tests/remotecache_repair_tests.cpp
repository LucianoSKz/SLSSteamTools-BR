// remotecache_repair.cpp: pure VDF transform + root-token mapping.
#include "remotecache_repair.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_failures = 0;
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

using CloudIntercept::ApplyRemotecacheRepair;
using CloudIntercept::RemotecacheCandidate;
using CloudIntercept::TokenToRootId;
using CloudIntercept::UpdateRemotecacheChangeNumber;

bool Contains(const std::string& hay, const std::string& needle) {
    return hay.find(needle) != std::string::npos;
}

std::vector<uint8_t> Sha20(uint8_t v) { return std::vector<uint8_t>(20, v); }

const std::string kSample = "\"777\"\n{\n\t\"ChangeNumber\"\t\t\"42\"\n\t\"save.dat\"\n\t{\n\t\t\"root\"\t\t\"2\"\n\t\t\"size\"\t\t\"10\"\n\t\t\"syncstate\"\t\t\"1\"\n\t}\n}\n";

const std::string kNoCn = "\"777\"\n{\n\t\"save.dat\"\n\t{\n\t\t\"root\"\t\t\"2\"\n\t}\n}\n";

void TestTokenToRootId() {
    CHECK0(TokenToRootId("") == 0);
    CHECK0(TokenToRootId("%GameInstall%") == 2);          // Linux ids
    CHECK0(TokenToRootId("%WinAppDataLocal%") == 4);
    CHECK0(TokenToRootId("%LinuxXdgDataHome%") == 16);
    CHECK0(TokenToRootId("%NoSuchRoot%") == 0);
    CHECK0(TokenToRootId("GameInstall") == 0);            // bare name is not a token
}

void TestApplyAddsMissing() {
    std::string out;
    size_t added = 999;
    RemotecacheCandidate c;
    c.cleanName = "UnderTheIsland/save_data_01.ini";
    c.token = "%WinAppDataLocal%";
    c.sha = Sha20(0xAB);
    c.timestamp = 1700000000;
    c.rawSize = 4096;
    CHECK0(ApplyRemotecacheRepair(kSample, 777, {c}, out, added));
    CHECK0(added == 1);
    CHECK0(Contains(out, "\t\"UnderTheIsland/save_data_01.ini\"\n"));
    CHECK0(Contains(out, "\t\t\"root\"\t\t\"4\"\n"));
    CHECK0(Contains(out, "\t\t\"size\"\t\t\"4096\"\n"));
    CHECK0(Contains(out, "\t\t\"localtime\"\t\t\"1700000000\"\n"));
    CHECK0(Contains(out, "\t\t\"remotetime\"\t\t\"1700000000\"\n"));
    CHECK0(Contains(out, "\t\t\"sha\"\t\t\"abababababababababababababababababababab\"\n"));
    CHECK0(Contains(out, "\t\t\"syncstate\"\t\t\"1\"\n"));
    CHECK0(Contains(out, "\t\t\"persiststate\"\t\t\"0\"\n"));
    CHECK0(Contains(out, "\t\t\"platformstosync2\"\t\t\"-1\"\n"));
    CHECK0(Contains(out, "\t\"ChangeNumber\"\t\t\"42\"\n"));
    CHECK0(Contains(out, "\t\"save.dat\"\n"));
}

void TestApplySkipsExistingAndEmpty() {
    RemotecacheCandidate existing;
    existing.cleanName = "save.dat";
    existing.token = "%GameInstall%";
    existing.rawSize = 999;
    RemotecacheCandidate empty;
    empty.cleanName = "";
    RemotecacheCandidate fresh;
    fresh.cleanName = "new.dat";
    fresh.token = "";
    fresh.timestamp = 5;
    fresh.rawSize = 7;
    std::string out;
    size_t added = 0;
    CHECK0(ApplyRemotecacheRepair(kSample, 777, {existing, empty, fresh}, out, added));
    CHECK0(added == 1);
    CHECK0(Contains(out, "\t\"new.dat\"\n"));
    CHECK0(Contains(out, "\t\t\"root\"\t\t\"0\"\n"));
    CHECK0(!Contains(out, "\"sha\""));
}

void TestApplyNoCandidatesAndNoSection() {
    std::string out = "untouched";
    size_t added = 42;
    CHECK0(ApplyRemotecacheRepair(kSample, 777, {}, out, added));
    CHECK0(added == 0);
    CHECK0(out == kSample);

    RemotecacheCandidate c;
    c.cleanName = "x.dat";
    CHECK0(!ApplyRemotecacheRepair(kSample, 12345, {c}, out, added));
    CHECK0(out == kSample);
    CHECK0(added == 0);
}

void TestApplyIdempotent() {
    RemotecacheCandidate c;
    c.cleanName = "again.dat";
    c.token = "%GameInstall%";
    c.sha = Sha20(0x11);
    c.timestamp = 99;
    c.rawSize = 3;
    std::string once;
    size_t added = 0;
    CHECK0(ApplyRemotecacheRepair(kSample, 777, {c}, once, added));
    CHECK0(added == 1);
    std::string twice;
    CHECK0(ApplyRemotecacheRepair(once, 777, {c}, twice, added));
    CHECK0(added == 0);
    CHECK0(twice == once);
}

void TestUpdateChangeNumber() {
    std::string out;
    CHECK0(UpdateRemotecacheChangeNumber(kSample, 777, 4242, out));
    CHECK0(Contains(out, "\t\"ChangeNumber\"\t\t\"4242\"\n"));
    CHECK0(!Contains(out, "\"42\""));

    std::string out2;
    CHECK0(!UpdateRemotecacheChangeNumber(kSample, 999, 1, out2));
    CHECK0(out2 == kSample);
    std::string out3;
    CHECK0(!UpdateRemotecacheChangeNumber(kNoCn, 777, 1, out3));
    CHECK0(out3 == kNoCn);
}

} // namespace

int main(int argc, char** argv) {
    const char* filter = argc > 1 ? argv[1] : nullptr;
    auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
    if (run("TestTokenToRootId")) TestTokenToRootId();
    if (run("TestApplyAddsMissing")) TestApplyAddsMissing();
    if (run("TestApplySkipsExistingAndEmpty")) TestApplySkipsExistingAndEmpty();
    if (run("TestApplyNoCandidatesAndNoSection")) TestApplyNoCandidatesAndNoSection();
    if (run("TestApplyIdempotent")) TestApplyIdempotent();
    if (run("TestUpdateChangeNumber")) TestUpdateChangeNumber();
    if (g_failures == 0) { std::printf("remotecache_repair_tests: all tests passed\n"); return 0; }
    std::printf("remotecache_repair_tests: %d failure(s)\n", g_failures);
    return 1;
}
