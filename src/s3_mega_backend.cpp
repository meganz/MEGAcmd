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

#include "s3_mega_backend.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <set>

#include "megacmdlogger.h"
#include "s3_protocol.h"

using namespace mega;

namespace megacmd::s3 {

namespace {

constexpr const char* ATTRIBUTE = "s3obj";
// Content is requested in blocks of this size, which bounds the memory used per download:
// the SDK does not wait for whoever consumes the data of a streaming transfer.
constexpr int64_t READ_BLOCK = 8 * 1024 * 1024;

std::string handleToString(MegaHandle h)
{
    std::unique_ptr<char[]> s(MegaApi::handleToBase64(h));
    return s ? s.get() : "";
}

[[noreturn]] void fail(int code, bool upload, const std::string& what)
{
    LOG_warn << "S3: failed to " << what << ": " << MegaError::getErrorString(code);
    const std::string message = "MEGA: " + std::string(MegaError::getErrorString(code));
    switch (code)
    {
        case MegaError::API_EOVERQUOTA:
        case MegaError::API_EGOINGOVERQUOTA:
            if (upload)
            {
                throw S3Error(507, "InsufficientStorage", message);
            }
            throw S3Error(503, "SlowDown", message + " (transfer quota)");
        case MegaError::API_EACCESS: throw S3Error(403, "AccessDenied", message);
        case MegaError::API_ENOENT: throw S3Error(404, "NoSuchKey", message);
        default: throw S3Error(503, "ServiceUnavailable", message);
    }
}

// Shared by a listener and whoever waits for it, as either can go first
struct Pending
{
    std::mutex mMutex;
    std::condition_variable mCv;
    bool mDone = false;
    int mError = MegaError::API_OK;
    MegaHandle mHandle = INVALID_HANDLE;
    std::deque<std::string> mData;
    bool mAbandoned = false;

    void finish(int error, MegaHandle handle)
    {
        {
            std::lock_guard<std::mutex> g(mMutex);
            if (mDone)
            {
                return;
            }
            mDone = true;
            mError = error;
            mHandle = handle;
        }
        mCv.notify_all();
    }

    template <typename Condition>
    void wait(std::unique_lock<std::mutex>& lock, const std::atomic<bool>& interrupted, Condition condition)
    {
        while (!condition())
        {
            if (interrupted)
            {
                mAbandoned = true;
                throw S3Error(503, "ServiceUnavailable", "The server is stopping");
            }
            mCv.wait_for(lock, std::chrono::milliseconds(200));
        }
    }
};

class RequestListener : public MegaRequestListener
{
    std::shared_ptr<Pending> mPending;

public:
    explicit RequestListener(std::shared_ptr<Pending> pending) : mPending(std::move(pending)) {}
    void onRequestFinish(MegaApi*, MegaRequest* request, MegaError* e) override
    {
        mPending->finish(e->getErrorCode(), request->getNodeHandle());
        delete this;
    }
};

class TransferListener : public MegaTransferListener
{
    std::shared_ptr<Pending> mPending;
    std::shared_ptr<MegaCancelToken> mToken; // must outlive the transfer

public:
    TransferListener(std::shared_ptr<Pending> pending, std::shared_ptr<MegaCancelToken> token)
        : mPending(std::move(pending)), mToken(std::move(token)) {}

    bool onTransferData(MegaApi*, MegaTransfer*, char* buffer, size_t size) override
    {
        {
            std::lock_guard<std::mutex> g(mPending->mMutex);
            if (mPending->mAbandoned)
            {
                return false;
            }
            mPending->mData.emplace_back(buffer, size);
        }
        mPending->mCv.notify_all();
        return true;
    }

    void onTransferTemporaryError(MegaApi*, MegaTransfer*, MegaError* e) override
    {
        // The SDK would wait for quota, maybe for hours. The client is better off knowing.
        if (e->getErrorCode() == MegaError::API_EOVERQUOTA)
        {
            {
                std::lock_guard<std::mutex> g(mPending->mMutex);
                mPending->mAbandoned = true;
            }
            mPending->finish(e->getErrorCode(), INVALID_HANDLE);
        }
    }

