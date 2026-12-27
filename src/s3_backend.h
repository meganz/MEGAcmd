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
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace megacmd::s3 {

// What the client sent along with an object and expects back: content-type, x-amz-meta-*, ...
using ObjectHeaders = std::map<std::string, std::string>;

struct Object
{
    std::string mName; // last path segment
    bool mIsFolder = false;
    int64_t mSize = 0;
    int64_t mModified = 0; // seconds since the epoch
    std::string mEtag; // without quotes
    ObjectHeaders mHeaders;
    std::string mId; // identifies this content for read(), also once it has been replaced
};

using Path = std::vector<std::string>; // folders, and maybe a file, below the root of a bucket

/**
 * Where the objects are. Roots are opaque to the server: it gets them with the bucket configuration.
 * Methods block, are called from several threads at once, and throw S3Error.
 */
class Backend
{
public:
    // Returns false to stop reading
    using Sink = std::function<bool(const char*, size_t)>;

    virtual ~Backend() = default;

    virtual bool rootExists(const std::string& root) = 0;
    virtual std::optional<Object> getFile(const std::string& root, const Path& path) = 0;
    virtual std::optional<Object> getFolder(const std::string& root, const Path& path) = 0;
    // Files and folders right below a folder, with no repeated names within each type. nullopt if there is no such folder
    virtual std::optional<std::vector<Object>> list(const std::string& root, const Path& folder) = 0;
    virtual void read(const Object& object, int64_t offset, int64_t length, const Sink& sink) = 0;
    // Creates missing folders, and replaces the file at once if it exists: if it fails, the former one is still there.
    // The local file is still the caller's.
    virtual Object put(const std::string& root, const Path& path, const std::filesystem::path& localFile,
                       const std::string& etag, const ObjectHeaders& headers) = 0;
    virtual Object copy(const Object& source, const std::string& root, const Path& path, const ObjectHeaders& headers) = 0;
    virtual void removeFile(const std::string& root, const Path& path) = 0; // fine if it does not exist
    virtual void makeFolder(const std::string& root, const Path& folder) = 0;
    virtual void removeFolderIfEmpty(const std::string& root, const Path& folder) = 0;

    // Makes ongoing and future calls fail promptly
    virtual void interrupt() = 0;
};

} // namespace megacmd::s3
