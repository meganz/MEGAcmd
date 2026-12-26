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

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "s3_backend.h"
#include "s3_protocol.h"

namespace megacmd::s3 {

struct Bucket
{
    std::string mRoot; // for the backend
    bool mReadOnly = false;
};

struct ServerOptions
{
    bool mLocalOnly = true;
    int mPort = 4568; // 0: any free one
    std::filesystem::path mSpoolDir; // for uploads in progress. Its contents are deleted on start
    size_t mMaxConnections = 128;
    int mIdleTimeoutSeconds = 60;
};

// S3 compatible HTTP server (path-style addressing, Signature V4)
class Server
{
public:
    Server(std::shared_ptr<Backend> backend, ServerOptions options);
    ~Server(); // stops it

    bool start(std::string& error);
    void stop();
    int port() const;

    void setBuckets(std::map<std::string, Bucket> buckets);
    void setKeys(std::vector<AccessKey> keys);

    // Bucket policies (JSON) by bucket. Clients can change them, and those of buckets that are removed are discarded:
    // onChange gets them all, from any thread.
    using Policies = std::map<std::string, std::string>;
    void setPolicies(const Policies& policies, std::function<void(const Policies&)> onChange);

private:
    class Impl;
    std::unique_ptr<Impl> mImpl;
};

} // namespace megacmd::s3