    void onTransferFinish(MegaApi*, MegaTransfer* transfer, MegaError* e) override
    {
        mPending->finish(e->getErrorCode(), transfer->getNodeHandle());
        delete this;
    }
};

MegaHandle request(const std::atomic<bool>& interrupted, const std::string& what, const std::function<void(MegaRequestListener*)>& start)
{
    auto pending = std::make_shared<Pending>();
    start(new RequestListener(pending));
    std::unique_lock<std::mutex> lock(pending->mMutex);
    pending->wait(lock, interrupted, [&] { return pending->mDone; });
    if (pending->mError != MegaError::API_OK)
    {
        fail(pending->mError, false, what);
    }
    return pending->mHandle;
}

// Keeps the extension, that tells the SDK whether to create a thumbnail
std::string stagingName(const std::string& name)
{
    return "s3-" + randomString(16, "abcdefghijklmnopqrstuvwxyz0123456789") + "-" + name;
}

} // namespace

MegaBackend::MegaBackend(MegaApi& api) : mApi(api), mInterrupted(std::make_shared<std::atomic<bool>>(false)) {}
MegaBackend::~MegaBackend() = default;

void MegaBackend::interrupt()
{
    *mInterrupted = true;
}

std::string MegaBackend::encodeAttribute(const std::string& handle, const std::string& etag, const ObjectHeaders& headers)
{
    std::string out = uriEncode(handle) + "&" + uriEncode(etag);
    for (const auto& [name, value] : headers)
    {
        out += "&" + uriEncode(name) + "=" + uriEncode(value);
    }
    return out;
}

bool MegaBackend::decodeAttribute(const std::string& attribute, const std::string& handle, std::string& etag, ObjectHeaders& headers)
{
    try
    {
        const Query fields = parseQuery(attribute);
        if (fields.size() < 2 || fields[0].first != handle)
        {
            return false;
        }
        etag = fields[1].first;
        headers.clear();
        for (auto it = fields.begin() + 2; it != fields.end(); ++it)
        {
            // Other clients, and other users in shared folders, can write anything here
            if (isObjectHeader(it->first))
            {
                headers[it->first] = it->second;
            }
        }
        return true;
    }
    catch (const S3Error&)
    {
        return false;
    }
}

MegaBackend::NodePtr MegaBackend::getRoot(const std::string& root)
{
    NodePtr node(mApi.getNodeByHandle(MegaApi::base64ToHandle(root.c_str())));
    if (!node || node->getType() == MegaNode::TYPE_FILE || mApi.isInRubbish(node.get()))
    {
        return nullptr;
    }
    return node;
}

bool MegaBackend::rootExists(const std::string& root)
{
    return getRoot(root) != nullptr;
}

MegaBackend::NodePtr MegaBackend::getWritableRoot(const std::string& root)
{
    NodePtr node = getRoot(root);
    if (!node)
    {
        throw S3Error(404, "NoSuchBucket", "The folder of the bucket does not exist");
    }
    // Between accounts, moving a file is copying and deleting it: it cannot be prepared elsewhere, as commit() needs
    if (mApi.getAccess(node.get()) != MegaShare::ACCESS_OWNER)
    {
        throw S3Error(403, "AccessDenied", "Folders shared by other users can only be read");
    }
    return node;
}

MegaBackend::NodePtr MegaBackend::getStagingFolder()
{
    NodePtr rubbish(mApi.getRubbishNode());
    if (!rubbish)
    {
        throw S3Error(503, "ServiceUnavailable", "The rubbish bin is not available");
    }
    return rubbish;
}

std::mutex& MegaBackend::fileMutex(const std::string& name)
{
    // The folder is not considered, as that of a bucket can be inside that of another. The SDK normalizes names, so
    // different ones may be the same file: that can only happen if they are not ASCII, and all those share a mutex.
    const bool ascii = std::all_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
    return mFileMutexes[ascii ? std::hash<std::string>()(name) % mFileMutexes.size() : 0];
}

MegaBackend::NodePtr MegaBackend::findFolder(const std::string& root, const Path& folder)
{
    NodePtr node = getRoot(root);
    for (const auto& name : folder)
    {
        if (!node)
        {
            break;
        }
        node.reset(mApi.getChildNodeOfType(node.get(), name.c_str(), MegaNode::TYPE_FOLDER));
    }
    return node;
}

MegaBackend::NodePtr MegaBackend::makeFolders(const std::string& root, const Path& folder)
{
    if (NodePtr existing = findFolder(root, folder))
    {
        return existing;
    }
    std::lock_guard<std::mutex> g(mFoldersMutex);
    NodePtr node = getWritableRoot(root);
    for (const auto& name : folder)
    {
        NodePtr child(mApi.getChildNodeOfType(node.get(), name.c_str(), MegaNode::TYPE_FOLDER));
        if (!child)
        {
            const MegaHandle handle = request(*mInterrupted, "create a folder", [&](MegaRequestListener* l) {
                mApi.createFolder(name.c_str(), node.get(), l);
            });
            child.reset(mApi.getNodeByHandle(handle));
            if (!child)
            {
                throw S3Error(503, "ServiceUnavailable", "The new folder is not available yet");
            }
        }
        node = std::move(child);
    }
    return node;
}

MegaBackend::NodePtr MegaBackend::findFile(const std::string& root, const Path& path)
{
    const NodePtr parent = findFolder(root, Path(path.begin(), path.end() - 1));
    return parent ? NodePtr(mApi.getChildNodeOfType(parent.get(), path.back().c_str(), MegaNode::TYPE_FILE)) : nullptr;
}

Object MegaBackend::toObject(MegaNode& node)
{
    Object o;
    o.mName = node.getName() ? node.getName() : "";
    o.mIsFolder = node.getType() != MegaNode::TYPE_FILE;
    o.mModified = node.getCreationTime();
    if (o.mIsFolder)
    {
        return o;
    }
    o.mSize = node.getSize();
    o.mId = handleToString(node.getHandle());
    const char* attribute = node.getCustomAttr(ATTRIBUTE);
    if (!attribute || !decodeAttribute(attribute, o.mId, o.mEtag, o.mHeaders))
    {
        // Uploaded by other means. Contents never change for a given handle, so it identifies them.
        // The "-1" tells clients not to take it for the md5 of the contents.
        o.mEtag = hexEncode(sha256(o.mId)).substr(0, 32) + "-1";
    }
    return o;
}

std::optional<Object> MegaBackend::getFile(const std::string& root, const Path& path)
{
    const NodePtr node = findFile(root, path);
    return node ? std::optional<Object>(toObject(*node)) : std::nullopt;
}

std::optional<Object> MegaBackend::getFolder(const std::string& root, const Path& path)
{
    const NodePtr node = findFolder(root, path);
    return node ? std::optional<Object>(toObject(*node)) : std::nullopt;
}

std::optional<std::vector<Object>> MegaBackend::list(const std::string& root, const Path& folder)
{
    const NodePtr node = findFolder(root, folder);
    if (!node)
    {
        return {};
    }
    std::vector<Object> out;
    std::set<std::pair<bool, std::string>> seen, repeated;
    const std::unique_ptr<MegaNodeList> children(mApi.getChildren(node.get()));
    for (int i = 0; children && i < children->size(); ++i)
    {
        MegaNode* child = children->get(i);
        if (!child->isNodeKeyDecrypted())
        {
            continue;
        }
        Object o = toObject(*child);
        if (!seen.emplace(o.mIsFolder, o.mName).second)
        {
            repeated.emplace(o.mIsFolder, o.mName); // MEGA allows this
            continue;
        }
        out.push_back(std::move(o));
    }
    if (!repeated.empty())
    {
        // Show the same one that getFile and findFolder find
        for (auto& o : out)
        {
            if (repeated.count({o.mIsFolder, o.mName}))
            {
                const NodePtr chosen(mApi.getChildNodeOfType(node.get(), o.mName.c_str(), o.mIsFolder ? MegaNode::TYPE_FOLDER : MegaNode::TYPE_FILE));
                if (chosen)
                {
                    o = toObject(*chosen);
                }
            }
        }
    }
    return out;
}

void MegaBackend::read(const Object& object, int64_t offset, int64_t length, const Sink& sink)
{
    const NodePtr node(mApi.getNodeByHandle(MegaApi::base64ToHandle(object.mId.c_str())));
    if (!node)
    {
        throw S3Error(404, "NoSuchKey", "The specified key does not exist");
    }
    while (length > 0)
    {
        const int64_t block = std::min(length, READ_BLOCK);
        auto pending = std::make_shared<Pending>();
        // If the sink throws, or does not want more, the listener cancels the transfer
        struct Abandon
        {
            Pending& mPending;
            ~Abandon()
            {
                std::lock_guard<std::mutex> g(mPending.mMutex);
                mPending.mAbandoned = true;
                mPending.mData.clear();
            }
        } abandon{*pending};

        mApi.startStreaming(node.get(), offset, block, new TransferListener(pending, nullptr));
        int64_t received = 0;
        for (;;)
        {
            std::string data;
            {
                std::unique_lock<std::mutex> lock(pending->mMutex);
                pending->wait(lock, *mInterrupted, [&] { return pending->mDone || !pending->mData.empty(); });
                if (pending->mData.empty())
                {
                    if (pending->mError != MegaError::API_OK)
                    {
                        const int error = pending->mError;
                        lock.unlock();
                        fail(error, false, "read an object");
                    }
                    break;
                }
                data = std::move(pending->mData.front());
                pending->mData.pop_front();
            }
            received += static_cast<int64_t>(data.size());
            if (received > block)
            {
                throw S3Error(500, "InternalError", "Received more data than requested");
            }
            if (!sink(data.data(), data.size()))
            {
                return;
            }
        }
        if (received != block)
        {
            throw S3Error(503, "ServiceUnavailable", "The object could not be read completely");
        }
        offset += block;
        length -= block;
    }
}

void MegaBackend::setAttribute(MegaNode& node, const std::string& etag, const ObjectHeaders& headers)
{
    const std::string attribute = encodeAttribute(handleToString(node.getHandle()), etag, headers);
    request(*mInterrupted, "set the attributes of an object", [&](MegaRequestListener* l) {
        mApi.setCustomNodeAttribute(&node, ATTRIBUTE, attribute.c_str(), l);
    });
}

// Common to uploads and copies, once the new file is in the staging folder
Object MegaBackend::commit(MegaHandle staged, const std::string& root, const Path& path, const std::string& etag, const ObjectHeaders& headers)
{
    const std::string& name = path.back();
    NodePtr node(mApi.getNodeByHandle(staged));
    if (!node)
    {
        throw S3Error(503, "ServiceUnavailable", "The new object is not available yet");
    }
    setAttribute(*node, etag, headers);

    std::shared_lock<std::shared_mutex> tree(mTreeMutex);
    const NodePtr parent = makeFolders(root, Path(path.begin(), path.end() - 1));
    std::lock_guard<std::mutex> g(fileMutex(name));
    const NodePtr former(mApi.getChildNodeOfType(parent.get(), name.c_str(), MegaNode::TYPE_FILE));
    request(*mInterrupted, "move an object to its place", [&](MegaRequestListener* l) {
        mApi.moveNode(node.get(), parent.get(), name.c_str(), l);
    });
    // The SDK does not tell if it could move but not rename. Names are normalized, so not to be compared with ours
    node.reset(mApi.getNodeByHandle(staged));
    const NodePtr found(former ? former->copy() : mApi.getChildNodeOfType(parent.get(), name.c_str(), MegaNode::TYPE_FILE));
    if (!node || !node->getName() || !found || !found->getName() || std::string(node->getName()) != found->getName())
    {
        if (node)
        {
            moveToRubbish(*node);
        }
        throw S3Error(503, "ServiceUnavailable", "The new object could not be moved to its place");
    }
    // MEGA allows files with the same name: the former one is still there
    if (former)
    {
        moveToRubbish(*former);
    }
    removeFilesExcept(staged, *parent, name);

    Object o = toObject(*node);
    o.mEtag = etag;
    o.mHeaders = headers;
    return o;
}

Object MegaBackend::put(const std::string& root, const Path& path, const std::filesystem::path& localFile,
                        const std::string& etag, const ObjectHeaders& headers)
{
    getWritableRoot(root); // to fail before uploading
    const NodePtr parent = getStagingFolder();
    const std::string stagedName = stagingName(path.back());
    auto pending = std::make_shared<Pending>();
    std::shared_ptr<MegaCancelToken> token(MegaCancelToken::createInstance());
    MegaUploadOptions options;
    options.fileName = stagedName;
    mApi.startUpload(localFile.u8string(), parent.get(), token.get(), &options, new TransferListener(pending, token));

    MegaHandle handle;
    {
        std::unique_lock<std::mutex> lock(pending->mMutex);
        try
        {
            pending->wait(lock, *mInterrupted, [&] { return pending->mDone; });
        }
        catch (const S3Error&)
        {
            lock.unlock();
            token->cancel();
            throw;
        }
        if (pending->mError != MegaError::API_OK)
        {
            const int error = pending->mError;
            lock.unlock();
            token->cancel(); // in case it was only a temporary error
            fail(error, true, "upload an object");
        }
        handle = pending->mHandle;
    }
    return commit(handle, root, path, etag, headers);
}

Object MegaBackend::copy(const Object& source, const std::string& root, const Path& path, const ObjectHeaders& headers)
{
    const NodePtr node(mApi.getNodeByHandle(MegaApi::base64ToHandle(source.mId.c_str())));
    if (!node)
    {
        throw S3Error(404, "NoSuchKey", "The specified key does not exist");
    }
    getWritableRoot(root);
    const NodePtr existing = findFile(root, path);
    if (existing && existing->getHandle() == node->getHandle()) // only the headers change
    {
        setAttribute(*node, source.mEtag, headers);
        Object o = toObject(*node);
        o.mHeaders = headers;
        return o;
    }
    // The name has to be new also because the SDK does not copy over a file that looks the same: it compares only
    // the size, the time and a part of the content.
    const NodePtr staging = getStagingFolder();
    const MegaHandle handle = request(*mInterrupted, "copy an object", [&](MegaRequestListener* l) {
        mApi.copyNode(node.get(), staging.get(), stagingName(path.back()).c_str(), l);
    });
    return commit(handle, root, path, source.mEtag, headers);
}

void MegaBackend::moveToRubbish(MegaNode& node)
{
    const NodePtr rubbish = getStagingFolder();
    request(*mInterrupted, "delete an object", [&](MegaRequestListener* l) { mApi.moveNode(&node, rubbish.get(), l); });
}

// To be called with the mutex of the file locked
void MegaBackend::removeFilesExcept(MegaHandle handle, MegaNode& parent, const std::string& name)
{
    // Normally none or one, but MEGA allows more
    for (int i = 0; i < 1000; ++i)
    {
        const NodePtr node(mApi.getChildNodeOfType(&parent, name.c_str(), MegaNode::TYPE_FILE));
        if (!node || node->getHandle() == handle)
        {
            return;
        }
        moveToRubbish(*node);
    }
    throw S3Error(503, "ServiceUnavailable", "There are too many files with that name. Try again to continue removing them");
}

void MegaBackend::removeFile(const std::string& root, const Path& path)
{
    getWritableRoot(root);
    if (const NodePtr parent = findFolder(root, Path(path.begin(), path.end() - 1)))
    {
        std::lock_guard<std::mutex> g(fileMutex(path.back()));
        removeFilesExcept(INVALID_HANDLE, *parent, path.back());
    }
}

void MegaBackend::makeFolder(const std::string& root, const Path& folder)
{
    std::shared_lock<std::shared_mutex> tree(mTreeMutex);
    makeFolders(root, folder);
}

void MegaBackend::removeFolderIfEmpty(const std::string& root, const Path& folder)
{
    getWritableRoot(root);
    std::lock_guard<std::shared_mutex> tree(mTreeMutex);
    const NodePtr node = findFolder(root, folder);
    if (node && !folder.empty() && mApi.getNumChildren(node.get()) == 0)
    {
        moveToRubbish(*node);
    }
}

} // namespace megacmd::s3
