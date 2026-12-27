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

#include <megaapi.h>

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>

#include "s3_backend.h"

namespace megacmd::s3 {

// Buckets are folders of a MEGA account, referred to by their handles (in base64)
class MegaBackend : public Backend
{
public:
    explicit MegaBackend(mega::MegaApi& api);
    ~MegaBackend() override;

    bool rootExists(const std::string& root) override;
    std::optional<Object> getFile(const std::string& root, const Path& path) override;
    std::optional<Object> getFolder(const std::string& root, const Path& path) override;
    std::optional<std::vector<Object>> list(const std::string& root, const Path& folder) override;
    void read(const Object& object, int64_t offset, int64_t length, const Sink& sink) override;
    Object put(const std::string& root, const Path& path, const std::filesystem::path& localFile,
               const std::string& etag, const ObjectHeaders& headers) override;
    Object copy(const Object& source, const std::string& root, const Path& path, const ObjectHeaders& headers) override;
    void removeFile(const std::string& root, const Path& path) override;
    void makeFolder(const std::string& root, const Path& folder) override;
    void removeFolderIfEmpty(const std::string& root, const Path& folder) override;
    void interrupt() override;

    // Attribute of the nodes that keeps what MEGA has no place for: "handle&etag&name=value&..."
    static std::string encodeAttribute(const std::string& handle, const std::string& etag, const ObjectHeaders& headers);
    // Ignores it if it was written for another node: MEGA clients copy attributes to new versions and copies
    static bool decodeAttribute(const std::string& attribute, const std::string& handle, std::string& etag, ObjectHeaders& headers);

private:
    using NodePtr = std::unique_ptr<mega::MegaNode>;

    NodePtr getRoot(const std::string& root);
    NodePtr getWritableRoot(const std::string& root);
    NodePtr findFolder(const std::string& root, const Path& folder);
    NodePtr makeFolders(const std::string& root, const Path& folder);
    NodePtr findFile(const std::string& root, const Path& path);
    Object toObject(mega::MegaNode& node);
    // New files are prepared in the rubbish bin, with another name: if something fails, the former one is untouched
    NodePtr getStagingFolder();
    void setAttribute(mega::MegaNode& node, const std::string& etag, const ObjectHeaders& headers);
    Object commit(mega::MegaHandle staged, const std::string& root, const Path& path, const std::string& etag, const ObjectHeaders& headers);
    void moveToRubbish(mega::MegaNode& node);
    void removeFilesExcept(mega::MegaHandle handle, mega::MegaNode& parent, const std::string& name);
    std::mutex& fileMutex(const std::string& name);

    mega::MegaApi& mApi;
    std::mutex mFoldersMutex; // so that concurrent uploads do not create the same folder twice
    std::shared_mutex mTreeMutex; // exclusive to remove folders, so that nothing is moved into them meanwhile
    std::array<std::mutex, 64> mFileMutexes; // to change a file from one thread at a time. Locked after mTreeMutex
    std::shared_ptr<std::atomic<bool>> mInterrupted;
};

} // namespace megacmd::s3
