#include "sigv4.h"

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

#define CHECK_EQ(actual, expected)                                          \
    do {                                                                    \
        const std::string a_ = (actual), e_ = (expected);                    \
        if (a_ != e_) {                                                      \
            std::printf("FAIL %s:%d\n  actual:   [%s]\n  expected: [%s]\n",  \
                        __FILE__, __LINE__, a_.c_str(), e_.c_str());          \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

namespace {

const char* kEmptyHash =
    "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

sigv4::SignInput BaseInput() {
    sigv4::SignInput in;
    in.method = "GET";
    in.canonicalUri = "/test.txt";
    in.canonicalQuery.clear();
    in.headers = {
        {"host", "examplebucket.s3.amazonaws.com"},
        {"range", "bytes=0-9"},
        {"x-amz-content-sha256", kEmptyHash},
        {"x-amz-date", "20130524T000000Z"},
    };
    in.payloadHash = kEmptyHash;
    in.region = "us-east-1";
    in.service = "s3";
    in.accessKey = "AKIDEXAMPLE";
    in.secretKey = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";
    in.amzDate = "20130524T000000Z";
    in.dateStamp = "20130524";
    return in;
}

// Canonical request layout is fixed by the SigV4 spec.
void TestCanonicalRequest() {
    auto r = sigv4::Sign(BaseInput());
    CHECK_EQ(r.signedHeaders, "host;range;x-amz-content-sha256;x-amz-date");
    CHECK_EQ(r.canonicalRequest,
             std::string("GET\n/test.txt\n\n") +
                 "host:examplebucket.s3.amazonaws.com\n"
                 "range:bytes=0-9\n"
                 "x-amz-content-sha256:" + kEmptyHash + "\n"
                 "x-amz-date:20130524T000000Z\n"
                 "\n"
                 "host;range;x-amz-content-sha256;x-amz-date\n" + kEmptyHash);
    CHECK_EQ(r.stringToSign.substr(0, 17), "AWS4-HMAC-SHA256\n");
    CHECK(r.stringToSign.find("20130524/us-east-1/s3/aws4_request") !=
          std::string::npos);
}

// Pins the current output. A change here means the signature sent to the
// provider changed -- verify against a real endpoint before accepting it.
void TestSignatureGolden() {
    auto r = sigv4::Sign(BaseInput());
    // Canonical request hash 7344ae5b... and this signature both match an
    // independent implementation written from the SigV4 spec.
    CHECK_EQ(r.signature,
             "67fe34c8530db585abddc51067328adfedb6e42487d2566dc7d927d6e2722900");
    CHECK_EQ(r.authorization,
             "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20130524/us-east-1/s3/"
             "aws4_request, SignedHeaders=host;range;x-amz-content-sha256;"
             "x-amz-date, Signature=" + r.signature);
}

// Header names lose case, values lose surrounding and repeated spaces, and the
// result must not depend on the caller's ordering.
void TestHeaderNormalization() {
    sigv4::SignInput in = BaseInput();
    in.headers = {
        {"X-Amz-Date", " 20130524T000000Z "},
        {"RANGE", "bytes=0-9"},
        {"Host", "examplebucket.s3.amazonaws.com"},
        {"X-AMZ-CONTENT-SHA256", kEmptyHash},
    };
    auto a = sigv4::Sign(in);

    auto b = sigv4::Sign(BaseInput());
    CHECK_EQ(a.canonicalRequest, b.canonicalRequest);
    CHECK_EQ(a.signature, b.signature);

    sigv4::SignInput spaced = BaseInput();
    spaced.headers[0].value = "  examplebucket.s3.amazonaws.com  ";
    spaced.headers[1].value = "bytes=0-9";
    auto c = sigv4::Sign(spaced);
    CHECK_EQ(c.signature, b.signature);

    sigv4::SignInput inner = BaseInput();
    inner.headers[0].value = "examplebucket.s3.amazonaws.com   x";
    auto d = sigv4::Sign(inner);
    // Internal runs collapse to a single space, not to nothing.
    CHECK(d.canonicalRequest.find("host:examplebucket.s3.amazonaws.com x\n") !=
          std::string::npos);
}

void TestTimeFormatting() {
    std::string amz, ds;
    sigv4::FormatSigV4Time(1369353600, amz, ds);
    CHECK_EQ(amz, "20130524T000000Z");
    CHECK_EQ(ds, "20130524");

    sigv4::FormatSigV4Time(0, amz, ds);
    CHECK_EQ(amz, "19700101T000000Z");
    CHECK_EQ(ds, "19700101");
}

} // namespace

int main() {
    TestCanonicalRequest();
    TestSignatureGolden();
    TestHeaderNormalization();
    TestTimeFormatting();

    if (g_failures == 0) {
        std::printf("sigv4_tests: all tests passed\n");
        return 0;
    }
    std::printf("sigv4_tests: %d failure(s)\n", g_failures);
    return 1;
}
