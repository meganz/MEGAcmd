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

#include "s3_protocol.h"

#include <set>
#include <memory>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>

#define CRYPTOPP_ENABLE_NAMESPACE_WEAK 1
#include <cryptopp/base64.h>
#include <cryptopp/hmac.h>
#include <cryptopp/md5.h>
#include <cryptopp/misc.h>
#include <cryptopp/osrng.h>
#include <cryptopp/sha.h>
#include <utf8proc/utf8proc.h>

namespace megacmd::s3 {

namespace {

constexpr int64_t MAX_CLOCK_SKEW = 15 * 60;
constexpr int64_t MAX_PRESIGNED_EXPIRY = 7 * 24 * 3600;
constexpr size_t MAX_CHUNK_LINE = 8 * 1024;
constexpr const char* EMPTY_SHA256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

const CryptoPP::byte* bytes(std::string_view s)
{
    return reinterpret_cast<const CryptoPP::byte*>(s.data());
}

template <typename Hash>
class HashDigest : public Digest
{
    Hash mHash;

public:
    void update(const char* data, size_t len) override
    {
        mHash.Update(reinterpret_cast<const CryptoPP::byte*>(data), len);
    }
    std::string final() override
    {
        std::string out(Hash::DIGESTSIZE, '\0');
        mHash.Final(reinterpret_cast<CryptoPP::byte*>(&out[0]));
        return out;
    }
};

// Reflected, table driven CRC. Init and final xor are all ones in the three that S3 uses.
template <typename T, T Poly>
class CrcDigest : public Digest
{
    T mCrc = static_cast<T>(~T{0});

    static const std::array<T, 256>& table()
    {
        static const auto t = [] {
            std::array<T, 256> r{};
            for (unsigned i = 0; i < 256; ++i)
            {
                T c = i;
                for (int k = 0; k < 8; ++k)
                {
                    c = (c & 1) ? static_cast<T>((c >> 1) ^ Poly) : static_cast<T>(c >> 1);
                }
                r[i] = c;
            }
            return r;
        }();
        return t;
    }

public:
    void update(const char* data, size_t len) override
    {
        const auto& t = table();
        for (size_t i = 0; i < len; ++i)
        {
            mCrc = static_cast<T>(t[(mCrc ^ static_cast<unsigned char>(data[i])) & 0xff] ^ (mCrc >> 8));
        }
    }
    std::string final() override
    {
        T v = static_cast<T>(~mCrc);
        std::string out(sizeof(T), '\0');
        for (size_t i = 0; i < sizeof(T); ++i)
        {
            out[sizeof(T) - 1 - i] = static_cast<char>(v & 0xff);
            v = static_cast<T>(v >> 8);
        }
        return out;
    }
};

std::string hexSha256(std::string_view data)
{
    return hexEncode(sha256(data));
}

std::string toLower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trimAndCollapse(const std::string& in)
{
    std::string out;
    for (char c : in)
    {
        if (c == ' ' || c == '\t')
        {
            if (!out.empty() && out.back() != ' ') // also drops leading whitespace
            {
                out += ' ';
            }
        }
        else
        {
            out += c;
        }
    }
    if (!out.empty() && out.back() == ' ')
    {
        out.pop_back();
    }
    return out;
}

std::vector<std::string> split(const std::string& s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;)
    {
        size_t end = s.find(sep, start);
        out.push_back(s.substr(start, end == std::string::npos ? std::string::npos : end - start));
        if (end == std::string::npos)
        {
            return out;
        }
        start = end + 1;
    }
}

bool allDigits(std::string_view s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c); });
}

// Days since the epoch of a date of the proleptic Gregorian calendar. timegm is not portable.
int64_t daysFromCivil(int y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + static_cast<int64_t>(doe) - 719468;
}

std::tm utc(int64_t t)
{
    std::time_t tt = static_cast<std::time_t>(t);
    std::tm out{};
#ifdef _WIN32
    gmtime_s(&out, &tt);
#else
    gmtime_r(&tt, &out);
#endif
    return out;
}

// 20130524T000000Z
std::optional<int64_t> parseAmzDate(const std::string& s)
{
    if (s.size() != 16 || s[8] != 'T' || s[15] != 'Z' || !allDigits(s.substr(0, 8)) || !allDigits(s.substr(9, 6)))
    {
        return {};
    }
    auto num = [&s](size_t pos, size_t len) { return std::stoi(s.substr(pos, len)); };
    const int month = num(4, 2), day = num(6, 2);
    if (month < 1 || month > 12 || day < 1 || day > 31)
    {
        return {};
    }
    return daysFromCivil(num(0, 4), static_cast<unsigned>(month), static_cast<unsigned>(day)) * 86400
           + num(9, 2) * 3600 + num(11, 2) * 60 + num(13, 2);
}

