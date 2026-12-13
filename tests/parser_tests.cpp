// Parser tests for VDF, JSON and cloud path helpers. Real implementations.
#include "vdf.h"
#include "json.h"
#include "cloud_paths.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static int g_failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { std::printf("FAIL %s:%d: %s ", __FILE__, __LINE__, #cond); std::printf(__VA_ARGS__); std::printf("\n"); ++g_failures; } } while (0)
#define CHECK0(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

// ---------------------------------------------------------------------------
// VDF
// ---------------------------------------------------------------------------

const char* kVdf = R"("InstallConfigStore"
{
	"Software"
	{
		"Valve"
		{
			"Steam"
			{
				"Apps"
				{
					"570"
					{
						"installdir"		"/games/dota"
						"StateFlags"		"4"
					}
					"730"
					{
						"installdir"		"/games/cs2"
						"StateFlags"		"4"
					}
				}
			}
		}
	}
}
)";

void TestVdfFindSectionAndFields() {
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps", "570"};
  size_t start = 0, end = 0;
  CHECK0(VdfUtil::FindVdfSectionRange(std::string(kVdf), path, 6, start, end));
  CHECK0(end > start);
  std::string body(kVdf + start, end - start);
  CHECK0(body.find("\"installdir\"") != std::string::npos);
  CHECK0(body.find("\"/games/cs2\"") == std::string::npos);

  std::vector<std::pair<std::string, std::string>> fields;
  CHECK0(VdfUtil::ForEachFieldInSection(std::string(kVdf), path, 6,
      [&](const VdfUtil::FieldInfo& fi) {
        fields.emplace_back(std::string(fi.key), std::string(fi.value));
        return true;
      }));
  CHECK(fields.size() == 2, "fields=%zu", fields.size());
  if (fields.size() == 2) {
    CHECK0(fields[size_t(0)].first == "installdir");
    CHECK0(fields[size_t(0)].second == "/games/dota");
    CHECK0(fields[size_t(1)].first == "StateFlags");
    CHECK0(fields[size_t(1)].second == "4");
  }
}

void TestVdfOffsetsPointAtValue() {
  const std::string vdf = kVdf;
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps", "730"};
  bool seen = false;
  CHECK0(VdfUtil::ForEachFieldInSection(vdf, path, 6, [&](const VdfUtil::FieldInfo& fi) {
    if (fi.key == "installdir") {
      seen = true;
      // Offsets are used for in-place edits; they must bracket the value.
      CHECK0(fi.valStart < fi.valEnd);
      CHECK0(vdf.substr(fi.valStart, fi.valEnd - fi.valStart) == std::string(fi.value));
      CHECK0(vdf[fi.valEnd] == '"');
    }
    return true;
  }));
  CHECK0(seen);
}

void TestVdfMissingSection() {
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps", "9999"};
  size_t s = 0, e = 0;
  CHECK0(!VdfUtil::FindVdfSectionRange(std::string(kVdf), path, 6, s, e));
  CHECK0(!VdfUtil::ForEachFieldInSection(std::string(kVdf), path, 6,
      [](const VdfUtil::FieldInfo&) { return true; }));
  // Empty path never matches.
  CHECK0(!VdfUtil::FindVdfSectionRange(std::string(kVdf), path, 0, s, e));
}

void TestVdfValueContainingKeyName() {
  // A value that looks like a section header must not be mistaken for one.
  const std::string vdf =
      "\"Root\"\n{\n"
      "\t\"version\"\t\t\"570\"\n"
      "\t\"570\"\n\t{\n"
      "\t\t\"Game\"\t\t\"x\"\n"
      "\t}\n"
      "}\n";
  const char* path[] = {"Root", "570"};
  size_t s = 0, e = 0;
  CHECK0(VdfUtil::FindVdfSectionRange(vdf, path, 2, s, e));
  std::string body = vdf.substr(s, e - s);
  CHECK0(body.find("\"Game\"") != std::string::npos);
  CHECK0(body.find("\"version\"") == std::string::npos);
}

void TestVdfChildren() {
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps"};
  std::vector<std::string> kids;
  CHECK0(VdfUtil::ForEachChildInSection(std::string(kVdf), path, 5,
      [&](std::string_view name) { kids.emplace_back(name); return true; }));
  CHECK(kids.size() == 2, "kids=%zu", kids.size());
  if (kids.size() == 2) {
    CHECK0(kids[size_t(0)] == "570");
    CHECK0(kids[size_t(1)] == "730");
  }
}

