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

#include <functional>
#include <string>
#include <vector>

#include "s3_protocol.h"

namespace megacmd::s3 {

/**
 * A bucket policy: the subset of the language of AWS that can be enforced here. Anything else
 * (Condition, NotAction, anonymous principals...) is an error, as ignoring it could give more access than intended.
 */
class Policy
{
public:
    enum class Decision { NONE, ALLOW, DENY };

    // Tells if there is an access key with that ID or name
    using PrincipalExists = std::function<bool(const std::string&)>;

    Policy() = default;
    // Throws S3Error (MalformedPolicy)
    static Policy parse(const std::string& json, const std::string& bucket, const PrincipalExists& exists);

    // resource: "bucket" or "bucket/key"
    Decision evaluate(const AccessKey& key, const std::string& action, const std::string& resource) const;
    // Whether the action is allowed on some resource. For requests about several objects, to be evaluated one by one
    bool mayAllow(const AccessKey& key, const std::string& action) const;

    const std::string& document() const { return mDocument; }

private:
    struct Statement
    {
        bool mAllow = false;
        std::vector<std::string> mPrincipals; // IDs or names of access keys
        std::vector<std::string> mActions; // in lowercase, may have wildcards
        std::vector<std::string> mResources; // without arn:aws:s3:::, may have wildcards

        bool appliesTo(const AccessKey& key, const std::string& action) const;
    };

    std::string mDocument;
    std::vector<Statement> mStatements;
};

// "*" is any sequence and "?" any character
bool wildcardMatch(const std::string& pattern, const std::string& text);

} // namespace megacmd::s3
