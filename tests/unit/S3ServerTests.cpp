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

#ifndef _WIN32 // for the sockets of the client

#include <atomic>
#include <functional>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <random>
#include <thread>

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "S3MemoryBackend.h"
#include "TestUtils.h"
#include "s3_server.h"

using namespace megacmd::s3;
using testing::ElementsAre;
using testing::HasSubstr;
using testing::Not;

namespace {

struct Response
{
    int mStatus = 0;
    std::string mHead;
    std::string mBody;
};

std::string md5(const std::string& data)
{
    auto d = Digest::create("md5");
    d->update(data.data(), data.size());
    return d->final();
}

// Contents of the elements with that name, wherever they are
std::vector<std::string> xmlElements(const std::string& xml, const std::string& name)
{
    std::vector<std::string> out;
    const std::function<void(const XmlElement&)> visit = [&](const XmlElement& e) {
        if (e.mName == name) out.push_back(e.mText);
        for (const auto& child : e.mChildren) visit(child);
    };
    visit(parseXml(xml));
    return out;
}

class S3ServerTest : public testing::Test
{
protected:
    std::filesystem::path mSpool = std::filesystem::temp_directory_path() / ("megacmd-s3-test-" + randomString(12, "abcdefghij"));
    std::shared_ptr<S3MemoryBackend> mBackend = std::make_shared<S3MemoryBackend>(std::set<std::string>{"r1", "r2", "r3"});
    std::unique_ptr<Server> mServer;
    AccessKey mAdmin = AccessKey::generate("admin", false, {});
    AccessKey mReader = AccessKey::generate("cdn", true, {"photos"});
    AccessKey mWriter = AccessKey::generate("app", false, {"photos"});

    void SetUp() override
    {
        ServerOptions options;
        options.mPort = 0;
        options.mSpoolDir = mSpool;
        options.mIdleTimeoutSeconds = 5;
        mServer = std::make_unique<Server>(mBackend, options);
        mServer->setBuckets({{"photos", {"r1", false}}, {"backups", {"r2", false}}, {"frozen", {"r3", true}}, {"gone", {"r4", false}}});
        mServer->setKeys({mAdmin, mReader, mWriter});
        std::string error;
        ASSERT_TRUE(mServer->start(error)) << error;
    }

    void TearDown() override
    {
        mServer.reset();
        std::error_code ec;
        std::filesystem::remove_all(mSpool, ec);
    }

    Response raw(const std::string& data) const
    {
        const int fd = socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<uint16_t>(mServer->port()));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        Response r;
        if (!connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)))
        {
            for (size_t sent = 0; sent < data.size();)
            {
                const ssize_t n = send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
                if (n <= 0) break;
                sent += static_cast<size_t>(n);
            }
            std::string all;
            char buffer[65536];
            for (ssize_t n; (n = recv(fd, buffer, sizeof(buffer), 0)) > 0;)
            {
                all.append(buffer, static_cast<size_t>(n));
            }
            const size_t end = all.find("\r\n\r\n");
            if (end != std::string::npos)
            {
                r.mStatus = std::stoi(all.substr(9, 3));
                r.mHead = all.substr(0, end + 2);
                r.mBody = all.substr(end + 4);
            }
        }
        close(fd);
        return r;
    }

    // target: path and query, encoded
    std::string sign(const AccessKey& key, const std::string& method, const std::string& target, const std::string& body, Headers headers) const
    {
        const std::time_t t = std::time(nullptr);
        char date[32];
        std::strftime(date, sizeof(date), "%Y%m%dT%H%M%SZ", std::gmtime(&t));
        AuthRequest r;
        r.mMethod = method;
        r.mRawPath = target.substr(0, target.find('?'));
        r.mQuery = target.find('?') == std::string::npos ? Query() : parseQuery(target.substr(target.find('?') + 1));
        headers["host"] = "localhost";
        headers["x-amz-date"] = date;
        headers.emplace("x-amz-content-sha256", hexEncode(sha256(body)));
        r.mHeaders = headers;
        std::vector<std::string> names;
        std::string joined;
        for (const auto& [name, value] : headers)
        {
            names.push_back(name);
            joined += (joined.empty() ? "" : ";") + name;
        }
        const std::string day = std::string(date).substr(0, 8), scope = day + "/eu/s3/aws4_request";
        const std::string toSign = "AWS4-HMAC-SHA256\n" + std::string(date) + "\n" + scope + "\n"
                                   + hexEncode(sha256(canonicalRequest(r, names, headers["x-amz-content-sha256"])));
        std::string out = method + " " + target + " HTTP/1.1\r\n";
        for (const auto& [name, value] : headers)
        {
            out += name + ": " + value + "\r\n";
        }
        out += "authorization: AWS4-HMAC-SHA256 Credential=" + key.mId + "/" + scope + ", SignedHeaders=" + joined
               + ", Signature=" + hexEncode(hmacSha256(deriveSigningKey(key.mSecret, day, "eu"), toSign)) + "\r\n";
        return out + "connection: close\r\ncontent-length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    Response request(const AccessKey& key, const std::string& method, const std::string& target, const std::string& body = {}, const Headers& headers = {}) const
    {
        return raw(sign(key, method, target, body, headers));
    }

    static std::string element(const Response& r, const std::string& tag)
    {
        const auto all = xmlElements(r.mBody, tag);
        return all.empty() ? "" : all[0];
    }
};

} // namespace

