/**
 * (c) 2013 by Mega Limited, Auckland, New Zealand
 *
 * This file is part of MEGAcmd.
 *
 * MEGAcmd is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * @copyright Simplified (2-clause) BSD License.
 *
 * You should have received a copy of the license along with this
 * program.
 */

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "TestUtils.h"
#include "s3_mega_backend.h"
#include "s3_policy.h"
#include "s3_protocol.h"

using namespace megacmd::s3;

namespace {

// Credentials, requests and signatures published in the documentation of AWS Signature V4 for S3
const std::string DOC_ID = "AKIAIOSFODNN7EXAMPLE";
const std::string DOC_SECRET = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY";
const std::string EMPTY_HASH = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
constexpr int64_t DOC_TIME = 1369353600; // 20130524T000000Z

std::optional<AccessKey> docKey(const std::string& id)
{
    if (id != DOC_ID)
    {
        return {};
    }
    AccessKey k;
    k.mId = DOC_ID;
    k.mSecret = DOC_SECRET;
    return k;
}

AuthRequest docGet()
{
    AuthRequest r;
    r.mMethod = "GET";
    r.mRawPath = "/test.txt";
    r.mHeaders = {{"host", "examplebucket.s3.amazonaws.com"}, {"range", "bytes=0-9"}, {"x-amz-content-sha256", EMPTY_HASH}, {"x-amz-date", "20130524T000000Z"},
                  {"authorization", "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20130524/us-east-1/s3/aws4_request,"
                                    "SignedHeaders=host;range;x-amz-content-sha256;x-amz-date,"
                                    "Signature=f0e8bdb87c964420e857bd35b5d6ed310bd44f0170aba48dd91039c6036bdb41"}};
    return r;
}

AuthRequest docPresigned()
{
    AuthRequest r;
    r.mMethod = "GET";
    r.mRawPath = "/test.txt";
    r.mHeaders = {{"host", "examplebucket.s3.amazonaws.com"}};
    r.mQuery = parseQuery("X-Amz-Algorithm=AWS4-HMAC-SHA256&X-Amz-Credential=AKIAIOSFODNN7EXAMPLE%2F20130524%2Fus-east-1%2Fs3%2Faws4_request"
                          "&X-Amz-Date=20130524T000000Z&X-Amz-Expires=86400&X-Amz-SignedHeaders=host"
                          "&X-Amz-Signature=aeeed9bbccd4d02ee5c0109b86d86835f995330da4c265957d157751f604d404");
    return r;
}

std::string errorCode(const std::function<void()>& f)
{
    try
    {
        f();
    }
    catch (const S3Error& e)
    {
        return e.mCode;
    }
    return "";
}

std::string authError(const AuthRequest& r, int64_t now = DOC_TIME)
{
    return errorCode([&] { authenticate(r, docKey, now); });
}

std::string digest(const std::string& name, const std::string& data)
{
    auto d = Digest::create(name);
    d->update(data.data(), data.size());
    return hexEncode(d->final());
}

} // namespace

TEST(S3ProtocolTest, headerSignature)
{
    EXPECT_EQ(authError(docGet()), "");

    auto r = docGet();
    r.mRawPath = "/test2.txt";
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
    r = docGet();
    r.mHeaders["range"] = "bytes=0-10";
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
    r = docGet();
    r.mMethod = "DELETE";
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
    r = docGet();
    r.mHeaders.erase("authorization");
    EXPECT_EQ(authError(r), "AccessDenied");
    r = docGet();
    r.mHeaders["x-amz-copy-source"] = "/other/key"; // injected
    EXPECT_EQ(authError(r), "AccessDenied");
    EXPECT_EQ(errorCode([] { authenticate(docGet(), [](const std::string&) { return std::nullopt; }, DOC_TIME); }), "InvalidAccessKeyId");
}

TEST(S3ProtocolTest, signatureTime)
{
    EXPECT_EQ(authError(docGet(), DOC_TIME + 899), "");
    EXPECT_EQ(authError(docGet(), DOC_TIME + 901), "RequestTimeTooSkewed");
    EXPECT_EQ(authError(docGet(), DOC_TIME - 901), "RequestTimeTooSkewed");
}

