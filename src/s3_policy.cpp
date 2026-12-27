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

#include "s3_policy.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>

namespace megacmd::s3 {

namespace {

constexpr size_t MAX_POLICY_SIZE = 20 * 1024;
const std::string S3_ARN = "arn:aws:s3:::";

[[noreturn]] void malformed(const std::string& message)
{
    throw S3Error(400, "MalformedPolicy", message);
}

// Policies only have objects, arrays and strings
struct Value
{
    enum class Type { STRING, ARRAY, OBJECT } mType = Type::STRING;
    std::string mString;
    std::vector<Value> mArray;
    std::map<std::string, Value> mObject;
};

class JsonParser
{
    const std::string& mText;
    size_t mPos = 0;

    void skipSpace()
    {
        while (mPos < mText.size() && std::strchr(" \t\r\n", mText[mPos]) && mText[mPos])
        {
            ++mPos;
        }
    }

    char peek()
    {
        skipSpace();
        return mPos < mText.size() ? mText[mPos] : '\0';
    }

    void expect(char c)
    {
        if (peek() != c)
        {
            malformed("Policies must be valid JSON, with only strings, lists and objects");
        }
        ++mPos;
    }

    std::string string()
    {
        expect('"');
        std::string out;
        for (;;)
        {
            if (mPos >= mText.size() || static_cast<unsigned char>(mText[mPos]) < 0x20)
            {
                malformed("Unterminated string");
            }
            const char c = mText[mPos++];
            if (c == '"')
            {
                return out;
            }
            if (c != '\\')
            {
                out += c;
                continue;
            }
            const char escaped = mPos < mText.size() ? mText[mPos++] : '\0';
            if (escaped != '"' && escaped != '\\' && escaped != '/')
            {
                malformed("Unsupported escape sequence in a string"); // use UTF-8
            }
            out += escaped;
        }
    }

    Value value(int depth)
    {
        if (depth > 8)
        {
            malformed("Too many nested levels");
        }
        Value v;
        const char c = peek();
        if (c == '{')
        {
            v.mType = Value::Type::OBJECT;
            ++mPos;
            while (peek() != '}')
            {
                if (!v.mObject.empty())
                {
                    expect(',');
                }
                skipSpace();
                const std::string name = string();
                expect(':');
                if (!v.mObject.emplace(name, value(depth + 1)).second)
                {
                    malformed("Repeated element: " + name);
                }
            }
            ++mPos;
        }
        else if (c == '[')
        {
            v.mType = Value::Type::ARRAY;
            ++mPos;
            while (peek() != ']')
            {
                if (!v.mArray.empty())
                {
                    expect(',');
                }
                v.mArray.push_back(value(depth + 1));
            }
            ++mPos;
        }
        else
        {
            v.mString = string();
        }
        return v;
    }

public:
    explicit JsonParser(const std::string& text) : mText(text) {}