TEST_F(S3ServerTest, putGetHeadDelete)
{
    const auto put = request(mAdmin, "PUT", "/photos/a/b%20%2B%C3%B1.txt", "hello", {{"content-type", "text/plain"}, {"x-amz-meta-color", "blue"}});
    EXPECT_EQ(put.mStatus, 200) << put.mBody;
    EXPECT_THAT(put.mHead, HasSubstr("ETag: \"5d41402abc4b2a76b9719d911017c592\""));

    const auto get = request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt");
    EXPECT_EQ(get.mStatus, 200);
    EXPECT_EQ(get.mBody, "hello");
    EXPECT_THAT(get.mHead, HasSubstr("Content-Type: text/plain\r\n"));
    EXPECT_THAT(get.mHead, HasSubstr("x-amz-meta-color: blue\r\n"));

    const auto head = request(mAdmin, "HEAD", "/photos/a/b%20%2B%C3%B1.txt");
    EXPECT_EQ(head.mStatus, 200);
    EXPECT_EQ(head.mBody, "");
    EXPECT_THAT(head.mHead, HasSubstr("Content-Length: 5\r\n"));

    const auto range = request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt", "", {{"range", "bytes=1-2"}});
    EXPECT_EQ(range.mStatus, 206);
    EXPECT_EQ(range.mBody, "el");
    EXPECT_THAT(range.mHead, HasSubstr("Content-Range: bytes 1-2/5\r\n"));
    EXPECT_EQ(request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt", "", {{"range", "bytes=5-"}}).mStatus, 416);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt", "", {{"if-none-match", "\"5d41402abc4b2a76b9719d911017c592\""}}).mStatus, 304);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt", "", {{"if-match", "\"nope\""}}).mStatus, 412);

    EXPECT_EQ(request(mAdmin, "DELETE", "/photos/a/b%20%2B%C3%B1.txt").mStatus, 204);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/a/b%20%2B%C3%B1.txt").mStatus, 404);
    EXPECT_EQ(request(mAdmin, "DELETE", "/photos/a/b%20%2B%C3%B1.txt").mStatus, 204);
}

TEST_F(S3ServerTest, scopes)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/k", "1").mStatus, 200);
    ASSERT_EQ(request(mAdmin, "PUT", "/backups/k", "secret").mStatus, 200);

    G_SUBTEST << "Read only key";
    EXPECT_EQ(request(mReader, "GET", "/photos/k").mStatus, 200);
    EXPECT_EQ(request(mReader, "PUT", "/photos/k", "2").mStatus, 403);
    EXPECT_EQ(request(mReader, "DELETE", "/photos/k").mStatus, 403);
    EXPECT_EQ(request(mReader, "POST", "/photos/k?uploads").mStatus, 403);
    EXPECT_EQ(request(mReader, "POST", "/photos?delete", "<Delete><Object><Key>k</Key></Object></Delete>").mStatus, 403);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/k").mBody, "1");

    G_SUBTEST << "Other buckets";
    for (const auto& key : {mReader, mWriter})
    {
        EXPECT_EQ(request(key, "GET", "/backups/k").mStatus, 403);
        EXPECT_EQ(request(key, "GET", "/backups").mStatus, 403);
        EXPECT_EQ(request(key, "HEAD", "/backups").mStatus, 403);
        EXPECT_EQ(request(key, "GET", "/nonexistent").mStatus, 403); // same as an existing one
        const auto list = request(key, "GET", "/");
        EXPECT_THAT(xmlElements(list.mBody, "Name"), ElementsAre("photos"));
    }
    const auto copy = request(mWriter, "PUT", "/photos/stolen", "", {{"x-amz-copy-source", "/backups/k"}});
    EXPECT_EQ(copy.mStatus, 403);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/stolen").mStatus, 404);

    G_SUBTEST << "Read only bucket";
    EXPECT_EQ(request(mAdmin, "PUT", "/frozen/k", "1").mStatus, 403);
    EXPECT_EQ(request(mAdmin, "GET", "/frozen").mStatus, 200);

    G_SUBTEST << "Revoked key";
    mServer->setKeys({mAdmin});
    EXPECT_EQ(element(request(mReader, "GET", "/photos/k"), "Code"), "InvalidAccessKeyId");
}