TEST(S3ProtocolTest, presignedUrl)
{
    EXPECT_EQ(authError(docPresigned()), "");
    EXPECT_EQ(authError(docPresigned(), DOC_TIME + 86400), "");
    EXPECT_EQ(authError(docPresigned(), DOC_TIME + 86401), "AccessDenied");

    auto r = docPresigned();
    r.mMethod = "PUT";
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
    r = docPresigned();
    for (auto& [k, v] : r.mQuery)
    {
        if (k == "X-Amz-Expires") v = "604800";
    }
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
    r = docPresigned();
    r.mQuery.emplace_back("response-content-type", "text/html");
    EXPECT_EQ(authError(r), "SignatureDoesNotMatch");
}

TEST(S3ProtocolTest, signedChunks)
{
    // The chunked upload example of the documentation: 65 KiB of 'a' in chunks of 64 KiB
    PayloadAuth auth;
    auth.mMode = PayloadAuth::Mode::CHUNKED_SIGNED;
    auth.mSigningKey = deriveSigningKey(DOC_SECRET, "20130524", "us-east-1");
    auth.mSeedSignature = "4f232c4386841ef735655705268965c44a0e4690baa4adea153f7db9fa80a0a9";
    auth.mAmzDate = "20130524T000000Z";
    auth.mScope = "20130524/us-east-1/s3/aws4_request";
    const std::string body =
        "10000;chunk-signature=ad80c730a21e5b8d04586a2213dd63b9a0e99e0e2307b0ade35a65485a288648\r\n" + std::string(65536, 'a') + "\r\n"
        "400;chunk-signature=0055627c9e194cb4542bae2aa5492e3c1575bbb81b612b7d234b86a503ef5497\r\n" + std::string(1024, 'a') + "\r\n"
        "0;chunk-signature=b6c6ea8a5354eaf15b3cb7646744f4275b71ea724fed81ceb9323e279d449df9\r\n\r\n";

    const auto decode = [&auth](const std::string& data, size_t step) {
        std::string out;
        AwsChunkedDecoder d(auth, false, [&out](const char* p, size_t n) { out.append(p, n); });
        for (size_t i = 0; i < data.size(); i += step)
        {
            d.feed(data.data() + i, std::min(step, data.size() - i));
        }
        d.finish();
        return out;
    };
    for (size_t step : {size_t{1}, size_t{7}, size_t{65536}, body.size()})
    {
        EXPECT_EQ(decode(body, step), std::string(66560, 'a')) << step;
    }

    std::string tampered = body;
    tampered[1000] = 'b';
    EXPECT_EQ(errorCode([&] { decode(tampered, 4096); }), "SignatureDoesNotMatch");
    // Without the last chunk the object would be silently truncated
    EXPECT_EQ(errorCode([&] { decode(body.substr(0, body.find("0;chunk-signature=b6")), 4096); }), "IncompleteBody");
}

TEST(S3ProtocolTest, unsignedChunksWithTrailer)
{
    PayloadAuth auth;
    auth.mMode = PayloadAuth::Mode::CHUNKED_UNSIGNED;
    std::string out;
    AwsChunkedDecoder d(auth, true, [&out](const char* p, size_t n) { out.append(p, n); });
    const std::string body = "5\r\nhello\r\n6\r\n world\r\n0\r\nx-amz-checksum-crc32:DUoRhQ==\r\n\r\n";
    d.feed(body.data(), body.size());
    d.finish();
    EXPECT_EQ(out, "hello world");
    EXPECT_EQ(d.trailers().at("x-amz-checksum-crc32"), "DUoRhQ==");
}

TEST(S3ProtocolTest, digests)
{
    // Check values of the CRC catalogue
    EXPECT_EQ(digest("crc32", "123456789"), "cbf43926");
    EXPECT_EQ(digest("crc32c", "123456789"), "e3069283");
    EXPECT_EQ(digest("crc64nvme", "123456789"), "ae8b14860a799888");
    EXPECT_EQ(digest("md5", ""), "d41d8cd98f00b204e9800998ecf8427e");
    EXPECT_EQ(digest("sha1", "abc"), "a9993e364706816aba3e25717850c26c9cd0d89d");
    EXPECT_EQ(digest("sha256", ""), EMPTY_HASH);
    EXPECT_EQ(Digest::create("crc128"), nullptr);
}

