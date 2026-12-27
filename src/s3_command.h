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
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <megaapi.h>

#include "s3_server.h"

namespace megacmd {

// Implements the s3 command, and owns the server it configures
class S3Command
{
public:
    using FindNode = std::function<std::unique_ptr<mega::MegaNode>(const std::string& path)>;

    explicit S3Command(mega::MegaApi& api);
    ~S3Command();

    void execute(const std::vector<std::string>& words, const std::map<std::string, int>& flags,
                 const std::map<std::string, std::string>& options, const FindNode& findNode);

    // Starts the server again if there is a saved configuration
    void restore();
    // Forgets everything and stops the server, in another thread. Callbacks of the SDK hold its mutex,
    // and both the server and the command need that one: waiting for them there would be a deadlock.
    void onLogout();
    // To be called before deleting the api
    void stop();

private:
    void list();
    void addKey(const std::string& label, const std::string& buckets, bool readOnly, bool noBuckets);
    void removeKey(const std::string& id);
    void serve(mega::MegaNode& node, const std::map<std::string, int>& flags, const std::map<std::string, std::string>& options);
    void stopServing(const std::string& what, const FindNode& findNode);

    bool startServer(int port, bool localOnly, std::string& error); // with mMutex locked
    void stopServer(); // with mMutex locked
    void applyLogout();
    void restoreFromConfiguration(); // with mMutex locked
    void load();
    void save();
    std::string endpoint() const;

    mega::MegaApi& mApi;
    std::mutex mMutex;
    std::unique_ptr<s3::Server> mServer;
    std::map<std::string, s3::Bucket> mBuckets; // their policies are kept by the server
    bool mRestored = false; // whether they were loaded for the current session
    std::vector<s3::AccessKey> mKeys;
    bool mLocalOnly = true;

    std::atomic<bool> mLoggedOut{false};
    std::mutex mThreadsMutex; // never held while waiting for anything
    std::vector<std::thread> mThreads;
};

} // namespace megacmd