struct Credential
{
    std::string mKeyId, mDate, mRegion;
    std::string scope() const { return mDate + "/" + mRegion + "/s3/aws4_request"; }
};

Credential parseCredential(const std::string& s)
{
    auto parts = split(s, '/');
    if (parts.size() != 5 || parts[3] != "s3" || parts[4] != "aws4_request" || parts[1].size() != 8 || !allDigits(parts[1]))
    {
        throw S3Error(400, "AuthorizationHeaderMalformed", "The credential scope is malformed");
    }
    return {parts[0], parts[1], parts[2]};
}

const std::string* find(const Query& query, const std::string& name)
{
    for (const auto& [k, v] : query)
    {
        if (k == name)
        {
            return &v;
        }
    }
    return nullptr;
}

} // namespace

std::string uriEncode(std::string_view in, bool encodeSlash)
{
    static const char* digits = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in)
    {
        const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
                                || c == '-' || c == '.' || c == '_' || c == '~';
        if (unreserved || (c == '/' && !encodeSlash))
        {
            out += static_cast<char>(c);
        }
        else
        {
            out += '%';
            out += digits[c >> 4];
            out += digits[c & 15];
        }
    }
    return out;
}

std::string uriDecode(std::string_view in)
{
    auto hex = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] != '%')
        {
            out += in[i];
            continue;
        }
        const int hi = i + 2 < in.size() ? hex(in[i + 1]) : -1;
        const int lo = i + 2 < in.size() ? hex(in[i + 2]) : -1;
        if (hi < 0 || lo < 0)
        {
            throw S3Error(400, "InvalidURI", "Couldn't parse the specified URI");
        }
        out += static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    return out;
}

Query parseQuery(std::string_view raw)
{
    Query out;
    while (!raw.empty())
    {
        const size_t amp = raw.find('&');
        const auto item = raw.substr(0, amp);
        if (!item.empty())
        {
            const size_t eq = item.find('=');
            out.emplace_back(uriDecode(item.substr(0, eq)),
                             eq == std::string_view::npos ? std::string() : uriDecode(item.substr(eq + 1)));
        }
        raw = amp == std::string_view::npos ? std::string_view() : raw.substr(amp + 1);
    }
    return out;
}

