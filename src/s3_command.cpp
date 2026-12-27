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

#include "s3_command.h"

#include <algorithm>
#include <cctype>
#include <sstream>

#include "configurationmanager.h"
#include "megacmdcommonutils.h"
#include "megacmdlogger.h"
#include "megacmdutils.h"
#include "s3_mega_backend.h"

using namespace mega;

namespace megacmd {

namespace {

constexpr int DEFAULT_PORT = 4568;

void fail(int code, const std::string& message)
{
    setCurrentThreadOutCode(code);
    LOG_err << message;
}

bool isValidLabel(const std::string& label)
{
    return !label.empty() && label.size() <= 64
           && std::all_of(label.begin(), label.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_' || c == '.'; });
}

// The configuration has the secrets of the keys
void protectConfigurationFile()
{
#ifndef WIN32
    std::error_code ec;
    fs::permissions(ConfigurationManager::getConfigFolder() / "megacmd.cfg", fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);
    if (ec)
    {
        LOG_warn << "Failed to make the configuration file, which has the S3 secrets, private: " << ec.message();
    }
#endif
}

} // namespace

S3Command::S3Command(MegaApi& api) : mApi(api) {}

S3Command::~S3Command()
{
    stop();
}

void S3Command::load()
{
    mBuckets.clear();
    mKeys.clear();
    for (const auto& entry : ConfigurationManager::getConfigurationValueList("s3_buckets"))
    {
        // name:handle:ro|rw
        std::stringstream ss(entry);
        std::string name, handle, mode;
        std::getline(ss, name, ':');
        std::getline(ss, handle, ':');
        std::getline(ss, mode);
        if (!s3::isValidBucketName(name) || handle.empty() || (mode != "ro" && mode != "rw"))
        {
            LOG_err << "Ignoring invalid S3 bucket in the configuration";
            continue;
        }
        mBuckets[name] = s3::Bucket{handle, mode == "ro"};
    }
    for (const auto& entry : ConfigurationManager::getConfigurationValueList("s3_keys"))
    {
        if (auto key = s3::AccessKey::deserialize(entry))
        {
            mKeys.push_back(*key);
        }
        else
        {
            LOG_err << "Ignoring invalid S3 access key in the configuration";
        }
    }
}

void S3Command::save()
{
    std::list<std::string> buckets, keys;
    for (const auto& [name, bucket] : mBuckets)
    {
        buckets.push_back(name + ":" + bucket.mRoot + ":" + (bucket.mReadOnly ? "ro" : "rw"));
    }
    for (const auto& key : mKeys)
    {
        keys.push_back(key.serialize());
    }
    ConfigurationManager::savePropertyValueList("s3_buckets", buckets);
    protectConfigurationFile();
    ConfigurationManager::savePropertyValueList("s3_keys", keys);
    if (mLoggedOut)
    {
        // The configuration may have been cleared before writing that, which must not reach the next account
        ConfigurationManager::savePropertyValueList("s3_buckets", std::list<std::string>());
        ConfigurationManager::savePropertyValueList("s3_keys", std::list<std::string>());
        return;
    }
    if (mServer)
    {
        mServer->setBuckets(mBuckets);
        mServer->setKeys(mKeys);
    }
}

static void savePolicies(const s3::Server::Policies& policies)
{
    std::list<std::string> entries;
    for (const auto& [bucket, json] : policies)
    {
        entries.push_back(bucket + ":" + s3::uriEncode(json));
    }
    ConfigurationManager::savePropertyValueList("s3_policies", entries);
}

bool S3Command::startServer(int port, bool localOnly, std::string& error)
{
    s3::ServerOptions options;
    options.mPort = port;
    options.mLocalOnly = localOnly;
    options.mSpoolDir = ConfigurationManager::getConfigFolderSubdir("s3-uploads");
    auto server = std::make_unique<s3::Server>(std::make_shared<s3::MegaBackend>(mApi), options);
    server->setBuckets(mBuckets);
    server->setKeys(mKeys);

    s3::Server::Policies policies;
    try
    {
        for (const auto& entry : ConfigurationManager::getConfigurationValueList("s3_policies"))
        {
            const size_t colon = entry.find(':');
            const std::string bucket = entry.substr(0, colon);
            if (colon != std::string::npos && mBuckets.count(bucket))
            {
                policies[bucket] = s3::uriDecode(entry.substr(colon + 1));
            }
        }
        // Called by the threads of the server, that stopServer waits for with mMutex locked: it must not be used there
        server->setPolicies(policies, [this](const s3::Server::Policies& all) {
            if (!mLoggedOut)
            {
                savePolicies(all);
            }
        });
    }
    catch (const s3::S3Error& e)
    {
        error = std::string("invalid bucket policy in the configuration: ") + e.what(); // it could have a Deny
        return false;
    }
    // Forget those of buckets that were removed while the server was not running: the name could be reused
    savePolicies(policies);
    if (!server->start(error))
    {
        return false;
    }
    mServer = std::move(server);
    mLocalOnly = localOnly;
    LOG_info << "S3 server started on port " << mServer->port();
    return true;
}

void S3Command::stopServer()
{
    mServer.reset();
}

void S3Command::applyLogout()
{
    if (mLoggedOut)
    {
        stopServer(); // before clearing the flag: requests in progress check it to not save policies
        mLoggedOut = false;
        mBuckets.clear();
        mKeys.clear();
        mRestored = false;
    }
}

void S3Command::onLogout()
{
    mLoggedOut = true;
    std::lock_guard<std::mutex> g(mThreadsMutex);
    mThreads.emplace_back([this] {
        std::lock_guard<std::mutex> lock(mMutex);
        applyLogout(); // unless a later command already did
    });
}

void S3Command::stop()
{
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> g(mThreadsMutex);
        threads.swap(mThreads);
    }
    for (auto& t : threads)
    {
        t.join();
    }
    std::lock_guard<std::mutex> g(mMutex);
    stopServer();
}

void S3Command::restore()
{
    std::lock_guard<std::mutex> g(mMutex);
    applyLogout();
    if (!mServer)
    {
        restoreFromConfiguration();
    }
}

void S3Command::restoreFromConfiguration()
{
    mRestored = true;
    load();
    const int port = ConfigurationManager::getConfigurationValue("s3_port", -1);
    if (port == -1 || mBuckets.empty())
    {
        return;
    }
    std::string error;
    if (!startServer(port, ConfigurationManager::getConfigurationValue("s3_localonly", true), error))
    {
        LOG_err << "Failed to initialize S3 server: " << error << ". Ensure the port is free.";
    }
}

std::string S3Command::endpoint() const
{
    return "http://127.0.0.1:" + std::to_string(mServer->port());
}

void S3Command::execute(const std::vector<std::string>& words, const std::map<std::string, int>& flags,
                        const std::map<std::string, std::string>& options, const FindNode& findNode)
{
    std::lock_guard<std::mutex> g(mMutex);
    applyLogout();
    if (!mApi.isFilesystemAvailable())
    {
        return fail(MCMD_NOTLOGGEDIN, "Not logged in.");
    }
    if (!mRestored)
    {
        // Commands are accepted a bit before restore() is called. Saving then would lose the buckets and keys
        restoreFromConfiguration();
    }
    const bool readOnly = getFlag(&flags, "read-only");
    const std::string newKey = getOption(&options, "add-key"), oldKey = getOption(&options, "del-key");
    const auto usage = [] { fail(MCMD_EARGS, "      " + std::string(getUsageStr("s3"))); };

    if (!newKey.empty() || !oldKey.empty())
    {
        if (words.size() != 1 || getFlag(&flags, "d") || (!newKey.empty() && !oldKey.empty()))
        {
            return usage();
        }
        return newKey.empty() ? removeKey(oldKey) : addKey(newKey, getOption(&options, "buckets"), readOnly, getFlag(&flags, "no-buckets"));
    }
    if (getFlag(&flags, "d"))
    {
        if (getFlag(&flags, "all") ? words.size() != 1 : words.size() < 2)
        {
            return usage();
        }
        if (getFlag(&flags, "all"))
        {
            mBuckets.clear();
            save();
            stopServer();
            ConfigurationManager::savePropertyValue("s3_port", -1); // so as not to start it again
            OUTSTREAM << "S3 server stopped: no bucket will be served." << std::endl;
            return;
        }
        for (size_t i = 1; i < words.size(); ++i)
        {
            stopServing(words[i], findNode);
        }
        return;
    }
    if (words.size() == 1)
    {
        return list();
    }
    if (words.size() != 2)
    {
        return usage();
    }
    const auto node = findNode(words[1]);
    if (!node)
    {
        return fail(MCMD_NOTFOUND, "Path not found: " + words[1]);
    }
    serve(*node, flags, options);
}

void S3Command::list()
{
    if (!mServer && !mBuckets.empty())
    {
        OUTSTREAM << "The S3 server is not running: it could not be started, see the log. Ensure that port "
                  << ConfigurationManager::getConfigurationValue("s3_port", DEFAULT_PORT) << " is free and restart MEGAcmd. Buckets:" << std::endl;
        for (const auto& [name, bucket] : mBuckets)
        {
            OUTSTREAM << name << std::endl;
        }
    }
    else if (mBuckets.empty())
    {
        OUTSTREAM << "No S3 buckets found" << std::endl;
    }
    else
    {
        OUTSTREAM << "S3 SERVED BUCKETS at " << endpoint() << (mLocalOnly ? "" : " (and from other machines)") << ":" << std::endl;
        for (const auto& [name, bucket] : mBuckets)
        {
            const std::unique_ptr<MegaNode> node(mApi.getNodeByHandle(MegaApi::base64ToHandle(bucket.mRoot.c_str())));
            const std::unique_ptr<char[]> path(node ? mApi.getNodePath(node.get()) : nullptr);
            OUTSTREAM << name << ": " << (path ? path.get() : "[the folder no longer exists]") << (bucket.mReadOnly ? " (read only)" : "") << std::endl;
        }
    }
    if (mKeys.empty())
    {
        OUTSTREAM << "No S3 access keys found. Create one with --add-key" << std::endl;
        return;
    }
    OUTSTREAM << "S3 ACCESS KEYS:" << std::endl;
    for (const auto& key : mKeys)
    {
        std::string buckets;
        for (const auto& b : key.mBuckets)
        {
            buckets += (buckets.empty() ? "" : ",") + b;
        }
        OUTSTREAM << key.mId << " " << key.mLabel << ": " << (key.mReadOnly ? "read only" : "read and write") << ", "
                  << (key.mNoBuckets ? "only what bucket policies allow" : buckets.empty() ? "all buckets" : buckets) << std::endl;
    }
}

void S3Command::addKey(const std::string& label, const std::string& buckets, bool readOnly, bool noBuckets)
{
    if (!isValidLabel(label))
    {
        return fail(MCMD_EARGS, "Invalid name for the key: use letters, numbers, \"-\", \"_\" and \".\"");
    }
    // Policies can refer to keys by name
    if (std::any_of(mKeys.begin(), mKeys.end(), [&label](const auto& k) { return k.mLabel == label || k.mId == label; }))
    {
        return fail(MCMD_EXISTS, "There is already an access key named \"" + label + "\"");
    }
    if (noBuckets && !buckets.empty())
    {
        return fail(MCMD_EARGS, "--buckets and --no-buckets cannot be used together");
    }
    std::set<std::string> scope;
    std::stringstream ss(buckets);
    for (std::string name; std::getline(ss, name, ',');)
    {
        if (!mBuckets.count(name))
        {
            return fail(MCMD_NOTFOUND, "There is no bucket named \"" + name + "\"");
        }
        scope.insert(name);
    }
    if (!buckets.empty() && scope.empty())
    {
        return fail(MCMD_EARGS, "No buckets given"); // an empty scope would mean all of them
    }
    auto key = s3::AccessKey::generate(label, readOnly, scope);
    key.mNoBuckets = noBuckets;
    mKeys.push_back(key);
    save();
    OUTSTREAM << "Access key ID: " << key.mId << std::endl;
    OUTSTREAM << "Secret access key: " << key.mSecret << std::endl;
    OUTSTREAM << "Keep the secret now: it will not be shown again." << std::endl;
}

void S3Command::removeKey(const std::string& id)
{
    const auto it = std::find_if(mKeys.begin(), mKeys.end(), [&id](const auto& k) { return k.mId == id; });
    if (it == mKeys.end())
    {
        return fail(MCMD_NOTFOUND, "There is no access key with ID " + id);
    }
    mKeys.erase(it);
    save();
    OUTSTREAM << "Access key " << id << " removed" << std::endl;
}

void S3Command::serve(MegaNode& node, const std::map<std::string, int>& flags, const std::map<std::string, std::string>& options)
{
    if (node.getType() == MegaNode::TYPE_FILE)
    {
        return fail(MCMD_INVALIDTYPE, "Only folders can be served as buckets");
    }
    if (!getFlag(&flags, "read-only") && mApi.getAccess(&node) != MegaShare::ACCESS_OWNER)
    {
        return fail(MCMD_NOTPERMITTED, "Folders shared by other users can only be served with --read-only");
    }
    std::string name = getOption(&options, "bucket");
    if (name.empty())
    {
        name = node.getName() ? node.getName() : "";
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    if (!s3::isValidBucketName(name))
    {
        return fail(MCMD_EARGS, "\"" + name + "\" is not a valid bucket name. Choose one with --bucket: 3 to 63 lowercase letters, numbers, \"-\" and \".\"");
    }
    const std::unique_ptr<char[]> handle(MegaApi::handleToBase64(node.getHandle()));
    const auto existing = mBuckets.find(name);
    if (existing != mBuckets.end() && existing->second.mRoot != handle.get())
    {
        return fail(MCMD_EXISTS, "There is already a bucket named \"" + name + "\". Choose another name with --bucket");
    }

    if (!mServer)
    {
        const int port = getintOption(&options, "port", DEFAULT_PORT);
        const bool localOnly = !getFlag(&flags, "public");
        std::string error;
        if (port < 1 || port > 65535 || !startServer(port, localOnly, error))
        {
            return fail(MCMD_EARGS, "Failed to initialize S3 server" + (error.empty() ? "" : ": " + error) + ". Ensure the port is valid and free.");
        }
        ConfigurationManager::savePropertyValue("s3_port", port);
        ConfigurationManager::savePropertyValue("s3_localonly", localOnly);
        if (!localOnly)
        {
            LOG_warn << "The S3 server does not encrypt connections. Put it behind a reverse proxy with TLS before exposing it to a network you do not trust.";
        }
    }
    const bool readOnly = getFlag(&flags, "read-only");
    mBuckets[name] = s3::Bucket{handle.get(), readOnly};
    save();
    const std::unique_ptr<char[]> path(mApi.getNodePath(&node));
    OUTSTREAM << "Serving via S3 " << (path ? path.get() : "") << ": bucket " << name << (readOnly ? " (read only)" : "") << " at " << endpoint() << std::endl;
    if (mKeys.empty())
    {
        OUTSTREAM << "There are no access keys yet. Create one with --add-key" << std::endl;
    }
}

void S3Command::stopServing(const std::string& what, const FindNode& findNode)
{
    auto it = mBuckets.find(what);
    if (it == mBuckets.end())
    {
        if (const auto node = findNode(what))
        {
            const std::unique_ptr<char[]> handle(MegaApi::handleToBase64(node->getHandle()));
            it = std::find_if(mBuckets.begin(), mBuckets.end(), [&handle](const auto& b) { return b.second.mRoot == handle.get(); });
        }
    }
    if (it == mBuckets.end())
    {
        return fail(MCMD_NOTFOUND, what + " is not served via S3");
    }
    // Access keys keep the name in their scope. If they lost it, one with no other buckets would get access to all.
    mBuckets.erase(it);
    save();
    if (mBuckets.empty())
    {
        stopServer();
        ConfigurationManager::savePropertyValue("s3_port", -1);
    }
    OUTSTREAM << what << " no longer served via S3" << std::endl;
}

} // namespace megacmd
