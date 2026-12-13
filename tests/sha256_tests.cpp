// crypto helpers: SHA-256 / HMAC / hex / base64. Known-answer vectors.
#include "sha256_hmac.h"

#include <cstdio>
#include <cstring>
#include <string>

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

namespace {

void TestSha256Vectors() {
  // FIPS 180-4 examples.
  CHECK(crypto::Sha256Hex("") ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(crypto::Sha256Hex("abc") ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  // 56-byte message: crosses the padding boundary into a second block.
  CHECK(crypto::Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // 1,000,000 x 'a'.
  CHECK(crypto::Sha256Hex(std::string(1000000, 'a')) ==
        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

void TestHmacVectors() {
  // RFC 4231 test case 1: key = 20 x 0x0b, data = "Hi There".
  std::string key(20, '\x0b');
  auto mac = crypto::HmacSha256(key, "Hi There");
  CHECK(crypto::ToHex(mac.data(), mac.size()) ==
        "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  // RFC 4231 test case 2: key = "Jefe".
  auto mac2 = crypto::HmacSha256(std::string("Jefe"), "what do ya want for nothing?");
  CHECK(crypto::ToHex(mac2.data(), mac2.size()) ==
        "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

void TestHexAndBase64() {
  const uint8_t bytes[] = {0x00, 0xff, 0x10};
  CHECK(crypto::ToHex(bytes, sizeof(bytes)) == "00ff10");
  CHECK(crypto::ToHex(bytes, 0).empty());
  // RFC 4648 vectors.
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>(""), 0) == "");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("f"), 1) == "Zg==");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("fo"), 2) == "Zm8=");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("foo"), 3) == "Zm9v");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("foob"), 4) == "Zm9vYg==");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("fooba"), 5) == "Zm9vYmE=");
  CHECK(crypto::Base64Encode(reinterpret_cast<const uint8_t*>("foobar"), 6) == "Zm9vYmFy");
  {
    auto d = crypto::Sha256(std::string("abc"));
    CHECK(crypto::Base64Encode(d.data(), d.size()) == "ungWv48Bz+pBQUDeXa4iI7ADYaOWF3qctBD/YfIAFa0=");
  }
}

} // namespace

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : nullptr;
  auto run = [&](const char* n) { return !filter || std::strstr(n, filter); };
  if (run("TestSha256Vectors")) TestSha256Vectors();
  if (run("TestHmacVectors")) TestHmacVectors();
  if (run("TestHexAndBase64")) TestHexAndBase64();
  if (g_failures == 0) { std::printf("sha256_tests: all tests passed\n"); return 0; }
  std::printf("sha256_tests: %d failure(s)\n", g_failures);
  return 1;
}