TEST(S3ProtocolTest, uri)
{
    EXPECT_EQ(uriEncode("a b/ñ+~"), "a%20b%2F%C3%B1%2B~");
    EXPECT_EQ(uriEncode("a b/c", false), "a%20b/c");
    EXPECT_EQ(uriDecode("a%20b%2f+"), "a b/+");
    for (const char* bad : {"%", "%4", "a%", "a%4", "%zz", "%4z"})
    {
        EXPECT_EQ(errorCode([&] { uriDecode(bad); }), "InvalidURI") << bad;
    }
    EXPECT_EQ(uriDecode("%41"), "A");
}

TEST(S3ProtocolTest, xml)
{
    const auto xml = parseXml("\xEF\xBB\xBF<?xml version=\"1.0\"?>\n<Delete xmlns=\"a>b\" x = '1'>\n <Object><Key>a&amp;b&#x20;&#241;</Key></Object><Quiet/><Object >\t<Key> c </Key></Object >\n</Delete>\n");
    EXPECT_EQ(xml.mName, "Delete");
    ASSERT_EQ(xml.mChildren.size(), 3u);
    EXPECT_EQ(xml.mChildren[0].mChildren.at(0).mText, "a&b \xC3\xB1");
    EXPECT_EQ(xml.mChildren[1].mName, "Quiet");
    EXPECT_EQ(xml.mChildren[2].mChildren.at(0).mText, " c ");
    for (const std::string bad : {"", "a", "<a>", "<a></b>", "<a><b></a></b>", "<a/><b/>", "<a>x<b/></a>", "<a>&nope;</a>", "<!-- c --><a/>", "<a><!-- c --></a>",
                                  "<a><![CDATA[x]]></a>", "<!DOCTYPE a><a/>", "<a b></a>", "<a b=\"1></a>", "<a b=\"1\"c=\"2\"/>", "< a/>", "<a/", "<a></a", "<?xml <a/>"})
    {
        EXPECT_EQ(errorCode([&] { parseXml(bad); }), "MalformedXML") << bad;
    }
    std::string deep;
    for (int k = 0; k < 100000; ++k) deep += "<a>";
    EXPECT_EQ(errorCode([&] { parseXml(deep); }), "MalformedXML");
    EXPECT_EQ(xmlEscape("<a&\"b\">"), "&lt;a&amp;&quot;b&quot;&gt;");
}

TEST(S3ProtocolTest, keys)
{
    EXPECT_THAT(splitKey("a/b/c.txt"), testing::ElementsAre("a", "b", "c.txt"));
    EXPECT_THAT(splitKey("a/"), testing::ElementsAre("a", ""));
    for (const char* bad : {"/a", "a//b", "/", "..", "a/../b", "./a", "a/.."})
    {
        EXPECT_EQ(errorCode([&] { splitKey(bad); }), "InvalidArgument") << bad;
    }
    EXPECT_EQ(errorCode([] { splitKey(std::string(1025, 'a')); }), "KeyTooLongError");
}

TEST(S3ProtocolTest, bucketNames)
{
    for (const char* good : {"abc", "my-bucket.1"}) EXPECT_TRUE(isValidBucketName(good)) << good;
    for (const char* bad : {"ab", "ABC", "-abc", "abc-", "a..b", "a b", "a/b", "a:b", "a;b", "a,b", "a_b"}) EXPECT_FALSE(isValidBucketName(bad)) << bad;
}

TEST(S3ProtocolTest, ranges)
{
    const auto check = [](const std::string& h, int64_t start, int64_t length) {
        const auto r = parseRange(h, 100);
        ASSERT_TRUE(r) << h;
        EXPECT_EQ(r->mStart, start) << h;
        EXPECT_EQ(r->mLength, length) << h;
    };
    check("bytes=0-9", 0, 10);
    check("bytes=90-", 90, 10);
    check("bytes=90-1000", 90, 10);
    check("bytes=-5", 95, 5);
    check("bytes=-1000", 0, 100);
    for (const char* ignored : {"bytes=5-4", "bytes=a-b", "bytes=-", "bytes=0-1,3-4", "items=0-1"}) EXPECT_FALSE(parseRange(ignored, 100)) << ignored;
    for (const char* bad : {"bytes=100-", "bytes=-0"}) EXPECT_EQ(errorCode([&] { parseRange(bad, 100); }), "InvalidRange") << bad;
    EXPECT_EQ(errorCode([] { parseRange("bytes=0-", 0); }), "InvalidRange");
}

