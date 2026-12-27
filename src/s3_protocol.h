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

#pragma once

#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The parts of the S3 protocol that need neither a network nor a MEGA account.
namespace megacmd::s3 {

// An error to be reported to the client as an S3 <Error> document
struct S3Error : std::runtime_error
{
    S3Error(int status, std::string code, const std::string& message)
        : std::runtime_error(message), mStatus(status), mCode(std::move(code)) {}

    int mStatus;
    std::string mCode;
};

using Headers = std::map<std::string, std::string>; // names in lowercase
using Query = std::vector<std::pair<std::string, std::string>>; // decoded

std::string uriEncode(std::string_view in, bool encodeSlash = true);
std::string uriDecode(std::string_view in); // throws S3Error if malformed
Query parseQuery(std::string_view raw);
std::string xmlEscape(std::string_view in);
struct XmlElement
{
    std::string mName;
    std::string mText; // empty if it has children
    std::vector<XmlElement> mChildren;
};
XmlElement parseXml(std::string_view xml); // without comments, CDATA or DOCTYPE. Attributes are ignored

// The form (Unicode NFC) in which MEGA looks for names. Keys have to be in it before checking permissions: otherwise
// policies could be evaded by writing the name in another way. Throws S3Error if it is not UTF-8.
std::string normalizeKey(const std::string& key);
// Whether a header (in lowercase) is kept with the objects, and sent back when reading them
bool isObjectHeader(const std::string& name);

std::string hexEncode(std::string_view bytes);
std::string base64Encode(std::string_view bytes);
std::string sha256(std::string_view data); // raw bytes
std::string hmacSha256(std::string_view key, std::string_view data); // raw bytes
bool constantTimeEquals(std::string_view a, std::string_view b);
std::string randomString(size_t length, std::string_view alphabet);

std::string httpDate(int64_t t);
std::string isoDate(int64_t t);
std::optional<int64_t> parseHttpDate(const std::string& s);

bool isValidBucketName(const std::string& name);
// Splits a key into the folders and file that hold it. Throws if a folder tree cannot represent it.
std::vector<std::string> splitKey(const std::string& key);

struct ByteRange
{
    int64_t mStart;
    int64_t mLength;
};
// nullopt: serve the whole object. Throws InvalidRange if it cannot be satisfied.
std::optional<ByteRange> parseRange(const std::string& header, int64_t size);

// Incremental digest: md5, sha1, sha256, crc32, crc32c, crc64nvme
class Digest
{
public:
    virtual ~Digest() = default;
    virtual void update(const char* data, size_t len) = 0;
    virtual std::string final() = 0; // raw bytes, big endian for the CRCs
    static std::unique_ptr<Digest> create(const std::string& name); // null if unknown
};

struct AccessKey
{
    std::string mLabel;
    std::string mId;
    std::string mSecret;
    bool mReadOnly = false;
    std::set<std::string> mBuckets; // empty: every served bucket
    bool mNoBuckets = false; // only what bucket policies allow

    bool allowsBucket(const std::string& bucket) const;
    bool isAdmin() const { return !mReadOnly && !mNoBuckets && mBuckets.empty(); } // can change bucket policies

    static AccessKey generate(const std::string& label, bool readOnly, std::set<std::string> buckets);
    std::string serialize() const;
    static std::optional<AccessKey> deserialize(const std::string& s);
};

struct AuthRequest
{
    std::string mMethod;
    std::string mRawPath; // as received, without query
    Query mQuery;
    Headers mHeaders;
};

// How the body has to be checked against the signature
struct PayloadAuth
{
    enum class Mode
    {
        UNSIGNED,
        SIGNED,           // mSha256Hex holds the digest of the whole body
        CHUNKED_UNSIGNED, // aws-chunked, signature only covers the headers
        CHUNKED_SIGNED,   // aws-chunked, every chunk is signed
    };
    Mode mMode = Mode::UNSIGNED;
    std::string mSha256Hex;
    // CHUNKED_SIGNED:
    std::string mSigningKey;
    std::string mSeedSignature;
    std::string mAmzDate;
    std::string mScope;
};

struct AuthResult
{
    AccessKey mKey;
    PayloadAuth mPayload;
};

using KeyLookup = std::function<std::optional<AccessKey>(const std::string& id)>;

// Verifies AWS Signature V4, in the Authorization header or presigned. Throws S3Error.
AuthResult authenticate(const AuthRequest& request, const KeyLookup& lookup, int64_t now);

std::string deriveSigningKey(const std::string& secret, const std::string& date, const std::string& region);
// Everything in the string to sign that depends on the request
std::string canonicalRequest(const AuthRequest& request, const std::vector<std::string>& signedHeaders, const std::string& payloadHash);

// Decodes an aws-chunked body, verifying the signature of the chunks and of the trailer
class AwsChunkedDecoder
{
public:
    using Sink = std::function<void(const char*, size_t)>;

    AwsChunkedDecoder(PayloadAuth auth, bool expectTrailer, Sink sink);

    void feed(const char* data, size_t len);
    void finish(); // throws if the body was truncated
    const Headers& trailers() const { return mTrailers; }

private:
    enum class State { SIZE_LINE, DATA, DATA_END, TRAILER, DONE };

    void onSizeLine();
    void onChunkEnd();
    void onTrailerLine();
    std::string chunkSignature(const std::string& algorithm, const std::string& hashes) const;

    PayloadAuth mAuth;
    bool mExpectTrailer;
    Sink mSink;
    State mState = State::SIZE_LINE;
    std::string mLine;
    uint64_t mRemaining = 0;
    size_t mTrailerBytes = 0;
    std::string mChunkSignature;
    std::string mPreviousSignature;
    std::unique_ptr<Digest> mChunkHash;
    Headers mTrailers;
    std::string mCanonicalTrailers;
};

} // namespace megacmd::s3