void TestVdfChildrenMixed() {
  const std::string vdf =
      "\"Root\"\n{\n"
      "\t\"plain\"\t\t\"1\"\n"
      "\t\"sub\"\n\t{\n\t\t\"inner\"\t\t\"2\"\n\t}\n"
      "\t\"after\"\t\t\"3\"\n"
      "}\n";
  const char* path[] = {"Root"};
  std::vector<std::string> kids;
  CHECK0(VdfUtil::ForEachChildInSection(vdf, path, 1,
      [&](std::string_view name) { kids.emplace_back(name); return true; }));
  CHECK(kids.size() == 3, "kids=%zu", kids.size());
  if (kids.size() == 3) {
    CHECK0(kids[size_t(0)] == "plain");
    CHECK0(kids[size_t(1)] == "sub");
    CHECK0(kids[size_t(2)] == "after");
  }
}

void TestVdfEarlyStop() {
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps", "570"};
  int count = 0;
  CHECK0(VdfUtil::ForEachFieldInSection(std::string(kVdf), path, 6,
      [&](const VdfUtil::FieldInfo&) { ++count; return false; }));
  CHECK0(count == 1);
}

void TestVdfCrlf() {
  std::string crlf;
  for (char c : std::string(kVdf)) {
    if (c == '\n') crlf += "\r\n";
    else crlf += c;
  }
  const char* path[] = {"InstallConfigStore", "Software", "Valve", "Steam", "Apps", "570"};
  std::vector<std::string> vals;
  CHECK0(VdfUtil::ForEachFieldInSection(crlf, path, 6,
      [&](const VdfUtil::FieldInfo& fi) { vals.emplace_back(fi.value); return true; }));
  CHECK(vals.size() == 2, "vals=%zu", vals.size());
  if (vals.size() == 2) {
    CHECK0(vals[size_t(0)] == "/games/dota");
    CHECK0(vals[size_t(1)] == "4");
  }
}

// Braces inside quoted values must not affect section depth in range search.
void TestVdfBracesInValues() {
  const std::string vdf =
      "\"Root\"\n{\n"
      "\t\"a\"\t\t\"}\"\n"
      "\t\"b\"\t\t\"{\"\n"
      "}\n"
      "\"After\"\n{\n"
      "}\n";
  const char* path[] = {"Root"};
  size_t s = 0, e = 0;
  CHECK0(VdfUtil::FindVdfSectionRange(vdf, path, 1, s, e));
  std::string body = vdf.substr(s, e - s);
  CHECK0(body.find("\"b\"") != std::string::npos);
}

// ---------------------------------------------------------------------------
// JSON
// ---------------------------------------------------------------------------

void TestJsonParseBasic() {
  auto v = Json::Parse(R"({"name":"x","n":42,"f":1.5,"b":true,"z":null,"arr":[1,2,3]})");
  CHECK0(v.type == Json::Type::Object);
  CHECK0(v.has("name"));
  CHECK0(v["name"].str() == "x");
  CHECK0(v["n"].integer() == 42);
  CHECK0(v["f"].number() == 1.5);
  CHECK0(v["b"].boolean());
  CHECK0(v["z"].isNull());
  CHECK0(v["missing"].isNull());
  CHECK0(v["arr"].size() == 3);
  CHECK0(v["arr"][size_t(0)].integer() == 1);
  CHECK0(v["arr"][size_t(2)].integer() == 3);
  CHECK0(v["arr"][size_t(3)].isNull());
}

void TestJsonStringEscapes() {
  auto v = Json::Parse(R"("a\"b\\c\/d\ne\rf\tg")");
  CHECK0(v.str() == std::string("a\"b\\c/d\ne\rf\tg"));
  auto u = Json::Parse(R"("\u0041\u00e9\u20ac")");
  CHECK0(u.str() == std::string("A\xc3\xa9\xe2\x82\xac"));
  // Surrogate pair: U+1F600.
  auto emoji = Json::Parse(R"("\uD83D\uDE00")");
  CHECK0(emoji.str() == std::string("\xf0\x9f\x98\x80"));
  // Lone surrogate -> replacement char.
  auto lone = Json::Parse(R"("\uD800x")");
  CHECK0(lone.str() == std::string("\xef\xbf\xbdx"));
}