TEST(S3ProtocolTest, dates)
{
    EXPECT_EQ(httpDate(DOC_TIME), "Fri, 24 May 2013 00:00:00 GMT");
    EXPECT_EQ(isoDate(DOC_TIME), "2013-05-24T00:00:00.000Z");
    EXPECT_EQ(parseHttpDate("Fri, 24 May 2013 00:00:00 GMT"), DOC_TIME);
    EXPECT_EQ(parseHttpDate("yesterday"), std::nullopt);
}

TEST(S3ProtocolTest, accessKeySerialization)
{
    const auto key = AccessKey::generate("cdn", true, {"photos", "videos"});
    const auto copy = AccessKey::deserialize(key.serialize());
    ASSERT_TRUE(copy);
    EXPECT_EQ(copy->mId, key.mId);
    EXPECT_EQ(copy->mSecret, key.mSecret);
    EXPECT_TRUE(copy->mReadOnly);
    EXPECT_TRUE(copy->allowsBucket("photos"));
    EXPECT_FALSE(copy->allowsBucket("backups"));

    AccessKey none = key;
    none.mBuckets.clear();
    none.mNoBuckets = true;
    EXPECT_FALSE(AccessKey::deserialize(none.serialize())->allowsBucket("photos"));

    // Damaged entries must not become more powerful keys
    for (const char* bad : {"", "a:b:c:ro", "a:b:c:ro:", "a:b:c::x", "a:b:c:rw:,", "a:b::rw:*", "a::c:rw:*"})
    {
        EXPECT_FALSE(AccessKey::deserialize(bad)) << bad;
    }
}

TEST(S3ProtocolTest, normalizedKeys)
{
    EXPECT_EQ(normalizeKey("a/\xC3\xA9"), "a/\xC3\xA9");
    EXPECT_EQ(normalizeKey("a/e\xCC\x81"), "a/\xC3\xA9");
    EXPECT_EQ(normalizeKey("\xE2\x84\xAA"), "K"); // Kelvin sign
    EXPECT_EQ(normalizeKey(""), "");
    for (const std::string& bad : {std::string("a\xFF"), std::string("a\xC3"), std::string("a\0b", 3)})
    {
        EXPECT_EQ(errorCode([&] { normalizeKey(bad); }), "InvalidArgument");
    }
}

TEST(S3ProtocolTest, objectHeaders)
{
    for (const char* good : {"content-type", "x-amz-meta-a", "x-amz-meta-a_b.c-1"})
        EXPECT_TRUE(isObjectHeader(good)) << good;
    for (const char* bad : {"", "content-length", "transfer-encoding", "set-cookie", "x-amz-meta-", "x-amz-meta-a\r\nb", "x-amz-meta-a:b", "x-amz-meta-a b", "Content-Type"})
        EXPECT_FALSE(isObjectHeader(bad)) << bad;
}

TEST(S3ProtocolTest, wildcards)
{
    for (const auto& [pattern, text] : std::vector<std::pair<std::string, std::string>>{{"*", ""}, {"a*c", "abbc"}, {"a*c", "ac"}, {"a?c", "abc"}, {"*ab", "aab"}, {"a/*", "a/b/c"}, {"a?c", "a\xC3\xB1""c"}, {"*?", "\xC3\xB1"}})
        EXPECT_TRUE(wildcardMatch(pattern, text)) << pattern << " " << text;
    for (const auto& [pattern, text] : std::vector<std::pair<std::string, std::string>>{{"", "a"}, {"a", ""}, {"a?c", "ac"}, {"a*c", "abcd"}, {"a/*", "a"}, {"a/*", "ab/c"}, {"??", "\xC3\xB1"}})
        EXPECT_FALSE(wildcardMatch(pattern, text)) << pattern << " " << text;
}

