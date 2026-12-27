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

#include <atomic>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>

#include "s3_backend.h"
#include "s3_protocol.h"

// Folders and files in memory, behaving as those of a MEGA account
class S3MemoryBackend : public megacmd::s3::Backend
{
    using Object = megacmd::s3::Object;
    using Path = megacmd::s3::Path;

    struct File
    {
        Object mObject;
        std::string mData;
    };

    std::mutex mMutex;
    std::set<std::string> mFolders; // "root/" and "root/a/b/"
    std::map<std::string, File> mFiles; // by "root/a/b"
    std::map<std::string, std::string> mContents; // by id. Never deleted: there are always versions
    int mNextId = 1;

    static std::string join(const std::string& root, const Path& path)
    {
        std::string out = root + "/";
        for (const auto& p : path)
        {
            out += p + "/";
        }
        return out;
    }
    static std::string file(const std::string& root, const Path& path)
    {
        std::string out = join(root, path);
        out.pop_back();
        return out;
    }
    static Object folderObject(const std::string& name)
    {
        Object o;
        o.mIsFolder = true;
        o.mName = name;
        o.mModified = 1600000000;
        return o;
    }
    void addFolders(const std::string& root, const Path& path)
    {
        for (size_t i = 0; i <= path.size(); ++i)
        {
            mFolders.insert(join(root, Path(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(i))));
        }
    }
    Object store(const std::string& root, const Path& path, std::string data, const std::string& etag, const megacmd::s3::ObjectHeaders& headers)
    {
        addFolders(root, Path(path.begin(), path.end() - 1));
        Object o;
        o.mName = path.back();
        o.mSize = static_cast<int64_t>(data.size());
        o.mModified = 1700000000;
        o.mEtag = etag;
        o.mHeaders = headers;
        o.mId = std::to_string(mNextId++);
        mContents[o.mId] = std::move(data);
        mFiles[file(root, path)].mObject = o;
        return o;
    }

public:
    std::atomic<bool> mFailReads{false};

    explicit S3MemoryBackend(const std::set<std::string>& roots)
    {
        for (const auto& r : roots)
        {
            mFolders.insert(r + "/");
        }
    }

    bool rootExists(const std::string& root) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mFolders.count(root + "/") > 0;
    }
    std::optional<Object> getFile(const std::string& root, const Path& path) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        const auto it = mFiles.find(file(root, path));
        return it == mFiles.end() ? std::nullopt : std::optional<Object>(it->second.mObject);
    }
    std::optional<Object> getFolder(const std::string& root, const Path& path) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        return mFolders.count(join(root, path)) ? std::optional<Object>(folderObject(path.back())) : std::nullopt;
    }
    std::optional<std::vector<Object>> list(const std::string& root, const Path& folder) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        const std::string base = join(root, folder);
        if (!mFolders.count(base))
        {
            return {};
        }
        std::vector<Object> out;
        for (const auto& f : mFolders)
        {
            if (f.size() > base.size() && f.compare(0, base.size(), base) == 0 && f.find('/', base.size()) == f.size() - 1)
            {
                out.push_back(folderObject(f.substr(base.size(), f.size() - base.size() - 1)));
            }
        }
        for (const auto& [name, f] : mFiles)
        {
            if (name.compare(0, base.size(), base) == 0 && name.find('/', base.size()) == std::string::npos)
            {
                out.push_back(f.mObject);
            }
        }
        return out;
    }
    void read(const Object& object, int64_t offset, int64_t length, const Sink& sink) override
    {
        if (mFailReads)
        {
            throw megacmd::s3::S3Error(503, "ServiceUnavailable", "failed");
        }
        std::string data;
        {
            std::lock_guard<std::mutex> g(mMutex);
            data = mContents[object.mId].substr(static_cast<size_t>(offset), static_cast<size_t>(length));
        }
        for (size_t i = 0; i < data.size(); i += 100000)
        {
            if (!sink(data.data() + i, std::min<size_t>(100000, data.size() - i)))
            {
                return;
            }
        }
    }
    Object put(const std::string& root, const Path& path, const std::filesystem::path& localFile,
               const std::string& etag, const megacmd::s3::ObjectHeaders& headers) override
    {
        std::ifstream in(localFile, std::ios::binary);
        std::string data{std::istreambuf_iterator<char>(in), {}};
        std::lock_guard<std::mutex> g(mMutex);
        return store(root, path, std::move(data), etag, headers);
    }
    Object copy(const Object& source, const std::string& root, const Path& path, const megacmd::s3::ObjectHeaders& headers) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        return store(root, path, mContents[source.mId], source.mEtag, headers);
    }
    void removeFile(const std::string& root, const Path& path) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        mFiles.erase(file(root, path));
    }
    void makeFolder(const std::string& root, const Path& folder) override
    {
        std::lock_guard<std::mutex> g(mMutex);
        addFolders(root, folder);
    }
    void removeFolderIfEmpty(const std::string& root, const Path& folder) override
    {
        const auto children = list(root, folder);
        std::lock_guard<std::mutex> g(mMutex);
        if (children && children->empty())
        {
            mFolders.erase(join(root, folder));
        }
    }
    void interrupt() override {}
};