void TestJsonRoundTrip() {
  const std::string src = R"({"a":[1,2.5,true,null,"x"],"b":{"c":"d"}})";
  auto v = Json::Parse(src);
  auto reparsed = Json::Parse(Json::Stringify(v));
  CHECK0(Json::DeepEqual(v, reparsed));
  // Escaped chars survive a round trip.
  auto esc = Json::Parse(R"("tab\there")");
  CHECK0(Json::Parse(Json::Stringify(esc)).str() == esc.str());
}

void TestJsonStringifyNumbers() {
  CHECK0(Json::Stringify(Json::Number(42)) == "42");
  CHECK0(Json::Stringify(Json::Number(-7)) == "-7");
  CHECK0(Json::Stringify(Json::Number(1.5)) == "1.5");
  CHECK0(Json::Stringify(Json::Number(0)) == "0");
}

void TestJsonCommentsAndGarbage() {
  auto v = Json::Parse("{\"a\":1} // trailing");
  CHECK0(v["a"].integer() == 1);
  auto arr = Json::Parse("// lead\n[true,false]");
  CHECK0(arr.size() == 2);
  CHECK0(arr[size_t(0)].boolean());
  CHECK0(!arr[size_t(1)].boolean());
  // Garbage input parses to null, never crashes (config files can be corrupt).
  CHECK0(Json::Parse("").isNull());
  CHECK0(Json::Parse("garbage").isNull());
  CHECK0(Json::Parse("{").type == Json::Type::Object);
}

void TestJsonDeepNesting() {
  std::string deep(200, '[');
  deep += "1";
  deep += std::string(200, ']');
  // Depth-capped: must terminate without stack overflow.
  auto v = Json::Parse(deep);
  CHECK0(v.type == Json::Type::Array);
}

void TestJsonEqualAndAccess() {
  CHECK0(Json::DeepEqual(Json::Parse(R"({"a":1})"), Json::Parse(R"({"a":1})")));
  CHECK0(!Json::DeepEqual(Json::Parse(R"({"a":1})"), Json::Parse(R"({"a":2})")));
  CHECK0(!Json::DeepEqual(Json::Parse("[size_t(1)]"), Json::Parse("[1,2]")));
  CHECK0(!Json::DeepEqual(Json::Parse("1"), Json::Parse("\"1\"")));
  auto v = Json::Parse("[size_t(1)]");
  CHECK0(v[size_t(5)].isNull());
  CHECK0(!Json::Parse("5").has("x"));
  CHECK0(Json::Parse(R"({"k":{}})")["k"].size() == 0);
}

// ---------------------------------------------------------------------------
// Cloud paths
// ---------------------------------------------------------------------------

void TestCloudPathsBuildAndParse() {
  using namespace CloudStorage;
  CHECK0(CloudBlobPath(4242, 777, "save.sav") == "4242/777/blobs/save.sav");
  CHECK0(CloudBlobPathBySHA(4242, 777, "abc123") == "4242/777/blobs/abc123");
  CHECK0(CloudBlobPathByNameAndSHA(4242, 777, "save.sav", "abc123") ==
         "4242/777/blobs/save.sav/abc123");
  CHECK0(CloudStagedBlobPath(4242, 777, 99, "save.sav") ==
         "4242/777/staging/99/blobs/save.sav");

  uint32_t acct = 0, app = 0;
  std::string fn;
  CHECK0(ParseCloudBlobPath("4242/777/blobs/save.sav", acct, app, fn));
  CHECK0(acct == 4242 && app == 777 && fn == "save.sav");
  // Canonical CAS path: 40-char hex SHA leaf is stripped.
  CHECK0(ParseCloudBlobPath("4242/777/blobs/save.sav/0123456789abcdef0123456789abcdef01234567", acct, app, fn));
  CHECK0(fn == "save.sav");
  // Short leaf is not a SHA: treated as part of the filename.
  CHECK0(ParseCloudBlobPath("4242/777/blobs/save.sav/abc123", acct, app, fn));
  CHECK0(fn == "save.sav/abc123");
  CHECK0(ParseCloudBlobPath("4242/777/blobs/abc123", acct, app, fn));
  CHECK0(!ParseCloudBlobPath("garbage", acct, app, fn));
  CHECK0(!ParseCloudBlobPath("4242/777/other/x", acct, app, fn));

  uint64_t batch = 0;
  CHECK0(ParseCloudStagedBlobPath("4242/777/staging/99/blobs/save.sav", acct, app, batch, fn));
  CHECK0(batch == 99 && fn == "save.sav");
  CHECK0(!ParseCloudStagedBlobPath("4242/777/blobs/save.sav", acct, app, batch, fn));
}