TEST(S3ProtocolTest, policies)
{
    using Decision = Policy::Decision;
    const auto exists = [](const std::string& n) { return n == "cdn" || n == "app"; };
    const auto statement = [](const std::string& effect, const std::string& principal, const std::string& action, const std::string& resource, const std::string& extra = "") {
        return R"({"Effect":")" + effect + R"(","Principal":{"AWS":)" + principal + R"(},"Action":)" + action + R"(,"Resource":)" + resource + extra + "}";
    };
    const auto parse = [&exists](const std::string& statements) {
        return Policy::parse(R"({"Version":"2012-10-17","Statement":)" + statements + "}", "photos", exists);
    };
    const std::string all = R"("arn:aws:s3:::photos/*")";
    AccessKey cdn, app;
    cdn.mId = "ID1"; cdn.mLabel = "cdn";
    app.mId = "ID2"; app.mLabel = "app";

    const Policy p = parse("[" + statement("Allow", R"(["cdn", "arn:aws:iam::123:user/app"])", R"(["s3:Get*", "S3:PUTOBJECT"])", all) + ","
                           + statement("Deny", "\"app\"", "\"s3:*\"", R"("arn:aws:s3:::photos/private/*")") + "]");
    EXPECT_EQ(p.evaluate(cdn, "s3:GetObject", "photos/a"), Decision::ALLOW);
    EXPECT_EQ(p.evaluate(cdn, "s3:PutObject", "photos/private/a"), Decision::ALLOW);
    EXPECT_EQ(p.evaluate(app, "s3:GetObject", "photos/a"), Decision::ALLOW);
    EXPECT_EQ(p.evaluate(app, "s3:GetObject", "photos/private/a"), Decision::DENY);
    EXPECT_EQ(p.evaluate(cdn, "s3:DeleteObject", "photos/a"), Decision::NONE);
    EXPECT_EQ(p.evaluate(cdn, "s3:ListBucket", "photos"), Decision::NONE);

    const std::string ok = statement("Allow", "\"cdn\"", "\"s3:GetObject\"", all);
    EXPECT_EQ(errorCode([&] { parse(ok); }), "");
    for (const std::string& bad : {
             std::string("[]"), std::string("1"), ok + ok, "[" + ok + ",", std::string("[\"a\"]"),
             statement("allow", "\"cdn\"", "\"s3:*\"", all), statement("Deny", "\"typo\"", "\"s3:*\"", all),
             statement("Allow", "\"*\"", "\"s3:*\"", all), statement("Allow", "[]", "\"s3:*\"", all),
             statement("Allow", "\"cdn\"", "\"iam:*\"", all), statement("Allow", "\"cdn\"", "\"s3:*\"", R"("arn:aws:s3:::photos2/*")"),
             statement("Allow", "\"cdn\"", "\"s3:*\"", "\"*\""),
             statement("Deny", "\"cdn\"", "\"s3:GetObjects\"", all), statement("Allow", "\"cdn\"", "\"s3:PutBucketPolicy\"", all),
             statement("Deny", "\"cdn\"", "\"s3:*\"", R"("arn:aws:s3:::photos/${aws:username}/*")"),
             statement("Deny", "\"cdn\"", "\"s3:*\"", "\"arn:aws:s3:::photos/\xFF\""),
             statement("Allow", "\"cdn\"", "\"s3:*\"", all, R"(,"Condition":{"IpAddress":{"aws:SourceIp":"10.0.0.0/8"}})"),
             statement("Allow", "\"cdn\"", "\"s3:*\"", all, R"(,"Effect":"Deny")"),
             std::string(R"({"Effect":"Allow","Principal":"*","Action":"s3:*","Resource":)") + all + "}"})
    {
        EXPECT_EQ(errorCode([&] { parse(bad); }), "MalformedPolicy") << bad;
    }
    EXPECT_EQ(errorCode([&] { Policy::parse(std::string(1000, '['), "photos", exists); }), "MalformedPolicy");
}

TEST(S3ProtocolTest, nodeAttribute)
{
    const ObjectHeaders headers{{"content-type", "text/plain; charset=utf-8"}, {"x-amz-meta-a", "1&2=3 \"ñ\""}};
    const std::string attribute = MegaBackend::encodeAttribute("AbCdEfGh", "0123-2", headers);
    std::string etag;
    ObjectHeaders decoded;
    ASSERT_TRUE(MegaBackend::decodeAttribute(attribute, "AbCdEfGh", etag, decoded));
    EXPECT_EQ(etag, "0123-2");
    EXPECT_EQ(decoded, headers);
    // Other clients can write anything there, but it must not become a header
    const std::string evil = "AbCdEfGh&e&content-length=1&x%0D%0Aset-cookie=1&x-amz-meta-ok=1";
    ASSERT_TRUE(MegaBackend::decodeAttribute(evil, "AbCdEfGh", etag, decoded));
    EXPECT_EQ(decoded, (ObjectHeaders{{"x-amz-meta-ok", "1"}}));
    // A new version made by another client inherits the attribute, but not the contents
    EXPECT_FALSE(MegaBackend::decodeAttribute(attribute, "other", etag, decoded));
}