TEST_F(S3ServerTest, bucketPolicies)
{
    AccessKey guest = AccessKey::generate("guest", false, {});
    guest.mNoBuckets = true;
    mServer->setKeys({mAdmin, mReader, mWriter, guest});
    Server::Policies saved;
    mServer->setPolicies({}, [&saved](const Server::Policies& p) { saved = p; });
    for (const std::string key : {"in/a", "in/b", "out"})
    {
        ASSERT_EQ(request(mAdmin, "PUT", "/photos/" + key, key).mStatus, 200);
    }
    const auto policy = [](const std::string& effect, const std::string& principal, const std::string& actions, const std::string& resource) {
        return R"({"Statement":[{"Effect":")" + effect + R"(","Principal":{"AWS":")" + principal + R"("},"Action":)" + actions + R"(,"Resource":"arn:aws:s3:::photos)" + resource + "\"}]}";
    };

    G_SUBTEST << "Who can change them";
    EXPECT_EQ(request(guest, "GET", "/photos/in/a").mStatus, 403);
    const std::string grant = policy("Allow", "guest", R"(["s3:GetObject","s3:DeleteObject"])", "/in/*");
    for (const auto& key : {mReader, mWriter, guest})
    {
        EXPECT_EQ(request(key, "PUT", "/photos?policy", grant).mStatus, 403);
        EXPECT_EQ(request(key, "GET", "/photos?policy").mStatus, 403);
        EXPECT_EQ(request(key, "DELETE", "/photos?policy").mStatus, 403);
    }
    EXPECT_EQ(element(request(mAdmin, "GET", "/photos?policy"), "Code"), "NoSuchBucketPolicy");
    EXPECT_EQ(element(request(mAdmin, "PUT", "/photos?policy", "{}"), "Code"), "MalformedPolicy");
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", grant).mStatus, 204);
    EXPECT_EQ(request(mAdmin, "GET", "/photos?policy").mBody, grant);
    EXPECT_EQ(saved["photos"], grant);

    G_SUBTEST << "Allow";
    EXPECT_EQ(request(guest, "GET", "/photos/in/a").mBody, "in/a");
    EXPECT_EQ(request(guest, "GET", "/photos/out").mStatus, 403);
    EXPECT_EQ(request(guest, "GET", "/photos").mStatus, 403);
    EXPECT_EQ(request(guest, "PUT", "/photos/in/a", "x").mStatus, 403);
    EXPECT_EQ(request(guest, "GET", "/backups/in/a").mStatus, 403);
    const auto deleted = request(guest, "POST", "/photos?delete", "<Delete><Object><Key>in/b</Key></Object><Object><Key>out</Key></Object></Delete>");
    EXPECT_THAT(deleted.mBody, HasSubstr("<Deleted><Key>in/b</Key></Deleted><Error><Key>out</Key><Code>AccessDenied</Code>"));
    EXPECT_EQ(request(mAdmin, "GET", "/photos/out").mStatus, 200);

    G_SUBTEST << "Read only prevails";
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", policy("Allow", "cdn", "\"s3:*\"", "/*")).mStatus, 204);
    EXPECT_EQ(request(mReader, "PUT", "/photos/out", "x").mStatus, 403);
    EXPECT_EQ(request(mReader, "DELETE", "/photos/out").mStatus, 403);

    G_SUBTEST << "Deny";
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", policy("Deny", "app", "\"s3:GetObject\"", "/in/*")).mStatus, 204);
    EXPECT_EQ(request(mWriter, "GET", "/photos/in/a").mStatus, 403);
    EXPECT_EQ(request(mWriter, "PUT", "/photos/copy", "", {{"x-amz-copy-source", "/photos/in/a"}}).mStatus, 403);
    EXPECT_EQ(request(mWriter, "GET", "/photos/out").mStatus, 200);
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", policy("Deny", "admin", "\"*\"", "/*")).mStatus, 204);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/out").mStatus, 403);
    EXPECT_EQ(request(mAdmin, "DELETE", "/photos?policy").mStatus, 204); // it can still be fixed
    EXPECT_EQ(request(mAdmin, "GET", "/photos/out").mStatus, 200);

    G_SUBTEST << "Policies cannot give the right to change policies";
    const std::string everything = R"({"Statement":[{"Effect":"Allow","Principal":{"AWS":"guest"},"Action":"s3:*","Resource":["arn:aws:s3:::photos","arn:aws:s3:::photos/*"]},)"
                                   R"({"Effect":"Deny","Principal":{"AWS":"guest"},"Action":"s3:*","Resource":"arn:aws:s3:::photos/privéK/*"}]})";
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", everything).mStatus, 204);
    EXPECT_EQ(request(guest, "PUT", "/photos/out", "x").mStatus, 200);
    EXPECT_EQ(request(guest, "GET", "/photos?policy").mStatus, 403);
    EXPECT_EQ(request(guest, "PUT", "/photos?policy", grant).mStatus, 403);
    EXPECT_EQ(request(guest, "DELETE", "/photos?policy").mStatus, 403);

    G_SUBTEST << "Deny, whatever the way to write the key";
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/priv%C3%A9K/a", "secret").mStatus, 200);
    for (const std::string folder : {"priv%C3%A9K", "prive%CC%81K", "priv%C3%A9%E2%84%AA"})
    {
        const std::string key = "/photos/" + folder + "/a";
        EXPECT_EQ(request(mAdmin, "GET", key).mBody, "secret") << key;
        EXPECT_EQ(request(guest, "GET", key).mStatus, 403) << key;
        EXPECT_EQ(request(guest, "PUT", key, "x").mStatus, 403) << key;
        EXPECT_EQ(request(guest, "DELETE", key).mStatus, 403) << key;
        EXPECT_EQ(request(guest, "PUT", "/photos/copied", "", {{"x-amz-copy-source", key}}).mStatus, 403) << key;
        EXPECT_THAT(request(guest, "POST", "/photos?delete", "<Delete><Object><Key>" + uriDecode(folder) + "/a</Key></Object></Delete>").mBody, HasSubstr("AccessDenied")) << key;
    }

    G_SUBTEST << "Discarded with the bucket";
    ASSERT_EQ(request(mAdmin, "PUT", "/photos?policy", grant).mStatus, 204);
    mServer->setBuckets({{"backups", {"r2", false}}});
    EXPECT_TRUE(saved.empty());
    mServer->setBuckets({{"photos", {"r2", false}}});
    EXPECT_EQ(element(request(mAdmin, "GET", "/photos?policy"), "Code"), "NoSuchBucketPolicy");
}

TEST_F(S3ServerTest, buckets)
{
    EXPECT_THAT(xmlElements(request(mAdmin, "GET", "/").mBody, "Name"), ElementsAre("backups", "frozen", "photos"));
    const auto page = request(mAdmin, "GET", "/?max-buckets=2");
    EXPECT_THAT(xmlElements(page.mBody, "Name"), ElementsAre("backups", "frozen"));
    const auto lastPage = request(mAdmin, "GET", "/?max-buckets=2&continuation-token=" + element(page, "ContinuationToken"));
    EXPECT_THAT(xmlElements(lastPage.mBody, "Name"), ElementsAre("photos"));
    EXPECT_EQ(element(lastPage, "ContinuationToken"), "");
    EXPECT_EQ(request(mAdmin, "HEAD", "/photos").mStatus, 200);
    EXPECT_EQ(element(request(mAdmin, "GET", "/gone"), "Code"), "NoSuchBucket"); // the folder was deleted
    EXPECT_EQ(element(request(mAdmin, "PUT", "/photos"), "Code"), "BucketAlreadyOwnedByYou");
    EXPECT_EQ(element(request(mAdmin, "PUT", "/new-one"), "Code"), "AccessDenied");
    EXPECT_EQ(request(mAdmin, "DELETE", "/photos").mStatus, 501);
}

TEST_F(S3ServerTest, unsupportedIsRefused)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/k", "original").mStatus, 200);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k?acl", "<AccessControlPolicy/>").mStatus, 501);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k?tagging", "x").mStatus, 501);
    EXPECT_EQ(request(mAdmin, "DELETE", "/photos/k?versionId=1").mStatus, 501);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k", "x", {{"if-none-match", "*"}}).mStatus, 501);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k", "x", {{"x-amz-acl", "public-read"}}).mStatus, 501);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k", "x", {{"x-amz-server-side-encryption", "AES256"}}).mStatus, 501);
    EXPECT_EQ(request(mAdmin, "POST", "/photos?delete", "<Delete><Object><Key>k</Key><VersionId>1</VersionId></Object></Delete>").mStatus, 501);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/a/../k", "x").mStatus, 400);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/k").mBody, "original");
}

TEST_F(S3ServerTest, bodyIsVerified)
{
    const std::string signedRequest = sign(mAdmin, "PUT", "/photos/k", "hello", {});
    EXPECT_EQ(element(raw(signedRequest.substr(0, signedRequest.size() - 1) + "O"), "Code"), "XAmzContentSHA256Mismatch");
    EXPECT_EQ(element(request(mAdmin, "PUT", "/photos/k", "hello", {{"content-md5", "AAAAAAAAAAAAAAAAAAAAAA=="}}), "Code"), "BadDigest");
    EXPECT_EQ(element(request(mAdmin, "PUT", "/photos/k", "hello", {{"x-amz-checksum-crc32", "AAAAAA=="}}), "Code"), "BadDigest");
    EXPECT_EQ(request(mAdmin, "GET", "/photos/k").mStatus, 404);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/k", "hello", {{"x-amz-checksum-crc32", "NhCmhg=="}}).mStatus, 200);
}

TEST_F(S3ServerTest, rejectedUploadGetsItsError)
{
    // The error has to reach a client that is still sending
    const std::string body(20 * 1024 * 1024, 'x');
    const auto r = request(mReader, "PUT", "/photos/k", body);
    EXPECT_EQ(r.mStatus, 403);
    EXPECT_EQ(element(r, "Code"), "AccessDenied");
}

TEST_F(S3ServerTest, malformedRequests)
{
    EXPECT_EQ(raw("nonsense\r\n\r\n").mStatus, 400);
    EXPECT_EQ(raw("GET / HTTP/1.1\r\nhost: a\r\nhost: b\r\n\r\n").mStatus, 400);
    EXPECT_NE(raw("PUT /photos/k HTTP/1.1\r\nhost: a\r\ncontent-length: 5\r\ntransfer-encoding: chunked\r\n\r\n0\r\n\r\n").mStatus, 200);
    EXPECT_EQ(raw("GET /photos/k HTTP/1.1\r\nhost: a\r\nconnection: close\r\n\r\n").mStatus, 403);
    EXPECT_EQ(request(mAdmin, "GET", "/photos").mStatus, 200); // still alive
}

TEST_F(S3ServerTest, transferEncoding)
{
    const std::string start = "PUT /photos/k HTTP/1.1\r\nhost: a\r\n";
    for (const std::string headers : {"transfer-encoding: gzip, chunked\r\n", "transfer-encoding: gzip, chunked\r\ncontent-length: 5\r\n", "transfer-encoding: identity\r\n"})
    {
        const auto r = raw(start + headers + "\r\n0\r\n\r\nGET / HTTP/1.1\r\nhost: a\r\n\r\n");
        EXPECT_THAT(r.mStatus, testing::AnyOf(400, 403)) << headers;
        EXPECT_THAT(r.mBody, Not(HasSubstr("HTTP/1.1"))) << headers; // the rest is not another request
    }
}

TEST_F(S3ServerTest, slowHeaders)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(mServer->port()));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ASSERT_EQ(connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    const std::string head = "GET / HTTP/1.1\r\nx: ";
    ASSERT_GT(send(fd, head.data(), head.size(), MSG_NOSIGNAL), 0);
    bool closed = false;
    for (int i = 0; i < 20 && !closed; ++i) // the timeout is 5 s
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        char c;
        closed = send(fd, "a", 1, MSG_NOSIGNAL) < 0 || recv(fd, &c, 1, MSG_DONTWAIT) == 0;
    }
    close(fd);
    EXPECT_TRUE(closed);
}

TEST_F(S3ServerTest, httpTrailersAreNotHeaders)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/from", "0123456789").mStatus, 200);
    // A signed copy, without a range, whose empty body is sent in chunks followed by one
    std::string r = sign(mAdmin, "PUT", "/photos/to", "", {{"x-amz-copy-source", "/photos/from"}, {"x-amz-metadata-directive", "REPLACE"}});
    const std::string length = "content-length: 0";
    r.replace(r.find(length), length.size(), "transfer-encoding: chunked");
    const auto copied = raw(r + "0\r\nx-amz-meta-evil: 1\r\nx-other: 1\r\n\r\n");
    ASSERT_EQ(copied.mStatus, 200) << copied.mBody;
    EXPECT_THAT(request(mAdmin, "GET", "/photos/to").mHead, Not(HasSubstr("evil")));
}

TEST_F(S3ServerTest, responseHeadersCannotBeInjected)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/k", "x").mStatus, 200);
    const auto r = request(mAdmin, "GET", "/photos/k?response-content-type=a%0D%0Aevil:%201");
    EXPECT_EQ(r.mStatus, 400);
    EXPECT_THAT(r.mHead, Not(HasSubstr("evil")));
}

TEST_F(S3ServerTest, multipart)
{
    const std::string part1(5 * 1024 * 1024, 'a'), part2(1000, 'b');
    const std::string id = element(request(mAdmin, "POST", "/photos/big?uploads", "", {{"content-type", "video/mp4"}}), "UploadId");
    ASSERT_FALSE(id.empty());
    const auto upload = [&](int number, const std::string& data) {
        const auto r = request(mAdmin, "PUT", "/photos/big?partNumber=" + std::to_string(number) + "&uploadId=" + id, data);
        const size_t pos = r.mHead.find("ETag: ");
        return pos == std::string::npos ? "" : r.mHead.substr(pos + 6, 34);
    };
    const std::string wrong = upload(1, "to be replaced"), e1 = upload(1, part1), e2 = upload(2, part2);
    const auto part = [](int number, const std::string& etag) {
        return "<Part><PartNumber>" + std::to_string(number) + "</PartNumber><ETag>" + etag + "</ETag></Part>";
    };
    const auto complete = [&](const std::string& parts) {
        return request(mAdmin, "POST", "/photos/big?uploadId=" + id, "<CompleteMultipartUpload>" + parts + "</CompleteMultipartUpload>");
    };
    EXPECT_EQ(element(complete(part(1, wrong) + part(2, e2)), "Code"), "InvalidPart");
    EXPECT_EQ(element(complete(part(2, e2) + part(1, e1)), "Code"), "InvalidPartOrder");
    EXPECT_EQ(request(mWriter, "PUT", "/photos/big?partNumber=1&uploadId=" + id, "x").mStatus, 404); // not theirs
    EXPECT_EQ(request(mAdmin, "GET", "/photos/big").mStatus, 404);

    const auto done = complete(part(1, e1) + part(2, e2));
    EXPECT_EQ(done.mStatus, 200) << done.mBody;
    EXPECT_THAT(element(done, "ETag"), testing::EndsWith("-2\""));
    EXPECT_EQ(element(complete(part(1, e1) + part(2, e2)), "ETag"), element(done, "ETag")); // retry
    EXPECT_EQ(element(complete(part(1, e1)), "Code"), "InvalidPart"); // not a retry
    EXPECT_EQ(element(complete(part(1, e1) + part(2, wrong)), "Code"), "InvalidPart");
    EXPECT_EQ(element(complete("<PartNumber>1</PartNumber><ETag>" + e1 + "</ETag>"), "Code"), "MalformedXML");

    const auto get = request(mAdmin, "GET", "/photos/big");
    EXPECT_TRUE(get.mBody == part1 + part2);
    EXPECT_THAT(get.mHead, HasSubstr("Content-Type: video/mp4\r\n"));

    const std::string other = element(request(mAdmin, "POST", "/photos/big2?uploads"), "UploadId");
    EXPECT_EQ(request(mAdmin, "DELETE", "/photos/big2?uploadId=" + other).mStatus, 204);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/big2?partNumber=1&uploadId=" + other, "x").mStatus, 404);
    EXPECT_TRUE(std::filesystem::is_empty(mSpool));
}

TEST_F(S3ServerTest, multipartIsForgottenWithItsBucket)
{
    const std::string id = element(request(mAdmin, "POST", "/photos/k?uploads"), "UploadId"), target = "/photos/k?uploadId=" + id;
    ASSERT_EQ(request(mAdmin, "PUT", target + "&partNumber=1", "x").mStatus, 200);
    const std::string complete = "<CompleteMultipartUpload><Part><PartNumber>1</PartNumber><ETag>" + hexEncode(md5("x")) + "</ETag></Part></CompleteMultipartUpload>";
    mServer->setBuckets({{"photos", {"r2", false}}, {"backups", {"r2", false}}}); // another folder
    EXPECT_EQ(element(request(mAdmin, "POST", target, complete), "Code"), "NoSuchUpload");
    mServer->setBuckets({{"photos", {"r1", false}}});
    EXPECT_EQ(element(request(mAdmin, "POST", target, complete), "Code"), "NoSuchUpload");
    EXPECT_EQ(request(mAdmin, "GET", "/photos/k").mStatus, 404);
    EXPECT_TRUE(std::filesystem::is_empty(mSpool));
}

TEST_F(S3ServerTest, checksumOfMultipart)
{
    const std::string part1(5 * 1024 * 1024, 'a'), part2 = "b";
    const auto sum = [](const std::string& name, const std::string& data) {
        auto d = Digest::create(name);
        d->update(data.data(), data.size());
        return d->final();
    };
    const std::string whole = base64Encode(sum("crc32", part1 + part2)), ofParts = base64Encode(sum("sha256", sum("sha256", part1) + sum("sha256", part2)));
    const auto complete = [&](const std::string& header, const std::string& value) {
        const std::string id = element(request(mAdmin, "POST", "/photos/sum?uploads"), "UploadId"), target = "/photos/sum?uploadId=" + id;
        request(mAdmin, "PUT", target + "&partNumber=1", part1);
        request(mAdmin, "PUT", target + "&partNumber=2", part2);
        return element(request(mAdmin, "POST", target, "<CompleteMultipartUpload><Part><PartNumber>1</PartNumber><ETag>" + hexEncode(md5(part1)) + "</ETag></Part><Part><PartNumber>2</PartNumber><ETag>"
                                   + hexEncode(md5(part2)) + "</ETag><ChecksumCRC32>AAAAAA==</ChecksumCRC32></Part></CompleteMultipartUpload>", {{header, value}}), "Code");
    };
    EXPECT_EQ(complete("x-amz-checksum-crc32", "AAAAAA=="), "BadDigest");
    EXPECT_EQ(complete("x-amz-checksum-sha256", ofParts + "-3"), "BadDigest");
    EXPECT_EQ(complete("x-amz-checksum-crc128", "AAAAAA=="), "NotImplemented");
    EXPECT_EQ(request(mAdmin, "GET", "/photos/sum").mStatus, 404);
    EXPECT_EQ(complete("x-amz-checksum-crc32", whole), "");
    EXPECT_EQ(complete("x-amz-checksum-sha256", ofParts + "-2"), "");
}

TEST_F(S3ServerTest, foldersAreTheSameEverywhere)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/empty/").mStatus, 200);
    const auto head = request(mAdmin, "HEAD", "/photos/empty/"), list = request(mAdmin, "GET", "/photos?list-type=2&fetch-owner=true");
    EXPECT_THAT(head.mHead, HasSubstr("ETag: " + element(list, "ETag")));
    EXPECT_THAT(head.mHead, HasSubstr("Last-Modified: Sun, 13 Sep 2020 12:26:40 GMT"));
    EXPECT_THAT(element(list, "LastModified"), testing::StartsWith("2020-09-13T12:26:40"));
    EXPECT_THAT(list.mBody, HasSubstr("<Owner>"));
}

TEST_F(S3ServerTest, malformedDeletes)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/a", "1").mStatus, 200);
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/b", "1").mStatus, 200);
    for (const std::string bad : {"<Delete><Object><Key>a</Key></Object><Other><Key>b</Key></Other></Delete>", "<Delete><Object><Key>a</Key></Object>",
                                  "<Delete><Object><Key>a</Key><Key>b</Key></Object></Delete>", "<Other><Object><Key>a</Key></Object></Other>", "<Delete><Key>a</Key></Delete>"})
    {
        EXPECT_EQ(element(request(mAdmin, "POST", "/photos?delete", bad), "Code"), "MalformedXML") << bad;
    }
    EXPECT_EQ(element(request(mAdmin, "POST", "/photos?delete", "<Delete><Object><Key>a</Key><VersionId>1</VersionId></Object></Delete>"), "Code"), "NotImplemented");
    EXPECT_EQ(request(mAdmin, "GET", "/photos/a").mStatus, 200);
    EXPECT_EQ(request(mAdmin, "GET", "/photos/b").mStatus, 200);
}

TEST_F(S3ServerTest, copy)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/a%20b", "data", {{"x-amz-meta-v", "1"}}).mStatus, 200);
    EXPECT_EQ(request(mAdmin, "PUT", "/backups/x/y", "", {{"x-amz-copy-source", "photos/a%20b"}}).mStatus, 200);
    auto get = request(mAdmin, "GET", "/backups/x/y");
    EXPECT_EQ(get.mBody, "data");
    EXPECT_THAT(get.mHead, HasSubstr("x-amz-meta-v: 1"));

    EXPECT_EQ(request(mAdmin, "PUT", "/photos/a%20b", "", {{"x-amz-copy-source", "/photos/a%20b"}}).mStatus, 400);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/a%20b", "", {{"x-amz-copy-source", "/photos/a%20b"}, {"x-amz-metadata-directive", "REPLACE"}, {"x-amz-meta-v", "2"}}).mStatus, 200);
    get = request(mAdmin, "GET", "/photos/a%20b");
    EXPECT_EQ(get.mBody, "data");
    EXPECT_THAT(get.mHead, HasSubstr("x-amz-meta-v: 2"));
}

TEST_F(S3ServerTest, copyInParts)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/from", "0123456789").mStatus, 200);
    ASSERT_EQ(request(mAdmin, "PUT", "/backups/secret", "secret").mStatus, 200);
    EXPECT_THAT(request(mAdmin, "GET", "/photos/from?tagging").mBody, HasSubstr("<TagSet></TagSet>"));
    EXPECT_EQ(request(mAdmin, "GET", "/photos/none?tagging").mStatus, 404);

    const std::string id = element(request(mWriter, "POST", "/photos/to?uploads"), "UploadId");
    const std::string target = "/photos/to?partNumber=1&uploadId=" + id;
    EXPECT_EQ(request(mWriter, "PUT", target, "", {{"x-amz-copy-source", "/backups/secret"}}).mStatus, 403);
    EXPECT_EQ(request(mWriter, "PUT", target, "", {{"x-amz-copy-source", "/photos/from"}, {"x-amz-copy-source-range", "2-4"}}).mStatus, 400);
    const auto part = request(mWriter, "PUT", target, "", {{"x-amz-copy-source", "/photos/from"}, {"x-amz-copy-source-range", "bytes=2-4"}});
    ASSERT_EQ(part.mStatus, 200) << part.mBody;
    EXPECT_EQ(request(mWriter, "POST", "/photos/to?uploadId=" + id,
                      "<CompleteMultipartUpload><Part><ETag>" + element(part, "ETag") + "</ETag><PartNumber>1</PartNumber></Part></CompleteMultipartUpload>").mStatus, 200);
    EXPECT_EQ(request(mWriter, "GET", "/photos/to").mBody, "234");
}

TEST_F(S3ServerTest, foldersAndDeleteMany)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/empty/").mStatus, 200);
    EXPECT_EQ(request(mAdmin, "HEAD", "/photos/empty/").mStatus, 200);
    EXPECT_EQ(request(mAdmin, "PUT", "/photos/bad/", "contents").mStatus, 400);
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/a%26b", "1").mStatus, 200);
    const auto r = request(mAdmin, "POST", "/photos?delete",
                           "<Delete><Object><Key>empty/</Key></Object><Object><Key>a&amp;b</Key></Object><Object><Key>a//b</Key></Object></Delete>");
    EXPECT_EQ(r.mStatus, 200);
    EXPECT_EQ(xmlElements(r.mBody, "Deleted").size(), 2u);
    EXPECT_EQ(xmlElements(r.mBody, "Error").size(), 1u);
    EXPECT_THAT(xmlElements(request(mAdmin, "GET", "/photos").mBody, "Key"), ElementsAre());
}

TEST_F(S3ServerTest, failedReadIsAnError)
{
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/k", "x").mStatus, 200);
    mBackend->mFailReads = true;
    EXPECT_EQ(request(mAdmin, "GET", "/photos/k").mStatus, 503);
}

// Compares listings, page by page, with a straightforward implementation over the sorted list of keys
TEST_F(S3ServerTest, listings)
{
    const std::vector<std::string> names = {"a", "a.txt", "a-b", "b", "0", "\xC3\xB1", "a b"};
    std::mt19937 rng(1);
    std::set<std::string> keys;
    while (keys.size() < 60)
    {
        std::string key;
        for (int depth = static_cast<int>(rng() % 4); depth >= 0; --depth)
        {
            key += names[rng() % names.size()] + (depth ? "/" : "");
        }
        if (keys.insert(key).second)
        {
            ASSERT_EQ(request(mAdmin, "PUT", "/photos/" + uriEncode(key, false), "x").mStatus, 200) << key;
        }
    }
    ASSERT_EQ(request(mAdmin, "PUT", "/photos/a/void/").mStatus, 200);
    keys.insert("a/void/");

    for (const std::string prefix : {"", "a", "a/", "a/a", "a/a/", "a/void/", "zzz", "b/a.t"})
    {
        for (const std::string delimiter : {"", "/", "b"})
        {
            std::vector<std::string> expected; // prefixes marked with a leading '>'
            for (const auto& key : keys)
            {
                if (key.compare(0, prefix.size(), prefix)) continue;
                const size_t pos = delimiter.empty() ? std::string::npos : key.find(delimiter, prefix.size());
                const std::string item = pos == std::string::npos ? key : ">" + key.substr(0, pos + delimiter.size());
                if (expected.empty() || expected.back() != item) expected.push_back(item);
            }
            for (const std::string version : {"1", "2"})
            {
                for (const int max : {1, 3, 1000})
                {
                    std::vector<std::string> got;
                    std::string position, previousPage;
                    for (int page = 0; page < 200; ++page)
                    {
                        const auto r = request(mAdmin, "GET", "/photos?list-type=" + version + "&prefix=" + uriEncode(prefix) + "&delimiter=" + uriEncode(delimiter)
                                                                  + "&max-keys=" + std::to_string(max) + position);
                        ASSERT_EQ(r.mStatus, 200) << r.mBody;
                        auto items = xmlElements(r.mBody, "Key");
                        EXPECT_TRUE(std::is_sorted(items.begin(), items.end()));
                        std::vector<std::string> names = items, prefixes;
                        for (const auto& e : parseXml(r.mBody).mChildren)
                        {
                            if (e.mName == "CommonPrefixes") prefixes.push_back(e.mChildren.at(0).mText);
                        }
                        EXPECT_TRUE(std::is_sorted(prefixes.begin(), prefixes.end()));
                        for (const auto& name : prefixes)
                        {
                            names.push_back(name);
                            items.push_back(">" + name);
                        }
                        for (const auto& name : names)
                        {
                            EXPECT_GT(name, previousPage); // S3 order, also between pages
                        }
                        if (!names.empty()) previousPage = *std::max_element(names.begin(), names.end());
                        EXPECT_LE(items.size(), static_cast<size_t>(max));
                        got.insert(got.end(), items.begin(), items.end());
                        if (element(r, "IsTruncated") != "true") break;
                        ASSERT_FALSE(items.empty());
                        position = version == "2" ? "&continuation-token=" + uriEncode(element(r, "NextContinuationToken")) : "&marker=" + uriEncode(element(r, "NextMarker"));
                    }
                    auto want = expected;
                    std::sort(want.begin(), want.end());
                    std::sort(got.begin(), got.end());
                    EXPECT_EQ(got, want) << "prefix=" << prefix << " delimiter=" << delimiter << " max=" << max << " v" << version;
                }
            }
        }
    }
}

TEST_F(S3ServerTest, stopsWhileAccepting)
{
    std::atomic<bool> done{false};
    std::atomic<int> port{mServer->port()};
    std::vector<std::thread> clients;
    for (int i = 0; i < 4; ++i)
    {
        clients.emplace_back([&] {
            while (!done)
            {
                const int fd = socket(AF_INET, SOCK_STREAM, 0);
                sockaddr_in address{};
                address.sin_family = AF_INET;
                address.sin_port = htons(static_cast<uint16_t>(port.load()));
                address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                (void)!connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
                close(fd);
            }
        });
    }
    for (int i = 0; i < 100; ++i)
    {
        TearDown();
        SetUp();
        port = mServer->port();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    done = true;
    for (auto& c : clients) c.join();
}

TEST_F(S3ServerTest, stopsWithOpenConnections)
{
    std::vector<std::thread> clients;
    for (int i = 0; i < 8; ++i)
    {
        clients.emplace_back([this] { raw("PUT /photos/k HTTP/1.1\r\nhost: a\r\n"); });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto start = std::chrono::steady_clock::now();
    mServer->stop();
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(3));
    for (auto& c : clients)
    {
        c.join();
    }
}

#endif