void TestCloudPathsAccountMetadata() {
  using namespace CloudStorage;
  uint32_t app = 0;
  CHECK0(TryExtractAccountMetadataAppId("4242/0/blobs/Playtime/570.bin", 4242, app));
  CHECK0(app == 570);
  CHECK0(TryExtractAccountMetadataAppId("4242/0/blobs/UserGameStats/730.bin", 4242, app));
  CHECK0(!TryExtractAccountMetadataAppId("4242/0/blobs/Playtime/570.bin", 9999, app));
  CHECK0(!TryExtractAccountMetadataAppId("4242/777/blobs/Playtime/570.bin", 4242, app));
}

void TestCloudPathsHexAndU32() {
  using namespace CloudStorage;
  CHECK0(ShaToHex({0x00, 0xff, 0xab}) == "00ffab");
  CHECK0(ShaToHex({}).empty());
  uint32_t out = 0;
  CHECK0(ParseU32("0", out) && out == 0);
  CHECK0(ParseU32("4294967295", out) && out == 4294967295u);
  CHECK0(!ParseU32("4294967296", out));
  CHECK0(!ParseU32("-1", out));
  CHECK0(!ParseU32("", out));
  CHECK0(!ParseU32("12x", out));
}

void TestCanonicalizeMetadataName() {
  using namespace CloudStorage;
  CHECK0(CanonicalizeInternalMetadataName("Playtime.bin") == ".cloudredirect/Playtime.bin");
  CHECK0(CanonicalizeInternalMetadataName("UserGameStats.bin") == ".cloudredirect/UserGameStats.bin");
  CHECK0(CanonicalizeInternalMetadataName(".cloudredirect/Playtime.bin") == ".cloudredirect/Playtime.bin");
  CHECK0(CanonicalizeInternalMetadataName("cn.vdf") == "cn.vdf");
  CHECK0(CanonicalizeInternalMetadataName("save.sav") == "save.sav");
}

} // namespace

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[size_t(1)] : nullptr;
  auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
  if (run("TestVdfFindSectionAndFields")) TestVdfFindSectionAndFields();
  if (run("TestVdfOffsetsPointAtValue")) TestVdfOffsetsPointAtValue();
  if (run("TestVdfMissingSection")) TestVdfMissingSection();
  if (run("TestVdfValueContainingKeyName")) TestVdfValueContainingKeyName();
  if (run("TestVdfChildren")) TestVdfChildren();
  if (run("TestVdfChildrenMixed")) TestVdfChildrenMixed();
  if (run("TestVdfEarlyStop")) TestVdfEarlyStop();
  if (run("TestVdfCrlf")) TestVdfCrlf();
  if (run("TestVdfBracesInValues")) TestVdfBracesInValues();
  if (run("TestJsonParseBasic")) TestJsonParseBasic();
  if (run("TestJsonStringEscapes")) TestJsonStringEscapes();
  if (run("TestJsonRoundTrip")) TestJsonRoundTrip();
  if (run("TestJsonStringifyNumbers")) TestJsonStringifyNumbers();
  if (run("TestJsonCommentsAndGarbage")) TestJsonCommentsAndGarbage();
  if (run("TestJsonDeepNesting")) TestJsonDeepNesting();
  if (run("TestJsonEqualAndAccess")) TestJsonEqualAndAccess();
  if (run("TestCloudPathsBuildAndParse")) TestCloudPathsBuildAndParse();
  if (run("TestCloudPathsAccountMetadata")) TestCloudPathsAccountMetadata();
  if (run("TestCloudPathsHexAndU32")) TestCloudPathsHexAndU32();
  if (run("TestCanonicalizeMetadataName")) TestCanonicalizeMetadataName();

  if (g_failures == 0) { std::printf("parser_tests: all tests passed\n"); return 0; }
  std::printf("parser_tests: %d failure(s)\n", g_failures);
  return 1;
}