    Value parse()
    {
        Value v = value(0);
        if (peek() != '\0' || mPos != mText.size())
        {
            malformed("There is something after the policy");
        }
        return v;
    }
};

const Value& member(const Value& object, const char* name)
{
    const auto it = object.mObject.find(name);
    if (it == object.mObject.end())
    {
        malformed(std::string("Missing element: ") + name);
    }
    return it->second;
}

void checkMembers(const Value& v, const std::vector<std::string>& known, const std::string& where)
{
    if (v.mType != Value::Type::OBJECT)
    {
        malformed(where + " must be an object");
    }
    for (const auto& [name, value] : v.mObject)
    {
        if (std::find(known.begin(), known.end(), name) == known.end())
        {
            malformed("Not supported in " + where + ": " + name);
        }
    }
}

// A string, or a list with at least one
std::vector<std::string> strings(const Value& v, const std::string& name)
{
    if (v.mType == Value::Type::STRING)
    {
        return {v.mString};
    }
    std::vector<std::string> out;
    for (const auto& item : v.mArray)
    {
        if (item.mType != Value::Type::STRING)
        {
            malformed(name + " must have strings");
        }
        out.push_back(item.mString);
    }
    if (out.empty())
    {
        malformed(name + " must be a string, or a list of them");
    }
    return out;
}

// Those that have an effect here, and others of AWS for operations that are always refused. The ones about policies are
// missing on purpose: policies cannot give or take that right.
const std::set<std::string> ACTIONS = {
    "s3:getobject", "s3:getobjecttagging", "s3:putobject", "s3:deleteobject", "s3:abortmultipartupload", "s3:listbucket",
    "s3:getbucketlocation", "s3:getbucketversioning",
    "s3:getobjectversion", "s3:getobjectacl", "s3:getobjectattributes", "s3:putobjectacl", "s3:putobjecttagging",
    "s3:deleteobjectversion", "s3:deleteobjecttagging", "s3:getbucketacl", "s3:listbucketversions",
    "s3:listbucketmultipartuploads", "s3:listmultipartuploadparts"};

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

} // namespace

bool wildcardMatch(const std::string& pattern, const std::string& text)
{
    // "?" is a character, that can have several bytes in UTF-8
    const auto next = [&text](size_t i) {
        do
        {
            ++i;
        }
        while (i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80);
        return i;
    };
    size_t p = 0, t = 0, star = std::string::npos, resume = 0;
    while (t < text.size())
    {
        if (p < pattern.size() && pattern[p] == '*')
        {
            star = p++;
            resume = t;
        }
        else if (p < pattern.size() && pattern[p] == '?')
        {
            ++p;
            t = next(t);
        }
        else if (p < pattern.size() && pattern[p] == text[t])
        {
            ++p;
            ++t;
        }
        else if (star != std::string::npos)
        {
            p = star + 1;
            resume = next(resume);
            t = resume;
        }
        else
        {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*')
    {
        ++p;
    }
    return p == pattern.size();
}

Policy Policy::parse(const std::string& json, const std::string& bucket, const PrincipalExists& exists)
{
    if (json.size() > MAX_POLICY_SIZE)
    {
        malformed("Policies are limited to 20 KB");
    }
    Policy policy;
    policy.mDocument = json;
    const Value root = JsonParser(json).parse();
    checkMembers(root, {"Version", "Id", "Statement"}, "the policy");
    const auto version = root.mObject.find("Version");
    if (version != root.mObject.end() && version->second.mString != "2012-10-17" && version->second.mString != "2008-10-17")
    {
        malformed("Unknown Version");
    }

    const Value& statement = member(root, "Statement");
    const std::vector<Value> statements = statement.mType == Value::Type::ARRAY ? statement.mArray : std::vector<Value>{statement};
    if (statements.empty())
    {
        malformed("There are no statements");
    }
    for (const auto& s : statements)
    {
        checkMembers(s, {"Sid", "Effect", "Principal", "Action", "Resource"}, "a statement");
        Statement out;
        const std::string& effect = member(s, "Effect").mString;
        if (effect != "Allow" && effect != "Deny")
        {
            malformed("Effect must be Allow or Deny");
        }
        out.mAllow = effect == "Allow";

        const Value& principal = member(s, "Principal");
        if (principal.mType != Value::Type::OBJECT)
        {
            malformed("Principal must be {\"AWS\": ...}, with the names of access keys. Anonymous access is not supported");
        }
        checkMembers(principal, {"AWS"}, "Principal");
        for (std::string name : strings(member(principal, "AWS"), "Principal"))
        {
            // arn:aws:iam::ACCOUNT:user/NAME
            const std::string arn = "arn:aws:iam::", user = ":user/";
            const size_t pos = name.find(user);
            if (name.compare(0, arn.size(), arn) == 0 && pos != std::string::npos)
            {
                name = name.substr(pos + user.size());
            }
            if (!exists(name)) // a typo in a Deny would go unnoticed
            {
                malformed("Invalid principal in policy: there is no access key with name or ID \"" + name + "\"");
            }
            out.mPrincipals.push_back(name);
        }

        for (const auto& action : strings(member(s, "Action"), "Action"))
        {
            // A typo in a Deny would go unnoticed
            const std::string pattern = lower(action);
            if (std::none_of(ACTIONS.begin(), ACTIONS.end(), [&pattern](const std::string& a) { return wildcardMatch(pattern, a); }))
            {
                malformed("Invalid or unsupported action: " + action);
            }
            out.mActions.push_back(lower(action));
        }
        for (const auto& resource : strings(member(s, "Resource"), "Resource"))
        {
            if (resource.find("${") != std::string::npos)
            {
                malformed("Policy variables are not supported: " + resource);
            }
            std::string name = resource.compare(0, S3_ARN.size(), S3_ARN) == 0 ? resource.substr(S3_ARN.size()) : "";
            try
            {
                name = normalizeKey(name); // as the keys it is compared with
            }
            catch (const S3Error& e)
            {
                malformed(e.what());
            }
            if (name != bucket && name.compare(0, bucket.size() + 1, bucket + "/") != 0)
            {
                malformed("Policy has invalid resource: use " + S3_ARN + bucket + " or " + S3_ARN + bucket + "/*");
            }
            out.mResources.push_back(name);
        }
        policy.mStatements.push_back(std::move(out));
    }
    return policy;
}

bool Policy::Statement::appliesTo(const AccessKey& key, const std::string& action) const
{
    const auto isKey = [&key](const std::string& p) { return p == key.mId || p == key.mLabel; };
    const std::string name = lower(action);
    return std::any_of(mPrincipals.begin(), mPrincipals.end(), isKey)
           && std::any_of(mActions.begin(), mActions.end(), [&name](const std::string& a) { return wildcardMatch(a, name); });
}

Policy::Decision Policy::evaluate(const AccessKey& key, const std::string& action, const std::string& resource) const
{
    Decision decision = Decision::NONE;
    for (const auto& s : mStatements)
    {
        if (s.appliesTo(key, action)
            && std::any_of(s.mResources.begin(), s.mResources.end(), [&resource](const std::string& r) { return wildcardMatch(r, resource); }))
        {
            if (!s.mAllow)
            {
                return Decision::DENY;
            }
            decision = Decision::ALLOW;
        }
    }
    return decision;
}

bool Policy::mayAllow(const AccessKey& key, const std::string& action) const
{
    return std::any_of(mStatements.begin(), mStatements.end(), [&](const Statement& s) { return s.mAllow && s.appliesTo(key, action); });
}

} // namespace megacmd::s3