std::string xmlEscape(std::string_view in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in)
    {
        switch (c)
        {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\r': out += "&#13;"; break;
            default:
                if (c < 0x20 && c != '\n' && c != '\t')
                {
                    out += "\xEF\xBF\xBD"; // not representable in XML 1.0; clients avoid it with encoding-type=url
                }
                else
                {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

static std::string xmlUnescape(std::string_view in)
{
    std::string out;
    for (size_t i = 0; i < in.size(); ++i)
    {
        if (in[i] != '&')
        {
            out += in[i];
            continue;
        }
        const size_t end = in.find(';', i);
        if (end == std::string_view::npos || end - i > 12)
        {
            throw S3Error(400, "MalformedXML", "The XML you provided was not well-formed");
        }
        const std::string entity(in.substr(i + 1, end - i - 1));
        if (entity == "amp") out += '&';
        else if (entity == "lt") out += '<';
        else if (entity == "gt") out += '>';
        else if (entity == "quot") out += '"';
        else if (entity == "apos") out += '\'';
        else
        {
            const bool hex = entity.size() > 2 && entity[0] == '#' && (entity[1] == 'x' || entity[1] == 'X');
            const std::string digits = entity.substr(std::min<size_t>(entity.size(), hex ? 2 : 1));
            char* stop = nullptr;
            const unsigned long cp = std::strtoul(digits.c_str(), &stop, hex ? 16 : 10);
            if (entity[0] != '#' || digits.empty() || !std::isxdigit(static_cast<unsigned char>(digits[0])) || *stop
                || cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            {
                throw S3Error(400, "MalformedXML", "The XML you provided was not well-formed");
            }
            if (cp < 0x80)
            {
                out += static_cast<char>(cp);
            }
            else if (cp < 0x800)
            {
                out += static_cast<char>(0xC0 | (cp >> 6));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else if (cp < 0x10000)
            {
                out += static_cast<char>(0xE0 | (cp >> 12));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
            else
            {
                out += static_cast<char>(0xF0 | (cp >> 18));
                out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (cp & 0x3F));
            }
        }
        i = end;
    }
    return out;
}

namespace {

class XmlParser
{
    std::string_view mXml;
    size_t mPos = 0;

    [[noreturn]] static void malformed()
    {
        throw S3Error(400, "MalformedXML", "The XML you provided was not well-formed");
    }

    static bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

    char peek() const { return mPos < mXml.size() ? mXml[mPos] : '\0'; }

    void skipSpace()
    {
        while (isSpace(peek()))
        {
            ++mPos;
        }
    }

    void expect(std::string_view text)
    {
        if (mXml.substr(mPos, text.size()) != text)
        {
            malformed();
        }
        mPos += text.size();
    }

    std::string name()
    {
        const size_t start = mPos;
        while (std::isalnum(static_cast<unsigned char>(peek())) || peek() == '_' || peek() == '-' || peek() == '.' || peek() == ':')
        {
            ++mPos;
        }
        if (mPos == start)
        {
            malformed();
        }
        return std::string(mXml.substr(start, mPos - start));
    }

    // Returns whether the element is empty: <a/>
    bool attributes()
    {
        for (;;)
        {
            const bool space = isSpace(peek());
            skipSpace();
            if (peek() == '>')
            {
                ++mPos;
                return false;
            }
            if (peek() == '/')
            {
                expect("/>");
                return true;
            }
            if (!space)
            {
                malformed();
            }
            name();
            skipSpace();
            expect("=");
            skipSpace();
            const char quote = peek();
            const size_t end = quote == '"' || quote == '\'' ? mXml.find(quote, mPos + 1) : std::string_view::npos;
            if (end == std::string_view::npos || mXml.substr(mPos, end - mPos).find('<') != std::string_view::npos)
            {
                malformed();
            }
            mPos = end + 1;
        }
    }

    XmlElement element(int depth)
    {
        if (depth > 8)
        {
            malformed();
        }
        XmlElement e;
        expect("<");
        e.mName = name();
        if (attributes())
        {
            return e;
        }
        for (;;)
        {
            const size_t next = mXml.find('<', mPos);
            if (next == std::string_view::npos)
            {
                malformed();
            }
            e.mText += xmlUnescape(mXml.substr(mPos, next - mPos));
            mPos = next;
            if (mXml.substr(mPos, 2) == "</")
            {
                mPos += 2;
                expect(e.mName);
                skipSpace();
                expect(">");
                break;
            }
            e.mChildren.push_back(element(depth + 1));
        }
        if (!e.mChildren.empty())
        {
            if (!std::all_of(e.mText.begin(), e.mText.end(), isSpace))
            {
                malformed();
            }
            e.mText.clear();
        }
        return e;
    }

public:
    explicit XmlParser(std::string_view xml) : mXml(xml) {}

    XmlElement parse()
    {
        if (mXml.substr(0, 3) == "\xEF\xBB\xBF")
        {
            mPos = 3;
        }
        if (mXml.substr(mPos, 5) == "<?xml")
        {
            const size_t end = mXml.find("?>", mPos);
            if (end == std::string_view::npos)
            {
                malformed();
            }
            mPos = end + 2;
        }
        skipSpace();
        XmlElement e = element(0);
        skipSpace();
        if (mPos != mXml.size())
        {
            malformed();
        }
        return e;
    }
};

} // namespace

XmlElement parseXml(std::string_view xml)
{
    return XmlParser(xml).parse();
}

std::string hexEncode(std::string_view in)
{
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(in.size() * 2);
    for (unsigned char c : in)
    {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    return out;
}

std::string base64Encode(std::string_view in)
{
    std::string out;
    CryptoPP::StringSource(bytes(in), in.size(), true, new CryptoPP::Base64Encoder(new CryptoPP::StringSink(out), false));
    return out;
}

std::string sha256(std::string_view data)
{
    HashDigest<CryptoPP::SHA256> d;
    d.update(data.data(), data.size());
    return d.final();
}

std::string hmacSha256(std::string_view key, std::string_view data)
{
    CryptoPP::HMAC<CryptoPP::SHA256> h(bytes(key), key.size());
    h.Update(bytes(data), data.size());
    std::string out(CryptoPP::SHA256::DIGESTSIZE, '\0');
    h.Final(reinterpret_cast<CryptoPP::byte*>(&out[0]));
    return out;
}

bool constantTimeEquals(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && CryptoPP::VerifyBufsEqual(bytes(a), bytes(b), a.size());
}

std::string randomString(size_t length, std::string_view alphabet)
{
    CryptoPP::AutoSeededRandomPool rng;
    std::string out;
    for (size_t i = 0; i < length; ++i)
    {
        out += alphabet[rng.GenerateWord32(0, static_cast<CryptoPP::word32>(alphabet.size() - 1))];
    }
    return out;
}

std::string httpDate(int64_t t)
{
    // Not strftime: %a and %b depend on the locale
    static const char* days[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const std::tm tm = utc(t);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%s, %02d %s %04d %02d:%02d:%02d GMT", days[tm.tm_wday], tm.tm_mday,
                  months[tm.tm_mon], tm.tm_year + 1900, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::string isoDate(int64_t t)
{
    const std::tm tm = utc(t);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.000Z", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

std::optional<int64_t> parseHttpDate(const std::string& s)
{
    static const std::string months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char month[4] = {};
    int day = 0, year = 0, h = 0, m = 0, sec = 0;
    if (std::sscanf(s.c_str(), "%*3s, %2d %3s %4d %2d:%2d:%2d GMT", &day, month, &year, &h, &m, &sec) != 6)
    {
        return {};
    }
    const size_t pos = months.find(month);
    if (pos == std::string::npos || pos % 3 || day < 1 || day > 31)
    {
        return {};
    }
    return daysFromCivil(year, static_cast<unsigned>(pos / 3 + 1), static_cast<unsigned>(day)) * 86400 + h * 3600 + m * 60 + sec;
}

bool isValidBucketName(const std::string& name)
{
    auto alnum = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); };
    if (name.size() < 3 || name.size() > 63 || !alnum(name.front()) || !alnum(name.back()) || name.find("..") != std::string::npos)
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [&](char c) { return alnum(c) || c == '-' || c == '.'; });
}

std::string normalizeKey(const std::string& key)
{
    if (key.find('\0') != std::string::npos || key.size() > 1024)
    {
        throw S3Error(400, key.size() > 1024 ? "KeyTooLongError" : "InvalidArgument", "Keys are limited to 1024 bytes, without NUL");
    }
    const std::unique_ptr<utf8proc_uint8_t, decltype(&std::free)> normalized(
        utf8proc_NFC(reinterpret_cast<const utf8proc_uint8_t*>(key.c_str())), &std::free);
    if (!normalized)
    {
        throw S3Error(400, "InvalidArgument", "The key is not valid UTF-8");
    }
    return reinterpret_cast<const char*>(normalized.get());
}

bool isObjectHeader(const std::string& name)
{
    static const std::set<std::string> known = {"content-type", "cache-control", "content-disposition", "content-language", "content-encoding", "expires"};
    const std::string prefix = "x-amz-meta-";
    return known.count(name)
           || (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix) == 0
               && std::all_of(name.begin(), name.end(), [](char c) {
                      return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || (c && std::strchr("!#$%&'*+-.^_`|~", c));
                  }));
}

std::vector<std::string> splitKey(const std::string& key)
{
    if (key.empty() || key.size() > 1024)
    {
        throw S3Error(400, key.empty() ? "InvalidArgument" : "KeyTooLongError", "The key must have between 1 and 1024 bytes");
    }
    if (key.find('\0') != std::string::npos)
    {
        throw S3Error(400, "InvalidArgument", "The key contains a NUL byte");
    }
    auto parts = split(key, '/');
    for (size_t i = 0; i < parts.size(); ++i)
    {
        const bool folderMarker = parts[i].empty() && i > 0 && i + 1 == parts.size();
        if (!folderMarker && (parts[i].empty() || parts[i] == "." || parts[i] == ".."))
        {
            throw S3Error(400, "InvalidArgument",
                          "Keys are stored as folders and files: empty, \".\" and \"..\" path segments are not supported");
        }
    }
    return parts;
}

std::optional<ByteRange> parseRange(const std::string& header, int64_t size)
{
    // Anything that is not a single, well formed range is ignored, as RFC 9110 allows
    if (header.rfind("bytes=", 0) != 0 || header.find(',') != std::string::npos)
    {
        return {};
    }
    const std::string spec = header.substr(6);
    const size_t dash = spec.find('-');
    if (dash == std::string::npos)
    {
        return {};
    }
    const std::string first = spec.substr(0, dash), last = spec.substr(dash + 1);
    if ((!first.empty() && !allDigits(first)) || (!last.empty() && !allDigits(last)) || (first.empty() && last.empty())
        || first.size() > 18 || last.size() > 18)
    {
        return {};
    }
    int64_t start, end;
    if (first.empty())
    {
        const int64_t suffix = std::stoll(last);
        if (suffix == 0)
        {
            throw S3Error(416, "InvalidRange", "The requested range is not satisfiable");
        }
        start = std::max<int64_t>(0, size - suffix);
        end = size - 1;
    }
    else
    {
        start = std::stoll(first);
        end = last.empty() ? size - 1 : std::min<int64_t>(std::stoll(last), size - 1);
        if (!last.empty() && std::stoll(last) < start)
        {
            return {};
        }
    }
    if (start >= size)
    {
        throw S3Error(416, "InvalidRange", "The requested range is not satisfiable");
    }
    return ByteRange{start, end - start + 1};
}

std::unique_ptr<Digest> Digest::create(const std::string& name)
{
    if (name == "md5") return std::make_unique<HashDigest<CryptoPP::Weak::MD5>>();
    if (name == "sha1") return std::make_unique<HashDigest<CryptoPP::SHA1>>();
    if (name == "sha256") return std::make_unique<HashDigest<CryptoPP::SHA256>>();
    if (name == "crc32") return std::make_unique<CrcDigest<uint32_t, 0xEDB88320u>>();
    if (name == "crc32c") return std::make_unique<CrcDigest<uint32_t, 0x82F63B78u>>();
    if (name == "crc64nvme") return std::make_unique<CrcDigest<uint64_t, 0x9A6C9329AC4BC9B5ull>>();
    return nullptr;
}

bool AccessKey::allowsBucket(const std::string& bucket) const
{
    return !mNoBuckets && (mBuckets.empty() || mBuckets.count(bucket) > 0);
}

AccessKey AccessKey::generate(const std::string& label, bool readOnly, std::set<std::string> buckets)
{
    AccessKey k;
    k.mLabel = label;
    k.mId = "MEGA" + randomString(16, "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567");
    k.mSecret = randomString(40, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789");
    k.mReadOnly = readOnly;
    k.mBuckets = std::move(buckets);
    return k;
}

std::string AccessKey::serialize() const
{
    std::string out = mLabel + ":" + mId + ":" + mSecret + ":" + (mReadOnly ? "ro" : "rw") + ":";
    if (mNoBuckets)
    {
        return out + "-";
    }
    if (mBuckets.empty())
    {
        return out + "*";
    }
    for (auto it = mBuckets.begin(); it != mBuckets.end(); ++it)
    {
        out += (it == mBuckets.begin() ? "" : ",") + *it;
    }
    return out;
}

std::optional<AccessKey> AccessKey::deserialize(const std::string& s)
{
    const auto parts = split(s, ':');
    // A damaged entry must never turn into a key that can do more than the one that was saved
    if (parts.size() != 5 || parts[1].empty() || parts[2].empty() || (parts[3] != "ro" && parts[3] != "rw") || parts[4].empty())
    {
        return {};
    }
    AccessKey k;
    k.mLabel = parts[0];
    k.mId = parts[1];
    k.mSecret = parts[2];
    k.mReadOnly = parts[3] == "ro";
    k.mNoBuckets = parts[4] == "-";
    if (parts[4] != "*" && !k.mNoBuckets)
    {
        for (const auto& b : split(parts[4], ','))
        {
            if (!isValidBucketName(b))
            {
                return {};
            }
            k.mBuckets.insert(b);
        }
    }
    return k;
}

std::string deriveSigningKey(const std::string& secret, const std::string& date, const std::string& region)
{
    return hmacSha256(hmacSha256(hmacSha256(hmacSha256("AWS4" + secret, date), region), "s3"), "aws4_request");
}

std::string canonicalRequest(const AuthRequest& request, const std::vector<std::string>& signedHeaders, const std::string& payloadHash)
{
    std::vector<std::pair<std::string, std::string>> query;
    for (const auto& [k, v] : request.mQuery)
    {
        if (k != "X-Amz-Signature")
        {
            query.emplace_back(uriEncode(k), uriEncode(v));
        }
    }
    std::sort(query.begin(), query.end());

    std::string out = request.mMethod + "\n" + uriEncode(uriDecode(request.mRawPath), false) + "\n";
    for (size_t i = 0; i < query.size(); ++i)
    {
        out += (i ? "&" : "") + query[i].first + "=" + query[i].second;
    }
    out += "\n";
    std::string names;
    for (const auto& name : signedHeaders)
    {
        const auto it = request.mHeaders.find(name);
        if (it == request.mHeaders.end())
        {
            throw S3Error(403, "SignatureDoesNotMatch", "Signed header " + name + " is not in the request");
        }
        out += name + ":" + trimAndCollapse(it->second) + "\n";
        names += (names.empty() ? "" : ";") + name;
    }
    return out + "\n" + names + "\n" + payloadHash;
}

AuthResult authenticate(const AuthRequest& request, const KeyLookup& lookup, int64_t now)
{
    std::string credentialStr, signedHeadersStr, signature, amzDate, payloadHash;
    int64_t expires = -1;

    const auto header = [&request](const std::string& name) {
        const auto it = request.mHeaders.find(name);
        return it == request.mHeaders.end() ? std::string() : it->second;
    };

    const std::string authorization = header("authorization");
    const bool presigned = find(request.mQuery, "X-Amz-Algorithm") != nullptr;
    if (presigned && !authorization.empty())
    {
        throw S3Error(400, "InvalidArgument", "Only one auth mechanism allowed");
    }

    if (presigned)
    {
        const auto required = [&request](const std::string& name) {
            const std::string* v = nullptr;
            for (const auto& [k, value] : request.mQuery)
            {
                if (k == name)
                {
                    if (v)
                    {
                        throw S3Error(400, "AuthorizationQueryParametersError", name + " is repeated");
                    }
                    v = &value;
                }
            }
            if (!v)
            {
                throw S3Error(400, "AuthorizationQueryParametersError", name + " is missing");
            }
            return *v;
        };
        if (required("X-Amz-Algorithm") != "AWS4-HMAC-SHA256")
        {
            throw S3Error(400, "AuthorizationQueryParametersError", "X-Amz-Algorithm only supports AWS4-HMAC-SHA256");
        }
        credentialStr = required("X-Amz-Credential");
        signedHeadersStr = required("X-Amz-SignedHeaders");
        signature = required("X-Amz-Signature");
        amzDate = required("X-Amz-Date");
        const std::string expiresStr = required("X-Amz-Expires");
        if (!allDigits(expiresStr) || expiresStr.size() > 6 || (expires = std::stoll(expiresStr)) < 1 || expires > MAX_PRESIGNED_EXPIRY)
        {
            throw S3Error(400, "AuthorizationQueryParametersError", "X-Amz-Expires must be between 1 and 604800 seconds");
        }
        payloadHash = header("x-amz-content-sha256");
        if (payloadHash.empty())
        {
            payloadHash = "UNSIGNED-PAYLOAD";
        }
    }
    else
    {
        if (authorization.empty())
        {
            throw S3Error(403, "AccessDenied", "Anonymous access is not allowed");
        }
        const std::string algorithm = "AWS4-HMAC-SHA256";
        if (authorization.rfind(algorithm, 0) != 0)
        {
            throw S3Error(400, "InvalidRequest", "Please use AWS4-HMAC-SHA256 (Signature V4)");
        }
        for (const auto& field : split(authorization.substr(algorithm.size()), ','))
        {
            const std::string f = trimAndCollapse(field);
            const size_t eq = f.find('=');
            const std::string name = f.substr(0, eq), value = eq == std::string::npos ? "" : f.substr(eq + 1);
            if (name == "Credential") credentialStr = value;
            else if (name == "SignedHeaders") signedHeadersStr = value;
            else if (name == "Signature") signature = value;
        }
        amzDate = header("x-amz-date");
        payloadHash = header("x-amz-content-sha256");
        if (payloadHash.empty())
        {
            throw S3Error(400, "InvalidRequest", "Missing required header for this request: x-amz-content-sha256");
        }
    }

    const Credential credential = parseCredential(credentialStr);
    const auto date = parseAmzDate(amzDate);
    if (!date || amzDate.substr(0, 8) != credential.mDate)
    {
        throw S3Error(403, "AccessDenied", "The request date is missing, malformed, or does not match the credential scope");
    }
    if (*date > now + MAX_CLOCK_SKEW || (!presigned && *date < now - MAX_CLOCK_SKEW))
    {
        throw S3Error(403, "RequestTimeTooSkewed", "The difference between the request time and the server's time is too large");
    }
    if (presigned && now > *date + expires)
    {
        throw S3Error(403, "AccessDenied", "Request has expired");
    }

    const auto signedHeaders = split(signedHeadersStr, ';');
    const std::set<std::string> signedSet(signedHeaders.begin(), signedHeaders.end());
    if (!signedSet.count("host") || !std::is_sorted(signedHeaders.begin(), signedHeaders.end()))
    {
        throw S3Error(403, "AccessDenied", "The host header must be signed, and signed headers sorted");
    }
    // Otherwise whoever relays the request (or holds a presigned URL) could add, say, x-amz-copy-source
    for (const auto& [name, value] : request.mHeaders)
    {
        if (name.rfind("x-amz-", 0) == 0 && !signedSet.count(name) && !(presigned && name == "x-amz-content-sha256"))
        {
            throw S3Error(403, "AccessDenied", "There were headers present in the request which were not signed: " + name);
        }
    }

    const auto key = lookup(credential.mKeyId);
    if (!key)
    {
        throw S3Error(403, "InvalidAccessKeyId", "The access key ID you provided does not exist");
    }

    const std::string stringToSign = "AWS4-HMAC-SHA256\n" + amzDate + "\n" + credential.scope() + "\n"
                                     + hexSha256(canonicalRequest(request, signedHeaders, payloadHash));
    const std::string signingKey = deriveSigningKey(key->mSecret, credential.mDate, credential.mRegion);
    if (!constantTimeEquals(hexEncode(hmacSha256(signingKey, stringToSign)), signature))
    {
        throw S3Error(403, "SignatureDoesNotMatch", "The request signature we calculated does not match the signature you provided");
    }

    AuthResult result;
    result.mKey = *key;
    PayloadAuth& p = result.mPayload;
    if (payloadHash == "UNSIGNED-PAYLOAD")
    {
        p.mMode = PayloadAuth::Mode::UNSIGNED;
    }
    else if (payloadHash == "STREAMING-UNSIGNED-PAYLOAD-TRAILER")
    {
        p.mMode = PayloadAuth::Mode::CHUNKED_UNSIGNED;
    }
    else if (payloadHash == "STREAMING-AWS4-HMAC-SHA256-PAYLOAD" || payloadHash == "STREAMING-AWS4-HMAC-SHA256-PAYLOAD-TRAILER")
    {
        p.mMode = PayloadAuth::Mode::CHUNKED_SIGNED;
        p.mSigningKey = signingKey;
        p.mSeedSignature = signature;
        p.mAmzDate = amzDate;
        p.mScope = credential.scope();
    }
    else if (payloadHash.size() == 64)
    {
        p.mMode = PayloadAuth::Mode::SIGNED;
        p.mSha256Hex = toLower(payloadHash);
    }
    else
    {
        throw S3Error(400, "InvalidArgument", "x-amz-content-sha256 has an unsupported value");
    }
    return result;
}

AwsChunkedDecoder::AwsChunkedDecoder(PayloadAuth auth, bool expectTrailer, Sink sink)
    : mAuth(std::move(auth)), mExpectTrailer(expectTrailer), mSink(std::move(sink)), mPreviousSignature(mAuth.mSeedSignature)
{
}

std::string AwsChunkedDecoder::chunkSignature(const std::string& algorithm, const std::string& hashes) const
{
    return hexEncode(hmacSha256(mAuth.mSigningKey,
        algorithm + "\n" + mAuth.mAmzDate + "\n" + mAuth.mScope + "\n" + mPreviousSignature + "\n" + hashes));
}

void AwsChunkedDecoder::feed(const char* data, size_t len)
{
    while (len)
    {
        if (mState == State::DONE)
        {
            throw S3Error(400, "IncompleteBody", "Data found after the last chunk");
        }
        if (mState == State::DATA)
        {
            const size_t n = static_cast<size_t>(std::min<uint64_t>(mRemaining, len));
            if (mChunkHash)
            {
                mChunkHash->update(data, n);
            }
            mSink(data, n);
            data += n;
            len -= n;
            if (!(mRemaining -= n))
            {
                mState = State::DATA_END;
            }
            continue;
        }

        const char c = *data++;
        --len;
        if (c != '\n')
        {
            mLine += c;
            if (mLine.size() > MAX_CHUNK_LINE)
            {
                throw S3Error(400, "InvalidChunkSizeError", "Malformed aws-chunked body");
            }
            continue;
        }
        if (!mLine.empty() && mLine.back() == '\r')
        {
            mLine.pop_back();
        }
        switch (mState)
        {
            case State::SIZE_LINE: onSizeLine(); break;
            case State::DATA_END:
                if (!mLine.empty())
                {
                    throw S3Error(400, "InvalidChunkSizeError", "Malformed aws-chunked body");
                }
                onChunkEnd();
                mState = State::SIZE_LINE;
                break;
            case State::TRAILER: onTrailerLine(); break;
            default: break;
        }
        mLine.clear();
    }
}

void AwsChunkedDecoder::onSizeLine()
{
    const size_t semicolon = mLine.find(';');
    const std::string size = mLine.substr(0, semicolon);
    if (size.empty() || size.size() > 15 || !std::all_of(size.begin(), size.end(), [](unsigned char c) { return std::isxdigit(c); }))
    {
        throw S3Error(400, "InvalidChunkSizeError", "Malformed aws-chunked body");
    }
    mRemaining = std::stoull(size, nullptr, 16);

    if (mAuth.mMode == PayloadAuth::Mode::CHUNKED_SIGNED)
    {
        const std::string ext = "chunk-signature=";
        if (semicolon == std::string::npos || mLine.compare(semicolon + 1, ext.size(), ext) != 0)
        {
            throw S3Error(403, "SignatureDoesNotMatch", "Chunk without signature");
        }
        mChunkSignature = mLine.substr(semicolon + 1 + ext.size());
        mChunkHash = Digest::create("sha256");
    }

    if (mRemaining)
    {
        mState = State::DATA;
        return;
    }
    onChunkEnd();
    mState = State::TRAILER; // also when there is none: the body ends with an empty line
}

void AwsChunkedDecoder::onChunkEnd()
{
    if (mAuth.mMode != PayloadAuth::Mode::CHUNKED_SIGNED)
    {
        return;
    }
    const std::string expected = chunkSignature("AWS4-HMAC-SHA256-PAYLOAD", std::string(EMPTY_SHA256) + "\n" + hexEncode(mChunkHash->final()));
    if (!constantTimeEquals(expected, mChunkSignature))
    {
        throw S3Error(403, "SignatureDoesNotMatch", "The signature of a chunk does not match");
    }
    mPreviousSignature = expected;
}

void AwsChunkedDecoder::onTrailerLine()
{
    if (mLine.empty())
    {
        mState = State::DONE;
        return;
    }
    const size_t colon = mLine.find(':');
    mTrailerBytes += mLine.size();
    const bool finished = mTrailers.count("x-amz-trailer-signature") > 0; // nothing can follow the signature
    if (!mExpectTrailer || colon == std::string::npos || finished || mTrailerBytes > 8192)
    {
        throw S3Error(400, "MalformedTrailerError", "Unexpected trailer");
    }
    const std::string name = toLower(mLine.substr(0, colon));
    const std::string value = trimAndCollapse(mLine.substr(colon + 1));
    if (name != "x-amz-trailer-signature")
    {
        if (!mTrailers.emplace(name, value).second)
        {
            throw S3Error(400, "MalformedTrailerError", "Repeated trailer");
        }
        mCanonicalTrailers += name + ":" + value + "\n";
        return;
    }
    if (mAuth.mMode == PayloadAuth::Mode::CHUNKED_SIGNED)
    {
        if (!constantTimeEquals(chunkSignature("AWS4-HMAC-SHA256-TRAILER", hexSha256(mCanonicalTrailers)), value))
        {
            throw S3Error(403, "SignatureDoesNotMatch", "The signature of the trailer does not match");
        }
        mTrailers["x-amz-trailer-signature"] = value;
    }
}

void AwsChunkedDecoder::finish()
{
    // Some clients leave out the final empty line
    const bool complete = mState == State::DONE || (mState == State::TRAILER && mLine.empty());
    if (!complete)
    {
        throw S3Error(400, "IncompleteBody", "The request body terminated unexpectedly");
    }
    if (mExpectTrailer && mAuth.mMode == PayloadAuth::Mode::CHUNKED_SIGNED && !mTrailers.count("x-amz-trailer-signature"))
    {
        throw S3Error(403, "SignatureDoesNotMatch", "The trailer is not signed");
    }
}

} // namespace megacmd::s3
